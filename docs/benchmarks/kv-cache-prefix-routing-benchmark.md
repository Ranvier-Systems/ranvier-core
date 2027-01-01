# KV Cache Prefix-Affinity Routing Benchmark

**Date:** January–February 2026
**Environment:** 8x A100 GPUs (40GB and 80GB), single host
**Models:** Llama-3.1-8B, CodeLlama-13b, Llama-3.1-70B
**vLLM:** Prefix caching enabled (`--enable-prefix-caching`)

> ⚠️ **Superseded (2026-10-01 note).** Every figure in this document ("58–98% cache hit rate",
> "P99 −60% to −85%", "+4–22% throughput") was measured on the five-prefix workload that the
> project deprecated in June 2026; at 50 prefixes the citable effect is −9 to −13% P99 under
> load and a regression at light load (see [benchmark-results-current.md](benchmark-results-current.md)).
> "Cache hit rate" throughout is the client-side route-consistency proxy, not vLLM's KV hit rate.
> Kept as a historical record; do not cite as expected results.

> **For the full 8x A100 benchmark docs**, start at the **[Benchmark Guide index](benchmark-guide-8xA100.md)**: how to run in **[benchmark-methodology.md](benchmark-methodology.md)**, results valid on current defaults in **[benchmark-results-current.md](benchmark-results-current.md)** (representative-workload headline currently TBD pending the 50-prefix re-baseline), and the dated per-run lab notebook (13B/70B, prefix-ratio sweeps, client tokenization, stress tests — measured on the deprecated 5-prefix workload) in **[history/benchmark-history-8xA100.md](history/benchmark-history-8xA100.md)**.
>
> This document contains the original 8B benchmarks from January 2026 plus updated summary data.

## Executive Summary

Prefix-affinity routing provides **4-7x better cache hit rate** and **up to 80% lower P99 tail latency** compared to round-robin routing when serving LLM inference requests with shared prefixes at 10-user concurrency. At 30 users the benefit depends on the workload's unique-prefix count relative to the backend count — see [Known Issue](#known-issue-13b30u-tail-latency-is-dominated-by-prefix-count-not-routing) below before quoting 30u numbers.

### Known Issue: 13B/30u tail latency is dominated by prefix count, not routing

