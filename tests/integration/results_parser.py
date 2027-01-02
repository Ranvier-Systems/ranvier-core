#!/usr/bin/env python3
"""
Unified Benchmark Results Parser for Ranvier

Commands:
  parse      Parse a benchmark log file to CSV/JSON
  summary    Show human-readable summary of results
  compare    Compare two benchmark results (baseline vs new)
  aggregate  Aggregate N repeat runs (median/IQR + refuse-to-conclude verdict)
  export     Export results to different formats

Usage:
    # Parse a log file (auto-detects type)
    ./results_parser.py parse benchmark.log -o stats.csv

    # Show summary of results
    ./results_parser.py summary stats.csv
    ./results_parser.py summary benchmark.log

    # Compare two results
    ./results_parser.py compare baseline.csv optimized.csv

    # Export to different formats
    ./results_parser.py export stats.csv --format markdown
    ./results_parser.py export stats.csv --format json

Examples:
    # Parse real vLLM benchmark output
    ./results_parser.py parse benchmark-reports/20250117_prefix/benchmark.log

    # Quick comparison of A/B test results
    ./results_parser.py compare baseline/benchmark.log optimized/benchmark.log

    # Generate markdown table for documentation
    ./results_parser.py export stats.csv --format markdown > results.md
"""

import argparse
import csv
import json
import re
import statistics
import sys
from dataclasses import dataclass, field, asdict
from datetime import datetime
from pathlib import Path
from typing import Optional, Dict, Any, List


# =============================================================================
# Per-bucket reporting guards
# =============================================================================
# A first token this fast is not a model's answer (a fully cached 8B prompt takes
# 15 ms or more). Until 2026-12 this was 100 ms, which hid real cache hits.
TTFT_FLOOR_MS = 10.0
# A median of fewer samples than this, or a P99 of fewer than 1,000 (10 of them are
# slower), is shown but not compared.
MIN_BUCKET_SAMPLES = 10
MIN_P99_SAMPLES = 1000
# Below this baseline, an improvement-% computation divides by near-zero and
# produces nonsense, so it is not shown.
MIN_IMPROVEMENT_DENOMINATOR_MS = 50.0
# Percentages beyond this print as ">+1000%": the exact figure says nothing more.
IMPROVEMENT_CAP_PCT = 1000.0
# With more failed or incomplete requests than this, the TTFT percentiles cover
# only the requests that got through, and no verdict on them counts as reliable.
# bench.sh and locustfile_real.py use the same default.
MAX_BAD_REQUEST_RATE_PCT = 1.0
# vLLM counts a waiting request's tokens again on every scheduling attempt. Above
# this many lookups per prompt token, its hit rate weighs those requests heavily.
MAX_KV_LOOKUPS_PER_TOKEN = 1.5


# =============================================================================
# Data Classes
# =============================================================================

@dataclass
class BenchmarkResults:
    """Unified benchmark results structure."""
    # Metadata
    timestamp: str = ""
    source_file: str = ""
    benchmark_type: str = ""  # "mock" or "real"
    benchmark_mode: Optional[str] = None  # "prefix", "round_robin", etc.

    # TTFT percentiles. Since 2027-01 a lost request counts as the slowest one.
    p50_ttft_ms: Optional[float] = None
    p75_ttft_ms: Optional[float] = None
    p90_ttft_ms: Optional[float] = None
    p95_ttft_ms: Optional[float] = None
    p99_ttft_ms: Optional[float] = None
    ttft_mean_ms: Optional[float] = None
    ttft_large_prefix_mean_ms: Optional[float] = None
    ttft_large_prefix_p50_ms: Optional[float] = None
    # Whole reply, from the request (or from its due time, in an open loop)
    e2e_mean_ms: Optional[float] = None
    e2e_p50_ms: Optional[float] = None
    e2e_p95_ms: Optional[float] = None
    e2e_p99_ms: Optional[float] = None
    # "raw": exact percentiles over every TTFT sample (BENCHMARK_STATS_JSON).
    # "locust_table": Locust's approximated table, which rounds 1-10 s values
    # to 100 ms buckets — a ±50 ms floor on any P99 quoted from it.
    ttft_source: Optional[str] = None

    # Route-consistency metrics (real benchmarks only). cache_hits/misses and
    # cache_hit_rate_pct are the client-side SAME-BACKEND affinity proxy: a
    # "hit" is a request that landed on the same backend as the previous
    # request with that prefix. Random routing scores ~1/N here by
    # construction. The field names predate that understanding; every label
    # printed from them says "route consistency".
    cache_hits: Optional[int] = None
    cache_misses: Optional[int] = None
    cache_hit_rate_pct: Optional[float] = None
    # Real KV-cache signal: vLLM prefix_cache_hits/queries (token-level),
    # differenced over the run across the backends that expose them.
    kv_prefix_cache_hit_rate_pct: Optional[float] = None
    kv_prefix_cache_hits: Optional[float] = None
    kv_prefix_cache_queries: Optional[float] = None
    kv_prefix_cache_backends_scraped: Optional[int] = None
    # Share of prompt tokens served from the cache, each prompt counted once, and
    # how often vLLM looked each token up (above 1 when requests had to wait).
    kv_prompt_tokens_cached_pct: Optional[float] = None
    kv_lookups_per_prompt_token: Optional[float] = None
    ttft_cache_hit_p50_ms: Optional[float] = None
    ttft_cache_hit_p99_ms: Optional[float] = None
    ttft_cache_miss_p50_ms: Optional[float] = None
    ttft_cache_miss_p99_ms: Optional[float] = None
    ttft_improvement_pct: Optional[float] = None

    # Token throughput (real benchmarks only)
    total_prompt_tokens: Optional[int] = None
    total_completion_tokens: Optional[int] = None
    tokens_per_second: Optional[float] = None  # average of each request's own rate
    output_tokens_per_second: Optional[float] = None  # all requests together
    tpot_p50_ms: Optional[float] = None  # time per output token after the first
    tpot_p99_ms: Optional[float] = None
    unique_prefixes: Optional[int] = None

    # Ranvier overhead metrics (from Prometheus) - P50/P99 percentiles
    routing_latency_p50_ms: Optional[float] = None
    routing_latency_p99_ms: Optional[float] = None
    tokenization_latency_p50_ms: Optional[float] = None
    tokenization_latency_p99_ms: Optional[float] = None
    primary_tokenization_latency_p50_ms: Optional[float] = None
    primary_tokenization_latency_p99_ms: Optional[float] = None
    boundary_detection_latency_p50_ms: Optional[float] = None
    boundary_detection_latency_p99_ms: Optional[float] = None
    art_lookup_latency_p50_ms: Optional[float] = None
    art_lookup_latency_p99_ms: Optional[float] = None
    connect_latency_p50_ms: Optional[float] = None
    connect_latency_p99_ms: Optional[float] = None

    # Per-bucket TTFT (real benchmarks only)
    ttft_large_hit_p50_ms: Optional[float] = None
    ttft_large_hit_p99_ms: Optional[float] = None
    ttft_large_miss_p50_ms: Optional[float] = None
    ttft_large_miss_p99_ms: Optional[float] = None
    ttft_large_improvement_pct: Optional[float] = None
    ttft_large_total_count: Optional[int] = None
    ttft_large_hit_count: Optional[int] = None
    ttft_large_miss_count: Optional[int] = None
    ttft_xlarge_hit_p50_ms: Optional[float] = None
    ttft_xlarge_hit_p99_ms: Optional[float] = None
    ttft_xlarge_miss_p50_ms: Optional[float] = None
    ttft_xlarge_miss_p99_ms: Optional[float] = None
    ttft_xlarge_improvement_pct: Optional[float] = None
    ttft_xlarge_total_count: Optional[int] = None
    ttft_xlarge_hit_count: Optional[int] = None
    ttft_xlarge_miss_count: Optional[int] = None

    # Standard Locust metrics
    total_requests: int = 0
    failed_requests: int = 0      # Actual errors (non-2xx, timeouts, parse errors)
    incomplete_requests: int = 0  # Got HTTP 200 but terminated before TTFT recorded
    incomplete_rate_pct: float = 0.0
    killed_in_flight: Optional[int] = None    # still running at the end; not in total_requests
    offered_rate_rps: Optional[float] = None  # open loop (bench.sh --rate); None in a closed one
    late_starts: Optional[int] = None         # open loop: started late, all users were busy
    failure_rate_pct: float = 0.0
    # Failed or incomplete requests in percent of all, by the client's count or by
    # Ranvier's own (http_requests_failed), whichever is higher. The client before
    # 2026-12 counted Ranvier's error events as fast successes; Ranvier never did.
    bad_request_rate_pct: Optional[float] = None
    server_requests_total: Optional[int] = None
    server_requests_failed: Optional[int] = None
    avg_response_time_ms: Optional[float] = None
    requests_per_sec: float = 0.0

    # Prometheus routing counters (scraped at end-of-run from prometheus_metrics.txt
    # in the report dir). load_aware_fallbacks_total is the single counter that
    # distinguishes affinity-thrashing from other routing regressions; see
    # .dev-context/investigation-289-routing-regression.md.
    load_aware_fallbacks_total: Optional[int] = None
    # Cache-residency downgrades (#527): ART hits abandoned because the owning
    # backend's gossiped KV-cache residency fell below threshold. This is a
    # SECOND diversion mechanism distinct from load-aware fallbacks; a high
    # value here means residency routing (not load-aware) is breaking affinity.
    residency_route_downgrades_total: Optional[int] = None
    # Residency-signal health (#527): proves the feature is *live* vs merely
    # not-firing. A residency benchmark that shows 0 downgrades is meaningless
    # unless these confirm the signal is flowing. cache_states_received_total>0
    # and residency_cache_size>0 mean gossip + per-shard cache are populated; a
    # 0-downgrade run with healthy signal just means cache never crossed the
    # residency threshold (i.e. no cache pressure). Names verified at
    # gossip_service.cpp:123-126 and router_service.cpp:1748.
    cache_states_sent_total: Optional[int] = None
    cache_states_received_total: Optional[int] = None
    residency_cache_size: Optional[int] = None
    # Native KV-event subscriber counters (BACKLOG §20.1 P0.1; "router_native_*"
    # in router_service.cpp). kv_ops is the liveness signal: 0 on a run whose
    # manifest says kv_events_enabled=true means the ZMQ stream never connected
    # and the arm measured probabilistic residency after all. verified_hits /
    # verified_evictions are ART hits the stream confirmed resident / absent;
    # routes_materialized are PUSH routes learned from BlockStored; stream_resets
    # are sequence gaps that wiped a backend's ledger (replay off or failed).
    native_kv_ops_total: Optional[int] = None
    native_verified_hits_total: Optional[int] = None
    native_verified_evictions_total: Optional[int] = None
    native_verified_depth_skips_total: Optional[int] = None
    native_holder_redirects_total: Optional[int] = None
    native_verified_cold_honored_total: Optional[int] = None
    native_routes_materialized_total: Optional[int] = None
    native_stream_resets_total: Optional[int] = None
    # stream_completes: streams seen from publisher sequence 0 (absence trusted);
    # absence_untrusted: hits absent from the index of a fresh but incomplete
    # stream (after a reset or a trimmed backfill), decided by the gossip gate.
    native_stream_completes_total: Optional[int] = None
    native_absence_untrusted_total: Optional[int] = None
    # routing_key_matches: native UPSERTs that landed on a key the router
    # looked up (BACKLOG §29). 0 with kv_ops flowing means Ranvier and vLLM
    # tokenize differently and every other native counter reads learned-route
    # entries, not the backends' caches. None on images before the counter.
    native_routing_key_matches_total: Optional[int] = None
    # Replication by diversion (BACKLOG §28, "router_replica_*"; nonzero only
    # with routing.replication.max_holders >= 1 and the stream on).
    # replica_dispatches: over-allowance ART hits served by a verified holder
    # other than the home; replica_designations: hits sent to the probe-order
    # designated replica; replica_holders_saturated: hits at the holder cap with
    # every holder over allowance, kept on the least-loaded holder.
    replica_dispatches_total: Optional[int] = None
    replica_designations_total: Optional[int] = None
    replica_holders_saturated_total: Optional[int] = None
    # Alignment probe (BACKLOG §30, "router_native_*_backends" gauges on each
    # node's shard 0): backends by latest verdict at the end of the arm, summed
    # over nodes (each node probes every backend, so 8 backends x 3 nodes = 24).
    # misaligned > 0 means those backends' streams can never match a routing
    # key; quarantined counts the ones routed as stream-off because of it.
    native_aligned_backends: Optional[int] = None
    native_misaligned_backends: Optional[int] = None
    native_unsupported_backends: Optional[int] = None
    native_quarantined_backends: Optional[int] = None
    # Per-backend request distribution — printed as a sorted list so prefix-
    # concentration hot-spotting shows up directly in the comparison output.
    # Aggregated across ALL ranvier nodes (see parse_prometheus_report).
    backend_active_requests: Optional[Dict[str, float]] = None
    # Gini coefficient of that distribution: 0 = perfectly even, →1 = concentrated.
    # A high Gini on a uniform workload is the prefix-concentration hot-spot signal;
    # promoted to a first-class field so it flows to CSV/JSON and aggregation.
    backend_request_gini: Optional[float] = None
    # Number of ranvier nodes whose /metrics were actually scraped and merged.
    # Effectively 1 before the 3-node scrape fix; surfaced so a partial capture
    # is visible instead of silently undercounting the cluster.
    prometheus_nodes_scraped: Optional[int] = None
    # True when the counters cover the measured run only (start snapshots of every
    # node); False when they also cover the warm-up.
    counters_differenced: Optional[bool] = None

    # Validation
    sync_errors: int = 0
    validation_passed: bool = False
    p99_threshold_ms: Optional[float] = None

    def to_dict(self) -> Dict[str, Any]:
        """Convert to dictionary, filtering None values optionally."""
        return asdict(self)

    def to_csv_row(self) -> Dict[str, Any]:
        """Convert to CSV-friendly dictionary.

        Nested dict fields (e.g. backend_active_requests) are serialized as
        compact JSON so a single CSV row can survive a round trip without
        flattening the per-backend keys into columns.
        """
        row = {}
        for k, v in asdict(self).items():
            if v is None:
                row[k] = ""
            elif isinstance(v, dict):
                row[k] = json.dumps(v, sort_keys=True)
            else:
                row[k] = v
        return row


# =============================================================================
# Parsers
# =============================================================================

def detect_benchmark_type(content: str) -> str:
    """Auto-detect whether this is a mock or real vLLM benchmark."""
    # Real benchmarks have cache hit/miss tracking from locustfile_real.py
    if "Cache HIT" in content or "Cache MISS" in content:
        return "real"
    if "Route-consistent" in content or "route_consistency_pct" in content:
        return "real"
    if "cache_hit_rate" in content.lower():
        return "real"
    # Note: BENCHMARK_STATS_JSON is emitted by both mock and real locustfiles,
    # so it is not a reliable signal for benchmark type.
    # Default to mock (simpler format)
    return "mock"


def parse_ttft_percentiles(content: str) -> Dict[str, Optional[float]]:
    """Parse TTFT percentile table from Locust output."""
    results = {
        "p50_ttft_ms": None,
        "p75_ttft_ms": None,
        "p90_ttft_ms": None,
        "p95_ttft_ms": None,
        "p99_ttft_ms": None,
    }

    # Pattern: GET      TTFT (Time To First Token)    55     57     58     58     61     64     67     68     72     72     72    422
    # Groups map to: 50%, 66%, 75%, 80%, 90%, 95%, 98%, 99%, 99.9%, 99.99%, 100%
    ttft_pattern = r"GET\s+TTFT \(Time To First Token\)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)"
    match = re.search(ttft_pattern, content)
    if match:
        results["p50_ttft_ms"] = float(match.group(1))
        results["p75_ttft_ms"] = float(match.group(3))
        results["p90_ttft_ms"] = float(match.group(5))
        results["p95_ttft_ms"] = float(match.group(6))
        results["p99_ttft_ms"] = float(match.group(8))

    return results


def parse_cache_ttft(content: str) -> Dict[str, Optional[float]]:
    """Parse cache-specific TTFT metrics."""
    results = {
        "ttft_cache_hit_p50_ms": None,
        "ttft_cache_hit_p99_ms": None,
        "ttft_cache_miss_p50_ms": None,
        "ttft_cache_miss_p99_ms": None,
    }

    # Cache hit pattern
    cache_hit_pattern = r"GET\s+TTFT \((?:Cache HIT|Route-consistent)\)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)"
    hit_match = re.search(cache_hit_pattern, content)
    if hit_match:
        results["ttft_cache_hit_p50_ms"] = float(hit_match.group(1))
        results["ttft_cache_hit_p99_ms"] = float(hit_match.group(8))

    # Cache miss pattern
    cache_miss_pattern = r"GET\s+TTFT \((?:Cache MISS|Route-changed)\)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)"
    miss_match = re.search(cache_miss_pattern, content)
    if miss_match:
        results["ttft_cache_miss_p50_ms"] = float(miss_match.group(1))
        results["ttft_cache_miss_p99_ms"] = float(miss_match.group(8))

    return results


