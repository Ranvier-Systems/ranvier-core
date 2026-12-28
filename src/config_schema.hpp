// Ranvier Core - Configuration Schema
//
// Ranvier-specific configuration structs: RoutingConfig, AssetsConfig, and
// the top-level RanvierConfig aggregate.
//
// For infrastructure configs (ServerConfig, PoolConfig, etc.), see config_infra.hpp.
// For loading and validation, see config_loader.hpp.
// For backward compatibility, include config.hpp (facade).

#pragma once

#include "config_infra.hpp"
#include "route_scorer.hpp"  // ScoringWeights (pure data struct, no Seastar deps)
#include "types.hpp"

namespace ranvier {

// =============================================================================
// Cost-Based Routing Configuration
// =============================================================================

// Cost-based routing overlays per-backend cost budget tracking on top of
// load-aware routing. Prevents head-of-line blocking where a
// backend processing one huge request (100K tokens) appears equally loaded
// as one processing a tiny request (100 tokens). Also implements a
// "small request fast lane" so cheap requests aren't queued behind expensive ones.
//
// Cost budgets are shard-local and advisory (not hard limits). When budget
// is exhausted, requests are still routed (best effort).
struct CostBasedRoutingConfig {
    bool enabled = false;                      // Master switch (off by default, opt-in)
    double max_cost_per_backend = 10000.0;     // Budget cap per backend
    double small_request_threshold = 500.0;    // Requests below this cost -> fast lane eligible
    bool enable_fast_lane = true;              // Route small requests to least-cost-loaded backend
    double cost_imbalance_factor = 2.0;        // Divert when cost > factor * avg cost across backends
};

// =============================================================================
// Routing Configuration
// =============================================================================

// Routing and caching configuration
struct RoutingConfig {
    size_t min_token_length = 4;  // Minimum tokens before caching a route
    uint32_t backend_retry_limit = 5;  // Max attempts to find a live backend
    uint32_t block_alignment = 16;  // vLLM PagedAttention block size for route alignment
    size_t max_routes = 100000;  // Maximum number of routes in the prefix cache (0 = unlimited)
    size_t max_route_tokens = 8192;  // Maximum tokens per route (business-level limit, 0 = unlimited)
    std::chrono::seconds ttl_seconds{3600};  // TTL for cached routes (1 hour default)
    std::chrono::seconds backend_drain_timeout{60};  // Time to wait before fully removing a draining backend
    bool enable_token_forwarding = false;  // Forward pre-computed token IDs to backends (vLLM prompt_token_ids)
    bool accept_client_tokens = false;  // Accept pre-tokenized prompt_token_ids from clients for routing
    int32_t max_token_id = 200000;  // Maximum valid token ID (auto-configured from tokenizer vocab size at startup)

    // Routing mode: determines how requests are routed to backends
    // - "prefix": ART lookup + consistent hash fallback (best for KV cache, learns routes)
    // - "hash": Consistent hash only (no ART, no learning - measures hash baseline)
    // - "random": Weighted random distribution (baseline, no affinity).
    //   "round_robin" is accepted as an alias: with equal weights the expected
    //   distribution is the same, and the benchmark tooling labels this arm
    //   "Round-Robin".
    // - "least_loaded": the live backend with the lowest capacity-adjusted
    //   composite load (under the shipping defaults: the node's in-flight count
    //   summed across shards), ties broken uniformly at random. No ART, no
    //   learning. This is the strongest no-affinity baseline: it sees the same
    //   load signal the prefix mode's divert policy sees, so a prefix-vs-
    //   least_loaded A/B isolates what affinity adds over load balancing alone.
    enum class RoutingMode { PREFIX, HASH, RANDOM, LEAST_LOADED };
    RoutingMode routing_mode = RoutingMode::PREFIX;  // Default: prefix-affinity with ART
    size_t prefix_token_length = 128;  // Number of tokens to use as routing key (default: 128)

    // =========================================================================
    // Hash Strategy (controls consistent hash fallback behavior)
    // =========================================================================
    // Determines how the hash fallback selects backends when ART has no match.
    // Also controls load-aware override behavior for both ART hits and hash misses.
    //
    // - JUMP:         Original jump consistent hash (Lamping & Veach 2014).
    //                 Uses separate load_aware_routing threshold for load balancing.
    // - BOUNDED_LOAD: Jump hash + capacity cap (Mirrokni et al. 2018).
    //                 Each backend capped at ceil(avg_load * (1 + epsilon)).
    //                 An over-cap primary diverts to the least-loaded live
    //                 backend (probe order breaks equal loads).
    //                 Subsumes load_aware_routing — no separate threshold needed.
    // - P2C:          Power-of-two-choices with primary affinity bias.
    //                 Hashes to 2 candidates, prefers primary unless secondary
    //                 is significantly less loaded. Proven O(log log n) max load.
    // - MODULAR:      Simple modular hash (key % num_backends). For benchmarking
    //                 only — reshuffles ALL keys on topology changes.
    enum class HashStrategy { JUMP, BOUNDED_LOAD, P2C, MODULAR };
    HashStrategy hash_strategy = HashStrategy::BOUNDED_LOAD;  // Default: bounded-load

    // Bounded-load epsilon: capacity headroom factor.
    // Each backend accepts at most ceil(avg_load * (1 + epsilon)) in-flight requests.
    // Lower epsilon = tighter balance but more affinity breaks.
    // Typical values: 0.25 (tight), 0.5 (moderate), 1.0 (loose).
    //
    // Default 1.0 (was 0.25 until 2026-10-05). Loads here are small integers:
    // at ~1 in-flight request per backend per node, 0.25 gives a cap of 1-2 and
    // nearly any load at all diverts (25-30% of requests on the 13B fitted
    // suite), which spends the affinity without touching the tail. At 1.0 a
    // divert needs a backend at twice the mean, i.e. a real queue. Measured
    // with the node-local in-flight signal below (13B 20 users, 8xA100, 3
    // repeats, both arm orders): P99 TTFT -60.4 / -57.5 / -55.2% against
    // round-robin, P50 -28%, KV prefix hits 69-73%, diverts 23-27%; 13B 10u
    // -34.5%, 8B 20u -22.6%, no row regressed. The previous default gave
    // +3..+21% on the same 20-user row across twelve runs.
    double bounded_load_epsilon = 1.0;

