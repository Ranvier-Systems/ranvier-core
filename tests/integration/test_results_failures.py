#!/usr/bin/env python3
"""Unit tests for how results_parser treats failed requests and unusable runs.

In October 2026 up to 24% of a run's requests failed inside Ranvier. The client
counted them as very fast successes and nothing in the reports said so.

Pure-Python, no cluster needed.
Run: python3 -m pytest tests/integration/test_results_failures.py -v
"""

import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import pytest  # noqa: E402

from results_parser import (  # noqa: E402
    BenchmarkResults,
    _resolve_run_input,
    aggregate_compare,
    compare_results,
    format_aggregate,
    format_change,
    setup_mismatches,
    warn_on_workload_mismatch,
)

PARSER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "results_parser.py")
STATS = {
    "total_requests": 1000, "successful_requests": 1000, "failed_requests": 0, "incomplete_requests": 0,
    "bad_request_rate_pct": 0.0, "route_consistency_pct": 80.0, "cache_hits": 800, "cache_misses": 200,
    "ttft_p50_ms": 200.0, "ttft_p99_ms": 900.0, "output_tokens_per_second": 1500.0,
    "tpot_p50_ms": 20.0, "tpot_p99_ms": 40.0,
}


def _arm(tmp_path, name, stats=None, failed=None, marker=None, manifest=None):
    """A report dir. failed=(before, after) writes Ranvier's own failure counter."""
    d = tmp_path / name
    d.mkdir()
    text = "TTFT (Time To First Token)\n"
    if stats is not False:
        text += "BENCHMARK_STATS_JSON:" + json.dumps({**STATS, **(stats or {})}) + "\n"
    (d / "benchmark.log").write_text(text)
    if failed:
        for prefix, total, bad in (("start_", 100, failed[0]), ("", 1100, failed[1])):
            (d / f"prometheus_metrics_{prefix}node1.txt").write_text(
                f'seastar_ranvier_http_requests_total{{shard="0"}} {total - 40}\n'
                f'seastar_ranvier_http_requests_total{{shard="1"}} 40\n'
                f'seastar_ranvier_http_requests_failed{{shard="0"}} {bad}\n'
                f'seastar_ranvier_http_requests_failed_by_key{{shard="0",api_key="x"}} 999\n')
    if marker:
        (d / "FAILED").write_text(marker)
    if manifest:
        (d / "manifest.json").write_text(json.dumps(manifest))
    return str(d)


def _run(p99, bad=0.0):
    return BenchmarkResults(p99_ttft_ms=p99, bad_request_rate_pct=bad)


# ---------------------------------------------------------------------------
# Failure rate
# ---------------------------------------------------------------------------

def test_ranviers_own_failure_count_wins_over_a_clean_client_count(tmp_path):
    r = _resolve_run_input(_arm(tmp_path, "a", failed=(10, 210)))
    assert (r.server_requests_total, r.server_requests_failed) == (1000, 200)  # the warm-up is left out
    assert r.failed_requests == 0
    assert r.bad_request_rate_pct == 20.0


def test_client_failures_and_incompletes_count_together(tmp_path):
    r = _resolve_run_input(_arm(tmp_path, "a", {"failed_requests": 30, "incomplete_requests": 20,
                                                "bad_request_rate_pct": 5.0}, failed=(0, 1)))
    assert r.bad_request_rate_pct == 5.0


def test_compare_warns_above_the_failure_limit(tmp_path):
    good = _resolve_run_input(_arm(tmp_path, "good", failed=(0, 0)))
    bad = _resolve_run_input(_arm(tmp_path, "bad", {"ttft_p99_ms": 500.0}, failed=(0, 200)))
    text = compare_results(good, bad)
    assert "UP TO 20.0% OF THE REQUESTS FAILED" in text
    assert "Ranvier counted 200 failed of 1000" in text
    assert "these changes are not a result" in text
    assert "not a result ***" not in compare_results(good, good)