# Stats copied from the client's JSON into the field of the same name.
_PLAIN_JSON_KEYS = ("kv_prompt_tokens_cached_pct", "kv_lookups_per_prompt_token",
                    "output_tokens_per_second", "tpot_p50_ms", "tpot_p99_ms",
                    "bad_request_rate_pct",
                    "ttft_mean_ms", "ttft_large_prefix_mean_ms", "ttft_large_prefix_p50_ms",
                    "e2e_mean_ms", "e2e_p50_ms", "e2e_p95_ms", "e2e_p99_ms",
                    "killed_in_flight", "offered_rate_rps", "late_starts")


def parse_json_stats(content: str) -> Dict[str, Any]:
    """Parse JSON stats block from locustfile_real.py output."""
    results = {}

    # Find the JSON object after BENCHMARK_STATS_JSON:
    # Handle nested objects by finding balanced braces
    json_start = content.find("BENCHMARK_STATS_JSON:")
    if json_start == -1:
        return results

    json_start = content.find("{", json_start)
    if json_start == -1:
        return results

    # Find matching closing brace
    depth = 0
    json_end = json_start
    for i, char in enumerate(content[json_start:]):
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                json_end = json_start + i + 1
                break

    try:
        stats = json.loads(content[json_start:json_end])

        # Core metrics
        results["cache_hits"] = stats.get("cache_hits")
        results["cache_misses"] = stats.get("cache_misses")
        # route_consistency_pct is the honest name; cache_hit_rate_pct is what
        # logs written before 2026-09-30 carry for the same number.
        results["cache_hit_rate_pct"] = stats.get("route_consistency_pct", stats.get("cache_hit_rate_pct"))
        results["ttft_improvement_pct"] = stats.get("ttft_improvement_pct")
        for key in ("ttft_p50_ms", "ttft_p90_ms", "ttft_p95_ms", "ttft_p99_ms",
                    "kv_prefix_cache_hit_rate_pct", "kv_prefix_cache_hits",
                    "kv_prefix_cache_queries", "kv_prefix_cache_backends_scraped") + _PLAIN_JSON_KEYS:
            results[key] = stats.get(key)
        results["total_prompt_tokens"] = stats.get("total_prompt_tokens")
        results["total_completion_tokens"] = stats.get("total_completion_tokens")
        results["tokens_per_second"] = stats.get("tokens_per_second")
        results["unique_prefixes"] = stats.get("unique_prefixes")

        # Ranvier overhead metrics (P50/P99 percentiles)
        results["routing_latency_p50_ms"] = stats.get("routing_latency_p50_ms")
        results["routing_latency_p99_ms"] = stats.get("routing_latency_p99_ms")
        results["tokenization_latency_p50_ms"] = stats.get("tokenization_latency_p50_ms")
        results["tokenization_latency_p99_ms"] = stats.get("tokenization_latency_p99_ms")
        results["primary_tokenization_latency_p50_ms"] = stats.get("primary_tokenization_latency_p50_ms")
        results["primary_tokenization_latency_p99_ms"] = stats.get("primary_tokenization_latency_p99_ms")
        results["boundary_detection_latency_p50_ms"] = stats.get("boundary_detection_latency_p50_ms")
        results["boundary_detection_latency_p99_ms"] = stats.get("boundary_detection_latency_p99_ms")
        results["art_lookup_latency_p50_ms"] = stats.get("art_lookup_latency_p50_ms")
        results["art_lookup_latency_p99_ms"] = stats.get("art_lookup_latency_p99_ms")
        results["connect_latency_p50_ms"] = stats.get("connect_latency_p50_ms")
        results["connect_latency_p99_ms"] = stats.get("connect_latency_p99_ms")

        # Request counts
        results["total_requests"] = stats.get("total_requests")
        results["failed_requests"] = stats.get("failed_requests")
        results["incomplete_requests"] = stats.get("incomplete_requests")
        results["incomplete_rate_pct"] = stats.get("incomplete_rate_pct")

        # TTFT stats from JSON (more accurate)
        if stats.get("ttft_cache_hit_p50_ms"):
            results["ttft_cache_hit_p50_ms"] = stats["ttft_cache_hit_p50_ms"]
        if stats.get("ttft_cache_hit_p99_ms"):
            results["ttft_cache_hit_p99_ms"] = stats["ttft_cache_hit_p99_ms"]
        if stats.get("ttft_cache_miss_p50_ms"):
            results["ttft_cache_miss_p50_ms"] = stats["ttft_cache_miss_p50_ms"]
        if stats.get("ttft_cache_miss_p99_ms"):
            results["ttft_cache_miss_p99_ms"] = stats["ttft_cache_miss_p99_ms"]

        # Per-bucket stats
        bucket_stats = stats.get("bucket_stats", {})
        for bucket_name in ["large", "xlarge"]:
            if bucket_name in bucket_stats:
                b = bucket_stats[bucket_name]
                if bucket_name == "large":
                    results["ttft_large_hit_p50_ms"] = b.get("cache_hit_ttft_p50_ms")
                    results["ttft_large_hit_p99_ms"] = b.get("cache_hit_ttft_p99_ms")
                    results["ttft_large_miss_p50_ms"] = b.get("cache_miss_ttft_p50_ms")
                    results["ttft_large_miss_p99_ms"] = b.get("cache_miss_ttft_p99_ms")
                    results["ttft_large_improvement_pct"] = b.get("ttft_improvement_pct")
                    results["ttft_large_total_count"] = b.get("requests")
                    results["ttft_large_hit_count"] = b.get("cache_hit_count")
                    results["ttft_large_miss_count"] = b.get("cache_miss_count")
                elif bucket_name == "xlarge":
                    results["ttft_xlarge_hit_p50_ms"] = b.get("cache_hit_ttft_p50_ms")
                    results["ttft_xlarge_hit_p99_ms"] = b.get("cache_hit_ttft_p99_ms")
                    results["ttft_xlarge_miss_p50_ms"] = b.get("cache_miss_ttft_p50_ms")
                    results["ttft_xlarge_miss_p99_ms"] = b.get("cache_miss_ttft_p99_ms")
                    results["ttft_xlarge_improvement_pct"] = b.get("ttft_improvement_pct")
                    results["ttft_xlarge_total_count"] = b.get("requests")
                    results["ttft_xlarge_hit_count"] = b.get("cache_hit_count")
                    results["ttft_xlarge_miss_count"] = b.get("cache_miss_count")

    except json.JSONDecodeError:
        pass

    return results


def parse_cache_stats_text(content: str) -> Dict[str, Any]:
    """Parse cache statistics from human-readable text output."""
    results = {}

    # Cache Hits: 5393
    hits_match = re.search(r"(?:Cache Hits|Route-consistent):\s*(\d+)", content)
    if hits_match:
        results["cache_hits"] = int(hits_match.group(1))

    # Cache Misses: 117
    misses_match = re.search(r"(?:Cache Misses|Route changed / first seen):\s*(\d+)", content)
    if misses_match:
        results["cache_misses"] = int(misses_match.group(1))

    # Cache Hit Rate: 97.9%
    # Lookbehind keeps "KV Prefix-Cache Hit Rate:" from matching as the affinity rate.
    rate_match = re.search(r"(?<![-\w])(?:Cache Hit Rate|Route Consistency):\s*([0-9.]+)%", content)
    if rate_match:
        results["cache_hit_rate_pct"] = float(rate_match.group(1))

    # Unique Prefixes: 117
    prefixes_match = re.search(r"Unique Prefixes:\s*(\d+)", content)
    if prefixes_match:
        results["unique_prefixes"] = int(prefixes_match.group(1))

    # TTFT Improvement: -13.2% (from TTFT Comparison section)
    improvement_match = re.search(r"TTFT Improvement:\s*(-?[0-9.]+)%", content)
    if improvement_match:
        results["ttft_improvement_pct"] = float(improvement_match.group(1))

    # Cache Hit P50: 459.9ms
    hit_p50_match = re.search(r"(?:Cache Hit|Route-consistent) P50:\s*([0-9.]+)ms", content)
    if hit_p50_match:
        results["ttft_cache_hit_p50_ms"] = float(hit_p50_match.group(1))

    # Cache Hit P99: 607.4ms
    hit_p99_match = re.search(r"(?:Cache Hit|Route-consistent) P99:\s*([0-9.]+)ms", content)
    if hit_p99_match:
        results["ttft_cache_hit_p99_ms"] = float(hit_p99_match.group(1))

    # Cache Miss P50: 406.3ms
    miss_p50_match = re.search(r"(?:Cache Miss|Route-changed) P50:\s*([0-9.]+)ms", content)
    if miss_p50_match:
        results["ttft_cache_miss_p50_ms"] = float(miss_p50_match.group(1))

    # Cache Miss P99: 1040.7ms
    miss_p99_match = re.search(r"(?:Cache Miss|Route-changed) P99:\s*([0-9.]+)ms", content)
    if miss_p99_match:
        results["ttft_cache_miss_p99_ms"] = float(miss_p99_match.group(1))

    return results


def parse_bucket_ttft(content: str) -> Dict[str, Any]:
    """Parse per-bucket TTFT from the benchmark summary table.

    Example table (raw output):
      Bucket         Reqs        P50        P99    Hit P50   Miss P50    Improv%
      --------------------------------------------------------------------
      large          1818    460.1ms    509.0ms    460.1ms    562.1ms      18.2%
      xlarge         2210    514.8ms    623.7ms    514.7ms    691.2ms      25.5%

    Example with logger prefix:
      [2026-01-18 02:16:06,560] 5b62eb0e5595/INFO/locustfile_real:   large          1818    460.1ms    509.0ms    460.1ms    562.1ms      18.2%
    """
    results = {}

    # Pattern for bucket row: bucket_name  reqs  p50  p99  hit_p50  miss_p50  improvement
    # Don't anchor to start of line - log lines may have logger prefix
    # Match: (large|xlarge) followed by digits (reqs), then ms values, then percentage
    # Values may be actual numbers or "N/A"
    bucket_pattern = r"\b(large|xlarge)\s+(\d+)\s+([0-9.]+ms|N/A)\s+([0-9.]+ms|N/A)\s+([0-9.]+ms|N/A)\s+([0-9.]+ms|N/A)\s+(-?[0-9.]+%|N/A)"

    for line in content.split("\n"):
        match = re.search(bucket_pattern, line)
        if match:
            bucket = match.group(1)
            # Groups: 1=bucket, 2=reqs, 3=p50, 4=p99, 5=hit_p50, 6=miss_p50, 7=improvement

            total_count = int(match.group(2))

            # Parse hit_p50 (group 5)
            hit_p50_str = match.group(5)
            hit_p50 = float(hit_p50_str.replace("ms", "")) if hit_p50_str != "N/A" else None

            # Parse miss_p50 (group 6)
            miss_p50_str = match.group(6)
            miss_p50 = float(miss_p50_str.replace("ms", "")) if miss_p50_str != "N/A" else None

            # Parse improvement (group 7)
            improv_str = match.group(7)
            improvement = float(improv_str.replace("%", "")) if improv_str != "N/A" else None

            if bucket == "large":
                results["ttft_large_hit_p50_ms"] = hit_p50
                results["ttft_large_miss_p50_ms"] = miss_p50
                results["ttft_large_improvement_pct"] = improvement
                results["ttft_large_total_count"] = total_count
            elif bucket == "xlarge":
                results["ttft_xlarge_hit_p50_ms"] = hit_p50
                results["ttft_xlarge_miss_p50_ms"] = miss_p50
                results["ttft_xlarge_improvement_pct"] = improvement
                results["ttft_xlarge_total_count"] = total_count

    # Also parse the highlighted summary lines for large/xlarge improvements
    # Example: "Large Prefix (2000-4000 tokens) TTFT Improvement: 18.2%"
    large_improv_match = re.search(r"Large Prefix.*TTFT Improvement:\s*(-?[0-9.]+)%", content)
    if large_improv_match and not results.get("ttft_large_improvement_pct"):
        results["ttft_large_improvement_pct"] = float(large_improv_match.group(1))

    xlarge_improv_match = re.search(r"XLarge Prefix.*TTFT Improvement:\s*(-?[0-9.]+)%", content)
    if xlarge_improv_match and not results.get("ttft_xlarge_improvement_pct"):
        results["ttft_xlarge_improvement_pct"] = float(xlarge_improv_match.group(1))

    return results


def parse_aggregated_stats(content: str) -> Dict[str, Any]:
    """Parse Locust aggregated statistics.

    The "Aggregated" row counts HTTP requests only: the locustfiles log their
    derived rows (TTFT, per-bucket TTFT, Tokens/Second) straight to those rows
    via record_derived_sample, never through events.request. Logs written
    before 2026-09-30 have a row inflated by those samples (~6x real workload,
    2x mock).

    Example formats:
      Standard:   Aggregated    1263  282(22.33%) |     38       0      72     53 |    3.09        0.69
      With 0%:    Aggregated    5510    0(0.00%)  |     58      31     124    148 |    9.18        3.71
      Logger:     [timestamp] .../INFO/...: Aggregated    5510    0(0.00%) ...
    """
    results = {
        "total_requests": 0,
        "failed_requests": 0,
        "failure_rate_pct": 0.0,
        "avg_response_time_ms": None,
        "requests_per_sec": 0.0,
    }

    # Pattern: Aggregated    1263  282(22.33%) |     38       0      72     53 |    3.09        0.69
    # Don't anchor - may have logger prefix
    agg_pattern = r"Aggregated\s+(\d+)\s+(\d+)\(([0-9.]+)%\)\s+\|\s+(\d+)"
    match = re.search(agg_pattern, content)
    if match:
        results["total_requests"] = int(match.group(1))
        results["failed_requests"] = int(match.group(2))
        results["failure_rate_pct"] = float(match.group(3))
        results["avg_response_time_ms"] = float(match.group(4))

    # Parse requests per second from aggregated line
    # Use last occurrence (final stats, not intermediate)
    for line in content.split("\n"):
        line = line.rstrip()  # Remove trailing \r and whitespace
        if "Aggregated" in line:
            # Try to find RPS at end of line after the last pipe
            rps_match = re.search(r"\|\s+([0-9.]+)\s+[0-9.]+$", line)
            if rps_match:
                results["requests_per_sec"] = float(rps_match.group(1))
            # Don't break - use last Aggregated line (final stats)

    # If we didn't find aggregated stats, try alternative formats
    if results["total_requests"] == 0:
        # Try parsing from custom summary output
        # Total Requests: 5510
        total_match = re.search(r"Total Requests:\s*(\d+)", content)
        if total_match:
            results["total_requests"] = int(total_match.group(1))

        # Failed (errors): 0
        failed_match = re.search(r"Failed \(errors\):\s*(\d+)", content)
        if failed_match:
            results["failed_requests"] = int(failed_match.group(1))

        # Incomplete (timeout): 0
        incomplete_match = re.search(r"Incomplete \(timeout\):\s*(\d+)", content)
        if incomplete_match:
            results["incomplete_requests"] = int(incomplete_match.group(1))

        # Calculate failure rate and incomplete rate
        if results["total_requests"] > 0:
            results["failure_rate_pct"] = (results["failed_requests"] / results["total_requests"]) * 100
            results["incomplete_rate_pct"] = (results.get("incomplete_requests", 0) / results["total_requests"]) * 100

        # Requests/Second: 9.18
        rps_match = re.search(r"Requests/Second:\s*([0-9.]+)", content)
        if rps_match:
            results["requests_per_sec"] = float(rps_match.group(1))

    # Also try to get total from benchmark stats
    if results["total_requests"] == 0:
        # From BENCHMARK_STATS_JSON or similar
        json_pattern = r'"total_requests":\s*(\d+)'
        json_match = re.search(json_pattern, content)
        if json_match:
            results["total_requests"] = int(json_match.group(1))

    return results