    // P2C load bias: minimum load difference to prefer secondary over primary.
    // Higher bias = stronger affinity to primary (hash-preferred) backend.
    // Only switch to secondary when: secondary_load + p2c_load_bias < primary_load.
    uint64_t p2c_load_bias = 2;

    // Cache-miss placement: where a prefix with no learned route is placed.
    // - HASH:         the hash strategy's bucket. Cluster-consistent, but
    //                 placement is balls-into-bins: 16 prefixes over 8
    //                 backends give a busiest backend holding ~2x the mean,
    //                 and the busiest backend's queue sets P99 (fitted-suite
    //                 leg A, 2026-10-02: pure affinity +8..12% P99 with one
    //                 backend at 23% of traffic and one at 0.6%).
    // - LEAST_LOADED: the live candidate holding the fewest learned-route
    //                 TOKENS (RadixTree::route_tokens_by_backend — sum of
    //                 route key lengths, gossip-converged so it reflects
    //                 cluster placement; a 3000-token prefix outweighs
    //                 thirty 100-token one-offs), then fewest routes, then
    //                 lowest capacity-adjusted load, then probe order. A miss
    //                 has no cache to preserve, so this costs nothing in
    //                 cache terms; ART hits are unaffected. Shards and nodes
    //                 that see a brand-new prefix before its route propagates
    //                 place it independently (each keeps its LOCAL route under
    //                 the trust ladder; the prefix is then warm on two
    //                 backends). Two mitigations: the HttpController learns a
    //                 placed miss at dispatch rather than at first byte
    //                 (window ~1 TTFT -> one 20 ms route-batch flush), and a
    //                 gossiped route that still conflicts is settled by lowest
    //                 backend id on every node (RadixTree::insert_if_trusted
    //                 converge_local_conflicts) instead of refused, so the
    //                 cluster converges on one backend. Balances prefix tokens,
    //                 not popularity: a skewed hot prefix still needs
    //                 replication (BACKLOG section 27).
    // Env: RANVIER_MISS_PLACEMENT=hash|least_loaded. YAML: routing.miss_placement.
    //
    // Default LEAST_LOADED since 2026-10-05 (was HASH). On its own, placement
    // never moved the tail (four variants, +3..+21% P99 at 13B 20 users): the
    // route table cannot see which routes carry traffic. With the live divert
    // policy (bounded_load_epsilon, cross_shard_load_sync) it earns its place by
    // needing fewer diverts: one home per prefix, so against hash placement
    // under the same signal, 3 repeats each, same box and day: P99 -57.5% vs
    // -51.8% median, KV prefix hits 69-73% vs 49-55%, route consistency 50-53%
    // vs 39-45%, diverts 23-27% vs 30-33%. HASH stays one env var away and is
    // the right choice on a single node without gossip, where the convergence
    // rules have nothing to do.
    enum class MissPlacement { HASH, LEAST_LOADED };
    MissPlacement miss_placement = MissPlacement::LEAST_LOADED;

    // Prefix boundary detection for multi-turn conversations
    // When enabled, system messages are tokenized separately to identify the "shared prefix"
    // boundary. Routes are stored at this boundary instead of prefix_token_length, improving
    // cache hit rates for requests sharing the same system prompt.
    bool enable_prefix_boundary = true;  // Enable automatic prefix boundary detection
    // Minimum system message tokens to use as boundary. A system message shorter than
    // block_alignment is never used: no route could be stored for it.
    size_t min_prefix_boundary_tokens = 4;

    // Client-provided prefix boundary (prefix_token_count field in requests)
    // When enabled, clients can include a "prefix_token_count" field in their requests
    // to specify how many tokens constitute their shared prefix. This takes precedence
    // over automatic system message detection when present.
    bool accept_client_prefix_boundary = false;  // Accept client-provided prefix_token_count

    // Multi-depth route storage (Option C)
    // When enabled, routes are stored at multiple message boundaries for optimal cache
    // reuse in branching or continuing conversations. Each boundary represents a natural
    // breakpoint (end of system message, end of user turn, etc.)
    bool enable_multi_depth_routing = false;  // Store routes at multiple depths

    // =========================================================================
    // Load-Aware Routing
    // =========================================================================
    // When enabled, considers backend queue depth before routing to the
    // prefix-preferred backend. If the preferred backend is significantly more
    // loaded than its peers, routes to the least-loaded alternative (accepting
    // potential cache miss).
    //
    // Uses a relative threshold: preferred is "overloaded" when its queue depth
    // exceeds (median_load * load_imbalance_factor + load_imbalance_floor).
    // This auto-adapts to any workload, model size, or cluster size.
    bool load_aware_routing = true;           // Enable load-aware backend selection
    double load_imbalance_factor = 2.0;       // Divert when preferred > factor * median load
    uint64_t load_imbalance_floor = 2;        // Additive floor to prevent flapping at low load

    // =========================================================================
    // GPU Load Integration (vLLM-aware routing)
    // =========================================================================
    // When vLLM metrics are available via HealthService, the routing layer
    // blends GPU load scores (0.0–1.0) with shard-local active_requests to
    // form a composite load signal for P2C, bounded-load, and median-based
    // routing decisions.
    //
    // gpu_load_weight: Scaling factor that converts the 0.0–1.0 GPU load score
    //   into a value comparable to active_requests counts. Higher values give
    //   GPU metrics more influence on routing decisions.
    // gpu_load_cache_ttl: How long to trust cached GPU load scores before
    //   treating them as stale. Should be ≥2x the health check interval to
    //   tolerate one missed scrape cycle.
    //
    // Default 0.0 (was 10.0 until 2026-10-05): the scraped score is refreshed
    // once per health interval (5 s), is identical on every shard of a node,
    // and is a blend of queue and KV usage, not queue depth. As the divert
    // signal it moved every backend's load together, so bounded-load either
    // never diverted or diverted everything (fitted-suite legs, 2026-10-02/03).
    // The node-local in-flight count (cross_shard_load_sync below) is the
    // signal that lets diversion remove a queue without removing affinity.
    // Set > 0 to blend the GPU score back in; the health scrape still runs
    // for observability and residency routing either way.
    double gpu_load_weight = 0.0;               // Scaling factor for GPU load score in composite
    std::chrono::seconds gpu_load_cache_ttl{30}; // Staleness threshold for GPU load cache (default: 2x typical scrape interval)

