# Ranvier Core - v1.0 Production Release TODO

> **Architectural Gap Analysis**
> Generated: 2025-12-27 | Reorganized: 2026-03-22
> Current State: 2.5.0 (CHANGELOG `[2.5.0]`); single maintainer. The citable GPU results are the October 2026 campaigns (README, `docs/benchmarks/benchmark-results-current.md`), not July 2026 (§25) or the 5-prefix figures.

This document tracks **open** backlog items for Ranvier Core v1.0.
Completed items have been archived in [BACKLOG-ARCHIVE.md](BACKLOG-ARCHIVE.md).

---

## Table of Contents

1. [Core Data Plane](#1-core-data-plane)
2. [Distributed Reliability](#2-distributed-reliability)
3. [Observability](#3-observability)
4. [Infrastructure & Security](#4-infrastructure-security)
5. [Developer Experience](#5-developer-experience)
6. [Integration Tests (End-to-End Validation)](#6-integration-tests-end-to-end-validation)
7. [Strategic Assessment (2026-01-31)](#7-strategic-assessment-2026-01-31)
8. [Benchmark Extensions](#8-benchmark-extensions)
9. [Load-Aware Prefix Routing](#9-load-aware-prefix-routing)
10. [HTTP Controller Review (2026-02-14)](#10-http-controller-review-2026-02-14)
11. [Hot-Path Performance Audit (2026-02-15)](#11-hot-path-performance-audit-2026-02-15)
12. [Request Lifecycle Performance Analysis (2026-02-20)](#12-request-lifecycle-performance-analysis-2026-02-20)
13. [Code Modularity (Low Priority)](#13-code-modularity-low-priority)
14. [Shard 0 Role Isolation Analysis (2026-03-06)](#14-shard-0-role-isolation-analysis-2026-03-06)
15. [Intelligence Layer Roadmap (2026-03-25)](#15-intelligence-layer-roadmap-2026-03-25)
16. [KV-Cache Compression-Aware Routing (2026-04-05)](#16-kv-cache-compression-aware-routing-2026-04-05)
17. [Hard Rules Audit Follow-ups (2026-05-05)](#17-hard-rules-audit-follow-ups-2026-05-05)
18. [Request Lifecycle Crash-Risk Audit Follow-ups (2026-05-08)](#18-request-lifecycle-crash-risk-audit-follow-ups-2026-05-08)
19. [Heterogeneous Backend Support (2026-05-16)](#19-heterogeneous-backend-support-2026-05-16)
20. [Routing Parity & Ecosystem Alignment](#20-routing-parity--ecosystem-alignment-2026-06-07)
21. [Cache-Aware Autoscaling Telemetry (2026-06-18)](#21-cache-aware-autoscaling-telemetry-2026-06-18)
22. [Invariant Audit Findings (2026-07-03)](#22-invariant-audit-findings-2026-07-03)
23. [Holistic Audit Findings (2026-07-04)](#23-holistic-audit-findings-2026-07-04)
24. [Adversarial Audit Findings — Pass A (2026-07-04)](#24-adversarial-audit-findings-pass-a-2026-07-04)
25. [Benchmark Tooling P0 — Re-anchor the Truth (2026-07-06)](#25-benchmark-tooling-p0--re-anchor-the-truth-2026-07-06)
26. [Kimi (Moonshot) Model Support (2026-07-18)](#26-kimi-moonshot-model-support-2026-07-18)
27. [Strategic Assessment (2026-10-02)](#27-strategic-assessment-2026-10-02)
28. [Hot-Prefix Replication by Diversion (2026-10-14)](#28-hot-prefix-replication-by-diversion-2026-10-14)
29. [Token Alignment for the Native KV-Event Stream (2026-10-16)](#29-token-alignment-for-the-native-kv-event-stream-2026-10-16)
30. [Backend Alignment Probe for the Native KV-Event Stream (2026-10-18)](#30-backend-alignment-probe-for-the-native-kv-event-stream-2026-10-18)
31. [2.3.0 Pre-Release Review (2026-12-26)](#31-230-pre-release-review-2026-12-26)
32. [Benchmark Validity (2027-01-02)](#32-benchmark-validity-2027-01-02)

---

## 1. Core Data Plane
### 1.1 SIMD Optimization for Radix Tree Lookups

- [ ] **Implement SIMD key search in Node16**
  _Justification:_ Node16 uses linear search over 16 keys. AVX2/SSE4.2 can compare all 16 keys in a single instruction, reducing lookup from O(16) to O(1) comparisons.
  _Location:_ `src/radix_tree.hpp:84-92`
  _Complexity:_ Medium

- [ ] **Add SIMD-accelerated prefix comparison**
  _Justification:_ Path compression stores multi-token prefixes. Using `_mm_cmpeq_epi32` for batch comparison can speed up prefix matching by 4-8x for long prefixes.
  _Location:_ `src/radix_tree.hpp:227-231` (insert), `548-555` (lookup)
  _Complexity:_ Medium

- [ ] **Evaluate memory-mapped tokenizer vocabulary**
  _Justification:_ Current tokenizer loads vocabulary into heap. Memory-mapping enables zero-copy access and reduces cold-start time for large vocabularies (100k+ tokens).
  _Location:_ `src/tokenizer_service.cpp`
  _Complexity:_ Low

- [ ] **Partial tokenization for routing decisions**
  _Justification:_ Tokenization accounts for ~10.6ms of ~10.62ms total routing decision time (99.9% of overhead). The ART lookup itself is <0.01ms. Currently the full prompt is tokenized, but routing only needs enough tokens to match against the prefix tree depth. Truncating the input to a byte budget before tokenizing could significantly reduce per-request tokenization cost.
  _Nuance:_ The system supports rewriting with tokenized output depending on the endpoint, so partial tokenization must not interfere with downstream token reuse. May require a two-phase approach: partial tokenization for routing, full tokenization deferred to the forwarding path only when needed.
  _Current mitigation:_ Tokenization is offloaded to a dedicated thread pool (not blocking the reactor), so the 10.6ms wall-clock time does not stall the event loop. Real overhead is thread pool queue contention + context switch, much less than 10ms.
  _Benchmark evidence:_ 30m run (b63c165, 2026-02-28) — CodeLlama-13b, 20 users, 8 GPUs. Routing decision P50: 10.62ms (tokenization: 10.61ms, ART: 0.01ms). Despite this overhead, P99 TTFT improved 78.2% (4500ms → 980ms) and cache hit rate improved from 12.5% to 73.9%.
  _Location:_ `src/tokenizer_service.hpp`, `src/tokenizer_service.cpp`, `src/http_controller.cpp`
  _Complexity:_ Medium
  _Priority:_ P3 — Optimization. Not urgent given thread pool offloading and dominant TTFT improvement.

### 1.2 Zero-Copy SSE Parsing Refinements

- [ ] **Implement scatter-gather I/O for backend responses**
  _Justification:_ Currently SSE chunks are copied between buffers. Using Seastar's `scattered_message` can eliminate copies in the streaming path.
  _Location:_ `src/stream_parser.cpp`, `src/http_controller.cpp:400+`
  _Complexity:_ High

- [ ] **Add chunk coalescing for small SSE events**
  _Justification:_ Many small `data:` chunks cause syscall overhead. Coalescing into larger TCP segments improves throughput under high concurrency.
  _Location:_ `src/stream_parser.hpp`
  _Complexity:_ Medium

### 1.4 Memory Efficiency

- [ ] **Remove unnecessary atomics from ShardLoadMetrics**
  _Justification:_ `ShardLoadMetrics` uses `std::atomic<uint64_t>` for `_active_requests`, `_queued_requests`, and `_total_requests`, but since each shard has its own thread-local instance (`thread_local std::unique_ptr<ShardLoadMetrics>`), atomic operations are unnecessary overhead. With Seastar's shared-nothing model, regular `uint64_t` would suffice since there's no cross-thread access to the same instance.
  _Approach:_ Replace `std::atomic<uint64_t>` with `uint64_t` for all metrics counters. Update accessor methods to remove memory ordering parameters.
  _Location:_ `src/shard_load_metrics.hpp:132-134`
  _Complexity:_ Low

- [ ] **Batch CryptoOffloader statistics updates**
  _Justification:_ `CryptoOffloader` increments multiple atomic counters (`_total_ops`, `_inline_ops`, `_offloaded_ops`, etc.) on every crypto operation. While these are lightweight (relaxed memory order), they add overhead in high-throughput scenarios. More concerning is `_queue_depth` which uses `fetch_add`/`fetch_sub` for every offloaded operation.
  _Approach:_ Use per-operation local counters that batch into atomics periodically (e.g., every 100 ops or via timer). Consider non-atomic counters for same-shard-only statistics, exposing them via snapshot functions.
  _Location:_ `src/crypto_offloader.hpp:181-188`
  _Complexity:_ Medium

- [ ] **Audit codebase for abseil container opportunities**
  _Justification:_ The codebase uses `std::unordered_map` and `std::vector` in several places where abseil alternatives (`absl::flat_hash_map`, `absl::InlinedVector`) would provide better performance. Abseil is already a dependency (used in RadixTree and TokenizationCache).
  _Candidates:_
  - `absl::flat_hash_map`: Replace `std::unordered_map` for better cache locality and ~20-40% faster lookups. Already done for TokenizationCache.
  - `absl::InlinedVector<T, N>`: Replace `std::vector<T>` for small, bounded collections to avoid heap allocation. Good for: token vectors in cache entries (N=64), small config lists, temporary buffers.
  - `absl::flat_hash_set`: Replace `std::unordered_set` where used.
  _Files to audit:_
  - `src/circuit_breaker.hpp` - `_circuits` map
  - `src/rate_limiter.hpp` - `_buckets` map
  - `src/connection_pool.hpp` - `_pools` map
  - `src/gossip_service.cpp` - various peer tracking maps
  - `src/router_service.cpp` - pending routes vectors
  _Note:_ While individual gains are small (microseconds), cumulative effect across hot paths may be measurable. Low complexity since abseil is already linked.
  _Location:_ Multiple files (see candidates above)
  _Complexity:_ Low


---

## 2. Distributed Reliability
### 2.1 Network Partition Handling

- [ ] **Push-based cache eviction notifications from GPU backends**
  _Justification:_ Ranvier infers backend KV cache state from routing history, creating a staleness window of minutes-to-hours. With 1M-token contexts, backends evict more aggressively, causing misrouted requests and wasted prefill. Push notifications cut staleness to ~25ms.
  _Design doc:_ [`docs/architecture/push-cache-eviction-notifications.md`](docs/architecture/push-cache-eviction-notifications.md)
  _Approach:_ HTTP callback endpoint (`POST /v1/cache/events`) + `X-Ranvier-Prefix-Hash` header echoing. Optional sidecar for engines that can't implement directly. New gossip packet type for cluster propagation.
  _Complexity:_ High (4 phases: MVP, cluster propagation, load events + sidecar, upstream engagement)

- [ ] **Residency signal source: vLLM v1 usage gauge fires only at saturation (#527)**
  _Justification:_ The residency downgrade keys off `1 - gpu_cache_usage_perc`, but vLLM v1's
  gauge counts only blocks held by RUNNING requests (cached prefixes are reclaimable and report
  as free), so the signal crosses the 0.2 threshold only under active-demand saturation — far
  later than the intended "prefix likely evicted" condition, and never in lighter regimes.
  Candidate replacement signals: (a) scrape-side prefix-cache hit counters
  (`vllm:gpu_prefix_cache_{queries,hits}` deltas — cheap, per-backend, no engine changes), or
  (b) the per-prefix push eviction events above (exact, heavier). Decide the signal direction
  before further residency threshold tuning; the current signal is benchmarked and is a net tail
  win in the regime where it fires.
  _Benchmark evidence:_ `docs/benchmarks/cache-residency-ab-benchmark.md` — gauge semantics
  measured 2026-06-11 (engine logs `Running: 0 reqs ... usage 0.0%` beside a 91% prefix-cache
  hit rate); A/B at saturation: overall TTFT P99 −57.1% at a 0.2% downgrade rate.
  _Location:_ `src/health_service.cpp` (scrape), `src/vllm_metrics.hpp`
  (`estimated_prefix_retention`), `src/router_service.cpp` (downgrade gate)
  _Complexity:_ Medium (scrape-side hit-rate signal) / High (push-events path)

- [ ] **Revisit `vllm_metrics_timeout` default (200ms plausibly censors the scrape under load)**
  _Justification:_ vLLM's Python `/metrics` endpoint slows precisely when the engine is busy, so
  a 200ms fetch timeout risks failing the health scrape at the very instants the cache-usage
  signal matters (residency #527, capacity headroom, `load_score`'s cache term). The benchmark
  compose now overrides to 1000ms via `RANVIER_HEALTH_VLLM_METRICS_TIMEOUT_MS`; decide whether
  the shipped default should follow. Caveat for the implementer: `scrape_all_vllm_metrics()`
  awaits backends sequentially, so a raised timeout times N slow backends could stretch the 5s
  health cadence — check scrape concurrency (Hard Rule #2) alongside the default change.
  _Benchmark evidence:_ at 1000ms under sustained saturation, 0 scrape failures across both A/B
  legs (3024/3016 successes); 200ms-era failure rates were never directly measured — the
  success/failed/suppressed counters are now printed per leg by `scripts/bench-residency-ab.sh`.
  _Location:_ `src/config_infra.hpp` (default), `src/health_service.cpp`
  _Complexity:_ Low (default change) / Medium (with scrape parallelization)

- [ ] **Add partition healing with route reconciliation**
  _Justification:_ After partition heals, nodes have divergent route tables. Need incremental sync protocol to merge without full state transfer.
  _Location:_ `src/gossip_service.cpp`
  _Complexity:_ High

- [ ] **Implement protocol version negotiation**
  _Justification:_ Rolling upgrades require backward compatibility. Gossip packets have `version` field but no negotiation or feature flags.
  _Location:_ `src/gossip_service.hpp:54`
  _Complexity:_ Medium

### 2.2 Dynamic Cluster Re-balancing

- [ ] **Add weighted route distribution across backends**
  _Justification:_ All routes treated equally. GPUs with more VRAM or faster interconnect should receive proportionally more prefixes.
  _Location:_ `src/router_service.cpp:189-246`
  _Complexity:_ Medium

- [ ] **Implement route migration on backend scale-down**
  _Justification:_ When a backend is removed, its routes are orphaned. Proactive migration to healthy backends preserves cache locality.
  _Location:_ `src/router_service.cpp`, `src/gossip_service.cpp`
  _Complexity:_ High

- [ ] **Add hot-spot detection and load shedding**
  _Justification:_ Popular prefixes can overwhelm a single backend. Detect hot prefixes and replicate routes to multiple backends.
  _Location:_ `src/radix_tree.hpp`, `src/router_service.cpp`
  _Complexity:_ High

### 2.3 Gossip Protocol Reliability

- [ ] **Add anti-entropy protocol for periodic state sync**
  _Justification:_ Gossip only propagates new routes. Nodes that missed announcements have no catch-up mechanism. Periodic Merkle tree comparison ensures convergence.
  _Location:_ `src/gossip_service.cpp`
  _Complexity:_ High

- [ ] **Route-announcement convergence after a divert (cross-node route flapping)**
  _Justification:_ A route re-learn after any divert (residency downgrade, load-aware fallback,
  cost divert #545, backend death) does not converge across the cluster: `learn_route_global()`
  dedups only same-backend routes, each node re-learns and re-broadcasts whichever backend it
  last served, and `ROUTE_ANNOUNCEMENT` carries no version or tie-break — so nodes sustain
  disagreement and the prefix's backend flaps from the client's perspective. Candidate fixes:
  versioned announcements (last-writer-wins), or suppressing re-learn when the served backend is
  warm/healthy. Related but distinct from the anti-entropy item above: that one heals *missed*
  announcements, this one resolves *conflicting* ones.
  _Benchmark evidence:_ Residency A/B (2026-06-11, 8x A100-40GB, commit `30fd329`): 39 residency
  downgrades produced 1,485 client-observed backend flips (38x amplification) over a 30m leg.
  Side effects cut both ways — flapped prefixes end up warm on two backends (replication-like
  tail benefit, visible in the run) at the cost of duplicate KV occupancy and repeated
  announcement traffic. Details: `docs/benchmarks/cache-residency-ab-benchmark.md`
  § "New finding: cross-node route flapping".
  _Location:_ `src/router_service.cpp` (learn_route_global dedup, learn_route_remote),
  `src/gossip_protocol.{hpp,cpp}` (ROUTE_ANNOUNCEMENT wire format)
  _Complexity:_ High (wire-format versioning; Medium if relearn-suppression alone proves sufficient)

---


---

## 3. Observability
### 3.1 Prometheus Metrics Enhancements

- [ ] **Add cluster health metrics**
  _Justification:_ Need visibility into gossip peer health, message rates, and sync lag.
  _Metrics:_ `ranvier_cluster_peers_alive`, `ranvier_gossip_lag_seconds`
  _Location:_ `src/gossip_service.cpp`, `src/metrics_service.hpp`
  _Complexity:_ Low

### 3.3 Structured Logging Improvements

- [ ] **Add structured JSON logging option**
  _Justification:_ Plain text logs are difficult to parse. JSON logs enable integration with ELK/Splunk/Loki.
  _Location:_ `src/main.cpp`, `src/config.hpp`
  _Complexity:_ Low

- [ ] **Add audit logging for admin operations**
  _Justification:_ No record of who registered/removed backends. Required for security compliance.
  _Events:_ `backend_registered`, `backend_removed`, `route_cleared`, `config_reloaded`
  _Location:_ `src/http_controller.cpp`
  _Complexity:_ Low

- [ ] **Implement log sampling for high-volume events**
  _Justification:_ Debug logs at high QPS can overwhelm storage. Add configurable sampling rate.
  _Location:_ `src/logging.hpp`, `src/config.hpp`
  _Complexity:_ Low

---


---

## 4. Infrastructure & Security
### 4.1 Container Security

- [ ] **Add seccomp profile**
  _Justification:_ Restrict syscalls to those required by Seastar. Blocks exploitation of kernel vulnerabilities.
  _Location:_ Create `seccomp-profile.json`
  _Complexity:_ Medium

### 4.2 Transport Security

- [ ] **Add mTLS for backend connections**
  _Justification:_ Backend connections are unencrypted. Sensitive prompt data exposed on network.
  _Location:_ `src/http_controller.cpp`, `src/connection_pool.hpp`
  _Complexity:_ Medium

- [ ] **Implement certificate rotation**
  _Justification:_ Static certificates require restart to rotate. Add file watcher for automatic reload.
  _Location:_ `src/main.cpp`, `src/config.hpp`
  _Complexity:_ Medium

### 4.3 Authentication & Authorization

- [ ] **Add role-based access control (RBAC)**
  _Justification:_ Single admin key grants all permissions. Need separation between "read metrics" and "modify routes".
  _Roles:_ `admin`, `operator`, `viewer`
  _Location:_ `src/http_controller.cpp`
  _Complexity:_ Medium

- [ ] **Integrate external secrets management**
  _Justification:_ API keys stored in plaintext config. Support Kubernetes Secrets, HashiCorp Vault, or AWS Secrets Manager.
  _Location:_ `src/config.hpp`
  _Complexity:_ Medium

### 4.4 Rate Limiting & DoS Protection

- [ ] **Implement per-API-key rate limiting**
  _Justification:_ Current rate limiting is per-IP only. Shared infrastructure (NAT) causes false positives.
  _Location:_ `src/rate_limiter.hpp`, `src/http_controller.cpp`
  _Complexity:_ Medium

- [ ] **Add connection limits per client**
  _Justification:_ Single client can exhaust connection pool. Add `max_connections_per_client` config.
  _Location:_ `src/connection_pool.hpp`, `src/config.hpp`
  _Complexity:_ Low

---


---

## 5. Developer Experience
### 5.1 CI/CD Pipeline

- [ ] **Add fuzzing for gossip protocol parser**
  _Justification:_ Gossip deserialization handles untrusted input. Fuzzing detects buffer overflows and parsing bugs.
  _Tool:_ libFuzzer or AFL++
  _Location:_ `tests/fuzz/`
  _Complexity:_ Medium

- [ ] **Add SAST (Static Application Security Testing)**
  _Justification:_ Automated detection of security vulnerabilities in CI.
  _Tools:_ CodeQL, Semgrep, or Clang Static Analyzer
  _Location:_ `.github/workflows/`
  _Complexity:_ Low

- [ ] **Add dependency vulnerability scanning**
  _Justification:_ Third-party dependencies may have CVEs. Automate detection.
  _Tools:_ Dependabot, Trivy, or Snyk
  _Location:_ `.github/workflows/`
  _Complexity:_ Low

- [x] **Migrate the Seastar pin past the C++20 retirement (2026-09-09)**
  _Done:_ 2026-12-29, released in 2.6.0. The images moved from Fedora 39 to 44 (GCC 16, Clang 22), the code from C++20 to C++23, and Seastar from `837ecedb` (2026-07-16) to `6a3b5f20` (2026-12-15), the commit ScyllaDB was using.
  _Verified:_ on `def84ee`, the unit, sanitizer, fuzz, GIE EPP, integration and benchmark workflows passed on GitHub with the new base image. `Dockerfile.production`, which no workflow builds, passed a full local build and `test_streaming.py`. The same workflows passed again on `main` after the merge (`f6b8da5`). The three changes to how requests are read, listed in the 2.6.0 upgrade notes, are covered by tests 6 to 8 in `test_negative_paths.py`.
  _Decisions:_ Fedora 44 and not 45, because 45 has protobuf 6 while its gRPC still uses protobuf 3. `--disable-lttng` stays: upstream has fixed the export (`Seastar_LTTNG`), but Ranvier does not use IO tracing. `src/http_chunked_flush.cpp` stays, because Seastar's chunked sink still ignores `flush()`.
  _Location:_ `Dockerfile*`, `CMakeLists.txt`, `.github/workflows/`, `src/application.cpp`, `src/api_listener.cpp`

- [ ] **Move to the next Fedora before 44 stops getting updates (about June 2027)**
  _Justification:_ Fedora supports a release for about 13 months, and Seastar only the last two major GCC and Clang releases, so the pin cannot move for long without a newer base.
  _Scope:_ first check that the new release's gRPC and protobuf fit together (45's do not). Then change the release and `TOOLCHAIN_TAG` as described in `docker-base.yml`, build the base image from the branch, and run the test workflows before merging. Upgrade opentelemetry-cpp in the same change or before it: 1.14.2 works with CMake 4 only through `CMAKE_POLICY_VERSION_MINIMUM`.
  _Location:_ `Dockerfile*`, `CMakeLists.txt`, `.github/workflows/`
  _Complexity:_ Medium

### 5.2 Testing Infrastructure

- [ ] **Add chaos testing for cluster scenarios**
  _Justification:_ Integration tests use clean network. Need to test packet loss, latency, and node failures.
  _Tools:_ Toxiproxy, tc (traffic control), or Chaos Mesh
  _Location:_ `tests/integration/`
  _Complexity:_ Medium

- [ ] **Increase unit test coverage to 80%+**
  _Justification:_ Current coverage unknown. Many edge cases untested.
  _Focus:_ Error paths in gossip, connection pool edge cases, config validation
  _Location:_ `tests/unit/`
  _Complexity:_ Medium

- [ ] **Add property-based testing for Radix Tree**
  _Justification:_ Current tests use fixed inputs. Property-based testing finds edge cases automatically.
  _Tool:_ RapidCheck (C++) or custom generators
  _Location:_ `tests/unit/radix_tree_test.cpp`
  _Complexity:_ Medium

### 5.3 Client SDKs & Documentation

- [ ] **Add runbook for common operational tasks**
  _Justification:_ No troubleshooting guide. Operators need documentation for: scaling, debugging, disaster recovery.
  _Location:_ `docs/runbook.md`
  _Complexity:_ Low

### 5.5 rvctl CLI Enhancements

The `rvctl` CLI tool (tools/rvctl) provides operator-friendly access to Ranvier's Admin API. Several endpoints and quality-of-life features are not yet exposed.

- [ ] **Refactor rvctl into package structure when >4000 lines**
  _Justification:_ Currently ~3300 lines as single file for easy deployment. If significant features are added, refactoring improves maintainability. Current section comments provide navigation.
  _Threshold:_ >4000 lines or >50 functions
  _Structure:_ `rvctl_lib/{cli.py, client.py, config.py, commands/, completions/}`
  _Location:_ `tools/rvctl`
  _Complexity:_ Medium
  _Priority:_ Low (defer until threshold reached)

- [ ] **Add unit tests for rvctl command functions**
  _Justification:_ CLI commands lack automated testing. Mock-based tests would catch regressions.
  _Location:_ `tests/unit/test_rvctl.py` (new)
  _Complexity:_ Medium
  _Priority:_ Low

- [ ] **Add `rvctl doctor` command for connectivity troubleshooting**
  _Justification:_ Operators need quick diagnosis of connection issues. Command would check: API reachability, auth validity, metrics endpoint, DNS resolution.
  _Usage:_ `rvctl doctor`
  _Location:_ `tools/rvctl`
  _Complexity:_ Low
  _Priority:_ Low

### 5.6 Build System

- [ ] **Add Windows/macOS cross-compilation support**
  _Justification:_ Contributors on non-Linux need Docker for development. Native builds improve DX.
  _Note:_ Seastar is Linux-only; may require abstraction layer.
  _Location:_ `CMakeLists.txt`
  _Complexity:_ High

- [ ] **[P3] Pin Seastar to a specific commit in `Dockerfile.base` and `Dockerfile.base.default-alloc`**
  _Justification:_ Both Dockerfiles currently do `git clone --depth 1 https://github.com/scylladb/seastar.git` with no SHA pin. The production base and the default-allocator base are independent Docker images that can be rebuilt at different times, so they can silently end up tracking different upstream Seastar commits — production on one SHA, the fuzz/sanitizer unblock base on another. Any divergence between the two that affects test-vs-production parity (allocator-adjacent code, header signatures, ABI) would only surface as a confusing test failure rather than as a config diff. The same goes for the production base rebuilding against a different SHA than a prior production deployment, which is a release-reproducibility concern independent of §18.
  _Approach:_ Pin to a tested commit in both Dockerfiles (mirror the pattern already in place for `tokenizers-cpp` at `Dockerfile.base:73-76`, including the "To update: see ..." comment pointing at this ticket). Bump the pin deliberately when there's a reason (Seastar fix needed, security patch). Add a short bump-checklist subsection to this ticket once the initial pin lands.
  _Location:_ `Dockerfile.base:50`, `Dockerfile.base.default-alloc:91-92` (Seastar `git clone` steps).
  _Complexity:_ Low.
  _Surfaced by:_ §18 P3 "Unblock Seastar-dependent fuzzing" — the default-allocator base added there made the existing drift risk in `Dockerfile.base` more visible, since now two Dockerfiles independently clone Seastar HEAD.

---


---

## 6. Integration Tests (End-to-End Validation)

**Status: CLOSED (2026-05-17).** All 21 sub-tickets resolved across 12 `tests/integration/` suites.

Closure narrative — the end-to-end coverage roadmap carved out by the v2.0.0 Strategic Assessment (§7) on 2026-01-31 and driven to completion between January and May 2026, covering shared fixtures, mock-backend fault injection, compose profiles, Make targets, and seven sub-areas (HTTP pipeline, routing, resilience, observability, lifecycle/persistence, edge cases) — extracted on 2026-05-17 to a dedicated audit doc to keep this backlog focused on active work:

- [`docs/audits/integration-tests-2026-01-31.md`](docs/audits/integration-tests-2026-01-31.md)
  — per-ticket resolutions and end-state summary (this section's history).
- [`BACKLOG.md §7`](#7-strategic-assessment-2026-01-31)
  — the v2.0.0 Strategic Assessment that framed end-to-end coverage as a launch blocker.

The section heading and anchor (`#6-integration-tests-end-to-end-validation`) are preserved here as a stable pointer for the table of contents and the cross-references in the audit doc.

---

## 7. Strategic Assessment (2026-01-31)

**Status: CLOSED (2026-05-21).** Both tracking items resolved.

- §6 (integration test coverage) — closed 2026-05-17, see [`docs/audits/integration-tests-2026-01-31.md`](docs/audits/integration-tests-2026-01-31.md).
- The lone §8.6 action item (track `config.hpp` complexity, split at >2000 LOC) was preempted by an actual split: `src/config.hpp` is now a 19-line facade re-exporting `config_schema.hpp` (572 LOC, structs) and `config_loader.{hpp,cpp}` (1941 LOC, YAML parsing), with `config_infra.hpp` (450 LOC) additionally separating infrastructure from product config. The >2000 LOC trigger on the monolithic header can never fire.

The section heading and anchor (`#7-strategic-assessment-2026-01-31`) are preserved as a stable pointer for the table of contents and the §6 closure narrative.

---

## 8. Benchmark Extensions
### 9.1 Production Prompt Traces

- [ ] **Define trace format (JSON/JSONL) for production prompt patterns**
  _Justification:_ Synthetic prompts don't capture real-world prompt distribution. Production traces enable realistic performance validation.
  _Deliverables:_
  - Define schema capturing prompt content, timestamps, user sessions
  - Support prefix annotation for shared system messages
  - Include metadata: model, temperature, max_tokens
  _Location:_ `tests/integration/data/traces/` (new), schema doc
  _Complexity:_ Low

- [ ] **Modify locustfile_real.py to load and replay traces**
  _Justification:_ Current Locust test uses synthetic prompts with fixed distributions. Trace replay enables historical traffic patterns.
  _Approach:_ Add `TraceLoader` class, `--trace-file` parameter, timestamp-based replay scheduling
  _Location:_ `tests/integration/locustfile_real.py`
  _Complexity:_ Medium

- [ ] **Add --trace-file option to bench.sh**
  _Justification:_ Simplify trace-based benchmarking via CLI.
  _Location:_ `scripts/bench.sh`
  _Complexity:_ Low

- [ ] **Create tool to anonymize/sanitize production logs into trace format**
  _Justification:_ Production logs contain sensitive data. Anonymization tool enables safe trace collection.
  _Approach:_ PII detection, content hashing, prefix preservation, configurable anonymization rules
  _Location:_ `scripts/anonymize_traces.py` (new)
  _Complexity:_ Medium

### 9.2 Cache Pressure Scenarios

- [ ] **Add --unique-prefixes N option to control prefix diversity**
  _Justification:_ Current benchmarks use 5 unique prefixes. Real deployments may have thousands. Need to test cache behavior at scale.
  _Location:_ `tests/integration/locustfile_real.py`, `scripts/bench.sh`
  _Complexity:_ Low

- [ ] **Create "cache-pressure" prompt distribution**
  _Justification:_ Test behavior when unique prefixes exceed KV cache capacity. Validates eviction policies and degraded performance.
  _Approach:_ Generate N unique prefixes > vLLM block capacity, measure cache hit rate degradation curve
  _Location:_ `tests/integration/locustfile_real.py`
  _Complexity:_ Medium

- [ ] **Add metrics to detect cache evictions (if vLLM exposes this)**
  _Justification:_ Understanding cache eviction rate helps tune cache size and routing policy.
  _Approach:_ Query vLLM `/metrics` for `vllm:cache_evictions_total` or similar, add to benchmark report. See also: [Push-based cache eviction notifications](docs/architecture/push-cache-eviction-notifications.md) for a design that goes beyond metrics to actively update Ranvier's routing state.
  _Location:_ `tests/integration/locustfile_real.py`
  _Complexity:_ Low

- [ ] **Document expected behavior when cache overflows**
  _Justification:_ Operators need guidance on capacity planning and expected degradation.
  _Location:_ `docs/benchmarks/benchmark-guide-8xA100.md`
  _Complexity:_ Low

### 9.3 Larger Models

- [ ] **Update bench.sh to support tensor-parallel vLLM across multiple GPUs**
  _Justification:_ 70B+ models require tensor parallelism. Current bench.sh assumes single-GPU vLLM instances.
  _Approach:_ Add `--tensor-parallel N` flag, adjust vLLM launch command, GPU allocation logic
  _Location:_ `scripts/bench.sh`
  _Complexity:_ Medium

- [ ] **Add recommended configurations for 70B (8x A100) and 405B (multi-node)**
  _Justification:_ Users need reference configurations for large model deployments.
  _Deliverables:_ Sample configs, memory requirements, expected TTFT ranges
  _Location:_ `docs/benchmarks/benchmark-guide-8xA100.md`, `docs/benchmarks/benchmark-guide-405B.md` (new)
  _Complexity:_ Medium

- [ ] **Adjust expected TTFT thresholds based on model size**
  _Justification:_ Current thresholds calibrated for 8B-13B models. Larger models have different latency profiles.
  _Location:_ `tests/integration/locustfile_real.py`, benchmark documentation
  _Complexity:_ Low

- [ ] **Document memory requirements and GPU configurations**
  _Justification:_ Operators need clear guidance on hardware requirements per model size.
  _Location:_ `docs/deployment/hardware-requirements.md` (new)
  _Complexity:_ Low

### 9.4 Traffic Variability

- [ ] **Add traffic shapes to locustfile: ramp-up, spikes, diurnal patterns**
  _Justification:_ Real traffic is not steady-state. Bursty traffic tests cache warm-up and backpressure behavior.
  _Approach:_ Custom `LoadTestShape` classes for different patterns
  _Location:_ `tests/integration/locustfile_real.py`
  _Complexity:_ Medium

- [ ] **Add --traffic-pattern option (steady, bursty, ramp, spike)**
  _Justification:_ CLI option to select traffic shape without code changes.
  _Location:_ `scripts/bench.sh`, `tests/integration/locustfile_real.py`
  _Complexity:_ Low

- [ ] **Measure cold-start impact when traffic spikes after idle periods**
  _Justification:_ Production systems experience traffic spikes after quiet periods. Cache is cold, need to measure warm-up time.
  _Approach:_ Add idle period before spike, track cache hit rate over time, report warm-up duration
  _Location:_ `tests/integration/locustfile_real.py`
  _Complexity:_ Medium

- [ ] **Add metrics for cache warm-up time and hit rate over time**
  _Justification:_ Time-series cache metrics help operators understand warm-up behavior and set appropriate scaling policies.
  _Approach:_ Periodic cache hit rate sampling (every 10s), export as CSV alongside benchmark report
  _Location:_ `tests/integration/locustfile_real.py`
  _Complexity:_ Medium


---

## 9. Load-Aware Prefix Routing
### 10.1 Prerequisites

- [ ] Confirm vLLM `/metrics` endpoint exposes queue depth (optional enhancement - not required)

### 10.4 Post-Implementation Checklist

- [ ] Run `validation/validate_v1.sh` (reactor stall detection)
- [ ] Run `tests/integration/test_load_aware_routing.py`
- [ ] Run benchmark: `scripts/bench.sh --users 30` (verify >35% TTFT improvement)
- [ ] Consider follow-up: hot prefix replication (Option 2 from issue)

> **Implementation Complete**: All 8 steps completed in PRs #222, #223, #224 (2026-02-05)


---

## 10. HTTP Controller Review (2026-02-14)
### 15.5 Optimize Per-Chunk Flush in SSE Streaming Loop

- [ ] **Reduce flush frequency in `stream_backend_response()` via timer-based coalescing**
  _Justification:_ Every `bundle.in.read()` iteration triggers `write()` + `flush()` to the client. At typical LLM token rates (30-100 tok/s), each token arrives as a separate TCP segment, so this is effectively **one `sendmsg()` syscall per token** at steady state. Natural TCP batching only helps during bursts (multiple tokens arriving in one segment, which `StreamParser::push()` concatenates into a single `res.data`). At high concurrency (many concurrent streams), the per-token syscall overhead becomes measurable.

  **Previous attempt (2026-02-14, reverted in #280):** Flushed only on first write (TTFT) and `[DONE]`, relying on Seastar's 8KB `output_stream` buffer for intermediate events. This caused a **3.3x TTFT regression** because small SSE events (10-50 bytes each) never fill the 8KB buffer, stalling delivery for seconds until enough tokens accumulate. The regression was caught in production load testing and reverted.

  **Why "just skip flushes" fails:** Seastar's `output_stream` buffers 8KB by default. At 30 bytes/token, that's ~270 tokens (~9 seconds at 30 tok/s) before the buffer auto-flushes. SSE requires real-time delivery, so any approach that removes intermediate flushes without a bounded-latency fallback will break streaming.

  **Why "reactor tick coalescing" is not straightforward:** Seastar provides no primitive to check "is there more work pending in this reactor tick." `seastar::yield()` / `coroutine::maybe_yield()` are control-flow primitives, not introspection tools. You cannot peek at a future's readiness without consuming it, so "read-ahead to decide whether to flush" requires restructuring the entire loop.

  1. On entering the streaming loop, arm a periodic timer (~10ms interval, matching `lowres_clock` resolution).
  2. In the read loop, call `co_await client_out.write(res.data)` **without** `flush()`.
  3. The timer callback flushes whatever has accumulated: `(void)client_out.flush().handle_exception(...)` with a `seastar::gate` holder per Rule #5.
  4. Flush **immediately** on `res.done` (terminal event) and on stream errors/cleanup.
  5. Disarm the timer on loop exit (before `client_out.close()`).

  - The timer is **per-request** (created/destroyed with each `stream_backend_response()` call). This is fine — Seastar's `timer_set` is optimized for frequent create/cancel cycles. See existing patterns: `router_service.cpp:2058` (batch flush), `connection_pool.hpp:500` (reaper timer).
  - The timer callback is synchronous but `flush()` is async. Use the fire-and-forget pattern with gate guard: `(void)flush().finally([holder = std::move(holder)] {})`.
  - Must handle the race between timer-initiated flush and loop-initiated close. The gate ensures the flush completes before stream teardown.
  - Must handle `flush()` failure in the timer callback (client disconnect). Log and set a flag the main loop checks, or let the next `write()` catch the broken pipe.
  - **10ms worst-case latency** is acceptable for SSE token streaming (human-imperceptible). This coalesces 1-3 tokens per flush at typical rates, reducing syscalls by ~2-3x.

  - **TTFT test:** Measure time from first backend token to client receipt. Must be <15ms above baseline (currently ~1ms with per-read flush).
  - **Stall test:** Stream 100+ tokens at 30 tok/s, verify no token is delayed >20ms from backend receipt to client delivery.
  - **Burst test:** Send 10 tokens in <1ms from backend, verify they arrive at client in one batch (not 10 separate deliveries).
  - **Disconnect test:** Client disconnects mid-stream, verify timer is cleaned up and no use-after-free.
  - **Shutdown test:** Server drains while streams are active, verify gate prevents timer callback after stream teardown.



---

## 11. Hot-Path Performance Audit (2026-02-15)
### 20.7 Jump Consistent Hash May Reduce Cache Affinity vs Modular Hash

- [ ] **Evaluate whether jump consistent hash improves or degrades prefix cache locality**
  _Justification:_ The modular hash was replaced with jump consistent hash (`router_service.cpp:517-532`, called at line 1221) for better distribution uniformity when backends are added/removed. Jump consistent hash (Lamping & Veach, 2014) provides minimal disruption on topology changes but produces a different mapping than the previous modular hash. This means existing prefix→backend affinities were reshuffled. The benchmark regression may partly reflect degraded cache locality if the new hash distributes related prefixes differently across backends. This is speculative — the hash should be equally good for cache affinity in steady state — but worth validating.
  _What to change:_ Run a controlled A/B test comparing jump consistent hash vs the previous modular hash with identical workloads. If the steady-state cache hit rate and XLarge TTFT improvement are equivalent, the hash change is not a factor. If they differ, investigate whether the hash function's output distribution interacts poorly with the specific prefix patterns in the benchmark workload.
  _Location:_ `src/router_service.cpp:517-532` (implementation), `1221` (call site)
  _Complexity:_ Low (testing only)
  _Priority:_ P3 — Investigation; unlikely to be a factor but easy to rule out

### 20.8 Client-Token Path Redundant JSON Parse

- [ ] **Optimize `extract_prompt_token_ids()` to avoid full JSON parse**
  _Justification:_ When clients send pre-tokenized `prompt_token_ids`, the `extract_prompt_token_ids()` function parses the entire request body with RapidJSON (`doc.Parse(body.data(), body.size())`) just to extract the token array. For large requests with long system prompts, this is a full JSON parse of potentially tens of KB. The body is also parsed again downstream for forwarding/rewriting, making this parse redundant. Benchmark shows 0.35ms on the client-token path — 34x faster than server-side tokenization (12ms) but still the dominant cost on this path.
  _What to change:_ Options ranked by impact:
  (a) **Share the parse**: Parse the body once early in the request handler, pass the `rapidjson::Document` to both `extract_prompt_token_ids()` and downstream rewriting. Eliminates one full parse.
  (b) **Targeted extraction**: Use a SAX-style or on-demand parser to scan only for the `"prompt_token_ids"` key without parsing the entire document.
  (c) **SIMD token validation**: Replace the per-element bounds-checking loop (lines 731-755) with SIMD range checks — process 8-16 token IDs per instruction instead of one-by-one branch-heavy iteration.
  _Location:_ `src/request_rewriter.hpp:693-760` (implementation), `src/http_controller.cpp:801` (call site)
  _Complexity:_ Low (option a), Medium (options b/c)
  _Priority:_ P3 — Performance; 0.35ms is already fast but becomes significant at high concurrency with client-side tokenization


---

## 12. Request Lifecycle Performance Analysis (2026-02-20)
### 21.4 Avoid Heap Copy of Text for Tokenizer Cache Insertion

- [ ] **Eliminate redundant `std::string` copy captured in thread-pool tokenization continuation**
  _Justification:_ At line 325, the thread-pool tokenization path captures `text_copy = std::string(text)` in the `.then()` continuation lambda solely for cache insertion after tokenization completes. For a typical 4KB request body, this is a guaranteed heap allocation on every cache-miss tokenization dispatched to the thread pool. With 80–90% cache hit rates for system messages, this primarily affects user messages — but those are exactly the requests that take the full 5–13ms tokenization path, adding allocation pressure to an already-expensive operation.
  _What to change:_ (a) Examine the cache's `insert()` and `lookup()` signatures. If the cache uses hash-based lookup internally, compute the hash before dispatch (on the reactor, which already has the `string_view`) and pass only the hash + a pre-hashed key to the continuation. (b) If the cache API requires the full string for insertion (stores the key), consider having the thread pool worker do the cache insertion (it already has a local copy of the text for FFI per Rule #15). Ensure the thread pool worker's cache access is shard-safe. (c) Alternatively, return the text copy from the thread pool submission alongside the tokens, reusing the copy already made for FFI safety. The goal is to avoid a second copy in the continuation.
  _Location:_ `src/tokenizer_service.cpp:324-339`
  _Complexity:_ Low
  _Priority:_ P2 — Performance; ~4KB heap allocation per cache-miss tokenization

### 21.5 Reduce `sstring` Reallocations in StreamParser

- [ ] **Pre-size the `_accum` buffer or switch to a chunk chain to reduce reallocations during streaming**
  _Justification:_ `StreamParser::push()` at line 57 appends each network chunk to `_accum` (a `seastar::sstring`). After exceeding the 15-byte SSO threshold (virtually every HTTP response), each append may trigger a reallocation + copy. A 100KB response in 50 chunks causes ~6–8 reallocations. The compaction at line 114 adds another `memmove` when read position exceeds 50% of the buffer, which is correct but doubles the copy work after each compaction cycle.
  _What to change:_ (a) During `parse_headers()` (line 133), if a `Content-Length` header is present, extract it and pre-size `_accum` to at least that value. This eliminates all reallocations for non-streaming (non-chunked) responses. (b) For chunked responses (no Content-Length), pre-size `_accum` to `StreamParserConfig::initial_output_reserve` (4096) on first push. (c) Note: `seastar::sstring` does not have `reserve()`. You may need to switch `_accum` to `std::string` (which does have `reserve()`), or use a `seastar::temporary_buffer<char>` chain that avoids copying entirely. (d) If switching to a chain, `compact_if_needed()` is replaced by dropping consumed chunks. Measure tradeoff: the chain avoids copies but complicates parsing when a token (e.g., `\r\n`) spans two chunks.
  _Location:_ `src/stream_parser.cpp:57`, `src/stream_parser.hpp`
  _Complexity:_ Medium
  _Priority:_ P3 — Performance; 6–8 reallocations per response, each O(N) copy

### 21.8 Build Backend HTTP Headers Without Intermediate String Allocations

- [ ] **Replace `sstring` concatenation with `fmt::format` or pre-reserved append for HTTP header construction**
  _Justification:_ At lines 425–437, backend request headers are built via repeated `sstring` concatenation (`+` operator). Each `+` allocates a new `sstring`, copies left and right operands, and frees the old buffer. For 6 concatenation steps, that is 5 intermediate allocations. This runs on every proxied request.
  _What to change:_ (a) Replace with `fmt::format()` (Seastar includes fmt) for a single allocation. (b) Handle the conditional `traceparent` header (line 433–435) — either include it in the format with a conditional, or append it separately. (c) Append `"Connection: keep-alive\r\n\r\n"` (line 437) in the same operation. (d) Note: `fmt::format` returns `std::string` — verify that `bundle.out.write()` accepts it or convert to `sstring`. No behavior change — same header order, same values.
  _Location:_ `src/http_controller.cpp:425-437`
  _Complexity:_ Low
  _Priority:_ P3 — Performance; 5 temporary sstring allocations per request

### 21.9 Skip JSON Parse When Client Provides Tokens and Prefix Boundary

- [ ] **Avoid `extract_text_with_boundary_info()` JSON parse when client provides both tokens and prefix boundary**
  _Justification:_ At line 833, `extract_text_with_boundary_info()` is called unconditionally for all non-client-token requests. At line 953–957, it is called again if `text_extraction` was not populated (client-tokens path) and prefix boundary detection is enabled. The client-tokens path can still trigger a ~500µs JSON parse for boundary detection even though the client already provided both `prompt_token_ids` and `prefix_token_count`.
  _What to change:_ (a) In the client-tokens path, if `_config.enable_prefix_boundary` is enabled, eagerly call `extract_text_with_boundary_info()` after determining `used_client_tokens=true`, and cache the result in `text_extraction`. (b) Alternatively, add a fast path: if the client provides both `prompt_token_ids` AND `prefix_token_count` (already checked at line 935), skip the JSON parse entirely — both pieces of information needed for routing are already available. (c) The goal: when client provides both fields, zero JSON parsing should occur.
  _Location:_ `src/http_controller.cpp:795-957`
  _Complexity:_ Low
  _Priority:_ P3 — Performance; ~500µs JSON parse wasted when client provides all needed data

### 21.10 Capture `lowres_clock::now()` Once Per Streaming Loop Iteration

- [ ] **Cache `lowres_clock::now()` at the top of the streaming loop to eliminate duplicate call**
  _Justification:_ At lines 476 and 487 in `stream_backend_response()`, `lowres_clock::now()` is called twice within 10 lines. `lowres_clock` updates at ~100Hz (10ms resolution), so consecutive calls return the same value. This repeats for every chunk in the streaming loop (potentially hundreds of chunks per response).
  _What to change:_ Add `auto now = lowres_clock::now();` at the top of the while loop body (before line 476). Replace both `lowres_clock::now()` calls with `now`. No behavioral change.
  _Location:_ `src/http_controller.cpp:474-488`
  _Complexity:_ Trivial
  _Priority:_ P4 — Cleanup; negligible performance impact, improves code clarity

---


---

## 13. Code Modularity (Low Priority)
### 22.1 Extract BackendRegistry Interface from RouterService

- [ ] **Decouple HealthService and K8sDiscoveryService from RouterService**
  _Justification:_ HealthService and K8sDiscoveryService take `RouterService&` directly. They only use `get_all_backend_ids()`, `get_backend_address()`, and `set_backend_status()`. Extracting a `BackendRegistry` interface makes both services independently testable without constructing a full RouterService.
  _What to change:_ Define a `BackendRegistry` abstract class with the three methods above. Have RouterService implement it. Change HealthService and K8sDiscoveryService constructors to accept `BackendRegistry&`.
  _Location:_ `src/health_service.hpp`, `src/k8s_discovery_service.hpp`, `src/router_service.hpp`
  _Complexity:_ Low
  _Priority:_ **P2** — Promoted; prerequisite for §15 Tier 2 (vLLM metrics ingestion)

### 22.2 Split config_schema.hpp into Infrastructure and Product Configs

- [x] **Separate generic infrastructure configs from routing-specific configs**
  _Justification:_ `config_schema.hpp` is 618 lines mixing infrastructure configs (ServerConfig, PoolConfig, HealthConfig, TlsConfig, AuthConfig, etc.) with Ranvier-specific configs (RoutingConfig, AssetsConfig). Splitting reduces cognitive load and makes infrastructure configs independently reusable.
  _What to change:_ Move infrastructure config structs to `config_infra.hpp`. Keep RoutingConfig and AssetsConfig in `config_schema.hpp`. RanvierConfig includes both headers.
  _Location:_ `src/config_schema.hpp`
  _Complexity:_ Low
  _Priority:_ **P1** — Promoted; prerequisite for §15 Tier 1 (cost estimation + priority configs)

### 22.3 Split MetricsService into Helpers and Ranvier-Specific Counters

- [x] **Extract generic histogram/counter patterns from Ranvier-specific metrics**
  _Justification:_ `metrics_service.hpp` is 620 lines mixing reusable patterns (MetricHistogram class, bucket definitions, per-backend metrics map) with Ranvier-specific counters (tokenization, ART, prefix boundary). Splitting makes the generic patterns reusable and reduces file size.
  _What to change:_ Move MetricHistogram, bucket helpers, and the bounded per-backend metrics pattern to `metrics_helpers.hpp`. Keep Ranvier-specific counters in `metrics_service.hpp`.
  _Location:_ `src/metrics_service.hpp`
  _Complexity:_ Low
  _Priority:_ **P1** — Promoted; prerequisite for §15 Tier 1 (per-priority metrics)

### 22.4 Template ShardedConfig on Config Type

- [ ] **Make ShardedConfig generic instead of hardcoded to RanvierConfig**
  _Justification:_ Trivial change (`ShardedConfig<T>` with backward-compatible alias `using ShardedConfig = BasicShardedConfig<RanvierConfig>`). Follows the existing pattern used by ConnectionPool, CircuitBreaker, and RateLimiter.
  _Location:_ `src/sharded_config.hpp`
  _Complexity:_ Trivial
  _Priority:_ P4 — Consistency with existing template patterns

### 22.5 Deduplicate router_service.cpp Compilation Across Test Targets

- [x] **Stop recompiling router_service.cpp (and its gossip/telemetry companions) once per test executable**
  _Justification:_ `router_service.cpp` is compiled five times per cold build — once into `libranvier_core.a` and once each for `router_service_test`, `cache_eviction_test`, `prefix_hash_index_lifecycle_test`, and `application_test`-class targets that list it as a source. Each instance costs ~1–2 GB of cc1plus RSS (Seastar + Abseil + coroutine headers), so a parallel cold build can OOM-kill the compiler on memory-constrained containers (observed 2026-07-03: `c++: fatal error: Killed signal terminated program cc1plus` during `make test`; retry succeeded once most objects existed). Every new RouterService-adjacent test suite makes this worse.
  _What to change:_ Link Seastar-dependent test executables against `ranvier_core` (or introduce a CMake `OBJECT` library for the shared test source set: router_service, telemetry_service, node_slab, gossip_*, crypto_offloader, dtls_context) instead of relisting the .cpp files per target. Verify no per-target compile-definition differences before consolidating; zero behavioral change intended (`/refactor` scope).
  _Location:_ `CMakeLists.txt` (test target definitions)
  _Complexity:_ Low–Medium (mechanical, but touches every Seastar-dependent test target)
  _Priority:_ P3 — Developer-experience/build-capacity; promote if cold-build OOMs recur in CI or dev containers
  _Completed:_ 2026-07-03 — Introduced a `router_test_support` CMake `OBJECT` library (router_service, telemetry_service, node_slab, gossip_{service,protocol,consensus,transport}, crypto_offloader, dtls_context) shared by `router_service_test`, `cache_eviction_test`, and `prefix_hash_index_lifecycle_test`, so the 9-file set compiles once for those three targets instead of three times (router_service.cpp: 5→3 total compiles). `application_test` deliberately keeps its own source list: it may define `RANVIER_DEBUG_METRICS` (which `gossip_service.cpp` keys off), so sharing a def-free object set would change its build under `-DRANVIER_DEBUG_METRICS=ON`. The sanitizer loop was extended to instrument the new object library so ASan/UBSan coverage of the shared TUs is unchanged. Zero behavioural change (`/refactor` scope).

---


---

## 14. Shard 0 Role Isolation Analysis (2026-03-06)
### 23.1 Exclude Shard 0 from P2C Candidate Pool

- [ ] **When cross-shard dispatch is implemented, exclude shard 0 from P2C candidate selection**
  _Justification:_ Shard 0 runs all control plane services (gossip consensus, K8s discovery, health probes). Under peak data plane load, these compete for reactor time, risking gossip heartbeat deadline misses and delayed health state propagation. Excluding shard 0 from P2C candidates protects control plane latency with minimal data plane capacity loss (~6% on 16-core).
  _Prerequisite:_ Backlog item 15.1 Option A (implement actual cross-shard dispatch via `smp::submit_to`). Until then, this change has no effect since P2C is advisory-only.
  _What to change:_ In `shard_load_balancer.hpp`, modify `select_shard_p2c()` candidate generation to exclude shard 0: change `std::uniform_int_distribution<uint32_t> dist(0, _shard_count - 1)` to `dist(1, _shard_count - 1)`. Alternatively, add a configurable `_excluded_shards` set for flexibility. Also update `select_shard_async()` candidate generation to match.
  _Location:_ `src/shard_load_balancer.hpp` (lines 114, 164-169)
  _Complexity:_ Low
  _Priority:_ P2 — Deferred until cross-shard dispatch ships

### 23.2 Hard Shard 0 Isolation (Future — Evidence-Gated)

- [ ] **If shard 0 reactor utilization consistently exceeds 80% while other shards are below 50%, isolate shard 0 from data plane entirely**
  _Justification:_ In large clusters (8+ nodes, 20+ backends), control plane work becomes non-trivial: gossip protocol traffic scales with cluster size, health probes scale with backend count, K8s watch reconnects can spike during topology changes. If shard 0 becomes a bottleneck, full isolation prevents cascading degradation.
  _Evidence trigger:_ Monitor `seastar_reactor_utilization` on shard 0 vs other shards under production load. Only proceed if sustained asymmetry is observed.
  _What to change:_ In `application.cpp:697-699`, conditionally skip data plane route registration on shard 0. Keep `/health` endpoint accessible on shard 0 (or move to all shards). May require Seastar `SO_INCOMING_CPU` tuning to prevent OS from dispatching TCP connections to shard 0.
  _Location:_ `src/application.cpp` (lines 697-699), `src/http_controller.cpp` (route registration)
  _Complexity:_ Medium
  _Priority:_ P3 — Only if evidence warrants; premature on clusters <8 nodes or <16 cores
  _Tradeoff:_ Permanently loses 1/N data plane capacity (25% on 4-core, 12% on 8-core, 6% on 16-core). Shard 0 would be mostly idle between control plane bursts — wasted core on small deployments.

---

## 15. Intelligence Layer Roadmap (2026-03-25)

Prioritized implementation plan derived from [VISION.md](docs/architecture/VISION.md).
Chassis refactors (§13) are interleaved where they prevent rework on shared files.

### Tier 1: Foundation (do now)

- [x] **[P1] Split config_schema.hpp** (§13 item 22.2, promoted from P4)
  _Why now:_ Tier 1 features add CostEstimationConfig + PriorityQueueConfig. Splitting infra vs product configs first avoids a second move.
  _Location:_ `src/config_schema.hpp`
  _Complexity:_ Low

- [x] **[P1] Split metrics_service.hpp** (§13 item 22.3, promoted from P4)
  _Why now:_ Tier 1 features add per-priority metrics. Same logic.
  _Location:_ `src/metrics_service.hpp`
  _Complexity:_ Low

- [x] **[P1] Cost Estimation + Priority Tiers (VISION 1.1+1.2 merged)**
  _Effort:_ ~2.5 weeks
  _Scope:_ ProxyContext cost fields, input_tokens as initial cost proxy, PriorityLevel enum, PriorityQueue, X-Ranvier-Priority header, per-priority metrics. Heuristic decay deferred to v1.1.
  _Files:_ `src/http_controller.{hpp,cpp}`, `src/config_schema.hpp`, `src/metrics_service.hpp`
  _Dependencies:_ config + metrics splits above
  _Complexity:_ High

- [x] **[P1] Intent Classification (VISION 1.4)**
  _Effort:_ ~1 week
  _Scope:_ RequestIntent enum (AUTOCOMPLETE/CHAT/EDIT), FIM detection, wire-format inspection, intent-based routing hints, per-intent metrics.
  _Files:_ `src/http_controller.{hpp,cpp}`, `src/config_schema.hpp`, `src/config_loader.cpp`, `src/metrics_service.hpp`, `src/application.cpp`
  _Dependencies:_ 1.1+1.2
  _Complexity:_ Medium
  _Completed:_ 2026-03-28 — §15 Tier 1 fully complete.

### Tier 2: Cloud Intelligence

- [x] **[P2] Extract BackendRegistry interface** (§13 item 22.1, promoted from P4)
  _Why now:_ vLLM metrics ingestion wires into HealthService. Decoupling from RouterService first avoids deepening the coupling.
  _Location:_ `src/health_service.hpp`, `src/k8s_discovery_service.hpp`, `src/router_service.hpp`
  _Complexity:_ Low
  _Completed:_ 2026-03-31

- [x] **[P2] vLLM Metrics Ingestion (VISION 2.1)**
  _Effort:_ ~2 weeks
  _Scope:_ VLLMMetrics struct, /metrics scraping, Prometheus text parsing.
  _Files:_ `src/health_service.{hpp,cpp}`, `src/metrics_service.hpp`
  _Dependencies:_ BackendRegistry interface
  _Complexity:_ High
  _Completed:_ 2026-03-31

- [x] **[P2] Load-Aware Backend Selection (VISION 2.2)**
  _Effort:_ ~2 weeks (~30% infra exists from load-aware prefix routing)
  _Scope:_ P2C alternative selection, routing decision logic, thundering herd prevention.
  _Dependencies:_ 2.1
  _Complexity:_ High
  _Completed:_ 2026-03-31

- [x] **[P2] Cost-Based Routing (VISION 2.3)**
  _Effort:_ ~1.5 weeks
  _Scope:_ Per-backend cost budget, small-request fast lane, budget reservation/release.
  _Dependencies:_ 1.1+1.2, 2.2
  _Complexity:_ Medium
  _Completed:_ 2026-03-31 — §15 Tier 2 fully complete.

- [ ] **Re-benchmark: prefix + priority + load-aware vs baseline**

### Tier 3: Local Product

- [x] **[P2] Local Mode Config (VISION 1.3)**
  _Effort:_ ~1 week
  _Scope:_ LocalModeConfig, RANVIER_LOCAL_MODE env, conditional startup.
  _Files:_ `src/config_schema.hpp`, `src/application.cpp`
  _Complexity:_ Low

- [x] **[P2] Local Backend Discovery (VISION 3.1)**
  _Effort:_ ~1.5 weeks
  _Scope:_ Port scanning, semantic liveness, server type detection.
  _Dependencies:_ 1.3
  _Complexity:_ Medium

- [x] **[P2] Agent-Aware Request Handling (VISION 3.2)** ✓ Done (2026-03-29)
  _Effort:_ ~2 weeks
  _Scope:_ AgentRegistry, agent identification, pause/resume API.
  _Dependencies:_ 1.2, 1.4
  _Complexity:_ High

- [x] **[P3] Request Queuing with Pause/Resume (VISION 3.3)** ✓ Done (2026-03-29)
  _Effort:_ ~2 weeks | Risk: High
  _Scope:_ RequestScheduler pause-aware dequeue, per-agent queue depth limits, admin API stats.
  _Dependencies:_ 3.2
  _Complexity:_ High

### Tier 4: Polish (parallel, after Tier 3)

- [ ] **[P3] Single-Binary Local Distribution (VISION 4.1)**
  _Complexity:_ Medium

- [x] **[P3] Local Dashboard UI (VISION 4.2)** ✓ Done (2026-04-04)
  _Complexity:_ High
  _Delivered:_ Single-page dashboard at localhost:9180/dashboard with backend status, queue depths, agent table with pause/resume, and throughput stats. HTML embedded in binary via CMake. CORS gated behind DashboardConfig (auto-enabled in local mode).

- [x] **[P3] Documentation & Examples (VISION 4.3)** ✓ Done (2026-04-04)
  _Complexity:_ Low
  _Delivered:_ Getting Started (Local), Cloud Deployment Guide, IDE Integration Guide, Benchmark Reproduction Guide. README updated with Quick Start and Documentation sections.

### §15 Completion Note (2026-04-04)

**The Intelligence Layer Roadmap is complete.** All four tiers delivered:
- **Tier 1 (Foundation):** Cost estimation, priority tiers, intent classification — 2026-03-28
- **Tier 2 (Cloud Intelligence):** vLLM metrics, load-aware routing, cost-based routing — 2026-03-31
- **Tier 3 (Local Product):** Local mode, backend discovery, agent-aware handling, pause/resume — 2026-03-29
- **Tier 4 (Polish):** Documentation & examples, local dashboard UI — 2026-04-04

Remaining Tier 4 item (4.1 single-binary distribution) is deferred — not blocking the v1.0 release.

### Dashboard v2 (future improvements)

**Next iteration:**
- [ ] **[P2] Rolling request rate** — replace average-over-uptime req/s with a sliding window (60s ring buffer in `/dashboard/stats`). Current metric flatlines quickly and doesn't reflect real-time throughput.
  _Complexity:_ Low (add ring buffer to stats handler, ~50 lines)
- [ ] **[P2] Error breakdown** — split "Errors: N" into timeouts, connection errors, circuit breaker rejections. MetricsService already tracks these separately (`_requests_timeout`, `_requests_connection_error`, `_circuit_opens`); just expose via `/dashboard/stats`.
  _Complexity:_ Low (add fields to stats JSON, update dashboard JS)
- [ ] **[P3] Backend detail** — show circuit breaker state (closed/open/half-open) and active connections per backend. HealthService already tracks vLLM GPU metrics that could surface here too.
  _Complexity:_ Medium (need to expose circuit breaker state via admin API or new endpoint)

**Later:**
- [ ] **[P3] Cross-shard stats aggregation** — `/dashboard/stats` currently returns shard-0 counters only (correct for `--smp 1`). Multi-core needs `smp::invoke_on_all` to sum across shards, requiring an async handler instead of the sync `function_handler`.
  _Complexity:_ Medium (async handler pattern change + cross-shard summation)
- [ ] **[P4] WebSocket push** — replace 5s polling with push to eliminate the blind spot for transient queue depth spikes. Seastar has WebSocket support.
  _Complexity:_ High (new protocol, connection lifecycle management)
- [ ] **[P3] Request log tail** — last N requests with latency, status, backend, agent. Needs a bounded ring buffer per shard.
  _Complexity:_ Medium (bounded ring buffer + new endpoint + dashboard panel)
- [ ] **[P4] Model inventory per backend** — local discovery detects server type; could fetch `/api/tags` from Ollama to show available models on each backend.
  _Complexity:_ Medium (discovery service changes + dashboard UI)

### Chassis items deferred (no urgency)

- [ ] **[P4] Template ShardedConfig** (§13 item 22.4) — trivial, do whenever
- [ ] **[P4] Generalize gossip message types** — only when 2nd product committed

---

## 16. KV-Cache Compression-Aware Routing (2026-04-05)

Design exploration for making Ranvier's routing decisions aware of heterogeneous backend KV-cache capacity — motivated by Google's TurboQuant (~6x KV-cache compression, ICLR 2026), but applicable to any fleet where backends differ in effective cache capacity.

**Full proposal:** [`docs/architecture/kv-cache-compression-integration.md`](docs/architecture/kv-cache-compression-integration.md)

| Priority | Item | Complexity | TurboQuant-specific? |
|----------|------|------------|---------------------|
| P0 | Compression-aware load scoring (`load_score()` formula) | Low | No |
| P1 | Effective capacity in cost-based routing | Low | No |
| P1 | Fleet-wide cache efficiency metrics | Low | No |
| P2 | Capacity-aware hash fallback selection | Medium | No |
| P2 | Compression-aware route TTL | Low | No |
| P3 | Tiered compression signaling (Ranvier → backend) | High | Partially |

Core enabler: `compression_ratio` field in `BackendInfo` (static config initially, scraped later).

---

## 17. Hard Rules Audit Follow-ups (2026-05-05)

**Status: CLOSED (2026-05-17).** All sub-tickets resolved.

Closure narrative — per-rule fix tickets for the Rules 2/12/13/20 doc-correction pass on 2026-05-05, plus two P3 optional follow-ups (CI grep guardrail for `seastar::async(` and a concurrency cap on the gossip-broadcast hot path) that closed alongside the audit on 2026-05-17 — extracted on 2026-05-17 to a dedicated audit doc to keep this backlog focused on active work:

- [`docs/audits/hard-rules-audit-followups-2026-05-05.md`](docs/audits/hard-rules-audit-followups-2026-05-05.md)
  — per-finding resolutions (this section's history).
- [`.dev-context/claude-context.md`](.dev-context/claude-context.md)
  — canonical Hard Rules wording the audit followed (Rules 2/12/13/20 corrections were made there on 2026-05-05).

The section heading and anchor (`#17-hard-rules-audit-follow-ups-2026-05-05`) are preserved here as a stable pointer for the cross-references in the audit doc.

---

## 18. Request Lifecycle Crash-Risk Audit Follow-ups (2026-05-08)

**Status: CLOSED (2026-05-16).** All sub-tickets resolved.

Closure narrative — per-finding fix tickets, sanitiser-suite bring-up
(§18 P2), Seastar-default-allocator fuzz unblock (§18 P3), and all
spin-out CI/workflow tooling — extracted on 2026-05-17 to a dedicated
audit doc to keep this backlog focused on active work:

- [`docs/audits/request-lifecycle-empirical-followups-2026-05-08.md`](docs/audits/request-lifecycle-empirical-followups-2026-05-08.md)
  — empirical follow-ups (this section's history).
- [`docs/audits/request-lifecycle-crash-audit.md`](docs/audits/request-lifecycle-crash-audit.md)
  — static crash-risk audit that produced the findings.

The section heading and anchor (`#18-request-lifecycle-crash-risk-audit-follow-ups-2026-05-08`)
are preserved here as a stable pointer for the cross-references in the
audit doc.

---

## 19. Heterogeneous Backend Support (2026-05-16)

**Status: CLOSED (2026-05-17).** All sub-tickets resolved.

Closure narrative — the per-sub-section design, ticket plan, and individual resolution blocks (`BackendType` enum + lifecycle plumbing, ART-learn gate, vLLM `/metrics` scrape opt-out, static-config YAML schema with env-var-resolved API keys, K8s annotation + Secret resolution path, operator documentation) — extracted on 2026-05-17 to a dedicated audit doc to keep this backlog focused on active work. Also captures the post-closure framing-accuracy correction (Cerebras KV-cache vs managed-API-opacity rationale).

- [`docs/audits/heterogeneous-backend-support-2026-05-16.md`](docs/audits/heterogeneous-backend-support-2026-05-16.md)
  — per-ticket resolutions, design notes, and the framing correction (this section's history).
- [`docs/guides/hybrid-fleets.md`](docs/guides/hybrid-fleets.md)
  — operator-facing walkthrough produced by §19.5 (YAML + K8s paths, credential rules, rotation procedure, observability metrics).
- [`docs/internals/prefix-affinity-routing.md`](docs/internals/prefix-affinity-routing.md#backend-type-applicability)
  — internal per-`BackendType` applicability table produced by §19.5 (which types learn / scrape / forward `prompt_token_ids`, with codebase pointers to the enforcement sites).

The section heading and anchor (`#19-heterogeneous-backend-support-2026-05-16`) are preserved here as a stable pointer for the cross-references in `src/types.hpp`, `src/router_service.cpp`, `src/k8s_discovery_service.hpp`, `src/sqlite_persistence.cpp`, and the unit tests.

---

## 20. Routing Parity & Ecosystem Alignment (2026-06-07)

**Status: CLOSED (2026-06-14).** All actionable items (§20.1 P0.x, §20.2 P1.x) shipped and merged. §20.3 was P2 / out of scope.

Closure narrative — the per-item completion notes for the unified weighted scorer (P0.2), disaggregated prefill/decode pool roles (P0.3), native vLLM KV-event mode (P0.1, two PRs), OpenTelemetry GenAI semantic conventions (P1.6), the usage-ledger sink seam (P1.5), and the GIE Endpoint-Picker ext_proc mode (P1.4, two PRs) — plus the cross-cutting engineering decisions, lessons, and deferred follow-ups — were extracted on 2026-06-14 to a dedicated audit doc to keep this backlog focused on active work.

- [`docs/audits/routing-parity-ecosystem-alignment-2026-06-14.md`](docs/audits/routing-parity-ecosystem-alignment-2026-06-14.md)
  — per-item end state, cross-cutting decisions/lessons, and deferred follow-ups (this section's closeout record).
- [`docs/architecture/routing-direction-2026.md`](docs/architecture/routing-direction-2026.md)
  — the planning rationale and ecosystem context the work derived from.

Deferred follow-ups (recorded in the retrospective; would be promoted to new backlog sections if prioritised): GIE EPP 429 request-shedding, the inline-vs-sidecar ext_proc overhead benchmark, and per-model chat-template selection. The §20.3 P2 candidates (semantic/embedding cache, KV-offload awareness, guardrails hook, multi-provider/model routing) remain out of scope.

The section heading and anchor (`#20-routing-parity--ecosystem-alignment-2026-06-07`) are preserved here as a stable pointer for the in-source cross-references in `src/route_scorer.hpp`, `src/router_service.cpp`, `src/types.hpp`, `src/k8s_discovery_service.hpp`, `src/sqlite_persistence.cpp`, `src/gie_epp_server.hpp`, `src/http_controller.cpp`, and `src/application.cpp` (and the §20-referencing internals docs).

---

## 21. Cache-Aware Autoscaling Telemetry (2026-06-18)

Export the prefix→replica and per-prefix-hotness signals an external cache-aware
autoscaler needs to (a) drain the *coldest* replica rather than a hot one, and
(b) avoid reaping the last warm holder of a hot prefix.

**Status: P0–P3 CLOSED (P0–P2 2026-06-19; P3 / Phase 5 2026-06-20), incl. both P2 carve-outs.**

P0–P2 shipped and merged across three layers: the observability foundation
(bounded `StreamSummary` top-K + per-backend prefix hit/attempt gauges); the
node-level view (resident-route gauge, hot-prefix top-K as a `TelemetryService`
window aggregate + concentration gauges, and the auth-gated `GET /v1/cache/topology`
JSON); and the cluster-wide sole-holder path (`HOT_PREFIX_DIGEST` 0x07 gossip →
shard-0 `CacheTopologyIndex` with peer-death eviction + TTL age-out and per-window
self-apply, surfaced as `holders`/`sole_held` per JSON entry plus the
`ranvier_sole_held_hot_prefixes` and `hot_prefix_sole_held_request_share` gauges).
Both P2 carve-outs also shipped: the DEGRADED-quorum freeze (during split-brain
`sole_held` never reads `false` — fail-safe toward "do not reap") and the
`enable_cache_topology` dark-launch flag (default off; when off the cluster
sole-holder surface is omitted and the endpoint reverts to its P1 shape). The
decision spike (K=128; gauges-not-counters; reuse `TelemetryService` rather than
a new aggregator) and the per-slice as-built record were folded into the
architecture doc on closeout to keep this entry focused on active work.

P3 (Residency-verified holders, Phase 5) shipped and merged in 4 sub-phases (PRs
#587–#590): a shard-0 `RouterService::verified_resident_subset` seam intersects our
hot top-K with the native-KV `prefix_hash_index` residency mirror (5a); the subset
rides `HOT_PREFIX_DIGEST` v2 as a bitmap tail alongside the unchanged membership
digest (B-as-superset, 5b); `CacheTopologyIndex` records a two-state `(member,
verified)` holder tier (5c); and `verified_holders`/`verified_sole_held` surface in
the JSON plus the `ranvier_sole_held_verified_hot_prefixes` gauge, with the
DEGRADED-quorum freeze applied to the verified tier too (5d).

With P3 landed, `verified_sole_held` is the **accuracy-gated** signal an autoscaler
can consume for *automated* reaping: it counts nodes that verify a prefix RESIDENT
in their own KV cache (native trust), not merely route it, closing the
route-membership false-negative. The membership `sole_held` is unchanged and stays
the broader operator-observability signal. Both remain gated by the
`enable_cache_topology` dark-launch flag and the split-brain freeze.

**Scope boundary:** Ranvier *exports* telemetry only. The autoscaler (reap/pin
policy, replica lifecycle) lives in the external platform — reap-gating semantics
in particular are the scaler's decision, not Ranvier's.

- [`docs/architecture/cache-aware-autoscaler-telemetry.md`](docs/architecture/cache-aware-autoscaler-telemetry.md)
  — design rationale, signal inventory, the sole-holder asymmetry + 5-phase plan,
  and the **Implementation notes (as-built)** closeout record (spike findings,
  the `TelemetryService` course-correction, Hard-Rule watch).
- [`docs/benchmarks/cache-topology-telemetry-overhead.md`](docs/benchmarks/cache-topology-telemetry-overhead.md)
  — routing-overhead microbench (`touch()` 2.3 ns warm / 72 ns evict @ K=128;
  `hash_prefix` ~0.4 µs @128 tok, ~2 µs @512).

### Still open

| Priority | Item | Notes |
|----------|------|-------|
| Release gate | End-to-end A/B (telemetry on vs off) | Not yet run (not runnable in sandbox). Single-stream through one ingress; primary signal is `ranvier_router_routing_latency_seconds` p50/p99 delta **< 1%** with no p99 spike at the shard-0 window cadence. Wrap as `make bench-cache-topology` (per `bench-epp`); promote method + recorded floor to the benchmark doc when first run. |
| Optional | `cluster.residency_filter_membership` knob (Phase 5 follow-up) | Deferred, default off. Filters the membership digest to resident hashes before broadcast (the old "A"); needs no wire change since the full set is already transmitted. Only worth it for homogeneous native-KV fleets that want smaller digests. |

Deferred design note: `StreamSummary` keeps its O(K) min-scan eviction (72 ns @
K=128, far under the Rule #17 quota); upgrade to the O(1) bucket-list Space-Saving
variant only if K rises by orders of magnitude.

Bounding the fingerprint hash (originally scoped "P3, Low" — **reclassified
2026-06-19 after investigation: NOT a quick win**). The fingerprint *is* already
bounded on the fallback path (`prefix_len = min(len, prefix_token_length)`, default
128 ≈ 0.4 µs); the only uncapped cost is the `prefix_boundary` branch
(`router_service.cpp`), which hashes the full declared/detected prefix — and that
is **intentional**: it hashes the entire system message so requests sharing it
co-locate for cache reuse. A cap there is correctness-sensitive, not free: (1) it
degrades routing precision (distinct prompts sharing the first N tokens collide);
(2) the KV-event ledger's boundary-identity invariant requires any cap to be a
`block_alignment` multiple applied consistently, else native-KV route-learning
stops matching routing lookups; (3) lookup, both learn paths, and the
`X-Ranvier-Prefix-Hash` header must use the same effective depth or hits silently
become misses. If ever pursued, do it as an opt-in `prefix_hash_max_tokens` config
(default = current/unbounded), not a default change. The ~2 µs figure only arises
when an operator runs a large `prefix_token_length`/system prompt — an explicit
precision-vs-cost choice. See the architecture doc's as-built notes.

Section anchor (`#21-cache-aware-autoscaling-telemetry-2026-06-18`) is the stable
pointer for future in-source `// BACKLOG §21` cross-references.

---

## 22. Invariant Audit Findings (2026-07-03)

**Findings: CLOSED (2026-07-04).** All eight (I-1 HIGH unpruned prefix_hash_index
through I-8 LOW counter drift) fixed, merged, and verified; the one hardening
follow-up (V-1) is open below. Semantic-correctness pass over the routing hot path;
this audit also seeded the living invariant catalog `.dev-context/invariants.md`.

Detail lives in the frozen audit report, kept out of this backlog so it stays focused:

- [`.dev-context/invariant-audit-2026-07-03.md`](.dev-context/invariant-audit-2026-07-03.md)
  — findings I-1…I-8 with fix prompts, the "checked and found sound" record, and the
  2026-07-04 verification pass (per-finding disposition, PRs, tests; catalog flips).
- [`.dev-context/invariants.md`](.dev-context/invariants.md) — the invariant catalog
  (T/R/P/L/A entries) this audit seeded; the status source of truth going forward.

Open follow-up:

- [ ] [LOW] Harden: the I-1 index rebuild preserves ALL entries of fresh-native-stream backends without provenance or cap — stale learn-derived entries for a continuously-fresh backend persist until the stream lapses. Enforce `MAX_ENTRIES_PER_BACKEND` during preservation (drop + overflow counter), or add a per-entry provenance bit. (V-1, verification pass 2026-07-04 appended to the audit report)

The section heading and anchor (`#22-invariant-audit-findings-2026-07-03`) are
preserved as the stable pointer for in-source `// BACKLOG §22` cross-references.

---

## 23. Holistic Audit Findings (2026-07-04)

**Violations: CLOSED (2026-07-04).** All nine (V1 HIGH gossip-ACK dangling ref through
V9 doc-sync) fixed and merged; the nine tech-debt items below are separate and mostly
open. Hard Rules / async-integrity / drift pass over the post-February churn not
covered by the invariant audit (application, telemetry, config, metrics_service,
gossip_protocol, http_controller delta).

Detail lives in the frozen audit report, kept out of this backlog so it stays focused:

- [`.dev-context/holistic-audit-2026-07-04.md`](.dev-context/holistic-audit-2026-07-04.md)
  — compliance summary, V1–V9 findings, the "checked and found sound" record, and the
  2026-07-05 Resolution note (per-violation disposition, PRs, tests).

Technical debt (from the same audit — folded into whatever PR next touches each file;
`ApiKey::is_expired()` re-parse was resolved together with V3):

- [ ] [TECH-DEBT] telemetry_schema.hpp carries non-trivial logic (merge_hot_prefixes, sole-held math, JSON emitter, lines 284-431) in a *_schema.hpp; move helpers out (from audit 2026-07-04)
- [ ] [TECH-DEBT] http_controller handle_proxy detects non-streaming via `"stream":false` substring sniff — use the single-parse extraction (from audit 2026-07-04)
- [ ] [TECH-DEBT] `GossipProtocol::next_seq_num` at-capacity eviction sweeps up to MAX_DEDUP_PEERS=10000 entries synchronously on the broadcast path; amortize (Rule #17 marginal) (from audit 2026-07-04)
- [ ] [TECH-DEBT] `TelemetryService::snapshot_and_reset` iterates up to the 65536 max_buckets ceiling with no yield; mirror the emit merge loop's yield or lower the ceiling (from audit 2026-07-04)
- [ ] [TECH-DEBT] `Application::load_persisted_state` replays routes with sequential `co_await learn_route_global` per record (startup-only; O(routes × shards) cold start); batch (from audit 2026-07-04)
- [ ] [TECH-DEBT] application.cpp includes `<fstream>` with no use — stale include invites Rule #12 misuse (from audit 2026-07-04)
- [ ] [TECH-DEBT] reload/init paths capture whole config structs by value into invoke_on_all lambdas (cross-shard free, accepted D4 posture) — consider a foreign_ptr broadcast helper (from audit 2026-07-04)
- [ ] [TECH-DEBT] `setup_signal_handlers` fire-and-forget reload broadcast lacks a gate; route through `_lifecycle_gate` (Rule #18 hygiene) (from audit 2026-07-04)

Section anchor (`#23-holistic-audit-findings-2026-07-04`) is the stable pointer for
future in-source `// BACKLOG §23` cross-references.

---

## 24. Adversarial Audit Findings — Pass A (2026-07-04)

**Status: CLOSED (2026-07-05).** All findings (A1/A2 decoder timestamp UB, S1 EPP
ingress backpressure, S2 decoder reserve) fixed and merged. Edge-case/scale sweep of
the unfuzzed untrusted surfaces (vLLM KV-event msgpack decoder, its ZMQ subscriber,
the build-gated GIE EPP gRPC bridge).

Detail lives in the frozen audit report (findings + per-finding resolution note),
kept out of this backlog so it stays focused on active work:

- [`.dev-context/adversarial-audit-2026-07-04.md`](.dev-context/adversarial-audit-2026-07-04.md)
  — findings A1/A2/S1/S2, the "checked and found sound" record, and the
  2026-07-05 Resolution note (per-finding disposition, PRs, tests).

Durable artifact: `tests/fuzz/kv_event_decoder_fuzz.cpp` — the KV-event decoder's
first fuzz coverage, wired into `fuzz-ci` / `fuzz-run-all` and the CMake
`fuzz_harnesses` target, running on every push.

The section heading and anchor (`#24-adversarial-audit-findings-pass-a-2026-07-04`)
are preserved as the stable pointer for in-source `// BACKLOG §24` cross-references.

---

## 25. Benchmark Tooling P0 — Re-anchor the Truth (2026-07-06)

Source: [`.dev-context/benchmark-tooling-review-2026-07-05.md`](../.dev-context/benchmark-tooling-review-2026-07-05.md),
recommended plan **P0 — Re-anchor the truth (cheap; mostly no GPU time)**. Addresses
findings F1 (headline anchored to deprecated 5-prefix workload), F2 (5-prefix trap live
everywhere except `bench.sh`), and the doc half of F6 (deprecated scripts still shipped).

**Scope note — no Seastar / hot-path surface.** Every step touches Python (locust harness),
Bash (wrapper scripts), or Markdown (docs) only. No C++, no cross-shard `submit_to`, no new
container/timer/gate, no `router_service`/`http_controller`/`request_rewriter` change → the
`claude-locust-sync-map.md` server↔locust contract is **not** affected (we change default
*values*, not the request shape). No Deferred Gate build is required for correctness; the
verification ladder is lint + a dry-run of the affected commands, not `make` (see below).

**Verified pre-conditions (2026-07-06):**
- CI (`benchmark.yml:197`) and `make benchmark` (`Makefile:588`) run the **mock**
  `locustfile.py`, which has **no** `NUM_LARGE_PREFIXES` → changing `locustfile_real.py`'s
  default is **CI-safe** and cannot shift the gated mock p99/throughput baseline. Only
  real-GPU runs are affected.
- Both deprecated scripts already print a `[DEPRECATED]` banner but still **execute**
  (`run-multi-gpu-benchmark.sh:48`, `setup-lambda-benchmark.sh:43`); the latter
  heredoc-generates a repo-root `run-benchmark.sh` (`setup-lambda-benchmark.sh:113-114`)
  that name-collides with `tests/integration/run-benchmark.sh`. Both are referenced in
  `scripts/README.md` and `tests/integration/README.md`.

### Prerequisites
- [x] Read `locustfile_real.py`, `run_benchmark_comparison.py`, `bench.sh`,
  `bench-residency-ab.sh`, the two deprecated scripts, and the guide's section map.
- [x] Confirm the mock-CI decoupling above.
- [ ] Two open decisions to confirm before implementing (see **Decisions** at end).

### Implementation Steps

#### Step 1: Kill the 5-prefix default in the locustfile (single source of truth)
- **Files:** `tests/integration/locustfile_real.py`
- **Description:** `NUM_LARGE_PREFIXES` default `5→50` (line 592); `SHARED_PREFIX_RATIO`
  default `0.7→0.9` (line 634). Add a comment on each mirroring the pigeonhole rationale
  already in `bench.sh:1665-1670` (with 8 backends, 5 prefixes ≤ backend count pins all
  prefixes under pure affinity → manufactured false regression; 50 ≥ backend count is
  representative). This makes the locustfile the authoritative default so every direct
  `locust`/harness invocation stops silently reproducing the deprecated workload.
- **Concerns:** None Seastar. Churn knobs (200/24/20/8/seed 42) are already the intended
  defaults — leave them; they become authoritative once wrappers stop shadowing them (Step 3).
- **Done:** `NUM_LARGE_PREFIXES = int(... "50")`, `SHARED_PREFIX_RATIO = float(... "0.9")`.
- **Status:** [x] Done (2026-07-06)

#### Step 2: Kill the 5-prefix default in the comparison driver
- **Files:** `tests/integration/run_benchmark_comparison.py`
- **Description:** `--num-prefixes` default `5→50` (line 639) + help text; fix the module
  docstring example (line 38, `--num-prefixes 5`) and the reporting fallbacks
  (`config.get('num_prefixes', 5)` line 314). The driver already forwards
  `NUM_LARGE_PREFIXES` (line 702) but does **not** set `SHARED_PREFIX_RATIO` → it now inherits
  the locustfile's 0.9 automatically (desired). Decision: do **not** add a `--prefix-ratio`
  flag here — inheriting keeps the single source of truth (revisit under P1/P2 if a sweep
  needs it).
- **Concerns:** `make benchmark-comparison` uses this driver against real vLLM only — no CI gate.
- **Done:** default 50 everywhere in the file; help/docstring/report consistent.
- **Status:** [x] Done (2026-07-06)

#### Step 3: Make `bench.sh` a pass-through, not a second source of defaults
- **Files:** `scripts/bench.sh`
- **Description:** Today `bench.sh` *always* injects `-e NUM_LARGE_PREFIXES=${…:-50}` and the
  churn/ratio knobs with hardcoded defaults that **duplicate** the locustfile (lines
  1671/1675 main path, 1838/1842 warm-up path; `SHARED_PREFIX_RATIO` at 1609/1716/1851).
  Change to inject `-e VAR=…` **only when the caller explicitly set the var** (`[[ -n "$VAR" ]]`),
  otherwise omit it and let the locustfile default apply. Keep the effective-config banner
  (1441-1446) — relabel its fallback from `50 (bench default)` to `50 (locust default)` and
  keep the pigeonhole warning (1442-1443) working against the resolved value. This removes the
  drift class where the two files' defaults silently diverge.
- **Concerns:** Preserve `>&2` discipline and the `$()`-capture return pattern in the touched
  `run_benchmark()` / warm-up blocks (do not de-duplicate the warm-up block here — that's F6/P2).
  The banner keeps ONE labeled fallback constant with a `# must match locustfile_real.py` comment
  (accepted minor duplication, for auditability).
- **Done:** grep shows no unconditional `-e NUM_LARGE_PREFIXES=`/`-e CHURN_*=`/`-e SHARED_PREFIX_RATIO=`
  with a hardcoded default; banner still prints effective values.
- **Status:** [x] Done (2026-07-06)

#### Step 4: Same pass-through treatment for `bench-residency-ab.sh`
- **Files:** `scripts/bench-residency-ab.sh`
- **Description:** The residency A/B wrapper `export`s churn knobs with hardcoded fallbacks
  (77-81 → 210-214). Make each `export` conditional on the var being set (or on an explicit
  `--churn-*` flag), so the locustfile stays authoritative; keep the run-summary echo
  (417/661) reporting the effective values. (Do **not** touch `setup-lambda-benchmark.sh:229`
  — that script is removed in Step 7.)
- **Concerns:** Keep the byte-identical-universe A/B guarantee (CHURN_SEED must still be pinned
  across the ON/OFF legs — pin it in the script, since seed reproducibility is a correctness
  property of the A/B, not a default to defer to the locustfile).
- **Status:** [x] Done (2026-07-06)

#### Step 5: Extract `benchmark-methodology.md` from the guide
- **Files:** NEW `docs/benchmarks/benchmark-methodology.md`; edit
  `docs/benchmarks/benchmark-guide-8xA100.md`
- **Description:** Move the *how-to* sections **verbatim** out of the 2,536-line guide: Quick
  Start, Warm-up Mode, Benchmark Parameters Reference, Prompt Distribution, Prefix Ratio, Token
  Buckets, Custom Prompt Files, Client Tokenization, Test Scenarios, Validation Checklist,
  Expected Metrics Reference, Live Monitoring, Troubleshooting, Cleanup & Restarts, Exporting
  Results, Recommended Test Sequence (guide lines ~156-475, 764-885, 2061-2536). Fold in the
  `/benchmark` skill gotchas and a pointer to `interpreting-benchmark-numbers.md`. Correct the
  `--prompt-dist` naming (`large-prefix`, document `churn`) while moving — but keep the
  numbers-fixing to Step 7 so this stays a clean move.
- **Concerns:** Pure content move; verify no internal anchor (e.g. `#sse-flush-regression-c70f0c1`)
  is orphaned — retarget cross-links in Step 7.
- **Status:** [x] Done (2026-07-06)

#### Step 6: Archive the lab-notebook into `docs/benchmarks/history/`
- **Files:** NEW `docs/benchmarks/history/` (e.g. `benchmark-history-8xA100.md`); edit
  `docs/benchmarks/benchmark-guide-8xA100.md`
- **Description:** Move **verbatim, append-only** the dated instance tables and closed
  investigations: "Detailed Results by Instance", "Real Benchmark Results" (Instances 1-9),
  "Recommended Next Benchmarks", "Benchmark Validity Status", "Post-Fix Re-Run Plan", "SSE
  Flush Regression (c70f0c1)" (guide lines ~47-155, 886-2060). This is the historical record;
  it stays quotable-with-context but out of the load-bearing docs.
- **Concerns:** Append-only archive — do not edit the moved numbers (their invalidity is the
  point). Preserve heading anchors referenced by investigations in `.dev-context/`.
- **Status:** [x] Done (2026-07-06)

#### Step 7: Author `benchmark-results-current.md` + convert the guide into an index
- **Files:** NEW `docs/benchmarks/benchmark-results-current.md`; edit
  `docs/benchmarks/benchmark-guide-8xA100.md`; update cross-links in
  `docs/benchmarks/kv-cache-prefix-routing-benchmark.md` and any `.dev-context/*` that deep-link
  the guide's moved anchors.
- **Description:**
  - `benchmark-results-current.md`: only numbers valid on **current defaults** (50 prefixes,
    20ms flush, residency 0.2), each stamped commit + manifest. Until the re-baseline campaign
    (P0/P1 items 4-6) runs, the representative-workload headline honestly reads **"TBD."**
  - Convert `benchmark-guide-8xA100.md` into a thin **index/landing page** that links to
    methodology / results-current / history (keeps the well-known filename and inbound links
    alive). Rewrite the **TL;DR** to state plainly that every pre-June headline (-80…-85%) was
    measured on the now-deprecated **5-prefix** workload and is not citable on current defaults;
    remove/relocate the stale May 22 "unresolved" note (the thrashing was closed 2026-05-26 as a
    workload artifact).
  - **Reconcile the 10ms/20ms flush contradiction:** 20ms **shipped**
    (`src/config_schema.hpp:182`, `docker-compose.benchmark-real.yml:171`); mark the "10ms
    confirmed as the correct default" line (guide ~1102) as superseded in the history archive and
    state 20ms as current in results-current/methodology.
- **Concerns:** This is the one judgment-heavy step; keep prose edits surgical and cite commits.
- **Status:** [x] Done (2026-07-06)

#### Step 8: Neutralize the two deprecated scripts
- **Files:** `scripts/run-multi-gpu-benchmark.sh`, `scripts/setup-lambda-benchmark.sh`;
  `scripts/README.md`, `tests/integration/README.md`
- **Description:** Per the **Decisions** below, either delete both or replace their bodies with
  a 3-line stub that prints the `bench.sh` pointer and `exit 1` (kills the silent-fallthrough and
  the `run-benchmark.sh` name-collision either way). Update the two READMEs that reference them.
- **Concerns:** Confirm no Makefile target invokes them (verified: none).
- **Status:** [x] Done (2026-07-06)

### Decisions (resolved 2026-07-06)
1. **Deprecated scripts — delete vs. `exit 1` stub?** → **`exit 1` stub** with a `bench.sh`
   pointer (more discoverable than a missing file; still removes the `run-benchmark.sh`
   name-collision).
2. **Guide file — keep `benchmark-guide-8xA100.md` as an index vs. remove/redirect?** →
   **kept as a thin index** at the same path, so all inbound links stay valid.

**Implemented** across three commits on `claude/benchmark-tooling-p0-ui6dtp`:
code (steps 1–4), doc restructure + script stubs (steps 5–8), and this status update.
Follow-on P0/P1 (re-baseline campaign + statistics/manifest/3-node machinery) remains open.

### Post-Implementation
- [ ] `/review` — Hard Rules compliance (light here: no C++; check doc-sync + naming consistency).
- [ ] `/doc` — sync `scripts/README.md`, `tests/integration/README.md`, the `/benchmark` skill,
  and `.dev-context/claude-locust-sync-map.md`/`README.md` index to the new doc layout.
- [ ] **Verification ladder (no `make` build needed):** `python -m py_compile
  tests/integration/{locustfile_real,run_benchmark_comparison}.py`; `bash -n
  scripts/{bench,bench-residency-ab}.sh` (+ the stubs if used); `bench.sh --help`/a
  `--dry-run`-equivalent grep to confirm the banner prints effective 50/0.9 with knobs unset;
  markdown link-check across `docs/benchmarks/` for orphaned anchors. See `/validate`.
- [x] **Item 4/6 — standard matrix + variance rule** (ran 2026-07-13 on 8×A100, commit
  `817a1b5`): median-of-3 across the 4 configs. Headline is **load-dependent** — 8B/20u −13.3%,
  13B/30u −9.1% (both reliable wins), 13B/20u no reliable effect, 13B/10u **+29% (reliable
  regression)** — monotonic in cluster throughput. Cache hit +3× everywhere, decoupled from P99.
  Written up in `docs/benchmarks/benchmark-results-current.md`.
- [x] **Re-baseline on fixed tooling (2026-10-01, 8×A100-40GB, `bench-runner.sh --suite rebaseline`,
  12/12 runs, 7h11m):** 8B/20u **−17.0% P99, 3/3 repeats agree** (KV hit 72%→94%): the one July
  row that reproduces, stronger. All three 13B rows measured an eviction regime (11,648 KV
  tokens/backend vs a ~250k-token hot set; KV hits 4–6% RR, 14–26% prefix; 216–277 preemptions/
  backend/45 min): 30u no reliable effect (was −9.1%), **20u +11.0% consistent regression** (was
  +3.8%), 10u no reliable effect (was +29%). July's "monotonic in throughput" reading does not
  survive. Written up in `benchmark-results-current.md`; July moved to its superseded section.
  **Next:** `--suite fitted` (13B with a KV-fitting set, 10u + 20u ×3) decides whether the 20u
  regression is a memory-pressure artefact; then `--suite epsilon` on a fitting set.
- [ ] **Item 5 — threshold leg** (shipped `2.0/2` vs raised `3.0/4`) NOT yet run; the 30–47%
  load-aware fallback rates seen across the matrix make it the highest-value remaining GPU run.
  Runbook `benchmark-rebaseline-campaign.md` §2; run files under `docs/benchmarks/rebaseline/`.
  **2026-09-30 audit:** factor/floor are inert under the shipped `bounded_load` strategy, so the
  leg as written (and D2) measured nothing; `bench.sh` now refuses it without `--hash-strategy
  jump`. The live replacement is **Leg V1, `bench-runner.sh --suite epsilon`** (bounded-load
  epsilon 0.5 vs 0.25, ×3). Prerequisite: re-run the July matrix with `--suite rebaseline`
  (default, ×3) — the July runs carried the routing DB across arms and used unseeded,
  per-arm-different prefixes, so the −13%/−9%/+29% headline is unconfirmed until then.
- [x] **Load-gating Leg V0 — `cross_shard_load_sync` A/B at 13B/10u** (ran 2026-09-28, 8×A100):
  **closed, superseded.** The 10-minute run was inconclusive (sync off +9.7% P99, sync on +3.4%)
  on tooling the 2026-09-30 accuracy audit later found defective (shared routing DB restored into
  each prefix arm, route-consistency proxy reported as cache hits, bucketed Locust P99). The
  pre-registered powered rerun was never run: one start on 2026-09-30 was stopped before any
  result was used, and the 2026-10-02 strategic assessment re-scoped it as measuring eviction
  noise. The October fitted-set legs answered the question as a bundle, and
  `cross_shard_load_sync=true` shipped on 2026-10-05 with the scraped GPU/KV weights at 0 and
  ε 1.0. Record: `.dev-context/prefix-routing-load-gating-proposal.md` (Closing note 2026-10-10).

### P1 progress (follow-on branches)
- [x] **Item 7 — `--repeat` + aggregation** (branch `claude/benchmark-p1-repeat-aggregate`,
  2026-07-06): `results_parser.py aggregate` computes median/IQR across repeat runs with a
  pre-registered verdict (INSUFFICIENT DATA / NO RELIABLE EFFECT when the IQR spans zero /
  signed IMPROVEMENT-REGRESSION by the median) plus an affinity-thrash hot-spot flag;
  `bench-runner.sh --repeat N` runs each config N× and aggregates per config. 12 pure-Python
  unit tests. This is the prerequisite for a trustworthy re-baseline (items 4-6) — run it
  **before** the GPU campaign so results carry variance stats, not a hand-picked best run.
- [x] **Item 8 — run manifests** (branch `claude/benchmark-p1-manifest`, 2026-07-06):
  `bench.sh` writes `manifest.json` (commit, argv, effective routing config, workload knobs,
  hardware, vLLM version) into every report + warm-up dir; `results_parser.py compare`/
  `aggregate` load it and print a loud `WORKLOAD MISMATCH` warning (advisory, non-blocking)
  when the workload knobs differ across the runs being combined. 11 pure-Python unit tests.
- [x] **Item 9 — 3-node scrape + distribution/Gini/diversion counters** (branch
  `claude/benchmark-p1-scrape-3node`, 2026-07-06): `bench.sh` scrapes every ranvier node to
  `prometheus_metrics_node{N}.txt` (no more `break`-after-first — the F5 single-node undercount
  is fixed) plus a concatenated file for back-compat; `results_parser.py parse_prometheus_report`
  sums across nodes and promotes the per-backend distribution, its Gini, both diversion counters,
  and `nodes_scraped` to first-class fields (surfaced in `compare`). 10 pure-Python unit tests.
- [x] **Item 10 — A/B fairness** (branch `claude/benchmark-p1-ab-fairness`, 2026-07-06):
  `bench.sh --order rr-first|prefix-first` picks the A/B arm order; the warm-up is now a
  `run_warmup(mode)` function run **per-arm after each mode restart** (both arms identically
  primed); the vLLM-cache-carry-over caveat (Ranvier-only restart) is logged and written into
  the compare report header. `bench-runner.sh` **alternates the order across `--repeat`** runs
  (rr-first/prefix-first) for `--compare` configs that don't pin `--order`, cancelling order
  bias for free. Verified via `bash -n`, `--order` validation, stubbed arm-order/report-mapping
  logic test, and dry-run alternation (incl. pinned-order preserved, non-compare untouched).

**P1 "statistical + capture machinery" (items 7–10) is complete.** The benchmark tooling now
does repeats + median/IQR verdicts, self-describing manifests with mismatch guards, full-cluster
telemetry with Gini, and fair A/B ordering — the prerequisites for a trustworthy re-baseline.
**Next: the P0/P1 50-prefix re-baseline campaign (items 4–6), which needs 8×A100 GPU time** and
produces the first citable headline under the representative workload (fills the current TBD in
`benchmark-results-current.md`). A **turnkey runbook** — copy-paste commands, committed run
files, pre-registered decision rules, GPU budget, and validity gates — is ready at
[`docs/benchmarks/benchmark-rebaseline-campaign.md`](docs/benchmarks/benchmark-rebaseline-campaign.md)
with run files under `docs/benchmarks/rebaseline/`. Nothing blocks it but the GPU box.

---

## 26. Kimi (Moonshot) Model Support (2026-07-18)

Added the `kimi` chat-template format and the tokenizer tooling needed to route
Kimi K2 (and, once public, K3) with correct prefix-cache alignment.

**Done:**
- `ChatTemplateFormat::kimi` — per-role tokens (`<|im_user|>`/`<|im_assistant|>`/
  `<|im_system|>`) + `<|im_middle|>`/`<|im_end|>`, generation prompt, no BOS.
  Verified byte-exact against Moonshot's `chat_template.jinja`.
- Default-system injection for system-less conversations (in `RequestRewriter`),
  including the trailing newline the reference template leaves — a bug the parity
  harness caught before it shipped as a real cache-misalignment.
- Convert→validate tokenizer pipeline under `tests/tokenizer_parity/`:
  `convert_kimi_tokenizer.py` (tiktoken→fast) + `kimi_tokenizer_parity.py`
  (authoritative vs Ranvier-path IDs). Verified 5/5 parity on Kimi-K2-Instruct.
- Gated FFI parity test `kimi_tokenizer_parity_test.cpp`
  (`-DRANVIER_BUILD_KIMI_PARITY_TEST=ON`, skips without the artifacts).

**Deploy contract (Kimi on Ranvier):**
1. `chat_template_format: kimi`.
2. Kimi ships **no** fast `tokenizer.json` — a converted one is mandatory
   (`convert_kimi_tokenizer.py`), and must pass the parity harness.
3. Pin **the same** `tokenizer.json` on Ranvier (`tokenizer_path`) *and* the
   serving backend, or the two sides tokenize differently and cache never aligns.

**Open:**
- D — spike on a live K3-on-vLLM fleet: confirm KV events flow and prefix caching
  actually hits under Kimi Delta Attention (hybrid linear attention). Needs GPU.
  Runbook ready: [`docs/benchmarks/kimi-k3-prefix-caching-spike.md`](docs/benchmarks/kimi-k3-prefix-caching-spike.md)
  (pre-registered decision rules, K2 control, 3 gated questions).
- A — benchmark the TTFT / cache-hit win for a Kimi workload. Needs GPU.
- Re-run the convert→validate pipeline against **K3** when weights/tokenizer ship
  (K2 is today's proxy; confirm the template tokens/default prompt didn't shift).
- Optionally wire the gated parity test into a CI runner that has the artifacts.

**Known limitations (documented in code):**
- Multimodal `content` arrays (K3 vision) are dropped from routing/tokenization
  (`request_rewriter.hpp`) — image requests route on their text turns only.
- Tool-result `## Return of {id}` framing is not reproduced.

---

## 27. Strategic Assessment (2026-10-02)

Full write-up: [`docs/audits/strategic-assessment-2026-10-02.md`](docs/audits/strategic-assessment-2026-10-02.md).
Scorecard: Architecture **B**, Reliability **B−**, Progress-to-goal **C+**. Trigger: the 2026-10-01
re-baseline (§25) — one configuration demonstrates the goal with a real cache metric (8B/20u:
KV hit 72→94%, P99 −17% ×3); every 13B row sat in an eviction regime (11,648 KV tokens/backend
vs a ~250k-token hot set) where both arms were cache-cold and routing could not help.

- [ ] **[STRATEGIC] Least-loaded diversion (fitted-suite finding, 2026-10-02).** `bounded_load_select`
  (`router_service.cpp`) diverts an over-cap anchor to the FIRST under-cap consistent-hash probe;
  it never pulls toward the coldest backend and only falls back to least-loaded when every backend
  is over cap. All six fitted-suite prefix arms left one backend 35–45% below the mean (Gini
  0.06–0.15 vs ≤0.055 under round-robin) with 30% of requests already diverted; at 20 users that
  stranded eighth of the fleet is a consistent +10% P99 regression despite 3× the KV hit rate and
  ~9% more completions. Fix: choose the least-loaded under-cap candidate when diverting (or P2C
  among under-cap probes), and consider a pull rule for backends far below average. Acceptance
  test: `--suite fitted` 13B 20u turns to a consistent improvement. Cheaper and better supported
  than the KV-aware item below; do it first.
  **Implemented and acceptance-tested 2026-10-02: FAILED.** Branch `claude/sleepy-lamport-wxly0b`
  (`f47c998`) diverts an over-cap primary to the least-loaded live candidate and ranks load ahead of
  `probe_rank` in the scorer. Same-box fitted suite, 13B 20u, three repeats each: old rule +11.7,
  +11.0, +3.9; new rule +10.5, +24.1, +17.5 (P99 TTFT vs round-robin). The new rule tightened the
  prefix-arm spread (Gini 0.049–0.075 vs 0.075–0.105) without moving the tail, so stranded
  capacity is a symptom, not the mechanism. Root finding: with 24 shards and cross-shard sync off,
  "load" is ~entirely the 5 s-stale scraped vLLM score (×10) plus KV headroom (×5), identical on
  every shard of a node; ~88% of shard-0 load diverts carried a GPU score. Diverts fire at ~30% on
  scraped KV pressure, and least-loaded herds them onto one backend per node per scrape. Details:
  `docs/benchmarks/benchmark-results-current.md` (acceptance section). The code change is held on
  the branch; the tooling beside it (stale-image refusal, `--build-image`, manifest `server_image`,
  compose load-signal knobs) should merge regardless.
  **Leg A (no-divert control, 2026-10-02/03): +8.2, +12.3, +11.3.** Pure affinity
  (`--no-load-aware --cache-residency-threshold 0.0`, 0 diverts, 97% route consistency) regresses
  P99 by the same amount as either divert policy. The cause is hash placement itself: 16 uniform
  prefixes over 8 backends by hash left b7 with 4 prefixes (23% of requests) and b5 with 0 (0.6%),
  Gini 0.30 in all three repeats; the busiest backend's queue sets P99 while P50 keeps −28%.
  **Implemented (2026-10-03, same branch): `routing.miss_placement: least_loaded`** — a new prefix
  is placed on the live candidate holding the fewest learned-route tokens
  (`RadixTree::route_tokens_by_backend`, new), then fewest routes, then lowest capacity-adjusted
  load, then probe order; default `hash` unchanged. First acceptance rep (count-weighted build,
  20u): +6.6% P99, Gini 0.076 — the stress mix's ~70 short one-off routes outvoted the 16 long
  prefixes in a count tally, hence the token weighting. Rep 2 (count-weighted): +25.1%, Gini 0.104,
  route consistency 36.7% (default ~48%) and KV hits 28.7% (default 36–44%): because placement is
  a local decision and routes were learned only at first byte (~1 TTFT later), shards/nodes placed
  the same new prefix on different backends and each kept its LOCAL route. Fix: learn a placed miss
  at dispatch too (window → one 20 ms batch flush + gossip). **v2 run (token-weighted + eager
  learn, 2026-10-03): +11.4, +12.5, +3.9; consistency 37.9/40.8/41.5%, KV 29.8/31.0/37.6%, Gini
  0.048/0.074/0.050 — split persists, and `router_remote_routes_trust_refused_total` = 860/781/800 per arm on shard 0
  (≈0 under hash placement) confirms it is cross-node: each node keeps its own LOCAL placement
  under T7 and refuses the others' forever. Third fix (branch): under `least_loaded`, a conflicting
  gossiped route is settled by lowest backend id on every node (`insert_if_trusted(...,
  converge_local_conflicts)`, counter `router_remote_routes_converged_total`); PUSH and the hash
  default untouched. Tell on the next run: refusals ≈ 0, converged in the tens, consistency ≥ ~48%,
  KV ≈ 40%. **v3 run (+ convergence, main `48471f4`, 2026-10-03): +8.1, +10.1, +3.4; consistency
  56.5/59.1/58.2%, KV 47.7/42.4/46.7% (best of the campaign, above the hash default) but Gini
  0.113/0.106/0.090 (worst), busiest backend 16–18.5% of requests vs quietest 8.4–8.9%, hot
  backend moving between reps. Counters: converged 0/0/0, refused 219/222/247 — the rule never
  fired. Cause: `apply_local_batch_to_tree` used plain latest-wins `insert`, so a placed miss landing
  at the 20 ms flush moved the prefix back off a peer's lower-id route and the peer refused the
  announcement forever. Fourth fix (branch): LOCAL learns go through the same lowest-id rule at
  flush, losers dropped before fan-out/gossip (`router_local_routes_converged_total`); new gauge
  `backend_resident_route_tokens` to separate uneven placement from a popular prefix. Tell for v4:
  refusals ≈ 0, local-converged in the tens, token gauge even within one prefix, consistency ≥ 57%.
  10u on v3: −13.2% P99 / −29.1% P50 / KV 66% (rep 1) — the regime where the queue is short.
  **v4 (+ local-flush convergence, 2026-10-05): +20.9, +13.1 (rep 3 lost to a vLLM start
  failure); refusals 0/0/0, local-converged ~25 per node — split gone; consistency 57% (ceiling,
  the rest is 25–28% diverts + first-seen). Token gauge: routes are 128-token keys (partial
  tokenization never reaches the system-message boundary), so the token tally equals the count
  tally, was balanced within one route-unit, and traffic still ran 1.5–1.8× busiest/quietest.
  A placement weight derived from the route table cannot balance this workload. Placement line
  closed; convergence fixes stay. Remaining levers: route weight carried over gossip (estimated
  prompt tokens or hits), replication, or the live-queue divert policy (combo leg).**
  **Combo leg (2026-10-05, split-free placement + `RANVIER_CROSS_SHARD_LOAD_SYNC=true`, GPU-score
  and headroom weights 0, ε 1.0): −60.4 / −57.5 / −55.2% P99, P50 −28..−29%, KV 69–73%, diverts
  23–27%, +10% req/s, 3/3 across arm orders — the 13B 20u row's acceptance. Request Gini stayed
  0.09–0.12: the tail was queue depth, not request count, and a divert policy that sees the queue
  live and acts only at 2× the mean removes it without giving back affinity (consistency 50–53%).
  Next: isolation leg (hash placement, same signal and ε) to decide whether the shipping change is
  two defaults or three; then 8B 20u / 13B 10u / 13B 30u under the new defaults.**
  **Confirmation rows (one rep each, same settings): 13B 10u −34.5% (KV 82%), 8B 20u −22.6%
  (was −17%), 13B 30u −16.4% excl. timeouts (both arms 1.4–1.6% incompletes, eviction regime).
  Nothing regressed. **Standard 50-prefix matrix at three repeats on the 2.2.0 image (2026-10-06,
  fresh instance): 8B 20u −26.7 (−26.7/−17.7/−27.1), 13B 30u −14.1 (−14.1/−17.9/−13.1, timeouts
  both arms), 13B 20u −21.0 (−18.4/−27.9/−21.0; was +11.0), 13B 10u −38.8 (−38.8/−46.8/−36.8; was
  no reliable effect); 12/12 repeats improved; diverts 15–26% (were 30–49%). Open: prefix arm
  times out 0.1–0.4 pt more at 30u only; arm order inherits a warm vLLM cache on 8B (prefix-first
  rep ~9 pt weaker) — reset the cache between arms.** **Fitted suite ×3 on 2.2.0 (10-06/07): 10u
  −28.6, 20u −56.6 (reproduces the combo), new 30u/30m row −43.1/−42.0/−34.1 with ZERO incompletes
  both arms and +15% rps → the 30u timeout excess is the eviction regime, not the cap; ε sweep
  closed.** **Baseline suite vs `least_loaded` mode (10-08, fitted set ×3): 20u P99 −14.6/−13.8/−20.8
  (3/3), 30u P99 −6.5/+6.6/+11.3 (MIXED); P50 −27…−29% and rps +6…+9% at both loads, KV 3–4×.
  Least-loaded alone is −50%/−41% P99 vs round-robin with Gini < 0.01: most of the tail win over
  round-robin is load balancing; affinity owns P50, KV and throughput. Prefix's Gini 0.08–0.11 is
  its own tail at 30u → ε sweep REOPENED on fair grounds: 30u fitted vs least_loaded at ε 0.5 / 0.25
  next session.** **Saturation suite (10-09, KV reset 8/8 every arm): 30u fitted vs least_loaded at
  ε 0.5 → −7.3/+6.0/+1.3 (MIXED, KV 42–44%, diverts 24%); ε 0.25 → +11.1/+4.8/+25.4 (CONSISTENT
  REGRESSION, KV 32–37%, diverts 30%). Tightening the cap diverts more, flattens, gives back KV and
  moves the tail the wrong way; ε CLOSED, 1.0 stays. 50-prefix 20u vs least_loaded ×3 clean:
  +22.9/+24.9/+21.7 P99 (the 10-08 carry-over rep's parity was the cache), P50 −9…−16%, KV 3–5×,
  fewer timeouts, rps flat → in the eviction regime prefix loses the tail to a load balancer. Next
  routing change is a divert that keeps the hit (holder-aware divert, below), not a knob.**
  **10-10: that divert has no signal to read yet. `holders_of` counts Ranvier nodes (telemetry
  sink, off), the route table holds one home per prefix, and the native KV-event subscriber has
  never run on GPUs (`router_native_*` = 0 in every archived dump) because the benchmark
  registers backends via `POST /admin/backends`, which could not opt them in. Added:
  `kv_events_port` on that endpoint, `bench.sh --kv-events`, `bench-runner.sh --suite kvevents`
  (fitted 20u + 50-prefix 20u vs least_loaded, ×3) and `--suite kvreset` (8B 20u with the reset
  acked). Next session runs those; the pre-registered reading is in the runner's --help and the
  results doc's resume checklist item 7.** **First contact same day: kv_ops=0 — vLLM connect()s
  unless the endpoint has `*`, the replay request needed the empty delimiter frame, and block
  hashes are bytes (sha256) not ints on 0.15.1. All three fixed; suite restarts on a rebuilt image.**
  **Second contact (published image): stream live, and the fitted 20u row went from −12.5% P99
  vs least_loaded (stream off) to +84.8% with it on; KV 68→27%, Gini 0.14, 87k routes
  materialized, 3.4% verified downgrades. Verified lookups beyond the 2,048-token index were
  "absent" by construction → fixed (depth gate + counter). Materialization at ≤128 tokens is
  the other suspect → `--suite kvablate` separates them.** **Ablation 10-11: neither (materialize
  off +163%, depth 4096 +77%, both +188%). The driver is the downgrade itself: verified-cold → miss placement
  → re-learn = a home migration per evicted block (~110/arm). Fixed: verified-cold goes to another
  verified holder (hit) or stays home to re-prefill; never re-placed. Rerun kvevents on that image.**
  **Rerun 10-13 (image a298ad6): storm gone (0 evictions). Clean-start reps: fitted 20u −10.3%
  (control −12.5%), 50-prefix 20u +2.1% with Gini 0.056 (stream off: +23%, the best this row has
  read). Second-arm reps regress 12–73 pts with 3.4× materialized routes from the replayed
  first-arm history → materialize-off ablation ×3 next (results doc item 9). 8B 20u with the
  reset acked: −21.3% median (was −26.7% carry-over); README updated.** **kvmat same day:
  materialization off → −13.2 / −10.1 / −12.7 (control −12.5) with the replay still applied;
  `materialize_routes` defaults to off. Row 17 neutral, closed. Next: row 18 ×3 materialization
  off (results doc item 10).** **Row 18 on 10-14 (image ee8283a, materialization off ×3): +23.1 /
  +14.7 / +18.9 against +22.9 / +24.9 / +21.7 stream-off, same P50 / KV / timeouts / throughput;
  the 10-13 +2.1 rep did not reproduce and is withdrawn. `holder_redirects` 0 on every arm: with
  one home per prefix the verified-cold path has nowhere to send a hit, so the stream changes what
  the router knows and no routing decision. Neutral on both rows, opt-in, closed as a signal
  question. The eviction regime is the replication half of the holder-aware divert item below.**
  **Correction 2026-10-16 (§29): every native-stream reading above was taken with Ranvier routing
  on GPT-2 ids of the untemplated text and vLLM storing CodeLlama ids of the templated prompt, so
  no stream entry ever matched a routing key. `verified_hits` were the home's own learned-route
  entry in the shared index; `verified_cold_honored` and the 10-10/11 "verified evictions" were
  hashes with no learned entry at the request's (estimated) boundary depth; `holder_redirects` 0
  was structural. The 10-11 storm diagnosis (a downgrade per absent entry → re-placement →
  re-learn) still explains the damage and its fix, but "evicted" was never true. Materialized
  PUSH routes (keyed on vLLM ids) could not capture Ranvier lookups either; their 10-13
  second-arm effect more plausibly came through `route_tokens_by_backend`, which least-loaded
  miss placement balances on. The P99 / KV / Gini numbers are real; "the stream is neutral" is
  unmeasured, not established.**
  **Aligned 2026-10-17/18 (§29 Step 7): the stream is not neutral. Row 17 −18.1% (3/3) with the
  stream against −6.4% with aligned keys and the stream off (×1); row 18 −1.7% (no reliable
  effect) against +13.5%. `holder_redirects` 100–221 per arm. Row 18's gain is load spread, not
  KV (31% either way). With replication 2 (§28): row 17 −23.1% (3/3), row 18 −6.4% (MIXED).
  The eviction regime is still open: a hotness gate (§28 Step 9) or KV-aware dispatch.**
  **10-11 static check of that policy (branch `claude/festive-thompson-ta0tgj`): freshness proved
  only that the subscription was alive, since heartbeats restore it within 5 s of a RESET over the
  purged index and a node starting against warm vLLMs backfills only the replay buffer; absence
  then read as "evicted" for warm prefixes and the redirect moved their homes. Fixed: absence is
  trusted only on a stream complete since publisher sequence 0 or an AllBlocksCleared (new
  COMPLETE op; RESET revokes), otherwise the gossip gate decides
  (`router_native_absence_untrusted_total`); a redirect target needs its own fresh stream.
  Benchmark unaffected (caches reset while Ranvier is down; each arm's backfill replays the
  clear). Add to the kvevents reading: `stream_resets` 0 and `absence_untrusted` 0 on both arms;
  nonzero means that arm ran partly on gossip.**
  Shipping (branch): `cross_shard_load_sync` true, `gpu_load_weight` 0,
  `capacity_headroom_weight` 0, `bounded_load_epsilon` 1.0 as defaults; `miss_placement` stays
  `hash` until the isolation leg (hash placement + same signal, 20u ×3) says whether placement
  contributes.** **Isolation leg: −48.4 / −51.8 / −53.5 (median −51.8) with hash placement:
  the divert policy is ~50 of the 57 points; placement adds the rest via fewer diverts (KV 69–73%
  vs 49–55%, consistency 50–53% vs 39–45%, diverts 23–27% vs 30–33%, ranges non-overlapping).
  `miss_placement: least_loaded` ships as the fifth default. 13B 20u row: closed. Next: the
  rebaseline suite unflagged ×3 under the shipping defaults, and a fitted 30u row.** Rep 3 (count-weighted): +13.3%, consistency 37.1%, KV 30.1%, Gini
  0.080 — the count-weighted build is a consistent regression (+6.6, +25.1, +13.3) with worse
  affinity than the default in all three. Leg B (in-flight signal, default placement): +14.2, −1.0
  (rep 2 lost to a silent compose failure, since fixed) — a real-time signal helps diversion at
  the cost of affinity; ε 0.25 is uncalibrated at ~1 in-flight per backend per node.
  **Resume (next GPU session):** rebuild from the branch tip (`d8bdde4` token weighting +
  `5769f4e` eager learn), re-run `--suite placement`; read route consistency (≥ ~48%) and KV hits
  (≈ 40%) first, then Gini (≈ 0.03), then P99 (acceptance: negative ×3 at 20u, P50 ≈ −25%). If
  balance/affinity recover but P99 does not: combo (placement + in-flight knobs +
  `--bounded-load-epsilon 1.0`) and paced control (`--pacing 4.3`). Archive run dirs before
  terminating the instance — the 2026-10-02/03 raw runs were lost that way; numbers live in
  `docs/benchmarks/benchmark-results-current.md`. Known limit: balances prefix tokens, not
  popularity — hot-prefix replication is the follow-on.
- [ ] **[STRATEGIC] Holder-aware divert (saturation-suite finding, 2026-10-09).** `bounded_load_select`
  diverts an over-cap hit to the least-loaded live candidate, where it arrives as a miss. At
  saturation that is the whole problem: on the fitted 30u row vs `least_loaded`, every tightening
  of the cap (ε 1.0 → 0.5 → 0.25) diverted more (→ 24% → 30%), gave back KV (44–54% → 42–44% →
  32–37%) and made P99 worse (MIXED → MIXED → +11.1/+4.8/+25.4), with the prefix arm's
  route-consistent P99 above least-loaded's at every ε; on the 50-prefix 20u row prefix is
  +22.9/+24.9/+21.7% P99 against least-loaded (Gini 0.09–0.17, large-bucket hit P99 3.7–4.4 s
  above least-loaded's miss P99 3.1–3.6 s) while keeping P50 −9…−16% and KV 3–5×. The hits queue
  behind each other on the few backends that hold the prefix. Fix: when the anchor is over cap,
  offer the request to another backend that *holds the same prefix* (the residency gossip already
  carries verified holders per hot prefix, §20.1 P3 `verified_holders`) and only then to the
  least-loaded stranger; and replicate a hot prefix that has a single holder instead of diverting
  its overflow (placement balances prefix count, not popularity). Acceptance: `--suite saturation`
  row 16 (50-prefix 20u vs least_loaded, now +23%) and `--suite baseline` row 13 (fitted 30u, now
  MIXED) turn to improvements without KV or route consistency falling below today's. Record:
  "Saturation suite" in `docs/benchmarks/benchmark-results-current.md`. _Measured 2026-10-14:_
  the native stream's verified-cold path is the first half of this (a cold hit goes to another
  verified holder when one exists) and it fired 0 times in 376 cold hits on row 18, because the
  workload has one holder per prefix; row 18 read +23.1 / +14.7 / +18.9 with exact residency.
  The second half, replicating a hot single-holder prefix, is therefore the whole remaining item:
  the divert target has to be created before any divert policy can use it. Record: "Row 18 with
  materialization off" in the results doc. **Plan: §28 below.** _Corrected 2026-10-16:_ the
  0-in-376 could not have been anything else, since the stream never matched a routing key (§29);
  whether row 18 has one holder per prefix is unmeasured.
- [ ] **[LOW] KV-event subscriber: a duplicate live frame after a connect-backfill resets the
  backend.** The SUB socket connects before the backfill, so a batch published during the replay
  window arrives twice; the live loop treats any sequence below the expected one as a publisher
  restart and resets the ledger and index. Not seen in benchmarks (vLLM is idle when Ranvier
  subscribes), but a node restart against a busy fleet would reset every backend once, and since
  the 10-11 trust fix that leaves absence untrusted until the next clear. Fix: drop frames with
  `seq < next_seq` while they fall inside the range just replayed; keep the reset for a real
  rewind (`seq` far below, or 0). `src/kv_event_subscriber.cpp` live loop.
- [ ] **[STRATEGIC] KV-aware dispatch.** Extend the backend load signal with the already-scraped
  `gpu_cache_usage_percent` (`health_service.cpp:425`, `vllm_metrics.hpp:21`) and add a
  `kv_pressure` candidate field + weight to `route_scorer.hpp`, so dispatch diverts off an anchor
  whose KV is near full as it does off one over its in-flight allowance. The fitted suite showed
  the 13B/20u regression is stranded capacity, not preemption, so this is the second step: it
  protects the eviction regime (default-set 13B rows) rather than fixing the 20u regression.
- [ ] **[STRATEGIC] Runtime regime detection.** Compute hot-set tokens (ART working set) against
  per-backend KV capacity (vLLM reports it) and expose an operator-facing advisory: "fleet in
  eviction regime — affinity degraded". The bench banner already computes the ratio offline.
- [ ] **[STRATEGIC] Delete `JUMP`/`MODULAR` hash strategies and `load_imbalance_factor/floor`.**
  Unreachable under the shipped `bounded_load` default; produced the inert threshold leg (§25
  item 5, D2); `bench.sh` now refuses them. Remove config, compose, docs and the refusal check.
- [ ] **[STRATEGIC] Fuzz target on the dispatch path** (`router_service.cpp` request → route).
  The two load-bearing files (`router_service.cpp` 5,985 lines, `http_controller.cpp` 4,346)
  are the only unfuzzed hot-path code and the place the KV term lands.
- [ ] **[STRATEGIC] Four-arm benchmark design**: direct-to-vLLM, random, least-loaded without
  affinity, prefix. Needs a least-loaded mode and a no-proxy arm in `bench.sh`. Then a capacity
  sweep (working set ÷ KV at fixed load) and a multi-turn workload. Supersedes the throughput
  "crossover" framing.
- [ ] **[STRATEGIC] Re-scope GPU legs.** The "powered V0 rerun" (~9 GPU-h) and the epsilon leg
  as written run 13B on the default 50-prefix set and would measure eviction noise; run them, if
  at all, on the fitted set. The epsilon leg also sweeps the wrong direction: the fitted result
  says looser ε strands more capacity, so sweep tighter (0.1), after the diversion fix.
- [ ] **[STRATEGIC] Freeze sideways growth** until the core claim is settled: no new Intelligence
  Layer (§15), telemetry-export (§21) or model-template work; GIE EPP maintained, not expanded.
- [ ] **[STRATEGIC] Benchmark code to data-plane standard.** Add `tests/integration/test_prom_scrape.py`,
  `test_results_*.py` to CI; keep `bench-preflight.sh` in the runbook; a headline without a
  manifest and a KV hit rate is not a result.
- [ ] **[STRATEGIC] Reframe the public claim** in README/docs once `fitted` lands: "prefix routing
  cuts P99 when the fleet's KV cache can hold its share of the hot set, and Ranvier tells you
  which regime you are in."

## 28. Hot-Prefix Replication by Diversion (2026-10-14)

> **Correction 2026-10-16 (§29):** the premise below, that diverts created replicas which then
> evaporated (`holder_redirects` 0 in 376 verified-cold decisions), was never measured. On every
> GPU benchmark so far Ranvier routed on GPT-2 token ids of the plain message text, while vLLM
> stored CodeLlama ids of the chat-templated prompt. So no native-stream entry could ever land on a
> key the router reads, and a replica could not have been seen even if it survived. Steps 1–7
> stand as built. Step 8 measured designation only; see its status.
>
> **Aligned 2026-10-18:** with §29 in the image, the premise is measurable and partly true:
> on row 18 replicas are minted 2.5–4.5 times per read, so most are evicted before reuse. See
> Step 8's status.

Plan for the remaining half of the §27 holder-aware divert item. Written after row 18 of the
native KV-event suite read +23.1 / +14.7 / +18.9% P99 against least-loaded with exact residency
(`docs/benchmarks/benchmark-results-current.md`, "Row 18 with materialization off"). Steps are
atomic and ordered; each has a done criterion. No implementation code here: `/implement` per step.

### Why this and not a knob

**What row 18 measured.** With the stream on, 25% of the prefix arm's requests were load diverts
(`load_aware_fallbacks_total` 806–831 of ~3,250), every one of them an over-cap ART hit sent to
the least-loaded *stranger* by the BOUNDED_LOAD spillover (`route_scorer.hpp` dispatch tie order:
clean placement winner, cost pressure, load, probe rank, id). Each stranger prefilled the prefix,
so vLLM stored its blocks and `BlockStored` upserted `(hash, stranger)` into `prefix_hash_index`:
**the diverts were already creating replicas.** Yet `holder_redirects` was 0 in 376 verified-cold
decisions, so by the time the home had evicted a prefix no other backend verifiably held it. The
replicas evaporated: the overflow of one prefix was sprayed over seven strangers, each saw it once
or twice, and in a fleet whose cache cannot hold the set a block touched once is the first block
LRU drops. The next over-cap hit paid a fresh prefill somewhere else. A quarter of the traffic was
spent building replicas that nothing ever read.

**The mechanism.** Make the divert *holder-aware and sticky*, so one prefix's overflow goes to one
replica, which both uses it and keeps it warm:

1. **Verified-holder dispatch.** When the anchor forfeits its allowance, an under-allowance
   candidate that the native index shows holding the request's prefix (fresh stream, within
   `kv_native_indexed_depth`) outranks every stranger. A verified holder is a hit, not a miss; the
   divert stops costing a prefill once a replica exists.
2. **Deterministic replica designation.** When the anchor forfeits and no verified holder is under
   allowance, the spillover target is the first *probe-order* under-allowance eligible candidate
   (`jump_consistent_hash(prefix_hash + k, n)`, k ascending, skipping the anchor) instead of the
   coldest. Same hash, same sorted live set (`get_live_backends()` sorts by id), so every shard on
   every node sends this prefix's overflow to the same backend without any shared state; the
   stream then confirms it as a holder and rule 1 takes over. This is NOT the pre-2026-10-02
   "first-under-cap" rule that stranded the coldest backend: that rule chose the target for every
   divert of every prefix; this one chooses only where a prefix's *first* replica is born, and only
   while no replica exists.
3. **Holder cap.** `routing.replication.max_holders` (anchor included). Below the cap, overflow
   with every holder over allowance may designate a new replica (rule 2). At the cap, the dispatch
   set is narrowed to the verified holders and the scorer picks the least-loaded one, over
   allowance or not: at saturation a queued hit on a warm backend beat a cold prefill on a cold
   one on every ε of the saturation suite (§27 running record, 2026-10-09), so the cap turns the
   divert off for a hot prefix once its replicas exist instead of minting a third.

Learning never moves: dispatch diverts leave `original_selected` (the placement winner) at the
home, and `http_controller.cpp` learns from `original_selected` (eager learn at the route decision
and the first-byte learn via `ctx->learn_target_backend`), so a replica is a dispatch target, not
a second home. The home migrates only through the existing verified-cold path (home evicted,
another fresh holder takes the route), which with replicas present will finally have a target.

**What this needs and what it risks.** It needs the native stream (`kv_events.enabled`): without
verified holders rule 1 has nothing to read and rule 3 nothing to count, and rule 2 alone is a
consistency change that cannot be confirmed. This is the first routing decision the stream
changes, which is also the first thing that would justify defaulting it on. The risk is the
hypothesis itself: a replica is a second copy of a 2,000–4,000-token prefix in a fleet whose
cache already cannot hold one copy of the set. Replication trades KV capacity for queueing; it
can lose that trade, and the pre-registered reading below says what losing looks like. Expect the
KV hit rate to move, in either direction, and read it before P99.

### Decisions taken here (change them before Step 1 if you disagree)

- **No hotness gate in v1.** Designation applies to any over-cap hit with no verified holder. On
  the benchmark workloads every prefix is hot; a gate (the routing path already touches a
  Space-Saving `StreamSummary` when telemetry tracking is on, `router_service.cpp` ~3541) is
  Step 9 and runs only if row 17 regresses, since the fitted row is where spraying vs. designating
  would show.
- **Default `max_holders = 0` (off)** until measured, the same discipline as the stream and
  materialization. Flipping the default is Step 8's outcome, not a step.
- **At the cap, stay on the least-loaded holder** rather than mint a third replica.
- **Scorer gets a tie key, not a weight.** `prefix_weight` defaults to 0.0, so affinity is inert
  and stickiness lives in the dispatch tie order; a verified holder must win in that order, not
  through a weight an operator has to tune. A `holder_rank` tie key (verified holder, then
  designated replica, then everyone else) slots in after the clean-placement-winner preference and
  before cost pressure and load. Placement score and placement tie order are untouched, so a
  holder never becomes the placement winner and never gets learned as the home.

### Prerequisites

- [x] Branch restarted from `main` after PR 674 (done 2026-10-14; `claude/sleepy-lamport-wxly0b`).
- [x] `ctx->learn_target_backend` is assigned from `learn_target` (= `original_selected`,
      `http_controller.cpp` ~2244) and re-pointed only on connect failover to the backend that
      actually served (~829), never to a load-divert target. A replica is therefore a dispatch
      target and never a learned home (verified 2026-10-14, static read).

### Implementation Steps

#### Step 1: `holder_rank` dispatch tie key in the scorer
- **Files:** `src/route_scorer.hpp`, `tests/unit/route_scorer_test.cpp`
- **Description:** Add `uint8_t holder_rank = 2` to `ScoreCandidate` (0 = verified holder,
  1 = designated replica, 2 = none; the anchor keeps 2 and is governed by the clean-placement
  key as today). In `score_and_select`'s dispatch tie chain insert `lower holder_rank wins`
  immediately after the `placement_clean` preference and before `cost_pressure`. Update the tie
  order comments at the top of the function and on `probe_rank`. Placement argmax unchanged.
- **Tests:** anchor over allowance with one holder (rank 0) and colder strangers → holder wins;
  anchor under allowance (clean) → anchor wins over a rank-0 holder; rank 1 beats rank 2 at equal
  load, loses to rank 0 at higher load; holder_rank never changes `decision.placement`;
  `load_diverted` still set when dispatch leaves the placement.
- **Concerns:** None Seastar-related (pure header). Keep `ScoreCandidate` trivially copyable.
- **Status:** [x] Done (2026-10-15)

#### Step 2: `routing.replication.max_holders` config
- **Files:** `src/config_schema.hpp` (RoutingConfig), `src/config_loader.cpp` (env
  `RANVIER_REPLICATION_MAX_HOLDERS`, YAML `routing.replication.max_holders`, validation
  0 ≤ v ≤ 64, startup log line), `src/router_service.cpp` (both config-apply sites, the blocks
  that copy `cfg.miss_placement` ~697 and ~754, so hot reload carries it), `tests/unit/config_test.cpp`
- **Description:** `uint32_t replication_max_holders = 0;` with a measured-rationale comment in the
  style of `bounded_load_epsilon` and `materialize_routes`. 0 = off (rules 1–3 inert, byte-for-byte
  today's dispatch). 1 = holder-aware dispatch only (rule 1; never designate; the anchor is the one
  holder). ≥ 2 = full mechanism.
- **Tests:** env + YAML parse, env wins over YAML, 65 rejected with the message, default 0.
- **Concerns:** Hard Rule #10 (validating parse via `get_env_as`). Hot-reloadable like the other
  routing knobs (shard-local config copy, Rule #1).
- **Status:** [x] Done (2026-10-15)

#### Step 3: Verified-holder dispatch (rule 1)
- **Depends on:** Steps 1, 2
- **Files:** `src/router_service.cpp` (the BOUNDED_LOAD spillover block ~3788, which already
  hashes `prefix_hash` when the anchor forfeits; `ShardLocalState` helper; stats + metric
  registration in the `make_counter` block ~2099–2310), `src/router_service.hpp`
  (`NativeKvStatsSnapshot` or a sibling snapshot for the new stats), `tests/unit/router_service_test.cpp`
- **Description:** Factor the verified-cold holder loop (~3318–3352: live, role-eligible,
  `native_residency_fresh(cand)`, index contains `(hash, cand)`) into one shard-local helper
  `verified_holders_of(hash, live_backends, exclude)` returning ids into a caller-provided
  bounded buffer, and use it from both the verified-cold path and the spillover block. In the
  spillover block, when `replication_max_holders ≥ 1` and `prefix_len ≤ kv_native_indexed_depth`,
  mark each under-allowance verified holder `holder_rank = 0`. New stat/metric
  `router_replica_dispatches_total` (dispatch landed on a rank-0 holder that is not the anchor);
  log line at debug. Nothing else changes: with no holder the existing least-loaded spillover runs.
- **Tests:** anchor over cap, backend 2 a fresh verified holder of the hash at higher load than
  stranger 3 → dispatch 2, `cache_hit` true, `original_selected` 1, counter 1; same with backend 2
  not fresh → dispatch 3 (today's behaviour), counter 0; `max_holders = 0` → dispatch 3; depth
  beyond `kv_native_indexed_depth` → dispatch 3 and `native_verified_depth_skips` unchanged
  (the hit path's own skip counter must not double count); existing holder-redirect tests
  (`NativeVerifiedColdRedirectsToVerifiedHolder` and kin) still pass against the shared helper.
- **Concerns:** Rule #1 lock-free (all reads shard-local); Rule #4/#17 loops bounded by the live
  set (≤ 64) and the per-hash holder set (bounded by `MAX_ENTRIES_PER_BACKEND` × backends in the
  index). No cross-shard call: `prefix_hash_index` is per-shard and already fed by the subscriber.
  Hash computed once per forfeiting hit, the cost the spillover block already pays.
- **Status:** [x] Done (2026-10-15)

#### Step 4: Deterministic replica designation and the holder cap (rules 2 and 3)
- **Depends on:** Step 3
- **Files:** `src/router_service.cpp` (same spillover block), `tests/unit/router_service_test.cpp`
- **Description:** In the spillover block, with `replication_max_holders ≥ 2`: count holders =
  anchor + verified holders (any load). If no verified holder is under allowance and
  holders < cap, walk `jump_consistent_hash(prefix_hash + k, n)` for k = 0..n−1 over
  `dispatch_ids` and give the first under-allowance, role-eligible, non-anchor, non-holder
  candidate `holder_rank = 1` (`router_replica_designations_total`); if the probe sequence
  reaches none, fall through to least-loaded (today). If holders ≥ cap and every holder is over
  allowance, rebuild `scored` from the holders only (anchor included) so `score_and_select` picks
  the least-loaded holder (`router_replica_holders_saturated_total`); `load_diverted` stays true
  when dispatch leaves the anchor. Debug log names the rule that fired.
- **Tests:** designation is the probe-order candidate, not the coldest stranger, and identical
  across two fixtures with the same live set and hash (cluster consistency); the designated
  candidate changes when the probe-first one is over allowance; at the cap with every holder over
  allowance dispatch is the least-loaded holder and no stranger; cap 1 never designates;
  `original_selected` is the home in every case.
- **Concerns:** Rule #17: the probe walk is ≤ n ≤ 64 iterations. No new container: designation is
  stateless by construction (that is the point; a shard-local "replica hint" map was rejected
  because three nodes × N shards would designate N×3 different replicas). Verify `dispatch_ids`
  preserves `live_backends`' sorted order so the probe index is cluster-consistent.
- **As built:** the probe walk reuses the spillover's existing `probe_rank` fill (lowest
  rank among the eligible candidates = first in probe order), and the designated candidate must
  have a fresh native stream of its own, or it could never be confirmed or counted toward the
  cap (and designation would fire with the stream stale). Cap 1 marks holders only, never
  narrows. A backend the n probes never reach carries no probe rank and cannot be designated.
- **Status:** [x] Done (2026-10-15)

#### Step 5: Verified-cold path hands the home to the least-loaded replica
- **Depends on:** Step 3
- **Files:** `src/router_service.cpp` (~3318–3352), `tests/unit/router_service_test.cpp`
- **Description:** Already the behaviour (least-loaded fresh holder becomes the learned home;
  `native_holder_redirects`). This step is verification only: the shared helper from Step 3 did
  not change the ordering (load, then lower id) and the honored/redirect counters stay pairwise
  disjoint per decision (invariant I-8 in the surrounding comments). Add one test: home evicted,
  two fresh holders at different loads → the lighter one, `original_selected` = it.
- **Status:** [x] Done (2026-10-15)

#### Step 6: Observability and benchmark plumbing
- **Depends on:** Steps 3, 4
- **Files:** `tests/integration/results_parser.py` (`_NATIVE_KEYS`-style key tuple and dataclass
  fields for `replica_dispatches_total`, `replica_designations_total`,
  `replica_holders_saturated_total`; the "native KV events" compare rows; manifest field
  `replication_max_holders`), `scripts/bench.sh` (`--replication N` → `RANVIER_REPLICATION_MAX_HOLDERS`,
  echoed in the config summary, the "Native KV events" header line gains `replication=N`, manifest
  line next to `kv_events_materialize`, and a warning when `--replication` ≥ 1 without
  `--kv-events`), `docker-compose.benchmark-real.yml` (three node blocks: pass
  `RANVIER_REPLICATION_MAX_HOLDERS=${RANVIER_REPLICATION_MAX_HOLDERS:-0}`), `scripts/bench-runner.sh`
  (suite `kvrepl`: rows 17 and 18 with `--kv-events --kv-events-materialize off --replication 2`
  vs `least_loaded`, ×3 alternating order; help text carries the pre-registered reading below),
  `.dev-context/claude-locust-sync-map.md` (Prometheus table: the three counters, parser only;
  the hash pipeline is untouched so `locustfile_real.py` needs no change)
- **Done when:** a compare file from a stream-on run prints the three counters per arm and the
  header shows `replication=2`; `--replication 2` without `--kv-events` warns in the log and the
  header.
- **Status:** [x] Done (2026-10-15)

#### Step 7: Documentation
- **Depends on:** Steps 1–4
- **Files:** `docs/internals/cache-residency-routing.md` (new subsection under "Verified residency":
  replication by diversion, the three rules, the cap, why designation is deterministic, why
  learning never moves), `docs/internals/prefix-affinity-routing.md` (dispatch tie order and the
  env/YAML tables), `CHANGELOG.md` (Added, default off), `BACKLOG.md` (this section's checkboxes)
- **Status:** [x] Done (2026-10-15)

#### Step 8: GPU session and verdict
- **Depends on:** Steps 6, 7 merged and in the GHCR image
- **Command:** `./scripts/bench-runner.sh --suite kvrepl --output-dir benchmark-reports-kvrepl`
  (~2h50m; `--resume 4` for row 18 alone if row 17 must be cut). Archive before terminating.
- **Read first:** `router_replica_designations_total` > 0 on the prefix arm of the first compare,
  else designation never fired and the suite measured Step 3 alone; then
  `router_replica_dispatches_total` > 0, else the stream never confirmed a replica (replicas
  evaporated faster than overflow reached them) and the mechanism is untested, not refuted.
- **Pre-registered reading, row 18 (50-prefix 13B 20u vs least-loaded, +23.1/+14.7/+18.9 today):**
  - CONSISTENT IMPROVEMENT (3/3 negative) with KV hit ≥ 23%: the finding. Flip `max_holders` to 2
    by default **only** if row 17 also holds; README carries it.
  - MIXED with `replica_dispatches` ≫ 0 and KV ≥ 23–30%: the mechanism works and capacity does
    not; next is the cap (try 3) or KV-aware dispatch (§27), not more replication logic.
  - CONSISTENT REGRESSION with `replica_dispatches` ≈ 0 and designations ≫ 0: replicas do not
    survive long enough to be read; replication by diversion is refuted on this fleet and the
    next idea needs a pinned replica (an engine-side keep, out of Ranvier's hands today).
  - CONSISTENT REGRESSION with `replica_dispatches` ≫ 0 and KV below 23%: replicas evicted the
    rest of the set; replication costs more cache than it saves in this regime. Stop here; the
    honest README line is the §27 "which regime you are in" claim.
- **Row 17 (fitted 20u, control −12.5%):** must not regress (3/3 within a point of the control).
  If it regresses while row 18 improves, Step 9.
- **Status:** [x] Ran 2026-10-16 (image `8b118dd`, ×3 alternating order, KV reset 8/8 every arm).
  **INCONCLUSIVE: no replica could be read; default stays `max_holders = 0`.**

  | Row | P99 vs least_loaded (3 reps) | KV hit | Before (stream on, no replication) |
  |---|---|---|---|
  | 17, fitted 20u | −12.5 / −20.0 / −15.1% | 70.3 / 69.9 / 68.7% | −13.2 / −10.1 / −12.7% (control −12.5%) |
  | 18, 50-prefix 20u | +1.0 / −2.5 / +10.9% (MIXED) | 24.5 / 30.9 / 29.5% | +23.1 / +14.7 / +18.9% |

  - Read-first check failed in an informative way: `replica_designations` 143–174 per prefix arm,
    but `replica_dispatches`, `replica_holders_saturated` and `holder_redirects` were 0 on all six.
    `saturated = 0` excludes the pre-registered "replicas evaporate" reading: at cap 2 a
    confirmed replica counts toward the cap even over allowance, so it would have fired. The cause
    is §29: the stream's keys and the router's keys never meet, so no second holder is visible.
    None of the four pre-registered outcomes applies (each assumes replicas were read).
  - What it did measure is **designation alone**: each prefix's overflow goes to one fixed
    probe-order backend instead of the coldest. Row 17 holds (Step 9 not triggered). Row 18's
    median moved +18.9 → +1.0% with KV unchanged in the old 23–32% band, but MIXED, against
    reps from another day (2026-10-14), with 1.5–1.9% timeouts in both arms (P99 excludes them)
    and Gini up to 0.14–0.18 (from 0.10–0.11). A lead, not a result.
  - Next: §29 first, then rerun `--suite kvrepl` with aligned tokens (read first:
    `holder_redirects` or `replica_dispatches` > 0). A designation-only arm (designation on,
    holder dispatch off) would separate the two rules; it needs a knob, since `max_holders >= 2`
    enables both together.
- **Status, aligned rerun:** [x] Ran 2026-10-18 (image `e46cb25`, `--chat-template llama2`, CodeLlama
  tokenizer from the HF cache, ×3 alternating order, KV reset 8/8 every arm).
  **Row 17 holds and improves; row 18 MIXED. Default stays `max_holders = 0` (owner decision open).**

  | Row | P99 vs least_loaded (3 reps) | Runner verdict | KV hit | Same row, replication off (2026-10-17) |
  |---|---|---|---|---|
  | 17, fitted 20u | −23.1 / −24.2 / −21.9% | CONSISTENT IMPROVEMENT, −23.1% | 80.4–82.2% | −18.1 / −21.8 / −17.3%, KV 70–74% |
  | 18, 50-prefix 20u | +2.9 / −6.4 / −11.8% | MIXED, −6.4% | 26.2–33.4% | −1.7 / −13.4 / +4.0%, KV 29–37% |

  - Read-first passed: designations 47–61 (row 17) and 133–162 (row 18) per prefix arm,
    dispatches 79–109 and 33–52, holders saturated 31–35 and 16–20.
  - Row 17: every rep beats its order-matched replication-off rep by 2.4–5.0 points; replicas are
    read more often than minted. Step 9 is not triggered.
  - Row 18: the pre-registered "MIXED with `replica_dispatches` ≫ 0 and KV ≥ 23–30%" outcome
    (mechanism works, capacity does not). Prefix-arm P99 ~8% lower in absolute terms; KV no better;
    2.5–4.5 designations per dispatch. The prescribed next step was "the cap (try 3) or KV-aware
    dispatch"; with most second copies unread, a third holder is the weaker candidate, and a
    hotness gate on designation (Step 9's mechanism, triggered by row 18 instead of row 17) the
    stronger one.
  - Archive: `docs/benchmarks/results/2026-10-18-kvrepl-aligned/`.

#### Step 9 (conditional): Hotness gate
- **Only if** Step 8 shows row 17 regressing with replication on. (It did not, 2026-10-18; the
  same mechanism is now the leading candidate for row 18's unread replicas: designate only
  prefixes seen again within the window. Owner decision.)
- **Files:** `src/router_service.cpp` (a routing-owned `StreamSummary` touched where the hot-prefix
  telemetry touch already sits ~3541, decayed in `ttl_cleanup_on_shard` rather than by a new timer),
  `src/config_schema.hpp` (`routing.replication.min_hits_per_window`), tests, docs
- **Concerns:** Rule #4 (StreamSummary is fixed-capacity, 128 by default); Rule #5 avoided by
  reusing the TTL sweep instead of a timer; shard-local only.
- **Status:** [ ] Pending

### Dependencies

```
1 (scorer) ─┐
2 (config) ─┴─> 3 (holder dispatch) ─> 4 (designation + cap) ─> 6 (plumbing) ─> 8 (GPU) ─> 9?
                        └─> 5 (verified-cold check)      └─> 7 (docs) ──┘
```

Steps 1 and 2 are independent and can land in one PR; 3–5 in a second; 6–7 in a third so the
image the GPU session pulls carries everything.

### Post-Implementation
- [x] `/review` (Hard Rules) on Steps 3–4: the spillover block is the hottest path that changes (2026-10-15, clean).
- [x] `/doc` after Step 7: unit tests listed above, docs, this section's boxes (2026-10-15).
- [x] Deferred gates (developer's Docker): `make test-unit` after Steps 1–5 (passed 2026-10-15);
      `make lint` before each push (2026-10-15, clang-tidy in the sanitize image on
      router_service.cpp and config_loader.cpp with -D__GCC_DESTRUCTIVE_SIZE=64
      -D__GCC_CONSTRUCTIVE_SIZE=64 so Seastar's cacheline.hh parses under clang: no findings
      in the section 28 changes; the two pre-existing ones, a dead store in the startup log's
      strategy_name and reserve() on the moved-from pending_local_routes, are fixed on the same
      branch; `make lint` now carries the defines); `make test-integration-fast` after Step 6 (passed 2026-10-15 on a
      fresh `make docker-build`; the parser and
      compare-file changes have no unit tests; `tests/integration/test_load_aware_routing.py`
      covers the divert counters' names).

---

## 29. Token Alignment for the Native KV-Event Stream (2026-10-16)

Scoping only: decisions in "Open decisions" below come first, then `/implement` per step.

### The finding

The native KV-event stream (§20.1 P0.1, `kv_events`) only helps if a key vLLM publishes is a key
the router looks up: `prefix_hash_index` is keyed by `hash_prefix(tokens, depth, 16)`, the router
hashes **its own** token ids of the request, and the ledger (`src/kv_event_ledger.hpp`) hashes
**vLLM's** stored token ids at every block boundary. On every GPU benchmark to date those two
token sequences differed from the second token, for two independent reasons:

1. **Tokenizer.** `assets.tokenizer_path` defaults to `assets/gpt2.json` (`config_schema.hpp`),
   the only tokenizer in the image, and nothing (compose, `bench.sh`, the image) sets
   `RANVIER_TOKENIZER_PATH`. Ranvier routes on GPT-2 ids; vLLM stores CodeLlama SentencePiece ids.
2. **Chat template.** `chat_template_format` defaults to `none` (plain content joined with
   `\n`), while vLLM's `/v1/chat/completions` applies the model's template. CodeLlama-Instruct
   uses the Llama-2 template, which Ranvier has no format for (`llama3`, `chatml`, `mistral`,
   `kimi` only). vLLM `/tokenize` on the bench box, 2026-10-16:
   - messages `[system: "You are a helpful assistant.", user: "hi"]` →
     `[1, 518, 25580, 29962, 3532, 14816, 29903, 6778, 13, 3492, 526, 263]`
     (`<s> [INST] <<SYS>>\n You are a`)
   - prompt `"You are a helpful assistant.\nhi"` → `[1, 887, 526, 263, ...]`. Even the first word
     differs (3492 vs 887: SentencePiece marks a word after a newline differently), so no offset
     aligns the two.

Either mismatch alone makes every stream-side hash disjoint from every routing hash.

**What that invalidates.** Every reading of the stream: `verified_hits` were the home's own
learned-route entry (route learning writes the same index, and entries of fresh-stream
backends survive the TTL rebuild); `verified_cold_honored` and the 10-10/11 "verified
evictions" were request hashes with no learned entry at the (estimated, per-request) boundary
depth; `holder_redirects` and `replica_dispatches` 0 were structural; materialized PUSH routes
(keyed on vLLM ids) could never match a lookup. §27's "the stream is neutral on rows 17/18" and
§28's "replicas evaporated" are unmeasured. Corrected in place in §27 and §28.

**What it does not.** Prefix affinity itself (ART, consistent hashing, learning, gossip): those
keys only need to be self-consistent, and GPT-2 ids are. The headline benchmark numbers, vLLM's
KV hit rates, and every P99 as measured stand. Stream-off rows (the 8B / Llama-3.1 rows) are
untouched. Cost so far: the native index holds entries nothing reads (bounded at
`MAX_ENTRIES_PER_BACKEND` = 65,536 per backend per shard).

### Options considered

- **A. Client tokenization (no code, benchmark only).** `bench.sh --client-tokenize`: Locust
  sends `prompt_token_ids` to `/v1/completions`, vLLM stores exactly those ids, Ranvier routes on
  them (`RANVIER_ACCEPT_CLIENT_TOKENS=1` is the compose default). Aligned by construction, but
  only for this benchmark; the locust image has no `assets/`, so its tokenizer falls back to
  `from_pretrained(VLLM_MODEL)`, which needs Hugging Face access to the gated meta-llama repo, and
  tokenization moves outside the TTFT timer (both arms). The fastest valid rerun of `kvrepl`.
- **B. Server-side alignment (this plan).** The model's own tokenizer, a `llama2` template, an
  exact system boundary for it, and a self-check that makes any future mismatch loud. Needed for
  any real deployment that turns `kv_events` on; A cannot help there.

### Decisions taken here (change them before Step 1 if you disagree)

- **A self-check, not only a config fix.** This went unnoticed through every stream-on GPU session since
  2026-10-10 because nothing compared the two key spaces. The router must say when stream keys never meet routing
  keys (Step 1), so a mis-set tokenizer or template is a logged warning on the first run, not a
  campaign later.
- **Warn, not refuse, at startup.** A mismatch degrades the stream to inert, it does not misroute,
  so refusing to start would trade availability for a feature that is off by default. (Open
  decision 1 if you want refusal under `kv_events.enabled`.)
- **Exact boundary for `llama2` from system-prefix tokenization** (`http_controller.cpp`
  Strategy 4), skipping the character-ratio estimate (Strategy 2), which can overshoot into user
  text and put the routing hash on a per-request key.

### Implementation Steps

#### Step 1: Key-space self-check
- **Files:** `src/router_service.{hpp,cpp}` (ShardLocalState, `apply_native_kv_ops_local`, the
  hit-path verified block, TTL sweep, metrics block), `src/application.cpp` (startup warning),
  `tests/unit/router_service_test.cpp`, `tests/integration/results_parser.py`
- **Description:** keep a fixed ring of the last 64 distinct routing hashes per shard (the hashes
  the miss path, the hit path and the spillover already compute, recorded only with the stream on
  and within the indexed depth); membership is a 64-entry linear scan, so no second container.
  On each native UPSERT, count
  `router_native_routing_key_matches_total` when its hash is in the ring. On the existing TTL
  sweep (no new timer), warn once per process when `native_upserts` exceeds a floor (say 10,000)
  and matches are still 0: "native KV events never matched a routing key: tokenizer or chat
  template differs from the backend's". At startup, warn when `kv_events.enabled` and either
  `chat_template_format == none` or `tokenizer_path` is the bundled `assets/gpt2.json`. Parser:
  add the counter to the native row and a "keys never matched" warning line.
- **Tests:** UPSERT of a recently routed hash counts; of an unrelated hash does not; ring evicts
  the oldest at 64; the warning fires once and only past the floor.
- **Concerns:** Rule #4 (ring and set capped at 64 by construction), Rule #1 (shard-local), no
  timer (Rule #5 avoided), Rule #17 n/a (O(1) per op).

- **Status:** [x] Done (2026-10-16): ring of 64 with a linear scan; counter, TTL-sweep warning, startup warning, parser row.

#### Step 2: `llama2` chat-template format
- **Files:** `src/chat_template.hpp`, `tests/unit/chat_template_test.cpp`,
  `src/config_loader.cpp` (accepted values; message), docs tables
- **Description:** `ChatTemplateFormat::llama2` reproducing the CodeLlama-Instruct / Llama-2-chat
  `tokenizer_config.json` template: the first system message's content is folded into the first
  user turn as `<<SYS>>\n{system}\n<</SYS>>\n\n{user}`; each user turn renders
  `<s>[INST] {content.strip()} [/INST]`; each assistant turn ` {content.strip()} </s>`; no
  generation prompt (implicit after `[/INST]`); no system → `<s>[INST] {user} [/INST]`. Contents
  are stripped as the template does. Check the rendering against the model's own
  `tokenizer_config.json` `chat_template` before coding, not this summary. `format_single_message` (multi-depth) is approximate for the
  same reason as `mistral`; `message_start_marker` is empty (`[INST]` is several tokens).
- **Tests:** string-level renderings for system+user, user-only, multi-turn and whitespace-padded
  content, against the Jinja template's output.
- **Concerns:** none Seastar-related (pure header). Copy the template source and revision into the
  code comment, as the other formats do.

- **Status:** [x] Done (2026-10-16): `llama2`, `llama-2`, `codellama`. String tests run in the sandbox (60/60 chat-template tests).

#### Step 3: Exact system boundary for `llama2`
- **Files:** `src/http_controller.cpp` (boundary strategies), `src/request_rewriter.hpp`
  (`system_prefix_end` for the folded system block), `src/boundary_detector.hpp` if a helper
  moves, `tests/unit/boundary_detector_test.cpp`
- **Description:** for `llama2` skip Strategy 2 and use Strategy 4: tokenize the rendered
  system-prefix substring `<s>[INST] <<SYS>>\n{system}\n<</SYS>>\n\n`. This is exact only if no
  token straddles the end of that substring; the Llama tokenizer encodes `\n` as the byte token 13,
  so it should hold, and Step 4's parity fixture proves it per case.
- **Tests:** boundary equals the system-prefix token count for a fixture; ratio strategy not
  consulted for `llama2`; other formats unchanged.
- **Concerns:** Strategy 4 relies on the tokenization cache for the system prefix (see its
  comment); fitted prefixes are 2,000–4,000 tokens, so check `tokenization_cache_max_text`
  covers them or every request pays the FFI call.

- **Status:** [x] Done (2026-10-16): `ChatTemplate::boundary_from_system_prefix`; Strategy 2 skipped for `llama2`.

#### Step 4: Tokenizer parity, gated, mirroring the Kimi test
- **Files:** `tests/tokenizer_parity/llama2_tokenizer_parity.py` (emits a fixture from vLLM
  `/tokenize` with messages, or from `transformers.apply_chat_template`),
  `tests/unit/llama2_tokenizer_parity_test.cpp` (opt-in build flag like
  `RANVIER_BUILD_KIMI_PARITY_TEST`, skips unless `RANVIER_LLAMA2_TOKENIZER_JSON` and
  `RANVIER_LLAMA2_PARITY_FIXTURE` are set), `tests/tokenizer_parity/README.md`
- **Description:** assert that `ChatTemplate(llama2)` + `tokenizers::Tokenizer::FromBlobJSON(...)`
  + `Encode` (Ranvier's exact FFI path) reproduces vLLM's ids for each fixture conversation,
  including the `<s>` → id 1 mapping and the `▁[` after BOS, and that the Strategy 4 prefix
  tokens are a prefix of the full encoding. The tokenizer is not vendored (Llama 2 licence);
  the fixture is small JSON and can be.
- **Concerns:** if `Encode` adds special tokens on its own, BOS doubles; the fixture catches it.

- **Status:** [x] Done and **passing** (2026-10-16): 7/7 cases. Ranvier's path (`llama2` rendering,
  Strategy 4 system prefix, tokenizers-cpp on CodeLlama's `tokenizer.json`) reproduces the reference
  ids. The fixture came from transformers 4.x (`codellama/CodeLlama-13b-Instruct-hf`), gated by a
  known-answer check against the vLLM 0.15.1 `/tokenize` output from the bench box. transformers 5.x
  was rejected by that check: it drops the word-start marker after `<s>` (29961 where vLLM has 518).
  The fixture is committed as `tests/tokenizer_parity/llama2_reference_tokens.json`.

#### Step 5: Benchmark plumbing for an aligned run
- **Files:** `scripts/bench.sh` (`--tokenizer PATH` → `RANVIER_TOKENIZER_PATH`, mounted read-only
  into the three nodes; `--chat-template FMT` → `RANVIER_CHAT_TEMPLATE_FORMAT`, which compose
  already forwards to Locust too; manifest fields `tokenizer_path`, `chat_template_format` in the
  routing block; a warning when `--kv-events` runs with the bundled tokenizer or `none`),
  `docker-compose.benchmark-real.yml` (mount + env on all three nodes),
  `scripts/bench-runner.sh` (kvevents / kvrepl rows pass both flags), `.dev-context/claude-locust-sync-map.md`
- **Description:** default the tokenizer to the model's own `tokenizer.json` from the host's
  Hugging Face cache (`~/.cache/huggingface/hub/models--<org>--<name>/snapshots/*/tokenizer.json`,
  present wherever vLLM has loaded the model) when `--kv-events` is set.
- **Done when:** a stream-on compare header names the tokenizer and template, and the Step 1
  counter is > 0 on the prefix arm.
- **Status:** [x] Code done (2026-10-16): `bench.sh --chat-template` / `--tokenizer` (HF-cache default
  under `--kv-events`, resolved symlink bind-mounted as `/app/tokenizer/tokenizer.json`), manifest
  `tokenizer_path`, header and log warning when unaligned; compose mount + env on all three nodes;
  kvevents / kvrepl rows pass `--chat-template llama2`; `locustfile_real.py` renders `llama2` for the
  client-tokenize path. The counter half of "done when" is Step 7's smoke.

#### Step 6: Documentation and corrected records
- **Files:** `docs/internals/cache-residency-routing.md` (Verified residency: the alignment
  requirement up front, replacing the interim caveat), `docs/internals/prefix-affinity-routing.md`
  (template table), `docs/benchmarks/benchmark-results-current.md` (annotate the kvevents /
  kvablate / kvrepl rows as unaligned), `scripts/bench-runner.sh` `--help` (same), `CHANGELOG.md`
- **Description:** state plainly which earlier conclusions were unaligned and therefore open.
- **Status:** [x] Done (2026-10-16): alignment requirement and self-checks up front in
  `cache-residency-routing.md` (replacing the interim caveat); template table and tokenizer
  requirement in `prefix-affinity-routing.md`; results doc banner, per-item notes, archive rows
  marked unaligned, kvrepl run recorded as Still-open item 11 and the aligned rerun as item 12;
  runner `--help` for kvevents / kvablate / kvrepl; CHANGELOG.

#### Step 7: GPU session
- **Depends on:** Steps 1–6 in the GHCR image
- **Smoke first:** one `--kv-events --replication 2 --tokenizer <codellama> --chat-template llama2`
  rep of row 18. Read first: `native_routing_key_matches` > 0, then `verified_hits` and
  `holder_redirects` or `replica_dispatches` > 0. If matches stay 0, stop: parity is still wrong.
- **Then:** `--suite kvevents` (rows 17/18, replication off) to re-ask whether exact residency
  changes anything, and `--suite kvrepl` ×3 to run §28 Step 8 as pre-registered. Materialization
  (`--suite kvablate`) is worth one rep again, since its earlier effect could not have been
  through matched keys.
- **Status:** [x] Done 2026-10-17/18 (image `e46cb25`). `routing_key_matches` 730–3,791 on every
  stream-on prefix arm, 0 on every least-loaded arm; `holder_redirects` 100–221. `--suite kvevents`
  ×3: row 17 −18.1% (CONSISTENT IMPROVEMENT), row 18 −1.7% (NO RELIABLE EFFECT). Aligned
  stream-off control ×1 (not pre-registered; added to separate the stream from the new keys):
  row 17 −6.4%, row 18 +13.5%. `--suite kvrepl` ×3: see §28 Step 8. Archives
  `docs/benchmarks/results/2026-10-17-kvevents-aligned/`, `2026-10-18-aligned-control/`,
  `2026-10-18-kvrepl-aligned/`. kvablate not rerun.

### Open decisions

Decided 2026-10-16 (owner): **warn** on a detected mismatch (do not refuse); format **`llama2`**
with **`codellama`** accepted as an alias; benchmark tokenizer **mounted from the HF cache**
(Step 5 default). Steps 1–4 approved for implementation. Still open:

4. ~~Rerun scope after alignment.~~ kvevents + kvrepl + an aligned stream-off control ran
   2026-10-17/18. Still unrun aligned: kvablate (one rep) and the §27 row-16 saturation question.
5. A designation-only knob for §28 (designation without holder dispatch), to isolate what moved
   row 18 on 2026-10-16? (Less pressing now that holder dispatch is visible and measured.)
6. Defaults after the aligned runs: `routing.replication.max_holders` (the pre-registered rule
   keeps 0; 2 helped the fitted row), and whether to recommend `kv_events` with a matching
   template and tokenizer (it stays opt-in until decided).
7. Row 18's next mechanism: a hotness gate on replica designation (§28 Step 9) or KV-aware
   dispatch (§27).

### Dependencies

```
1 (self-check) ──────────────────────────────┐
2 (llama2 template) ─> 3 (exact boundary) ─> 4 (parity) ─> 5 (bench plumbing) ─> 7 (GPU)
                                              └─> 6 (docs) ──────────────┘
```
Steps 1–4 can land in one PR (code + unit tests); 5–6 in a second, so the image the GPU session
pulls carries both.

---

## 30. Backend Alignment Probe for the Native KV-Event Stream (2026-10-18)

Scoping only: decisions in "Open decisions" below come first, then `/implement` per step.

### The problem

§29 made alignment *possible* (the `llama2` template, the model's tokenizer, the exact boundary)
and *visible after the fact* (`router_native_routing_key_matches_total`, a once-only warning at
10,000 UPSERTs with no match, a startup warning on template `none` or the bundled `gpt2.json`).
None of that *checks* alignment. The startup warning is a heuristic over two config values: a
real tokenizer with the wrong template, or the right template with a sibling model's tokenizer,
passes it silently. The counter needs traffic with repeated prefixes, someone who knows to read
it, and a backend whose stream has published 10,000 UPSERTs. Every stream-on GPU run from
2026-10-10 to 2026-10-16 measured an inert stream, and nothing in the logs said so.

A misaligned stream is not neutral either. Absence on a complete stream is trusted as eviction
(§20.1, 2026-10-11 completeness rule), and an aligned key is never present when the keys are
disjoint, so every ART hit on that backend becomes "verified cold": the home re-prefills
(`verified_cold_honored`) and the probabilistic residency gate that would otherwise apply never
runs. A misaligned backend is therefore *worse* off than one with the stream off.

The fix is to ask the backend. vLLM's `POST /tokenize` takes the same `messages` a chat request
carries and returns the token ids its own chat template and tokenizer produce (it is how the
2026-10-16 mismatch was found by hand, and how `tests/tokenizer_parity/` captures its fixture).
Rendering a fixed probe conversation through Ranvier's own routing path and comparing the two id
sequences answers "will this backend's stream ever match my keys?" in one request, at
registration time, with no traffic.

### What "aligned" has to mean

Routing hashes only the request's prefix: the system-prefix boundary (Strategy 4 for `llama2`),
capped at `prefix_token_length` and at `kv_native_indexed_depth`, aligned down to
`block_alignment`. Ranvier's templates render the conversation, not necessarily vLLM's
generation prompt (`llama3`'s assistant header, for example), so a divergence in the tail can be
harmless. The verdict is therefore keyed on the first divergence index `d` against the probe's
routing prefix `p` (its boundary in tokens, aligned down):

- **aligned**: `d >= p` (every routing-relevant block hashes identically);
- **misaligned**: `d < p`, reported with `d` and the two ids at `d` (decoded when cheap);
- **unsupported**: no `/tokenize` (404/405, non-vLLM engine); says nothing about alignment;
- **failed**: timeout, connect error, unparsable body; retried with backoff, never a verdict.

The probe conversation must give a boundary of several blocks (a system message of ~150 tokens:
the exact length matters less than crossing several 16-token boundaries) and include the
characters that broke alignment before: a newline after the first word, leading/trailing
whitespace, a code fence, non-ASCII. `tests/tokenizer_parity/llama2_tokenizer_parity.py`
`CASES` are the model.

### Options considered

- **A. Config heuristics only (today).** Free, catches the two commonest mistakes, misses the
  rest. Kept as the first line.
- **B. Startup refusal.** Backends register and leave at runtime (K8s, admin API); there is
  nothing to probe at startup, and refusing to start over one backend is the wrong blast radius.
- **C. Per-backend probe at stream start, with a verdict that changes behaviour.** Probe each
  backend when its stream first becomes fresh and again after a publisher restart (the COMPLETE
  op `mark_native_complete` handles, which a model swap also produces). Recommended.
- **D. Continuous sampling** (re-tokenize a sample of live requests through `/tokenize`). Exact,
  but it doubles tokenization load on the backend and puts request content on a second path. The
  §29 counter already gives a cheap live signal. Not worth it.

### Decisions taken here (change them before Step 1 if you disagree)

- The probe runs on **shard 0** inside **HealthService's loop** (no new timer, Rule #5; its gate
  already guards in-flight checks), for backends whose native stream is fresh, at most one probe
  per backend per cycle, bounded concurrency like the health checks.
- It reuses HealthService's raw HTTP/1.1 pattern (`scrape_vllm_metrics`): `seastar::connect` to
  the resolved `socket_address` (no DNS, Rule #12), one deadline over connect + write + read,
  response capped (Rule #4; ~200 ids is a few KB, cap at 64 KB).
- Ranvier's side goes through the **same code as routing**: the request body is built from the
  probe messages, rendered by `RequestRewriter::extract_text_with_boundary_info` with the
  configured `ChatTemplate`, and tokenized with `TokenizerService::encode_threaded_async`
  (Rule #17: no 5-13 ms encode on the reactor). A probe that re-implements rendering would test
  itself.
- The probe logic (build body, parse `/tokenize`, compare, classify) is a header with pure
  functions, so the verdict rules are unit-tested without Seastar I/O; HealthService only gets a
  callback, as the load-score delegation already does (keeps it out of test binaries' link set).
- Verdict state is a bounded per-backend map on shard 0 (`MAX_TRACKED_BACKENDS` = 256, Rule #4);
  the behavioural bit (below) is broadcast to every shard, because `native_absence_trusted` is
  read per shard.

### Implementation Steps

#### Step 1: Probe core (pure functions + tests)
- **Files:** `src/alignment_probe.hpp` (new), `tests/unit/alignment_probe_test.cpp` (new),
  `CMakeLists.txt`
- **Description:** the fixed probe conversation; `build_tokenize_body(messages)` →
  `{"messages": [...], "add_generation_prompt": true}`; `parse_tokenize_response(body)` →
  `std::optional<std::vector<int32_t>>` (vLLM `{"tokens": [...], "count": N, ...}`; bounded
  length, rejects non-integers); `classify(ranvier_ids, backend_ids, routing_prefix_tokens,
  block_alignment)` → `{verdict, first_divergence, ranvier_id, backend_id}`; the routing-prefix
  computation from `TextWithBoundaryInfo` and the config caps.
- **Tests:** equal sequences; divergence before / at / after the prefix; block-alignment edge
  (divergence inside the last partial block is harmless); empty / truncated / non-JSON bodies;
  oversize arrays; the 2026-10-16 case reconstructed (GPT-2 ids vs `[1, 518, 25580, ...]` →
  misaligned at 0).
- **Concerns:** none runtime; rapidjson only.
- **Status:** [x] Done (2026-10-23): `src/alignment_probe.hpp`, 25 tests in
  `tests/unit/alignment_probe_test.cpp` (compiled and passing in the sandbox against real RapidJSON
  headers with a gtest shim; the CMake target `alignment_probe_test` is new). Also checks that the
  probe conversation yields a system prefix under all five templates, and parses chunked bodies.

#### Step 2: The probe on shard 0
- **Depends on:** Step 1
- **Files:** `src/health_service.hpp/.cpp` (an optional `alignment_probe` callback invoked once
  per loop cycle with the backend list), `src/alignment_probe.cpp` (new: the I/O — POST
  `/tokenize` with deadline, Ranvier-side render + `encode_threaded_async`, classify, record),
  `src/application.cpp` (construct and wire the callback when `kv_events.enabled`)
- **Description:** eligibility is "stream fresh on shard 0 and no verdict since the backend's
  last COMPLETE", read through a RouterService accessor. `unsupported` is final until the next
  COMPLETE; `failed` backs off (next cycle, then 2, 4, 8 cycles; capped). A verdict logs once per
  backend per change: `info` for aligned (with `p` and the id count), `warn` for misaligned with
  `d`, the two ids, and the configured template and tokenizer path.
- **Concerns:** Rule #4 (verdict map, response cap), Rule #5 (HealthService gate held across the
  probe), Rule #12 (resolved address only), Rule #17 (thread-pool encode). Async flow: needs the
  `/implement` Pass 0 diagram (HealthService loop → probe → tokenizer pool → classify → shard-0
  record → broadcast).
- **Status:** [x] Done (2026-10-23), warn-only: `src/alignment_prober.hpp/.cpp` (the class lives
  in its own header so the pure one stays Seastar-free), `HealthService::set_alignment_probe_hook`,
  wired in `Application::init_health_checker` when `kv_events.enabled`.
  `RouterService::native_stream_probe_state` exposes freshness and a per-backend complete epoch
  (`NativeKvState::complete_epoch`, bumped by `mark_native_complete`, so a COMPLETE op or an
  AllBlocksCleared re-probes; the benchmark's between-arm KV reset therefore re-probes each arm),
  with two router tests. The probe's tokenization is not wrapped in a timeout: `encode_threaded_async`
  bounds its own waits and reads its `string_view` after suspending, so abandoning it would free the
  text under it. Not compiled here (Seastar); deferred to `make test-unit`.

#### Step 3: What a misaligned verdict does
- **Depends on:** Step 2, Open decision 1
- **Files:** `src/router_service.cpp/.hpp` (`native_kv.misaligned` set per shard, bounded by
  `NativeKvState::MAX_BACKENDS`; `native_absence_trusted` and the verified-holder scan exclude
  misaligned backends; an `invoke_on_all` setter), `src/config_schema.hpp` +
  `src/config_loader.cpp` (`kv_events.alignment_probe: off | warn | quarantine`, env
  `RANVIER_KV_EVENTS_ALIGNMENT_PROBE`), tests in `router_service_test.cpp` and `config_test.cpp`
- **Description:** under `quarantine` (recommended default), a misaligned backend's stream stops
  vouching for absence and stops counting as a holder, so its ART hits fall back to the
  probabilistic gate: exactly the stream-off behaviour, which is the most a misaligned stream
  can safely claim. `aligned` or a later COMPLETE + aligned verdict lifts it. `warn` records and
  logs only. `off` skips the probe.
- **Concerns:** cross-shard broadcast (`smp::submit_to` / `invoke_on_all`), bounded set; hot path
  gains one set lookup on an already-branchy path. `docs/internals/cache-residency-routing.md`
  changes in the same step (authoritative deep-dive).
- **Status:** [x] Done (2026-10-23): `kv_events.alignment_probe` (default `quarantine`; env
  `RANVIER_KV_EVENTS_ALIGNMENT_PROBE`; validated when `kv_events.enabled`). The verdict is a
  per-shard `native_kv.alignment` map rather than a bare set, so Step 4's admin field reads it
  shard-locally; `native_residency_fresh` now excludes quarantined backends and the probe reads a
  separate `native_stream_live`, so a quarantined stream stays probe-eligible. Every verdict change
  is broadcast (`set_native_alignment_global`, a plain struct over `invoke_on_all`); removed
  backends are cleared. Router tests: not consulted for the home, never a holder, warn leaves the
  stream trusted, PENDING clears; config tests for default, YAML/env and validation.

#### Step 4: Observability
- **Depends on:** Step 2
- **Files:** `src/router_service.cpp` or the probe (counters
  `router_native_alignment_probes_total` split by verdict as four counters, gauge
  `router_native_misaligned_backends`), `src/http_controller.cpp` (`/admin/backends/metrics`
  gains `kv_alignment: aligned | misaligned@<d> | unsupported | pending`),
  `tests/integration/results_parser.py` (native rows: probe verdicts; compare warning when any
  backend is misaligned), `scripts/bench.sh` (compare header: `alignment probe: aligned 8/8`),
  `.dev-context/claude-locust-sync-map.md` (metric names)
- **Concerns:** Rule #6 (deregister in stop()); metric-name sync with the parser.
- **Status:** [x] Done (2026-10-23): counters `router_native_alignment_probes_{aligned,misaligned,
  unsupported,failed}_total` and gauges `router_native_{aligned,misaligned,unsupported,quarantined}
  _backends`, registered by the prober on shard 0 (deregistered after the health loop stops). The
  parser reads the gauges, not the counters: counters are differenced against the start-of-run
  snapshot and a probe runs at engine start, so they would read 0. `/admin/backends/metrics` gains
  `kv_alignment` and `kv_quarantined` (shard-local, from the broadcast verdict); the compare gains
  two "alignment probe" rows and a warning on any misaligned pair; `bench.sh` adds the prefix arm's
  verdicts to the header and warns. Parser tests: gauges summed over nodes, not differenced.

#### Step 5: Integration test against the mock backend
- **Depends on:** Steps 2–4
- **Files:** `tests/integration/mock_backend.py` (`POST /tokenize` returning a configurable id
  list, or 404), `tests/integration/test_kv_alignment_probe.py` (new), compose/config as needed
- **Description:** the mock cannot tokenize like a real model, so the integration test covers
  plumbing, not correctness: a mock returning ids that cannot match → `misaligned` counter, admin
  field and (under `quarantine`) the absence-untrusted path; a mock returning 404 →
  `unsupported`, no warning. Correctness of the aligned verdict is the unit tests plus the GPU
  check in Step 7. Needs a mock that also publishes a minimal KV-event stream for eligibility, or
  a test hook that marks the stream fresh; pick whichever is smaller when implementing.
- **Status:** [x] Written (2026-10-23), not yet run: the mock publishes a real stream rather than a
  test hook marking it fresh, since a hook would need a production admin endpoint. `mock_backend.py`
  gains `POST /tokenize` (all-zero ids, or 404 via `/admin/tokenize-mode`) and an optional ZMQ PUB
  publisher (`MOCK_KV_EVENTS_PORT`, `/admin/kv-events?action=start|clear|stop`: hand-encoded msgpack
  AllBlocksCleared and empty keepalive batches, checked against `kv_event_decoder.hpp` in the
  sandbox); the mock image installs `pyzmq==26.2.0`; compose enables `kv_events` on node 1 only and
  binds the publisher on backend1. `test_kv_alignment_probe.py` registers its own backend id with
  `kv_events_port`, waits for `misaligned@0` + quarantined, then switches to 404, clears, and waits
  for `unsupported` with the quarantine lifted. Added to `test-integration-full` and `-fast`, and to
  the CI list in `integration-tests.yml` with the 2.3.0 release (it was missing there).

#### Step 6: Documentation
- **Files:** `docs/internals/cache-residency-routing.md` ("Self-checks": the probe first, then
  the counter and the heuristics), `docs/internals/prefix-affinity-routing.md` (one line under
  the template table), `CHANGELOG.md`, this section's statuses
- **Status:** [x] Done (2026-10-23): `cache-residency-routing.md` "Self-checks" leads with the probe and
  the quarantine (landed with Step 3), one line in `prefix-affinity-routing.md`, CHANGELOG, the
  `kv_events_alignment_warning` comment, and these statuses. Step 7 rides the next GPU session.

#### Step 7: GPU check (rides the next GPU session; no dedicated run)
- **Depends on:** Steps 1–6 in the image
- **Read:** on the next stream-on run, the header reads `alignment probe: aligned 8/8` with
  `--chat-template llama2`. Then one deliberately wrong arm (e.g. `--chat-template none` with the
  CodeLlama tokenizer, one 10-minute rep) must read `misaligned 8/8` and, under `quarantine`,
  `verified_cold_honored` ≈ 0 with residency downgrades reappearing, i.e. stream-off behaviour.
  The 8B Llama-3.1 stream run (recommended separately) is the first check of `llama3`: a
  generation-prompt-only divergence must read aligned.
- **Status:** [ ] Pending

### Open decisions

1. **Default action on misaligned: `quarantine` (recommended) or `warn`?** §29 decided "warn"
   for the *heuristic*, which can be wrong; the probe is not a heuristic, and a misaligned stream
   costs the probabilistic gate (see "The problem"), so quarantine only restores stream-off
   behaviour.
2. **Probe the `/v1/completions` shape too?** Routing for a raw `prompt` tokenizes the string as
   is, while vLLM adds BOS per its tokenizer config. One extra `/tokenize {"prompt": ...}` case
   would cover it; recommended only if completions traffic matters for the stream.
3. **Re-probe cadence beyond COMPLETE?** COMPLETE covers publisher restarts (model swaps
   included). A periodic re-probe (hourly) would catch a hot template change without a restart,
   which vLLM does not support today. Recommended: no.
4. **Surface the verdict in `/health` or readiness?** A misaligned backend still serves correct
   responses, so it should not fail readiness. Recommended: no; metrics and the admin field only.

### Dependencies

```
1 (core) ─> 2 (probe on shard 0) ─┬─> 3 (quarantine) ─┬─> 5 (integration) ─> 6 (docs) ─> 7 (GPU)
                                  └─> 4 (metrics) ────┘
```
Steps 1–2 can land in one PR (logic + I/O, warn-only behaviour), 3–6 in a second.

### Post-Implementation
- [x] `/review` (Hard Rules) on Steps 2–3 (2026-12-26, with the 2.3.0 release): one finding, the
      abandoned read on timeout, shared with two older call sites (§31).
- [ ] `/doc` after Step 6.
- [ ] Deferred gates (developer's Docker): `make test-unit` after Steps 1, 3; `make lint`;
      `make test-integration-fast` after Step 5.

---

## 31. 2.3.0 Pre-Release Review (2026-12-26)

Review of `src/` between v2.2.0 and the 2.3.0 release, by reading; nothing was built.

- [x] **[HIGH] Do not destroy a socket with a read still pending on it.** Fixed in 2.3.1. Four call
      sites wrapped `in.read()` in `with_timeout`, then destroyed the connection when it fired:
      `HttpController::stream_backend_response` (30 s per chunk, or the request deadline),
      `HealthService::scrape_vllm_metrics` (200 ms, on by default),
      `LocalDiscoveryService::http_get_local` (Ranvier Local's port scan) and
      `AlignmentProber::post_tokenize`. The review missed the proxy; it turned up while fixing the
      other three. `with_timeout` does not cancel the read. In the pinned Seastar (`837ecedb`),
      `input_stream::close()` only calls `shutdown(SHUT_RD)`, which makes the pending poll or recv
      complete, and the caller freed the state before the reactor collected that completion (the
      proxy skipped even the close: `ConnectionBundle::close()` is a no-op once `is_valid` is false):
      - **linux-aio:** `reactor_backend_aio::forget()` deletes the `aio_pollable_fd_state` that holds
        the `pollable_fd_state_completion` the kernel event points at; `complete_with()` then runs on
        freed memory.
      - **io_uring:** the recv completion owns its buffer, but its continuations capture the freed
        `posix_data_source_impl` and `input_stream` and write `_config` and `_eof`.
      - **epoll:** safe; deleting the fd state breaks the promise and the continuations never run.

      Trigger: a backend that accepts the connection and then stalls. No crash has been traced to it;
      the freed block is usually still intact when the event arrives. All but the probe date from
      2.0.0.
      **Fix:** `read_with_deadline()` (now in `src/deadline_io.hpp`). At the deadline it shuts down the
      socket's input, waits for the read to complete, and only then reports the timeout. The other
      `with_timeout` uses in `src/` wrap connects, DNS lookups and gates, not socket reads.
- [x] **[HIGH] Get a real sanitizer run on the fix.** Done 2026-12-26 on `851771c`: the Sanitizer Tests
      log ends with `100% tests passed, 0 tests failed out of 2943`, including both `DeadlineRead`
      tests, and no older findings turned up. Until then the job had not run a single test: its build
      stopped at `std::hardware_destructive_interference_size`, which Clang 17 does not provide, and
      `make ... | tee` without `pipefail` reported success. The same error is in every log sampled
      back to 2026-10-03; older logs have expired. The build now takes the value from g++ and the
      job fails when `make` fails. Limit: Seastar itself is not built with the sanitizer.
- [x] **[MEDIUM] Repair `test_health_circuit_breaker.py` and add it to the CI list.** Done, and
      added to `integration-tests.yml`. The repaired suite, before the 503 checks below were added
      to it, passed on the 2.3.1 image on 2026-12-26, with only test 10 skipped, as designed. Tests
      05, 07 and 08 were failing because almost no request reached `backend1`. Over four complete
      local runs (an October image twice, 2.3.0, and the build released as 2.3.1), 07 and 08 failed
      every time and 05 twice, once on the October image, so the read-timeout fix was not the cause.
      Under 2.2.0's `miss_placement: least_loaded` a hung request sends new prompts to `backend2`,
      and 07 and 08 most likely started inside the 30 s circuit recovery left by the test before
      them. Success was also judged by HTTP status, which is 200 even when no backend answers, so
      several checks could not fail. Each test now starts with closed circuits, controls which
      backend its requests reach, and reads the reply text. `SKIP_BUILD=0` now forces a rebuild, as
      documented.
- [x] **[MEDIUM] Errors with no usable backend were sent as HTTP 200.** Fixed after 2.3.1. An
      Integration Tests run built from the branch passed on 2026-12-26 (17 passed, 1 skipped), with
      the 503s coming from the real router. Four early returns in `handle_proxy()`
      (`src/http_controller.cpp`) wrote `{"error": ...}` without `set_status()`, so clients and load
      balancers saw a success. They now send what `docs/openapi.yaml` already documented: 503 with
      `Retry-After` for `No backends registered`, `All backends unavailable (circuit breaker open)`
      and `Backend IP not found`, and 500 for `Tokenizer not loaded`.
      `test_health_circuit_breaker.py` tests 05 and 11 cover the first two in CI. The other two have
      no test.
- [x] **[MEDIUM] Failures after a backend is chosen were sent as HTTP 200.** Fixed in #687, including a
      backend's own errors (a vLLM 400 or 500 also reached the client as a 200), which this item had
      missed. `handle_proxy()` now holds the reply until the backend's first body bytes arrive or the
      attempt fails: 503 if it could not connect, 502 for a lost or unreadable response, 504 for a
      timeout, otherwise the backend's status. It waits for body bytes because vLLM sends its 200
      headers before the first token. Failures later in the stream still arrive in the body.
- [x] **[HIGH] Streamed tokens were held back until about 8 KB had built up.** Confirmed on
      2026-12-27: with the mock sending a token every 0.5 s, all of a 2 s reply reached the client at
      2.01 s (`test_streaming.py::test_05`). Seastar's chunked sink (`http_chunked_data_sink_impl`,
      pinned `837ecedb`, and still so on master) does not pass `flush()` on to the connection's 8 KB
      buffer. It also fits #280, where skipping later flushes made TTFT 3.3x worse: tokens then waited
      for the sink's own 32 KB buffer instead. Fixed in
      `src/http_chunked_flush.cpp` with the linker option `--wrap`, because a patch to Seastar would
      need every base image rebuilt first. `test_streaming.py` is now in the default CI set.
      **Checked on `9b1d1b7`, 2026-12-27:** test_05 passed in the Integration run (each token within
      0.001 s of a direct request). The CI benchmark read P50 5 ms and P99 15 ms; the 39 runs before it
      have medians of 5 and 20 ms and a P99 range of 8–30 ms, so it shows no slowdown but could not
      show a small one. Its replies are a few tokens long, so the cost of a send per token on long
      replies still needs measuring, together with the next item.
- [ ] **[HIGH] Re-measure the published TTFT figures.** All of them were taken through the buffered
      path, so each includes the time to generate about 8 KB of events (roughly 30 tokens). Every arm
      ran through Ranvier, so the comparisons had the same handicap, but the absolute values are too
      high and the percentages will change. Needs the GPU rig. Include long replies, to measure what a
      send per token costs. The README and `benchmark-results-current.md` carry a note until then.
      The failed requests found on 2026-12-31 (below) are a second reason, and the findings of §32 a
      third. **Corrected 2027-01-02:** not with `--suite rebaseline`, whose baseline is random routing,
      but with the new default suite `headline`. First one repeat of two rows, about an hour, to check the
      setup and the rates: `./scripts/bench-runner.sh --repeat 1 --skip 2,4 --image
      ghcr.io/ranvier-systems/ranvier:2.6.1`. Then the same without `--repeat` and `--skip`, about 6 hours
      and 15 minutes (2.6.1 or later; older images fail the large requests).
- [ ] **[LOW] Offer the flush fix to Seastar.** One line in `http_chunked_data_sink_impl`:
      `future<> flush() override { return _out.flush(); }`. Then drop `src/http_chunked_flush.cpp` at
      the next Seastar bump.
- [x] **[MEDIUM] Sending a request to a backend that has stopped reading had no timeout.** Fixed in
      2.4.1. `send_backend_request()` checked the deadline only before it wrote, so a request larger
      than the socket buffers could wait indefinitely and keep its concurrency slot. It now sends with
      `write_with_deadline()` (`src/deadline_io.hpp`), up to the request's own deadline
      (`request_timeout_seconds`), and answers 504. That timeout is recorded like one while waiting
      for the reply, so it also counts against the backend's circuit breaker.
      Second bug, same cause: `ConnectionBundle::close()` did nothing once `is_valid` was false, so a
      failed connection was destroyed without being closed. If its last flush was still pending,
      `~output_stream` asserted and stopped the process. `close()` now always closes, and drops unsent
      output instead of waiting for the peer.
      **Checked on 2026-12-27** in a small harness, with the two source files, Seastar's stream code
      and real loopback sockets, but not Seastar's reactor: the old code never finished the send and
      hit the assertion, the new code did neither. `deadline_io_test` covers both on the real reactor,
      and `test_health_circuit_breaker.py::test_14` covers the 504. Both passed on `469650d`, the
      first also in the Sanitizer Tests run, which reported no memory errors.
- [x] **[MEDIUM] Sending a reply to a client that has stopped reading had no timeout.** Fixed in
      2.5.0. `stream_backend_response()` waits for `client_out->write()` with no deadline, so once a
      reply filled the socket buffers, a client that stayed connected without reading kept its
      concurrency slot and backend connection for good. Now a client that accepts no data at all for
      `client_stall_timeout_seconds` (60) is disconnected, and any progress starts the time again
      (`src/client_stall_timeout.cpp`). It covers every reply on the API port, not only proxied ones.
      Ranvier watches the kernel's count of acknowledged bytes (`tcpi_bytes_acked`) while a write is
      blocked. **Do not replace that with `TCP_USER_TIMEOUT`:** tried on 2026-12-27 (kernel 6.18) with
      a 3 s limit, it also dropped nearly every client that was still reading slowly.
      Known limit: a client's system reports progress only after the client has read about 1/16 of its
      receive buffer. In 60 s that is about 8 KB for a 128 KB buffer, and about 400 KB for one that has
      grown to 6 MB. A client that reads even less looks stalled.
      **Checked on 2026-12-27** in a small harness, with this source file, Seastar's stream code and
      real loopback sockets, but not Seastar's reactor. `client_stall_timeout_test` covers it on the
      real reactor and through the HTTP server, and `test_streaming.py::test_08` through a whole node.
      Both passed on `c844d52`: with a 5 s limit the stalled client was dropped after 5.3 s, while a
      slow one got its whole 81 MB reply in 20 s.
- [x] **[HIGH] HTTPS shared one credentials object between all cores.** Fixed in 2.5.0.
      `Application` built the TLS credentials once, on shard 0, and every shard's listener kept the same
      `seastar::shared_ptr`, whose count is not atomic. Every HTTPS connection copies that pointer and
      the one inside it, so with two or more shards the counts could go wrong, and the credentials be
      freed while in use. Seastar's own `listen(addr, credentials)` does the same. Now each shard
      builds its own credentials from the same certificate and key (`src/api_listener.cpp`).
      Reproduced on 2026-12-27 outside Ranvier: two threads that did to one object what two shards do
      per connection, with Seastar's real pointer, freed it while in use in 3 of 3 runs. One object
      per thread survived. Not seen in a running Ranvier.
      Second bug, HTTPS only: when a client disconnects, Seastar's TLS can report the socket's error
      wrapped in its own (`GNUTLS_E_PUSH_ERROR`). `classify_connection_error()` read only the outer
      one, so the disconnect was counted as a failure, and the request was missing from the
      attribution table and the usage ledger. It now looks inside.
      `api_listener_test` covers HTTPS on two shards, and the disconnect, with real clients on the real
      reactor. It passed on `f04613b`, also in the Sanitizer Tests run, which reported no memory
      errors. It does not reproduce the race itself.
- [x] **[HIGH] A conversation with a short system prompt was never remembered.** Fixed in 2.5.1.
      Found through `test_prefix_routing.py::test_02`, which failed once on 2026-12-27. The detected
      system prompt was the routing key from 4 tokens up (`min_prefix_boundary_tokens`), but
      `RadixTree::insert()` stores nothing below `block_alignment` (16). So with a system prompt of 4
      to 15 tokens, every turn was a cache miss and was placed as a new prompt: by hash before 2.2.0
      (all conversations with that prompt got one or a few backends), by least remembered traffic since
      (the backend can change between turns). `routing_key_length()` (`src/parse_utils.hpp`) now
      ignores a boundary shorter than one block. Lookup and both learn paths use it.
      **Why the tests missed it:** the prompts in `test_02`, 05, 07 and 08 were 11–13 tokens, so
      their routes were never stored, and they passed because repeated placement usually picked the
      same backend. They now use longer prompts and check the cache-hit counter, 05 and 08 on the
      other nodes too. `test_09` covers the short system prompt.
      **Checked on 2026-12-28** in a simulation with the real route tree and boundary detection, two
      backends and other traffic: 758 of 1,400 follow-up turns changed backend before, none after.
      Two of the three new tests in `router_service_test` fail on the old code. On `c388165` all unit
      tests passed, also under the sanitizers, and `test_prefix_routing.py` passed locally and in CI,
      with 7 of 7 follow-up turns in `test_09` using the remembered route. No test covers the
      skipping of short boundaries in multi-depth routing, which is off by default.
- [ ] **[HIGH] Repeat the LMSYS comparison on GPUs.** The run in
      `docs/benchmarks/history/benchmark-history-8xA100.md` ("When Prefix-Aware Routing Helps") had a
      P50 TTFT 12% worse than round-robin and concluded that prefix routing does little for general
      chat. All 9,950 conversations in `lmsys_10k_shared_prefix.jsonl` have one of three system
      prompts of 6, 11 or 12 tokens, and the code of that date (`b7750a7`, 2026-02-01) had the bug
      above. The table's own "Cache Hit Rate" of 99.8% shows the effect: that client counted a hit
      when a request reached the first backend seen for its system prompt, not when vLLM had it cached.
      So nearly all requests went to at most three of the eight backends.
      **Simulated on 2026-12-29** with that file, the real route tree, 8 backends, 20 conversations at
      a time and no load diversion: with `least_loaded`, 3,641 of 9,267 follow-up turns changed
      backend before the fix and 510 after, all 510 following a turn under 16 tokens in total. The
      busiest backend had 13.7% of the requests, against 21.4% for the old rule with `hash`.
      Run it together with the TTFT re-measurement above:
      `./scripts/bench.sh --compare --warmup --duration 10m --users 20 --prompt-file tests/integration/data/lmsys/lmsys_10k_shared_prefix.jsonl --prompt-sampling replay`.
      **Corrected 2026-12-31:** the command here had no `--prompt-sampling replay`. Without it the client
      sends only the last turn of a random line and never the turns before it, so nothing but the short
      system prompt can be reused, and no router could have shown a benefit. That is also what the
      February run did. **Expect a small effect:** two thirds of the conversations have one turn; as
      turns they make 19,217 requests, 48% of them follow-ups, with a median reusable history of about
      400 tokens (P90 1,400).
- [x] **[HIGH] Large requests failed on connections that the backend had closed.** Fixed in 2.6.1; every
      earlier 2.x release has the bug. Found 2026-12-31 by the benchmark audit, in the archived October runs. vLLM closes a connection after 5 idle seconds; the
      pool keeps it for up to 60. The stale-connection retry covered an empty reply only. A request of
      more than about 16 KB already fails in the send (EPIPE or ECONNRESET), which counted as a backend
      failure: status 502, and a mark against the circuit breaker. In the October runs that hit 20–25% of
      the requests on the 50-prefix set and 4–6% on the fitted set, at gaps of a few seconds between
      requests per connection. **Fix:** `send_backend_request()` recognises the case for a connection that
      came from the pool, and `resend_on_fresh_connection()`, split out of the existing retry, repeats the
      request within the same `max_stale_retries` budget. A closed idle connection no longer counts
      against the circuit breaker. Unit tests in `proxy_retry_policy_test`; `test_05aa` in
      `test_negative_paths.py` sends 100 KB requests to a backend that closes idle connections.
- [x] **[HIGH] Audit the benchmark scripts before the next GPU campaign.** Done 2026-12-31:
      `.dev-context/benchmark-accuracy-audit-2026-12-31.md`. Published October figures: correction section
      in `docs/benchmarks/benchmark-results-current.md`.
- [ ] **[LOW] Token forwarding does nothing with vLLM 0.15.1.** `routing.enable_token_forwarding` (off by
      default) adds `prompt_token_ids` to the request, and vLLM's `/v1/completions` and
      `/v1/chat/completions` ignore the field. `/v1/completions` does accept token ids as `prompt`.
      Decide: send them that way, or remove the option.
- [ ] **[LOW] Run the benchmark tooling's unit tests in CI.** `test_results_*.py`, `test_prom_scrape.py`,
      `test_prompt_loader.py` and `test_locust_workload.py` (needs Locust) need no cluster and take about a
      second, but only `bench-preflight.sh` runs them.

---

## 32. Benchmark Validity (2027-01-02)

Findings and fixes: `.dev-context/benchmark-validity-audit-2027-01-02.md`. The re-measurement is in §31.

- [x] **[HIGH] Measure the right things in the GPU A/B.** The "round-robin" baseline was random routing,
      nearly all prompts were copies, and three repeats with the same sign counted as proof. New suite
      `headline`, baseline `direct`, open loop (`--rate`), prompts of their own, and a stricter verdict.
- [ ] **[HIGH] Replace the published figures** once `headline` has run: README (first paragraph, metrics
      table, Benchmark Results) and `docs/benchmarks/benchmark-results-current.md`. Until then both say
      what is wrong with the October figures.
- [ ] **[MEDIUM] Measure capacity.** The highest `--rate` at which each arm keeps its P99 under a limit, for
      example in steps of 20%. Nothing measured so far shows how many more requests a fleet can carry.
- [ ] **[MEDIUM] One row with `--ranvier-nodes 1`.** `least_loaded` sees only its own node's requests, so
      with three nodes at a low rate it is hardly better than random. If prefix routing wins only against
      that, the honest claim is smaller.
- [ ] **[LOW] Compare with other prefix-aware routers** (vLLM's router, llm-d) on the same workload.
- [ ] **[LOW] Keep every request's times.** The client writes percentiles only, so a question that comes up
      later needs a new run.
- [ ] **[LOW] A real round-robin mode in the server?** `round_robin` means random today. Counters per core
      would behave almost like random, so it needs a counter per node. Otherwise say so in the docs.

---

## References

- [Ranvier Architecture](./architecture.md)
- [API Reference](./api-reference.md)
- [Request Flow Diagrams](./request-flow.md)
- [Integration Test Guide](../tests/integration/README.md)


---