# Prometheus counter / gauge names verified against src/metrics_service.hpp:
#   - "routing_load_aware_fallbacks_total" : counter (metrics_service.hpp:123)
#   - "backend_active_requests"            : per-backend gauge labelled by backend_id
#                                            (metrics_service.hpp:999, label backend_id=...)
# Both are exposed in the "ranvier" metric group; Prometheus serializes the group
# name as a prefix.
#
# IMPORTANT — Seastar is shard-per-core, and its Prometheus protocol emits one
# series PER SHARD with a `shard="N"` label, e.g.:
#   ranvier_routing_load_aware_fallbacks_total{shard="0"} 1234
#   ranvier_routing_load_aware_fallbacks_total{shard="1"} 1190
#   ranvier_backend_active_requests{shard="0",backend_id="3"} 5
# so we must (a) tolerate an optional label block after the metric name and
# (b) SUM across shards (counters) / aggregate per backend_id (gauges). The
# label order is not guaranteed, hence the permissive `{...}` matching.
#
# A per-backend `requests_routed_total` counter does NOT currently exist; the
# closest signal is `ranvier_backend_active_requests` (instantaneous in-flight
# count) and the per-backend latency histogram count
# (`ranvier_backend_latency_seconds_count{backend_id=...}`), which we scrape as
# a cheap approximation of "requests dispatched per backend." Mark these as
# verified-via-source if the user asks.
#
# Seastar's Prometheus exposition prepends "seastar_" to the group name, so the
# wire names are actually "seastar_ranvier_<metric>". We match an OPTIONAL
# "seastar_" prefix so the parser works against both the raw /metrics dump and
# any pre-stripped variant.
_PROM_FALLBACK_RE = re.compile(
    r"^(?:seastar_)?ranvier_routing_load_aware_fallbacks_total(?:\{[^}]*\})?\s+([0-9.eE+-]+)"
)
# Every request Ranvier received, and those it could not complete.
_PROM_HTTP_RES = {
    "server_requests_total": re.compile(
        r"^(?:seastar_)?ranvier_http_requests_total(?:\{[^}]*\})?\s+([0-9.eE+-]+)"),
    "server_requests_failed": re.compile(
        r"^(?:seastar_)?ranvier_http_requests_failed(?:\{[^}]*\})?\s+([0-9.eE+-]+)"),
}
# Cache-residency downgrade counter (#527), verified at router_service.cpp:1742
# (make_counter "router_residency_route_downgrades_total", "ranvier" group).
_PROM_RESIDENCY_RE = re.compile(
    r"^(?:seastar_)?ranvier_router_residency_route_downgrades_total(?:\{[^}]*\})?\s+([0-9.eE+-]+)"
)
# Residency-signal health (#527): proves the feature is live even when downgrades=0.
# gossip counters verified at gossip_service.cpp:123-126; gauge at router_service.cpp:1748.
_PROM_CACHE_STATES_SENT_RE = re.compile(
    r"^(?:seastar_)?ranvier_gossip_cache_states_sent_total(?:\{[^}]*\})?\s+([0-9.eE+-]+)"
)
_PROM_CACHE_STATES_RECV_RE = re.compile(
    r"^(?:seastar_)?ranvier_gossip_cache_states_received_total(?:\{[^}]*\})?\s+([0-9.eE+-]+)"
)
_PROM_RESIDENCY_CACHE_SIZE_RE = re.compile(
    r"^(?:seastar_)?ranvier_router_residency_cache_size(?:\{[^}]*\})?\s+([0-9.eE+-]+)"
)
# Native KV-event subscriber counters (router_service.cpp make_counter
# "router_native_*", "ranvier" group; per-shard series summed like the others).
_NATIVE_KEYS = (
    "native_kv_ops_total",
    "native_verified_hits_total",
    "native_verified_evictions_total",
    "native_verified_depth_skips_total",
    "native_holder_redirects_total",
    "native_verified_cold_honored_total",
    "native_routes_materialized_total",
    "native_stream_resets_total",
    "native_stream_completes_total",
    "native_absence_untrusted_total",
    "native_routing_key_matches_total",
)
# Replication-by-diversion counters (router_service.cpp "router_replica_*").
_REPLICA_KEYS = (
    "replica_dispatches_total",
    "replica_designations_total",
    "replica_holders_saturated_total",
)
# Alignment-probe gauges (alignment_prober.cpp, BACKLOG §30). Gauges, so they
# are read from the end-of-arm dump and never differenced against the start.
_ALIGNMENT_KEYS = (
    "native_aligned_backends",
    "native_misaligned_backends",
    "native_unsupported_backends",
    "native_quarantined_backends",
)
_PROM_NATIVE_RES = {
    k: re.compile(r"^(?:seastar_)?ranvier_router_" + k + r"(?:\{[^}]*\})?\s+([0-9.eE+-]+)")
    for k in _NATIVE_KEYS + _REPLICA_KEYS + _ALIGNMENT_KEYS
}
# NOTE: backend_active_requests is an instantaneous gauge — it reads ~0 when
# scraped after traffic has drained at end-of-run, so it is a poor distribution
# signal. The cumulative histogram count below is preferred (see caller).
_PROM_BACKEND_ACTIVE_RE = re.compile(
    r'^(?:seastar_)?ranvier_backend_active_requests\{[^}]*backend_id="([^"]+)"[^}]*\}\s+([0-9.eE+-]+)'
)
_PROM_BACKEND_HIST_COUNT_RE = re.compile(
    r'^(?:seastar_)?ranvier_backend_latency_seconds_count\{[^}]*backend_id="([^"]+)"[^}]*\}\s+([0-9.eE+-]+)'
)


def parse_prometheus_dump(prom_path: str) -> Dict[str, Any]:
    """Scrape routing counters from a Prometheus text exposition dump.

    Expected file: the body of an HTTP GET against the Ranvier /metrics endpoint
    captured at end-of-run. See bench.sh for the curl invocation. Missing file
    is non-fatal — returns an empty dict and the caller leaves the fields as
    None so the comparison output makes the absence visible.

    Seastar emits per-shard series; counters are summed across shards and
    per-backend gauges are summed per backend_id.
    """
    out: Dict[str, Any] = {}
    try:
        with open(prom_path, "r") as f:
            content = f.read()
    except (FileNotFoundError, IsADirectoryError, PermissionError):
        return out

    fallbacks: Optional[float] = None  # summed across shards
    residency: Optional[float] = None  # summed across shards
    cs_sent: Optional[float] = None    # summed across shards
    cs_recv: Optional[float] = None    # summed across shards
    res_cache_size: Optional[float] = None  # max across shards (per-shard gauge)
    native: Dict[str, float] = {}      # native KV-event and request counters, summed across shards
    active: Dict[str, float] = {}      # summed per backend_id across shards
    routed_total: Dict[str, float] = {}
    for line in content.splitlines():
        if not line or line.startswith("#"):
            continue
        if "_native_" in line or "_replica_" in line or "_http_requests_" in line:
            for key, rx in (_PROM_HTTP_RES if "_http_" in line else _PROM_NATIVE_RES).items():
                m = rx.match(line)
                if m:
                    try:
                        native[key] = native.get(key, 0.0) + float(m.group(1))
                    except ValueError:
                        pass
                    break
            continue
        m = _PROM_FALLBACK_RE.match(line)
        if m:
            try:
                fallbacks = (fallbacks or 0.0) + float(m.group(1))
            except ValueError:
                pass
            continue
        m = _PROM_RESIDENCY_RE.match(line)
        if m:
            try:
                residency = (residency or 0.0) + float(m.group(1))
            except ValueError:
                pass
            continue
        m = _PROM_CACHE_STATES_SENT_RE.match(line)
        if m:
            try:
                cs_sent = (cs_sent or 0.0) + float(m.group(1))
            except ValueError:
                pass
            continue
        m = _PROM_CACHE_STATES_RECV_RE.match(line)
        if m:
            try:
                cs_recv = (cs_recv or 0.0) + float(m.group(1))
            except ValueError:
                pass
            continue
        m = _PROM_RESIDENCY_CACHE_SIZE_RE.match(line)
        if m:
            try:
                # Per-shard gauge ("backends tracked"); take the max as the
                # representative coverage rather than summing across shards.
                v = float(m.group(1))
                res_cache_size = v if res_cache_size is None else max(res_cache_size, v)
            except ValueError:
                pass
            continue
        m = _PROM_BACKEND_ACTIVE_RE.match(line)
        if m:
            try:
                active[m.group(1)] = active.get(m.group(1), 0.0) + float(m.group(2))
            except ValueError:
                pass
            continue
        m = _PROM_BACKEND_HIST_COUNT_RE.match(line)
        if m:
            try:
                routed_total[m.group(1)] = routed_total.get(m.group(1), 0.0) + float(m.group(2))
            except ValueError:
                pass
            continue

    if fallbacks is not None:
        out["load_aware_fallbacks_total"] = int(fallbacks)
    if residency is not None:
        out["residency_route_downgrades_total"] = int(residency)
    if cs_sent is not None:
        out["cache_states_sent_total"] = int(cs_sent)
    if cs_recv is not None:
        out["cache_states_received_total"] = int(cs_recv)
    if res_cache_size is not None:
        out["residency_cache_size"] = int(res_cache_size)
    for key, val in native.items():
        out[key] = int(val)
    if active:
        out["backend_active_requests"] = active
    if routed_total:
        # Returned alongside to enrich the per-backend distribution block.
        out["backend_routed_total"] = routed_total
    return out


def _gini_coefficient(values: List[float]) -> Optional[float]:
    """Gini of a non-negative distribution: 0 = perfectly even, →1 = concentrated.

    None if there are no values; 0.0 if every value is zero (an idle/undrained
    scrape). Used as the per-backend prefix-concentration hot-spot signal.
    """
    xs = [float(v) for v in values if v is not None and v >= 0]
    n = len(xs)
    if n == 0:
        return None
    total = sum(xs)
    if total == 0:
        return 0.0
    xs.sort()
    cum = sum((i + 1) * v for i, v in enumerate(xs))
    return (2.0 * cum) / (n * total) - (n + 1.0) / n


def _start_snapshot_for(end_file: Path) -> Dict[str, Any]:
    """Parsed start-of-run dump matching an end dump's node index, or {} if none."""
    m = re.search(r"prometheus_metrics_node(\d+)\.txt$", end_file.name)
    if not m:
        return {}
    start_file = end_file.with_name(f"prometheus_metrics_start_node{m.group(1)}.txt")
    if not start_file.exists():
        return {}
    return parse_prometheus_dump(str(start_file)) or {}


def parse_prometheus_report(report_dir: str) -> Dict[str, Any]:
    """Aggregate /metrics across ALL ranvier nodes in a report dir.

    Prefers the per-node dumps (`prometheus_metrics_node*.txt`, written by
    bench.sh's fixed scrape loop); falls back to a single `prometheus_metrics.txt`
    for older or one-node runs. Scalar counters are summed across nodes, per-backend
    dicts merged per backend_id, `residency_cache_size` taken as the max, and the
    number of nodes actually scraped is recorded so a partial capture is visible.

    When bench.sh also left start-of-run snapshots (`prometheus_metrics_start_node{N}.txt`,
    taken after warm-up, before the main locust run), counters are DIFFERENCED
    against them per node, so fallbacks/downgrades/routed counts cover the main
    run only instead of everything since the arm's Ranvier start. Gauges are
    taken from the end dump as before. `counters_differenced` records which case
    applied so a report mixing the two is visible.
    """
    d = Path(report_dir)
    node_files = sorted(d.glob("prometheus_metrics_node*.txt"))
    if not node_files:
        single = d / "prometheus_metrics.txt"
        node_files = [single] if single.exists() else []
    if not node_files:
        return {}

    sum_keys = ("load_aware_fallbacks_total", "residency_route_downgrades_total",
                "cache_states_sent_total", "cache_states_received_total",
                *_PROM_HTTP_RES) + _NATIVE_KEYS + _REPLICA_KEYS
    sums: Dict[str, int] = {}
    active: Dict[str, float] = {}
    routed: Dict[str, float] = {}
    res_size: Optional[int] = None
    nodes = 0
    differenced = 0
    for nf in node_files:
        part = parse_prometheus_dump(str(nf))
        if not part:
            continue
        nodes += 1
        start = _start_snapshot_for(nf)
        if start:
            differenced += 1
        for k in sum_keys:
            if k in part:
                delta = int(part[k]) - int(start.get(k, 0))
                sums[k] = sums.get(k, 0) + max(delta, 0)  # a restart mid-run resets to 0
        for k in _ALIGNMENT_KEYS:
            if k in part:
                sums[k] = sums.get(k, 0) + int(part[k])  # gauge: end value, not a delta
        if "residency_cache_size" in part:
            v = int(part["residency_cache_size"])
            res_size = v if res_size is None else max(res_size, v)
        for bid, val in (part.get("backend_active_requests") or {}).items():
            active[bid] = active.get(bid, 0.0) + val
        start_routed = start.get("backend_routed_total") or {}
        for bid, val in (part.get("backend_routed_total") or {}).items():
            routed[bid] = routed.get(bid, 0.0) + max(val - start_routed.get(bid, 0.0), 0.0)

    merged: Dict[str, Any] = dict(sums)
    if nodes:
        merged["counters_differenced"] = (differenced == nodes)
    if res_size is not None:
        merged["residency_cache_size"] = res_size
    if active:
        merged["backend_active_requests"] = active
    if routed:
        merged["backend_routed_total"] = routed
    if nodes:
        merged["nodes_scraped"] = nodes
    return merged


def _bad_request_rate(r: BenchmarkResults) -> Optional[float]:
    """The higher of the client's and Ranvier's share of failed requests, in percent."""
    rates = [r.bad_request_rate_pct] if r.bad_request_rate_pct is not None else []
    if r.total_requests:
        rates.append((r.failed_requests + r.incomplete_requests) / r.total_requests * 100.0)
    if r.server_requests_total and r.server_requests_failed is not None:
        rates.append(r.server_requests_failed / r.server_requests_total * 100.0)
    return max(rates) if rates else None