    // =========================================================================
    // Cross-Shard Load Synchronization
    // =========================================================================
    // When enabled, each shard periodically broadcasts its active_requests
    // snapshot to all other shards. This prevents cross-shard burst-routing
    // hot-spotting where multiple shards independently pick the same "best"
    // backend because they only see their own shard's load counters.
    //
    // Without this, client-tokenize workloads (0.4ms overhead) cause near-
    // simultaneous routing decisions across shards, each seeing load=0 for
    // the same backends. With server-side tokenization (~10-12ms), natural
    // stagger mitigates this — but client-tokenize needs explicit sync.
    //
    // The broadcast interval controls the trade-off between SMP overhead and
    // load visibility freshness. Each broadcast generates O(shards²) SMP
    // messages (each shard sends to all others + foreign_ptr destructor
    // returns). At 100ms default, an 8-shard system generates ~1,120 SMP
    // messages/sec. At 5ms, that becomes ~24,000/sec — enough to congest
    // the reactor and inflate alien::run_on() completion latency (e.g.,
    // tokenization P50 from 12ms to 40ms).
    //
    // Enabled by default since 2026-10-05: validated on the 13B fitted suite
    // (8xA100, 3 nodes x 8 shards), where the node-local in-flight count is
    // the signal that let bounded-load diversion take P99 TTFT from +3..+21%
    // to -55..-60% against round-robin (see bounded_load_epsilon). The 100 ms
    // interval costs ~1,120 SMP messages/s on 8 shards; a single-shard
    // process skips the timer. Disable via RANVIER_CROSS_SHARD_LOAD_SYNC=false
    // to fall back to shard-local counts (each shard sees only its own
    // in-flight requests, ~1/shards of the node's).
    bool cross_shard_load_sync = true;                                     // Enable cross-shard load broadcasts
    std::chrono::milliseconds cross_shard_load_sync_interval{100};         // Broadcast interval (ms)

    // =========================================================================
    // Route Batch Flush Interval
    // =========================================================================
    // Controls the periodic flush interval for batched route learning (both
    // remote gossip routes on shard 0 and per-shard local routes).
    // Lower values improve cache affinity at the cost of higher SMP overhead.
    // Valid range: 1-1000ms. Default 20ms balances batch size for load-aware
    // routing decisions with signal freshness. Benchmarked across 5 intervals
    // (2ms-50ms) on 2 instances: 20ms gives best P99 (-77% to -86%), only
    // interval with P50 improvement, best throughput (+6% to +17%), and zero
    // transient hot-spotting failures (3/3 runs passed vs 1-2 failures at 10ms).
    std::chrono::milliseconds route_batch_flush_interval{20};              // Env: RANVIER_ROUTE_BATCH_FLUSH_INTERVAL_MS

    // =========================================================================
    // Compression-Aware Load Scoring
    // =========================================================================
    // Per-backend KV-cache compression ratio for heterogeneous GPU fleets.
    // Backends with KV-cache compression (e.g., TurboQuant at 6x) have more
    // effective cache capacity. This ratio adjusts cache pressure scoring:
    //   effective_cache_pressure = raw_cache_usage / compression_ratio
    //
    // Default 1.0 (no compression). Set per-backend via YAML config or admin API.
    // Technology-agnostic: useful for any fleet with varying GPU memory or
    // quantization settings, not just TurboQuant.
    double default_compression_ratio = 1.0;  // Fleet-wide default (env: RANVIER_DEFAULT_COMPRESSION_RATIO)

    // =========================================================================
    // Capacity-Aware Hash Fallback
    // =========================================================================
    // When hash fallback selects a backend (cache miss), factor in effective
    // remaining KV-cache capacity. Backends with exhausted cache are penalized
    // in the load comparison, especially for large-context requests.
    //
    // capacity_headroom_weight: Scaling factor that converts effective cache
    //   pressure (0.0–1.0) into a load penalty comparable to active_requests.
    //   Higher values make cache fullness a stronger routing signal.
    //   0.0 disables capacity-aware hash fallback.
    //
    // Default 0.0 (was 5.0 until 2026-10-05): like gpu_load_weight this reads
    // the 5 s-stale scraped KV usage, identical across a node's shards, so as
    // a divert input it herded rather than balanced. The 2026-10-05 result
    // (bounded_load_epsilon comment) was measured with it off. Set > 0 to
    // re-enable; residency routing (cache_residency_threshold) is separate.
    double capacity_headroom_weight = 0.0;  // Env: RANVIER_CAPACITY_HEADROOM_WEIGHT

    // =========================================================================
    // Cache-Residency-Aware Routing
    // =========================================================================
    // An ART prefix route records the backend that last *served* a prefix, but
    // not whether that backend still *holds* it in KV cache. Under cache
    // pressure the backend may have evicted the prefix, so honoring the route
    // pays a cache miss while believing we got a hit. When cluster peers gossip
    // their cache-residency state (CACHE_STATE packets), the router consults the
    // candidate backend's residency weight on an ART hit: if it falls below this
    // threshold, the route is treated as a likely miss and the request falls
    // back to load-based selection, skipping the cache-cold backend.
    //
    // residency_weight is 1 - effective_cache_pressure, so the threshold reads
    // as "minimum estimated probability the prefix still resides". Default 0.2
    // means: only downgrade when the backend's effective cache is >~80% full —
    // a strong, conservative signal that the learned prefix was likely evicted.
    // Set to 0.0 to disable residency-aware downgrades entirely (routes are
    // always honored on an ART hit, the pre-feature behavior). Backends with no
    // residency data reported (e.g. peers running an older build, or non-vLLM
    // backends) are never downgraded. Valid range: 0.0–1.0.
    double cache_residency_threshold = 0.2;  // Env: RANVIER_CACHE_RESIDENCY_THRESHOLD

