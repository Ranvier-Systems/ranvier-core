#!/usr/bin/env python3
"""Unit tests for the load that locustfile_real.py puts on the two arms of an A/B.

An A/B is fair when both arms get the same prompts at the same times, and it says
something about real traffic when the prompts aren't copies of each other.

Needs Locust (skipped without it), but no cluster.
Run: python3 -m pytest tests/integration/test_locust_workload.py -v
"""

import collections
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import pytest  # noqa: E402

pytest.importorskip("locust")

import locustfile_real as load  # noqa: E402


@pytest.fixture(autouse=True)
def stress_workload(monkeypatch):
    monkeypatch.setattr(load, "PROMPT_FILE", "")
    monkeypatch.setattr(load, "PROMPT_DISTRIBUTION", "stress")
    monkeypatch.setattr(load, "_large_prefixes", [])
    load.initialize_large_prefixes()


def _prompts(monkeypatch, n=300, **settings):
    for name, value in settings.items():
        monkeypatch.setattr(load, name, value)
    return [load.next_prompt(str(i))[0] for i in range(n)]


def _shared(prompts):
    """The prompts that start with a shared prefix, as text."""
    return [str(p) for p in prompts if p[0]["role"] == "system"]


def _without_ids(prompts):
    return [re.sub(r"\[[0-9a-f]{16}\]", "", str(p)) for p in prompts]


def test_both_arms_get_the_same_prompts_but_no_blocks_of_each_other(monkeypatch):
    prefix = _prompts(monkeypatch, BENCHMARK_MODE="prefix")
    load.random.random()  # whatever else uses the generator must not matter
    baseline = _prompts(monkeypatch, BENCHMARK_MODE="least_loaded")
    assert _without_ids(prefix) == _without_ids(baseline)
    assert not set(_shared(prefix)) & set(_shared(baseline))


def test_no_request_with_a_shared_prefix_repeats_another(monkeypatch):
    shared = _shared(_prompts(monkeypatch, n=1000))
    assert len(shared) > 600 and len(set(shared)) == len(shared)
    # What the runs of 2026 sent, and what QUESTION_TOKENS=0 still sends:
    old = _shared(_prompts(monkeypatch, n=1000, QUESTION_TOKENS=0))
    assert len(set(old)) < len(old) / 2


def test_the_shared_prefix_comes_first(monkeypatch):
    # The unique text must not stand before anything that the cache could share.
    prompts = _prompts(monkeypatch)
    old = _prompts(monkeypatch, QUESTION_TOKENS=0)
    for new, plain in zip(prompts, old):
        assert new[:-1] == plain[:-1]
        assert new[-1]["content"].endswith(plain[-1]["content"])


def test_question_size(monkeypatch):
    plain = _prompts(monkeypatch, QUESTION_TOKENS=0)
    for size in (100, 300):
        longer = _prompts(monkeypatch, QUESTION_TOKENS=size)
        added = [load.estimate_tokens(a[-1]["content"]) - load.estimate_tokens(b[-1]["content"])
                 for a, b in zip(longer, plain) if a[0]["role"] == "system"]
        assert 0.8 * size < sum(added) / len(added) < 1.1 * size


def test_another_seed_is_another_workload(monkeypatch):
    first = _without_ids(_prompts(monkeypatch))
    monkeypatch.setattr(load, "_large_prefixes", [])
    monkeypatch.setattr(load, "PREFIX_SEED", 43)
    load.initialize_large_prefixes()
    second = _without_ids(_prompts(monkeypatch))
    assert sum(a == b for a, b in zip(first, second)) < 30


def test_prefix_skew(monkeypatch):
    prefixes = [(str(i), 0) for i in range(1, 51)]
    def share_of_the_first(skew):
        monkeypatch.setattr(load, "PREFIX_SKEW", skew)
        load.random.seed(1)
        return collections.Counter(load.pick_prefix(prefixes)[0] for _ in range(20000))["1"] / 20000
    assert share_of_the_first(0) == pytest.approx(1 / 50, abs=0.005)
    assert share_of_the_first(1) == pytest.approx(1 / sum(1 / i for i in range(1, 51)), abs=0.01)  # 22%


def test_arrivals_are_the_same_in_both_arms_and_keep_the_rate():
    def gaps(n=4000):
        schedule = load.ArrivalSchedule(20.0)
        times = [schedule.claim()[1] for _ in range(n)]
        return [b - a for a, b in zip(times, times[1:])]
    first, second = gaps(), gaps()
    assert first == pytest.approx(second, abs=1e-6)
    mean = sum(first) / len(first)
    assert mean == pytest.approx(1 / 20, rel=0.05)
    # Random arrivals (a Poisson process), not a steady beat: the gaps scatter as much as their mean
    assert (sum((g - mean) ** 2 for g in first) / len(first)) ** 0.5 == pytest.approx(mean, rel=0.1)


def test_lost_requests_are_the_slowest_ones():
    values = [float(v) for v in range(1, 100)]
    assert load._benchmark_stats._percentile(values, 0.99) < 100
    # One more request that never got an answer: the P99 is now the slowest answer there is
    assert load._benchmark_stats._percentile(values, 0.99, 1) >= load._benchmark_stats._percentile(values, 0.99)
    # With 2% lost, the P99 is a lost request, which has no time; the slowest known one stands for it
    assert load._benchmark_stats._percentile(values, 0.99, 2) == 99.0


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-v"]))