def parse_benchmark_log(filepath: str, benchmark_type: Optional[str] = None) -> BenchmarkResults:
    """Parse a benchmark log file and return structured results."""
    with open(filepath, "r") as f:
        content = f.read()

    # Auto-detect type if not specified
    if benchmark_type is None:
        benchmark_type = detect_benchmark_type(content)

    results = BenchmarkResults(
        timestamp=datetime.now().isoformat(),
        source_file=filepath,
        benchmark_type=benchmark_type,
    )

    # Parse TTFT percentiles (common to both types)
    ttft = parse_ttft_percentiles(content)
    results.p50_ttft_ms = ttft["p50_ttft_ms"]
    results.p75_ttft_ms = ttft["p75_ttft_ms"]
    results.p90_ttft_ms = ttft["p90_ttft_ms"]
    results.p95_ttft_ms = ttft["p95_ttft_ms"]
    results.p99_ttft_ms = ttft["p99_ttft_ms"]
    if results.p99_ttft_ms is not None:
        results.ttft_source = "locust_table"

    # Parse aggregated stats (common to both types)
    agg = parse_aggregated_stats(content)
    results.total_requests = agg["total_requests"]
    results.failed_requests = agg["failed_requests"]
    results.failure_rate_pct = agg["failure_rate_pct"]
    results.avg_response_time_ms = agg["avg_response_time_ms"]
    results.requests_per_sec = agg["requests_per_sec"]

    # Parse JSON stats block (emitted by both mock and real locustfiles)
    json_stats = parse_json_stats(content)

    # Ranvier overhead metrics from Prometheus histograms (available for both types)
    results.routing_latency_p50_ms = json_stats.get("routing_latency_p50_ms")
    results.routing_latency_p99_ms = json_stats.get("routing_latency_p99_ms")
    results.tokenization_latency_p50_ms = json_stats.get("tokenization_latency_p50_ms")
    results.tokenization_latency_p99_ms = json_stats.get("tokenization_latency_p99_ms")
    results.primary_tokenization_latency_p50_ms = json_stats.get("primary_tokenization_latency_p50_ms")
    results.primary_tokenization_latency_p99_ms = json_stats.get("primary_tokenization_latency_p99_ms")
    results.boundary_detection_latency_p50_ms = json_stats.get("boundary_detection_latency_p50_ms")
    results.boundary_detection_latency_p99_ms = json_stats.get("boundary_detection_latency_p99_ms")
    results.art_lookup_latency_p50_ms = json_stats.get("art_lookup_latency_p50_ms")
    results.art_lookup_latency_p99_ms = json_stats.get("art_lookup_latency_p99_ms")
    results.connect_latency_p50_ms = json_stats.get("connect_latency_p50_ms")
    results.connect_latency_p99_ms = json_stats.get("connect_latency_p99_ms")

    # Real benchmark specific parsing (cache stats, token counts, etc.)
    if benchmark_type == "real":
        # Cache TTFT
        cache_ttft = parse_cache_ttft(content)
        results.ttft_cache_hit_p50_ms = cache_ttft["ttft_cache_hit_p50_ms"]
        results.ttft_cache_hit_p99_ms = cache_ttft["ttft_cache_hit_p99_ms"]
        results.ttft_cache_miss_p50_ms = cache_ttft["ttft_cache_miss_p50_ms"]
        results.ttft_cache_miss_p99_ms = cache_ttft["ttft_cache_miss_p99_ms"]

        # Cache and token stats from JSON
        results.cache_hits = json_stats.get("cache_hits")
        results.cache_misses = json_stats.get("cache_misses")
        results.cache_hit_rate_pct = json_stats.get("cache_hit_rate_pct")
        results.ttft_improvement_pct = json_stats.get("ttft_improvement_pct")
        results.total_prompt_tokens = json_stats.get("total_prompt_tokens")
        results.total_completion_tokens = json_stats.get("total_completion_tokens")
        results.tokens_per_second = json_stats.get("tokens_per_second")
        results.unique_prefixes = json_stats.get("unique_prefixes")
        results.kv_prefix_cache_hit_rate_pct = json_stats.get("kv_prefix_cache_hit_rate_pct")
        results.kv_prefix_cache_hits = json_stats.get("kv_prefix_cache_hits")
        results.kv_prefix_cache_queries = json_stats.get("kv_prefix_cache_queries")
        results.kv_prefix_cache_backends_scraped = json_stats.get("kv_prefix_cache_backends_scraped")
        for key in _PLAIN_JSON_KEYS:
            setattr(results, key, json_stats.get(key))

        # Exact raw-sample TTFT percentiles beat Locust's approximated table.
        if json_stats.get("ttft_p99_ms") is not None:
            results.p50_ttft_ms = json_stats.get("ttft_p50_ms")
            results.p90_ttft_ms = json_stats.get("ttft_p90_ms")
            results.p95_ttft_ms = json_stats.get("ttft_p95_ms")
            results.p99_ttft_ms = json_stats.get("ttft_p99_ms")
            results.ttft_source = "raw"

        # Override cache TTFT from JSON if available
        if json_stats.get("ttft_cache_hit_p50_ms"):
            results.ttft_cache_hit_p50_ms = json_stats["ttft_cache_hit_p50_ms"]
        if json_stats.get("ttft_cache_hit_p99_ms"):
            results.ttft_cache_hit_p99_ms = json_stats["ttft_cache_hit_p99_ms"]
        if json_stats.get("ttft_cache_miss_p50_ms"):
            results.ttft_cache_miss_p50_ms = json_stats["ttft_cache_miss_p50_ms"]
        if json_stats.get("ttft_cache_miss_p99_ms"):
            results.ttft_cache_miss_p99_ms = json_stats["ttft_cache_miss_p99_ms"]

        # Override total_requests from JSON if aggregated stats returned 0
        if json_stats.get("total_requests") and results.total_requests == 0:
            results.total_requests = json_stats["total_requests"]
        if json_stats.get("failed_requests") is not None and results.failed_requests == 0:
            results.failed_requests = json_stats["failed_requests"]

        # Incomplete requests (always from JSON, not in Locust aggregated stats)
        if json_stats.get("incomplete_requests") is not None:
            results.incomplete_requests = json_stats["incomplete_requests"]
        if json_stats.get("incomplete_rate_pct") is not None:
            results.incomplete_rate_pct = json_stats["incomplete_rate_pct"]

        # Recalculate failure rate if we have valid counts but rate is 0
        if results.total_requests > 0 and results.failure_rate_pct == 0.0 and results.failed_requests > 0:
            results.failure_rate_pct = (results.failed_requests / results.total_requests) * 100

        # Per-bucket stats from JSON (priority source).
        # Counts are authoritative — take them whenever present, even when
        # some P50 values are missing (e.g. bucket with zero cache hits).
        if json_stats.get("ttft_large_total_count") is not None:
            results.ttft_large_total_count = json_stats.get("ttft_large_total_count")
            results.ttft_large_hit_count = json_stats.get("ttft_large_hit_count")
            results.ttft_large_miss_count = json_stats.get("ttft_large_miss_count")
        if json_stats.get("ttft_large_hit_p50_ms"):
            results.ttft_large_hit_p50_ms = json_stats["ttft_large_hit_p50_ms"]
            results.ttft_large_hit_p99_ms = json_stats.get("ttft_large_hit_p99_ms")
            results.ttft_large_miss_p50_ms = json_stats.get("ttft_large_miss_p50_ms")
            results.ttft_large_miss_p99_ms = json_stats.get("ttft_large_miss_p99_ms")
            results.ttft_large_improvement_pct = json_stats.get("ttft_large_improvement_pct")

        if json_stats.get("ttft_xlarge_total_count") is not None:
            results.ttft_xlarge_total_count = json_stats.get("ttft_xlarge_total_count")
            results.ttft_xlarge_hit_count = json_stats.get("ttft_xlarge_hit_count")
            results.ttft_xlarge_miss_count = json_stats.get("ttft_xlarge_miss_count")
        if json_stats.get("ttft_xlarge_hit_p50_ms"):
            results.ttft_xlarge_hit_p50_ms = json_stats["ttft_xlarge_hit_p50_ms"]
            results.ttft_xlarge_hit_p99_ms = json_stats.get("ttft_xlarge_hit_p99_ms")
            results.ttft_xlarge_miss_p50_ms = json_stats.get("ttft_xlarge_miss_p50_ms")
            results.ttft_xlarge_miss_p99_ms = json_stats.get("ttft_xlarge_miss_p99_ms")
            results.ttft_xlarge_improvement_pct = json_stats.get("ttft_xlarge_improvement_pct")

        # Parse text-based cache stats (fallback/override for JSON)
        text_stats = parse_cache_stats_text(content)
        if text_stats.get("cache_hits") and not results.cache_hits:
            results.cache_hits = text_stats["cache_hits"]
        if text_stats.get("cache_misses") and not results.cache_misses:
            results.cache_misses = text_stats["cache_misses"]
        if text_stats.get("cache_hit_rate_pct") and not results.cache_hit_rate_pct:
            results.cache_hit_rate_pct = text_stats["cache_hit_rate_pct"]
        if text_stats.get("unique_prefixes") and not results.unique_prefixes:
            results.unique_prefixes = text_stats["unique_prefixes"]
        if text_stats.get("ttft_improvement_pct") and not results.ttft_improvement_pct:
            results.ttft_improvement_pct = text_stats["ttft_improvement_pct"]
        # Override cache TTFT from text if not set
        if text_stats.get("ttft_cache_hit_p50_ms") and not results.ttft_cache_hit_p50_ms:
            results.ttft_cache_hit_p50_ms = text_stats["ttft_cache_hit_p50_ms"]
        if text_stats.get("ttft_cache_hit_p99_ms") and not results.ttft_cache_hit_p99_ms:
            results.ttft_cache_hit_p99_ms = text_stats["ttft_cache_hit_p99_ms"]
        if text_stats.get("ttft_cache_miss_p50_ms") and not results.ttft_cache_miss_p50_ms:
            results.ttft_cache_miss_p50_ms = text_stats["ttft_cache_miss_p50_ms"]
        if text_stats.get("ttft_cache_miss_p99_ms") and not results.ttft_cache_miss_p99_ms:
            results.ttft_cache_miss_p99_ms = text_stats["ttft_cache_miss_p99_ms"]

        # Parse per-bucket TTFT from text (fallback if JSON didn't have it)
        bucket_stats = parse_bucket_ttft(content)
        if bucket_stats.get("ttft_large_hit_p50_ms") and not results.ttft_large_hit_p50_ms:
            results.ttft_large_hit_p50_ms = bucket_stats["ttft_large_hit_p50_ms"]
        if bucket_stats.get("ttft_large_hit_p99_ms") and not results.ttft_large_hit_p99_ms:
            results.ttft_large_hit_p99_ms = bucket_stats["ttft_large_hit_p99_ms"]
        if bucket_stats.get("ttft_large_miss_p50_ms") and not results.ttft_large_miss_p50_ms:
            results.ttft_large_miss_p50_ms = bucket_stats["ttft_large_miss_p50_ms"]
        if bucket_stats.get("ttft_large_miss_p99_ms") and not results.ttft_large_miss_p99_ms:
            results.ttft_large_miss_p99_ms = bucket_stats["ttft_large_miss_p99_ms"]
        if bucket_stats.get("ttft_large_improvement_pct") and not results.ttft_large_improvement_pct:
            results.ttft_large_improvement_pct = bucket_stats["ttft_large_improvement_pct"]
        if bucket_stats.get("ttft_xlarge_hit_p50_ms") and not results.ttft_xlarge_hit_p50_ms:
            results.ttft_xlarge_hit_p50_ms = bucket_stats["ttft_xlarge_hit_p50_ms"]
        if bucket_stats.get("ttft_xlarge_hit_p99_ms") and not results.ttft_xlarge_hit_p99_ms:
            results.ttft_xlarge_hit_p99_ms = bucket_stats["ttft_xlarge_hit_p99_ms"]
        if bucket_stats.get("ttft_xlarge_miss_p50_ms") and not results.ttft_xlarge_miss_p50_ms:
            results.ttft_xlarge_miss_p50_ms = bucket_stats["ttft_xlarge_miss_p50_ms"]
        if bucket_stats.get("ttft_xlarge_miss_p99_ms") and not results.ttft_xlarge_miss_p99_ms:
            results.ttft_xlarge_miss_p99_ms = bucket_stats["ttft_xlarge_miss_p99_ms"]
        if bucket_stats.get("ttft_xlarge_improvement_pct") and not results.ttft_xlarge_improvement_pct:
            results.ttft_xlarge_improvement_pct = bucket_stats["ttft_xlarge_improvement_pct"]
        if bucket_stats.get("ttft_large_total_count") and not results.ttft_large_total_count:
            results.ttft_large_total_count = bucket_stats["ttft_large_total_count"]
        if bucket_stats.get("ttft_xlarge_total_count") and not results.ttft_xlarge_total_count:
            results.ttft_xlarge_total_count = bucket_stats["ttft_xlarge_total_count"]

        # Benchmark mode
        mode_match = re.search(r"Benchmark Mode: (\w+)", content)
        if mode_match:
            results.benchmark_mode = mode_match.group(1)

    # Prometheus dump (optional; sibling files in report dir). Aggregated across
    # ALL ranvier nodes — see parse_prometheus_report. Missing dump is fine — the
    # comparison output will show "N/A" and the load_aware_fallbacks row will be
    # absent, which is itself a signal that the counter wasn't captured.
    prom = parse_prometheus_report(str(Path(filepath).parent))
    if "load_aware_fallbacks_total" in prom:
        results.load_aware_fallbacks_total = prom["load_aware_fallbacks_total"]
    if "residency_route_downgrades_total" in prom:
        results.residency_route_downgrades_total = prom["residency_route_downgrades_total"]
    if "cache_states_sent_total" in prom:
        results.cache_states_sent_total = prom["cache_states_sent_total"]
    if "cache_states_received_total" in prom:
        results.cache_states_received_total = prom["cache_states_received_total"]
    if "residency_cache_size" in prom:
        results.residency_cache_size = prom["residency_cache_size"]
    for key in (*_PROM_HTTP_RES, *_NATIVE_KEYS, *_REPLICA_KEYS, *_ALIGNMENT_KEYS, "counters_differenced"):
        if key in prom:
            setattr(results, key, prom[key])
    if "nodes_scraped" in prom:
        results.prometheus_nodes_scraped = prom["nodes_scraped"]
    # Prefer per-backend histogram counts (cumulative dispatched requests) if
    # available; fall back to the active-requests gauge (instantaneous in-flight)
    # otherwise. Either is usable for spotting hot-spotting. Compute its Gini as a
    # first-class field so concentration flows to CSV/JSON, not just the compare view.
    dist = prom.get("backend_routed_total") or prom.get("backend_active_requests")
    if dist:
        results.backend_active_requests = dist
        results.backend_request_gini = _gini_coefficient(list(dist.values()))

    results.bad_request_rate_pct = _bad_request_rate(results)

    # Sync errors
    sync_match = re.search(r"(\d+) new sync errors", content)
    if sync_match:
        results.sync_errors = int(sync_match.group(1))

    # Validation
    if "BENCHMARK PASSED" in content:
        results.validation_passed = True
    elif "BENCHMARK FAILED" in content:
        results.validation_passed = False

    # P99 threshold
    threshold_match = re.search(r"P99 Latency Threshold: ([0-9.]+)ms", content)
    if threshold_match:
        results.p99_threshold_ms = float(threshold_match.group(1))

    return results


def load_csv_results(filepath: str) -> BenchmarkResults:
    """Load benchmark results from a CSV file."""
    with open(filepath, "r") as f:
        reader = csv.DictReader(f)
        rows = list(reader)
        if not rows:
            raise ValueError(f"No data in {filepath}")
        data = rows[0]

    results = BenchmarkResults(source_file=filepath)

    # Dict fields are serialized as JSON in to_csv_row(); recover them here.
    DICT_FIELDS = {"backend_active_requests"}

    # Map CSV fields to dataclass
    for key in asdict(results).keys():
        if key in data and data[key]:
            val = data[key]
            if key in DICT_FIELDS:
                try:
                    setattr(results, key, json.loads(val))
                except (json.JSONDecodeError, TypeError):
                    pass
                continue
            current = getattr(results, key)
            if isinstance(current, bool):
                setattr(results, key, val.lower() == "true")
            elif isinstance(current, int):
                try:
                    setattr(results, key, int(float(val)))
                except ValueError:
                    pass
            elif isinstance(current, float):
                try:
                    setattr(results, key, float(val))
                except ValueError:
                    pass
            elif current is None:
                # Try to infer type
                try:
                    setattr(results, key, float(val))
                except ValueError:
                    setattr(results, key, val)
            else:
                setattr(results, key, val)

    return results


# =============================================================================
# Output Functions
# =============================================================================

def write_csv(results: BenchmarkResults, output_path: str):
    """Write results to CSV file."""
    with open(output_path, "w", newline="") as f:
        row = results.to_csv_row()
        writer = csv.DictWriter(f, fieldnames=row.keys())
        writer.writeheader()
        writer.writerow(row)


def write_json(results: BenchmarkResults, output_path: str):
    """Write results to JSON file."""
    with open(output_path, "w") as f:
        json.dump(results.to_dict(), f, indent=2)


def format_markdown_table(results: BenchmarkResults) -> str:
    """Format results as a markdown table."""
    lines = ["| Metric | Value |", "|--------|-------|"]

    metrics = [
        ("Benchmark Type", results.benchmark_type),
        ("Benchmark Mode", results.benchmark_mode),
        ("P50 TTFT (ms)", results.p50_ttft_ms),
        ("P75 TTFT (ms)", results.p75_ttft_ms),
        ("P90 TTFT (ms)", results.p90_ttft_ms),
        ("P95 TTFT (ms)", results.p95_ttft_ms),
        ("P99 TTFT (ms)", results.p99_ttft_ms),
        ("TTFT Source", results.ttft_source),
        ("Route Consistency (%)", results.cache_hit_rate_pct),
        ("Route-consistent Requests", results.cache_hits),
        ("Route-changed Requests", results.cache_misses),
        ("KV Prefix-Cache Hit Rate (%)", results.kv_prefix_cache_hit_rate_pct),
        ("TTFT Route-consistent P50 (ms)", results.ttft_cache_hit_p50_ms),
        ("TTFT Route-consistent P99 (ms)", results.ttft_cache_hit_p99_ms),
        ("TTFT Route-changed P50 (ms)", results.ttft_cache_miss_p50_ms),
        ("TTFT Route-changed P99 (ms)", results.ttft_cache_miss_p99_ms),
        ("TTFT Improvement (%)", results.ttft_improvement_pct),
        ("Tokens/Second per request", results.tokens_per_second),
        ("Output Tokens/Second, all requests", results.output_tokens_per_second),
        ("Total Requests", results.total_requests),
        ("Failed Requests", results.failed_requests),
        ("Failure Rate (%)", results.failure_rate_pct),
        ("Failed or Incomplete, client or server (%)", results.bad_request_rate_pct),
        ("Requests/Second", results.requests_per_sec),
        ("Sync Errors", results.sync_errors),
        ("Validation Passed", results.validation_passed),
    ]

    for name, value in metrics:
        if value is not None:
            if isinstance(value, float):
                lines.append(f"| {name} | {value:.2f} |")
            else:
                lines.append(f"| {name} | {value} |")

    return "\n".join(lines)


def print_summary(results: BenchmarkResults):
    """Print a human-readable summary of results."""
    print("\n" + "=" * 60)
    print("BENCHMARK RESULTS SUMMARY")
    print("=" * 60)

    print(f"\nSource: {results.source_file}")
    print(f"Type: {results.benchmark_type}")
    if results.benchmark_mode:
        print(f"Mode: {results.benchmark_mode}")

    if results.benchmark_type == "real" and results.cache_hit_rate_pct is not None:
        print("\nRoute Consistency (client-side same-backend affinity; not a KV-cache hit rate):")
        print(f"  Route Consistency: {results.cache_hit_rate_pct:.1f}%")
        if results.cache_hits is not None:
            print(f"  Route-consistent: {results.cache_hits}")
        if results.cache_misses is not None:
            print(f"  Route changed / first seen: {results.cache_misses}")
        if results.kv_prefix_cache_hit_rate_pct is not None:
            print(f"  KV Prefix-Cache Hit Rate (vLLM counters): {results.kv_prefix_cache_hit_rate_pct:.1f}%")
        else:
            print("  KV Prefix-Cache Hit Rate (vLLM counters): unavailable")

    print("\nTTFT Latency:")
    if results.ttft_source:
        note = "exact, raw samples" if results.ttft_source == "raw" else "Locust approximated table, ±50 ms above 1 s"
        print(f"  Source: {results.ttft_source} ({note})")
    if results.p50_ttft_ms is not None:
        print(f"  P50: {results.p50_ttft_ms:.1f}ms")
    if results.p99_ttft_ms is not None:
        print(f"  P99: {results.p99_ttft_ms:.1f}ms")

    if results.ttft_cache_hit_p50_ms is not None:
        print(f"  Route-consistent P50: {results.ttft_cache_hit_p50_ms:.1f}ms")
    if results.ttft_cache_miss_p50_ms is not None:
        print(f"  Route-changed P50: {results.ttft_cache_miss_p50_ms:.1f}ms")
    if results.ttft_improvement_pct is not None:
        print(f"  Improvement (consistent vs changed): {results.ttft_improvement_pct:.1f}%")

    print("\nThroughput:")
    if results.tokens_per_second is not None:
        print(f"  Tokens/Second per request: {results.tokens_per_second:.1f}")
    if results.output_tokens_per_second is not None:
        print(f"  Output Tokens/Second, all requests: {results.output_tokens_per_second:.1f}")
    print(f"  Requests/Second: {results.requests_per_sec:.2f}")
    print(f"  Total Requests: {results.total_requests}")
    print(f"  Failed Requests: {results.failed_requests}")
    if results.bad_request_rate_pct is not None:
        print(f"  Failed or Incomplete (client or server count): {results.bad_request_rate_pct:.1f}%")

    print("\nValidation:")
    print(f"  Sync Errors: {results.sync_errors}")
    print(f"  Passed: {'Yes' if results.validation_passed else 'No'}")

    print("=" * 60)


# =============================================================================
# Comparison Functions
# =============================================================================