    // =========================================================================
    // Compression-Aware Route TTL
    // =========================================================================
    // Routes to compressed backends survive longer in the ART because their
    // underlying KV-cache entries face less eviction pressure (more fits in
    // GPU memory). Scale route TTL by the backend's compression ratio:
    //   effective_ttl = base_ttl * min(compression_ratio, max_ttl_multiplier)
    //
    // max_ttl_multiplier caps the scaling to prevent excessively stale routes.
    // Set to 1.0 to disable compression-aware TTL (all routes use base_ttl).
    // Valid range: 1.0–10.0. Default 4.0 (a 6x-compressed backend gets 4x TTL).
    double max_ttl_multiplier = 4.0;  // Env: RANVIER_MAX_TTL_MULTIPLIER

    // =========================================================================
    // Partial Tokenization for Routing
    // =========================================================================
    // Tokenization dominates routing decision latency (~10.6ms of ~10.62ms on
    // 4KB prompts). The ART lookup only needs the first `prefix_token_length`
    // tokens, so tokenizing the full prompt wastes 7-10x the work.
    //
    // When enabled, the router tokenizes only a conservatively-sized prefix of
    // the request body (target ≈ prefix_token_length tokens). Full
    // tokenization is deferred until the forwarding path actually needs it
    // — i.e. when token forwarding is enabled for /v1/completions and the
    // client did NOT provide their own tokens. On the common path
    // (/v1/chat/completions, or token forwarding disabled) the full
    // tokenization is skipped entirely.
    //
    // INTERACTION WITH OTHER FLAGS (partial tokenization is BYPASSED when):
    //   - `enable_token_forwarding` + /v1/completions: the forwarding path
    //     needs the full token vector to inject into the request body.
    //     Partial tokenization would force a second tokenization call and
    //     end up slower than the status quo, so we skip truncation.
    //   - `enable_multi_depth_routing`: multi-depth stores routes at each
    //     message boundary, which requires tokens past the first
    //     `prefix_token_length` positions.
    // These flags are workload-specific optimizations (mixed-tokenizer
    // fleets, multi-turn branching conversations) and are MUTUALLY
    // EXCLUSIVE with partial tokenization's tail-latency win. Operators
    // should pick one or the other based on their workload — see the
    // startup log emitted by Application::build_controller_config_from().
    //
    // `partial_tokenize_bytes_per_token` is a conservative upper bound on the
    // BPE byte/token ratio. Setting higher values produces larger prefixes
    // (safer but slower); lower values produce smaller prefixes (faster but
    // risks under-covering `prefix_token_length`). Default 6 is a safe upper
    // bound for English BPE tokenizers — CJK-heavy or low-resource language
    // workloads may need 8-10 to cover `prefix_token_length` tokens reliably.
    bool enable_partial_tokenization = true;        // Master switch
    size_t partial_tokenize_bytes_per_token = 6;    // Conservative BPE ratio

    // =========================================================================
    // Cost-Based Routing (overlays on load-aware routing)
    // =========================================================================
    CostBasedRoutingConfig cost_routing;

    // =========================================================================
    // Unified Route Scoring (per-signal weights)
    // =========================================================================
    // The post-anchor routing decision (formerly sequential load-redirect ->
    // cost-redirect -> hardware-cost-preference overrides) is one weighted
    // ranking over the live candidates; these weights blend the signals.
    // The shipped defaults are NEUTRAL: each term reduces to the pre-scorer
    // rule and the existing keys above (bounded_load_epsilon, p2c_load_bias,
    // load_imbalance_factor/floor, cache_residency_threshold, cost_routing.*,
    // per-backend cost_per_hour) keep their authority, so an un-tuned config
    // routes exactly as before. See src/route_scorer.hpp for term semantics.
    // YAML: routing.scoring.*  Env: RANVIER_SCORING_*
    ScoringWeights scoring;

    // =========================================================================
    // Native KV-Event Verified Residency (routing-side half of kv_events)
    // =========================================================================
    // How long an applied native KV op / subscriber heartbeat keeps a
    // backend's VERIFIED-residency trust. While fresh, an ART hit is checked
    // exactly against prefix_hash_index (presence = resident, absence =
    // evicted); once stale, routing falls back to the probabilistic gossiped
    // residency signal. The operator-facing key lives in the kv_events: YAML
    // section (freshness_ttl_seconds) — the loader mirrors it here because
    // shard-local routing config is built from RoutingConfig. 0 disables the
    // verified path entirely.
    std::chrono::seconds kv_residency_freshness_ttl{300};
    // Mirror of kv_events.max_indexed_token_depth: the native index tracks a
    // backend's block chains only to this token depth, so an ART hit routed
    // at a deeper prefix (the request's system-prompt boundary can be 2,000+
    // tokens) can never be found there and must NOT be read as "verified
    // evicted". Beyond this depth the probabilistic path applies. First
    // hardware contact 2026-10-10: without this gate every fitted-set hit
    // deeper than 2,048 tokens was downgraded with certainty.
    uint32_t kv_native_indexed_depth = 2048;

    // Replication by diversion (BACKLOG section 28): the most backends that
    // may hold one prefix, anchor included, before overflow stops minting
    // replicas. Acts only when an ART hit's anchor forfeits its BOUNDED_LOAD
    // allowance and the native stream is fresh for the candidates read,
    // within kv_native_indexed_depth:
    //   0  = off: today's least-loaded spillover, byte for byte.
    //   1  = holder-aware dispatch only: an under-allowance verified holder
    //        outranks every stranger; no replica is ever designated.
    //   >= 2 = also designate a replica (the first probe-order under-allowance
    //        stranger) while no holder is under allowance and holders < cap,
    //        and at the cap with every holder over allowance send the request
    //        to the least-loaded holder instead of a stranger.
    // Off by default until measured. Row 18 of the native KV-event suite
    // (50-prefix 13B 20u) read +23.1 / +14.7 / +18.9% P99 against least-loaded
    // with a quarter of requests diverted to strangers whose one-off copies
    // were evicted before anything read them (holder_redirects 0 in 376
    // verified-cold decisions); the GPU verdict decides the default.
    // Env: RANVIER_REPLICATION_MAX_HOLDERS. YAML: routing.replication.max_holders.
    // Range 0..64 (the live-set bound).
    uint32_t replication_max_holders = 0;