def test_aggregate_never_calls_a_failing_run_reliable():
    treatment = [_run(80), _run(80), _run(80, bad=12.0)]
    agg = aggregate_compare([_run(100)] * 3, treatment)
    assert agg["reliable"] is False
    assert agg["verdict"].startswith("NOT RELIABLE: up to 12.0%")
    assert "NOT RELIABLE" in format_aggregate(agg)
    assert aggregate_compare([_run(100)] * 3, treatment, max_bad_rate=15)["reliable"] is True


def test_missing_repeats_are_named():
    agg = aggregate_compare([_run(100)] * 4, [_run(80), _run(80), _run(80), _run(None)])
    assert "3/3 repeats agree" in agg["verdict"]
    assert "1 of 4 repeats have no value" in agg["verdict"]


# ---------------------------------------------------------------------------
# Metric direction
# ---------------------------------------------------------------------------

def test_lower_time_per_token_is_an_improvement():
    slow, fast = BenchmarkResults(tpot_p99_ms=40.0), BenchmarkResults(tpot_p99_ms=20.0)
    assert "IMPROVEMENT" in aggregate_compare([slow] * 3, [fast] * 3, "tpot_p99_ms")["verdict"]


@pytest.mark.parametrize("metric", ["p99_threshold_ms", "p99", "timestamp"])
def test_metrics_without_a_direction_are_refused(metric):
    with pytest.raises(ValueError, match="choose one of"):
        aggregate_compare([_run(100)], [_run(80)], metric)


def test_large_changes_keep_their_direction():
    assert format_change(0.1, 20.0) == "+19.90 (>+1000%) WORSE"
    assert format_change(0.1, 20.0, lower_is_better=False) == "+19.90 (>+1000%) BETTER"


def test_small_changes_of_one_pair_are_noise():
    # Two runs of the same arm differ by this much.
    a = BenchmarkResults(p50_ttft_ms=100.0, p99_ttft_ms=1000.0, requests_per_sec=10.0, e2e_mean_ms=1000.0)
    b = BenchmarkResults(p50_ttft_ms=90.0, p99_ttft_ms=900.0, requests_per_sec=10.7, e2e_mean_ms=995.0)
    rows = {line[:25].strip(): line for line in compare_results(a, b).splitlines()}
    assert rows["P50 TTFT (ms)"].endswith("(-10.0%) BETTER")
    assert rows["P99 TTFT (ms)"].endswith("(-10.0%) within noise")
    assert rows["Whole Reply, mean (ms)"].endswith("(-0.5%) SAME")
    assert rows["Requests/sec"].endswith("(+7.0%)")  # more requests is neither better nor worse


def test_the_client_figures_of_2027_are_read(tmp_path):
    new = {"ttft_mean_ms": 250.0, "ttft_large_prefix_p50_ms": 300.0, "e2e_mean_ms": 4000.0, "e2e_p99_ms": 9000.0,
           "offered_rate_rps": 20.0, "late_starts": 7, "killed_in_flight": 3}
    r = _resolve_run_input(_arm(tmp_path, "new", new))
    assert {key: getattr(r, key) for key in new} == new
    text = compare_results(r, r)
    assert "3 still running at the end, 7 started late" in text and "Open loop" in text
    old = _resolve_run_input(_arm(tmp_path, "old"))
    assert old.e2e_mean_ms is None and "Closed loop" in compare_results(old, old)


def test_arms_are_named_by_what_they_do():
    random_arm = BenchmarkResults(benchmark_mode="round_robin", server_requests_total=10, server_requests_failed=0)
    direct = BenchmarkResults(benchmark_mode="direct", server_requests_total=0, server_requests_failed=0)
    prefix = BenchmarkResults(benchmark_mode="prefix")
    assert "COMPARISON: Random vs Prefix-Aware" in compare_results(random_arm, prefix)
    text = compare_results(direct, prefix)
    assert "COMPARISON: Round-Robin without Ranvier vs Prefix-Aware" in text and "Ranvier counted" not in text