def _bucket_problem(value: Optional[float], count: Optional[int],
                    min_samples: int = MIN_BUCKET_SAMPLES) -> Optional[str]:
    """Why a bucket's percentile can't be used, or None. ``count`` is the number of
    samples behind the value, or None if unknown."""
    if value is None:
        return "no data"
    if count is not None and count < min_samples:
        return f"under {min_samples} samples"
    if value < TTFT_FLOOR_MS:
        return f"under {TTFT_FLOOR_MS:.0f} ms: not a model's answer"
    return None


def _sample_tag(baseline_count: Optional[int], new_count: Optional[int]) -> str:
    """Format a ``[n=baseline/new]`` tag, or empty string when both counts are unknown.

    Accepts floats (CSV round-trip may widen ints) and always renders as integers.
    """
    def _fmt(v):
        if v is None:
            return "?"
        try:
            return str(int(v))
        except (TypeError, ValueError):
            return str(v)
    if baseline_count is None and new_count is None:
        return ""
    return f" [n={_fmt(baseline_count)}/{_fmt(new_count)}]"


# Standard deviation, in percent, of the change between the two arms of one A/B from
# repeat to repeat: pooled over the 74 measured arms of October 2026, with one seed.
_PAIR_SD_PCT = {
    "p50_ttft_ms": 2.0, "p90_ttft_ms": 3.1, "p95_ttft_ms": 6.1, "p99_ttft_ms": 7.0,
    "e2e_mean_ms": 1.1, "requests_per_sec": 0.8,
}


def _noise_floor_pct(key: str) -> float:
    """A change of one pair of runs up to this size says nothing (two standard deviations)."""
    if key in _PAIR_SD_PCT:
        return 2 * _PAIR_SD_PCT[key]
    if not key.endswith("_ms"):
        return 1.0
    like = "p99_ttft_ms" if "p99" in key else "p95_ttft_ms" if "p95" in key else "p50_ttft_ms"
    return 2 * _PAIR_SD_PCT[like]


def format_change(
    baseline: Optional[float],
    new: Optional[float],
    lower_is_better: Optional[bool] = True,
    is_improvement_pct: bool = False,
    noise_pct: float = 1.0,
) -> str:
    """Format the change between two values with percentage and direction.

    Args:
        baseline: The baseline value
        new: The new value to compare
        lower_is_better: If True, decreases are BETTER. If False, increases are BETTER.
            If None, neither is.
        is_improvement_pct: If True, this metric is itself an improvement percentage,
            so going from negative to positive is always BETTER.
        noise_pct: Changes up to this many percent are called noise.
    """
    if baseline is None or new is None:
        return "N/A"

    diff = new - baseline

    # Special handling for improvement percentages (e.g., TTFT improvement)
    # Show percentage point change, not percent-of-percent
    if is_improvement_pct:
        sign = "+" if diff > 0 else ""
        # Determine if change is better/worse (higher improvement % is better)
        if diff > 1:
            indicator = "BETTER"
        elif diff < -1:
            indicator = "WORSE"
        else:
            indicator = "SAME"
        return f"{sign}{diff:.2f}pp ({indicator})"

    if baseline == 0:
        if new == 0:
            return "0 (--)"
        return f"{new:.2f} (NEW)"

    pct = (diff / baseline) * 100

    if lower_is_better is None:
        indicator = ""
    elif abs(pct) <= 1:
        indicator = "SAME"
    elif abs(pct) <= noise_pct:
        indicator = "within noise"
    else:
        indicator = "BETTER" if (pct < 0) == lower_is_better else "WORSE"

    sign = "+" if diff > 0 else ""
    if abs(pct) > IMPROVEMENT_CAP_PCT:
        return f"{sign}{diff:.2f} (>{sign or '-'}{IMPROVEMENT_CAP_PCT:.0f}%) {indicator}".rstrip()
    return f"{sign}{diff:.2f} ({sign}{pct:.1f}%) {indicator}".rstrip()


_ARM_LABELS = {
    # The server's round_robin mode is another name for its random mode. Reports from
    # before 2027 call these arms Round-Robin.
    "round_robin": "Random",
    "random": "Random",
    "direct": "Round-Robin without Ranvier",
    "hash": "Consistent-Hash",
    "least_loaded": "Least-Loaded",
    "prefix": "Prefix-Aware",
}


def _arm_label(run: BenchmarkResults, default: str) -> str:
    """Human label for an arm from the Locust 'Benchmark Mode:' line, else default."""
    mode = (run.benchmark_mode or "").strip().lower()
    return _ARM_LABELS.get(mode, default)


# What requests/s says about the arms, by whether the load was an open loop
_LOAD_NOTES = {
    True: "Open loop: the load is given, so requests/s says nothing about the arms.",
    False: ("Closed loop: requests/s follows from the latency (each user waits for a reply), "
            "so it is not capacity, and the faster arm carried more load."),
}


def _is_open_loop(runs: List[BenchmarkResults]) -> bool:
    return bool(runs) and all(r.offered_rate_rps for r in runs)