    // Helper to check routing mode
    bool is_prefix_mode() const { return routing_mode == RoutingMode::PREFIX; }
    bool is_hash_mode() const { return routing_mode == RoutingMode::HASH; }
    bool is_random_mode() const { return routing_mode == RoutingMode::RANDOM; }
    bool is_least_loaded_mode() const { return routing_mode == RoutingMode::LEAST_LOADED; }
    bool uses_art() const { return routing_mode == RoutingMode::PREFIX; }
    bool should_learn_routes() const { return routing_mode == RoutingMode::PREFIX; }
};

// =============================================================================
// Assets Configuration
// =============================================================================

// Tokenizer/assets configuration
struct AssetsConfig {
    std::string tokenizer_path = "assets/gpt2.json";

    // Chat template format for message tokenization.
    // Controls how chat messages are formatted before tokenization so that
    // Ranvier's token sequences match what vLLM produces via apply_chat_template().
    // Values: "none" (legacy \n-joined), "llama3", "chatml", "mistral", "kimi"
    // IMPORTANT: Must match the model family of the tokenizer JSON.
    std::string chat_template_format = "none";

    // Tokenization cache settings (optimization for repeated texts like system messages)
    // Expected hit rates: system messages 80-90%, role tags 95%+
    bool tokenization_cache_enabled = true;    // Enable LRU cache for tokenization results
    size_t tokenization_cache_size = 1000;     // Maximum cache entries (Rule #4: bounded)
    size_t tokenization_cache_max_text = 65536; // Don't cache texts longer than this (bytes)
    // NOTE: Previous default of 8192 caused boundary detection regression — large
    // system prefixes (2K-8K tokens) exceeded the limit and were never cached,
    // forcing a blocking FFI call on every request.  Aligned with thread pool
    // max_text_length (65536).  Worst-case memory: 1000 entries × 64KB ≈ 64MB/shard.

    // Tokenizer thread pool settings
    // Offloads tokenization FFI to dedicated OS threads, fully freeing reactors.
    // Benchmarks show ~60% P99 TTFT reduction and ~20% throughput improvement.
    bool tokenizer_thread_pool_enabled = true;      // Disable via RANVIER_TOKENIZER_THREAD_POOL_ENABLED=false
    size_t tokenizer_thread_pool_queue_size = 256;  // Max pending jobs per shard (Rule #4)
    size_t tokenizer_thread_pool_min_text = 64;     // Min text length for thread pool dispatch (was 256; lowered to cover short prompts)
    size_t tokenizer_thread_pool_max_text = 65536;  // Max text length for thread pool dispatch

    // Local fallback semaphore: max concurrent reactor-blocking tokenizations per shard.
    // When both thread pool and cross-shard dispatch are unavailable, tokenize_locally()
    // blocks the reactor for 5-13ms. This semaphore limits concurrent local tokenizations
    // to prevent compounding stalls. If full, the request falls back to hash/random routing.
    // Default 1: at most one reactor-blocking tokenization per shard at a time.
    size_t tokenizer_local_fallback_max_concurrent = 1;
};

// =============================================================================
// Cost Estimation Configuration
// =============================================================================

// Cost estimation for priority tier assignment.
// Provides cost signals from request metadata (token estimates) that
// downstream priority tiers use for default priority assignment.
struct CostEstimationConfig {
    bool enabled = true;                        // Enable cost estimation on proxy requests
    double default_output_multiplier = 2.0;     // Multiplier for estimated output tokens when max_tokens absent
    uint64_t max_estimated_tokens = 1000000;    // Sanity cap on estimated tokens (Rule #4: bounded)
    // Inject stream_options.include_usage into forwarded STREAMING requests so
    // the backend emits a final usage event, letting attribution/the usage
    // ledger record ACTUAL tokens instead of estimates. Off by default: when on,
    // the client sees an extra usage SSE chunk. Skipped if the client already
    // set include_usage. See docs/architecture/response-usage-accounting.md.
    bool inject_stream_usage = false;
};

// =============================================================================
// Priority Tier Configuration
// =============================================================================

// Forward declaration — PriorityLevel is defined in http_controller.hpp.
// We use uint8_t here to avoid a circular include dependency; the config loader
// maps string values ("critical"/"high"/"normal"/"low") to PriorityLevel.
struct PriorityTierUserAgentEntry {
    std::string pattern;            // Substring match against User-Agent header
    uint8_t priority = 2;           // Maps to PriorityLevel (0=CRITICAL, 1=HIGH, 2=NORMAL, 3=LOW)
};

// Priority tier assignment configuration.
// Assigns priority levels to incoming requests based on headers, user-agent,
// and cost estimation. Used by the priority queue scheduler for
// queue-jumping and fair scheduling.
struct PriorityTierConfig {
    bool enabled = true;                            // Enable priority tier assignment
    std::string default_priority = "normal";        // Default priority ("critical"/"high"/"normal"/"low")
    double cost_threshold_high = 100.0;             // estimated_cost_units above which → HIGH
    double cost_threshold_low = 10.0;               // estimated_cost_units below which → LOW
    bool respect_header = true;                     // Honor X-Ranvier-Priority header

    // Known user-agent patterns with assigned priorities.
    // First substring match wins. MAX 64 entries (Hard Rule #4).
    static constexpr size_t MAX_KNOWN_USER_AGENTS = 64;
    std::vector<PriorityTierUserAgentEntry> known_user_agents = {
        {"Cursor",      0},   // CRITICAL
        {"claude-code", 0},   // CRITICAL
        {"cline",       1},   // HIGH
        {"aider",       1},   // HIGH
    };
};

// =============================================================================
// Intent Classification Configuration
// =============================================================================

// Intent classification for wire-format inspection of incoming requests.
// Classifies requests as AUTOCOMPLETE (FIM), EDIT (code rewrite), or CHAT
// (default) to provide routing hints for downstream cost-based and agent-aware
// routing decisions.
struct IntentClassificationConfig {
    bool enabled = true;                        // Enable intent classification on proxy requests

    // FIM field names to detect AUTOCOMPLETE intent (top-level JSON keys)
    // Hard Rule #4: bounded container with overflow counter
    static constexpr size_t MAX_FIM_FIELDS = 32;
    std::vector<std::string> fim_fields = {"suffix", "fim_prefix", "fim_middle", "fim_suffix"};