A 13B/30-minute A/B/C/D investigation (May 22–26, 2026; full data in
[investigation-may22-affinity-thrashing-reproduction](../../.dev-context/investigation-may22-affinity-thrashing-reproduction.md),
following [investigation #289](../../.dev-context/investigation-289-routing-regression.md))
found that the 30u "miss-tail regression" is **primarily a benchmark-workload artifact**, not a
routing defect. The dominant variable is `NUM_LARGE_PREFIXES` relative to the 8-backend count:

| Workload | No diversion | Load-aware (factor 3.0 / floor 4) |
|----------|--------------|-----------------------------------|
| **5 prefixes** (pigeonhole: ≤5 of 8 backends usable) | P99 -76% **but 9.4% timeouts** (over-concentration) | **P99 +167%, miss-tail +219%** (cold diverts on huge prefixes) |
| **50 prefixes** (all 8 backends used) | P99 +19%, timeouts ≈ round-robin (2.2%) | **P99 -6%**, timeouts 1.9% (< round-robin), hit 60% |

Key takeaways:
- **`NUM_LARGE_PREFIXES=5` against 8 backends manufactures a false regression.** Both failure modes
  (no-diversion timeouts, load-aware miss-tail) collapse at 50 prefixes. The benchmark default has
  been changed: bench.sh now defaults `NUM_LARGE_PREFIXES=50` — pass `=5` only to intentionally
  stress prefix concentration.
- **At realistic prefix counts the system behaves as designed.** Load-aware diversion is a net win at
  50 prefixes (P99 beats round-robin, fewer incompletes). Earlier "regression" reports on `5079f9f`
  (30u P99 +44%) and the catastrophic load-aware run (+167%) were both 5-prefix artifacts.
- **30u is near the box's capacity ceiling regardless of routing.** At 50 prefixes round-robin also
  times out ~2% and both legs exceed the 5 s P99 gate — that is a throughput limit, not a routing bug.
- **Residency routing (#527) and #441 are ruled out** as contributors (residency downgrade counter 0
  across all runs).

The previously-feared `#442` "cold-divert / no escape valve" behavior is **real but reclassified** from
a correctness regression to a cache-efficiency optimization: at 50 prefixes load-aware sacrifices ~30pp
of cache hit (92% → 60%) that a warm-diversion fix could recover. Tracked as a non-urgent improvement.

**Status of older headline results (still unverified on current builds):**
- The Feb 28 `b63c165` 20-user result (P99 -78.2%, 0/0 timeouts) and the Mar 5 `08e5a93` 30-user result
  (P99 -79.6%) were measured at unknown prefix counts and have not been re-confirmed; treat as historical.

### Validated 30-Minute Run (February 28, 2026 — b63c165)

| Metric | Round-Robin | Prefix-Aware | Change |
|--------|-------------|--------------|--------|
| **Cache Hit Rate** | 12.5% | **73.9%** | **+61.5pp (+493%)** |
| **P99 TTFT** | 4500ms | **980ms** | **-78.2%** |
| **P50 TTFT** | 780ms | **750ms** | -3.8% |
| **Throughput** | 30.6 req/s | **33.5 req/s** | **+9.6%** |
| **Large Prefix P99 (hit)** | 4317ms | **906ms** | **-79.0%** |
| **Errors / Timeouts** | 0 | 0 | — |
| **Total Requests** | 9,510 | 10,354 | +8.9% |

*CodeLlama-13b, 20 users, 30m duration, 8x GPU, `RANVIER_LOAD_IMBALANCE_FACTOR=2.0` (default).
vLLM v0.15.1. Routing overhead: 10.62ms (tokenization: 10.61ms, ART lookup: 0.01ms) — offloaded to thread pool, not blocking reactor.*

### Results Summary (Validated Data)

| Model | Cache Hit Rate | P99 Latency | Throughput | Key Benefit |
|-------|----------------|-------------|------------|-------------|
| **CodeLlama-13b** | 12% → **58-98%** | **-60% to -85%** | **+4% to +22%** | P99 + throughput |
| **Llama-3.1-8B** | 12% → **68-98%** | flat | ~same | Stable, no harm |
| **Llama-3.1-70B** | 25% → **98%** | flat (sustained) | ~same | Per-request cache (44% XLarge) |

*13B ranges: 58% cache hits / -80% P99 (current arch, 30u 30m, 08e5a93) to 98% / -85%
(Instance 3, per-request SMP). Clean runs consistently show P99 -60% to -80%. 8B from
Instance 3 (Feb 10-14) and Instance 8 (March 5). All on 8xA100 with vLLM v0.15.1.
70B on 80GB A100s (TP=2, 4 backends). 13B/8B on 40GB A100s (8 backends).*

<details>
<summary>High-Concurrency Results (30 users, 08e5a93 — March 5, 2026) — superseded</summary>

At 30 concurrent users, the current architecture (08e5a93) was reported to pass cleanly:

| Metric | Round-Robin | Prefix-Aware | Change |
|--------|-------------|--------------|--------|
| **Cache Hit Rate** | 12.0% | **58.1%** | **+46.1pp (+384%)** |
| **P99 TTFT** | 4,600ms | **940ms** | **-79.6%** |
| **Throughput** | 47.8 req/s | **54.1 req/s** | **+13.2%** |
| **Errors / Timeouts** | 0 | 0 | — |

*CodeLlama-13b, 30 users, 30m duration, 8x GPU, `RANVIER_LOAD_IMBALANCE_FACTOR=2.0` (default).*

**Not reproduced on `5079f9f` (May 22, 2026).** A repeat 30u/30m run on the same configuration showed
P99 TTFT +44% vs round-robin and Cache Miss P99 +69% — the miss-tail pathology investigation #289
predicted. See the [Known Issue](#known-issue-13b30u-prefix-aware-miss-tail-with-default-load-aware-thresholds)
section above. This block is preserved for historical accuracy but should not be cited as
steady-state behavior.
</details>

<details>
<summary>Previous result (d6b97a6, Instance 7 — superseded)</summary>

| Metric | Round-Robin | Prefix-Aware | Change |
|--------|-------------|--------------|--------|
| **Cache Hit Rate** | 12.0% | **64.0%** | **+52.0pp (+434%)** |
| **P99 TTFT** | 3,900ms | 7,200ms | **+84.6% (WORSE)** |
| **Cache Hit P99** | 3,856ms | **1,237ms** | **-67.9%** |
| **Cache Miss P99** | 3,886ms | 9,477ms | **+143.9% (WORSE)** |
| **Throughput** | 49.1 req/s | 51.0 req/s | +3.7% |

*d6b97a6, Instance 7. Cache-miss tail exploded as misses queued behind hits on popular-prefix
backends. Not reproduced on 08e5a93 (Instance 8).*
</details>

## Test Configuration

| Parameter | Value |
|-----------|-------|
| Backends | 8 vLLM instances (one per GPU) |
| Ranvier Nodes | 3 (clustered) |
| Concurrent Users | 10 |
| Test Duration | 5 minutes per mode |
| Unique Prefixes | 50 |
| Prefix Size | 2,000 - 8,000 tokens |

## Results

### Cache Hit Rate

| Routing Mode | Cache Hits | Cache Misses | Hit Rate |
|--------------|------------|--------------|----------|
| Round-Robin | 116 | 684 | 14.5% |
| Prefix-Affinity | 797 | 50 | **94.1%** |

**Improvement: 6.5x better cache utilization**

### Time to First Token (TTFT)

| Metric | Round-Robin | Prefix-Affinity |
|--------|-------------|-----------------|
| Cache Hit P50 | 433.8ms | 433.5ms |
| Cache Hit P99 | 925.1ms | **487.4ms** |
| Cache Miss P50 | 546.6ms | 636.7ms |
| Cache Miss P99 | 1138.8ms | 1186.3ms |
| Overall Improvement | 20.6% | **31.9%** |

### TTFT by Prefix Size

| Prefix Size | Round-Robin | Prefix-Affinity |
|-------------|-------------|-----------------|
| Large (2-4K tokens) | 20.7% improvement | **27.7% improvement** |
| XLarge (4-8K tokens) | 26.9% improvement | **37.4% improvement** |

Larger prefixes show greater improvement because more computation is saved by cache hits.

### Throughput

| Metric | Round-Robin | Prefix-Affinity |
|--------|-------------|-----------------|
| Total Requests (5 min) | 800 | 847 |
| Avg Request Time | 1015.7ms | **943.2ms** |

**7% higher throughput with prefix-affinity routing**

### Latency Consistency

The P99 cache hit latency tells the story of consistency:
- Round-Robin P99: 925.1ms (high variance)
- Prefix-Affinity P99: 487.4ms (consistent)

Prefix-affinity provides **47% lower tail latency** for cache hits because requests consistently route to backends with cached prefixes.

---

## High Concurrency Results (January 2026)

The following results were obtained with higher concurrency to stress-test the system:

| Parameter | Value |
|-----------|-------|
| Concurrent Users | 30 |
| Test Duration | 10 minutes (with warmup) |
| Prompt Distribution | stress (large prefixes) |
| Prefix Ratio | 0.9 |

### Cache Hit Rate (High Concurrency)

| Routing Mode | Cache Hits | Cache Misses | Hit Rate |
|--------------|------------|--------------|----------|
| Round-Robin | 1,130 | 7,828 | 12.6% |
| Prefix-Affinity | 8,892 | 180 | **98.0%** |

**Improvement: 7.8x better cache utilization**

### TTFT by Prefix Size (High Concurrency)

| Prefix Size | Round-Robin | Prefix-Affinity |
|-------------|-------------|-----------------|
| Large (2-4K tokens) | -0.3% improvement | **3.7% improvement** |
| XLarge (4-8K tokens) | 0.7% improvement | **25.9% improvement** |

### Key Observations

1. **Cache hit rate scales well** - Even at 64 concurrent users, prefix-affinity maintains 98% hit rate
2. **TTFT improvements are lower at high concurrency** - Contention reduces the per-request benefit, but aggregate throughput remains higher
3. **XLarge prefixes still show significant gains** - 25.9% improvement demonstrates the value for long-context workloads

---

## How It Works

### Round-Robin Routing
- Requests distributed randomly across backends
- Cache hits only occur by chance (1/8 = 12.5% expected)
- Each backend caches all prefixes over time (memory inefficient)

### Prefix-Affinity Routing
- Same prefix always routes to same backend (via consistent hashing)
- First request is a cache miss, all subsequent are hits
- Each backend only caches its assigned prefixes (memory efficient)

## Routing Modes

Ranvier supports three routing modes configurable via `RANVIER_ROUTING_MODE`:

| Mode | Description | Use Case |
|------|-------------|----------|
| `prefix` | ART lookup + consistent hash (learns routes) | **Production** - best KV cache reuse |
| `hash` | Consistent hash only (no ART, no learning) | Measures hash baseline vs ART |
| `random` | Weighted random (no affinity) | Baseline comparison |

### Mode Comparison

| Scenario | `random` | `hash` | `prefix` |
|----------|----------|--------|----------|
| Same exact prefix | Different backend | Same backend ✓ | Same backend ✓ |
| Similar prefix (90% overlap) | Different backend | Likely different | Same backend ✓ (LPM) |
| Learning over time | No | No | Yes |
| Backend changes | Random redistribution | Hash redistribution | ART re-learns |

The `prefix` mode's **Longest Prefix Match (LPM)** via ART is the key differentiator - it handles prefix variations (same system prompt, different user queries) that pure hashing cannot.

### Configuration Variables

There are two separate environment variables to be aware of:

| Variable | Scope | Purpose |
|----------|-------|---------|
| `RANVIER_ROUTING_MODE` | **Server** | Controls actual routing behavior in Ranvier |
| `BENCHMARK_MODE` | **Client** | Labels test results in locust benchmark script |

**Important:** These must be synchronized when running benchmarks! If you set `BENCHMARK_MODE=random` but forget to set `RANVIER_ROUTING_MODE=random`, the server will use its default (`prefix`) while your test results are mislabeled.

### Verifying Configuration

Use the `X-Routing-Mode` response header to verify the actual routing mode:

```bash
# Quick verification - check the actual routing mode in response headers
curl -s -D - http://localhost:8081/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{"model":"test","messages":[{"role":"user","content":"test"}]}' 2>&1 | grep -i x-routing-mode

# Expected output shows actual server-side routing mode:
# X-Routing-Mode: prefix
# X-Routing-Mode: hash
# X-Routing-Mode: random
```

This header is invaluable for debugging configuration mismatches between client expectations and server behavior.

## Conclusions

1. **Prefix-affinity routing is essential for KV cache optimization** — 4-7x better cache utilization translates directly to lower latency and higher throughput.

2. **13B is the sweet spot for aggregate metrics** — Queue buildup under moderate load makes routing dramatically effective: P99 -78% to -85% at 10-20 users. Throughput improves +10% to +22%.

3. **Scales to 30 concurrent users** — At 20 users / 8 GPUs, P99 improvements of -67% to -80% were
   observed in clean runs (Feb 14 — Mar 5, 2026). A May 22, 2026 reproduction on `5079f9f` did not
   confirm steady-state behavior at 20u or 30u with default thresholds; see the
   [Known Issue](#known-issue-13b30u-prefix-aware-miss-tail-with-default-load-aware-thresholds)
   section. Treat 20u/30u as "depends on `load_aware_routing` tuning" rather than universally green.

4. **8B is routing-neutral** — Inference too fast (~1400ms) for cache savings to affect aggregate TTFT. No harm, but no benefit.

5. **70B benefit is per-request cache efficiency** — XLarge requests 44% faster on cache hit. Incompletes eliminated (0.6% → 0%). Throughput flat under sustained load (compute-bound, not queue-bound).

6. **Memory efficiency** — With prefix-affinity, each backend only needs to cache its assigned prefixes rather than potentially caching all prefixes.

7. **Prefix ratio 0.9 is the reliable operating point** — Lower ratios (0.5-0.7) may cause hot-spotting depending on architecture version and concurrency.

See the [Benchmark Guide for 8x A100](benchmark-guide-8xA100.md) for full methodology, per-run data, and detailed analysis.

## Reproducing This Benchmark

### Quick Method (Recommended)

Use the consolidated benchmark script which handles vLLM startup, Ranvier cluster, and Locust automatically:

```bash
# First-time setup
./scripts/bench.sh --setup

# Set HuggingFace token
export HF_TOKEN="hf_your_token_here"

# Run A/B comparison (prefix vs round-robin)
./scripts/bench.sh \
  --model meta-llama/Llama-3.1-8B-Instruct \
  --compare \
  --warmup \
  --duration 5m \
  --users 10 \
  --prompt-dist stress \
  --prefix-ratio 0.9

# Parse and compare results
./tests/integration/results_parser.py compare \
  benchmark-reports/*round_robin*/benchmark.log \
  benchmark-reports/*prefix*/benchmark.log
```

For detailed scenarios and expected results, see: [Benchmark Guide for 8x A100](benchmark-guide-8xA100.md)

### Manual Method (Advanced)

For more control over individual components:

```bash
# Start 8 vLLM backends with prefix caching
for i in {0..7}; do
  CUDA_VISIBLE_DEVICES=$i python -m vllm.entrypoints.openai.api_server \
    --model meta-llama/Llama-3.1-8B-Instruct \
    --port $((8000+i)) \
    --enable-prefix-caching &
done

# Start Ranvier with prefix-affinity (default)
export RANVIER_ROUTING_MODE=prefix
docker compose -f docker-compose.benchmark-real.yml up -d

# Register backends
for i in {1..8}; do
  curl -X POST "http://localhost:8081/admin/backends?id=$i&ip=172.17.0.1&port=$((7999+i))&weight=100"
done

# Run benchmark
BENCHMARK_MODE=prefix PROMPT_DISTRIBUTION=stress NUM_LARGE_PREFIXES=50 \
BACKEND1_IP=172.17.0.1 NUM_BACKENDS=8 \
locust -f tests/integration/locustfile_real.py \
  --headless --users 10 --spawn-rate 2 --run-time 5m \
  --host http://localhost:8081
```

## Optional Follow-up Tests

### Longer Duration Test
For more statistical confidence, run a 15-30 minute test:

```bash
# 15-minute test for more data points
./scripts/bench.sh --duration 15m --users 10 --prompt-dist stress
```

### Higher Concurrency
Test with more concurrent users to measure throughput under load:

```bash
# 50 concurrent users (high concurrency stress test)
./scripts/bench.sh --duration 10m --users 50 --spawn-rate 5 --prompt-dist stress
```

### Different Prefix Ratios
Test how cache hit rate varies with prefix sharing:

```bash
# Low prefix sharing (50%)
./scripts/bench.sh --duration 5m --users 10 --prefix-ratio 0.5

# High prefix sharing (95%)
./scripts/bench.sh --duration 5m --users 10 --prefix-ratio 0.95
```

### Different Prompt Distributions

```bash
# Short prompts (< 100 tokens)
./scripts/bench.sh --duration 5m --users 20 --prompt-dist short

# Mixed workload (production-like)
./scripts/bench.sh --duration 10m --users 30 --prompt-dist mixed

# Stress test with large prefixes (2000-8000 tokens)
./scripts/bench.sh --duration 10m --users 10 --prompt-dist stress
```

### Compare All Routing Modes (A/B Test)

The `--compare` flag automatically runs both round-robin and prefix-aware routing:

```bash
# Automatic A/B comparison
./scripts/bench.sh --compare --duration 10m --users 20 --prompt-dist stress

# View comparison
./tests/integration/results_parser.py compare \
  benchmark-reports/*round_robin*/benchmark.log \
  benchmark-reports/*prefix*/benchmark.log
```

### Multi-Depth Routing (Option C)

For workloads with conversation continuations or branching, test multi-depth route storage:

```bash
# Enable multi-depth routing - stores routes at each message boundary
./scripts/bench.sh --multi-depth --compare --duration 10m --users 10

# Best with conversation-style prompts that share history
./scripts/bench.sh --multi-depth --compare --duration 10m \
  --prompt-file tests/integration/data/lmsys/lmsys_10k_shared_prefix.jsonl \
  --prompt-sampling replay
```

Multi-depth routing is most beneficial when:
- Users continue existing conversations (routes learned at deeper depths)
- Multiple users branch from a common conversation point
- System prompts are combined with multi-turn dialogue

See [Prefix Affinity Routing Internals](../internals/prefix-affinity-routing.md) for details on Options A, B, and C.

### Manual Multi-Mode Comparison

For testing all three routing modes individually:

```bash
for mode in prefix hash random; do
  echo "Testing routing mode: $mode"

  # Set routing mode and run benchmark
  RANVIER_ROUTING_MODE=$mode ./scripts/bench.sh \
    --duration 5m \
    --users 10 \
    --prompt-dist stress \
    --output-dir "benchmark-reports/${mode}_test"
done

# Compare results
./tests/integration/results_parser.py summary benchmark-reports/*/benchmark.log
```

## Related Files

### Benchmark Tools
- `scripts/bench.sh` - Consolidated benchmark script (setup, run, compare)
- `tests/integration/results_parser.py` - Parse, summarize, and compare results
- `tests/integration/locustfile_real.py` - Locust load test for real vLLM
- `docs/benchmark-guide-8xA100.md` - Detailed test scenarios for 8x A100

### Implementation
- `src/router_service.cpp` - Routing implementation (ART + consistent hashing)
- `src/http_controller.cpp` - Request handling with routing mode selection
- `src/radix_tree.cpp` - Adaptive Radix Tree for prefix matching
- `docs/internals/prefix-affinity-routing.md` - Options A, B, C routing strategies