def compare_results(baseline: BenchmarkResults, new: BenchmarkResults) -> str:
    """Compare two benchmark results and return formatted comparison."""
    base_label = _arm_label(baseline, "Baseline")
    new_label = _arm_label(new, "Prefix-Aware")
    lines = []
    lines.append("=" * 80)
    lines.append(f"BENCHMARK COMPARISON: {base_label} vs {new_label}")
    lines.append("=" * 80)
    lines.append(f"Baseline ({base_label}): {baseline.source_file}")
    lines.append(f"New ({new_label}):     {new.source_file}")
    lines.append("")

    # VALIDATION + INCOMPLETE-RATE BANNER (top of report).
    # Surfacing this above the metrics blocks is intentional: a green P99
    # alongside a non-zero timeout rate is the exact metric-blindness pattern
    # that hid the May 22 2026 13B/20u regression. See
    # .dev-context/investigation-may22-affinity-thrashing-reproduction.md.
    lines.append("-" * 80)
    lines.append("RUN STATUS (read this first)")
    lines.append("-" * 80)
    val_b = "PASSED" if baseline.validation_passed else "FAILED"
    val_n = "PASSED" if new.validation_passed else "FAILED"
    lines.append(f"  Validation:   {val_b} -> {val_n}")
    for label, run in (("baseline", baseline), ("new", new)):
        text = (f"  {label:<9} {run.total_requests} requests, {run.failed_requests} failed, "
                f"{run.incomplete_requests} incomplete")
        if run.killed_in_flight:
            text += f", {run.killed_in_flight} still running at the end"
        if run.late_starts:
            text += f", {run.late_starts} started late"
        if run.server_requests_failed is not None and run.benchmark_mode != "direct":
            text += f"; Ranvier counted {run.server_requests_failed} failed of {run.server_requests_total}"
            if run.counters_differenced is False:
                text += " (with the warm-up)"
        lines.append(text)
    bad = max(baseline.bad_request_rate_pct or 0.0, new.bad_request_rate_pct or 0.0)
    if bad > MAX_BAD_REQUEST_RATE_PCT:
        lines.append(f"  *** UP TO {bad:.1f}% OF THE REQUESTS FAILED OR STAYED INCOMPLETE: "
                     "don't draw conclusions from the TTFT figures ***")
    elif bad > 0 and None not in (baseline.ttft_mean_ms, new.ttft_mean_ms):
        lines.append(f"  The percentiles count lost requests (up to {bad:.2f}%) as the slowest ones.")
    elif bad > 0:
        lines.append(f"  The TTFT figures leave out the failed and incomplete requests (up to {bad:.2f}%).")
    if max(baseline.kv_lookups_per_prompt_token or 0, new.kv_lookups_per_prompt_token or 0) > MAX_KV_LOOKUPS_PER_TOKEN:
        lines.append("  KV Prefix-Cache Hit counts waiting requests repeatedly here; "
                     "read KV Prompt Tokens Cached instead.")
    lines.append(f"TTFT source: baseline={baseline.ttft_source or 'unknown'}, "
                 f"new={new.ttft_source or 'unknown'}"
                 + ("  *** locust_table is approximated (±50 ms above 1 s) ***"
                    if "locust_table" in (baseline.ttft_source, new.ttft_source) else ""))
    lines.append("")

    # KEY METRICS — route consistency is the affinity signal; the KV row is the
    # backends' own cache counters and the only real cache-hit measurement.
    lines.append("-" * 80)
    lines.append("KEY METRICS (Routing Affinity / KV Cache)")
    lines.append("-" * 80)

    cache_metrics = [
        ("cache_hit_rate_pct", "Route Consistency (%)", False),
        ("kv_prefix_cache_hit_rate_pct", "KV Prefix-Cache Hit (%)", False),
        ("kv_prompt_tokens_cached_pct", "KV Prompt Tokens Cached %", False),
        ("kv_lookups_per_prompt_token", "KV Lookups per Token", None),
        ("cache_hits", "Route-consistent Reqs", False),
        ("cache_misses", "Route-changed Reqs", True),
        ("unique_prefixes", "Unique Prefixes", None),
    ]

    lines.append(f"{'Metric':<25} {'Baseline':>12} {'New':>12} {'Change':>30}")
    for key, name, lower_is_better in cache_metrics:
        baseline_val = getattr(baseline, key, None)
        new_val = getattr(new, key, None)
        if baseline_val is None and new_val is None:
            continue
        baseline_str = f"{baseline_val:.1f}" if baseline_val is not None else "N/A"
        new_str = f"{new_val:.1f}" if new_val is not None else "N/A"
        if lower_is_better is not None:
            change_str = format_change(baseline_val, new_val, lower_is_better)
        else:
            change_str = ""
        lines.append(f"{name:<25} {baseline_str:>12} {new_str:>12} {change_str:>30}")

    # PER-BUCKET TTFT
    lines.append("")
    lines.append("-" * 80)
    lines.append("PER-BUCKET TTFT (Large Prefixes)")
    lines.append("-" * 80)
    lines.append("  'consistent': the request went to the backend that served its prefix last;")
    lines.append("  'changed': it didn't, or the prefix was new. Sizes are the client's estimates.")
    lines.append(f"  A P50 from under {MIN_BUCKET_SAMPLES} samples, a P99 from under {MIN_P99_SAMPLES}, and a value")
    lines.append(f"  under {TTFT_FLOOR_MS:.0f} ms are shown but not compared.")
    lines.append("")
    lines.append(f"{'Metric':<40} {'Baseline':>12} {'New':>12} {'Change':>30}")

    has_bucket_data = False
    for bucket in ("large", "xlarge"):
        title = bucket.capitalize()

        b_total = getattr(baseline, f"ttft_{bucket}_total_count", None)
        n_total = getattr(new, f"ttft_{bucket}_total_count", None)
        b_hit_c = getattr(baseline, f"ttft_{bucket}_hit_count", None)
        n_hit_c = getattr(new, f"ttft_{bucket}_hit_count", None)
        b_miss_c = getattr(baseline, f"ttft_{bucket}_miss_count", None)
        n_miss_c = getattr(new, f"ttft_{bucket}_miss_count", None)

        b_hit_p50 = getattr(baseline, f"ttft_{bucket}_hit_p50_ms", None)
        n_hit_p50 = getattr(new, f"ttft_{bucket}_hit_p50_ms", None)
        b_hit_p99 = getattr(baseline, f"ttft_{bucket}_hit_p99_ms", None)
        n_hit_p99 = getattr(new, f"ttft_{bucket}_hit_p99_ms", None)
        b_miss_p50 = getattr(baseline, f"ttft_{bucket}_miss_p50_ms", None)
        n_miss_p50 = getattr(new, f"ttft_{bucket}_miss_p50_ms", None)
        b_miss_p99 = getattr(baseline, f"ttft_{bucket}_miss_p99_ms", None)
        n_miss_p99 = getattr(new, f"ttft_{bucket}_miss_p99_ms", None)
        b_improv = getattr(baseline, f"ttft_{bucket}_improvement_pct", None)
        n_improv = getattr(new, f"ttft_{bucket}_improvement_pct", None)

        if all(v is None for v in (b_hit_p50, n_hit_p50, b_miss_p50, n_miss_p50,
                                   b_hit_p99, n_hit_p99, b_miss_p99, n_miss_p99,
                                   b_total, n_total)):
            continue
        has_bucket_data = True

        def _int_str(v):
            if v is None:
                return "?"
            try:
                return str(int(v))
            except (TypeError, ValueError):
                return str(v)

        b_total_str = _int_str(b_total)
        n_total_str = _int_str(n_total)
        lines.append(f"{title} bucket  (baseline n={b_total_str}, new n={n_total_str})")

        # Whole-bucket insufficient data shortcut.
        b_below = (b_total is not None and b_total < MIN_BUCKET_SAMPLES)
        n_below = (n_total is not None and n_total < MIN_BUCKET_SAMPLES)
        if b_below or n_below:
            side = []
            if b_below:
                side.append(f"baseline n={_int_str(b_total)}")
            if n_below:
                side.append(f"new n={_int_str(n_total)}")
            lines.append(
                f"  insufficient data ({', '.join(side)}; need >= {MIN_BUCKET_SAMPLES})"
            )
            lines.append("")
            continue

        hit_tag = _sample_tag(b_hit_c, n_hit_c)
        miss_tag = _sample_tag(b_miss_c, n_miss_c)
        rows = [
            (f"consistent P50 (ms){hit_tag}", b_hit_p50, n_hit_p50, b_hit_c, n_hit_c),
            (f"consistent P99 (ms){hit_tag}", b_hit_p99, n_hit_p99, b_hit_c, n_hit_c),
            (f"changed P50 (ms){miss_tag}", b_miss_p50, n_miss_p50, b_miss_c, n_miss_c),
            (f"changed P99 (ms){miss_tag}", b_miss_p99, n_miss_p99, b_miss_c, n_miss_c),
        ]
        for name, bv, nv, bc, nc in rows:
            bv_str = f"{bv:.1f}" if bv is not None else "N/A"
            nv_str = f"{nv:.1f}" if nv is not None else "N/A"
            need = MIN_P99_SAMPLES if "P99" in name else MIN_BUCKET_SAMPLES
            change_str = (_bucket_problem(bv, bc, need) or _bucket_problem(nv, nc, need)
                          or format_change(bv, nv, True, noise_pct=_noise_floor_pct(
                              "p99_ttft_ms" if "P99" in name else "p50_ttft_ms")))
            lines.append(f"  {name:<38} {bv_str:>12} {nv_str:>12} {change_str:>30}")

        # Within each arm: how much faster consistent requests were at the median,
        # (changed - consistent) / changed. Not a comparison of the two arms.
        def _within_arm(raw, hit, hit_count, miss, miss_count) -> str:
            if raw is None or _bucket_problem(hit, hit_count) or _bucket_problem(miss, miss_count) \
                    or miss < MIN_IMPROVEMENT_DENOMINATOR_MS:
                return "N/A"
            return f"{raw:.1f}"

        lines.append(f"  {'consistent vs changed, same arm (%)':<38} "
                     f"{_within_arm(b_improv, b_hit_p50, b_hit_c, b_miss_p50, b_miss_c):>12} "
                     f"{_within_arm(n_improv, n_hit_p50, n_hit_c, n_miss_p50, n_miss_c):>12}")
        lines.append("")

    if not has_bucket_data:
        lines.append("  (No per-bucket data available)")

    # OVERALL TTFT
    lines.append("")
    lines.append("-" * 80)
    lines.append("OVERALL LATENCY (All Request Sizes)")
    lines.append("-" * 80)
    lines.append("  'within noise': two runs of the same arm differ by as much.")
    lines.append("")

    ttft_metrics = [
        ("ttft_mean_ms", "Mean TTFT (ms)", True),
        ("p50_ttft_ms", "P50 TTFT (ms)", True),
        ("p95_ttft_ms", "P95 TTFT (ms)", True),
        ("p99_ttft_ms", "P99 TTFT (ms)", True),
        ("ttft_large_prefix_mean_ms", "  Large prefix, mean (ms)", True),
        ("ttft_large_prefix_p50_ms", "  Large prefix, P50 (ms)", True),
        ("e2e_mean_ms", "Whole Reply, mean (ms)", True),
        ("e2e_p50_ms", "Whole Reply, P50 (ms)", True),
        ("e2e_p95_ms", "Whole Reply, P95 (ms)", True),
        ("e2e_p99_ms", "Whole Reply, P99 (ms)", True),
        ("tpot_p50_ms", "P50 per Output Token (ms)", True),
        ("tpot_p99_ms", "P99 per Output Token (ms)", True),
        ("ttft_cache_hit_p50_ms", "Route-consistent P50 (ms)", True),
        ("ttft_cache_hit_p99_ms", "Route-consistent P99 (ms)", True),
        ("ttft_cache_miss_p50_ms", "Route-changed P50 (ms)", True),
        ("ttft_cache_miss_p99_ms", "Route-changed P99 (ms)", True),
    ]

    lines.append(f"{'Metric':<25} {'Baseline':>12} {'New':>12} {'Change':>30}")
    for key, name, lower_is_better in ttft_metrics:
        baseline_val = getattr(baseline, key, None)
        new_val = getattr(new, key, None)
        if baseline_val is None and new_val is None:
            continue
        baseline_str = f"{baseline_val:.1f}" if baseline_val is not None else "N/A"
        new_str = f"{new_val:.1f}" if new_val is not None else "N/A"
        change_str = format_change(baseline_val, new_val, lower_is_better,
                                   noise_pct=_noise_floor_pct(key))
        lines.append(f"{name:<25} {baseline_str:>12} {new_str:>12} {change_str:>30}")

    # REQUEST STATS
    lines.append("")
    lines.append("-" * 80)
    lines.append("REQUEST STATISTICS")
    lines.append("-" * 80)

    request_metrics = [
        ("offered_rate_rps", "Offered Requests/sec", None),
        ("total_requests", "Total Requests", None),
        ("failed_requests", "Failed (errors)", True),
        ("incomplete_requests", "Incomplete", True),
        ("killed_in_flight", "Running at the End", True),
        ("late_starts", "Started Late", True),
        ("incomplete_rate_pct", "Incomplete Rate (%)", True),
        ("failure_rate_pct", "Failure Rate (%)", True),
        ("bad_request_rate_pct", "Bad, client/server (%)", True),
        ("requests_per_sec", "Requests/sec", None),
        ("output_tokens_per_second", "Output Tokens/sec", None),
        ("sync_errors", "Sync Errors", True),
    ]

    lines.append(f"{'Metric':<25} {'Baseline':>12} {'New':>12} {'Change':>30}")
    for key, name, lower_is_better in request_metrics:
        baseline_val = getattr(baseline, key, None)
        new_val = getattr(new, key, None)
        if baseline_val is None and new_val is None:
            continue
        baseline_str = f"{baseline_val:.1f}" if baseline_val is not None else "N/A"
        new_str = f"{new_val:.1f}" if new_val is not None else "N/A"
        change_str = format_change(baseline_val, new_val, lower_is_better)
        lines.append(f"{name:<25} {baseline_str:>12} {new_str:>12} {change_str:>30}")

    lines.append("  " + _LOAD_NOTES[_is_open_loop([baseline, new])])

    # RANVIER OVERHEAD (optional - only shown if data available)
    has_overhead = (baseline.routing_latency_p50_ms is not None or new.routing_latency_p50_ms is not None)
    if has_overhead:
        lines.append("")
        lines.append("-" * 80)
        lines.append("RANVIER OVERHEAD (from Prometheus metrics)")
        lines.append("-" * 80)

        overhead_metrics = [
            ("routing_latency_p50_ms", "Routing Decision P50 (ms)", True),
            ("routing_latency_p99_ms", "Routing Decision P99 (ms)", True),
            ("tokenization_latency_p50_ms", "  - Tokenization P50 (ms)", True),
            ("tokenization_latency_p99_ms", "  - Tokenization P99 (ms)", True),
            ("primary_tokenization_latency_p50_ms", "    - Primary P50 (ms)", True),
            ("primary_tokenization_latency_p99_ms", "    - Primary P99 (ms)", True),
            ("boundary_detection_latency_p50_ms", "    - Boundary Detect P50 (ms)", True),
            ("boundary_detection_latency_p99_ms", "    - Boundary Detect P99 (ms)", True),
            ("art_lookup_latency_p50_ms", "  - ART Lookup P50 (ms)", True),
            ("art_lookup_latency_p99_ms", "  - ART Lookup P99 (ms)", True),
            ("connect_latency_p50_ms", "Backend Connect P50 (ms)", True),
            ("connect_latency_p99_ms", "Backend Connect P99 (ms)", True),
        ]

        lines.append(f"{'Metric':<30} {'Baseline':>12} {'New':>12} {'Change':>30}")
        for key, name, lower_is_better in overhead_metrics:
            baseline_val = getattr(baseline, key, None)
            new_val = getattr(new, key, None)
            if baseline_val is None and new_val is None:
                continue
            baseline_str = f"{baseline_val:.2f}" if baseline_val is not None else "N/A"
            new_str = f"{new_val:.2f}" if new_val is not None else "N/A"
            change_str = format_change(baseline_val, new_val, lower_is_better)
            lines.append(f"{name:<30} {baseline_str:>12} {new_str:>12} {change_str:>30}")

    # ROUTING COUNTERS (Prometheus) — affinity-thrashing fingerprint.
    # See .dev-context/investigation-289-routing-regression.md: the
    # load_aware_fallbacks_total counter is the single signal that
    # distinguishes affinity-thrashing from other regressions.
    has_routing_counters = (
        baseline.load_aware_fallbacks_total is not None
        or new.load_aware_fallbacks_total is not None
        or baseline.residency_route_downgrades_total is not None
        or new.residency_route_downgrades_total is not None
        or baseline.backend_active_requests
        or new.backend_active_requests
    )
    if has_routing_counters:
        lines.append("")
        lines.append("-" * 80)
        lines.append("ROUTING COUNTERS (from Prometheus /metrics dump)")
        lines.append("-" * 80)

        def _fmt_count(v):
            return "N/A" if v is None else str(int(v))

        # How many ranvier nodes were actually scraped (counters are summed across
        # them). A "1" here on a multi-node cluster means a partial capture —
        # surfaced so undercounted counters are not mistaken for low activity.
        ns_b = baseline.prometheus_nodes_scraped
        ns_n = new.prometheus_nodes_scraped
        if ns_b is not None or ns_n is not None:
            lines.append(
                f"  nodes scraped: baseline={ns_b if ns_b is not None else 'N/A'} "
                f"new={ns_n if ns_n is not None else 'N/A'} (counters summed across nodes)"
            )
            if False in (baseline.counters_differenced, new.counters_differenced):
                lines.append("  no start-of-run snapshot for every node: the counters also cover the warm-up")

        # Load-aware fallback counter (cumulative since process start). High
        # values relative to total_requests indicate the load-aware logic is
        # firing constantly — investigation #289's "30u" or "flapping" failure
        # mode depending on which side the spike is on.
        b_fb = baseline.load_aware_fallbacks_total
        n_fb = new.load_aware_fallbacks_total
        b_fb_pct = (b_fb / baseline.total_requests * 100.0) if (b_fb and baseline.total_requests) else None
        n_fb_pct = (n_fb / new.total_requests * 100.0) if (n_fb and new.total_requests) else None
        b_fb_str = f"{_fmt_count(b_fb)}" + (f" ({b_fb_pct:.1f}%)" if b_fb_pct is not None else "")
        n_fb_str = f"{_fmt_count(n_fb)}" + (f" ({n_fb_pct:.1f}%)" if n_fb_pct is not None else "")
        lines.append(f"  load_aware_fallbacks_total:        baseline={b_fb_str}  new={n_fb_str}")
        lines.append("  (percent = fallbacks / total_requests; high % suggests load-aware affinity thrashing)")

        # Cache-residency downgrade counter (#527) — the OTHER diversion source.
        # If this is high while load_aware_fallbacks is low, residency routing
        # (not load-aware) is breaking prefix affinity. Both must be considered
        # when reading a 30u miss-tail regression.
        b_rd = baseline.residency_route_downgrades_total
        n_rd = new.residency_route_downgrades_total
        if b_rd is not None or n_rd is not None:
            b_rd_pct = (b_rd / baseline.total_requests * 100.0) if (b_rd and baseline.total_requests) else None
            n_rd_pct = (n_rd / new.total_requests * 100.0) if (n_rd and new.total_requests) else None
            b_rd_str = f"{_fmt_count(b_rd)}" + (f" ({b_rd_pct:.1f}%)" if b_rd_pct is not None else "")
            n_rd_str = f"{_fmt_count(n_rd)}" + (f" ({n_rd_pct:.1f}%)" if n_rd_pct is not None else "")
            lines.append(f"  residency_route_downgrades_total: baseline={b_rd_str}  new={n_rd_str}")
            lines.append("  (percent = downgrades / total_requests; high % means residency routing is diverting ART hits)")

        # Residency-signal health — distinguishes "feature inert because no cache
        # pressure" from "feature off / signal broken". If downgrades=0 but
        # received>0 and cache_size>0, the feature is LIVE and just never crossed
        # the residency threshold (need more cache pressure to exercise it).
        n_recv = new.cache_states_received_total
        n_sent = new.cache_states_sent_total
        n_size = new.residency_cache_size
        if n_recv is not None or n_sent is not None or n_size is not None:
            lines.append(
                f"  residency signal (new): cache_states sent={_fmt_count(n_sent)} "
                f"received={_fmt_count(n_recv)}, residency_cache_size={_fmt_count(n_size)}"
            )
            n_rd_v = new.residency_route_downgrades_total
            if (n_rd_v == 0) and ((n_recv or 0) > 0) and ((n_size or 0) > 0):
                lines.append(
                    "  -> residency LIVE but never fired: cache never crossed the threshold "
                    "(no cache pressure). Lower --gpu-mem-util or raise load to exercise it."
                )
            elif (n_recv == 0 or n_size == 0):
                lines.append(
                    "  -> residency signal NOT flowing (received/cache_size 0): check gossip / vLLM scrape "
                    "before trusting a residency A/B."
                )

        # Native KV-event subscriber — the block-exact residency signal. Printed
        # when either arm saw any native op, or when a manifest says the run
        # asked for it (bench.sh --kv-events): then a zero IS the finding, the
        # stream never connected and the arm ran on probabilistic residency.
        def _native_any(r) -> bool:
            return any((getattr(r, k, None) or 0) > 0 for k in _NATIVE_KEYS)

        kv_requested = (_manifest_kv_events_enabled(new.source_file)
                        or _manifest_kv_events_enabled(baseline.source_file))
        if _native_any(baseline) or _native_any(new) or kv_requested:
            def _native_row(r) -> str:
                return ", ".join(
                    f"{k[len('native_'):-len('_total')]}={_fmt_count(getattr(r, k, None))}"
                    for k in _NATIVE_KEYS
                )
            lines.append(f"  native KV events (baseline): {_native_row(baseline)}")
            lines.append(f"  native KV events (new):      {_native_row(new)}")

            def _replica_row(r) -> str:
                return ", ".join(
                    f"{k[len('replica_'):-len('_total')]}={_fmt_count(getattr(r, k, None))}"
                    for k in _REPLICA_KEYS
                )
            rep_holders = (_manifest_replication_max_holders(new.source_file)
                           or _manifest_replication_max_holders(baseline.source_file))
            lines.append(f"  replication (baseline):      {_replica_row(baseline)}")
            lines.append(f"  replication (new):           {_replica_row(new)}"
                         + (f"  [max_holders={rep_holders}]" if rep_holders else ""))
            if rep_holders and rep_holders >= 2 and not (new.replica_designations_total or 0):
                lines.append(
                    "  -> replication REQUESTED (max_holders >= 2) but replica_designations=0 on the new "
                    "arm: designation never fired, so this run measured holder-aware dispatch alone "
                    "(BACKLOG §28 Step 8, read first)."
                )
            elif (rep_holders and (new.replica_designations_total or 0) > 0
                  and not (new.replica_dispatches_total or 0)):
                lines.append(
                    "  -> replica_dispatches=0 with designations > 0: the stream never confirmed a "
                    "replica (evicted before overflow reached it); the mechanism is untested, not refuted."
                )
            def _alignment_row(r) -> str:
                return ", ".join(
                    f"{k[len('native_'):-len('_backends')]}={_fmt_count(getattr(r, k, None))}"
                    for k in _ALIGNMENT_KEYS
                )
            if any(getattr(r, k, None) is not None for r in (baseline, new) for k in _ALIGNMENT_KEYS):
                lines.append(f"  alignment probe (baseline):  {_alignment_row(baseline)}")
                lines.append(f"  alignment probe (new):       {_alignment_row(new)}"
                             "  [backends by verdict, summed over nodes]")
                if (new.native_misaligned_backends or 0) > 0:
                    lines.append(
                        f"  -> alignment probe: {new.native_misaligned_backends} backend-node pair(s) "
                        "MISALIGNED on the new arm: Ranvier and those backends tokenize the routing "
                        "prefix differently, so their streams can never match a routing key "
                        f"({new.native_quarantined_backends or 0} quarantined to stream-off routing). "
                        "Check --chat-template and --tokenizer (BACKLOG §30)."
                    )
            if kv_requested and not _native_any(new):
                lines.append(
                    "  -> native KV events REQUESTED (--kv-events) but kv_ops=0 on the new arm: the ZMQ "
                    "stream never delivered; this arm ran on probabilistic residency. Check the vLLM "
                    "--kv-events-config publisher and RANVIER_KV_EVENTS_ENABLED before reading the result."
                )
            elif new.native_routing_key_matches_total == 0:
                lines.append(
                    "  -> native KV events flowing but routing_key_matches=0 on the new arm: no "
                    "stream entry ever landed on a routing key, so Ranvier and vLLM tokenize "
                    "differently (tokenizer or chat template). Every verified / holder / replica "
                    "counter above read learned-route entries, not the backends' caches "
                    "(BACKLOG §29)."
                )
            elif _native_any(new):
                lines.append(
                    "  (verified_hits = ART hits the stream confirmed resident; holder_redirects / "
                    "verified_cold_honored = verified-cold hits served by another verified holder / kept "
                    "on the home; verified_evictions = cold hits downgraded to re-placement (0 since the "
                    "2026-10-11 policy); routes_materialized = PUSH routes learned from BlockStored; "
                    "stream_resets > 0 means sequence gaps wiped a backend's ledger; stream_completes "
                    "= streams seen from publisher sequence 0, so absence counts as eviction; "
                    "absence_untrusted > 0 means hits on an incomplete stream fell back to gossip)"
                )

        # Per-backend request distribution. Print as sorted list with min/max
        # and a Gini coefficient — hot-spotting from prefix concentration
        # shows up as a high Gini (>0.3 is suspicious on a uniform workload).
        # Uses the module-level _gini_coefficient (also stored on the result).
        _gini = _gini_coefficient

        def _render_dist(label, dist):
            if not dist:
                lines.append(f"  {label}: (no per-backend data)")
                return
            try:
                pairs = sorted(dist.items(), key=lambda kv: int(kv[0]))
            except ValueError:
                pairs = sorted(dist.items())
            vals = [v for _, v in pairs]
            mn, mx = min(vals), max(vals)
            g = _gini(vals)
            list_str = ", ".join(f"b{k}={int(v) if v == int(v) else v:.1f}" for k, v in pairs)
            g_str = f"{g:.3f}" if g is not None else "N/A"
            lines.append(f"  {label}: min={mn:.0f} max={mx:.0f} gini={g_str}")
            lines.append(f"    [{list_str}]")

        lines.append("  requests completed per backend:")
        _render_dist("baseline backend dist", baseline.backend_active_requests or {})
        _render_dist("new      backend dist", new.backend_active_requests or {})

    lines.append("")
    lines.append("-" * 80)

    # Summary
    lines.append("")
    lines.append("SUMMARY:")
    if new.cache_hit_rate_pct and baseline.cache_hit_rate_pct:
        improvement = new.cache_hit_rate_pct - baseline.cache_hit_rate_pct
        lines.append(f"  Route Consistency: {baseline.cache_hit_rate_pct:.1f}% -> {new.cache_hit_rate_pct:.1f}% ({improvement:+.1f} pp)")
    if new.kv_prefix_cache_hit_rate_pct is not None and baseline.kv_prefix_cache_hit_rate_pct is not None:
        kv_delta = new.kv_prefix_cache_hit_rate_pct - baseline.kv_prefix_cache_hit_rate_pct
        lines.append(f"  KV Prefix-Cache Hit: {baseline.kv_prefix_cache_hit_rate_pct:.1f}% -> {new.kv_prefix_cache_hit_rate_pct:.1f}% ({kv_delta:+.1f} pp)")
    for key, name in (("p50_ttft_ms", "P50 TTFT"), ("p95_ttft_ms", "P95 TTFT"),
                      ("p99_ttft_ms", "P99 TTFT"), ("e2e_mean_ms", "Whole reply, mean")):
        b, n = getattr(baseline, key), getattr(new, key)
        if b and n is not None:
            lines.append(f"  {name}: {b:.1f} -> {n:.1f} ms ({(n - b) / b * 100:+.1f}%)")
    if bad > MAX_BAD_REQUEST_RATE_PCT:
        lines.append(f"  *** Up to {bad:.1f}% of the requests failed: these changes are not a result ***")
    else:
        lines.append("  One pair of runs is not a result; bench-runner.sh repeats and aggregates.")

    lines.append("=" * 80)

    return "\n".join(lines)


# =============================================================================
# CLI Commands
# =============================================================================

# =============================================================================
# Repeat-run aggregation
# =============================================================================
# The #1 documented confound in the benchmark history is run-to-run variance
# (identical back-to-back configs giving P99 -37% vs +31%; transient hot-spotting
# in 2-of-4 runs). A single run is not a result. These helpers aggregate N repeat
# runs of the SAME config into median/IQR and, crucially, REFUSE TO CONCLUDE when
# the repeats disagree or the change is no larger than noise makes it — so the tooling
# reports "no reliable effect" instead of letting a human cherry-pick the best run.
# See .dev-context/benchmark-tooling-review-2026-07-05.md (F3) and BACKLOG §25.