    // Keywords matched (case-insensitive substring) against the first system message
    // to detect EDIT intent
    // Hard Rule #4: bounded container with overflow counter
    static constexpr size_t MAX_EDIT_SYSTEM_KEYWORDS = 64;
    std::vector<std::string> edit_system_keywords = {"diff", "rewrite", "refactor", "edit", "patch", "apply"};

    // Tag patterns matched (literal substring) against the first system message
    // to detect EDIT intent
    // Hard Rule #4: bounded container with overflow counter
    static constexpr size_t MAX_EDIT_TAG_PATTERNS = 32;
    std::vector<std::string> edit_tag_patterns = {"<diff>", "<edit>", "<rewrite>", "<patch>"};
};

// =============================================================================
// Agent Registry Configuration
// =============================================================================

// Per-agent identification and control configuration.
// Maps User-Agent patterns to named agents with priority defaults and
// pause/resume capability via the admin API.
struct AgentConfig {
    std::string pattern;                               // Substring match against User-Agent
    std::string name;                                  // Display name (e.g. "Cursor IDE")
    uint8_t default_priority = 2;                      // Maps to PriorityLevel (0=CRITICAL, 1=HIGH, 2=NORMAL, 3=LOW)
    bool allow_pause = true;                           // Can this agent be paused via admin API?
};

// Agent registry master configuration.
// Enables identification of requesting agents from HTTP headers, assigns
// per-agent priorities, and exposes pause/resume control via admin API.
struct AgentRegistryConfig {
    bool enabled = true;                               // Master switch
    bool auto_detect_agents = true;                    // Identify unknown agents from User-Agent header
    static constexpr size_t MAX_KNOWN_AGENTS = 64;     // Hard Rule #4: bounded container
    std::vector<AgentConfig> known_agents = {
        {"Cursor",      "Cursor IDE",   0, true},      // CRITICAL
        {"claude-code", "Claude Code",  0, true},      // CRITICAL
        {"cline",       "Cline",        1, true},      // HIGH
        {"aider",       "Aider",        1, true},      // HIGH
    };
};

// =============================================================================
// Dashboard Configuration
// =============================================================================

// Local dashboard served on the metrics port (:9180/dashboard).
// Shows discovered backends, agent status, queue depths, and request rates.
// Auto-enabled in local mode; disabled by default in cloud mode.
struct DashboardConfig {
    bool enabled = false;                              // Serve dashboard on metrics port
    bool enable_cors = false;                          // CORS for cross-port dashboard->API access
};

// =============================================================================
// Local Mode Configuration
// =============================================================================

// Local development mode — disables cloud features (clustering, persistence)
// and prepares for local backend auto-discovery (VISION 3.1).
// Feature-flag pattern: when disabled (default), the cloud path is unaffected.
struct LocalModeConfig {
    bool enabled = false;                          // Master switch
    bool disable_clustering = true;                // Skip gossip when local (default: true)
    bool disable_persistence = true;               // Skip SQLite when local (default: true)
    bool auto_discover_backends = true;            // Enable port scanning (default: true)
    std::vector<uint16_t> discovery_ports = {      // Ports to probe
        11434,  // Ollama
        8080,   // vLLM default
        1234,   // LM Studio
        8000,   // llama.cpp server
        5000,   // Text Generation WebUI
        3000,   // LocalAI
    };
    static constexpr size_t MAX_DISCOVERY_PORTS = 64;  // Hard Rule #4
    std::chrono::seconds discovery_scan_interval{10};           // How often to re-scan
    std::chrono::milliseconds discovery_probe_timeout{50};      // Semantic liveness timeout
    std::chrono::milliseconds discovery_connect_timeout{20};    // TCP connect timeout
};

// =============================================================================
// Cache Events Configuration (Push-Based Cache Eviction Notifications)
// =============================================================================

// Push-based cache eviction notifications allow backends to notify Ranvier
// when they evict KV cache entries. This eliminates the minutes-to-hours
// staleness window from TTL-based cleanup, reducing it to ~25ms.
//
// Phase 1 (MVP): Single-node eviction via HTTP POST /v1/cache/events.
// Phase 2: Cluster propagation via gossip (not implemented yet).
// Phase 3: "loaded" events and vLLM sidecar (not implemented yet).
struct CacheEventsConfig {
    bool enabled = false;                          // Opt-in (default disabled)
    std::string auth_token;                        // Optional Bearer token for event endpoint
    uint32_t max_events_per_request = 100;         // Bound batch size (Rule #4)
    uint32_t max_event_age_seconds = 60;           // Reject events older than this
    bool propagate_via_gossip = true;              // Forward evictions to cluster peers via gossip
    bool inject_prefix_hash_header = true;         // Add X-Ranvier-Prefix-Hash to proxied requests
};

// =============================================================================
// Native KV-Events Configuration (vLLM block-granular event stream)
// =============================================================================

// Subscribes directly to each opted-in vLLM backend's native KV-event
// publisher (ZMQ PUB, msgpack), making residency EXACT per (backend, prefix)
// instead of the probabilistic scrape estimate, with ~ms staleness instead of
// scrape-cadence staleness. Engine-agnostic fallbacks (the bespoke
// POST /v1/cache/events protocol and gossiped probabilistic residency) are
// unchanged and remain in force for backends without a stream.
//
// Per-backend opt-in: a backend participates when it carries a KV-events
// port (static YAML `kv_events_port`, K8s annotation
// `ranvier.io/kv-events-port`); the subscriber connects to
// tcp://<backend-ip>:<port>. The matching vLLM flag is --kv-events-config
// with a zmq publisher bound on that port: the endpoint MUST be written
// "tcp://*:<port>" — vLLM binds only when the endpoint contains "*" (or "::",
// ipc, inproc) and otherwise connect()s to it, so "tcp://0.0.0.0:<port>"
// silently publishes to nothing (observed on 0.15.1, 2026-10-10). Block
// hashes arrive as 32-byte sha256 BIN by default or as 64-bit ints with
// VLLM_KV_EVENTS_USE_INT_BLOCK_HASHES=1 on the engine; the decoder accepts
// both (kv_event_decoder.hpp).
//
// Requires a WITH_KV_EVENTS build (the default; libzmq). With the feature
// compiled out (-DWITH_KV_EVENTS=OFF) this section parses but is inert
// (a startup warning is logged if enabled).
struct KvEventsConfig {
    bool enabled = false;                       // Master switch (opt-in)
    std::string topic;                          // ZMQ subscription topic ("" = all)
    uint32_t poll_interval_ms = 100;            // Worker zmq_poll timeout
    uint32_t heartbeat_interval_ms = 5000;      // ALIVE cadence for idle streams
    uint32_t max_ops_per_shipment = 512;        // Bounds one reactor application (Rule #17)
    uint32_t max_inflight_shipments = 4;        // Worker→shard-0 backpressure cap
    uint32_t max_tracked_blocks_per_backend = 65536;  // Ledger entry cap (Rule #4)
    uint32_t max_indexed_token_depth = 2048;    // Chains tracked only to this depth; mirrored into routing.kv_native_indexed_depth
    uint32_t freshness_ttl_seconds = 300;       // Mirrored into routing.kv_residency_freshness_ttl