# ---------------------------------------------------------------------------
# Buckets
# ---------------------------------------------------------------------------

def _bucket_row(hit_p50, count=100):
    a = BenchmarkResults(ttft_large_total_count=200, ttft_large_hit_count=count, ttft_large_miss_count=100,
                         ttft_large_hit_p50_ms=80.0, ttft_large_miss_p50_ms=400.0)
    b = BenchmarkResults(ttft_large_total_count=200, ttft_large_hit_count=count, ttft_large_miss_count=100,
                         ttft_large_hit_p50_ms=hit_p50, ttft_large_miss_p50_ms=400.0)
    return next(line for line in compare_results(a, b).splitlines() if line.startswith("  consistent P50"))


def test_fast_cache_hits_are_compared():
    # A 100 ms floor used to print these as N/A.
    assert "80.0" in _bucket_row(40.0) and "(-50.0%) BETTER" in _bucket_row(40.0)


def test_impossible_or_thin_values_are_shown_with_the_reason():
    assert "4.0" in _bucket_row(4.0) and "not a model's answer" in _bucket_row(4.0)
    assert "under 10 samples" in _bucket_row(40.0, count=3)


def test_a_p99_needs_a_thousand_samples():
    def row(count):
        r = BenchmarkResults(ttft_large_total_count=5000, ttft_large_hit_count=count, ttft_large_hit_p99_ms=900.0)
        return next(l for l in compare_results(r, r).splitlines() if l.startswith("  consistent P99"))
    assert row(999).endswith("under 1000 samples") and row(1000).endswith("SAME")


# ---------------------------------------------------------------------------
# Runs that are not measurements
# ---------------------------------------------------------------------------

def test_failed_arms_are_refused_as_dir_as_log_and_by_compare(tmp_path):
    good = _arm(tmp_path, "good")
    bad = _arm(tmp_path, "bad", marker="vLLM backend 3 has exited")
    for path in (bad, os.path.join(bad, "benchmark.log")):
        with pytest.raises(SystemExit, match="vLLM backend 3 has exited"):
            _resolve_run_input(path)
        out = subprocess.run([sys.executable, PARSER, "compare", good, path], capture_output=True, text=True)
        assert out.returncode != 0 and "marked FAILED" in out.stderr


def test_a_log_without_results_is_refused(tmp_path):
    with pytest.raises(SystemExit, match="holds no results"):
        _resolve_run_input(_arm(tmp_path, "a", stats=False))


# ---------------------------------------------------------------------------
# Same setup
# ---------------------------------------------------------------------------

def _manifest(image="abc", mode="prefix", kv=11648, order="rr-first", epsilon="1.0"):
    return {"server_image": {"id": image}, "commit": "c1", "vllm_version": "0.15.1",
            "regime": {"kv_cache_tokens_min": kv}, "procedure": {"arm_order": order, "kv_reset": "8/8"},
            "routing": {"mode": mode, "bounded_load_epsilon": epsilon}, "workload": {"users": "20"}}


def test_the_two_arms_of_one_run_have_the_same_setup():
    assert setup_mismatches([_manifest(mode="round_robin"), _manifest(kv=11680, order="prefix-first")]) == {}


def test_other_differences_are_named(tmp_path, capsys):
    a, b = _manifest(), _manifest(image="def", epsilon="0.5")
    assert setup_mismatches([a, b]) == {"Ranvier image": ["abc", "def"], "routing bounded_load_epsilon": ["1.0", "0.5"]}
    paths = [_arm(tmp_path, "a", manifest=a), _arm(tmp_path, "b", manifest=b)]
    assert warn_on_workload_mismatch(paths) is False  # the workload is the same
    assert "Ranvier image: abc | def" in capsys.readouterr().err


def test_items_an_older_manifest_lacks_are_not_differences():
    old = _manifest()
    del old["procedure"]
    assert setup_mismatches([_manifest(), old]) == {}
    assert setup_mismatches([old, _manifest()]) == {}


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-v"]))