# Metrics an A/B verdict can be drawn on. Of these, a smaller value is better:
_LOWER_IS_BETTER = {
    "p50_ttft_ms", "p75_ttft_ms", "p90_ttft_ms", "p95_ttft_ms", "p99_ttft_ms", "ttft_mean_ms",
    "ttft_large_prefix_mean_ms", "ttft_large_prefix_p50_ms",
    "e2e_mean_ms", "e2e_p50_ms", "e2e_p95_ms", "e2e_p99_ms",
    "ttft_cache_hit_p50_ms", "ttft_cache_hit_p99_ms",
    "ttft_cache_miss_p50_ms", "ttft_cache_miss_p99_ms",
    "ttft_large_hit_p50_ms", "ttft_large_hit_p99_ms",
    "ttft_large_miss_p50_ms", "ttft_large_miss_p99_ms",
    "ttft_xlarge_hit_p50_ms", "ttft_xlarge_hit_p99_ms",
    "ttft_xlarge_miss_p50_ms", "ttft_xlarge_miss_p99_ms",
    "tpot_p50_ms", "tpot_p99_ms",
    "routing_latency_p50_ms", "routing_latency_p99_ms",
    "avg_response_time_ms", "incomplete_rate_pct", "failure_rate_pct", "bad_request_rate_pct",
    "backend_request_gini",
}
# ...and of these, a larger one:
_HIGHER_IS_BETTER = {
    "cache_hit_rate_pct", "kv_prefix_cache_hit_rate_pct", "kv_prompt_tokens_cached_pct",
    "tokens_per_second", "output_tokens_per_second", "requests_per_sec", "total_requests",
}

# Numeric metrics summarized per repeat set. Explicit (not "every numeric field")
# so the table stays readable and stable across schema growth.
_AGG_METRICS = [
    "ttft_mean_ms", "p50_ttft_ms", "p90_ttft_ms", "p95_ttft_ms", "p99_ttft_ms",
    "ttft_large_prefix_mean_ms", "ttft_large_prefix_p50_ms",
    "e2e_mean_ms", "e2e_p50_ms", "e2e_p95_ms", "e2e_p99_ms",
    "tpot_p50_ms", "tpot_p99_ms",
    "cache_hit_rate_pct", "kv_prefix_cache_hit_rate_pct", "kv_prompt_tokens_cached_pct",
    "ttft_cache_miss_p99_ms", "tokens_per_second", "output_tokens_per_second",
    "requests_per_sec", "incomplete_rate_pct", "failure_rate_pct", "bad_request_rate_pct",
    "total_requests",
]

# The metrics of an A/B that get their own line beside the verdict.
_DESCRIBED_METRICS = ("p50_ttft_ms", "p95_ttft_ms", "p99_ttft_ms", "ttft_mean_ms", "e2e_mean_ms")

# Flag a pair whose treatment P99 is this much worse: prefix routing may have sent too
# many requests to one backend. (Until 2027 the flag also asked for a route consistency
# of 80%, which no measured arm has reached.)
_HOTSPOT_P99_FACTOR = 1.25
# Flag a repeat whose P99 is this far from the median of its arm: three times the
# standard deviation of October's arms. (Q3 + 1.5 IQR can't be exceeded at n=3.)
_OUTLIER_PCT = 15.0
# More late requests than this, and the users were the limit, not the offered rate.
MAX_LATE_START_PCT = 1.0
# Two-sided 5% points of Student's t for n-1 degrees of freedom, and the value for a
# standard deviation pooled over October's pairs (25 degrees of freedom).
_T_CRITICAL = {2: 12.71, 3: 4.30, 4: 3.18, 5: 2.78, 6: 2.57, 7: 2.45, 8: 2.36}
_T_CRITICAL_MORE = 2.31
_T_CRITICAL_POOLED = 2.06


def _quartiles(xs: List[float]):
    """(Q1, Q3) via the inclusive method. Degenerate but well-defined for n<=1."""
    s = sorted(xs)
    n = len(s)
    if n == 0:
        return (None, None)
    if n == 1:
        return (s[0], s[0])
    q1, _q2, q3 = statistics.quantiles(s, n=4, method="inclusive")
    return (q1, q3)


def _summarize_metric(values: List[Optional[float]]) -> Optional[Dict[str, Any]]:
    """median/IQR/min/max/n over the non-None values, or None if nothing present."""
    xs = [float(v) for v in values if v is not None]
    if not xs:
        return None
    q1, q3 = _quartiles(xs)
    return {
        "n": len(xs),
        "median": statistics.median(xs),
        "q1": q1,
        "q3": q3,
        "iqr": (q3 - q1) if (q1 is not None and q3 is not None) else None,
        "min": min(xs),
        "max": max(xs),
    }


def _pct_change(baseline: Optional[float], new: Optional[float]) -> Optional[float]:
    """Signed percent change new-vs-baseline; None if not computable."""
    if baseline is None or new is None or baseline == 0:
        return None
    return (new - baseline) / abs(baseline) * 100.0


def aggregate_runs(runs: List[BenchmarkResults],
                   metrics: Optional[List[str]] = None) -> Dict[str, Any]:
    """Single-arm aggregation: per-metric median/IQR across N repeats of one config.

    Also flags repeats whose P99 is far from the median of the arm.
    """
    metrics = metrics or _AGG_METRICS
    per_metric: Dict[str, Any] = {}
    for m in metrics:
        summ = _summarize_metric([getattr(r, m, None) for r in runs])
        if summ is not None:
            per_metric[m] = summ

    outliers = []
    p99s = [getattr(r, "p99_ttft_ms", None) for r in runs]
    p99_summ = per_metric.get("p99_ttft_ms")
    if p99_summ and p99_summ["n"] >= 3:
        for i, v in enumerate(p99s):
            off = _pct_change(p99_summ["median"], v)
            if off is not None and abs(off) > _OUTLIER_PCT:
                outliers.append({"repeat": i + 1, "p99_ttft_ms": v, "off_median_pct": off})

    return {
        "mode": "single-arm",
        "n_repeats": len(runs),
        "ttft_sources": sorted({(r.ttft_source or "unknown") for r in runs}),
        "metrics": per_metric,
        "worst_bad_request_rate_pct": max(((r.bad_request_rate_pct or 0.0) for r in runs), default=0.0),
        "p99_outliers": outliers,
    }


def _judge(deltas: List[float], metric: str, n_pairs: int) -> Dict[str, Any]:
    """Whether the percent changes of N repeats show an effect on ``metric``.

    It is reliable when there are at least three repeats, all moved the same way, and
    their mean is larger than noise makes it in 19 of 20 cases. The noise is the larger
    of October's (see _PAIR_SD_PCT) and the repeats' own; without a figure from October
    the repeats' own, with the much higher limit that three values allow.
    Until 2027 three repeats with the same sign were enough. Without any real
    difference that happens one time in four; with this rule, about one in thirty
    (one in twelve, should the noise of a P99 be 10% instead of October's 7%).
    """
    summary = _summarize_metric(deltas)
    result = {"metric": metric, "delta_pct": summary, "mean_pct": None, "needed_pct": None,
              "agreeing_pairs": 0, "reliable": False}
    missing = "" if len(deltas) == n_pairs else f"; {n_pairs - len(deltas)} of {n_pairs} repeats have no value for it"
    if summary is None or summary["n"] < 2:
        result["verdict"] = "INSUFFICIENT DATA (need >= 2 valid repeats)" + missing
        return result

    n, mean = summary["n"], statistics.fmean(deltas)
    improved = (mean < 0) == (metric in _LOWER_IS_BETTER)
    agreeing = sum(1 for d in deltas if d * mean > 0)
    own_sd = statistics.stdev(deltas)
    if metric in _PAIR_SD_PCT:
        sd, critical = max(_PAIR_SD_PCT[metric], own_sd), _T_CRITICAL_POOLED
    else:
        sd, critical = own_sd, _T_CRITICAL.get(n, _T_CRITICAL_MORE)
    needed = critical * sd / n ** 0.5
    result.update(mean_pct=mean, needed_pct=needed, agreeing_pairs=agreeing)

    direction = "IMPROVEMENT" if improved else "REGRESSION"
    facts = (f"mean {mean:+.1f}%, median {summary['median']:+.1f}% on {metric} ({agreeing}/{n} repeats agree; "
             f"IQR {summary['q1']:+.1f}…{summary['q3']:+.1f}; noise reaches ±{needed:.1f}%)")
    if agreeing < n:
        if summary["q1"] <= 0 <= summary["q3"]:
            verdict = f"NO RELIABLE EFFECT: {facts}"
        else:
            verdict = f"MIXED: {facts} — not reliable: {n - agreeing} repeat(s) did not move that way"
    elif n < 3:
        verdict = f"CONSISTENT {direction}: {facts} — too few repeats to call reliable (need >= 3)"
    elif abs(mean) < needed:
        verdict = f"NO RELIABLE EFFECT: {facts} — all repeats agree, but noise alone does this"
    else:
        verdict = f"CONSISTENT {direction}: {facts}"
        result["reliable"] = True
    result["verdict"] = verdict + missing
    return result


def aggregate_compare(baseline_runs: List[BenchmarkResults],
                      treatment_runs: List[BenchmarkResults],
                      discriminating_metric: str = "p99_ttft_ms",
                      arm_orders: Optional[List[Optional[str]]] = None,
                      max_bad_rate: float = MAX_BAD_REQUEST_RATE_PCT) -> Dict[str, Any]:
    """Paired A/B aggregation: baseline[i] vs treatment[i] over N repeats.

    ``arm_orders[i]`` ("rr-first" / "prefix-first" / None) is the physical arm
    order of pair i, read from its manifest by cmd_aggregate. The per-order
    medians it enables matter because the arm that runs second inherits vLLM's
    warm KV cache unless bench.sh reset it (2026-10-06: 8B prefix-first repeats
    were ~9 points weaker than rr-first ones); with three alternating repeats the
    overall median is always an rr-first value, so the split is reported beside it.

    The verdict is _judge's on the discriminating metric; "described" has the same
    judgement for the other main metrics, which explain the verdict and don't replace it.
    A verdict is never reliable when any run lost more than ``max_bad_rate`` percent
    of its requests, or when the users of an open loop could not keep up with the rate.
    Also flags pairs whose treatment P99 is much worse than the baseline's.
    """
    if discriminating_metric not in _LOWER_IS_BETTER | _HIGHER_IS_BETTER:
        raise ValueError(f"no verdict can be drawn on '{discriminating_metric}'; choose one of: "
                         + ", ".join(sorted(_LOWER_IS_BETTER | _HIGHER_IS_BETTER)))
    n = min(len(baseline_runs), len(treatment_runs))
    pairs = list(zip(baseline_runs[:n], treatment_runs[:n]))
    all_runs = list(baseline_runs) + list(treatment_runs)

    def _deltas(metric: str) -> List[Optional[float]]:
        return [_pct_change(getattr(b, metric, None), getattr(t, metric, None)) for b, t in pairs]

    def _judged(metric: str) -> Dict[str, Any]:
        return _judge([d for d in _deltas(metric) if d is not None], metric, n)

    per_pair = []
    hotspots = []
    by_order_vals: Dict[str, List[float]] = {}
    for i, ((base, treat), d) in enumerate(zip(pairs, _deltas(discriminating_metric))):
        order = arm_orders[i] if arm_orders and i < len(arm_orders) else None
        per_pair.append({"repeat": i + 1, "baseline": getattr(base, discriminating_metric, None),
                         "treatment": getattr(treat, discriminating_metric, None), "pct_change": d,
                         "arm_order": order})
        if d is not None and order:
            by_order_vals.setdefault(order, []).append(d)
        bp99, tp99 = base.p99_ttft_ms, treat.p99_ttft_ms
        if bp99 and tp99 and tp99 > bp99 * _HOTSPOT_P99_FACTOR:
            hotspots.append({"repeat": i + 1, "baseline_p99_ms": bp99, "treatment_p99_ms": tp99,
                             "request_gini": treat.backend_request_gini})

    by_order = {
        order: {"n": len(vals), "median": statistics.median(vals), "values": vals}
        for order, vals in by_order_vals.items()
    }

    judged = _judged(discriminating_metric)
    verdict, reliable = judged["verdict"], judged["reliable"]
    problems = []
    worst = max((r.bad_request_rate_pct or 0.0) for r in all_runs)
    if worst > max_bad_rate:
        problems.append(f"up to {worst:.1f}% of a run's requests failed or stayed incomplete "
                        f"(limit {max_bad_rate:g}%)")
    late = max((100.0 * (r.late_starts or 0) / r.total_requests if r.total_requests else 0.0) for r in all_runs)
    if late > MAX_LATE_START_PCT:
        problems.append(f"up to {late:.1f}% of a run's requests started late because all users were busy "
                        f"(limit {MAX_LATE_START_PCT:g}%): lower --rate or raise --users")
    if problems:
        reliable = False
        verdict = f"NOT RELIABLE: {'; '.join(problems)}. Without that: {verdict}"

    baseline_agg, treatment_agg = aggregate_runs(baseline_runs), aggregate_runs(treatment_runs)
    return {
        "mode": "paired-ab",
        "worst_bad_request_rate_pct": worst,
        "worst_late_start_pct": late,
        "ttft_sources": sorted({(r.ttft_source or "unknown") for r in all_runs}),
        "discriminating_metric": discriminating_metric,
        "lower_is_better": discriminating_metric in _LOWER_IS_BETTER,
        "n_pairs": n,
        "delta_pct": judged["delta_pct"],
        "mean_pct": judged["mean_pct"],
        "needed_pct": judged["needed_pct"],
        "per_pair": per_pair,
        "hotspots": hotspots,
        "verdict": verdict,
        "reliable": reliable,
        "agreeing_pairs": judged["agreeing_pairs"],
        "described": [d for d in (_judged(m) for m in _DESCRIBED_METRICS if m != discriminating_metric)
                      if d["delta_pct"]],
        "open_loop": _is_open_loop(all_runs),
        "load_change_pct": _judged("requests_per_sec")["mean_pct"],
        "by_arm_order": by_order,
        "baseline": baseline_agg["metrics"],
        "treatment": treatment_agg["metrics"],
        "p99_outliers": {"baseline": baseline_agg["p99_outliers"], "treatment": treatment_agg["p99_outliers"]},
    }


def _outlier_lines(outliers: List[Dict[str, Any]], arm: str = "") -> List[str]:
    return [f"  {arm}repeat {o['repeat']}: P99 {o['p99_ttft_ms']:.0f}ms, {o['off_median_pct']:+.0f}% "
            "from the median" for o in outliers]


def _fmt_stat(s: Optional[Dict[str, Any]]) -> str:
    if not s:
        return "n/a"
    # Print the Q1…Q3 RANGE, not just its width: the results doc quotes ranges
    # ("IQR −15.6…−8.5") and nothing used to print one.
    iqr = ""
    if s["iqr"] is not None:
        iqr = f", IQR {s['q1']:.1f}…{s['q3']:.1f} (width {s['iqr']:.1f})"
    return f"median {s['median']:.1f} [min {s['min']:.1f} .. max {s['max']:.1f}]{iqr} (n={s['n']})"


def _ttft_sources_line(agg: Dict[str, Any]) -> str:
    sources = agg.get("ttft_sources") or ["unknown"]
    line = f"TTFT source(s): {', '.join(sources)}"
    if any(src != "raw" for src in sources):
        line += "  *** not all runs carry raw-sample percentiles; Locust's table is approximated (±50 ms above 1 s) ***"
    return line


def format_aggregate(agg: Dict[str, Any]) -> str:
    """Human-readable rendering of an aggregate_runs / aggregate_compare result."""
    lines = []
    if agg["mode"] == "paired-ab":
        lines.append("=" * 72)
        lines.append(f"A/B AGGREGATE over {agg['n_pairs']} repeat(s) — "
                     f"discriminating metric: {agg['discriminating_metric']}")
        lines.append("=" * 72)
        lines.append(f"VERDICT: {agg['verdict']}")
        lines.append("  (CONSISTENT with 3 or more repeats = all moved the same way, by more than noise does)")
        lines.append(_ttft_sources_line(agg))
        ds = agg["delta_pct"]
        if ds:
            lines.append(f"  {agg['discriminating_metric']} %change: {_fmt_stat(ds)}")
        if agg["described"]:
            lines.append("")
            lines.append("The other main metrics by the same rule. They explain the verdict; don't pick among them:")
            for d in agg["described"]:
                lines.append(f"  {d['metric']:14s} {d['verdict']}")
        lines.append("")
        lines.append(_LOAD_NOTES[agg["open_loop"]])
        if agg["load_change_pct"] is not None and not agg["open_loop"]:
            lines.append(f"  The treatment arm carried {agg['load_change_pct']:+.1f}% requests/s on average.")
        lines.append("")
        lines.append("Per-repeat %change (treatment vs baseline):")
        for p in agg["per_pair"]:
            d = "n/a" if p["pct_change"] is None else f"{p['pct_change']:+.1f}%"
            order = f", {p['arm_order']}" if p.get("arm_order") else ""
            lines.append(f"  repeat {p['repeat']}: {d}  "
                         f"(baseline={p['baseline']}, treatment={p['treatment']}{order})")
        lines.append("Medians, baseline -> treatment:")
        for m in _AGG_METRICS:
            b, t = agg["baseline"].get(m), agg["treatment"].get(m)
            if b and t:
                lines.append(f"  {m:28s} {b['median']:.1f} -> {t['median']:.1f}")
        by_order = agg.get("by_arm_order") or {}
        if by_order:
            parts = [f"{o} {s['median']:+.1f}% (n={s['n']})"
                     for o, s in sorted(by_order.items())]
            lines.append("Per arm-order median: " + " · ".join(parts))
            if len(by_order) > 1:
                meds = [s["median"] for s in by_order.values()]
                spread = max(meds) - min(meds)
                lines.append(f"  (order spread {spread:.1f} points; the arm that runs second "
                             f"inherits vLLM's warm KV cache unless the compare header says it was reset)")
        if agg["hotspots"]:
            lines.append("")
            lines.append(f"⚠ HOT-SPOT? The treatment's P99 is over {_HOTSPOT_P99_FACTOR}x the baseline's in "
                         f"{len(agg['hotspots'])} repeat(s):")
            for h in agg["hotspots"]:
                gini = h["request_gini"]
                lines.append(f"  repeat {h['repeat']}: {h['treatment_p99_ms']:.0f}ms vs {h['baseline_p99_ms']:.0f}ms"
                             + (f"; Gini of the requests per backend {gini:.2f}" if gini is not None else ""))
        outliers = [line for arm, found in agg["p99_outliers"].items() for line in _outlier_lines(found, arm + " ")]
        if outliers:
            lines.append("")
            lines.append(f"⚠ P99 over {_OUTLIER_PCT:.0f}% from its arm's median. Look at that run, unless both arms "
                         "moved (each repeat has its own prompts):")
            lines += outliers
    else:
        lines.append("=" * 72)
        lines.append(f"AGGREGATE over {agg['n_repeats']} repeat(s)")
        lines.append("=" * 72)
        lines.append(_ttft_sources_line(agg))
        if agg["worst_bad_request_rate_pct"] > MAX_BAD_REQUEST_RATE_PCT:
            lines.append(f"*** up to {agg['worst_bad_request_rate_pct']:.1f}% of a run's requests failed or "
                         "stayed incomplete: the TTFT figures cover only the rest ***")
        for m, s in agg["metrics"].items():
            lines.append(f"  {m:24s} {_fmt_stat(s)}")
        if agg["p99_outliers"]:
            lines.append("")
            lines.append(f"⚠ P99 OUTLIER in {len(agg['p99_outliers'])} repeat(s) (over {_OUTLIER_PCT:.0f}% off):")
            lines += _outlier_lines(agg["p99_outliers"])
    return "\n".join(lines)