    // Route materialization (the push-eviction design's Phase 3c, realized
    // via the native wire format): BlockStored token chains insert
    // RouteOrigin::PUSH routes at every covered block boundary, so prefixes
    // computed without Ranvier's involvement (engine restarts, other
    // frontends, replay backfill) become routable. Higher-trust LOCAL routes
    // are never overwritten. max_materialize_tokens bounds per-chain token
    // retention on the subscriber's worker thread; must be
    // <= max_indexed_token_depth.
    //
    // OFF by default since 2026-10-13. Measured on 8×A100 (13B, 20 users, 16
    // prefixes vs a least-loaded router): a Ranvier node starting in front of
    // warm backends replays their history and materializes routes for every
    // prefix head at whichever backend last stored it, before any request is
    // placed; those routes capture the first requests and are learned at full
    // depth, so the homes for the whole run are set by replay order rather
    // than placement. Four such starts regressed P99 by 12-73 points against
    // the stream-off control; with materialization off and the replay still
    // applied (1.6 M ops), three repeats read -13.2 / -10.1 / -12.7% against a
    // control of -12.5%. Opt in where prefixes are computed by other frontends
    // and nothing else will ever learn them.
    bool materialize_routes = false;
    uint32_t max_materialize_tokens = 128;

    // Sequence-gap replay (vLLM's optional ROUTER replay socket; per-backend
    // opt-in via kv_events_replay_port / the replay-port annotation). On a
    // forward gap the subscriber recovers the missed batches instead of
    // resetting; replay_on_connect additionally backfills the publisher's
    // buffered history on subscribe — the cold-start path for a restarted
    // Ranvier in front of warm backends.
    bool replay_on_connect = true;
    uint32_t replay_timeout_ms = 2000;

    // Backend alignment probe (BACKLOG section 30). Each backend with a live
    // stream is asked, once per engine start, whether its POST /tokenize agrees
    // with Ranvier's routing tokens for a fixed conversation.
    //   quarantine (default): a misaligned backend's stream stops vouching for
    //     anything (not fresh, never a holder, absence never an eviction), so
    //     the backend gets stream-off routing until a later probe passes;
    //   warn: probe and log, routing unchanged;
    //   off: no probe.
    std::string alignment_probe = "quarantine";
};

// Static-config backend declaration.
//
// For backends that don't fit the K8s / local-discovery / admin-API
// model — chiefly Cerebras and other OpenAI-compatible remote APIs that
// need an API key. Entries are registered at startup after persistence
// replay (so static config wins on ID collision) and are NOT round-
// tripped through SQLite: env-var-only credential resolution keeps
// plain-text secrets out of the database. Hand-edit the YAML to add /
// remove static backends.
struct StaticBackendConfig {
    BackendId id = 0;                              // Stable identifier
    std::string host;                              // IP or hostname (resolved at startup)
    uint16_t port = 443;                           // Defaults to HTTPS (Cerebras-shaped)
    uint32_t weight = 100;
    uint32_t priority = 0;
    double compression_ratio = 1.0;
    BackendType type = BackendType::VLLM;
    // Optional name of an environment variable whose value Ranvier
    // forwards as `Authorization: Bearer <value>` on every proxied
    // request to this backend. Treated as a credential boundary —
    // never logged, never persisted. The env-var name itself (not the
    // value) is what lives in this struct.
    std::string api_key_env;

    // Telemetry-sink bucket labels (operator-set; both default to
    // "unspecified" so the dimension degrades gracefully when unlabelled).
    // Read by `TelemetryService::record_outcome` at request completion to
    // bucket aggregate routing/cache metrics. NOT content — both are coarse
    // operator-controlled labels. See `src/telemetry_schema.hpp`. (The
    // engine-class bucket dimension is taken from `type` above, not here.)
    HardwareLabel hardware_label = HardwareLabel::UNSPECIFIED;
    std::string   model_family;   // empty → "unspecified" at recording time

    // Hardware-tier / cost-aware routing (both optional; unset keeps today's
    // routing exactly). `gpu_tier` is a coarse informational label (e.g.
    // "h100", "a10g") surfaced in routing logs; `cost_per_hour` is the
    // operator's hourly price for the backend, in whatever currency unit the
    // fleet uses consistently. When two or more live backends carry
    // cost_per_hour > 0, cache-MISS traffic prefers the cheapest priced one;
    // cache-HIT traffic stays on the cache-warm backend regardless of cost
    // (recompute cost dominates the hardware saving).
    std::string gpu_tier;
    double cost_per_hour = 0.0;   // 0.0 = unset (backend never priced-compared)

    // Operator-declared number of GPUs this single IP:Port endpoint represents:
    // 1 GPU, N GPUs (tensor-parallel), a fractional MIG slice, or several
    // co-located models. Observe-only — it never feeds routing or any
    // cost-based decision; it exists so capacity-normalized views ("requests
    // per GPU", "utilization per GPU") are computable. Must be finite and > 0;
    // 1.0 is the default (one GPU per endpoint).
    double gpu_count = 1.0;

    // Disaggregated pool role: "unified" (default) | "prefill" | "decode".
    // DECODE pools are affinity-only routing targets — they never receive
    // fresh-miss or diverted traffic (see PoolRole in types.hpp). Validated
    // by RanvierConfig::validate(); parsed to the enum at registration.
    std::string pool_role = "unified";

