#!/usr/bin/env python3
"""Unit tests for results_parser repeat-run aggregation (BACKLOG §25 item 7).

Pure-Python: constructs BenchmarkResults directly, no log files or GPU needed.
Run: python3 -m pytest tests/integration/test_results_aggregate.py -v
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from results_parser import (  # noqa: E402
    BenchmarkResults,
    aggregate_runs,
    aggregate_compare,
    format_aggregate,
    _quartiles,
    _pct_change,
)


def _run(p99=None, hit_rate=None):
    r = BenchmarkResults()
    r.p99_ttft_ms = p99
    r.cache_hit_rate_pct = hit_rate
    return r


# ---------------------------------------------------------------------------
# Low-level helpers
# ---------------------------------------------------------------------------

def test_quartiles_single_value_is_degenerate():
    assert _quartiles([42.0]) == (42.0, 42.0)


def test_quartiles_empty():
    assert _quartiles([]) == (None, None)


def test_pct_change_basic_and_guards():
    assert _pct_change(200.0, 100.0) == -50.0
    assert _pct_change(100.0, 150.0) == 50.0
    assert _pct_change(0.0, 100.0) is None       # divide-by-zero guarded
    assert _pct_change(None, 100.0) is None
    assert _pct_change(100.0, None) is None


# ---------------------------------------------------------------------------
# Single-arm aggregation
# ---------------------------------------------------------------------------

def test_single_arm_median_and_range():
    runs = [_run(p99=100), _run(p99=110), _run(p99=120)]
    agg = aggregate_runs(runs)
    m = agg["metrics"]["p99_ttft_ms"]
    assert agg["mode"] == "single-arm"
    assert m["n"] == 3
    assert m["median"] == 110
    assert m["min"] == 100
    assert m["max"] == 120
    assert agg["p99_outliers"] == []


def test_single_arm_flags_p99_outlier():
    # Tight cluster + one blow-out repeat -> flagged, over 15% from the median.
    runs = [_run(p99=100), _run(p99=102), _run(p99=104), _run(p99=106), _run(p99=300)]
    agg = aggregate_runs(runs)
    assert len(agg["p99_outliers"]) == 1
    assert agg["p99_outliers"][0]["repeat"] == 5
    assert agg["p99_outliers"][0]["p99_ttft_ms"] == 300


def test_an_outlier_is_found_among_three_repeats():
    # A limit of Q3 + 1.5*IQR can't be exceeded at n=3, whatever the values are.
    agg = aggregate_runs([_run(p99=100), _run(p99=102), _run(p99=300)])
    assert [o["repeat"] for o in agg["p99_outliers"]] == [3]
    assert "repeat 3: P99 300ms, +194% from the median" in format_aggregate(agg)


def test_single_arm_skips_missing_metric():
    runs = [_run(p99=None), _run(p99=None)]
    agg = aggregate_runs(runs)
    assert "p99_ttft_ms" not in agg["metrics"]


# ---------------------------------------------------------------------------
# Paired A/B aggregation + verdict
# ---------------------------------------------------------------------------

def test_paired_reliable_improvement():
    baseline = [_run(p99=200), _run(p99=210), _run(p99=205)]
    treatment = [_run(p99=100), _run(p99=105), _run(p99=102)]
    agg = aggregate_compare(baseline, treatment, "p99_ttft_ms")
    assert agg["mode"] == "paired-ab"
    assert agg["reliable"] is True
    assert "IMPROVEMENT" in agg["verdict"]
    # All three ~-50% -> IQR entirely below zero.
    assert agg["delta_pct"]["q3"] < 0


def test_paired_no_reliable_effect_when_iqr_spans_zero():
    # Deltas roughly -37%, +31%, +5% -> middle 50% straddles zero.
    baseline = [_run(p99=100), _run(p99=100), _run(p99=100)]
    treatment = [_run(p99=63), _run(p99=131), _run(p99=105)]
    agg = aggregate_compare(baseline, treatment, "p99_ttft_ms")
    assert agg["reliable"] is False
    assert "NO RELIABLE EFFECT" in agg["verdict"]


def test_paired_insufficient_data_single_repeat():
    agg = aggregate_compare([_run(p99=100)], [_run(p99=50)], "p99_ttft_ms")
    assert agg["reliable"] is False
    assert "INSUFFICIENT DATA" in agg["verdict"]


def test_paired_flags_a_much_worse_tail():
    # At any route consistency: the old limit of 80% was never reached by a measured arm.
    baseline = [_run(p99=100, hit_rate=12), _run(p99=100, hit_rate=12)]
    treatment = [_run(p99=200, hit_rate=45), _run(p99=105, hit_rate=45)]
    agg = aggregate_compare(baseline, treatment, "p99_ttft_ms")
    assert [h["repeat"] for h in agg["hotspots"]] == [1]
    assert "HOT-SPOT?" in format_aggregate(agg) and "repeat 1: 200ms vs 100ms" in format_aggregate(agg)


def test_paired_uneven_counts_truncate_to_min():
    baseline = [_run(p99=200), _run(p99=210)]
    treatment = [_run(p99=100)]
    agg = aggregate_compare(baseline, treatment, "p99_ttft_ms")
    assert agg["n_pairs"] == 1


# ---------------------------------------------------------------------------
# Verdict honesty at n=3 (audit 2026-09-30, finding 4)
# ---------------------------------------------------------------------------

def test_one_contradicting_repeat_is_not_reliable():
    # Q3 = mean of the two worst = (-20 + 15) / 2 = -2.5 < 0, so the old rule
    # called this a reliable improvement. One repeat regressed 15%: it is MIXED.
    baseline = [_run(p99=100), _run(p99=100), _run(p99=100)]
    treatment = [_run(p99=70), _run(p99=80), _run(p99=115)]
    agg = aggregate_compare(baseline, treatment, "p99_ttft_ms")
    assert agg["reliable"] is False
    assert agg["verdict"].startswith("MIXED")
    assert "2/3 repeats agree" in agg["verdict"]
    assert agg["agreeing_pairs"] == 2


def test_two_agreeing_repeats_are_consistent_but_not_reliable():
    agg = aggregate_compare([_run(p99=100), _run(p99=100)], [_run(p99=80), _run(p99=85)], "p99_ttft_ms")
    assert agg["reliable"] is False
    assert agg["verdict"].startswith("CONSISTENT IMPROVEMENT")
    assert "too few repeats" in agg["verdict"]


def test_three_agreeing_repeats_are_consistent_and_reliable():
    agg = aggregate_compare([_run(p99=100)] * 3, [_run(p99=80), _run(p99=85), _run(p99=90)], "p99_ttft_ms")
    assert agg["reliable"] is True
    assert agg["verdict"].startswith("CONSISTENT IMPROVEMENT")
    assert "3/3 repeats agree" in agg["verdict"]
    assert "IQR" in agg["verdict"]


def test_fmt_stat_prints_q1_q3_range():
    from results_parser import _fmt_stat, _summarize_metric
    text = _fmt_stat(_summarize_metric([-30.0, -20.0, 15.0]))
    assert "IQR -25.0…-2.5" in text and "min -30.0" in text and "max 15.0" in text


# ---------------------------------------------------------------------------
# Three repeats with the same sign are not enough (audit 2027-01-02)
# ---------------------------------------------------------------------------

def _changes(metric, *percents):
    """aggregate_compare over repeats in which ``metric`` changed by these percentages."""
    runs = [BenchmarkResults(**{metric: 100.0 * (1 + p / 100)}) for p in percents]
    return aggregate_compare([BenchmarkResults(**{metric: 100.0})] * len(percents), runs, metric)


def test_a_change_within_the_noise_is_not_reliable_although_all_repeats_agree():
    # Without any difference, three repeats have the same sign one time in four.
    agg = _changes("p99_ttft_ms", -3, -6, -9)
    assert agg["reliable"] is False
    assert agg["verdict"].startswith("NO RELIABLE EFFECT") and "3/3 repeats agree" in agg["verdict"]


def test_identical_arms_have_no_effect():
    for deltas in ((0, 0, 0), (-0.1, -0.2, -0.1), (0.1, 0.2, 0.3)):
        assert _changes("p99_ttft_ms", *deltas)["verdict"].startswith("NO RELIABLE EFFECT")


def test_the_noise_limit_follows_the_metric_and_the_repeats():
    assert _changes("p50_ttft_ms", -4, -5, -6)["reliable"] is True      # a P50 is steadier than a P99
    assert _changes("p99_ttft_ms", -4, -5, -6)["reliable"] is False
    assert _changes("p99_ttft_ms", -2, -10, -36)["reliable"] is False   # these repeats scatter more than usual
    assert _changes("p99_ttft_ms", -12, -16, -20)["reliable"] is True


def test_a_metric_without_known_noise_needs_repeats_that_agree_closely():
    assert _changes("tpot_p99_ms", -10, -20, -30)["reliable"] is False
    assert _changes("tpot_p99_ms", -19, -20, -21)["reliable"] is True
    assert _changes("tpot_p99_ms", -10, -20, -30, -15, -25)["reliable"] is True


def test_the_other_main_metrics_are_judged_beside_the_verdict():
    base = [BenchmarkResults(p99_ttft_ms=100.0, p50_ttft_ms=50.0, e2e_mean_ms=1000.0)] * 3
    new = [BenchmarkResults(p99_ttft_ms=101.0, p50_ttft_ms=25.0, e2e_mean_ms=999.0)] * 3
    agg = aggregate_compare(base, new)
    assert agg["reliable"] is False  # P99 decides, however good the P50 is
    described = {d["metric"]: d["reliable"] for d in agg["described"]}
    assert described == {"p50_ttft_ms": True, "e2e_mean_ms": False}
    assert "don't pick among them" in format_aggregate(agg)


# ---------------------------------------------------------------------------
# Load of the two arms
# ---------------------------------------------------------------------------

def test_a_closed_loop_says_that_the_faster_arm_had_more_load():
    base = [BenchmarkResults(p99_ttft_ms=100.0, requests_per_sec=5.0)] * 3
    new = [BenchmarkResults(p99_ttft_ms=60.0, requests_per_sec=5.5)] * 3
    text = format_aggregate(aggregate_compare(base, new))
    assert "Closed loop" in text and "not capacity" in text and "+10.0% requests/s" in text


def test_an_open_loop_has_no_such_note():
    runs = [BenchmarkResults(p99_ttft_ms=100.0, requests_per_sec=5.0, offered_rate_rps=5.0)] * 3
    text = format_aggregate(aggregate_compare(runs, runs))
    assert "Open loop" in text and "Closed loop" not in text


def test_late_starts_make_a_verdict_unreliable():
    base = [BenchmarkResults(p99_ttft_ms=100.0, total_requests=1000, offered_rate_rps=5.0, late_starts=0)] * 3
    new = [BenchmarkResults(p99_ttft_ms=60.0, total_requests=1000, offered_rate_rps=5.0, late_starts=n)
           for n in (0, 30, 10)]
    agg = aggregate_compare(base, new)
    assert agg["reliable"] is False
    assert agg["verdict"].startswith("NOT RELIABLE: up to 3.0%") and "started late" in agg["verdict"]
    assert aggregate_compare(base, [new[0], new[2], new[2]])["reliable"] is True


if __name__ == "__main__":
    sys.exit(__import__("pytest").main([__file__, "-v"]))