def _arm_order_for(path: str) -> Optional[str]:
    """The --order a report dir's manifest records (bench.sh defaults to rr-first
    under --compare); None when there is no manifest or the run was not an A/B."""
    m = load_manifest(path)
    cmd = (m or {}).get("command") or ""
    if not cmd or "--compare" not in cmd:
        return None
    hit = re.search(r"--order\s+(rr-first|prefix-first)", cmd)
    return hit.group(1) if hit else "rr-first"


def _resolve_run_input(path: str) -> BenchmarkResults:
    """Accept a report DIR (uses <dir>/benchmark.log), a .csv, or a log file."""
    p = Path(path)
    if path.endswith(".csv"):
        return load_csv_results(path)
    if p.is_dir():
        p = p / "benchmark.log"
        if not p.exists() and not p.with_name("FAILED").exists():
            raise FileNotFoundError(f"no benchmark.log in report dir: {path}")
    # bench.sh writes FAILED next to an arm's log when the arm is not a measurement: it
    # crashed, a backend died, too many requests failed, or the server ran another
    # routing mode than the arm's label. It must never enter a comparison.
    marker = p.with_name("FAILED")
    if marker.exists():
        reason = marker.read_text().strip() or "no reason recorded"
        raise SystemExit(f"refusing {path}: arm marked FAILED by bench.sh ({reason})")
    results = parse_benchmark_log(str(p))
    if results.total_requests == 0 and results.p99_ttft_ms is None:
        raise SystemExit(f"refusing {path}: the log holds no results (did the run finish?)")
    return results


# =============================================================================
# Run manifests (comparability guard)
# =============================================================================
# bench.sh writes manifest.json into every report dir (commit, argv, effective
# routing config, workload knobs, hardware, vLLM version). compare/aggregate read
# the WORKLOAD block and warn loudly when it differs across the runs being
# combined — otherwise two runs measured on different workloads get silently
# averaged into a meaningless "result" (F5 / the hand-copied-table failure mode).

def _manifest_path_for(path: str) -> Optional[Path]:
    p = Path(path)
    m = (p / "manifest.json") if p.is_dir() else (p.parent / "manifest.json")
    return m if m.exists() else None


def _manifest_kv_events_enabled(path: Optional[str]) -> bool:
    """True when the manifest beside `path` records routing.kv_events_enabled=true
    (bench.sh --kv-events). False for no manifest, older manifests, or any path
    that is not a report dir / log file."""
    if not path:
        return False
    m = load_manifest(path)
    if not m:
        return False
    routing = m.get("routing") or {}
    return str(routing.get("kv_events_enabled", "")).lower() == "true"


def _manifest_replication_max_holders(path: Optional[str]) -> int:
    """routing.replication_max_holders from the manifest beside `path`
    (bench.sh --replication); 0 for no manifest, older manifests or a bad value."""
    if not path:
        return 0
    m = load_manifest(path)
    if not m:
        return 0
    try:
        return int((m.get("routing") or {}).get("replication_max_holders", 0) or 0)
    except (TypeError, ValueError):
        return 0


def load_manifest(path: str) -> Optional[Dict[str, Any]]:
    """Load manifest.json beside a report dir / log file, or None if absent/bad."""
    mp = _manifest_path_for(path)
    if mp is None:
        return None
    try:
        with open(mp) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def workload_mismatches(manifests: List[Dict[str, Any]]) -> List[str]:
    """Workload keys that are NOT identical across all given manifests."""
    workloads = [m.get("workload", {}) for m in manifests if m]
    if len(workloads) < 2:
        return []
    keys = set()
    for w in workloads:
        keys.update(w.keys())
    diffs = []
    for k in sorted(keys):
        vals = {json.dumps(w.get(k), sort_keys=True) for w in workloads}
        if len(vals) > 1:
            diffs.append(k)
    return diffs


def _setup_of(m: Dict[str, Any]) -> Dict[str, Any]:
    """What a run's figures depend on besides its workload. Leaves out what the arms of
    one A/B always differ in: the routing mode and which arm ran first."""
    setup: Dict[str, Any] = {
        "Ranvier image": (m.get("server_image") or {}).get("id"),
        "commit": m.get("commit"),
        "vLLM version": m.get("vllm_version"),
        "KV cache per backend": (m.get("regime") or {}).get("kv_cache_tokens_min"),
        "prefix working set": (m.get("regime") or {}).get("prefix_working_set_tokens_est"),
    }
    for block, left_out in (("hardware", ()), ("procedure", ("arm_order",)), ("routing", ("mode",))):
        for key, value in (m.get(block) or {}).items():
            if key not in left_out:
                setup[f"{block} {key}"] = value
    return setup


def setup_mismatches(manifests: List[Dict[str, Any]]) -> Dict[str, List[Any]]:
    """Setup items recorded by every manifest that are not the same in all of them.
    vLLM's cache size varies by a few blocks from start to start; 2% is the same size."""
    setups = [_setup_of(m) for m in manifests if m]
    if len(setups) < 2:
        return {}
    diffs = {}
    for key in setups[0]:
        values = [s.get(key) for s in setups]
        if key == "KV cache per backend" and None not in values and max(values) <= 1.02 * min(values):
            continue
        if None not in values and len({json.dumps(v, sort_keys=True) for v in values}) > 1:
            diffs[key] = values
    return diffs


def warn_on_workload_mismatch(paths: List[str], repeats: int = 0) -> bool:
    """Print a loud stderr warning if the runs' workload knobs differ, and a note of
    every other recorded difference (image, vLLM version, routing settings, ...).

    With ``repeats``, the first N paths are one arm of N repeats and the rest the other
    arm: each repeat may then have its own prefix seed, but both its arms the same one.

    Returns True if the workloads differ. Missing manifests (older runs) are
    noted once but never block: the check is advisory.
    """
    manifests = [load_manifest(p) for p in paths]
    present = [m for m in manifests if m]
    if len(present) < len(paths):
        print(f"Note: {len(paths) - len(present)}/{len(paths)} run(s) have no "
              f"manifest.json — workload comparability is unverified for those.",
              file=sys.stderr)
    if len(present) < 2:
        return False
    other = setup_mismatches(present)
    if other:
        print("⚠ DIFFERENT SETUP: besides the routing mode, these runs also differ in:", file=sys.stderr)
        for key, values in other.items():
            print(f"  {key}: " + " | ".join(str(v) for v in values), file=sys.stderr)
    diffs = workload_mismatches(present)
    if repeats and "prefix_seed" in diffs:
        arms = [manifests[i:i + repeats] for i in range(0, len(manifests), repeats)]
        if not any("prefix_seed" in workload_mismatches([m for m in pair if m]) for pair in zip(*arms)):
            diffs.remove("prefix_seed")
    if not diffs:
        return False
    print("=" * 72, file=sys.stderr)
    print("⚠ WORKLOAD MISMATCH — these runs were NOT measured on the same workload;",
          file=sys.stderr)
    print("  comparing/aggregating them may be meaningless.", file=sys.stderr)
    print(f"  Differing knobs: {', '.join(diffs)}", file=sys.stderr)
    for i, (p, m) in enumerate(zip(paths, manifests)):
        if m:
            w = m.get("workload", {})
            print(f"  [{i + 1}] {p}: " + ", ".join(f"{k}={w.get(k)}" for k in diffs),
                  file=sys.stderr)
    print("=" * 72, file=sys.stderr)
    return True


def cmd_parse(args):
    """Parse command: Parse a benchmark log file."""
    try:
        results = parse_benchmark_log(args.input, args.type)

        # Determine output path
        if args.output:
            output_path = args.output
        else:
            input_path = Path(args.input)
            output_path = str(input_path.with_suffix(".csv"))

        # Write output
        if args.format == "json":
            if not args.output:
                output_path = str(Path(args.input).with_suffix(".json"))
            write_json(results, output_path)
        else:
            write_csv(results, output_path)

        print(f"Parsed: {args.input}")
        print(f"Output: {output_path}")
        print(f"Type:   {results.benchmark_type}")

        if args.summary:
            print_summary(results)

    except FileNotFoundError:
        print(f"Error: File not found: {args.input}", file=sys.stderr)
        return 1
    except Exception as e:
        print(f"Error parsing: {e}", file=sys.stderr)
        return 1

    return 0


def cmd_summary(args):
    """Summary command: Show human-readable summary."""
    try:
        filepath = args.input

        # Detect if input is CSV or log
        if filepath.endswith(".csv"):
            results = load_csv_results(filepath)
        else:
            results = parse_benchmark_log(filepath, args.type)

        print_summary(results)

    except FileNotFoundError:
        print(f"Error: File not found: {args.input}", file=sys.stderr)
        return 1
    except Exception as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1

    return 0


def cmd_compare(args):
    """Compare command: Compare two benchmark results."""
    try:
        baseline = _resolve_run_input(args.baseline)
        new = _resolve_run_input(args.new)

        # Comparability guard: loudly warn if the two runs' workload knobs differ.
        warn_on_workload_mismatch([args.baseline, args.new])

        # Compare and print
        comparison = compare_results(baseline, new)
        print(comparison)

    except FileNotFoundError as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1
    except Exception as e:
        print(f"Error comparing: {e}", file=sys.stderr)
        return 1

    return 0


def cmd_aggregate(args):
    """Aggregate command: median/IQR across N repeat runs, with a refuse-to-conclude verdict."""
    try:
        treatment = [_resolve_run_input(p) for p in args.inputs]
        # Comparability guard: warn if the runs being aggregated differ on workload.
        warn_on_workload_mismatch(list(args.inputs) + list(args.baseline or []), repeats=len(args.inputs))
        if args.baseline:
            baseline = [_resolve_run_input(p) for p in args.baseline]
            if len(baseline) != len(treatment):
                print(f"Error: --baseline count ({len(baseline)}) must match "
                      f"inputs count ({len(treatment)}) for paired A/B aggregation",
                      file=sys.stderr)
                return 1
            agg = aggregate_compare(baseline, treatment, args.metric,
                                    arm_orders=[_arm_order_for(p) for p in args.inputs],
                                    max_bad_rate=args.max_bad_rate)
        else:
            agg = aggregate_runs(treatment)

        print(format_aggregate(agg))

        if args.json:
            with open(args.json, "w") as f:
                json.dump(agg, f, indent=2)
            print(f"\nWrote structured aggregate: {args.json}")

    except FileNotFoundError as e:
        print(f"Error: {e}", file=sys.stderr)
        return 1
    except Exception as e:
        print(f"Error aggregating: {e}", file=sys.stderr)
        return 1

    return 0


def cmd_export(args):
    """Export command: Export results to different formats."""
    try:
        # Load results
        if args.input.endswith(".csv"):
            results = load_csv_results(args.input)
        else:
            results = parse_benchmark_log(args.input, args.type)

        # Export based on format
        if args.format == "markdown":
            output = format_markdown_table(results)
            if args.output:
                with open(args.output, "w") as f:
                    f.write(output)
            else:
                print(output)

        elif args.format == "json":
            output = json.dumps(results.to_dict(), indent=2)
            if args.output:
                with open(args.output, "w") as f:
                    f.write(output)
            else:
                print(output)

        elif args.format == "csv":
            if args.output:
                write_csv(results, args.output)
            else:
                # Print CSV to stdout
                row = results.to_csv_row()
                writer = csv.DictWriter(sys.stdout, fieldnames=row.keys())
                writer.writeheader()
                writer.writerow(row)

    except FileNotFoundError:
        print(f"Error: File not found: {args.input}", file=sys.stderr)
        return 1
    except Exception as e:
        print(f"Error exporting: {e}", file=sys.stderr)
        return 1

    return 0


# =============================================================================
# Main
# =============================================================================

def main():
    parser = argparse.ArgumentParser(
        description="Unified Benchmark Results Parser for Ranvier",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
    # Parse a log file (auto-detects type)
    %(prog)s parse benchmark.log -o stats.csv

    # Show summary
    %(prog)s summary stats.csv

    # Compare two results
    %(prog)s compare baseline.csv optimized.csv

    # Aggregate 3 A/B repeats (RR baseline vs prefix), median-of-3 verdict
    %(prog)s aggregate prefix_rep{1,2,3}/ --baseline rr_rep{1,2,3}/ --metric p99_ttft_ms

    # Export to markdown
    %(prog)s export stats.csv --format markdown
""",
    )

    subparsers = parser.add_subparsers(dest="command", help="Command to run")

    # Parse command
    parse_parser = subparsers.add_parser("parse", help="Parse a benchmark log file")
    parse_parser.add_argument("input", help="Input log file")
    parse_parser.add_argument("-o", "--output", help="Output file path")
    parse_parser.add_argument("-t", "--type", choices=["mock", "real"], help="Benchmark type (auto-detected if not specified)")
    parse_parser.add_argument("-f", "--format", choices=["csv", "json"], default="csv", help="Output format (default: csv)")
    parse_parser.add_argument("-s", "--summary", action="store_true", help="Print summary after parsing")

    # Summary command
    summary_parser = subparsers.add_parser("summary", help="Show human-readable summary")
    summary_parser.add_argument("input", help="Input file (CSV or log)")
    summary_parser.add_argument("-t", "--type", choices=["mock", "real"], help="Benchmark type (for log files)")

    # Compare command
    compare_parser = subparsers.add_parser("compare", help="Compare two benchmark results")
    compare_parser.add_argument("baseline", help="Baseline result (report dir, CSV or log)")
    compare_parser.add_argument("new", help="New result (report dir, CSV or log)")

    # Aggregate command
    aggregate_parser = subparsers.add_parser(
        "aggregate",
        help="Aggregate N repeat runs (median/IQR, hot-spot flag, refuse-to-conclude verdict)",
    )
    aggregate_parser.add_argument(
        "inputs", nargs="+",
        help="Repeat runs of one config: report dirs, .csv, or benchmark.log files "
             "(the treatment arm when --baseline is given)",
    )
    aggregate_parser.add_argument(
        "--baseline", nargs="+",
        help="Paired control-arm repeats (same count as inputs) for A/B aggregation",
    )
    aggregate_parser.add_argument(
        "--metric", default="p99_ttft_ms",
        help="Discriminating metric for the A/B verdict (default: p99_ttft_ms)",
    )
    aggregate_parser.add_argument(
        "--max-bad-rate", type=float, default=MAX_BAD_REQUEST_RATE_PCT, metavar="PCT",
        help="No verdict is reliable when more than this share of a run's requests failed "
             "or stayed incomplete (default: %(default)s)",
    )
    aggregate_parser.add_argument("--json", help="Write structured aggregate JSON to this path")

    # Export command
    export_parser = subparsers.add_parser("export", help="Export results to different formats")
    export_parser.add_argument("input", help="Input file (CSV or log)")
    export_parser.add_argument("-f", "--format", choices=["csv", "json", "markdown"], default="markdown", help="Output format (default: markdown)")
    export_parser.add_argument("-o", "--output", help="Output file (prints to stdout if not specified)")
    export_parser.add_argument("-t", "--type", choices=["mock", "real"], help="Benchmark type (for log files)")

    args = parser.parse_args()

    if not args.command:
        parser.print_help()
        return 1

    if args.command == "parse":
        return cmd_parse(args)
    elif args.command == "summary":
        return cmd_summary(args)
    elif args.command == "compare":
        return cmd_compare(args)
    elif args.command == "aggregate":
        return cmd_aggregate(args)
    elif args.command == "export":
        return cmd_export(args)

    return 0


if __name__ == "__main__":
    sys.exit(main())