    // Native KV-event stream port on this backend's host (vLLM
    // --kv-events-config zmq publisher). 0 = not subscribed (the default;
    // the backend keeps probabilistic residency). Only meaningful when
    // kv_events.enabled and the build has WITH_KV_EVENTS=ON.
    uint16_t kv_events_port = 0;

    // Port of the publisher's optional replay ROUTER socket (vLLM
    // replay_endpoint). 0 = no replay: sequence gaps reset native state.
    // Requires kv_events_port to be set (validated).
    uint16_t kv_events_replay_port = 0;
};

struct StaticBackendsConfig {
    // Rule #4: cap the YAML list. 64 is well above the realistic
    // ceiling for hand-curated static backends; auto-discovered fleets
    // use the K8s / local-discovery paths instead.
    static constexpr size_t MAX_STATIC_BACKENDS = 64;
    std::vector<StaticBackendConfig> entries;
};

// =============================================================================
// Per-API-Key Attribution Configuration
// =============================================================================

// Attribution configuration for per-API-key observability and historical
// reporting. See docs/architecture/per-api-key-attribution.md.
//
// Scope: parse-only attribution. Does not enforce data-plane authentication.
// Requests that arrive without a valid Authorization header are still served;
// they simply attribute to the "_unauthenticated" sentinel label.
struct AttributionConfig {
    // Maximum distinct api_key label values per shard before new keys collapse
    // to the "_overflow" sentinel. Bounds Prometheus cardinality (Hard Rule #4).
    // Default 256 is conservative: 256 keys * ~10 series * shards stays well
    // under typical Prometheus active-series budgets.
    uint32_t max_label_cardinality = 256;

    // Gate the request_attribution SQLite table and per-request enqueue.
    // When false, no per-request rows are persisted; metric labels are still
    // recorded.
    bool persistence_enabled = true;

    // Bound on the new SQLite table. When row count exceeds this, the
    // persistence worker prunes oldest rows by id.
    uint32_t max_request_rows = 1000000;

    // Bound on the GET /admin/keys/usage query window.
    uint32_t admin_query_max_window_hours = 168;  // 7 days

    // Bound on rows materialised for a single /admin/keys/usage query
    // (memory-bound for in-memory percentile computation).
    uint32_t admin_query_max_rows = 100000;
};

// =============================================================================
// Top-Level Configuration
// =============================================================================

// Top-level configuration
struct RanvierConfig {
    ServerConfig server;
    DatabaseConfig database;
    HealthConfig health;
    PoolConfig pool;
    RoutingConfig routing;
    TimeoutConfig timeouts;
    AssetsConfig assets;
    TlsConfig tls;
    AuthConfig auth;
    MetricsConfig metrics;
    RateLimitConfig rate_limit;
    RetryConfig retry;
    CircuitBreakerConfig circuit_breaker;
    ShutdownConfig shutdown;
    BackpressureConfig backpressure;
    ClusterConfig cluster;
    K8sDiscoveryConfig k8s_discovery;
    TelemetryConfig telemetry;
    // Pluggable telemetry sink for aggregate routing/cache metrics export.
    // DISTINCT from `telemetry` above (which is OpenTelemetry tracing). Off
    // by default. See config_infra.hpp for the struct and src/telemetry_sink.hpp
    // for the sink contract.
    TelemetrySinkConfig telemetry_sink;
    // Pluggable per-request usage-event sink for external metering / billing /
    // attribution backends. DISTINCT from `telemetry_sink` (aggregate metrics)
    // and `telemetry` (tracing). Off by default. See config_infra.hpp for the
    // struct and src/usage_ledger_sink.hpp for the sink contract.
    UsageLedgerConfig usage_ledger;
    // Optional pluggable source of route-scorer weights, supplied at runtime
    // from an external policy service and consulted OFF the request path.
    // DISTINCT from `routing.scoring.*` (the static baseline). Off by default.
    // See config_infra.hpp for the struct and src/routing_weights_provider.hpp
    // for the provider contract.
    RoutingWeightsProviderConfig routing_weights_provider;
    // GIE Endpoint-Picker (EPP) ext_proc gRPC compatibility mode. Off by
    // default; compiled only when WITH_GIE_EPP=ON. See config_infra.hpp for the
    // struct and src/gie_epp_server.hpp for the server.
    GieEppConfig gie_epp;
    LoadBalancingConfig load_balancing;
    CostEstimationConfig cost_estimation;
    PriorityTierConfig priority_tier;
    IntentClassificationConfig intent_classification;
    LocalModeConfig local_mode;
    AgentRegistryConfig agent_registry;
    DashboardConfig dashboard;
    CacheEventsConfig cache_events;
    KvEventsConfig kv_events;
    AttributionConfig attribution;
    StaticBackendsConfig backends;

    // Load configuration from YAML file (blocking - use only before reactor starts).
    // For the on-reactor hot-reload path, see `load_config_async()` declared in
    // config_loader_async.hpp; both paths share `load_from_string()` below.
    static RanvierConfig load(const std::string& config_path);

    // Parse a YAML config from an in-memory string.
    // Used by both the sync `load()` path and the async DMA-read path.
    // Throws std::runtime_error on malformed YAML; applies env overrides on success.
    static RanvierConfig load_from_string(const std::string& yaml_text);

    // Load with defaults (no file)
    static RanvierConfig defaults();

    // Validate configuration, returns error message if invalid, nullopt if valid
    static std::optional<std::string> validate(const RanvierConfig& config);

    // With kv_events on, the native index can only answer for a request when
    // Ranvier tokenizes exactly as the backend does (BACKLOG section 29).
    // Returns the startup warning when the config cannot be aligned with any
    // templated chat model: chat_template_format "none", or the bundled GPT-2
    // tokenizer. A warning, not a validation error: the heuristic can be wrong,
    // and the per-backend alignment probe (kv_events.alignment_probe) checks
    // the real thing and quarantines a misaligned stream.
    static std::optional<std::string> kv_events_alignment_warning(const RanvierConfig& config);

private:
    // Apply environment variable overrides
    void apply_env_overrides();

    // Helper to get env var as optional string
    static std::optional<std::string> get_env(const char* name);

    // Helper to parse numeric env vars
    template<typename T>
    static std::optional<T> get_env_as(const char* name);
};

}  // namespace ranvier
