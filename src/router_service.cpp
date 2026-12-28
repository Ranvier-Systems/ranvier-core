#include "router_service.hpp"
#include "gossip_service.hpp"
#include "gpu_seconds_accounting.hpp"
#include "logging.hpp"
#include "metrics_service.hpp"
#include "node_slab.hpp"
#include "parse_utils.hpp"
#include "reactor_shard_count.hpp"
#include "route_scorer.hpp"
#include "stream_summary.hpp"
#include "telemetry_schema.hpp"  // HotPrefixWindow / HotPrefixEntry
#include "telemetry_service.hpp"  // BACKLOG §21 P2: shard-0 cache-topology index feeds

#include <seastar/core/coroutine.hh>
#include <seastar/core/smp.hh>
#include <seastar/coroutine/maybe_yield.hh>
#include <seastar/core/sharded.hh>
#include <seastar/core/loop.hh>
#include <seastar/core/do_with.hh>
#include <seastar/core/metrics.hh>
#include <seastar/core/when_all.hh>
#include <boost/range/irange.hpp>
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

// ============================================================================
// RouterService: Central Routing Orchestration
// ============================================================================
//
// This file is the #2 load-bearing file in the codebase (per Strategic Assessment).
// It orchestrates all routing decisions and manages cross-shard state propagation.
//
// HARD RULES APPLICABLE TO THIS FILE:
// ───────────────────────────────────────────────────────────────────────────────
//
// Rule #1 (No Blocking on Hot Path):
//   - route_request(), get_backend_for_prefix(), lookup() are HOT PATH functions
//   - They run on every incoming request and MUST be lock-free
//   - Use only thread_local g_shard_state (no cross-shard access on hot path)
//   - All data structures are lock-free (absl::flat_hash_*, RadixTree)
//
// Rule #5 (Timer Ownership):
//   - _ttl_timer, _batch_flush_timer, _draining_reaper_timer capture `this`
//   - stop() MUST cancel all timers before member destruction
//   - Timer callbacks check g_shard_state != nullptr as defense-in-depth
//
// Rule #6 (Metrics Deregistration):
//   - Metrics lambdas capture `this` and access g_shard_state
//   - stop() calls _metrics.clear() FIRST, before any other cleanup
//   - This prevents Prometheus scrapes during shutdown
//
// Rule #14 (Cross-Shard Dispatch):
//   - flush_local_route_batch(), flush_route_batch() broadcast to all shards
//   - learn_route_global() buffers locally; flush broadcasts in batches
//   - Uses foreign_ptr pattern: wrap in foreign_ptr → submit_to → local copy
//   - NEVER move heap-owning types directly across shards
//
// See .dev-context/claude-context.md for full Hard Rules documentation.
// ============================================================================

namespace ranvier {

// Backend info including weight, priority, draining state, and load tracking
struct BackendInfo {
    seastar::socket_address addr;
    uint32_t weight = 100;
    uint32_t priority = 0;
    bool is_draining = false;
    std::chrono::steady_clock::time_point drain_start_time;

    // Whether this backend supports vLLM's prompt_token_ids field.
    // When false, token IDs are stripped from forwarded requests to avoid
    // 400 rejections from backends that don't recognize the field (e.g., Ollama).
    // Default true for backward compatibility with existing vLLM deployments.
    bool supports_token_ids = true;

    // Load tracking: in-flight requests to this backend.
    // Shard-local only — BackendInfo lives in thread_local ShardLocalState,
    // accessed exclusively from one reactor thread.  No atomic needed.
    uint64_t active_requests = 0;

    // Cost tracking: sum of estimated_cost_units for in-flight requests.
    // Shard-local, same as active_requests — no atomics needed.
    double current_cost_budget = 0.0;

    // KV-cache compression ratio (>= 1.0). A backend with 6x compression
    // has 6x effective cache capacity. Default 1.0 (no compression).
    // Set via per-backend config or admin API. Technology-agnostic.
    double compression_ratio = 1.0;

    // Per-backend engine class. Default VLLM preserves existing behaviour
    // for all callers that haven't been threaded through with the type.
    // See BACKLOG §19 for the heterogeneous-fleet design.
    BackendType type = BackendType::VLLM;

    // Telemetry-sink labels (operator-set; default to UNSPECIFIED / "").
    // Written via set_backend_labels_global; read shard-locally by
    // telemetry_labels(). NOT content — both are coarse operator-controlled
    // labels. See src/telemetry_schema.hpp. (The engine-class bucket dimension
    // is read straight from `type` above, not stored here.)
    HardwareLabel hardware_label = HardwareLabel::UNSPECIFIED;
    std::string   model_family;

    // Hardware-tier / cost fields (operator-set; default unset). gpu_tier is
    // a coarse informational label ("h100", "a10g") surfaced in routing logs;
    // cost_per_hour > 0 opts the backend into the cache-miss hardware-price
    // term of the unified route score. 0.0 means unpriced: never
    // preferred, never diverted from. Written via
    // set_backend_hardware_cost_global; like the telemetry labels above,
    // re-registration resets both to defaults.
    std::string gpu_tier;
    double      cost_per_hour = 0.0;

    // Operator-declared GPU count for this endpoint (tensor-parallel size, MIG
    // fraction, or co-located models). Observe-only: surfaced via the
    // backend_gpu_count gauge so capacity-normalized views are computable; it
    // never participates in routing or cost decisions. Written via
    // set_backend_gpu_count_global; re-registration resets it to 1.0.
    double      gpu_count = 1.0;

    // Capacity-weighted uptime accounting (observe-only; backs the
    // backend_gpu_seconds_total counter). gpu_count integrated over the time
    // this backend has been live. `accumulated_gpu_seconds` holds all finalized
    // segments; the in-progress segment (gpu_count x time since
    // `gpu_seconds_segment_start`) is added read-only at scrape time and folded
    // into the accumulator at each liveness / gpu_count transition. steady_clock
    // only — durations must never come from a wall clock. Reset wholesale on
    // re-registration, exactly like gpu_count above (fresh backend = fresh
    // accumulation); the start is stamped by register_backend_global.
    double      accumulated_gpu_seconds = 0.0;
    std::chrono::steady_clock::time_point gpu_seconds_segment_start{};
    bool        gpu_seconds_live = false;

    // Disaggregated pool role (BACKLOG §20.1 P0.3). Routing-critical, so it
    // is part of registration proper — NOT a side-broadcast like the labels
    // above — and therefore survives re-registration with whatever the
    // registration source says. DECODE pools are affinity-only routing
    // targets (see PoolRole in types.hpp for the full contract).
    PoolRole pool_role = PoolRole::UNIFIED;

    BackendInfo() = default;

    BackendInfo(seastar::socket_address addr_, uint32_t weight_, uint32_t priority_,
                bool supports_token_ids_ = true, double compression_ratio_ = 1.0,
                BackendType type_ = BackendType::VLLM,
                PoolRole pool_role_ = PoolRole::UNIFIED)
        : addr(std::move(addr_))
        , weight(weight_)
        , priority(priority_)
        , supports_token_ids(supports_token_ids_)
        , compression_ratio(compression_ratio_)
        , type(type_)
        , pool_role(pool_role_) {}
};

// ============================================================================
// ShardLocalState: Unified Per-Shard State
// ============================================================================
//
// Encapsulates all thread-local state for a single shard. This provides:
//   1. Clear lifecycle management - init() in start(), reset() in stop()
//   2. Guaranteed destruction order - tree before slab
//   3. Easy testing - reset_for_testing() clears all state
//   4. Configuration hot-reload via update_config()
//
// Each shard has its own instance, accessed via g_shard_state.
// This follows Seastar's shared-nothing architecture (no locks needed).
//
struct ShardLocalState {
    // ========================================================================
    // Tree State (destruction order: tree before slab)
    // ========================================================================
    std::unique_ptr<NodeSlab> node_slab;  // Destroyed last
    std::unique_ptr<RadixTree> tree;       // Destroyed first

    // ========================================================================
    // Hot-prefix telemetry (BACKLOG §21 P1)
    // ========================================================================
    // Bounded top-K of the most-requested routing prefixes this window, keyed by
    // prefix_hash. Touched on the prefix-routing path only when track_hot_prefixes
    // is set (telemetry sink enabled), so the default path pays a single branch
    // and no hashing. Read + reset each window via snapshot_hot_prefixes().
    bool track_hot_prefixes = false;
    StreamSummary hot_prefixes;  // default capacity (StreamSummary::kDefaultCapacity)

    // ========================================================================
    // Backend Tracking (SIMD-accelerated containers for lock-free lookups)
    // ========================================================================
    absl::flat_hash_map<BackendId, BackendInfo> backends;
    std::vector<BackendId> backend_ids;
    absl::flat_hash_set<BackendId> dead_backends;  // Circuit breaker blacklist

    // Per-backend API key store. Kept separate from BackendInfo so the
    // credential boundary lives in one named place
    // and persistence/admin/discovery paths don't have to thread a
    // credential parameter through. Bounded by MAX_API_KEYS to match
    // HealthService's MAX_TRACKED_BACKENDS posture (Rule #4).
    static constexpr size_t MAX_API_KEYS = 256;
    absl::flat_hash_map<BackendId, std::string> backend_api_keys;

    // ========================================================================
    // Statistics Counters
    // ========================================================================
    struct Stats {
        uint64_t cache_hits = 0;
        uint64_t cache_misses = 0;
        uint64_t routes_evicted = 0;
        uint64_t routes_expired = 0;
        uint64_t cluster_routes_pruned = 0;
        uint64_t radix_tree_lookup_hits = 0;
        uint64_t radix_tree_lookup_misses = 0;
        uint64_t prefix_affinity_routes = 0;
        uint64_t multi_depth_routes_stored = 0;  // Routes stored via multi-depth learning
        // Compaction stats (cumulative since process start)
        uint64_t compaction_nodes_removed = 0;
        uint64_t compaction_nodes_shrunk = 0;
        uint64_t compaction_bytes_reclaimed = 0;
        uint64_t compaction_runs = 0;
        // Load-aware routing stats
        uint64_t load_aware_fallbacks = 0;       // Times we chose non-preferred backend due to load
        uint64_t gpu_load_redirects = 0;         // Times GPU-load-driven redirect occurred
        uint64_t miss_placements_rebalanced = 0; // Misses placed off their hash bucket (miss_placement=least_loaded)
        // Local route batching stats (per-shard)
        uint64_t local_routes_batched = 0;        // Routes added to local buffer
        uint64_t local_batch_flushes = 0;          // Number of local flush operations
        uint64_t local_routes_deduplicated = 0;    // Routes skipped by dedup within batch
        uint64_t routes_deduplicated_pre_buffer = 0; // Routes skipped by ART lookup before buffering
        uint64_t local_routes_dropped_overflow = 0; // Routes dropped due to buffer overflow
        // Cross-shard load sync stats
        uint64_t load_sync_broadcasts = 0;         // Number of load snapshot broadcasts sent
        uint64_t load_sync_snapshots_received = 0; // Number of snapshots received from other shards
        // Cost-based routing stats
        uint64_t cost_redirects = 0;               // Times cost budget changed backend
        uint64_t fast_lane_routes = 0;              // Small requests fast-laned
        uint64_t budget_exhausted = 0;              // No budget available anywhere
        uint64_t cost_reserved_total = 0;           // Total cost reservations made
        uint64_t cost_released_total = 0;           // Total cost releases made
        // Capacity-aware hash fallback stats
        uint64_t headroom_redirects = 0;            // Headroom-influenced diverts: pressure present on a selection that moved off the primary bucket
        // Cache-residency-aware routing stats
        uint64_t residency_downgrades = 0;          // ART hits downgraded due to low gossiped residency
        // Hardware-cost-aware routing stats
        uint64_t hardware_cost_diverts = 0;         // Cache misses diverted to cheaper cost_per_hour backend
        // Pool-role routing stats
        uint64_t pool_role_fallbacks = 0;           // Decisions where only DECODE pools were live and the role filter was waived
        // Native KV-event routing stats
        uint64_t native_ops_applied = 0;            // Translated native ops applied on this shard
        uint64_t native_upserts = 0;                // Index entries added/refreshed from BlockStored
        uint64_t native_removes = 0;                // Index entries removed from BlockRemoved
        uint64_t native_clears = 0;                 // AllBlocksCleared purges
        uint64_t native_resets = 0;                 // Stream faults (gap/decode) dropping verified trust
        uint64_t native_completes = 0;              // Streams marked complete since a known-empty cache (COMPLETE ops)
        uint64_t native_absence_untrusted = 0;      // Fresh-stream ART hits absent from the index on an incomplete stream: probabilistic path used
        uint64_t native_index_overflow = 0;         // Upserts dropped at the per-backend index cap
        uint64_t native_verified_hits = 0;          // ART hits confirmed resident by the native index
        uint64_t native_verified_downgrades = 0;    // ART hits downgraded because the native index lacked the prefix
        uint64_t native_verified_cold_honored = 0;  // Verified-cold ART hits kept on the home (no other verified holder): re-prefill there
        uint64_t native_holder_redirects = 0;       // Verified-cold ART hits served by another verified holder of the same prefix
        uint64_t native_verified_depth_skips = 0;   // Fresh-stream ART hits deeper than the indexed depth: probabilistic path used
        uint64_t native_routing_key_matches = 0;    // Native UPSERTs whose hash is a recent routing key: router and vLLM hash the same tokens (BACKLOG section 29)
        uint64_t replica_dispatches = 0;            // Over-allowance ART hits dispatched to a verified holder other than the home (replication by diversion)
        uint64_t replica_designations = 0;          // Over-allowance ART hits dispatched to the designated replica (no holder under allowance, below the holder cap)
        uint64_t replica_holders_saturated = 0;     // Over-allowance ART hits with the holder cap reached and every holder over allowance: dispatch narrowed to the holders
        uint64_t native_routes_materialized = 0;    // PUSH routes inserted from BlockStored token chains
        uint64_t native_materialize_trust_skips = 0; // Materializations refused by a higher-trust route
        uint64_t remote_routes_trust_refused = 0;    // Gossip REMOTE announcements refused by a higher-trust LOCAL/PUSH route
        uint64_t remote_routes_converged = 0;        // Gossip REMOTE announcements that moved a conflicting route to the lower backend id (miss_placement=least_loaded)
        uint64_t local_routes_converged = 0;         // LOCAL learns dropped at batch flush because a lower backend id already held the prefix (miss_placement=least_loaded)

        void reset() {
            cache_hits = 0;
            cache_misses = 0;
            routes_evicted = 0;
            routes_expired = 0;
            cluster_routes_pruned = 0;
            radix_tree_lookup_hits = 0;
            radix_tree_lookup_misses = 0;
            prefix_affinity_routes = 0;
            multi_depth_routes_stored = 0;
            compaction_nodes_removed = 0;
            compaction_nodes_shrunk = 0;
            compaction_bytes_reclaimed = 0;
            compaction_runs = 0;
            load_aware_fallbacks = 0;
            gpu_load_redirects = 0;
            miss_placements_rebalanced = 0;
            local_routes_batched = 0;
            local_batch_flushes = 0;
            local_routes_deduplicated = 0;
            routes_deduplicated_pre_buffer = 0;
            local_routes_dropped_overflow = 0;
            load_sync_broadcasts = 0;
            load_sync_snapshots_received = 0;
            cost_redirects = 0;
            fast_lane_routes = 0;
            budget_exhausted = 0;
            cost_reserved_total = 0;
            cost_released_total = 0;
            headroom_redirects = 0;
            residency_downgrades = 0;
            hardware_cost_diverts = 0;
            pool_role_fallbacks = 0;
            native_ops_applied = 0;
            native_upserts = 0;
            native_removes = 0;
            native_clears = 0;
            native_resets = 0;
            native_completes = 0;
            native_absence_untrusted = 0;
            native_index_overflow = 0;
            native_verified_hits = 0;
            native_verified_downgrades = 0;
            native_verified_cold_honored = 0;
            native_holder_redirects = 0;
            native_verified_depth_skips = 0;
            native_routing_key_matches = 0;
            replica_dispatches = 0;
            replica_designations = 0;
            replica_holders_saturated = 0;
            native_routes_materialized = 0;
            native_materialize_trust_skips = 0;
            remote_routes_trust_refused = 0;
            remote_routes_converged = 0;
            local_routes_converged = 0;
        }
    } stats;

    // ========================================================================
    // Configuration (per-shard copy for lock-free access)
    // ========================================================================
    struct Config {
        size_t max_routes = 100000;
        size_t max_route_tokens = 8192;  // Business-level limit on tokens per route
        size_t min_token_length = 4;     // Minimum tokens before a route may exist
        std::chrono::seconds ttl_seconds{3600};
        std::chrono::seconds backend_drain_timeout{60};
        RoutingConfig::RoutingMode routing_mode = RoutingConfig::RoutingMode::PREFIX;
        size_t prefix_token_length = 128;
        uint32_t block_alignment = 16;
        // Load-aware routing configuration (relative threshold)
        bool load_aware_routing = true;           // Enable load-aware backend selection
        double load_imbalance_factor = 2.0;       // Divert when preferred > factor * median load
        uint64_t load_imbalance_floor = 2;        // Additive floor to prevent flapping at low load
        // Hash strategy configuration
        RoutingConfig::HashStrategy hash_strategy = RoutingConfig::HashStrategy::BOUNDED_LOAD;
        double bounded_load_epsilon = 0.25;
        uint64_t p2c_load_bias = 2;
        RoutingConfig::MissPlacement miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;  // mirrors RoutingConfig (default since 2026-10-05)
        // Cross-shard load sync configuration
        bool cross_shard_load_sync = true;   // mirrors RoutingConfig (default on since 2026-10-05)
        std::chrono::milliseconds cross_shard_load_sync_interval{100};
        // GPU load integration (vLLM-aware routing)
        double gpu_load_weight = 0.0;   // mirrors RoutingConfig (default 0 since 2026-10-05)
        std::chrono::seconds gpu_load_cache_ttl{30};
        // Cost-based routing configuration
        bool cost_routing_enabled = false;
        double cost_routing_max_cost = 10000.0;
        double cost_routing_small_threshold = 500.0;
        bool cost_routing_fast_lane = true;
        double cost_routing_imbalance_factor = 2.0;
        // Capacity-aware hash fallback
        double capacity_headroom_weight = 0.0;   // mirrors RoutingConfig (default 0 since 2026-10-05)
        // Compression-aware route TTL
        double max_ttl_multiplier = 4.0;
        // Cache-residency-aware routing: minimum gossiped residency below which
        // an ART prefix hit is treated as a likely miss. 0.0 disables.
        double cache_residency_threshold = 0.2;
        // Unified route scoring weights (neutral defaults = pre-scorer behavior)
        ScoringWeights scoring;
        // Routing-side half of the kv_events feature: how long an applied
        // native op / ALIVE heartbeat keeps a backend's verified-residency
        // trust. Operator-facing key lives in the kv_events: YAML section.
        std::chrono::seconds kv_residency_freshness_ttl{300};
        // Depth the native index tracks (kv_events.max_indexed_token_depth);
        // verified residency is undefined for routing depths beyond it.
        uint32_t kv_native_indexed_depth = 2048;
        // Replication by diversion holder cap (routing.replication.max_holders);
        // 0 = off, 1 = holder-aware dispatch only, >= 2 = designation + cap.
        uint32_t replication_max_holders = 0;
    } config;

    // ========================================================================
    // Random Number Generator (seeded per-shard for deterministic testing)
    // ========================================================================
    std::mt19937 rng;

    // ========================================================================
    // Callbacks (shard-local, set by owning service)
    // ========================================================================
    std::function<void(BackendId)> circuit_cleanup_callback;

    // ========================================================================
    // Local Route Batching (shard-local, no cross-shard access on enqueue)
    // ========================================================================
    // Buffer for locally-learned routes pending batch broadcast.
    // Each shard accumulates routes independently; only the flush broadcasts
    // cross-shard, amortizing O(shards) SMP messages across the batch.
    std::vector<PendingLocalRoute> pending_local_routes;

    // Per-shard timer that flushes the local route buffer periodically
    seastar::timer<> local_flush_timer;

    // Per-shard gate for local flush timer callbacks (Rule #5)
    // stop_local_batch_timer() closes the gate before cancelling the timer
    seastar::gate local_flush_gate;

    // Gossip pointer (set on shard 0 only; nullptr on other shards)
    // Used by flush_local_route_batch() to broadcast routes to cluster peers
    GossipService* gossip_ptr = nullptr;

    // Whether gossip is enabled (set on all shards during init for fast checks)
    bool gossip_enabled = false;

    // Cluster-wide fail-open posture, mirrored onto every shard by
    // broadcast_fail_open() on quorum transitions (finding I-6). Read shard-locally
    // by route_request() so all shards adopt availability-first random routing
    // together during split-brain — no cross-shard read on the hot path (Rule #1).
    bool fail_open_active = false;

    // TelemetryService pointer (set on shard 0 only; nullptr elsewhere — same
    // shard-0-only shape as gossip_ptr above). BACKLOG §21 P2: the gossip
    // hot-prefix-digest callback and the peer-death prune hook feed the shard-0
    // cache-topology index through this handle.
    TelemetryService* telemetry_ptr = nullptr;

    // ========================================================================
    // GPU Load Cache (per-shard, broadcast from shard 0 by HealthService)
    // ========================================================================
    // Caches vLLM GPU load scores (0.0–1.0) from HealthService for use in
    // routing decisions on all shards. HealthService runs on shard 0 only;
    // broadcast_gpu_load() distributes scores to all shards after each scrape.
    // Hot-path reads are shard-local only (Rule #1).
    struct GpuLoadCache {
        absl::flat_hash_map<BackendId, double> scores;  // BackendId → load_score (0.0–1.0)
        std::chrono::steady_clock::time_point updated_at;
        static constexpr size_t MAX_ENTRIES = 256;       // Hard Rule #4
    } gpu_load_cache;

    // ========================================================================
    // Cache Headroom Cache (per-shard, broadcast from shard 0 by HealthService)
    // ========================================================================
    // Caches per-backend effective cache pressure (0.0–1.0) for capacity-aware
    // hash fallback. Higher values mean more cache fullness (less headroom).
    // broadcast_cache_headroom() distributes values to all shards after scrape.
    // Hot-path reads are shard-local only (Rule #1).
    struct CacheHeadroomCache {
        absl::flat_hash_map<BackendId, double> pressure;  // BackendId → effective_cache_pressure (0.0–1.0)
        std::chrono::steady_clock::time_point updated_at;
        static constexpr size_t MAX_ENTRIES = 256;         // Hard Rule #4
    } cache_headroom_cache;

    // ========================================================================
    // Cache Residency Cache (per-shard; sourced from gossiped CACHE_STATE)
    // ========================================================================
    // Per-backend estimated prefix retention (0.0–1.0): the probability that a
    // previously-cached prefix still resides in that backend's KV cache. Higher
    // means more likely resident. Populated from CACHE_STATE gossip packets
    // (peer-reported) and from the local node's own vLLM scrape, distributed to
    // all shards by broadcast_cache_state_global(). Read on the routing hot path
    // to decide whether an ART prefix hit is still worth honoring.
    //
    // Freshness is tracked PER ENTRY (not map-global like the GPU/headroom
    // caches): residency is fed by multiple independent sources — this node's
    // own scrape and any number of gossiping peers — each touching a different
    // subset of backends. A map-global timestamp with wholesale clear would let
    // the local scrape wipe peer-reported backends (and vice versa). Per-entry
    // upsert with per-entry staleness keeps every source's latest value alive
    // until it ages out on its own. Hot-path reads are shard-local (Rule #1).
    // Transient — never persisted.
    struct ResidencyEntry {
        double residency = 0.0;                            // residency_weight (0.0–1.0)
        std::chrono::steady_clock::time_point updated_at;
    };
    struct ResidencyCache {
        absl::flat_hash_map<BackendId, ResidencyEntry> entries;
        static constexpr size_t MAX_ENTRIES = 256;         // Hard Rule #4
    } residency_cache;

    // ========================================================================
    // Routing-Score Weight Overrides (per-shard; from an optional provider)
    // ========================================================================
    // Provider-supplied route-scorer weights, published off the request path by
    // RouterService::broadcast_routing_weights_overrides() via whole-map-replace
    // (same shard-0 → all-shards idiom as the GPU/headroom caches). Keyed on the
    // anchor backend's operator labels, which the scorer resolves in one shard-
    // local lookup at scoring time. EMPTY in the stock build (no provider
    // configured) — the scorer then reads config.scoring unchanged, so routing
    // is identical to config-only, bit-for-bit (the safe-default guarantee).
    // Bounded (Rule #4). Transient — never persisted.
    RoutingWeightsSnapshot scoring_weights_overrides;
    static constexpr size_t MAX_WEIGHT_OVERRIDES = 512;

    // Upsert one backend's residency on THIS shard (shard-local, lock-free).
    // Bounded by MAX_ENTRIES; an update to an already-tracked backend always
    // succeeds (refreshes value + timestamp) even at capacity. When inserting a
    // NEW backend at capacity, evict the stalest entry (oldest updated_at) to
    // make room — without this, residency is upsert-only (no wholesale clear
    // like the GPU/headroom caches), so dead-backend entries would accumulate
    // under churn and permanently block new backends from being tracked.
    void apply_residency(BackendId id, double residency_weight) {
        auto& cache = residency_cache;
        auto it = cache.entries.find(id);
        if (it == cache.entries.end()) {
            if (cache.entries.size() >= ResidencyCache::MAX_ENTRIES) {
                // Capacity-hit path only (rare). O(n), n <= 256 — well under the
                // reactor-stall threshold, no yield needed.
                auto stalest = cache.entries.begin();
                for (auto cur = cache.entries.begin(); cur != cache.entries.end(); ++cur) {
                    if (cur->second.updated_at < stalest->second.updated_at) {
                        stalest = cur;
                    }
                }
                cache.entries.erase(stalest);
            }
            it = cache.entries.emplace(id, ResidencyEntry{}).first;
        }
        it->second.residency = residency_weight;
        it->second.updated_at = std::chrono::steady_clock::now();
    }

    // ========================================================================
    // Native KV-Event State (per-shard; fed by the KV-event subscriber)
    // ========================================================================
    // `fresh` tracks per-backend stream liveness: a backend is trusted for
    // VERIFIED residency only while ops/heartbeats arrived within the
    // configured TTL — otherwise routing falls back to the probabilistic
    // gossip signal. `index_entries` counts this shard's prefix_hash_index
    // entries created per backend so native upserts stay bounded even if the
    // worker-side ledger cap is ever bypassed (Rule #4 defense in depth;
    // the ledger's caps are the authoritative bound).
    //
    // `complete` is the second, narrower trust: backends whose stream has been
    // seen in full since a known-empty cache (COMPLETE: a backfill or live frame
    // from publisher sequence 0; CLEAR: AllBlocksCleared). Freshness alone only
    // proves the subscription is alive, and ALIVE heartbeats keep it alive
    // regardless of what the index is missing, so a fresh backend's PRESENCE in
    // the index is trusted but its ABSENCE is "evicted" only while it is also
    // complete. RESET revokes completeness; only COMPLETE or CLEAR restore it.
    struct NativeKvState {
        absl::flat_hash_map<BackendId, std::chrono::steady_clock::time_point> fresh;
        absl::flat_hash_set<BackendId> complete;  // bounded by MAX_BACKENDS (Rule #4)
        // Times each backend was marked complete; the alignment probe re-runs
        // when it changes (BACKLOG section 30). Bounded by MAX_BACKENDS (Rule #4).
        absl::flat_hash_map<BackendId, uint64_t> complete_epoch;
        // Alignment probe verdicts (BACKLOG section 30), the same on every
        // shard. Bounded by MAX_BACKENDS (Rule #4).
        absl::flat_hash_map<BackendId, RouterService::NativeAlignmentState> alignment;
        absl::flat_hash_map<BackendId, uint32_t> index_entries;
        static constexpr size_t MAX_BACKENDS = 256;               // Hard Rule #4
        static constexpr uint32_t MAX_ENTRIES_PER_BACKEND = 65536; // Hard Rule #4
    } native_kv;

    // True while the subscription delivers: an op or heartbeat within the TTL.
    bool native_stream_live(BackendId id) const {
        auto it = native_kv.fresh.find(id);
        if (it == native_kv.fresh.end()) return false;
        return std::chrono::steady_clock::now() - it->second
                   <= config.kv_residency_freshness_ttl;
    }

    // Quarantined by the alignment probe (BACKLOG section 30): its keys never
    // match a routing key, so nothing it says (presence or absence) counts.
    bool native_quarantined(BackendId id) const {
        auto it = native_kv.alignment.find(id);
        return it != native_kv.alignment.end() && it->second.quarantined;
    }

    // True while the backend's native stream is fresh enough that absence
    // from prefix_hash_index means "verified evicted" rather than "unknown",
    // and the stream is not quarantined. Every routing reader goes through here.
    bool native_residency_fresh(BackendId id) const {
        return native_stream_live(id) && !native_quarantined(id);
    }

    void touch_native_fresh(BackendId id) {
        if (!native_kv.fresh.contains(id) &&
            native_kv.fresh.size() >= NativeKvState::MAX_BACKENDS) {
            return;  // bounded; an untracked backend simply stays unverified
        }
        native_kv.fresh[id] = std::chrono::steady_clock::now();
    }

    // True when absence from prefix_hash_index may be read as "verified
    // evicted": the stream is fresh AND complete since a known-empty cache.
    bool native_absence_trusted(BackendId id) const {
        return native_residency_fresh(id) && native_kv.complete.contains(id);
    }

    // Rule #4: holder scans write into a fixed buffer sized by the live-set
    // bound (LocalDiscovery::MAX_KNOWN_BACKENDS); no allocation per request.
    static constexpr size_t MAX_VERIFIED_HOLDERS = 64;
    using VerifiedHolders = std::array<BackendId, MAX_VERIFIED_HOLDERS>;

    // Backends other than `exclude` that are live, role-eligible, and shown
    // holding `hash` by prefix_hash_index on a fresh native stream of their
    // own. The freshness check is what makes an entry a stored block: route
    // learning writes the same index, so an entry for a backend without fresh
    // trust may be a learned-route claim. Writes up to out.size() ids in index
    // order and returns the count; callers that pick one order by their own
    // keys. Rule #17: bounded by the per-hash holder set x the live set.
    size_t verified_holders_of(uint64_t hash, const std::vector<BackendId>& live_backends,
                               BackendId exclude, VerifiedHolders& out) const {
        auto it = prefix_hash_index.find(hash);
        if (it == prefix_hash_index.end()) return 0;
        size_t count = 0;
        for (BackendId cand : it->second) {
            if (count == out.size()) break;
            if (cand == exclude) continue;
            if (std::find(live_backends.begin(), live_backends.end(), cand) ==
                live_backends.end()) continue;
            if (!role_eligible(cand)) continue;
            if (!native_residency_fresh(cand)) continue;
            out[count++] = cand;
        }
        return count;
    }

    // Key-space self-check (BACKLOG section 29). The native index answers for a
    // request only when Ranvier hashes the same token ids vLLM stores; with a
    // different tokenizer or chat template every stream key is disjoint from
    // every routing key and the verified signals silently read learned-route
    // entries instead. These are the last kRecentRoutingKeys distinct routing
    // hashes looked up with the stream on; a native UPSERT landing on one is
    // the proof of alignment. Rule #4: fixed ring, linear scan (64 compares).
    static constexpr size_t kRecentRoutingKeys = 64;
    struct RecentRoutingKeys {
        std::array<uint64_t, kRecentRoutingKeys> hashes{};
        size_t size = 0;
        size_t next = 0;

        bool contains(uint64_t hash) const {
            for (size_t i = 0; i < size; ++i) {
                if (hashes[i] == hash) return true;
            }
            return false;
        }

        void note(uint64_t hash) {
            if (contains(hash)) return;
            hashes[next] = hash;
            next = (next + 1) % kRecentRoutingKeys;
            if (size < kRecentRoutingKeys) ++size;
        }
    } recent_routing_keys;
    bool routing_key_mismatch_warned = false;

    // Only keys the index could hold: stream on and within the indexed depth.
    void note_routing_key(uint64_t hash, size_t prefix_len) {
        if (config.kv_residency_freshness_ttl.count() == 0) return;
        if (prefix_len > config.kv_native_indexed_depth) return;
        recent_routing_keys.note(hash);
    }

    void mark_native_complete(BackendId id) {
        if (!native_kv.complete.contains(id) &&
            native_kv.complete.size() >= NativeKvState::MAX_BACKENDS) {
            return;  // bounded; an untracked backend keeps absence untrusted
        }
        native_kv.complete.insert(id);
        if (native_kv.complete_epoch.contains(id) ||
            native_kv.complete_epoch.size() < NativeKvState::MAX_BACKENDS) {
            native_kv.complete_epoch[id]++;
        }
    }

    // ========================================================================
    // Cross-Shard Load Synchronization
    // ========================================================================
    // Each shard periodically broadcasts its active_requests snapshot to all
    // other shards. This gives routing decisions a global load view, preventing
    // multiple shards from routing to the same "least loaded" backend when they
    // each only see their own shard's counters.
    //
    // Storage: per-source-shard snapshots, indexed by shard_id.
    // On each broadcast, the receiving shard subtracts the old snapshot for the
    // source shard from cross_shard_load, stores the new snapshot, and adds the
    // new values — an incremental O(backends) update instead of a full O(shards
    // * backends) recomputation.
    //
    // cross_shard_load[backend_id] = sum of active_requests from ALL OTHER shards
    // This is added to the local active_requests in get_backend_load() to give
    // a global estimate.

    // Per-source-shard load snapshots: shard_load_snapshots[source_shard][backend_id] = active_requests
    // Outer vector sized to smp::count during init; inner maps updated on each broadcast.
    std::vector<absl::flat_hash_map<BackendId, uint64_t>> shard_load_snapshots;

    // Aggregated cross-shard load: sum of all other shards' active_requests per backend.
    // Updated incrementally on each snapshot receive (subtract old, add new).
    absl::flat_hash_map<BackendId, uint64_t> cross_shard_load;

    // Per-shard timer that broadcasts load snapshots periodically
    seastar::timer<> load_sync_timer;

    // Per-shard gate for load sync timer callbacks (Rule #5)
    seastar::gate load_sync_gate;

    // ========================================================================
    // Cache Event State (Push-Based Cache Eviction Notifications)
    // ========================================================================
    // Reverse map: prefix_hash → set of BackendIds that have that prefix cached.
    // Two producers, one hash identity (invariant R2): route learning hashes at
    // the route's stored effective-boundary depth, native KV UPSERT/REMOVE at
    // ledger block boundaries — both match the depths routing lookups compute.
    // Bound (Rule #4): ttl_cleanup_on_shard phase 3 rebuilds this every TTL
    // cycle from live tree routes plus fresh-native-stream entries (invariant
    // R1), so membership tracks live routing state — ≤ route_count learned
    // hashes + MAX_ENTRIES_PER_BACKEND per fresh backend. Push evictions and
    // native REMOVE/CLEAR/RESET prune point-wise between cycles.
    absl::flat_hash_map<uint64_t, absl::flat_hash_set<BackendId>> prefix_hash_index;

    // Timestamp tracking for conflict resolution: last event timestamp per
    // (prefix_hash, backend_id) pair. Events older than the last state change
    // are discarded (reordering or delayed delivery).
    struct CacheStateTimestamp {
        uint64_t timestamp_ms = 0;
    };
    // Key type for (prefix_hash, backend_id) pairs
    struct PrefixBackendKey {
        uint64_t prefix_hash;
        BackendId backend_id;
        bool operator==(const PrefixBackendKey& o) const {
            return prefix_hash == o.prefix_hash && backend_id == o.backend_id;
        }
        template <typename H>
        friend H AbslHashValue(H h, const PrefixBackendKey& k) {
            return H::combine(std::move(h), k.prefix_hash, k.backend_id);
        }
    };
    absl::flat_hash_map<PrefixBackendKey, CacheStateTimestamp> cache_event_timestamps;
    static constexpr size_t MAX_CACHE_TIMESTAMPS = 100000;  // Rule #4

    // Cache event statistics (shard-local)
    struct CacheEventStats {
        uint64_t events_received = 0;
        uint64_t evictions_applied = 0;
        uint64_t evictions_stale = 0;
        uint64_t evictions_unknown = 0;
        uint64_t auth_failures = 0;
        uint64_t parse_errors = 0;
        uint64_t loads_applied = 0;
        uint64_t loads_ignored_stale = 0;
        uint64_t loads_ignored_unknown = 0;
        uint64_t loads_ignored_different_backend = 0;

        void reset() {
            events_received = 0;
            evictions_applied = 0;
            evictions_stale = 0;
            evictions_unknown = 0;
            auth_failures = 0;
            parse_errors = 0;
            loads_applied = 0;
            loads_ignored_stale = 0;
            loads_ignored_unknown = 0;
            loads_ignored_different_backend = 0;
        }
    } cache_event_stats;

    // ========================================================================
    // Lifecycle Methods
    // ========================================================================

    // Initialize shard state with the given routing configuration.
    // Called once per shard during RouterService::start() / initialize_shards().
    void init(const RoutingConfig& cfg) {
        // Initialize tree state with guaranteed destruction order
        node_slab = std::make_unique<NodeSlab>();
        set_node_slab(node_slab.get());
        tree = std::make_unique<RadixTree>(cfg.block_alignment);

        // Copy configuration for lock-free access
        config.max_routes = cfg.max_routes;
        config.max_route_tokens = cfg.max_route_tokens;
        config.min_token_length = cfg.min_token_length;
        config.ttl_seconds = cfg.ttl_seconds;
        config.backend_drain_timeout = cfg.backend_drain_timeout;
        config.routing_mode = cfg.routing_mode;
        config.prefix_token_length = cfg.prefix_token_length;
        config.block_alignment = cfg.block_alignment;
        // Load-aware routing configuration
        config.load_aware_routing = cfg.load_aware_routing;
        config.load_imbalance_factor = cfg.load_imbalance_factor;
        config.load_imbalance_floor = cfg.load_imbalance_floor;
        // Hash strategy configuration
        config.hash_strategy = cfg.hash_strategy;
        config.bounded_load_epsilon = cfg.bounded_load_epsilon;
        config.p2c_load_bias = cfg.p2c_load_bias;
        config.miss_placement = cfg.miss_placement;
        // Cross-shard load sync configuration
        config.cross_shard_load_sync = cfg.cross_shard_load_sync;
        config.cross_shard_load_sync_interval = cfg.cross_shard_load_sync_interval;
        // GPU load integration
        config.gpu_load_weight = cfg.gpu_load_weight;
        config.gpu_load_cache_ttl = cfg.gpu_load_cache_ttl;
        // Cost-based routing configuration
        config.cost_routing_enabled = cfg.cost_routing.enabled;
        config.cost_routing_max_cost = cfg.cost_routing.max_cost_per_backend;
        config.cost_routing_small_threshold = cfg.cost_routing.small_request_threshold;
        config.cost_routing_fast_lane = cfg.cost_routing.enable_fast_lane;
        config.cost_routing_imbalance_factor = cfg.cost_routing.cost_imbalance_factor;
        // Capacity-aware hash fallback
        config.capacity_headroom_weight = cfg.capacity_headroom_weight;
        // Compression-aware route TTL
        config.max_ttl_multiplier = cfg.max_ttl_multiplier;
        // Cache-residency-aware routing
        config.cache_residency_threshold = cfg.cache_residency_threshold;
        // Unified route scoring weights
        config.scoring = cfg.scoring;
        // Native KV-event verified-residency freshness and indexed depth
        config.kv_residency_freshness_ttl = cfg.kv_residency_freshness_ttl;
        config.kv_native_indexed_depth = cfg.kv_native_indexed_depth;
        // Replication by diversion holder cap
        config.replication_max_holders = cfg.replication_max_holders;

        // Pre-allocate cross-shard load snapshot storage (one entry per shard)
        // Resized to smp::count so we can index by shard_id without bounds checks.
        // Each entry starts empty; populated on first broadcast receive.
        shard_load_snapshots.resize(ranvier::reactor_shard_count());

        // Pre-allocate local route batch buffer to avoid reallocations during operation
        pending_local_routes.reserve(RouteBatchConfig::MAX_BATCH_SIZE);

        // Seed RNG with random device and time for better entropy
        std::random_device rd;
        auto time_seed = std::chrono::high_resolution_clock::now().time_since_epoch().count();
        rng.seed(rd() ^ static_cast<std::mt19937::result_type>(time_seed));
    }

    // Update configuration on hot-reload (called from update_routing_config)
    void update_config(const RoutingConfig& cfg) {
        config.max_routes = cfg.max_routes;
        config.max_route_tokens = cfg.max_route_tokens;
        config.min_token_length = cfg.min_token_length;
        config.ttl_seconds = cfg.ttl_seconds;
        config.backend_drain_timeout = cfg.backend_drain_timeout;
        config.routing_mode = cfg.routing_mode;
        config.prefix_token_length = cfg.prefix_token_length;
        config.block_alignment = cfg.block_alignment;
        // Load-aware routing configuration
        config.load_aware_routing = cfg.load_aware_routing;
        config.load_imbalance_factor = cfg.load_imbalance_factor;
        config.load_imbalance_floor = cfg.load_imbalance_floor;
        // Hash strategy configuration
        config.hash_strategy = cfg.hash_strategy;
        config.bounded_load_epsilon = cfg.bounded_load_epsilon;
        config.p2c_load_bias = cfg.p2c_load_bias;
        config.miss_placement = cfg.miss_placement;
        // Cross-shard load sync configuration
        config.cross_shard_load_sync = cfg.cross_shard_load_sync;
        config.cross_shard_load_sync_interval = cfg.cross_shard_load_sync_interval;
        // GPU load integration
        config.gpu_load_weight = cfg.gpu_load_weight;
        config.gpu_load_cache_ttl = cfg.gpu_load_cache_ttl;
        // Cost-based routing configuration
        config.cost_routing_enabled = cfg.cost_routing.enabled;
        config.cost_routing_max_cost = cfg.cost_routing.max_cost_per_backend;
        config.cost_routing_small_threshold = cfg.cost_routing.small_request_threshold;
        config.cost_routing_fast_lane = cfg.cost_routing.enable_fast_lane;
        config.cost_routing_imbalance_factor = cfg.cost_routing.cost_imbalance_factor;
        // Capacity-aware hash fallback
        config.capacity_headroom_weight = cfg.capacity_headroom_weight;
        // Compression-aware route TTL
        config.max_ttl_multiplier = cfg.max_ttl_multiplier;
        // Cache-residency-aware routing
        config.cache_residency_threshold = cfg.cache_residency_threshold;
        // Unified route scoring weights
        config.scoring = cfg.scoring;
        // Native KV-event verified-residency freshness and indexed depth
        config.kv_residency_freshness_ttl = cfg.kv_residency_freshness_ttl;
        config.kv_native_indexed_depth = cfg.kv_native_indexed_depth;
        // Replication by diversion holder cap
        config.replication_max_holders = cfg.replication_max_holders;
    }

    // Reset all state (for testing or reconfiguration)
    void reset() {
        // Clear tree first (nodes allocated from slab)
        tree.reset();
        set_node_slab(nullptr);
        node_slab.reset();

        // Clear backend tracking
        backends.clear();
        backend_ids.clear();
        dead_backends.clear();

        // Clear local route batch buffer
        pending_local_routes.clear();
        gossip_ptr = nullptr;
        gossip_enabled = false;
        fail_open_active = false;
        telemetry_ptr = nullptr;  // BACKLOG §21 P2 (shard 0 only; harmless elsewhere)

        // Clear GPU load cache
        gpu_load_cache.scores.clear();

        // Clear cache headroom cache
        cache_headroom_cache.pressure.clear();

        // Clear cache residency cache
        residency_cache.entries.clear();

        // Clear provider-supplied route-scorer weight overrides
        scoring_weights_overrides.clear();

        // Clear native KV-event state
        native_kv.fresh.clear();
        native_kv.complete.clear();
        native_kv.index_entries.clear();
        recent_routing_keys = RecentRoutingKeys{};
        routing_key_mismatch_warned = false;

        // Clear cross-shard load sync state
        for (auto& snapshot : shard_load_snapshots) {
            snapshot.clear();
        }
        cross_shard_load.clear();

        // Clear cache event state
        prefix_hash_index.clear();
        cache_event_timestamps.clear();
        cache_event_stats.reset();

        // Reset statistics
        stats.reset();
    }

    // Reset for unit testing - clears all state and optionally reinitializes
    void reset_for_testing(const RoutingConfig* cfg = nullptr) {
        reset();
        if (cfg) {
            init(*cfg);
        }
    }

    // ========================================================================
    // Live Backend Helpers (shared filter: not dead, not missing, not draining)
    // ========================================================================

    // Return sorted vector of live backend IDs.
    // Used by get_backend_for_prefix() and get_backend_by_hash().
    std::vector<BackendId> get_live_backends() const {
        std::vector<BackendId> result;
        for (BackendId id : backend_ids) {
            if (dead_backends.contains(id)) continue;
            auto it = backends.find(id);
            if (it == backends.end()) continue;
            if (it->second.is_draining) continue;
            result.push_back(id);
        }
        std::sort(result.begin(), result.end());
        return result;
    }

    // Return live backends with BackendInfo pointers for weight/priority access.
    // Used by get_random_backend().
    std::vector<std::pair<BackendId, const BackendInfo*>> get_live_backend_infos() const {
        std::vector<std::pair<BackendId, const BackendInfo*>> result;
        for (BackendId id : backend_ids) {
            if (dead_backends.contains(id)) continue;
            auto it = backends.find(id);
            if (it == backends.end()) continue;
            if (it->second.is_draining) continue;
            result.emplace_back(id, &it->second);
        }
        return result;
    }

    // True when this backend may receive non-affinity traffic (fresh misses,
    // dispatch diverts, random/hash selection). DECODE pools are reachable
    // only through an affinity anchor. Unknown ids resolve eligible:
    // registration propagates across shards asynchronously, and dropping a
    // mid-registration backend is worse than briefly treating it as unified
    // (same posture as should_cache_routes_for).
    bool role_eligible(BackendId id) const {
        auto it = backends.find(id);
        return it == backends.end() || it->second.pool_role != PoolRole::DECODE;
    }

    // Destructor ensures proper cleanup order
    ~ShardLocalState() {
        // Explicit destruction order: tree before slab
        tree.reset();
        set_node_slab(nullptr);
        node_slab.reset();
    }
};

// Single thread_local instance per shard
thread_local std::unique_ptr<ShardLocalState> g_shard_state;

// ============================================================================
// Accessor Functions
// ============================================================================

// Get reference to shard state (asserts initialized)
static ShardLocalState& shard_state() {
    assert(g_shard_state && "Shard state not initialized - call init() first");
    return *g_shard_state;
}

// Convenience accessor for RadixTree (returns nullptr if not initialized)
static RadixTree* local_tree() {
    return g_shard_state ? g_shard_state->tree.get() : nullptr;
}

// ============================================================================
// BackendRequestGuard Implementation
// ============================================================================
//
// RAII guard for tracking in-flight requests per backend.
// BackendInfo lives in thread_local ShardLocalState — all access is from a
// single reactor thread, so plain uint64_t is sufficient (no atomic needed).
//

BackendRequestGuard::BackendRequestGuard(BackendId id) : _backend_id(id), _active(false) {
    if (!g_shard_state) {
        return;  // Shard not initialized, guard remains inactive
    }

    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) {
        return;  // Backend not found, guard remains inactive
    }

    ++it->second.active_requests;
    _active = true;
}

BackendRequestGuard::~BackendRequestGuard() {
    if (!_active) {
        return;  // Nothing to decrement
    }

    if (!g_shard_state) {
        return;  // Shard state destroyed (shouldn't happen in normal operation)
    }

    auto it = g_shard_state->backends.find(_backend_id);
    if (it == g_shard_state->backends.end()) {
        return;  // Backend was removed while request was in-flight
    }

    // Guard against underflow: if backend was removed and re-registered while
    // request was in-flight, the counter would be 0.
    if (it->second.active_requests > 0) {
        --it->second.active_requests;
    }
}

BackendRequestGuard::BackendRequestGuard(BackendRequestGuard&& other) noexcept
    : _backend_id(other._backend_id), _active(other._active) {
    // Transfer ownership: source becomes inactive
    other._active = false;
}

BackendRequestGuard& BackendRequestGuard::operator=(BackendRequestGuard&& other) noexcept {
    if (this != &other) {
        // Decrement our current count if active (with underflow guard)
        if (_active && g_shard_state) {
            auto it = g_shard_state->backends.find(_backend_id);
            if (it != g_shard_state->backends.end() && it->second.active_requests > 0) {
                --it->second.active_requests;
            }
        }

        // Take ownership from other
        _backend_id = other._backend_id;
        _active = other._active;
        other._active = false;
    }
    return *this;
}

// ============================================================================
// CostBudgetGuard Implementation
// ============================================================================

CostBudgetGuard::CostBudgetGuard(BackendId id, double cost)
    : _backend_id(id), _cost(cost) {
    if (cost > 0.0 && g_shard_state && g_shard_state->config.cost_routing_enabled) {
        auto it = g_shard_state->backends.find(id);
        if (it != g_shard_state->backends.end()) {
            // Always reserve (symmetric with release). Budget is advisory.
            it->second.current_cost_budget += cost;
            g_shard_state->stats.cost_reserved_total++;
            _active = true;
        }
    }
}

CostBudgetGuard::~CostBudgetGuard() {
    if (_active && g_shard_state) {
        auto it = g_shard_state->backends.find(_backend_id);
        if (it != g_shard_state->backends.end()) {
            it->second.current_cost_budget -= _cost;
            if (it->second.current_cost_budget < 0.0) {
                it->second.current_cost_budget = 0.0;
            }
            g_shard_state->stats.cost_released_total++;
        }
    }
}

CostBudgetGuard::CostBudgetGuard(CostBudgetGuard&& other) noexcept
    : _backend_id(other._backend_id), _cost(other._cost), _active(other._active) {
    other._active = false;
}

CostBudgetGuard& CostBudgetGuard::operator=(CostBudgetGuard&& other) noexcept {
    if (this != &other) {
        // Release current reservation if active
        if (_active && g_shard_state) {
            auto it = g_shard_state->backends.find(_backend_id);
            if (it != g_shard_state->backends.end()) {
                it->second.current_cost_budget -= _cost;
                if (it->second.current_cost_budget < 0.0) {
                    it->second.current_cost_budget = 0.0;
                }
                g_shard_state->stats.cost_released_total++;
            }
        }
        _backend_id = other._backend_id;
        _cost = other._cost;
        _active = other._active;
        other._active = false;
    }
    return *this;
}

// ============================================================================
// Load Tracking Helper Functions
// ============================================================================

// Live routes resident in this shard's ART pinned to backend `id` (BACKLOG §21
// P1). Shard-local, lock-free read; Prometheus sums across shards = cluster
// total. Defined here (not metrics_service) because the ART is shard-local
// router state; mirrors get_backend_load's shard-local accessor pattern.
uint64_t get_resident_routes(BackendId id) {
    if (!g_shard_state || !g_shard_state->tree) {
        return 0;
    }
    const auto& by_backend = g_shard_state->tree->routes_by_backend();
    auto it = by_backend.find(id);
    return it == by_backend.end() ? 0 : static_cast<uint64_t>(it->second);
}

// Live route key length (TokenIds) summed over the routes pinned to backend
// `id` in this shard's ART: the weight least-loaded cache-miss placement
// balances on (RadixTree::route_tokens_by_backend). Shard-local, lock-free
// read; Prometheus sums across shards = cluster total. Exported so a placement
// run can tell an uneven placement (uneven tokens) from a popular prefix (even
// tokens, uneven traffic) — the route COUNT above cannot, because one-off
// prompts are routes too.
uint64_t get_resident_route_tokens(BackendId id) {
    if (!g_shard_state || !g_shard_state->tree) {
        return 0;
    }
    const auto& by_backend = g_shard_state->tree->route_tokens_by_backend();
    auto it = by_backend.find(id);
    return it == by_backend.end() ? 0 : it->second;
}

// Operator-declared GPU count for backend `id` on this shard (observe-only).
// Shard-local, lock-free read; mirrors get_resident_routes. A per-backend
// constant replicated to every shard, so the backend_gpu_count gauge aggregates
// with max/min across shards, never sum. Returns the 1.0 default when the
// backend isn't registered on this shard (matching BackendInfo's default), so
// a missing series never skews a min/max aggregation.
double get_backend_gpu_count(BackendId id) {
    if (!g_shard_state) {
        return 1.0;
    }
    auto it = g_shard_state->backends.find(id);
    return it == g_shard_state->backends.end() ? 1.0 : it->second.gpu_count;
}

// Capacity-weighted uptime for backend `id` on this shard (observe-only):
// gpu_count integrated over live time, in GPU-seconds. Shard-local, lock-free
// read backing the backend_gpu_seconds_total counter. READ-ONLY: it adds the
// in-progress segment without folding it into the stored accumulator or moving
// the segment start, so repeated scrapes never double-count. Like the gpu_count
// gauge this is replicated across shards (every shard sees the same broadcast
// transitions), so aggregate with max/min across shards, never sum. Returns 0
// for an unregistered backend (the series simply disappears on deregistration).
double get_backend_gpu_seconds(BackendId id) {
    if (!g_shard_state) {
        return 0.0;
    }
    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) {
        return 0.0;
    }
    const auto& info = it->second;
    double in_progress_seconds = 0.0;
    if (info.gpu_seconds_live) {
        in_progress_seconds = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - info.gpu_seconds_segment_start).count();
    }
    return gpu_seconds_with_in_progress(info.accumulated_gpu_seconds,
                                        info.gpu_seconds_live,
                                        info.gpu_count,
                                        in_progress_seconds);
}

// Operator-declared GPU hardware tier for backend `id` on this shard
// (observe-only). Shard-local, lock-free read; mirrors get_backend_gpu_count. A
// per-backend constant replicated to every shard, so any shard's value is
// authoritative. Returns "" for an unregistered backend, matching BackendInfo's
// default for a backend registered without a tier — both are "no label".
std::string get_backend_gpu_tier(BackendId id) {
    if (!g_shard_state) {
        return "";
    }
    auto it = g_shard_state->backends.find(id);
    return it == g_shard_state->backends.end() ? std::string() : it->second.gpu_tier;
}

uint64_t get_backend_load(BackendId id) {
    if (!g_shard_state) {
        return 0;
    }

    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) {
        return 0;
    }

    uint64_t local_load = it->second.active_requests;

    // Add cross-shard load hints if sync is enabled.
    // cross_shard_load contains the sum of active_requests from all OTHER shards,
    // giving routing decisions a global view of backend utilization.
    if (g_shard_state->config.cross_shard_load_sync) {
        auto cs_it = g_shard_state->cross_shard_load.find(id);
        if (cs_it != g_shard_state->cross_shard_load.end()) {
            local_load += cs_it->second;
        }
    }

    return local_load;
}

// ============================================================================
// GPU Load Cache Accessors (shard-local, lock-free)
// ============================================================================

// Get cached GPU load score for a backend from the per-shard GPU load cache.
// Returns -1.0 if no valid cached score is available (no metrics, stale cache,
// or backend not found). Staleness threshold is configurable via gpu_load_cache_ttl
// (default 30s, should be ≥2x the health check scrape interval).
//
// Rule #1: Lock-free — shard-local read only, no cross-shard access.
static double get_cached_gpu_load(BackendId id) {
    if (!g_shard_state) return -1.0;
    auto& cache = g_shard_state->gpu_load_cache;

    // Stale check: if cache is older than configured TTL, ignore
    auto age = std::chrono::steady_clock::now() - cache.updated_at;
    if (age > g_shard_state->config.gpu_load_cache_ttl) return -1.0;

    auto it = cache.scores.find(id);
    if (it == cache.scores.end()) return -1.0;
    return it->second;
}

// Compute composite load for a backend, blending shard-local active_requests
// with GPU load score from vLLM metrics (when available).
//
// When vLLM metrics are available:
//   composite = local_active_requests + (gpu_load_score * gpu_load_weight)
// When vLLM metrics are unavailable:
//   composite = local_active_requests (existing behavior, backward compatible)
//
// Returns uint64_t for backward compatibility with existing P2C/bounded-load
// comparisons that use integer load values.
//
// Rule #1: Lock-free — all reads are shard-local plain integers + cache lookup.
uint64_t get_composite_backend_load(BackendId id) {
    uint64_t local_load = get_backend_load(id);

    auto gpu_score = get_cached_gpu_load(id);
    if (gpu_score < 0.0) {
        return local_load;  // No GPU metrics available — fall back to existing behavior
    }

    // Scale GPU score to comparable range with active requests.
    // gpu_load_weight controls the influence of GPU metrics on routing.
    uint64_t gpu_contribution = static_cast<uint64_t>(
        gpu_score * g_shard_state->config.gpu_load_weight);

    return local_load + gpu_contribution;
}

// ============================================================================
// Cache Headroom Accessors (shard-local, lock-free)
// ============================================================================

// Get cached effective cache pressure for a backend from the per-shard cache.
// Returns -1.0 if no valid cached value is available (no metrics, stale cache,
// or backend not found). Uses same staleness threshold as GPU load cache.
//
// Rule #1: Lock-free — shard-local read only, no cross-shard access.
static double get_cached_cache_pressure(BackendId id) {
    if (!g_shard_state) return -1.0;
    auto& cache = g_shard_state->cache_headroom_cache;

    // Stale check: reuse GPU load cache TTL (both are refreshed from same scrape cycle)
    auto age = std::chrono::steady_clock::now() - cache.updated_at;
    if (age > g_shard_state->config.gpu_load_cache_ttl) return -1.0;

    auto it = cache.pressure.find(id);
    if (it == cache.pressure.end()) return -1.0;
    return it->second;
}

// Get cached cache-residency weight (0.0–1.0) for a backend from the per-shard
// residency cache, sourced from gossiped CACHE_STATE packets and the local
// node's own scrape. Returns -1.0 when no usable value is available (no data,
// stale cache, or backend not tracked) — callers treat -1.0 as "no signal,
// honor the route as before". Reuses the GPU-load cache TTL for staleness since
// both are refreshed on the same health-scrape cadence.
//
// Rule #1: Lock-free — shard-local read only, no cross-shard access.
static double get_cached_residency(BackendId id) {
    if (!g_shard_state) return -1.0;
    auto& cache = g_shard_state->residency_cache;

    auto it = cache.entries.find(id);
    if (it == cache.entries.end()) return -1.0;

    // Per-entry staleness: a residency value we haven't refreshed within the
    // cache TTL is no longer trustworthy (the source node may be gone).
    auto age = std::chrono::steady_clock::now() - it->second.updated_at;
    if (age > g_shard_state->config.gpu_load_cache_ttl) return -1.0;

    return it->second.residency;
}

// Compute capacity-adjusted load for a backend, blending composite load with
// a penalty for cache fullness. The penalty scales with estimated request cost:
// large-context requests care more about available cache headroom.
//
//   adjusted = composite_load + capacity_headroom_weight * cache_pressure * (1.0 + cost_scale)
//
// where cost_scale = min(estimated_cost / cost_routing_max_cost, 1.0)
//
// When cache headroom data is unavailable, falls back to composite load.
// When capacity_headroom_weight is 0.0, this equals get_composite_backend_load().
//
// Rule #1: Lock-free — all reads are shard-local.
static uint64_t get_capacity_adjusted_load(BackendId id, double estimated_cost) {
    uint64_t base = get_composite_backend_load(id);

    if (!g_shard_state || g_shard_state->config.capacity_headroom_weight <= 0.0) {
        return base;
    }

    double cache_pressure = get_cached_cache_pressure(id);
    if (cache_pressure < 0.0) return base;  // No headroom data available

    // Scale penalty by request size: larger requests should penalize cache-full
    // backends more aggressively, since they'll generate more KV-cache entries.
    double cost_scale = 0.0;
    if (estimated_cost > 0.0 && g_shard_state->config.cost_routing_max_cost > 0.0) {
        cost_scale = std::min(estimated_cost / g_shard_state->config.cost_routing_max_cost, 1.0);
    }

    double penalty = g_shard_state->config.capacity_headroom_weight
                   * cache_pressure * (1.0 + cost_scale);
    return base + static_cast<uint64_t>(penalty);
}

std::pair<BackendId, uint64_t> get_least_loaded_backend(const std::vector<BackendId>& candidates) {
    if (!g_shard_state || candidates.empty()) {
        return {0, UINT64_MAX};
    }

    BackendId best_id = 0;
    uint64_t best_load = UINT64_MAX;

    for (BackendId id : candidates) {
        auto it = g_shard_state->backends.find(id);
        if (it == g_shard_state->backends.end()) {
            continue;  // Skip unknown backends
        }

        // Skip draining or dead backends
        if (it->second.is_draining) {
            continue;
        }
        if (g_shard_state->dead_backends.contains(id)) {
            continue;
        }

        // Use get_composite_backend_load() which includes cross-shard load hints
        // and GPU load scores (when available) for a global view of utilization.
        uint64_t load = get_composite_backend_load(id);
        if (load < best_load) {
            best_load = load;
            best_id = id;
        }
    }

    return {best_id, best_load};
}

// ============================================================================
// Cost Budget Tracking (shard-local, lock-free)
// ============================================================================
//
// Per-backend cost budget tracks the sum of estimated_cost_units for in-flight
// requests. This prevents head-of-line blocking where a backend processing one
// huge request appears equally loaded as one processing many tiny requests.
//
// All operations are shard-local (thread_local g_shard_state) — no locks needed.

bool reserve_cost_budget(BackendId id, double cost) {
    if (!g_shard_state || cost <= 0.0) return true;
    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) return false;

    double max_budget = g_shard_state->config.cost_routing_max_cost;
    // Scale budget ceiling by compression ratio: compressed backends have more
    // effective KV-cache capacity, so they can accept proportionally more cost.
    double effective_max = max_budget * it->second.compression_ratio;
    bool within_budget = (it->second.current_cost_budget + cost <= effective_max);
    // Always add cost to ensure symmetric reserve/release. The budget is advisory —
    // routing decisions check budget *before* reserving, and this function's return
    // value is informational only. Asymmetric reserve/release causes budget drift.
    it->second.current_cost_budget += cost;
    g_shard_state->stats.cost_reserved_total++;
    return within_budget;
}

void release_cost_budget(BackendId id, double cost) {
    if (!g_shard_state || cost <= 0.0) return;
    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) return;

    it->second.current_cost_budget -= cost;
    // Clamp to zero to avoid negative drift from floating-point accumulation
    if (it->second.current_cost_budget < 0.0) {
        it->second.current_cost_budget = 0.0;
    }
    g_shard_state->stats.cost_released_total++;
}

double get_backend_cost(BackendId id) {
    if (!g_shard_state) return 0.0;
    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) return 0.0;
    return it->second.current_cost_budget;
}

// ============================================================================
// Unified Route Scoring — input builders
// ============================================================================
// The post-anchor decision (formerly sequential load-redirect -> cost-redirect
// -> hardware-cost-preference overrides) is one weighted ranking; the pure
// scorer lives in route_scorer.hpp and the helpers below turn shard-local
// signals into its inputs. The allowance is the load hinge pivot: a candidate
// at or under it pays no load penalty, so at neutral weights the anchor stays
// put exactly where the former per-strategy override would have kept it.

// Strategy load allowance over `loads` (the strategy-appropriate flavor,
// index-aligned with the candidate set).
//   BOUNDED_LOAD: cap - 1 where cap = max(1, ceil(avg * (1 + epsilon))) —
//                 the former override diverted at load >= cap, and loads are
//                 integral, so the hinge must open strictly above cap - 1.
//   P2C:          least + p2c_load_bias (divert only when the anchor exceeds
//                 the least-loaded candidate by more than the bias).
//   JUMP/MODULAR: median * load_imbalance_factor + load_imbalance_floor (the
//                 legacy relative threshold; auto-adapts to workload size).
// Rule #1: Lock-free — pure arithmetic over caller-collected loads.
static double compute_load_allowance(
    RoutingConfig::HashStrategy strategy,
    const std::vector<uint64_t>& loads)
{
    if (!g_shard_state || loads.empty()) {
        return 0.0;
    }
    const auto& cfg = g_shard_state->config;

    switch (strategy) {
    case RoutingConfig::HashStrategy::BOUNDED_LOAD: {
        uint64_t total = 0;
        for (uint64_t l : loads) total += l;
        double avg = static_cast<double>(total) / static_cast<double>(loads.size());
        uint64_t cap = std::max(static_cast<uint64_t>(1),
                                static_cast<uint64_t>(std::ceil(avg * (1.0 + cfg.bounded_load_epsilon))));
        return static_cast<double>(cap) - 1.0;
    }
    case RoutingConfig::HashStrategy::P2C: {
        uint64_t least = *std::min_element(loads.begin(), loads.end());
        return static_cast<double>(least + cfg.p2c_load_bias);
    }
    case RoutingConfig::HashStrategy::JUMP:
    case RoutingConfig::HashStrategy::MODULAR:
    default: {
        std::vector<uint64_t> sorted_loads = loads;  // nth_element mutates
        size_t mid = sorted_loads.size() / 2;
        std::nth_element(sorted_loads.begin(),
                         sorted_loads.begin() + static_cast<ptrdiff_t>(mid),
                         sorted_loads.end());
        return static_cast<double>(sorted_loads[mid]) * cfg.load_imbalance_factor
             + static_cast<double>(cfg.load_imbalance_floor);
    }
    }
}

// ============================================================================
// Route Batching Helpers
// ============================================================================

// Apply a batch of remote routes to the local shard's RadixTree.
// This function runs on each shard and processes all routes in the batch.
// Called via smp::submit_to from flush_route_batch().
static void apply_route_batch_to_local_tree(const std::vector<PendingRemoteRoute>& batch) {
    if (!g_shard_state) return;
    auto& state = shard_state();
    RadixTree* tree = state.tree.get();
    if (!tree) return;

    for (const auto& route : batch) {
        // LRU eviction: prefer evicting REMOTE routes first when at capacity
        if (state.config.max_routes > 0) {
            while (tree->route_count() >= state.config.max_routes) {
                if (tree->evict_lowest_trust()) {
                    state.stats.routes_evicted++;
                } else {
                    break;  // No more routes to evict
                }
            }
        }

        // Insert with REMOTE origin (learned from cluster gossip). The trust
        // ladder (invariant T7) is enforced here, not latest-wins: a peer's
        // announcement never displaces a higher-trust LOCAL/PUSH route for a
        // DIFFERENT backend (REFUSED). REMOTE-over-REMOTE and same-backend
        // re-confirmation still land (OVERWROTE / TOUCHED_SAME). This ends the
        // route-flap where two peers serving the same prefix ping-pong the
        // backend, each flip a KV-cache miss.
        //
        // Under least-loaded cache-miss placement the ladder alone splits
        // prefixes across nodes (each node's own LOCAL placement wins locally
        // and refuses the others' forever), so conflicts are instead settled
        // by lowest backend id on every node — see RadixTree::insert_if_trusted.
        const bool converge =
            state.config.miss_placement == RoutingConfig::MissPlacement::LEAST_LOADED;
        std::optional<BackendId> prior;
        if (converge) {
            prior = tree->lookup(std::span<const TokenId>(route.tokens.data(), route.tokens.size()));
        }
        TrustInsertResult inserted =
            tree->insert_if_trusted(route.tokens, route.backend, RouteOrigin::REMOTE, converge);
        if (inserted == TrustInsertResult::REFUSED) {
            state.stats.remote_routes_trust_refused++;
            continue;  // route untouched — do not index a backend it never claimed
        }
        const bool converged_move =
            converge && prior.has_value() && *prior != route.backend &&
            inserted == TrustInsertResult::OVERWROTE;
        if (converged_move) {
            state.stats.remote_routes_converged++;
        }

        // Update prefix hash reverse index for O(1) eviction lookup. Gated on
        // the insert result: a REFUSED route is not in the tree under this
        // backend, so an index entry would be a phantom (the I-1 rebuild prunes
        // it within a TTL cycle, but skipping keeps the index correct at write
        // time). INSERTED_NEW / OVERWROTE / TOUCHED_SAME all route to
        // route.backend, so their entry is valid.
        // Hash at the route's full stored depth (invariant R2): tokens are
        // pre-truncated to the effective boundary by the announcing peer, and
        // routing hashes requests at the uncapped prefix_boundary — re-capping
        // here at prefix_token_length would key boundary-learned entries at a
        // depth no lookup, push eviction, or verified-residency check ever
        // computes.
        {
            size_t prefix_len = route.tokens.size();
            if (prefix_len > 0) {
                uint64_t ph = hash_prefix(route.tokens.data(), prefix_len, state.config.block_alignment);
                auto& claimants = state.prefix_hash_index[ph];
                if (converged_move) {
                    claimants.erase(*prior);  // the route no longer points there
                }
                claimants.insert(route.backend);
            }
        }
    }
}

// Jump consistent hash (Lamping & Veach, 2014).
// Maps a 64-bit key to a bucket in [0, num_buckets) such that adding or
// removing a bucket remaps only ~1/n keys.  This preserves KV-cache affinity
// during backend topology changes, unlike modular hashing which reshuffles all.
//
// Cast safety (audit M9): the final `static_cast<int32_t>(b)` is lossless
// because `b < num_buckets` on exit and `num_buckets` is a non-negative count
// of live backends — capped at `LocalDiscovery::MAX_KNOWN_BACKENDS` (= 64)
// by the discovery layer that feeds every caller.
// The 2^31 ceiling on the cast is therefore six orders of magnitude above the
// hard upstream cap; no runtime check is required here.
inline int32_t jump_consistent_hash(uint64_t key, int32_t num_buckets) {
    int64_t b = -1, j = 0;
    while (j < num_buckets) {
        b = j;
        key = key * 2862933555777941757ULL + 1;
        j = static_cast<int64_t>(
            static_cast<double>(b + 1) *
            (static_cast<double>(1LL << 31) /
             static_cast<double>((key >> 33) + 1)));
    }
    return static_cast<int32_t>(b);
}

// ============================================================================
// Hash Strategy: Bounded-Load Consistent Hashing
// ============================================================================
// Mirrokni, Thorup, Zadimoghaddam (Google, 2018).
// Caps each backend at ceil(avg_load * (1 + epsilon)). The primary jump-hash
// bucket keeps the request while it is under cap (affinity). When it is over
// cap the request is DIVERTED to the least-loaded live candidate; equal loads
// break in jump-probe order (deterministic), then by position.
//
// Why least-loaded and not first-under-cap (the Mirrokni paper's rule): the
// 2026-10-02 fitted-suite GPU campaign showed that first-under-cap probing
// only pushes load away from hot anchors and never pulls it toward the
// coldest backend. With epsilon 0.25 on 8 backends every prefix arm left one
// backend 35-45% below the fleet mean while 30% of requests were already
// being diverted; once the fleet was queue-bound that stranded eighth of the
// capacity was a consistent +10% P99 regression (BACKLOG section 27). A
// divert is already an affinity break, so sending it to the coldest backend
// costs nothing in cache terms and removes the stranding. The probe sequence
// itself is part of the problem: for n = 8 the n jump probes of one key
// visit every bucket for well under 1% of keys, so under the old rule some
// backends were simply unreachable from a given prefix. Saturation (every
// candidate at or over cap) needs no separate path: least-loaded is the
// answer there too.
//
// Load awareness is built into the hash selection itself, so the post-anchor
// load term does not re-apply to BOUNDED_LOAD hash anchors.
//
// Rule #1: Lock-free — all reads are shard-local plain integers.
// Rule #4: both loops bounded by live_backends.size() (<= 64, discovery cap).
static BackendId bounded_load_select(
    uint64_t prefix_hash,
    const std::vector<BackendId>& live_backends,
    double epsilon,
    const std::string& request_id,
    double estimated_cost = 0.0)
{
    const auto n = static_cast<int32_t>(live_backends.size());
    if (n <= 0) return 0;
    if (n == 1) return live_backends[0];

    // Honor the load_aware_routing toggle uniformly across strategies.
    // When disabled, fall back to pure jump-hash with no cap/probe — this
    // gives operators a real escape hatch to run consistent hashing without
    // any load-driven diversion, matching the JUMP strategy's behavior when
    // load_aware_routing=false.
    if (g_shard_state && !g_shard_state->config.load_aware_routing) {
        return live_backends[jump_consistent_hash(prefix_hash, n)];
    }

    // Compute total capacity-adjusted load across all live backends for average.
    // When cache headroom data is available and capacity_headroom_weight > 0,
    // backends with fuller caches appear more loaded — especially for large requests.
    // Loads are read once per candidate and reused by the divert scan below.
    // Rule #4: scratch sized by the live set (<= 64).
    std::vector<uint64_t> loads;
    loads.reserve(static_cast<size_t>(n));
    uint64_t total_load = 0;
    for (BackendId id : live_backends) {
        loads.push_back(get_capacity_adjusted_load(id, estimated_cost));
        total_load += loads.back();
    }
    double avg = static_cast<double>(total_load) / static_cast<double>(n);
    // Cap: at least 1 to avoid starving all backends when idle
    uint64_t cap = std::max(static_cast<uint64_t>(1),
                            static_cast<uint64_t>(std::ceil(avg * (1.0 + epsilon))));

    // Primary bucket under cap: affinity holds, no divert.
    const int32_t primary_idx = jump_consistent_hash(prefix_hash, n);
    const uint64_t primary_load = loads[static_cast<size_t>(primary_idx)];
    if (primary_load < cap) {
        return live_backends[primary_idx];
    }

    // Primary over cap: divert to the least-loaded candidate. Ties break by
    // jump-probe rank (first appearance in the probe sequence
    // jump_consistent_hash(prefix_hash + k, n), k = 0..n-1) so equal-load
    // targets stay deterministic and cluster-consistent; candidates the probe
    // sequence never reaches rank after all probed ones, then by position.
    std::vector<uint32_t> probe_rank(static_cast<size_t>(n),
                                     std::numeric_limits<uint32_t>::max());
    for (int32_t probe = 0; probe < n; ++probe) {
        auto idx = static_cast<size_t>(
            jump_consistent_hash(prefix_hash + static_cast<uint64_t>(probe), n));
        if (probe_rank[idx] == std::numeric_limits<uint32_t>::max()) {
            probe_rank[idx] = static_cast<uint32_t>(probe);
        }
    }

    size_t best = static_cast<size_t>(primary_idx);
    for (size_t i = 0; i < static_cast<size_t>(n); ++i) {
        if (i == best) continue;
        if (loads[i] < loads[best] ||
            (loads[i] == loads[best] && probe_rank[i] < probe_rank[best])) {
            best = i;
        }
    }

    if (best == static_cast<size_t>(primary_idx)) {
        // Nothing colder than the primary (uniform saturation): stay put. Not
        // a divert, so not counted as one.
        return live_backends[primary_idx];
    }

    g_shard_state->stats.load_aware_fallbacks++;
    if (g_metrics) {
        metrics().record_load_aware_fallback();
    }
    log_router.debug("[{}] Bounded-load: primary backend {} over cap (load={} >= cap={}), "
                     "least-loaded -> backend {} (load={}, probe_rank={})",
                     request_id, live_backends[primary_idx], primary_load, cap,
                     live_backends[best], loads[best], probe_rank[best]);
    return live_backends[best];
}

// ============================================================================
// Hash Strategy: Power of Two Choices (P2C) with Primary Affinity Bias
// ============================================================================
// Hashes to two candidate backends. Always prefers the primary (hash-selected)
// backend unless the secondary is significantly less loaded (by p2c_load_bias).
// This preserves cache affinity when load is balanced but breaks affinity
// gracefully under hot-spotting.
//
// Proven to reduce max load from O(log n) to O(log log n).
//
// The secondary candidate uses the request_id hash as a salt to break
// deterministic collisions (all same-prefix requests getting the same
// secondary). For ART hits, request_salt provides the diversification.
//
// Rule #1: Lock-free — shard-local reads only.
static BackendId p2c_select(
    uint64_t prefix_hash,
    uint64_t request_salt,
    const std::vector<BackendId>& live_backends,
    uint64_t load_bias,
    const std::string& request_id,
    double estimated_cost = 0.0)
{
    const auto n = static_cast<int32_t>(live_backends.size());
    if (n <= 0) return 0;
    if (n == 1) return live_backends[0];

    // Honor the load_aware_routing toggle uniformly: when disabled, always
    // return the primary (hash-selected) backend without comparing loads.
    if (g_shard_state && !g_shard_state->config.load_aware_routing) {
        return live_backends[jump_consistent_hash(prefix_hash, n)];
    }

    int32_t primary_idx = jump_consistent_hash(prefix_hash, n);
    // XOR with salt to get a different bucket for the secondary choice
    int32_t secondary_idx = jump_consistent_hash(prefix_hash ^ request_salt, n);

    // If same bucket, step to next (wrap around)
    if (secondary_idx == primary_idx) {
        secondary_idx = (primary_idx + 1) % n;
    }

    BackendId primary = live_backends[primary_idx];
    BackendId secondary = live_backends[secondary_idx];

    // Use capacity-adjusted load: backends with fuller caches appear more
    // loaded, especially for large requests. Falls back to composite load
    // when headroom data is unavailable or weight is 0.
    uint64_t p_load = get_capacity_adjusted_load(primary, estimated_cost);
    uint64_t s_load = get_capacity_adjusted_load(secondary, estimated_cost);

    // Prefer primary for cache affinity — only switch if secondary is
    // clearly less loaded (by at least load_bias)
    if (s_load + load_bias < p_load) {
        g_shard_state->stats.load_aware_fallbacks++;
        if (g_metrics) {
            metrics().record_load_aware_fallback();
        }
        log_router.debug("[{}] P2C: primary backend {} has {} in-flight, "
                         "secondary backend {} has {} (bias={}), switching",
                         request_id, primary, p_load, secondary, s_load, load_bias);
        return secondary;
    }

    return primary;
}

// ============================================================================
// Cache-Miss Placement: Least-Loaded
// ============================================================================
// Where a prefix with no learned route is placed (routing.miss_placement =
// least_loaded). The hash strategies place by bucket, which is cluster-
// consistent but balls-into-bins: with 16 prefixes over 8 backends the
// busiest backend holds ~2x the mean and its queue sets P99 (fitted-suite leg
// A, 2026-10-02: pure affinity +8..12% P99 vs round-robin with one backend at
// 23% of requests and one at 0.6%). A miss has no cache to preserve, so the
// new prefix can go wherever the fleet is lightest at no cache cost; once the
// route is learned (and gossiped) every hit follows it.
//
// Order: fewest learned-route TOKENS (RadixTree::route_tokens_by_backend —
// the sum of each live route's key length; counts LOCAL, PUSH and gossiped
// REMOTE routes, so it converges on cluster placement), then fewest routes,
// then lowest capacity-adjusted load, then jump-probe order so equal states
// place deterministically. Tokens lead counts because a workload mixes
// one-off short prompts with long shared prefixes: the first placement run
// (2026-10-03) balanced route COUNTS, which ~70 short one-off routes
// dominated, and the 16 long prefixes landed as unevenly as by hash. A
// 3000-token prefix must weigh thirty 100-token one-offs. Routes lead load
// because new prefixes arrive in bursts (warm-up, deploy) when every
// in-flight count is ~0 and a load-first rule would collapse to probe order.
//
// Rule #1: Lock-free — shard-local tree and load reads.
// Rule #4: loops bounded by candidates.size() (<= 64, discovery cap).
static BackendId least_loaded_placement(
    uint64_t prefix_hash,
    const std::vector<BackendId>& candidates,
    double estimated_cost,
    const std::string& request_id)
{
    const auto n = static_cast<int32_t>(candidates.size());
    if (n <= 0) return 0;
    if (n == 1) return candidates[0];

    const RadixTree* tree = g_shard_state ? g_shard_state->tree.get() : nullptr;
    const std::unordered_map<BackendId, size_t>* routes_by_backend =
        tree ? &tree->routes_by_backend() : nullptr;
    const std::unordered_map<BackendId, uint64_t>* tokens_by_backend =
        tree ? &tree->route_tokens_by_backend() : nullptr;

    std::vector<uint32_t> probe_rank(static_cast<size_t>(n),
                                     std::numeric_limits<uint32_t>::max());
    for (int32_t probe = 0; probe < n; ++probe) {
        auto idx = static_cast<size_t>(
            jump_consistent_hash(prefix_hash + static_cast<uint64_t>(probe), n));
        if (probe_rank[idx] == std::numeric_limits<uint32_t>::max()) {
            probe_rank[idx] = static_cast<uint32_t>(probe);
        }
    }

    auto routes_of = [routes_by_backend](BackendId id) -> size_t {
        if (!routes_by_backend) return 0;
        auto it = routes_by_backend->find(id);
        return it == routes_by_backend->end() ? 0 : it->second;
    };
    auto tokens_of = [tokens_by_backend](BackendId id) -> uint64_t {
        if (!tokens_by_backend) return 0;
        auto it = tokens_by_backend->find(id);
        return it == tokens_by_backend->end() ? 0 : it->second;
    };

    size_t best = 0;
    uint64_t best_tokens = tokens_of(candidates[0]);
    size_t best_routes = routes_of(candidates[0]);
    uint64_t best_load = get_capacity_adjusted_load(candidates[0], estimated_cost);
    for (size_t i = 1; i < static_cast<size_t>(n); ++i) {
        const uint64_t tokens = tokens_of(candidates[i]);
        const size_t routes = routes_of(candidates[i]);
        const uint64_t load = get_capacity_adjusted_load(candidates[i], estimated_cost);
        bool better = false;
        if (tokens != best_tokens) {
            better = tokens < best_tokens;
        } else if (routes != best_routes) {
            better = routes < best_routes;
        } else if (load != best_load) {
            better = load < best_load;
        } else {
            better = probe_rank[i] < probe_rank[best];
        }
        if (better) {
            best = i;
            best_tokens = tokens;
            best_routes = routes;
            best_load = load;
        }
    }

    log_router.debug("[{}] Miss placement (least-loaded): backend {} (route_tokens={}, routes={}, "
                     "load={}, probe_rank={})",
                     request_id, candidates[best], best_tokens, best_routes, best_load,
                     probe_rank[best]);
    return candidates[best];
}

static const char* hash_strategy_name(RoutingConfig::HashStrategy strategy) {
    switch (strategy) {
    case RoutingConfig::HashStrategy::BOUNDED_LOAD: return "bounded_load";
    case RoutingConfig::HashStrategy::P2C:          return "p2c";
    case RoutingConfig::HashStrategy::MODULAR:      return "modular";
    case RoutingConfig::HashStrategy::JUMP:
    default:                                        return "jump";
    }
}

RouterService::RouterService() : RouterService(RoutingConfig{}) {}

RouterService::RouterService(const RoutingConfig& config)
    : RouterService(config, ClusterConfig{}) {}

RouterService::RouterService(const RoutingConfig& routing_config, const ClusterConfig& cluster_config)
    : _config(routing_config), _cluster_config(cluster_config) {
    // Initialize shard 0's ShardLocalState
    g_shard_state = std::make_unique<ShardLocalState>();
    g_shard_state->init(routing_config);

    // Log configured route batch flush interval (parsed from env/YAML by config_loader)
    if (routing_config.route_batch_flush_interval != RouteBatchConfig::DEFAULT_FLUSH_INTERVAL) {
        log_router.info("Route batch flush interval configured: {}ms",
                        routing_config.route_batch_flush_interval.count());
    }

    // Log active hash strategy for operational visibility
    const char* strategy_name = hash_strategy_name(routing_config.hash_strategy);
    log_router.info("Hash strategy: {} (epsilon={}, p2c_bias={}), miss placement: {}, "
                    "replication max_holders: {}",
                    strategy_name, routing_config.bounded_load_epsilon,
                    routing_config.p2c_load_bias,
                    routing_config.miss_placement == RoutingConfig::MissPlacement::LEAST_LOADED
                        ? "least_loaded" : "hash",
                    routing_config.replication_max_holders);

    // When the hash strategy has built-in load awareness, the external median
    // override (load_imbalance_factor/floor) is not applied. Honor the
    // load_aware_routing toggle uniformly so operators can opt into pure
    // consistent hashing, but make the semantics explicit in the startup log.
    {
        const bool strategy_has_builtin_la =
            routing_config.hash_strategy == RoutingConfig::HashStrategy::BOUNDED_LOAD ||
            routing_config.hash_strategy == RoutingConfig::HashStrategy::P2C;
        if (strategy_has_builtin_la) {
            if (routing_config.load_aware_routing) {
                log_router.info("load_aware_routing=true with hash strategy '{}': the "
                                "strategy's built-in load awareness is used; "
                                "load_imbalance_factor/floor (median override) apply "
                                "only to jump/modular.",
                                strategy_name);
            } else {
                log_router.info("load_aware_routing=false with hash strategy '{}': "
                                "built-in cap/probe and secondary selection are disabled; "
                                "routing falls back to pure consistent hashing.",
                                strategy_name);
            }
        }
    }

    // Create GossipService if cluster mode is enabled
    if (_cluster_config.enabled) {
        _gossip = std::make_unique<GossipService>(_cluster_config);

        // Set the local backend ID for this node (used when broadcasting DRAINING on shutdown)
        _gossip->set_local_backend_id(_cluster_config.self_backend_id);
        if (_cluster_config.self_backend_id == 0) {
            log_router.warn("cluster.self_backend_id is 0 - graceful shutdown DRAINING "
                           "notifications will not identify this node correctly to peers. "
                           "Set self_backend_id to this node's backend ID for proper cluster drain.");
        }

        // Set up callback to handle incoming route announcements.
        // Drop routes targeting non-cacheable backends: a peer may broadcast
        // routes pointing at e.g. a Cerebras node in its cluster, but our
        // local ART would never produce a useful cache hit from such an
        // entry.
        _gossip->set_route_learn_callback([this](std::vector<TokenId> tokens, BackendId backend) {
            if (!should_cache_routes_for(backend)) {
                return seastar::make_ready_future<>();
            }
            return learn_route_remote(std::move(tokens), backend);
        });

        // Per-shard prune callback registration is deferred to start_gossip()
        // where smp::invoke_on_all can register on every shard safely.

        // Set up callback to handle node state changes (e.g., DRAINING notifications)
        // When a peer broadcasts DRAINING, set their backend weight to 0 to stop new traffic
        // NOTE: No `this` capture - handle_node_state_change is static (see above).
        _gossip->set_node_state_callback([](BackendId backend, NodeState state) {
            return RouterService::handle_node_state_change(backend, state);
        });

        // Mirror the cluster-wide fail-open posture onto every shard's routing
        // state whenever quorum flips (finding I-6). Fires on BOTH enter and exit
        // so shards disengage together on recovery. No `this` capture — the static
        // broadcast only touches g_shard_state (Rule #16).
        _gossip->set_fail_open_callback([](bool active) {
            return RouterService::broadcast_fail_open(active);
        });

        // Set up callback to handle incoming cache eviction notifications from peers
        // Use current time as effective timestamp for gossip-relayed evictions
        // (peers trust the originating node's validation).
        // Rule #18: future handled via .discard_result() — eviction count not needed for gossip relay
        _gossip->set_cache_eviction_callback(
            [](uint64_t prefix_hash, BackendId backend_id) {
                auto now_ms = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count());
                return RouterService::evict_by_prefix_hash_global(
                    prefix_hash, backend_id, now_ms).discard_result();
            });

        // Set up callback to handle incoming cache-residency state from peers.
        // Updates every shard's residency cache so routing can discount stale
        // prefix routes pointing at a now cache-cold backend.
        // NOTE: No `this` capture — apply_peer_cache_state is static.
        _gossip->set_cache_state_callback(
            [](BackendId backend_id, double cache_usage, double residency_weight) {
                return RouterService::apply_peer_cache_state(backend_id, cache_usage, residency_weight);
            });

        // BACKLOG §21 P2: feed received hot-prefix digests into shard 0's
        // cache-topology index. The gossip receive loop runs on shard 0, where
        // telemetry_ptr is set and the index lives — no fan-out, no `this`.
        // Latest digest per node wins (set-replace inside apply_peer_digest).
        _gossip->set_hot_prefix_digest_callback(
            [](BackendId backend_id, std::vector<uint64_t> prefix_hashes,
               std::vector<uint64_t> verified_hashes) {
                if (g_shard_state && g_shard_state->telemetry_ptr) {
                    g_shard_state->telemetry_ptr->apply_peer_digest(
                        backend_id, std::move(prefix_hashes), std::move(verified_hashes));
                }
                return seastar::make_ready_future<>();
            });

        // Pre-allocate buffer for route batching to avoid reallocations during operation
        _pending_remote_routes.reserve(RouteBatchConfig::MAX_BATCH_SIZE);

        log_router.info("Cluster mode enabled with {} peers", _cluster_config.peers.size());
    }

    // ========================================================================
    // Metrics Registration
    // ========================================================================
    //
    // LIFECYCLE SAFETY:
    // These metrics lambdas access thread-local state (get_node_slab) and
    // member variables ([this] capture). To prevent use-after-free:
    //
    //   1. stop() MUST be called before RouterService destruction
    //   2. stop() calls _metrics.clear() FIRST, deregistering all lambdas
    //   3. Defense-in-depth: get_node_slab() lambdas have null-checks
    //
    // The [this] capture for _routes_dropped_overflow is safe because:
    //   - _metrics.clear() in stop() deregisters before 'this' is destroyed
    //   - Prometheus cannot scrape deregistered metrics
    //
    _metrics.add_group("ranvier", {
        // Note: Metrics access g_shard_state->stats. Null-checks are defense-in-depth;
        // primary safety is _metrics.clear() in stop() before g_shard_state is destroyed.
        seastar::metrics::make_counter("router_cache_hits",
            [] { return g_shard_state ? g_shard_state->stats.cache_hits : 0UL; },
            seastar::metrics::description("Total number of prefix cache hits")),
        seastar::metrics::make_counter("router_cache_misses",
            [] { return g_shard_state ? g_shard_state->stats.cache_misses : 0UL; },
            seastar::metrics::description("Total number of prefix cache misses")),
        seastar::metrics::make_counter("router_routes_evicted",
            [] { return g_shard_state ? g_shard_state->stats.routes_evicted : 0UL; },
            seastar::metrics::description("Total number of routes evicted due to capacity limits")),
        seastar::metrics::make_counter("router_routes_expired",
            [] { return g_shard_state ? g_shard_state->stats.routes_expired : 0UL; },
            seastar::metrics::description("Total number of routes expired due to TTL")),
        seastar::metrics::make_counter("router_cluster_routes_pruned",
            [] { return g_shard_state ? g_shard_state->stats.cluster_routes_pruned : 0UL; },
            seastar::metrics::description("Total number of routes pruned when cluster peer fails")),
        seastar::metrics::make_counter("router_prefix_affinity_routes",
            [] { return g_shard_state ? g_shard_state->stats.prefix_affinity_routes : 0UL; },
            seastar::metrics::description("Total number of requests routed via prefix affinity")),
        seastar::metrics::make_counter("router_multi_depth_routes_stored",
            [] { return g_shard_state ? g_shard_state->stats.multi_depth_routes_stored : 0UL; },
            seastar::metrics::description("Total number of routes stored via multi-depth learning")),
        seastar::metrics::make_counter("router_routes_dropped_buffer_overflow_total",
            [this] { return _routes_dropped_overflow; },
            seastar::metrics::description("Total routes dropped due to remote route buffer overflow")),

        // ====================================================================
        // Radix Tree Performance Metrics
        // ====================================================================

        // Radix tree lookup hits: when find_node successfully finds a route
        seastar::metrics::make_counter("radix_tree_lookup_hits_total",
            [] { return g_shard_state ? g_shard_state->stats.radix_tree_lookup_hits : 0UL; },
            seastar::metrics::description("Total number of radix tree lookups that found a valid Backend")),

        // Radix tree lookup misses: when find_node fails to find a route
        seastar::metrics::make_counter("radix_tree_lookup_misses_total",
            [] { return g_shard_state ? g_shard_state->stats.radix_tree_lookup_misses : 0UL; },
            seastar::metrics::description("Total number of radix tree lookups that failed to find a route")),

        // Node count by type (Node4, Node16, Node48, Node256) - uses NodeSlab statistics
        // Note: Each lambda includes a null-check on get_node_slab() as defense-in-depth.
        // Primary safety is _metrics.clear() in stop(), but null-checks protect against
        // edge cases where NodeSlab is destroyed before metrics deregistration completes.
        seastar::metrics::make_gauge("radix_tree_node_count",
            seastar::metrics::description("Total number of radix tree nodes allocated (Node4 pool)"),
            {{"node_type", "Node4"}},
            [] {
                NodeSlab* slab = get_node_slab();
                if (!slab) return static_cast<double>(0);
                auto stats = slab->get_stats();
                return static_cast<double>(stats.allocated_nodes[0]);
            }),
        seastar::metrics::make_gauge("radix_tree_node_count",
            seastar::metrics::description("Total number of radix tree nodes allocated (Node16 pool)"),
            {{"node_type", "Node16"}},
            [] {
                NodeSlab* slab = get_node_slab();
                if (!slab) return static_cast<double>(0);
                auto stats = slab->get_stats();
                return static_cast<double>(stats.allocated_nodes[1]);
            }),
        seastar::metrics::make_gauge("radix_tree_node_count",
            seastar::metrics::description("Total number of radix tree nodes allocated (Node48 pool)"),
            {{"node_type", "Node48"}},
            [] {
                NodeSlab* slab = get_node_slab();
                if (!slab) return static_cast<double>(0);
                auto stats = slab->get_stats();
                return static_cast<double>(stats.allocated_nodes[2]);
            }),
        seastar::metrics::make_gauge("radix_tree_node_count",
            seastar::metrics::description("Total number of radix tree nodes allocated (Node256 pool)"),
            {{"node_type", "Node256"}},
            [] {
                NodeSlab* slab = get_node_slab();
                if (!slab) return static_cast<double>(0);
                auto stats = slab->get_stats();
                return static_cast<double>(stats.allocated_nodes[3]);
            }),

        // Slab utilization ratio: used / (used + free) for memory efficiency monitoring
        // A ratio close to 1.0 indicates high memory efficiency (little fragmentation)
        // A low ratio may indicate memory fragmentation or over-allocation
        seastar::metrics::make_gauge("radix_tree_slab_utilization_ratio",
            seastar::metrics::description("Ratio of used to total pre-allocated slab memory (0.0-1.0). Higher values indicate better memory efficiency."),
            [] {
                NodeSlab* slab = get_node_slab();
                if (!slab) return 0.0;
                auto stats = slab->get_stats();
                // Calculate total allocated and total capacity across all pools
                size_t total_allocated = 0;
                size_t total_capacity = 0;
                for (size_t i = 0; i < 4; i++) {
                    total_allocated += stats.allocated_nodes[i];
                    total_capacity += stats.allocated_nodes[i] + stats.free_list_size[i];
                }
                if (total_capacity == 0) return 0.0;
                return static_cast<double>(total_allocated) / static_cast<double>(total_capacity);
            }),
        // Compaction metrics - track memory reclamation from tombstoned nodes
        seastar::metrics::make_counter("radix_tree_compaction_nodes_removed_total",
            [] { return g_shard_state ? g_shard_state->stats.compaction_nodes_removed : 0UL; },
            seastar::metrics::description("Total empty nodes removed and returned to slab free list")),
        seastar::metrics::make_counter("radix_tree_compaction_nodes_shrunk_total",
            [] { return g_shard_state ? g_shard_state->stats.compaction_nodes_shrunk : 0UL; },
            seastar::metrics::description("Total nodes downsized (e.g., Node256 to Node48)")),
        seastar::metrics::make_counter("radix_tree_compaction_bytes_reclaimed_total",
            [] { return g_shard_state ? g_shard_state->stats.compaction_bytes_reclaimed : 0UL; },
            seastar::metrics::description("Total bytes reclaimed by compaction")),
        seastar::metrics::make_counter("radix_tree_compaction_runs_total",
            [] { return g_shard_state ? g_shard_state->stats.compaction_runs : 0UL; },
            seastar::metrics::description("Total number of compaction cycles executed")),

        // ====================================================================
        // Route Table Size & Memory Metrics (BACKLOG 3.1)
        // ====================================================================

        // Current number of active routes in the radix tree (shard-local)
        seastar::metrics::make_gauge("routes_total",
            seastar::metrics::description("Current number of active routes in the shard-local radix tree. Use for capacity planning."),
            [] {
                if (!g_shard_state) return static_cast<double>(0);
                auto* tree = g_shard_state->tree.get();
                if (!tree) return static_cast<double>(0);
                return static_cast<double>(tree->route_count());
            }),

        // Estimated memory consumed by radix tree nodes (bytes, shard-local)
        seastar::metrics::make_gauge("radix_tree_bytes",
            seastar::metrics::description("Estimated memory in bytes consumed by allocated radix tree nodes. Use for capacity planning."),
            [] {
                if (!g_shard_state) return static_cast<double>(0);
                auto* tree = g_shard_state->tree.get();
                if (!tree) return static_cast<double>(0);
                return static_cast<double>(tree->estimate_memory_bytes());
            }),

        // ====================================================================
        // Load-Aware Routing Metrics
        // ====================================================================

        // Counter: requests diverted to less-loaded backends
        seastar::metrics::make_counter("router_load_aware_fallbacks_total",
            [] { return g_shard_state ? g_shard_state->stats.load_aware_fallbacks : 0UL; },
            seastar::metrics::description("Total number of requests diverted to less-loaded backends due to queue depth")),

        // Counter: cache misses whose least-loaded placement differed from the hash bucket
        seastar::metrics::make_counter("router_miss_placements_rebalanced_total",
            [] { return g_shard_state ? g_shard_state->stats.miss_placements_rebalanced : 0UL; },
            seastar::metrics::description("Cache misses placed on a backend other than their consistent-hash bucket by miss_placement=least_loaded")),

        // ====================================================================
        // Local Route Batching Metrics
        // ====================================================================

        // Counter: routes buffered into local batch (before dedup/broadcast)
        seastar::metrics::make_counter("router_local_routes_batched_total",
            [] { return g_shard_state ? g_shard_state->stats.local_routes_batched : 0UL; },
            seastar::metrics::description("Total number of locally-learned routes buffered for batch broadcast")),

        // Counter: flush operations performed
        seastar::metrics::make_counter("router_local_batch_flushes_total",
            [] { return g_shard_state ? g_shard_state->stats.local_batch_flushes : 0UL; },
            seastar::metrics::description("Total number of local route batch flush operations")),

        // Counter: routes eliminated by dedup within batches
        seastar::metrics::make_counter("router_local_routes_deduplicated_total",
            [] { return g_shard_state ? g_shard_state->stats.local_routes_deduplicated : 0UL; },
            seastar::metrics::description("Total number of duplicate routes eliminated within local batches")),

        // Counter: routes skipped by ART lookup before buffering (§21.7)
        seastar::metrics::make_counter("router_routes_deduplicated_total",
            [] { return g_shard_state ? g_shard_state->stats.routes_deduplicated_pre_buffer : 0UL; },
            seastar::metrics::description("Total routes skipped because ART already contained the same prefix-backend mapping")),

        // Counter: routes dropped due to local buffer overflow
        seastar::metrics::make_counter("router_local_routes_dropped_overflow_total",
            [] { return g_shard_state ? g_shard_state->stats.local_routes_dropped_overflow : 0UL; },
            seastar::metrics::description("Total number of locally-learned routes dropped due to buffer overflow")),

        // Cross-shard load sync metrics
        // Counter: load snapshot broadcasts sent from this shard
        seastar::metrics::make_counter("router_load_sync_broadcasts_total",
            [] { return g_shard_state ? g_shard_state->stats.load_sync_broadcasts : 0UL; },
            seastar::metrics::description("Total number of cross-shard load snapshot broadcasts sent")),

        // Counter: load snapshots received from other shards
        seastar::metrics::make_counter("router_load_sync_snapshots_received_total",
            [] { return g_shard_state ? g_shard_state->stats.load_sync_snapshots_received : 0UL; },
            seastar::metrics::description("Total number of cross-shard load snapshots received from other shards")),

        // ====================================================================
        // GPU Load Integration Metrics
        // ====================================================================

        // Counter: GPU-load-driven redirects (subset of load_aware_fallbacks)
        seastar::metrics::make_counter("router_gpu_load_redirects_total",
            [] { return g_shard_state ? g_shard_state->stats.gpu_load_redirects : 0UL; },
            seastar::metrics::description("Total GPU-load-driven routing redirects (vLLM metrics influenced decision)")),

        // Counter: ART prefix hits downgraded to load-based selection because the
        // owning backend's gossiped cache residency fell below the threshold.
        seastar::metrics::make_counter("router_residency_route_downgrades_total",
            [] { return g_shard_state ? g_shard_state->stats.residency_downgrades : 0UL; },
            seastar::metrics::description("Total ART prefix hits downgraded due to low gossiped cache residency "
                                         "(backend likely evicted the prefix from KV cache)")),

        // Gauge: number of entries in per-shard cache-residency cache
        seastar::metrics::make_gauge("router_residency_cache_size",
            seastar::metrics::description("Number of backends tracked in the per-shard cache-residency cache"),
            [] {
                if (!g_shard_state) return static_cast<double>(0);
                return static_cast<double>(g_shard_state->residency_cache.entries.size());
            }),

        // Gauge: number of prefix hashes in the per-shard reverse index.
        // Sustained growth past ~max_routes between TTL cycles means the
        // phase-3 rebuild is not keeping up with churn.
        seastar::metrics::make_gauge("router_prefix_hash_index_size",
            seastar::metrics::description("Number of prefix hashes tracked in the per-shard prefix "
                                          "hash reverse index (rebuilt from live routes each TTL cycle)"),
            [] {
                if (!g_shard_state) return static_cast<double>(0);
                return static_cast<double>(g_shard_state->prefix_hash_index.size());
            }),

        // Gauge: GPU load cache staleness in seconds
        seastar::metrics::make_gauge("router_gpu_load_cache_age_seconds",
            seastar::metrics::description("Age of GPU load cache in seconds (staleness indicator)"),
            [] {
                if (!g_shard_state) return 0.0;
                auto& cache = g_shard_state->gpu_load_cache;
                if (cache.scores.empty()) return 0.0;
                auto age = std::chrono::steady_clock::now() - cache.updated_at;
                return std::chrono::duration<double>(age).count();
            }),

        // Gauge: number of entries in GPU load cache
        seastar::metrics::make_gauge("router_gpu_load_cache_size",
            seastar::metrics::description("Number of entries in per-shard GPU load cache"),
            [] {
                if (!g_shard_state) return static_cast<double>(0);
                return static_cast<double>(g_shard_state->gpu_load_cache.scores.size());
            }),

        // ====================================================================
        // Cost-Based Routing Metrics
        // ====================================================================

        // Counter: cost-driven routing redirects (backend changed due to cost budget)
        seastar::metrics::make_counter("router_cost_redirects_total",
            [] { return g_shard_state ? g_shard_state->stats.cost_redirects : 0UL; },
            seastar::metrics::description("Total cost-driven routing redirects")),

        // Counter: small requests routed via fast lane
        seastar::metrics::make_counter("router_fast_lane_total",
            [] { return g_shard_state ? g_shard_state->stats.fast_lane_routes : 0UL; },
            seastar::metrics::description("Total small requests routed via cost fast lane")),

        // Counter: no budget available anywhere (best-effort fallthrough)
        seastar::metrics::make_counter("router_budget_exhausted_total",
            [] { return g_shard_state ? g_shard_state->stats.budget_exhausted : 0UL; },
            seastar::metrics::description("Total times all backends exceeded cost budget")),

        // Counter: total cost reserved across all backends
        seastar::metrics::make_counter("router_cost_reserved_total",
            [] { return g_shard_state ? g_shard_state->stats.cost_reserved_total : 0UL; },
            seastar::metrics::description("Total cost budget reservations made")),

        // Counter: total cost released across all backends
        seastar::metrics::make_counter("router_cost_released_total",
            [] { return g_shard_state ? g_shard_state->stats.cost_released_total : 0UL; },
            seastar::metrics::description("Total cost budget releases made")),

        // ====================================================================
        // Hardware-Cost-Aware Routing Metrics
        // ====================================================================

        // Counter: cache misses diverted to a cheaper-priced backend
        seastar::metrics::make_counter("router_hardware_cost_diverts_total",
            [] { return g_shard_state ? g_shard_state->stats.hardware_cost_diverts : 0UL; },
            seastar::metrics::description("Total cache-miss requests diverted to a live backend "
                                         "with lower operator-set cost_per_hour")),

        // Counter: pool-role availability valve activations. Non-zero means
        // requests needed a prefill/unified target but only DECODE pools were
        // live — a topology gap the operator should see.
        seastar::metrics::make_counter("router_pool_role_fallbacks_total",
            [] { return g_shard_state ? g_shard_state->stats.pool_role_fallbacks : 0UL; },
            seastar::metrics::description("Routing decisions where the pool-role filter was "
                                         "waived because only decode-role backends were live")),

        // Native KV-event routing (vLLM block-granular stream)
        seastar::metrics::make_counter("router_native_kv_ops_total",
            [] { return g_shard_state ? g_shard_state->stats.native_ops_applied : 0UL; },
            seastar::metrics::description("Translated native KV-event operations applied on this shard")),
        seastar::metrics::make_counter("router_native_verified_hits_total",
            [] { return g_shard_state ? g_shard_state->stats.native_verified_hits : 0UL; },
            seastar::metrics::description("ART hits whose prefix was verified resident in the "
                                         "backend's KV cache via the native event stream")),
        seastar::metrics::make_counter("router_native_verified_evictions_total",
            [] { return g_shard_state ? g_shard_state->stats.native_verified_downgrades : 0UL; },
            seastar::metrics::description("ART hits downgraded to miss placement because the native "
                                         "stream verified the prefix ABSENT (the native path no "
                                         "longer does this: see holder_redirects / cold_honored)")),
        seastar::metrics::make_counter("router_native_verified_cold_honored_total",
            [] { return g_shard_state ? g_shard_state->stats.native_verified_cold_honored : 0UL; },
            seastar::metrics::description("Verified-cold ART hits kept on their home backend to "
                                         "re-prefill because no other verified holder was live")),
        seastar::metrics::make_counter("router_native_holder_redirects_total",
            [] { return g_shard_state ? g_shard_state->stats.native_holder_redirects : 0UL; },
            seastar::metrics::description("Verified-cold ART hits served by another backend the "
                                         "native stream shows holding the same prefix")),
        seastar::metrics::make_counter("router_native_verified_depth_skips_total",
            [] { return g_shard_state ? g_shard_state->stats.native_verified_depth_skips : 0UL; },
            seastar::metrics::description("ART hits on a fresh native stream routed deeper than "
                                         "kv_events.max_indexed_token_depth: verification "
                                         "skipped, probabilistic residency used")),
        seastar::metrics::make_counter("router_native_routing_key_matches_total",
            [] { return g_shard_state ? g_shard_state->stats.native_routing_key_matches : 0UL; },
            seastar::metrics::description("Native KV UPSERTs whose prefix hash is a recent routing key; "
                                         "0 with upserts flowing means Ranvier and vLLM tokenize "
                                         "differently (tokenizer or chat template) and the native "
                                         "index can never answer for a request")),
        seastar::metrics::make_counter("router_replica_dispatches_total",
            [] { return g_shard_state ? g_shard_state->stats.replica_dispatches : 0UL; },
            seastar::metrics::description("ART hits whose home was over its load allowance, "
                                         "dispatched to another backend the native stream shows "
                                         "holding the prefix (routing.replication.max_holders >= 1)")),
        seastar::metrics::make_counter("router_replica_designations_total",
            [] { return g_shard_state ? g_shard_state->stats.replica_designations : 0UL; },
            seastar::metrics::description("Over-allowance ART hits with no holder under allowance, "
                                         "dispatched to the probe-order designated replica "
                                         "(routing.replication.max_holders >= 2)")),
        seastar::metrics::make_counter("router_replica_holders_saturated_total",
            [] { return g_shard_state ? g_shard_state->stats.replica_holders_saturated : 0UL; },
            seastar::metrics::description("Over-allowance ART hits at the holder cap with every "
                                         "holder over allowance: dispatch narrowed to the "
                                         "least-loaded holder instead of a stranger")),
        seastar::metrics::make_counter("router_native_stream_resets_total",
            [] { return g_shard_state ? g_shard_state->stats.native_resets : 0UL; },
            seastar::metrics::description("Native KV streams reset after a sequence gap or "
                                         "decode failure (verified residency suspended)")),
        seastar::metrics::make_counter("router_native_stream_completes_total",
            [] { return g_shard_state ? g_shard_state->stats.native_completes : 0UL; },
            seastar::metrics::description("Native KV streams marked complete since a known-empty "
                                         "cache (seen from publisher sequence 0): absence from "
                                         "the index is then a verified eviction")),
        seastar::metrics::make_counter("router_native_absence_untrusted_total",
            [] { return g_shard_state ? g_shard_state->stats.native_absence_untrusted : 0UL; },
            seastar::metrics::description("ART hits on a fresh native stream whose prefix was "
                                         "absent from the index while the stream was not "
                                         "complete (after a reset or a trimmed backfill): "
                                         "probabilistic residency used")),
        seastar::metrics::make_counter("router_native_index_overflow_total",
            [] { return g_shard_state ? g_shard_state->stats.native_index_overflow : 0UL; },
            seastar::metrics::description("Native index upserts dropped at the per-backend cap")),
        seastar::metrics::make_counter("router_native_routes_materialized_total",
            [] { return g_shard_state ? g_shard_state->stats.native_routes_materialized : 0UL; },
            seastar::metrics::description("RouteOrigin::PUSH routes inserted from native "
                                         "BlockStored token chains")),
        seastar::metrics::make_counter("router_native_materialize_trust_skips_total",
            [] { return g_shard_state ? g_shard_state->stats.native_materialize_trust_skips : 0UL; },
            seastar::metrics::description("Materializations refused because a higher-trust "
                                         "route holds the prefix")),
        seastar::metrics::make_counter("router_remote_routes_converged_total",
            [] { return g_shard_state ? g_shard_state->stats.remote_routes_converged : 0UL; },
            seastar::metrics::description("Gossip REMOTE route announcements that moved a conflicting "
                                         "LOCAL/REMOTE route to the lower backend id "
                                         "(miss_placement=least_loaded convergence)")),
        seastar::metrics::make_counter("router_local_routes_converged_total",
            [] { return g_shard_state ? g_shard_state->stats.local_routes_converged : 0UL; },
            seastar::metrics::description("This node's own route learns dropped at batch flush "
                                         "because a lower backend id already held the prefix "
                                         "(miss_placement=least_loaded convergence); the learn "
                                         "yields instead of re-splitting the prefix")),
        seastar::metrics::make_counter("router_remote_routes_trust_refused_total",
            [] { return g_shard_state ? g_shard_state->stats.remote_routes_trust_refused : 0UL; },
            seastar::metrics::description("Gossip REMOTE route announcements refused because a "
                                         "higher-trust LOCAL/PUSH route holds the prefix for a "
                                         "different backend. A sustained cluster-wide rise means "
                                         "peers disagree about prefix ownership"))

        // Note: radix_tree_average_prefix_skip_length gauge is registered in MetricsService
        // since it aggregates path compression data across all lookups via record_prefix_skip()
    });
}

seastar::future<> RouterService::initialize_shards() {
    // Initialize ShardLocalState on all other shards with the config from shard 0
    // Shard 0 is already initialized in the constructor
    RoutingConfig cfg = _config;  // Copy config for cross-shard transfer
    bool has_gossip = (_gossip != nullptr);

    return seastar::parallel_for_each(boost::irange(1u, ranvier::reactor_shard_count()),
        [cfg, has_gossip](unsigned shard_id) {
            return seastar::smp::submit_to(shard_id, [cfg, has_gossip] {
                // Initialize ShardLocalState with unified init() method
                // (includes cost routing config via RoutingConfig::cost_routing)
                g_shard_state = std::make_unique<ShardLocalState>();
                g_shard_state->init(cfg);
                // Set gossip_enabled flag on all shards (gossip_ptr only on shard 0)
                g_shard_state->gossip_enabled = has_gossip;
                return seastar::make_ready_future<>();
            });
        }).then([this] {
            // Set up shard 0's gossip state (shard 0 was initialized in constructor)
            if (g_shard_state) {
                g_shard_state->gossip_enabled = (_gossip != nullptr);
                g_shard_state->gossip_ptr = _gossip.get();
            }

            // Start per-shard local batch flush timers on ALL shards
            // Pass the configured flush interval (from RoutingConfig, consistent across shards)
            auto interval = _config.route_batch_flush_interval;
            return seastar::smp::invoke_on_all([interval] {
                start_local_batch_timer(interval);
            });
        }).then([] {
            // Start per-shard cross-shard load sync timers on ALL shards
            return seastar::smp::invoke_on_all([] {
                start_load_sync_timer();
            });
        });
}

// ============================================================================
// TTL Timer Management
// ============================================================================
//
// HARD RULE #5 (Timer Ownership):
// Timer callbacks capture `this`, creating a use-after-free risk if the timer
// fires after RouterService destruction begins. Safety is ensured by:
//
//   1. stop() is called before destruction (Seastar service lifecycle)
//   2. stop() calls stop_ttl_timer() which cancels the timer
//   3. Timer cancellation prevents NEW callbacks from being scheduled
//
// IMPORTANT: If a callback is already queued when cancel() is called, it may
// still execute. The run_ttl_cleanup() callback is safe because:
//   - It checks g_shard_state before accessing shard-local data
//   - parallel_for_each + submit_to are async and don't block
//   - No member variables of RouterService are accessed in the callback body
//
// For stricter safety (e.g., if callbacks accessed `this` members), a gate guard
// pattern would be required: callback acquires _timer_gate.hold(), stop() closes
// gate first, then cancels timer.
//
void RouterService::start_ttl_timer() {
    // Set up the timer to fire every 60 seconds
    _ttl_timer.set_callback([this] { run_ttl_cleanup(); });
    _ttl_timer.arm_periodic(std::chrono::seconds(60));
    log_main.info("TTL cleanup timer started (interval: 60s, TTL: {}s)", _config.ttl_seconds.count());
}

void RouterService::stop_ttl_timer() {
    _ttl_timer.cancel();
    log_main.info("TTL cleanup timer stopped");
}

seastar::future<> RouterService::stop() {
    // ==========================================================================
    // CRITICAL: Metrics Deregistration Must Happen First
    // ==========================================================================
    //
    // Metrics lambdas capture 'this' (for _routes_dropped_overflow) and access
    // thread-local state via get_node_slab(). If Prometheus scrapes during or
    // after shutdown:
    //   - [this] captures would access destroyed RouterService members
    //   - get_node_slab() could return dangling pointer to destroyed NodeSlab
    //
    // By clearing metrics first, we guarantee no metric collection can occur
    // during the rest of the shutdown sequence. The lambdas are deregistered
    // and will no longer be called by the metrics subsystem.
    //
    // Note: The get_node_slab() lambdas have null-checks as defense-in-depth,
    // but deregistration is the primary safety mechanism.
    //
    log_main.info("RouterService stopping: deregistering metrics");
    _metrics.clear();  // Deregister all metrics lambdas - prevents use-after-free

    // ==========================================================================
    // Stop per-shard local batch flush timers first
    // ==========================================================================
    //
    // Local batch timers are shard-local (in ShardLocalState), not owned by
    // RouterService. Stop them on all shards before proceeding with the rest
    // of the shutdown sequence. This ensures no new cross-shard broadcasts
    // are initiated from local batch flushes during shutdown.
    //
    return seastar::smp::invoke_on_all([] {
        return stop_local_batch_timer();
    }).then([] {
        // ==========================================================================
        // Stop per-shard cross-shard load sync timers
        // ==========================================================================
        //
        // Load sync timers are shard-local (in ShardLocalState). Stop them on all
        // shards before proceeding to prevent stale cross-shard SMP messages during
        // shutdown.
        //
        return seastar::smp::invoke_on_all([] {
            return stop_load_sync_timer();
        });
    }).then([this] {
        // ==========================================================================
        // Rule #5: Close timer gate before cancelling timers
        // ==========================================================================
        //
        // Timer callbacks capture 'this'. If a callback is already queued when we
        // cancel the timer, it may still execute with a dangling pointer. The gate
        // ensures we wait for any in-flight callbacks to complete before proceeding.
        //
        return _timer_gate.close();
    }).then([this] {
        // Gate closed - no in-flight TTL callbacks, safe to cancel timer
        stop_ttl_timer();
        stop_draining_reaper();
        stop_weights_refresh();

        // Stop gossip last (returns future, may have pending operations)
        return stop_gossip();
    }).then([] {
        log_main.info("RouterService stopped");
        return seastar::make_ready_future<>();
    });
}

// Index rebuild sub-phase A (ttl_cleanup_on_shard phase 3): hash every live
// route at its stored depth. for_each_leaf emits the block-aligned tokens the
// route was inserted with, so this reproduces exactly the hash the learn
// paths publish and routing lookups compute (invariant R2). Result size is
// bounded by route_count ≤ max_routes (Rule #4 by construction).
static absl::flat_hash_map<uint64_t, absl::flat_hash_set<BackendId>>
collect_live_route_index(const ShardLocalState& state) {
    absl::flat_hash_map<uint64_t, absl::flat_hash_set<BackendId>> rebuilt;
    const RadixTree* tree = state.tree.get();
    if (!tree) return rebuilt;
    tree->for_each_leaf([&](const RouteEntry& entry) {
        if (entry.tokens.empty()) return;
        uint64_t ph = hash_prefix(entry.tokens.data(), entry.tokens.size(),
                                  state.config.block_alignment);
        rebuilt[ph].insert(entry.backend);
    });
    return rebuilt;
}

// Index rebuild sub-phase B: carry native-stream-owned entries into the
// rebuilt index, then swap it in. Entries of backends with a fresh native
// stream are an exact residency mirror maintained by UPSERT/REMOVE/CLEAR/
// RESET (invariant R11); the tree walk cannot see them, so dropping them
// would flip verified residents to "verified evicted". Per-backend native
// entry counters are recomputed from the preserved entries; counters of
// non-fresh backends are erased — their native entries were just dropped,
// and a held-over count would trip MAX_ENTRIES_PER_BACKEND early when the
// stream resumes.
static void swap_in_rebuilt_index(
    ShardLocalState& state,
    absl::flat_hash_map<uint64_t, absl::flat_hash_set<BackendId>> rebuilt) {
    // Snapshot fresh backends with one clock read (map ≤ MAX_BACKENDS = 256)
    // instead of one steady_clock::now() per index entry.
    absl::flat_hash_set<BackendId> fresh_backends;
    if (state.config.kv_residency_freshness_ttl.count() > 0) {
        auto now = std::chrono::steady_clock::now();
        for (const auto& [id, touched_at] : state.native_kv.fresh) {
            if (now - touched_at <= state.config.kv_residency_freshness_ttl) {
                fresh_backends.insert(id);
            }
        }
    }

    absl::flat_hash_map<BackendId, uint32_t> preserved_counts;
    if (!fresh_backends.empty()) {
        for (const auto& [hash, backends] : state.prefix_hash_index) {
            for (BackendId id : backends) {
                if (fresh_backends.contains(id)) {
                    rebuilt[hash].insert(id);
                    preserved_counts[id]++;
                }
            }
        }
    }
    state.native_kv.index_entries = std::move(preserved_counts);
    state.prefix_hash_index = std::move(rebuilt);
}

// Rule #17: Yielding TTL cleanup coroutine for radix_tree operations.
// Named coroutine (not lambda) to avoid Rule #16 Lambda Coroutine Fiasco
// when called from smp::submit_to. Yields between tree phases so each
// phase's synchronous traversal runs in its own reactor timeslice.
// Native UPSERTs applied before a never-matched key space is reported. High
// enough that a cold start (subscriber backfill before any request) cannot
// trip it; at benchmark rates it is reached within the first minute.
static constexpr uint64_t kRoutingKeyMismatchUpsertFloor = 10000;

// Warns once per shard when native UPSERTs keep arriving but none has landed on
// a routing key this shard looked up with the stream on (BACKLOG section 29).
// Returns true when it warned. Runs on the TTL sweep, so no timer of its own.
static bool check_native_key_alignment(ShardLocalState& state) {
    if (state.routing_key_mismatch_warned) return false;
    if (state.stats.native_upserts < kRoutingKeyMismatchUpsertFloor) return false;
    if (state.recent_routing_keys.size == 0) return false;  // nothing routed with the stream on
    if (state.stats.native_routing_key_matches > 0) return false;
    state.routing_key_mismatch_warned = true;
    log_router.warn("Native KV events: {} upserts applied and none matched a routing key: "
                    "Ranvier and the backends tokenize requests differently, so the native "
                    "index cannot answer for any request (verified residency, holder "
                    "redirects and replica dispatch stay inert). Set assets.tokenizer_path to "
                    "the model's own tokenizer.json and assets.chat_template_format to the "
                    "backend's chat template.",
                    state.stats.native_upserts);
    return true;
}

seastar::future<> RouterService::ttl_cleanup_on_shard(
    std::chrono::steady_clock::time_point default_cutoff,
    absl::flat_hash_map<BackendId, std::chrono::steady_clock::time_point> backend_cutoffs) {
    if (!g_shard_state) co_return;
    auto& state = shard_state();
    RadixTree* tree = state.tree.get();
    if (!tree) co_return;

    // Every shard sees every native op, so shard 0 alone is enough to report.
    if (seastar::this_shard_id() == 0) {
        check_native_key_alignment(state);
    }

    // Phase 1: Expire old routes (marks leaves as empty)
    // Compression-aware: routes to compressed backends get longer TTLs
    size_t removed = 0;
    if (backend_cutoffs.empty()) {
        // Fast path: no per-backend overrides, use uniform cutoff
        removed = tree->remove_expired(default_cutoff);
    } else {
        removed = tree->remove_expired([&](BackendId id) {
            auto it = backend_cutoffs.find(id);
            return (it != backend_cutoffs.end()) ? it->second : default_cutoff;
        });
    }
    if (removed > 0) {
        state.stats.routes_expired += removed;
        log_main.debug("Shard {}: Expired {} routes", seastar::this_shard_id(), removed);
    }

    // Yield between phases to bound per-continuation CPU time
    co_await seastar::coroutine::maybe_yield();

    // Phase 2: Compact tree (reclaims empty nodes, shrinks oversized nodes)
    auto compact_stats = tree->compact();
    state.stats.compaction_runs++;
    state.stats.compaction_nodes_removed += compact_stats.nodes_removed;
    state.stats.compaction_nodes_shrunk += compact_stats.nodes_shrunk;
    state.stats.compaction_bytes_reclaimed += compact_stats.bytes_reclaimed;
    if (compact_stats.nodes_removed > 0 || compact_stats.nodes_shrunk > 0) {
        log_main.debug("Shard {}: Compaction removed {} nodes, shrunk {} nodes, reclaimed {} bytes",
                       seastar::this_shard_id(),
                       compact_stats.nodes_removed,
                       compact_stats.nodes_shrunk,
                       compact_stats.bytes_reclaimed);
    }

    // Yield between phases to bound per-continuation CPU time
    co_await seastar::coroutine::maybe_yield();

    // Phase 3: Rebuild prefix_hash_index from live routes (invariant R1).
    // TTL expiry (phase 1), LRU capacity eviction, peer-death pruning, and
    // backend unregistration all remove tree routes without touching the
    // index; this rebuild is what makes the index's bound real. Entries of
    // backends with a fresh native stream are preserved across the swap —
    // their lifecycle belongs to the native ops (UPSERT/REMOVE/CLEAR/RESET).
    auto rebuilt = collect_live_route_index(state);
    co_await seastar::coroutine::maybe_yield();
    // A route learned between the walk above and this swap misses one cycle
    // of index membership (self-heals next cycle); native entries do not —
    // sub-phase B reads the live index at swap time.
    swap_in_rebuilt_index(state, std::move(rebuilt));
}

void RouterService::run_ttl_cleanup() {
    // Rule #5: Acquire gate holder to prevent use-after-free during shutdown.
    // If gate is closed (service stopping), skip cleanup gracefully.
    seastar::gate::holder holder;
    try {
        holder = _timer_gate.hold();
    } catch (const seastar::gate_closed_exception&) {
        // Expected during shutdown - gate closed before timer cancelled
        log_main.debug("TTL cleanup skipped: service is stopping");
        return;
    }

    auto now = std::chrono::steady_clock::now();
    auto& config = shard_state().config;
    auto default_cutoff = now - config.ttl_seconds;

    // Build per-backend cutoffs for compression-aware TTL as a flat vector of
    // POD pairs — the cross-shard wire shape (Rule #14, same pattern as
    // broadcast_load_snapshot; steady_clock::time_point is trivially
    // copyable). Backends with compression_ratio > 1.0 get proportionally
    // longer TTLs, capped by max_ttl_multiplier. Only populated when
    // overrides exist, so the default config skips the foreign_ptr machinery.
    using CutoffVec = std::vector<std::pair<BackendId, std::chrono::steady_clock::time_point>>;
    CutoffVec backend_cutoffs;
    if (config.max_ttl_multiplier > 1.0) {
        for (const auto& [id, info] : shard_state().backends) {
            if (info.compression_ratio > 1.0) {
                double multiplier = std::min(info.compression_ratio, config.max_ttl_multiplier);
                auto effective_ttl_secs = static_cast<int64_t>(
                    config.ttl_seconds.count() * multiplier);
                backend_cutoffs.emplace_back(id, now - std::chrono::seconds(effective_ttl_secs));
            }
        }
    }

    // Keep gate holder alive for duration of async work via do_with
    (void)seastar::do_with(std::move(holder), std::move(backend_cutoffs),
        [default_cutoff](auto& /*holder*/, auto& cutoffs) {
        return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
            [default_cutoff, &cutoffs](unsigned shard_id) {
            // Rule #17: ttl_cleanup_on_shard is a named coroutine that yields
            // between tree phases to avoid reactor stalls on large trees.
            // Using a named function (not a coroutine lambda) avoids Rule #16.
            if (cutoffs.empty()) {
                // Fast path (default config): uniform cutoff only, nothing
                // heap-owning crosses shards.
                return seastar::smp::submit_to(shard_id, [default_cutoff] {
                    return RouterService::ttl_cleanup_on_shard(default_cutoff, {});
                });
            }
            // Rule #14: one foreign_ptr-wrapped copy per target shard
            // (typically <20 entries, once per 60s cycle). The target rebuilds
            // a local map, so no shard-0 heap is read or freed off-shard; the
            // foreign_ptr destructor returns the copy to shard 0 for cleanup.
            auto copy = std::make_unique<CutoffVec>(cutoffs);
            auto foreign = seastar::make_foreign(std::move(copy));
            return seastar::smp::submit_to(shard_id,
                [default_cutoff, foreign = std::move(foreign)]() mutable {
                absl::flat_hash_map<BackendId, std::chrono::steady_clock::time_point> local_cutoffs;
                local_cutoffs.reserve(foreign->size());
                for (const auto& [id, cutoff] : *foreign) {
                    local_cutoffs.emplace(id, cutoff);
                }
                return RouterService::ttl_cleanup_on_shard(default_cutoff, std::move(local_cutoffs));
            });
        });
    }).handle_exception([](std::exception_ptr ep) {
        // Rule #9: every catch must log at warn level
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            log_main.warn("TTL cleanup failed: {}", e.what());
        }
    });
}

// ============================================================================
// lookup() - Prefix Cache Lookup (HOT PATH)
// ============================================================================
//
// HARD RULE #1 (No Blocking on Hot Path):
// This function runs on every incoming request. It MUST remain lock-free:
//   - Uses only thread_local g_shard_state (no cross-shard access)
//   - RadixTree::lookup() is O(key_length), no allocations on hit
//   - dead_backends check uses absl::flat_hash_set (lock-free lookup)
//   - No co_await, no mutex, no blocking I/O
//
// If this function ever blocks, it stalls ALL requests on this shard.
//
std::optional<BackendId> RouterService::lookup(const std::vector<int32_t>& tokens,
                                                 const std::string& request_id) {
    if (!g_shard_state) return std::nullopt;
    auto& state = shard_state();
    RadixTree* tree = state.tree.get();
    if (!tree) return std::nullopt;

    // Use instrumented lookup to track prefix skip lengths for path compression metrics
    auto lookup_result = tree->lookup_instrumented(tokens);
    auto result = lookup_result.backend;

    // Record radix tree lookup hit/miss for performance metrics
    if (result.has_value()) {
        state.stats.radix_tree_lookup_hits++;
        if (g_metrics) {
            metrics().record_radix_tree_lookup_hit();
            // Record prefix skip length for path compression efficiency tracking.
            // The tree now reports this in BYTES (post multi-byte ART refactor);
            // divide by sizeof(TokenId) here so the external Prometheus gauge
            // `ranvier_radix_tree_average_prefix_skip_length` preserves its
            // documented "tokens skipped" semantic for dashboards and rvctl.
            // Integer truncation is acceptable: leaves are TokenId-aligned,
            // so for lookups that terminate at a leaf the byte count is an
            // exact multiple of sizeof(TokenId); for lookups that terminate
            // mid-prefix the truncation loses at most 3 bytes of resolution
            // (irrelevant at aggregate-average scale).
            size_t tokens_skipped = lookup_result.prefix_bytes_skipped / sizeof(TokenId);
            if (tokens_skipped > 0) {
                metrics().record_prefix_skip(tokens_skipped);
            }
        }
    } else {
        state.stats.radix_tree_lookup_misses++;
        if (g_metrics) {
            metrics().record_radix_tree_lookup_miss();
        }
    }

    // Circuit breaker: if cache hit points to dead backend, treat as miss
    if (result.has_value()) {
        if (state.dead_backends.contains(result.value())) {
            if (!request_id.empty()) {
                log_router.debug("[{}] Cache hit for dead backend {}, treating as miss",
                                 request_id, result.value());
            }
            state.stats.cache_misses++;
            // Update MetricsService for ranvier_cache_hit_ratio gauge
            if (g_metrics) {
                metrics().record_cache_miss();
            }
            return std::nullopt;
        }
        if (!request_id.empty()) {
            log_router.debug("[{}] Cache hit: {} tokens -> backend {}",
                             request_id, tokens.size(), result.value());
        }
        state.stats.cache_hits++;
        // Update MetricsService for ranvier_cache_hit_ratio gauge
        if (g_metrics) {
            metrics().record_cache_hit();
            // Record prefix hit by compression tier
            auto bi = state.backends.find(result.value());
            double cr = (bi != state.backends.end()) ? bi->second.compression_ratio : 1.0;
            metrics().record_prefix_hit_by_compression_tier(cr);
        }
    } else {
        if (!request_id.empty()) {
            log_router.debug("[{}] Cache miss for {} tokens", request_id, tokens.size());
        }
        state.stats.cache_misses++;
        // Update MetricsService for ranvier_cache_hit_ratio gauge
        if (g_metrics) {
            metrics().record_cache_miss();
        }
    }

    return result;
}

// ============================================================================
// route_request() - Main Routing Entry Point (HOT PATH)
// ============================================================================
//
// HARD RULE #1 (No Blocking on Hot Path):
// This is the primary entry point for all routing decisions. It MUST be lock-free:
//   - Synchronous execution (no co_await)
//   - Uses only shard-local state via g_shard_state
//   - Delegates to get_backend_for_prefix() or get_random_backend() (both lock-free)
//   - All data structures (backends map, dead_backends set) are SIMD-accelerated
//     absl containers with O(1) average lookup
//
// The function extracts the routing mode from shard-local config (hot-reloadable
// via update_routing_config) and dispatches to the appropriate strategy:
//   - PREFIX: ART lookup + consistent hash fallback (learns routes)
//   - HASH: Consistent hash only (baseline comparison)
//   - RANDOM: Weighted random (no affinity)
//   - LEAST_LOADED: lowest live load, no affinity (strongest no-affinity baseline)
//
RouteResult RouterService::route_request(const std::vector<int32_t>& tokens,
                                         const std::string& request_id,
                                         size_t prefix_boundary,
                                         double estimated_cost) {
    RouteResult result;

    // ==========================================================================
    // Fail-Open Mode Check
    // ==========================================================================
    // When fail-open mode is active (quorum lost + fail_open_on_quorum_loss=true),
    // bypass normal routing and use random selection to known-healthy backends.
    // This prioritizes availability over cache affinity during split-brain.
    //
    // The flag is mirrored onto every shard by broadcast_fail_open() on quorum
    // transitions, so this is a shard-local read — no cross-shard access on the
    // hot path (Rule #1), and all shards adopt fail-open together (finding I-6).
    if (g_shard_state && g_shard_state->fail_open_active) {
        result.routing_mode = "random";
        result.cache_hit = false;
        auto random_id = get_random_backend();

        if (random_id.has_value()) {
            result.backend_id = random_id.value();
            result.original_selected = random_id.value();
            if (!request_id.empty()) {
                log_router.debug("[{}] Fail-open routing: {} tokens -> backend {} (split-brain active)",
                                 request_id, tokens.size(), random_id.value());
            }
        } else {
            result.error_message = "No backends registered (fail-open mode)";
        }
        return result;
    }

    // Use shard-local routing mode (hot-reloadable via update_routing_config)
    auto routing_mode = g_shard_state ? shard_state().config.routing_mode
                                      : RoutingConfig::RoutingMode::PREFIX;

    // Effective prefix length used for the lookup (in tokens). Used to
    // populate matched_prefix_depth on cache_hit so the telemetry sink can
    // plot a prefix-reuse-depth histogram per bucket. NOT the ART's
    // internal path-compressed depth — that lives behind get_backend_for_prefix.
    const size_t effective_prefix_len = g_shard_state
        ? routing_key_length(tokens.size(), prefix_boundary,
                             shard_state().config.prefix_token_length,
                             shard_state().config.block_alignment)
        : tokens.size();

    if (routing_mode == RoutingConfig::RoutingMode::PREFIX) {
        // PREFIX mode: ART lookup + consistent hash fallback (learns routes)
        result.routing_mode = "prefix";
        auto prefix_result = get_backend_for_prefix(tokens, request_id, prefix_boundary, estimated_cost);

        if (prefix_result.backend_id.has_value()) {
            result.backend_id = prefix_result.backend_id.value();
            result.cache_hit = prefix_result.art_hit;
            result.was_load_redirect = prefix_result.was_load_redirect;
            result.backend_load_at_decision = prefix_result.backend_load_at_decision;
            result.was_cost_redirect = prefix_result.was_cost_redirect;
            result.was_fast_lane = prefix_result.was_fast_lane;
            result.backend_cost_at_decision = prefix_result.backend_cost_at_decision;
            result.original_selected = prefix_result.original_selected;
            if (prefix_result.art_hit) {
                result.matched_prefix_depth = static_cast<uint32_t>(effective_prefix_len);
            }
        } else {
            result.error_message = "No backends registered";
        }
    } else if (routing_mode == RoutingConfig::RoutingMode::HASH) {
        // HASH mode: consistent hash only (no ART, no learning)
        // Use this to measure baseline hash performance vs ART
        result.routing_mode = "hash";
        auto hash_backend = get_backend_by_hash(tokens, request_id);

        if (hash_backend.has_value()) {
            result.backend_id = hash_backend.value();
            result.cache_hit = true;  // Hash always provides affinity
            result.original_selected = hash_backend.value();
            result.matched_prefix_depth = static_cast<uint32_t>(effective_prefix_len);
        } else {
            result.error_message = "No backends registered";
        }
    } else if (routing_mode == RoutingConfig::RoutingMode::LEAST_LOADED) {
        // LEAST_LOADED mode: lowest capacity-adjusted composite load, no
        // affinity. The benchmark's strongest no-affinity baseline: it reads
        // the same live load signal the PREFIX divert policy reads, so
        // prefix-vs-least_loaded isolates what affinity adds over balancing.
        result.routing_mode = "least_loaded";
        auto ll_id = select_least_loaded_backend(estimated_cost);

        if (ll_id.has_value()) {
            result.backend_id = ll_id.value();
            result.cache_hit = false;  // Never consults the ART
            result.original_selected = ll_id.value();
            result.backend_load_at_decision =
                static_cast<double>(get_composite_backend_load(ll_id.value()));
            // matched_prefix_depth stays 0 — no affinity.
        } else {
            result.error_message = "No backends registered";
        }
    } else {
        // RANDOM mode: weighted random selection (baseline, no affinity)
        result.routing_mode = "random";
        auto random_id = get_random_backend();

        if (random_id.has_value()) {
            result.backend_id = random_id.value();
            result.cache_hit = false;  // Random never uses cache
            result.original_selected = random_id.value();
            // matched_prefix_depth stays 0 — random routing has no affinity.
        } else {
            result.error_message = "No backends registered";
        }
    }

    return result;
}

std::optional<seastar::socket_address> RouterService::get_backend_address(BackendId id) const {
    if (!g_shard_state) return std::nullopt;
    auto& state = shard_state();
    auto it = state.backends.find(id);
    if (it != state.backends.end()) {
        return it->second.addr;
    }
    return std::nullopt;
}

bool RouterService::backend_supports_token_ids(BackendId id) const {
    if (!g_shard_state) return false;
    auto& state = shard_state();
    auto it = state.backends.find(id);
    if (it != state.backends.end()) {
        return it->second.supports_token_ids;
    }
    // Backend not found — safe default: don't inject unknown fields
    return false;
}

BackendType RouterService::backend_type(BackendId id) const {
    if (!g_shard_state) return BackendType::VLLM;
    auto& state = shard_state();
    auto it = state.backends.find(id);
    if (it != state.backends.end()) {
        return it->second.type;
    }
    // Backend not found — VLLM is the historical default and matches the
    // assumption baked into existing learning/scrape paths.
    return BackendType::VLLM;
}

bool RouterService::should_cache_routes_for(BackendId id) const {
    // Safe default true: backend registration propagates across shards
    // asynchronously, so a gossip-delivered route may arrive on a shard
    // that hasn't yet seen the backend. Defaulting to false here would
    // silently drop those.
    if (!g_shard_state) return true;
    auto& state = shard_state();
    auto it = state.backends.find(id);
    if (it == state.backends.end()) return true;
    // No-cache set: types where Ranvier can't usefully drive prefix
    // affinity. The reason is routing opacity, not the absence of a
    // backend cache — Cerebras and similar managed-API endpoints DO
    // have a KV cache (every autoregressive transformer does; on
    // Cerebras it lives in on-wafer SRAM, not GPU HBM), but the
    // provider's own scheduler load-balances requests across instances
    // we can't see or pin to. ART entries pointing at this BackendId
    // would mean "send prefix P to api.cerebras.ai" — which we already
    // do for every request to that backend regardless of ART state.
    //
    // OPENAI_COMPATIBLE is intentionally NOT here: it's a catch-all
    // covering self-hosted shims (e.g. SGLang behind an OpenAI-
    // compatible API) where Ranvier IS the one choosing which
    // instance to hit, so affinity earns the usual benefit. A per-
    // deployment opt-out is the right tool for the rare shim that
    // doesn't cache, not a type-level rule.
    return it->second.type != BackendType::CEREBRAS;
}

std::optional<BackendId> RouterService::get_random_backend() {
    if (!g_shard_state) return std::nullopt;
    auto& state = shard_state();

    if (state.backend_ids.empty()) {
        return std::nullopt;
    }

    auto live_infos = state.get_live_backend_infos();

    // Pool-role filter: random selection has no affinity concept, so DECODE
    // pools are excluded. Availability valve: if only decode pools are live,
    // waive the filter — random/fail-open routing must not invent a 503.
    {
        std::vector<std::pair<BackendId, const BackendInfo*>> eligible;
        eligible.reserve(live_infos.size());
        for (const auto& entry : live_infos) {
            if (entry.second->pool_role != PoolRole::DECODE) {
                eligible.push_back(entry);
            }
        }
        if (eligible.empty() && !live_infos.empty()) {
            state.stats.pool_role_fallbacks++;
            log_router.debug("Pool-role valve: only decode-role backends live; "
                             "random selection over the full live set");
        } else {
            live_infos = std::move(eligible);
        }
    }

    // Pass 1: find the highest priority group (lowest priority number)
    // and accumulate its total weight — no heap allocation needed.
    uint32_t min_priority = std::numeric_limits<uint32_t>::max();
    for (const auto& [id, info] : live_infos) {
        if (info->weight > 0 && info->priority < min_priority) {
            min_priority = info->priority;
        }
    }

    if (min_priority == std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;  // No live backends with weight > 0
    }

    // Saturate the accumulator: pathological/operator-misconfigured weights
    // must not wrap uint64_t and feed `dist(0, -1)` (audit H7, Hard Rule #11).
    constexpr uint64_t kMaxTotalWeight = std::numeric_limits<uint64_t>::max() / 2;
    uint64_t total_weight = 0;
    for (const auto& [id, info] : live_infos) {
        if (info->priority == min_priority && info->weight > 0) {
            total_weight = (total_weight > kMaxTotalWeight - info->weight)
                ? kMaxTotalWeight
                : total_weight + info->weight;
        }
    }
    // Invariant: min_priority was set from a weight>0 backend in the same
    // live_infos snapshot, so total_weight > 0 here. Defend against future
    // refactors breaking that invariant in release builds where the assert
    // below is compiled out — never feed uniform_int_distribution(0, -1).
    if (total_weight == 0) {
        return std::nullopt;
    }
    assert(total_weight > 0);

    // Pass 2: weighted random selection over the highest-priority candidates
    std::uniform_int_distribution<uint64_t> dist(0, total_weight - 1);
    uint64_t roll = dist(state.rng);

    uint64_t cumulative = 0;
    BackendId last_candidate = 0;
    for (const auto& [id, info] : live_infos) {
        if (info->priority != min_priority || info->weight == 0) continue;
        cumulative += info->weight;
        last_candidate = id;
        if (roll < cumulative) {
            return id;
        }
    }

    // Fallback (shouldn't reach here)
    return last_candidate;
}

// ============================================================================
// select_least_loaded_backend() - LEAST_LOADED mode (HOT PATH)
// ============================================================================
//
// HARD RULE #1 (No Blocking on Hot Path): shard-local reads only. The load
// signal is get_capacity_adjusted_load(), the same function the PREFIX mode's
// bounded-load divert and least-loaded placement consult: local in-flight
// count + the cross-shard in-flight mirror (cross_shard_load_sync) + the
// scraped GPU score and cache-headroom terms when their weights are non-zero.
// Under the shipping defaults (weights 0) it is the node's live in-flight count.
//
// Candidate set and valves mirror get_random_backend(): live backends, DECODE
// pools excluded unless nothing else is live, highest priority group, weight
// > 0. Ties (an idle fleet, or equal queues) are broken uniformly at random
// so the arm does not herd onto the lowest backend id and behave like a
// single-backend fleet at low load.
//
std::optional<BackendId> RouterService::select_least_loaded_backend(double estimated_cost) {
    if (!g_shard_state) return std::nullopt;
    auto& state = shard_state();

    if (state.backend_ids.empty()) {
        return std::nullopt;
    }

    auto live_infos = state.get_live_backend_infos();

    // Pool-role filter with the same availability valve as get_random_backend().
    {
        std::vector<std::pair<BackendId, const BackendInfo*>> eligible;
        eligible.reserve(live_infos.size());
        for (const auto& entry : live_infos) {
            if (entry.second->pool_role != PoolRole::DECODE) {
                eligible.push_back(entry);
            }
        }
        if (eligible.empty() && !live_infos.empty()) {
            state.stats.pool_role_fallbacks++;
            log_router.debug("Pool-role valve: only decode-role backends live; "
                             "least-loaded selection over the full live set");
        } else {
            live_infos = std::move(eligible);
        }
    }

    // Highest priority group (lowest priority number) among weight > 0 backends.
    uint32_t min_priority = std::numeric_limits<uint32_t>::max();
    for (const auto& [id, info] : live_infos) {
        if (info->weight > 0 && info->priority < min_priority) {
            min_priority = info->priority;
        }
    }
    if (min_priority == std::numeric_limits<uint32_t>::max()) {
        return std::nullopt;  // No live backends with weight > 0
    }

    // Min scan. `ties` is bounded by the live backend count (Hard Rule #4:
    // bounded by design, no growth beyond the fleet size).
    uint64_t best_load = std::numeric_limits<uint64_t>::max();
    std::vector<BackendId> ties;
    ties.reserve(live_infos.size());
    for (const auto& [id, info] : live_infos) {
        if (info->priority != min_priority || info->weight == 0) continue;
        const uint64_t load = get_capacity_adjusted_load(id, estimated_cost);
        if (load < best_load) {
            best_load = load;
            ties.clear();
            ties.push_back(id);
        } else if (load == best_load) {
            ties.push_back(id);
        }
    }
    if (ties.empty()) {
        return std::nullopt;  // Unreachable: min_priority came from this set
    }

    BackendId chosen = ties[0];
    if (ties.size() > 1) {
        std::uniform_int_distribution<size_t> dist(0, ties.size() - 1);
        chosen = ties[dist(state.rng)];
    }

    log_router.debug("Least-loaded routing: backend {} (load={}, ties={})",
                     chosen, best_load, ties.size());
    return chosen;
}

// ============================================================================
// get_backend_for_prefix() - ART Lookup + Hash Fallback (HOT PATH)
// ============================================================================
//
// HARD RULE #1 (No Blocking on Hot Path):
// This function performs the core prefix-affinity routing. It MUST be lock-free:
//   - RadixTree::lookup() traverses the ART in O(key_length) without locks
//   - Backend filtering uses shard-local vectors and sets (no cross-shard access)
//   - Hash computation (FNV-1a) is pure CPU with no allocations
//   - std::sort on live_backends is O(n log n) but n is typically small (<100)
//
// Two-phase routing strategy:
//   1. ART lookup for longest prefix match (cache hit = route to learned backend)
//   2. Consistent hash fallback for cache miss (deterministic, will be learned)
//
// The prefix_boundary parameter enables system-message-aware routing: when set,
// routes are stored/looked up at the shared prefix boundary rather than the
// full token sequence, improving KV-cache reuse for multi-turn conversations.
//

// The provider-lookup key for the scoring pass: the anchor backend's operator
// labels, read from the shard-local BackendInfo the scorer already consults.
// An unknown anchor yields a default key (unlabeled) — resolve_scoring_weights
// then just misses the override map and returns the configured baseline.
static RoutingWeightsKey weights_key_for(const ShardLocalState& state, BackendId anchor) {
    auto it = state.backends.find(anchor);
    if (it == state.backends.end()) {
        return RoutingWeightsKey{};
    }
    return RoutingWeightsKey{it->second.model_family, it->second.type,
                             it->second.hardware_label};
}

PrefixRouteResult RouterService::get_backend_for_prefix(const std::vector<int32_t>& tokens,
                                                         const std::string& request_id,
                                                         size_t prefix_boundary,
                                                         double estimated_cost) {
    if (!g_shard_state) return {};
    auto& state = shard_state();

    if (state.backend_ids.empty()) {
        return {};
    }

    auto live_backends = state.get_live_backends();
    if (live_backends.empty()) {
        return {};
    }

    // Determine prefix length for hash fallback:
    // 1. If prefix_boundary is valid (at least one block and <= tokens.size()),
    //    use it. This ensures consistent hashing across cluster nodes for
    //    requests with the same system message but different user queries.
    // 2. Otherwise, fall back to prefix_token_length (default: 128)
    //
    // NOTE (BACKLOG §21): the prefix_boundary branch is deliberately NOT capped —
    // hashing the full system message is what makes requests sharing it co-locate
    // for cache reuse, and hash_prefix's cost scales with this length. Do NOT cap
    // it for speed without preserving correctness: any cap must be a
    // block_alignment multiple applied consistently to this lookup, BOTH learn
    // paths, and the X-Ranvier-Prefix-Hash header, or the kv_event_ledger's
    // boundary-identity invariant breaks and native-KV route-learning stops
    // matching routing lookups. If ever needed, gate it behind an opt-in
    // prefix_hash_max_tokens (default unbounded), not a default change.
    const size_t prefix_len = routing_key_length(tokens.size(), prefix_boundary,
                                                 state.config.prefix_token_length,
                                                 state.config.block_alignment);
    if (prefix_len == 0) {
        // No tokens to route on — fall back to the first role-eligible
        // backend (not an ART hit). A token-less request is fresh traffic,
        // so DECODE pools are skipped here too; if only decode pools are
        // live, the first one serves (same availability-first posture as
        // the pool-role valve, without the stats/log ceremony on a
        // degenerate path).
        BackendId fallback = live_backends[0];
        for (BackendId id : live_backends) {
            if (state.role_eligible(id)) {
                fallback = id;
                break;
            }
        }
        PrefixRouteResult r;
        r.backend_id = fallback;
        r.original_selected = fallback;
        return r;
    }

    // HYBRID ROUTING: ART lookup first, hash fallback
    //
    // 1. ART provides "Longest Prefix Match" - finds the longest known prefix
    //    that matches the beginning of this request. This enables partial
    //    prefix matching for similar requests with different suffixes.
    //
    // 2. If ART finds a match, we route to that backend (affinity to learned route)
    //
    // 3. If no match in ART, we use consistent hashing on the prefix for
    //    deterministic routing. The route will be learned after success.

    // Track which branch selected the anchor for the scoring pass below
    BackendId selected = 0;
    bool art_hit = false;
    // Hash values only computed in the hash fallback path; declared here for debug logging
    uint64_t prefix_hash = 0;
    int32_t hash_index = 0;
    // Cache-residency downgrade: when an ART hit points at a backend whose
    // gossiped residency is below threshold, we treat it as a likely miss and
    // exclude that (cache-cold) backend from the load-based fallback. 0 = none.
    BackendId residency_cold_backend = 0;
    // ART anchor's reported residency (-1 = no signal); feeds the optional
    // residency discount on the affinity term in the scoring pass.
    double anchor_residency = -1.0;
    // Pool-role availability valve: set when the miss path found only
    // DECODE pools live and waived the role filter for this request.
    bool role_valve = false;

    // Step 1: Try ART lookup for longest prefix match
    RadixTree* tree = state.tree.get();
    if (tree) {
        std::span<const TokenId> token_span(tokens.data(), tokens.size());
        auto art_result = tree->lookup(token_span);

        if (art_result.has_value()) {
            BackendId art_backend = art_result.value();

            // Verify the backend is still live
            if (std::find(live_backends.begin(), live_backends.end(), art_backend) != live_backends.end()) {
                // Cache-residency check: the ART route records where the prefix
                // was last *served*, not whether the backend still *holds* it in
                // KV cache. If a cluster peer (or our own scrape) reports the
                // backend's residency below the configured threshold, the prefix
                // has likely been evicted under cache pressure — honoring the
                // route would pay a cache miss while believing we hit. Treat it
                // as a miss and fall through to load-based selection, skipping
                // this cache-cold backend (only when an alternative exists).
                // Residency: prefer the VERIFIED native signal when this
                // backend's KV-event stream is fresh — presence of (request
                // prefix hash, backend) in prefix_hash_index is then an exact
                // mirror of the backend's cache at this routing depth, fed by
                // vLLM BlockStored/BlockRemoved events. Without stream
                // freshness, fall back to the probabilistic gossiped estimate
                // and its threshold gate (the engine-agnostic path).
                //
                // A verified-cold home is NOT downgraded to miss placement.
                // Measured 2026-10-10/11 (kvevents run 1, kvablate runs 1-2,
                // 13B 20u fitted set vs least_loaded): treating it as a miss
                // re-placed the prefix on the least-loaded backend and
                // re-learned it there, so every evicted block became a home
                // migration plus a cold prefill, ~110 of them per 10-minute arm
                // on 16 prefixes; KV hits fell 68% -> 22-27%, Gini rose 0.08 ->
                // 0.14-0.19 and P99 went from -12% to +77..+188% against
                // least_loaded. The exact signal is used the other way: another
                // verified holder of the hash takes the request as a hit and
                // becomes the learned home; with none, the home keeps it and
                // re-prefills (the stream-off behaviour). The load divert cap
                // still applies afterwards exactly as for any hit.
                bool cache_cold = false;
                // Verified-cold verdicts are counted at the DECISION below,
                // not here: with one live backend the cold route is honored,
                // and counting a downgrade at the verdict would report the
                // same decision as both a downgrade and a cache hit (I-8).
                bool native_verified_cold = false;
                // The native index decides only what it can vouch for. Presence
                // needs a fresh stream. Absence ("evicted") also needs the stream
                // complete since a known-empty cache: after a RESET or a trimmed
                // connect-backfill the index misses blocks the backend still
                // holds, and reading that silence as eviction would redirect
                // requests off a warm home. Anything the index cannot vouch for
                // falls through to the probabilistic gate below.
                // The index only tracks block chains to kv_native_indexed_depth
                // tokens, so at a deeper routing depth its silence means
                // "unknown", never "evicted" (counted so the compare can show it).
                const bool native_stream_fresh =
                    state.config.kv_residency_freshness_ttl.count() > 0 &&
                    state.native_residency_fresh(art_backend);
                const bool within_indexed_depth =
                    prefix_len <= state.config.kv_native_indexed_depth;
                if (native_stream_fresh && !within_indexed_depth) {
                    state.stats.native_verified_depth_skips++;
                }
                bool native_decided = false;
                if (native_stream_fresh && within_indexed_depth) {
                    uint64_t request_hash = hash_prefix(tokens.data(), prefix_len,
                                                        state.config.block_alignment);
                    state.note_routing_key(request_hash, prefix_len);
                    auto idx_it = state.prefix_hash_index.find(request_hash);
                    bool resident = idx_it != state.prefix_hash_index.end() &&
                                    idx_it->second.contains(art_backend);
                    if (resident) {
                        native_decided = true;
                        anchor_residency = 1.0;
                        state.stats.native_verified_hits++;
                    } else if (!state.native_absence_trusted(art_backend)) {
                        // Fresh but incomplete: absence is "unknown".
                        state.stats.native_absence_untrusted++;
                    } else {
                        native_decided = true;
                        native_verified_cold = true;
                        // Least-loaded other verified holder, then lower id.
                        ShardLocalState::VerifiedHolders holders;
                        const size_t holder_count = state.verified_holders_of(
                            request_hash, live_backends, art_backend, holders);
                        BackendId holder = 0;
                        uint64_t holder_load = 0;
                        for (size_t h = 0; h < holder_count; ++h) {
                            const BackendId cand = holders[h];
                            uint64_t load = get_composite_backend_load(cand);
                            if (holder == 0 || load < holder_load ||
                                (load == holder_load && cand < holder)) {
                                holder = cand;
                                holder_load = load;
                            }
                        }
                        if (holder != 0) {
                            // Verified hit on the least-loaded other holder; it
                            // becomes the learned home (original_selected).
                            art_backend = holder;
                            anchor_residency = 1.0;
                            native_verified_cold = false;
                            state.stats.native_holder_redirects++;
                        } else {
                            // No other holder: stay home and re-prefill. Residency
                            // 0.0 is informational for the scorer only; cache_cold
                            // stays false so no downgrade / re-placement happens.
                            anchor_residency = 0.0;
                        }
                    }
                }
                if (!native_decided) {
                    if (state.config.cache_residency_threshold > 0.0 ||
                        state.config.scoring.residency_weight > 0.0) {
                        anchor_residency = get_cached_residency(art_backend);
                    }
                    cache_cold = (anchor_residency >= 0.0 &&
                                  anchor_residency < state.config.cache_residency_threshold);
                }

                if (cache_cold && live_backends.size() > 1) {
                    // Likely-stale route: downgrade to the hash/load fallback.
                    // The router_residency_route_downgrades_total metric reads
                    // this stat directly (registered in RouterService metrics).
                    residency_cold_backend = art_backend;
                    state.stats.residency_downgrades++;
                    if (native_verified_cold) {
                        state.stats.native_verified_downgrades++;
                    }
                    log_router.debug("[{}] ART backend {} cache-cold (residency={:.2f} < {:.2f}); "
                                     "downgrading prefix hit to load-based selection",
                                     request_id, art_backend, anchor_residency,
                                     state.config.cache_residency_threshold);
                    // Leave art_hit=false so Step 2 runs the load-based fallback.
                } else {
                    // ART cache hit - route to learned backend
                    state.stats.cache_hits++;
                    state.stats.prefix_affinity_routes++;
                    if (native_verified_cold) {
                        // Verified-cold with no other verified holder: the home
                        // keeps the request and re-prefills. Counted separately
                        // so verified hits, holder redirects and cold-honored
                        // stay pairwise disjoint per decision.
                        state.stats.native_verified_cold_honored++;
                    }
                    if (g_metrics) {
                        metrics().record_cache_hit();
                        // Record prefix hit by compression tier
                        auto bi = state.backends.find(art_backend);
                        double cr = (bi != state.backends.end()) ? bi->second.compression_ratio : 1.0;
                        metrics().record_prefix_hit_by_compression_tier(cr);
                    }

                    selected = art_backend;
                    art_hit = true;
                }
            } else {
                // Backend is dead/draining, fall through to hash-based selection
                log_router.debug("[{}] ART backend {} is unavailable, using hash fallback",
                                 request_id, art_backend);
            }
        }
    }

    // Step 2: No ART match (or backend unavailable, or residency-downgraded) —
    // hash fallback. Dispatch to configured hash strategy.
    if (!art_hit) {
        prefix_hash = hash_prefix(tokens.data(), prefix_len, state.config.block_alignment);
        state.note_routing_key(prefix_hash, prefix_len);

        // Miss-path candidate filter, two composed exclusions:
        //   - the residency-cold backend (the downgrade above only fires when
        //     an alternative exists, so this exclusion alone never empties
        //     the set);
        //   - DECODE-role pools (fresh prefixes never land on decode — they
        //     are affinity-only targets).
        // Valve: if the role exclusion would empty the set, waive it for
        // this request (availability outranks topology), keeping the cold
        // exclusion whose non-empty guarantee holds on its own.
        const std::vector<BackendId>* candidates = &live_backends;
        std::vector<BackendId> filtered;
        bool any_role_excluded = false;
        for (BackendId id : live_backends) {
            if (!state.role_eligible(id)) {
                any_role_excluded = true;
                break;
            }
        }
        if (residency_cold_backend != 0 || any_role_excluded) {
            filtered.reserve(live_backends.size());
            for (BackendId id : live_backends) {
                if (id == residency_cold_backend) continue;
                if (any_role_excluded && !state.role_eligible(id)) continue;
                filtered.push_back(id);
            }
            if (filtered.empty()) {
                role_valve = true;
                state.stats.pool_role_fallbacks++;
                log_router.debug("[{}] Pool-role valve: only decode-role backends live; "
                                 "miss placement over the full live set", request_id);
                for (BackendId id : live_backends) {
                    if (id != residency_cold_backend) filtered.push_back(id);
                }
            }
            candidates = &filtered;
        }

        if (state.config.miss_placement == RoutingConfig::MissPlacement::LEAST_LOADED) {
            // Least-loaded placement replaces the hash strategy for misses:
            // fewest learned routes, then lowest load, then probe order (see
            // least_loaded_placement). The hash bucket is kept only to count
            // how often placement moved off it.
            hash_index = jump_consistent_hash(prefix_hash, static_cast<int32_t>(candidates->size()));
            const BackendId hash_bucket = (*candidates)[static_cast<size_t>(hash_index)];
            selected = least_loaded_placement(prefix_hash, *candidates, estimated_cost, request_id);
            if (selected == 0) selected = hash_bucket;
            if (selected != hash_bucket) {
                state.stats.miss_placements_rebalanced++;
            }
        } else
        switch (state.config.hash_strategy) {
        case RoutingConfig::HashStrategy::BOUNDED_LOAD:
            // Bounded-load has built-in load awareness — no separate step 3 needed.
            // estimated_cost enables capacity-aware fallback when headroom data is available.
            selected = bounded_load_select(prefix_hash, *candidates,
                                           state.config.bounded_load_epsilon, request_id,
                                           estimated_cost);
            break;

        case RoutingConfig::HashStrategy::P2C: {
            // Use FNV-1a of request_id as salt (or prefix_hash rotated if no request_id)
            uint64_t salt = prefix_hash;
            if (!request_id.empty()) {
                salt = FNV_OFFSET_BASIS;
                for (char c : request_id) {
                    salt ^= static_cast<uint8_t>(c);
                    salt *= FNV_PRIME;
                }
            }
            selected = p2c_select(prefix_hash, salt, *candidates,
                                  state.config.p2c_load_bias, request_id,
                                  estimated_cost);
            break;
        }

        case RoutingConfig::HashStrategy::MODULAR:
            // Simple modular hash — for benchmarking baseline only
            selected = (*candidates)[static_cast<int32_t>(prefix_hash %
                           static_cast<uint64_t>(candidates->size()))];
            break;

        case RoutingConfig::HashStrategy::JUMP:
        default:
            // Original jump consistent hash
            hash_index = jump_consistent_hash(prefix_hash, static_cast<int32_t>(candidates->size()));
            selected = (*candidates)[hash_index];
            break;
        }

        // Track headroom-influenced diverts: headroom pressure present on a
        // decision that moved off the primary hash bucket. A primary-bucket
        // selection cannot have been headroom-diverted; a moved selection
        // with pressure present may still be load-driven — exact attribution
        // would need a second selection pass without the headroom term,
        // deliberately not paid on the hot path. Only BOUNDED_LOAD and P2C
        // consume the capacity-adjusted load; both anchor on the same
        // jump-hash primary bucket.
        if (estimated_cost > 0.0 && state.config.capacity_headroom_weight > 0.0 &&
            state.config.miss_placement == RoutingConfig::MissPlacement::HASH &&
            (state.config.hash_strategy == RoutingConfig::HashStrategy::BOUNDED_LOAD ||
             state.config.hash_strategy == RoutingConfig::HashStrategy::P2C)) {
            BackendId primary = (*candidates)[jump_consistent_hash(
                prefix_hash, static_cast<int32_t>(candidates->size()))];
            if (selected != primary &&
                get_capacity_adjusted_load(selected, estimated_cost) !=
                    get_composite_backend_load(selected)) {
                state.stats.headroom_redirects++;
                if (g_metrics) {
                    metrics().record_headroom_redirect();
                }
            }
        }

        // Hardware-price placement (prefer cheaper hardware on a miss) is now
        // a term in the scoring pass below — it still moves placement, not
        // just dispatch, so the learned route pins to the cheap backend.

        // This is a cache miss — the route will be learned after successful response
        state.stats.cache_misses++;
        state.stats.prefix_affinity_routes++;
        if (g_metrics) {
            metrics().record_cache_miss();
        }
    }

    // BACKLOG §21 P1: record this prefix in the hot-prefix top-K. Gated so the
    // default (telemetry off) path is a single branch. The miss path computed
    // prefix_hash above; the ART-hit path skipped it for speed, so hash once here
    // when tracking is on. touch() is O(1)/O(K) shard-local (Rule #1/#17).
    if (state.track_hot_prefixes) {
        uint64_t hot_hash = art_hit
            ? hash_prefix(tokens.data(), prefix_len, state.config.block_alignment)
            : prefix_hash;
        state.hot_prefixes.touch(hot_hash);
    }

    // ========================================================================
    // Unified weighted scoring: placement + dispatch over the live candidates
    // ========================================================================
    // One ranked pass replaces the former sequential overrides (load redirect,
    // cost redirect, hardware-cost preference). Stable terms (prefix affinity,
    // hardware price) pick the PLACEMENT — original_selected, what route
    // learning pins. Transient terms (load hinge, cost-budget hinge) pick the
    // DISPATCH — where this request goes. At the neutral default weights every
    // term reduces to the former override's exact rule; see route_scorer.hpp
    // for the term semantics and the default-weight parity contract.
    //
    // Rule #1: Lock-free — shard-local reads only, synchronous throughout.
    // Rule #4: scratch vectors bounded by live_backends.size() (≤ 256).
    // Rule #17: all loops bounded by the live backend count (≤ 256, typically
    //           <10) — well under the preemption threshold.

    // Resolve the current weights: an optional provider may override the
    // configured routing.scoring.* for this request's anchor-backend key. This
    // is a pointer/read into the off-path snapshot, NOT a per-request weight
    // computation. Stock build (or provider with no opinion): the snapshot is
    // empty, so this is a single empty-check and `state.config.scoring` is
    // returned by reference, unchanged — bit-for-bit the pre-provider path.
    const ScoringWeights& weights =
        state.scoring_weights_overrides.empty()
            ? state.config.scoring
            : resolve_scoring_weights(
                  state.scoring_weights_overrides,
                  weights_key_for(state, selected),
                  state.config.scoring);
    const auto strategy = state.config.hash_strategy;
    const bool median_strategy =
        strategy == RoutingConfig::HashStrategy::JUMP ||
        strategy == RoutingConfig::HashStrategy::MODULAR;

    // The load term applies exactly where the former Step 3 did: to ART
    // anchors (never load-vetted) and, under the load-blind JUMP/MODULAR
    // strategies, to hash anchors too. BOUNDED_LOAD/P2C hash anchors were
    // load-vetted during selection — that signal is spent; applying it again
    // would double-count load on the miss path.
    const bool load_term = state.config.load_aware_routing &&
                           (art_hit || median_strategy);
    const bool cost_term = state.config.cost_routing_enabled && estimated_cost > 0.0;

    // Hardware-price preference is miss-only: a miss recomputes the prefix
    // wherever it lands, so cheaper priced hardware wins; an ART hit stays on
    // the cache-warm backend regardless of price (recompute cost dominates
    // the hardware saving). Fires only between PRICED backends: unpriced
    // (cost_per_hour == 0) backends are never preferred and never diverted
    // from. A residency-downgraded backend is not a legal price target.
    auto sel_it = state.backends.find(selected);
    const double anchor_price =
        (sel_it != state.backends.end()) ? sel_it->second.cost_per_hour : 0.0;
    const size_t price_candidate_count =
        live_backends.size() - (residency_cold_backend != 0 ? 1 : 0);
    const bool price_term = !art_hit && weights.price_weight > 0.0 &&
                            anchor_price > 0.0 && price_candidate_count >= 2;

    // Fast path: with no active term nothing can outrank the anchor — the
    // ranking degenerates to the anchor itself. Keeps the default-config
    // BOUNDED_LOAD miss path (the hottest: every unlearned prefix) at
    // pre-scorer cost.
    if (!load_term && !cost_term && !price_term) {
        if (!request_id.empty()) {
            if (art_hit) {
                log_router.debug("[{}] Prefix affinity (ART hit): {} tokens -> backend {}",
                                 request_id, tokens.size(), selected);
            } else {
                log_router.debug("[{}] Prefix affinity (hash): {} tokens, hash={}, index={}/{} -> backend {}",
                                 request_id, prefix_len, prefix_hash, hash_index,
                                 live_backends.size(), selected);
            }
        }
        return {selected, art_hit, 0.0, false, false, false, 0.0, selected};
    }

    // Dispatch candidate set: the anchor (whatever its role — an ART route to
    // a DECODE pool is exactly the affinity that role exists for) plus the
    // role-eligible live candidates. Non-anchor DECODE pools never receive
    // diverted or fresh traffic; when the miss-path valve fired, roles are
    // waived for this request. With an unlabeled fleet this is identical to
    // live_backends. The allowance below is computed over this eligible set:
    // load competition only makes sense among legal targets.
    std::vector<BackendId> dispatch_ids;
    dispatch_ids.reserve(live_backends.size());
    for (BackendId id : live_backends) {
        if (id == selected || role_valve || state.role_eligible(id)) {
            dispatch_ids.push_back(id);
        }
    }

    // Strategy-appropriate dispatch loads, index-aligned with dispatch_ids:
    // capacity-adjusted for BOUNDED_LOAD/P2C (matches the former Step 3
    // comparisons), composite for the legacy JUMP/MODULAR median threshold.
    std::vector<uint64_t> dispatch_loads;
    dispatch_loads.reserve(dispatch_ids.size());
    for (BackendId id : dispatch_ids) {
        dispatch_loads.push_back(median_strategy
                                     ? get_composite_backend_load(id)
                                     : get_capacity_adjusted_load(id, estimated_cost));
    }

    const double allowance =
        load_term ? compute_load_allowance(strategy, dispatch_loads) : 0.0;

    // Anchor affinity: 1.0 for an ART hit, optionally discounted by reported
    // cache-cooling (residency_weight > 0; the hard gate at
    // cache_residency_threshold already ran in Step 1). Misses have no
    // cache-warm candidate — the hash anchor holds its seat through the
    // tie-break order alone, which is what preserves the deterministic hash
    // spread at neutral weights.
    double anchor_affinity = 0.0;
    if (art_hit) {
        anchor_affinity = 1.0;
        if (weights.residency_weight > 0.0 && anchor_residency >= 0.0) {
            anchor_affinity = std::max(
                0.0, 1.0 - weights.residency_weight * (1.0 - anchor_residency));
        }
    }

    // Cost-budget hinges (the former Step 4 triggers, as score penalties):
    //   small requests (fast lane on): pressure above min_pressure * imbalance
    //   all other requests:            projected pressure above the
    //                                  compression-scaled budget ceiling
    // When NO candidate has budget headroom the budget signal is saturated
    // and uninformative: all hinges drop to zero so the anchor keeps its seat
    // (the former "route anyway, best effort" path) and budget_exhausted is
    // accounted. Budgets stay advisory — reservation itself is CostBudgetGuard.
    bool small_request = false;
    std::vector<double> cost_hinges;
    std::vector<double> cost_pressures;
    if (cost_term) {
        small_request = estimated_cost < state.config.cost_routing_small_threshold &&
                        state.config.cost_routing_fast_lane;
        const double max_budget = state.config.cost_routing_max_cost;
        cost_hinges.assign(dispatch_ids.size(), 0.0);
        cost_pressures.assign(dispatch_ids.size(), 0.0);

        double min_pressure = std::numeric_limits<double>::max();
        for (size_t i = 0; i < dispatch_ids.size(); ++i) {
            cost_pressures[i] = get_backend_cost(dispatch_ids[i]) / max_budget;
            min_pressure = std::min(min_pressure, cost_pressures[i]);
        }

        if (small_request) {
            const double imbalance = state.config.cost_routing_imbalance_factor;
            for (size_t i = 0; i < dispatch_ids.size(); ++i) {
                cost_hinges[i] =
                    std::max(0.0, cost_pressures[i] - min_pressure * imbalance);
            }
        } else {
            bool any_headroom = false;
            for (size_t i = 0; i < dispatch_ids.size(); ++i) {
                auto it = state.backends.find(dispatch_ids[i]);
                const double compression =
                    (it != state.backends.end()) ? it->second.compression_ratio : 1.0;
                const double budget =
                    (it != state.backends.end()) ? it->second.current_cost_budget : 0.0;
                const double press_after =
                    (budget + estimated_cost) / (max_budget * compression);
                cost_hinges[i] = std::max(0.0, press_after - 1.0);
                if (cost_hinges[i] == 0.0) {
                    any_headroom = true;
                }
            }
            if (!any_headroom) {
                std::fill(cost_hinges.begin(), cost_hinges.end(), 0.0);
                state.stats.budget_exhausted++;
                log_router.debug("[{}] Cost budget exhausted: all backends over budget, "
                                 "routing best effort without the budget term",
                                 request_id);
            }
        }
    }

    // Hardware-price advantages: eligibility encoded as advantage > 0 — both
    // ends priced, strictly cheaper, and under the overload guard (the legacy
    // median * load_imbalance_factor + floor definition over the eligible
    // candidates' composite loads). Equal price keeps the hash choice; price
    // ties among eligible candidates break toward lower composite load.
    std::vector<double> price_advantages;
    std::vector<uint64_t> composite_loads;
    if (price_term) {
        price_advantages.assign(dispatch_ids.size(), 0.0);
        composite_loads.resize(dispatch_ids.size());
        for (size_t i = 0; i < dispatch_ids.size(); ++i) {
            composite_loads[i] = get_composite_backend_load(dispatch_ids[i]);
        }
        std::vector<uint64_t> guard_loads;
        guard_loads.reserve(dispatch_ids.size());
        for (size_t i = 0; i < dispatch_ids.size(); ++i) {
            if (dispatch_ids[i] == residency_cold_backend) continue;
            guard_loads.push_back(composite_loads[i]);
        }
        const double guard_threshold =
            compute_load_allowance(RoutingConfig::HashStrategy::JUMP, guard_loads);

        for (size_t i = 0; i < dispatch_ids.size(); ++i) {
            const BackendId id = dispatch_ids[i];
            if (id == selected || id == residency_cold_backend) continue;
            auto it = state.backends.find(id);
            if (it == state.backends.end()) continue;
            const double price = it->second.cost_per_hour;
            if (price <= 0.0 || price >= anchor_price) continue;
            if (static_cast<double>(composite_loads[i]) > guard_threshold) continue;
            price_advantages[i] = (anchor_price - price) / anchor_price;
        }
    }

    std::vector<ScoreCandidate> scored;
    scored.reserve(dispatch_ids.size());
    size_t anchor_index = 0;
    for (size_t i = 0; i < dispatch_ids.size(); ++i) {
        ScoreCandidate c;
        c.id = dispatch_ids[i];
        c.is_anchor = (c.id == selected);
        if (c.is_anchor) {
            anchor_index = i;
        }
        c.affinity = c.is_anchor ? anchor_affinity : 0.0;
        c.load = static_cast<double>(dispatch_loads[i]);
        c.load_allowance = allowance;
        if (cost_term) {
            c.cost_hinge = cost_hinges[i];
            c.cost_pressure = cost_pressures[i];
        }
        if (price_term) {
            c.price_advantage = price_advantages[i];
            c.price_tiebreak_load = static_cast<double>(composite_loads[i]);
        }
        scored.push_back(c);
    }

    // BOUNDED_LOAD spillover tie order: when an ART anchor forfeits its
    // allowance, every under-allowance candidate scores equal (zero hinge, no
    // affinity) and the scorer's tie keys pick the target: least loaded
    // first, then jump-probe rank. Probe ranks are filled here so equal-load
    // targets stay deterministic and cluster-consistent; they no longer
    // outrank load (the first-under-cap rule stranded the coldest backend,
    // see bounded_load_select). Filled only for under-allowance candidates so
    // the saturated case falls through to the least-loaded key unchanged.
    //
    // Replication by diversion (routing.replication.max_holders >= 1, BACKLOG
    // section 28) marks the same forfeiting hits' under-allowance verified
    // holders holder_rank 0, so a backend the native stream shows holding
    // the prefix outranks every colder stranger: the divert is a hit instead
    // of a one-off prefill whose copy is evicted before anything reads it.
    // Only placement (original_selected) is learned, so a holder is never a
    // second home. Inert with the stream off (TTL 0) or beyond the indexed
    // depth, where the index cannot vouch for anything; the hit path's
    // depth-skip counter already counted that request.
    //
    // With max_holders >= 2 and no holder under allowance, holders (anchor
    // included) are counted at any load:
    //   below the cap: the lowest-probe-rank under-allowance stranger with a
    //     fresh stream is the designated replica (holder_rank 1). Stateless:
    //     same hash, same sorted live set, so every shard on every node sends
    //     this prefix's overflow to the same backend, which the stream then
    //     confirms as a holder. Probe order chooses only where a prefix's
    //     first replica is born, never the target of every divert. A fresh
    //     stream is required so the replica can be confirmed and counted.
    //   at the cap: scored narrows to the holders, so the least-loaded holder
    //     serves the hit over allowance (a queued hit on a warm backend beat a
    //     cold prefill on every epsilon of the saturation suite).
    bool holders_saturated = false;
    if (load_term && strategy == RoutingConfig::HashStrategy::BOUNDED_LOAD &&
        art_hit && load_hinge(scored[anchor_index].load, allowance) > 0.0) {
        prefix_hash = hash_prefix(tokens.data(), prefix_len, state.config.block_alignment);
        state.note_routing_key(prefix_hash, prefix_len);
        const auto n = static_cast<int32_t>(dispatch_ids.size());
        for (int32_t probe = 0; probe < n; ++probe) {
            int32_t idx = jump_consistent_hash(prefix_hash + static_cast<uint64_t>(probe), n);
            auto& cand = scored[static_cast<size_t>(idx)];
            if (cand.probe_rank == std::numeric_limits<uint32_t>::max() &&
                load_hinge(cand.load, allowance) == 0.0) {
                cand.probe_rank = static_cast<uint32_t>(probe);
            }
        }

        if (state.config.replication_max_holders >= 1 &&
            state.config.kv_residency_freshness_ttl.count() > 0 &&
            prefix_len <= state.config.kv_native_indexed_depth) {
            ShardLocalState::VerifiedHolders holders;
            const size_t holder_count =
                state.verified_holders_of(prefix_hash, live_backends, selected, holders);
            // dispatch_ids filters the sorted live set in order, so it is
            // sorted too and scored is index-aligned with it.
            bool holder_under_allowance = false;
            for (size_t h = 0; h < holder_count; ++h) {
                auto pos = std::lower_bound(dispatch_ids.begin(), dispatch_ids.end(), holders[h]);
                if (pos == dispatch_ids.end() || *pos != holders[h]) continue;
                auto& cand = scored[static_cast<size_t>(pos - dispatch_ids.begin())];
                if (load_hinge(cand.load, allowance) == 0.0) {
                    cand.holder_rank = kHolderRankVerified;
                    holder_under_allowance = true;
                }
            }

            const uint32_t max_holders = state.config.replication_max_holders;
            const size_t holders_total = holder_count + 1;  // the anchor included
            if (max_holders >= 2 && !holder_under_allowance) {
                if (holders_total < max_holders) {
                    // Only under-allowance candidates carry a probe rank, and
                    // every holder is over allowance here, so the probe-ranked
                    // candidates are exactly the non-anchor, non-holder ones.
                    size_t designated = scored.size();
                    for (size_t i = 0; i < scored.size(); ++i) {
                        const auto& cand = scored[i];
                        if (cand.is_anchor ||
                            cand.probe_rank == std::numeric_limits<uint32_t>::max()) continue;
                        if (!state.native_residency_fresh(cand.id)) continue;
                        if (designated == scored.size() ||
                            cand.probe_rank < scored[designated].probe_rank) {
                            designated = i;
                        }
                    }
                    if (designated != scored.size()) {
                        scored[designated].holder_rank = kHolderRankDesignated;
                    }
                } else {
                    // Every holder is over allowance (none was marked above).
                    // The holder buffer is <= MAX_VERIFIED_HOLDERS, so the
                    // membership scan is bounded by 64 x the live set.
                    std::erase_if(scored, [&](const ScoreCandidate& cand) {
                        if (cand.is_anchor) return false;
                        return std::find(holders.begin(), holders.begin() +
                                             static_cast<ptrdiff_t>(holder_count),
                                         cand.id) ==
                               holders.begin() + static_cast<ptrdiff_t>(holder_count);
                    });
                    for (auto& cand : scored) {
                        if (!cand.is_anchor) cand.holder_rank = kHolderRankVerified;
                    }
                    holders_saturated = true;
                }
            }
        }
    }

    const ScoreDecision decision =
        score_and_select(scored.data(), scored.size(), weights, load_term);
    const BackendId placement_backend = scored[decision.placement].id;
    const BackendId final_backend = scored[decision.dispatch].id;

    {
        const ScoreCandidate& dispatched = scored[decision.dispatch];
        if (holders_saturated) {
            state.stats.replica_holders_saturated++;
            log_router.debug("[{}] Replica cap: backend {} over allowance, holder cap {} "
                             "reached with every holder over allowance; least-loaded holder "
                             "{} serves the hit (load={:.1f})",
                             request_id, selected, state.config.replication_max_holders,
                             final_backend, dispatched.load);
        }
        if (!dispatched.is_anchor && dispatched.holder_rank == kHolderRankVerified) {
            state.stats.replica_dispatches++;
            log_router.debug("[{}] Replica dispatch: backend {} over allowance, verified "
                             "holder {} serves the hit (load={:.1f})",
                             request_id, selected, final_backend, dispatched.load);
        } else if (dispatched.holder_rank == kHolderRankDesignated) {
            state.stats.replica_designations++;
            log_router.debug("[{}] Replica designation: backend {} over allowance, no holder "
                             "under allowance; probe-order replica {} takes the hit "
                             "(probe_rank={}, load={:.1f})",
                             request_id, selected, final_backend, dispatched.probe_rank,
                             dispatched.load);
        }
    }

    // Placement divert == the hardware-price preference fired. Stable and
    // learned: original_selected follows it so the route pins the prefix to
    // the backend that actually computes it.
    if (placement_backend != selected) {
        state.stats.hardware_cost_diverts++;
        auto placed_it = state.backends.find(placement_backend);
        log_router.debug("[{}] Hardware-cost preference: cache miss diverted from backend {} "
                         "(gpu_tier='{}', cost={:.2f}/h) to backend {} (gpu_tier='{}', "
                         "cost={:.2f}/h)",
                         request_id, selected,
                         sel_it != state.backends.end() ? sel_it->second.gpu_tier : "",
                         anchor_price, placement_backend,
                         placed_it != state.backends.end() ? placed_it->second.gpu_tier : "",
                         placed_it != state.backends.end() ? placed_it->second.cost_per_hour : 0.0);
    }

    bool was_load_redirect = false;
    double load_at_decision = 0.0;
    if (decision.load_diverted) {
        // Every load-driven dispatch divert counts here. (The former
        // BOUNDED_LOAD re-probe under-counted diverts that landed on the
        // primary hash bucket; the counter is unified — decisions unchanged.)
        state.stats.load_aware_fallbacks++;
        if (g_metrics) {
            metrics().record_load_aware_fallback();
        }
        // GPU-presence heuristic preserved from the former pipeline: answers
        // "are GPU metrics influencing routing?", not precise per-redirect
        // attribution.
        auto gpu_score = get_cached_gpu_load(placement_backend);
        if (gpu_score >= 0.0) {
            was_load_redirect = true;
            load_at_decision = gpu_score;
            state.stats.gpu_load_redirects++;
            log_router.debug("[{}] GPU load redirect: backend {} overloaded (gpu_load={:.2f}), "
                             "redirected to backend {}",
                             request_id, placement_backend, gpu_score, final_backend);
        } else {
            log_router.debug("[{}] Load-aware divert: backend {} over allowance "
                             "(load={:.1f} > {:.1f}), routing to backend {}",
                             request_id, placement_backend,
                             scored[decision.placement].load, allowance, final_backend);
        }
    }

    bool was_cost_redirect = false;
    bool was_fast_lane = false;
    double cost_at_decision = 0.0;
    if (cost_term) {
        cost_at_decision = get_backend_cost(final_backend);
        if (decision.cost_diverted) {
            was_cost_redirect = true;
            state.stats.cost_redirects++;
            if (small_request) {
                was_fast_lane = true;
                state.stats.fast_lane_routes++;
            }
            log_router.debug("[{}] Cost-budget divert: backend {} (hinge={:.3f}) -> "
                             "backend {} (budget={:.1f}, fast_lane={})",
                             request_id, placement_backend,
                             scored[decision.placement].cost_hinge,
                             final_backend, cost_at_decision, was_fast_lane);
        }
    }

    if (!request_id.empty() && final_backend == selected && !was_cost_redirect) {
        if (art_hit) {
            log_router.debug("[{}] Prefix affinity (ART hit): {} tokens -> backend {}",
                             request_id, tokens.size(), selected);
        } else {
            log_router.debug("[{}] Prefix affinity (hash): {} tokens, hash={}, index={}/{} -> backend {}",
                             request_id, prefix_len, prefix_hash, hash_index, live_backends.size(), selected);
        }
    }

    return {final_backend, art_hit, load_at_decision, was_load_redirect,
            was_cost_redirect, was_fast_lane, cost_at_decision, placement_backend};
}

std::optional<BackendId> RouterService::get_backend_by_hash(const std::vector<int32_t>& tokens,
                                                             const std::string& request_id) {
    // HASH-ONLY mode: consistent hashing without ART lookup or learning
    // This provides a baseline to measure ART's added value:
    // - Same prefix → same backend (deterministic)
    // - Different suffix on same prefix → likely different backend (no LPM)
    if (!g_shard_state) return std::nullopt;
    auto& state = shard_state();

    if (state.backend_ids.empty()) {
        return std::nullopt;
    }

    auto live_backends = state.get_live_backends();
    if (live_backends.empty()) {
        return std::nullopt;
    }

    // Pool-role filter: hash mode has no affinity concept, so DECODE pools
    // are excluded. Valve: when only decode pools are live, waive the filter
    // (availability outranks topology).
    {
        std::vector<BackendId> eligible;
        eligible.reserve(live_backends.size());
        for (BackendId id : live_backends) {
            if (state.role_eligible(id)) eligible.push_back(id);
        }
        if (eligible.empty()) {
            state.stats.pool_role_fallbacks++;
            log_router.debug("[{}] Pool-role valve: only decode-role backends live; "
                             "hash selection over the full live set", request_id);
        } else if (eligible.size() != live_backends.size()) {
            live_backends = std::move(eligible);
        }
    }

    // Extract prefix (first N tokens)
    size_t prefix_len = std::min(tokens.size(), state.config.prefix_token_length);
    if (prefix_len == 0) {
        return live_backends[0];
    }

    // Consistent hash on prefix tokens — dispatch to configured strategy
    uint64_t prefix_hash = hash_prefix(tokens.data(), prefix_len, state.config.block_alignment);
    BackendId selected;

    switch (state.config.hash_strategy) {
    case RoutingConfig::HashStrategy::BOUNDED_LOAD:
        selected = bounded_load_select(prefix_hash, live_backends,
                                       state.config.bounded_load_epsilon, request_id);
        break;

    case RoutingConfig::HashStrategy::P2C: {
        uint64_t salt = prefix_hash;
        if (!request_id.empty()) {
            salt = FNV_OFFSET_BASIS;
            for (char c : request_id) {
                salt ^= static_cast<uint8_t>(c);
                salt *= FNV_PRIME;
            }
        }
        selected = p2c_select(prefix_hash, salt, live_backends,
                              state.config.p2c_load_bias, request_id);
        break;
    }

    case RoutingConfig::HashStrategy::MODULAR:
        selected = live_backends[static_cast<int32_t>(prefix_hash %
                       static_cast<uint64_t>(live_backends.size()))];
        break;

    case RoutingConfig::HashStrategy::JUMP:
    default: {
        int32_t index = jump_consistent_hash(prefix_hash, static_cast<int32_t>(live_backends.size()));
        selected = live_backends[index];
        break;
    }
    }

    if (!request_id.empty()) {
        log_router.debug("[{}] Hash routing: {} tokens, hash={} -> backend {}",
                         request_id, prefix_len, prefix_hash, selected);
    }

    // No ART involvement - no cache_hit/miss tracking for stats
    // (hash mode is for measuring baseline, not production metrics)
    return selected;
}

// Forward declaration: defined in Local Route Batching Implementation section below.
static bool push_local_route(ShardLocalState& state, std::vector<int32_t> tokens, BackendId backend);

// ============================================================================
// learn_route_global() - Batched Local Route Learning
// ============================================================================
//
// Instead of immediately broadcasting to all shards (O(shards) SMP messages
// per request), this function buffers the route in the shard-local
// pending_local_routes buffer. The per-shard flush timer (or buffer-full
// trigger) drains the buffer and broadcasts in a single batch.
//
// This reduces SMP message traffic from O(shards) per request to
// O(shards) per batch, dramatically reducing SMP contention under load.
//
// Validation (prefix truncation, max_route_tokens) is still performed
// inline before buffering. Gossip and cross-shard broadcast are deferred
// to flush_local_route_batch().
//
seastar::future<bool> RouterService::learn_route_global(std::vector<int32_t> tokens, BackendId backend,
                                                          const std::string& request_id,
                                                          size_t prefix_boundary) {
    // Determine effective prefix length for route storage:
    // 1. If prefix_boundary is valid (at least one block), use it (truncate to shared prefix
    //    like system messages)
    // 2. Otherwise, fall back to config.prefix_token_length (default: 128)
    //
    // prefix_boundary enables prefix-aware routing for multi-turn conversations.
    // When provided, routes are stored at the "shared prefix" boundary (e.g., system
    // message token count), so requests with the same system prompt but different
    // user queries route to the same backend for KV-cache efficiency.
    // Use shard-local config for lock-free, hot-reloadable access.
    // _config is a member on shard 0 — reading it from shard N would be a cross-shard access.
    if (!g_shard_state) return seastar::make_ready_future<bool>(false);
    const auto& cfg = g_shard_state->config;
    auto& state = shard_state();

    const size_t effective_prefix_len = routing_key_length(
        tokens.size(), prefix_boundary, cfg.prefix_token_length, cfg.block_alignment);
    const bool used_shared_prefix = prefix_boundary > 0 && effective_prefix_len == prefix_boundary;

    if (effective_prefix_len < tokens.size()) {
        tokens.resize(effective_prefix_len);
    }

    // ========================================================================
    // Business-Layer Token Count Validation
    // ========================================================================
    // Validate token count AFTER truncation to enforce business-level limits.
    // This check belongs in RouterService (business layer), not persistence.
    // The persistence layer only handles serialization and storage.
    if (cfg.max_route_tokens > 0 && tokens.size() > cfg.max_route_tokens) {
        log_router.warn("Route rejected: {} tokens exceeds limit {} (backend={}, request={})",
                        tokens.size(), cfg.max_route_tokens, backend,
                        request_id.empty() ? "N/A" : request_id);
        return seastar::make_ready_future<bool>(false);
    }

    // ========================================================================
    // Deduplication: skip if ART already maps this prefix to the same backend
    // ========================================================================
    // O(k) shard-local lookup — no SMP message, no future. Benign TOCTOU
    // race: another shard could evict between check and insert, but redundant
    // inserts are safe. The goal is eliminating the common case (§21.7).
    RadixTree* tree = state.tree.get();
    if (tree) {
        std::span<const TokenId> token_span(tokens.data(), tokens.size());
        auto existing = tree->lookup(token_span);
        if (existing.has_value() && existing.value() == backend) {
            state.stats.routes_deduplicated_pre_buffer++;
            log_router.debug("[{}] Route dedup: prefix ({} tokens) -> backend {} already in ART, skipping",
                             request_id.empty() ? "N/A" : request_id, tokens.size(), backend);
            return seastar::make_ready_future<bool>(false);
        }
        // Under least-loaded placement the prefix's backend is settled by the
        // placement plus cluster convergence (lowest backend id wins). A
        // first-byte learn that disagrees — the request was dispatched before
        // convergence landed — must not move it back: that re-opens the
        // conflict for one gossip round per in-flight request. Skip it while
        // the settled backend is live; a dead or draining one may be replaced.
        if (existing.has_value() &&
            cfg.miss_placement == RoutingConfig::MissPlacement::LEAST_LOADED) {
            auto bit = state.backends.find(existing.value());
            const bool settled_live = bit != state.backends.end() &&
                                      !bit->second.is_draining &&
                                      !state.dead_backends.contains(existing.value());
            if (settled_live) {
                state.stats.routes_deduplicated_pre_buffer++;
                log_router.debug("[{}] Route settled: prefix ({} tokens) -> backend {} already placed; "
                                 "not moving it to backend {} (miss_placement=least_loaded)",
                                 request_id.empty() ? "N/A" : request_id, tokens.size(),
                                 existing.value(), backend);
                return seastar::make_ready_future<bool>(false);
            }
        }
    }

    // Log route learning with request_id before buffering
    if (!request_id.empty()) {
        if (used_shared_prefix) {
            log_router.info("[{}] Buffering route: {} tokens (shared_prefix) -> backend {}",
                            request_id, tokens.size(), backend);
        } else {
            log_router.info("[{}] Buffering route: {} tokens (default_prefix) -> backend {}",
                            request_id, tokens.size(), backend);
        }
    }

    // Buffer the route for batched broadcast (no SMP messages on hot path)
    return buffer_local_route(std::move(tokens), backend).then([] { return true; });
}

seastar::future<> RouterService::learn_route_global_multi(std::vector<int32_t> tokens, BackendId backend,
                                                           const std::string& request_id,
                                                           const std::vector<size_t>& prefix_boundaries) {
    // Multi-depth route learning: store routes at each provided boundary
    // This enables cache reuse at any conversation depth (Option C)
    //
    // Batched version: Instead of broadcasting each boundary to all shards
    // immediately, buffer all boundaries into the shard-local pending_local_routes
    // buffer. The per-shard flush timer handles cross-shard broadcast and gossip.

    if (!g_shard_state) return seastar::make_ready_future<>();

    // Use shard-local config for lock-free, hot-reloadable access (same as learn_route_global)
    const size_t max_route_tokens = g_shard_state->config.max_route_tokens;
    const size_t block_alignment = g_shard_state->config.block_alignment;

    if (prefix_boundaries.empty()) {
        // No boundaries provided - fall back to single-depth learning
        return learn_route_global(std::move(tokens), backend, request_id, 0).discard_result();
    }

    // Filter boundaries: must hold at least one block, or the tree would store
    // nothing for them (see routing_key_length), and be <= tokens.size()
    std::vector<size_t> valid_boundaries;
    valid_boundaries.reserve(prefix_boundaries.size());
    for (size_t b : prefix_boundaries) {
        if (b > 0 && b >= block_alignment && b <= tokens.size()) {
            valid_boundaries.push_back(b);
        }
    }

    if (valid_boundaries.empty()) {
        // No valid boundaries - fall back to default prefix length
        return learn_route_global(std::move(tokens), backend, request_id, 0).discard_result();
    }

    // Log multi-depth learning
    if (!request_id.empty()) {
        std::string boundaries_str;
        for (size_t i = 0; i < valid_boundaries.size(); ++i) {
            if (i > 0) boundaries_str += ",";
            boundaries_str += std::to_string(valid_boundaries[i]);
        }
        log_router.info("[{}] Buffering multi-depth routes: {} boundaries [{}] -> backend {}",
                        request_id, valid_boundaries.size(), boundaries_str, backend);
    }

    // Record metric for multi-depth routes
    auto& state = shard_state();
    state.stats.multi_depth_routes_stored += valid_boundaries.size();

    // Push all boundaries into the shard-local buffer directly.
    // This is O(1) per push (shard-local vector append, no futures).
    // The flush timer or buffer-full check handles cross-shard broadcast.
    bool needs_flush = false;
    for (size_t boundary : valid_boundaries) {
        // Validate token count (using shard-local config)
        if (max_route_tokens > 0 && boundary > max_route_tokens) {
            continue;  // Skip this boundary if it exceeds the limit
        }

        std::vector<int32_t> prefix(tokens.begin(), tokens.begin() + boundary);
        needs_flush = push_local_route(state, std::move(prefix), backend);
    }

    // Trigger flush only once after all pushes (not per-boundary)
    if (needs_flush) {
        return flush_local_route_batch();
    }

    return seastar::make_ready_future<>();
}

// ============================================================================
// Route Batching Implementation
// ============================================================================
//
// Remote routes arrive via GossipService on shard 0. Instead of immediately
// broadcasting each route to all shards (which causes an "SMP storm" with high
// ingestion rates), we batch them and flush periodically or when full.
//
// This reduces cross-core message traffic from O(routes × shards) to O(batches × shards).

seastar::future<> RouterService::learn_route_remote(std::vector<int32_t> tokens, BackendId backend) {
    // Rule 22: coroutine converts any pre-future throw into a failed future
    // ========================================================================
    // Business-Layer Token Count Validation (Remote Routes)
    // ========================================================================
    // Validate remote routes before buffering. Remote peers should also enforce
    // this limit, but we validate defensively to reject malformed gossip messages.
    // Use shard-local config for consistency with hot-reload (same pattern as learn_route_global).
    const size_t max_route_tokens = g_shard_state ? g_shard_state->config.max_route_tokens : 0;
    if (max_route_tokens > 0 && tokens.size() > max_route_tokens) {
        log_router.warn("Remote route rejected: {} tokens exceeds limit {} (backend={})",
                        tokens.size(), max_route_tokens, backend);
        co_return;
    }

    log_router.debug("Buffering remote route: {} tokens -> backend {}", tokens.size(), backend);

    // Enforce hard buffer limit to prevent OOM from gossip flooding
    // Strategy: batch-drop oldest routes to amortize O(n) erase cost
    // We drop OVERFLOW_DROP_COUNT routes at once rather than one per insert
    if (_pending_remote_routes.size() >= RouteBatchConfig::MAX_BUFFER_SIZE) {
        // Calculate how many to drop (at least 1, up to OVERFLOW_DROP_COUNT)
        size_t drop_count = std::min(RouteBatchConfig::OVERFLOW_DROP_COUNT,
                                     _pending_remote_routes.size());
        _pending_remote_routes.erase(_pending_remote_routes.begin(),
                                     _pending_remote_routes.begin() + static_cast<ptrdiff_t>(drop_count));
        _routes_dropped_overflow += drop_count;

        // Log warning on each batch drop (already rate-limited by drop batching)
        log_router.warn("Route buffer overflow, dropped {} oldest routes (total dropped: {})",
                       drop_count, _routes_dropped_overflow);
    }

    // IMPORTANT: Force a fresh allocation on the local shard.
    // The tokens parameter may have been moved from another shard (via gossip broadcast).
    // If we just move them, the heap memory stays on the source shard, and when we
    // try to free them later (in flush_route_batch), Seastar's per-shard allocator
    // will reject the free() call with "invalid pointer".
    // By copying to a new vector, we allocate on THIS shard, making cleanup safe.
    _pending_remote_routes.push_back(PendingRemoteRoute{
        std::vector<TokenId>(tokens.begin(), tokens.end()),  // Force local allocation
        backend
    });

    // Flush immediately if buffer is full (don't wait for timer)
    if (_pending_remote_routes.size() >= RouteBatchConfig::MAX_BATCH_SIZE) {
        log_router.debug("Batch buffer full ({} routes), triggering immediate flush",
                         _pending_remote_routes.size());
        co_await flush_route_batch();
    }
}

seastar::future<> RouterService::start_gossip() {
    if (!_gossip) {
        co_return;
    }

    // Register per-shard prune callbacks on ALL shards before starting gossip.
    // Each shard creates its own std::function locally, avoiding cross-shard
    // heap copies that risk wrong-shard deallocation (anti-pattern Bug #3).
    // The outer lambda captures nothing (function pointer), so it's safe to
    // send via smp::invoke_on_all. Each shard constructs the inner callback
    // locally on its own allocator.
    co_await seastar::smp::invoke_on_all([] {
        GossipConsensus::register_local_prune_callback([](BackendId backend) {
            // BACKLOG §21 P2: on shard 0, also drop the dead peer from the
            // cache-topology index so a stale dead holder can't mask a
            // sole-holder. Other shards only prune their local routes.
            if (seastar::this_shard_id() == 0 && g_shard_state && g_shard_state->telemetry_ptr) {
                g_shard_state->telemetry_ptr->evict_peer(backend);
            }
            return RouterService::remove_routes_for_backend(backend);
        });
    });

    start_batch_flush_timer();
    co_await _gossip->start();
}

seastar::future<> RouterService::stop_gossip() {
    if (!_gossip) {
        co_return;
    }

    // Shutdown sequence (order matters for correctness):
    // 1. Cancel timer - prevents new timer-triggered flushes
    // 2. Stop gossip - prevents new routes from arriving
    // 3. Flush remaining - ensures no buffered routes are lost
    // 4. Clear per-shard prune callbacks on all shards
    _batch_flush_timer.cancel();

    co_await _gossip->stop();
    log_router.info("Gossip stopped, flushing remaining route batch");
    co_await flush_route_batch();

    // Clear per-shard prune callbacks to prevent stale callback invocations
    co_await seastar::smp::invoke_on_all([] {
        GossipConsensus::clear_local_prune_callback();
    });
}

// ============================================================================
// Batch Flush Timer
// ============================================================================
//
// HARD RULE #5 (Timer Ownership):
// This timer callback captures `this` to access _pending_remote_routes and call
// flush_route_batch(). Safety is ensured by the shutdown sequence in stop_gossip():
//
//   1. _batch_flush_timer.cancel() - prevents new callbacks
//   2. _gossip->stop() - stops incoming routes
//   3. flush_route_batch() - drains any remaining buffered routes
//
// The callback uses fire-and-forget pattern ((void)future) because timer callbacks
// cannot return futures. Exceptions are caught and logged per Rule #9.
//
void RouterService::start_batch_flush_timer() {
    _batch_flush_timer.set_callback([this] {
        // Timer callbacks can't return futures, so handle errors inline
        (void)flush_route_batch().handle_exception([](std::exception_ptr ep) {
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                log_router.error("Route batch flush failed: {}", e.what());
            }
        });
    });

    _batch_flush_timer.arm_periodic(_config.route_batch_flush_interval);
    log_router.info("Route batch flush timer started (interval: {}ms, max_batch: {}, max_buffer: {})",
                    _config.route_batch_flush_interval.count(),
                    RouteBatchConfig::MAX_BATCH_SIZE,
                    RouteBatchConfig::MAX_BUFFER_SIZE);
}

// ============================================================================
// flush_route_batch() - Batched Cross-Shard Route Distribution
// ============================================================================
//
// HARD RULE #14 (Cross-Shard Dispatch):
// This function broadcasts a batch of routes to all shards. It reduces SMP message
// overhead from O(routes × shards) to O(batches × shards) by batching.
//
// Memory safety follows the same foreign_ptr pattern as learn_route_global():
//   1. Batch is allocated on shard 0 (where GossipService runs)
//   2. Each shard receives a foreign_ptr-wrapped copy
//   3. Target shard creates LOCAL allocations from foreign_ptr data
//   4. foreign_ptr destructor returns to shard 0 for cleanup
//
// The double-copy (batch → foreign_ptr → local_batch) is intentional:
//   - First copy: Wrap in foreign_ptr for safe cross-shard transfer
//   - Second copy: Create shard-local allocation for ART insertion
//   - This ensures all memory operations happen on the correct shard's allocator
//
seastar::future<> RouterService::flush_route_batch() {
    // Rule #5: Acquire gate holder to prevent use-after-free during shutdown.
    seastar::gate::holder holder;
    try {
        holder = _timer_gate.hold();
    } catch (const seastar::gate_closed_exception&) {
        log_main.debug("Route batch flush skipped: service is stopping");
        return seastar::make_ready_future<>();
    }

    if (_pending_remote_routes.empty()) {
        return seastar::make_ready_future<>();
    }

    // Atomically take ownership of pending routes, leaving buffer empty for new arrivals
    // Note: C++ guarantees moved-from std::vector is empty
    auto batch = std::move(_pending_remote_routes);

    log_router.debug("Broadcasting batch of {} routes to {} shards",
                     batch.size(), ranvier::reactor_shard_count());

    // Send ONE message per shard containing the entire batch.
    //
    // CRITICAL MEMORY SAFETY: Seastar uses per-shard allocators. Memory allocated on
    // shard 0 must be freed on shard 0, not on other shards. We use foreign_ptr to:
    // 1. Wrap each batch copy so it can be safely passed to other shards
    // 2. Ensure proper deallocation on the source shard when foreign_ptr is destroyed
    // 3. Read from foreign_ptr on target shard and create LOCAL allocations
    //
    // Pattern: Create N copies on shard 0, wrap each in foreign_ptr, send to target shards.
    // Note: Gate holder is kept alive via do_with for duration of async work.
    return seastar::do_with(std::move(holder), std::move(batch),
        [](seastar::gate::holder&, std::vector<PendingRemoteRoute>& batch) {
        return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
            [&batch](unsigned shard_id) {
                // Create a copy wrapped in foreign_ptr for this shard
                // The copy is allocated on shard 0, foreign_ptr ensures it's freed on shard 0
                auto batch_ptr = std::make_unique<std::vector<PendingRemoteRoute>>(batch);
                auto foreign_batch = seastar::make_foreign(std::move(batch_ptr));

                return seastar::smp::submit_to(shard_id,
                    [foreign_batch = std::move(foreign_batch)]() mutable {
                        // Force local allocation on THIS shard by copying from foreign_ptr
                        // When foreign_batch destructor runs, it returns to shard 0 for cleanup
                        std::vector<PendingRemoteRoute> local_batch;
                        local_batch.reserve(foreign_batch->size());
                        for (const auto& route : *foreign_batch) {
                            local_batch.push_back(PendingRemoteRoute{
                                std::vector<int32_t>(route.tokens.begin(), route.tokens.end()),
                                route.backend
                            });
                        }
                        apply_route_batch_to_local_tree(local_batch);
                        return seastar::make_ready_future<>();
                    });
            });
    });
}

// ============================================================================
// Local Route Batching Implementation
// ============================================================================
//
// Locally-learned routes (from proxied requests) are buffered per-shard and
// flushed periodically, eliminating the O(shards) SMP messages that
// learn_route_global() previously sent on every request.
//
// Each shard independently:
//   1. Accumulates routes in pending_local_routes (shard-local, no locks)
//   2. Flushes on timer tick or when buffer is full
//   3. Deduplicates within the batch (same tokens+backend → skip)
//   4. Applies batch to local tree directly (no SMP for self)
//   5. Broadcasts batch to all other shards via parallel_for_each
//   6. Submits batch to shard 0 for gossip (if enabled)

// Apply a batch of locally-learned routes to the local shard's RadixTree.
// Similar to apply_route_batch_to_local_tree but uses LOCAL origin.
// Applies a flushed batch of this node's own learns to this shard's tree.
//
// Under least-loaded cache-miss placement the batch is also FILTERED: a route
// that loses to a lower backend id already holding its key is removed from
// `batch` (counted in local_routes_converged), so the caller's cross-shard
// fan-out and gossip never carry it. Placement is decided per shard and the
// learn lands here ~20 ms later; in that window a peer's lower-id route may
// already have arrived by gossip, and a plain latest-wins insert would move the
// prefix back, announce the move, and leave the cluster split — the lower side
// refuses the announcement (invariant T7 / the convergence order) and never
// re-announces. Placement v3 (2026-10-03) showed exactly that:
// router_remote_routes_converged_total = 0 on every node while ~220
// announcements per node were refused. Under the default hash placement the
// insert is unconditional, as before (every shard computes the same bucket, so
// LOCAL-vs-LOCAL conflicts do not arise there).
//
// Rule #1: shard-local tree, no locks. Rule #4: one pass over the batch.
static void apply_local_batch_to_tree(std::vector<PendingLocalRoute>& batch) {
    if (!g_shard_state) return;
    auto& state = shard_state();
    RadixTree* tree = state.tree.get();
    if (!tree) return;

    const bool converge =
        state.config.miss_placement == RoutingConfig::MissPlacement::LEAST_LOADED;
    size_t write = 0;
    for (size_t read = 0; read < batch.size(); ++read) {
        const auto& route = batch[read];
        // LRU eviction: if at capacity, evict oldest routes first
        if (state.config.max_routes > 0) {
            while (tree->route_count() >= state.config.max_routes) {
                if (tree->evict_oldest()) {
                    state.stats.routes_evicted++;
                } else {
                    break;  // No more routes to evict
                }
            }
        }

        // Insert with LOCAL origin (direct request on this node)
        std::optional<BackendId> prior;
        if (converge) {
            prior = tree->lookup(std::span<const TokenId>(route.tokens.data(), route.tokens.size()));
            TrustInsertResult inserted = tree->insert_if_trusted(
                std::span<const TokenId>(route.tokens.data(), route.tokens.size()),
                route.backend, RouteOrigin::LOCAL, /*converge_local_conflicts=*/true);
            // REFUSED means one of two things. With a prior route to a different
            // backend it is the convergence rule: a lower id holds the key and
            // this learn yields, dropped from the batch so no shard or peer sees
            // it. Without a prior route it is a key shorter than block_alignment,
            // which insert_if_trusted refuses where the plain insert() silently
            // stores nothing: that route must stay in the batch exactly as under
            // hash placement (fanned out and gossiped; peers apply the same
            // no-op), or a cluster whose prompts are shorter than one block never
            // announces anything (integration test_07_gossip_counters_increment,
            // 2026-10-05).
            if (inserted == TrustInsertResult::REFUSED &&
                prior.has_value() && *prior != route.backend) {
                state.stats.local_routes_converged++;
                log_router.debug("Shard {}: local route ({} tokens) -> backend {} yields to settled "
                                 "backend {} (miss_placement=least_loaded)",
                                 seastar::this_shard_id(), route.tokens.size(), route.backend,
                                 prior.value_or(-1));
                continue;
            }
        } else {
            tree->insert(route.tokens, route.backend, RouteOrigin::LOCAL);
        }

        // Update prefix hash reverse index for O(1) eviction lookup.
        // Hash at the route's full stored depth — tokens are pre-truncated to
        // the effective boundary by learn_route_global (invariant R2, same
        // contract as apply_route_batch_to_local_tree).
        {
            size_t prefix_len = route.tokens.size();
            if (prefix_len > 0) {
                uint64_t ph = hash_prefix(route.tokens.data(), prefix_len, state.config.block_alignment);
                auto& claimants = state.prefix_hash_index[ph];
                if (converge && prior.has_value() && *prior != route.backend) {
                    claimants.erase(*prior);  // the route no longer points there
                }
                claimants.insert(route.backend);
            }
        }
        if (write != read) {
            batch[write] = std::move(batch[read]);
        }
        ++write;
    }
    batch.resize(write);
}

// FNV-1a hash over raw token bytes (no block alignment, used only for dedup)
static uint64_t hash_tokens_for_dedup(const std::vector<int32_t>& tokens) {
    uint64_t hash = FNV_OFFSET_BASIS;
    const uint8_t* data = reinterpret_cast<const uint8_t*>(tokens.data());
    size_t byte_len = tokens.size() * sizeof(int32_t);
    for (size_t i = 0; i < byte_len; ++i) {
        hash ^= data[i];
        hash *= FNV_PRIME;
    }
    return hash;
}

// Dedup key: combines token hash with backend ID
struct LocalRouteDedup {
    uint64_t token_hash;
    BackendId backend;

    bool operator==(const LocalRouteDedup& o) const {
        return token_hash == o.token_hash && backend == o.backend;
    }

    template <typename H>
    friend H AbslHashValue(H h, const LocalRouteDedup& k) {
        return H::combine(std::move(h), k.token_hash, k.backend);
    }
};

// Remove duplicate (same prefix + same backend) entries from a local batch.
// Keeps the first occurrence of each unique (tokens, backend) pair.
// Uses FNV-1a hash of tokens as proxy for equality (collision probability
// is negligible for the bounded batch sizes we operate on).
static size_t deduplicate_local_batch(std::vector<PendingLocalRoute>& batch) {
    if (batch.size() <= 1) return 0;

    absl::flat_hash_set<LocalRouteDedup> seen;
    seen.reserve(batch.size());
    size_t write = 0;
    for (size_t read = 0; read < batch.size(); ++read) {
        LocalRouteDedup key{hash_tokens_for_dedup(batch[read].tokens), batch[read].backend};
        if (seen.insert(key).second) {
            if (write != read) {
                batch[write] = std::move(batch[read]);
            }
            ++write;
        }
    }
    size_t removed = batch.size() - write;
    batch.resize(write);
    return removed;
}

// Push a route into the shard-local buffer, handling overflow if needed.
// Returns true if the buffer is now full and the caller should trigger a flush.
// This is the single point of truth for overflow+push logic, used by both
// buffer_local_route() and learn_route_global_multi().
static bool push_local_route(ShardLocalState& state, std::vector<int32_t> tokens, BackendId backend) {
    // Enforce hard buffer limit to prevent OOM (Rule #4: bounded containers)
    // Strategy: batch-drop oldest routes (same pattern as remote route batching)
    if (state.pending_local_routes.size() >= RouteBatchConfig::MAX_BUFFER_SIZE) {
        size_t drop_count = std::min(RouteBatchConfig::OVERFLOW_DROP_COUNT,
                                     state.pending_local_routes.size());
        state.pending_local_routes.erase(
            state.pending_local_routes.begin(),
            state.pending_local_routes.begin() + static_cast<ptrdiff_t>(drop_count));
        state.stats.local_routes_dropped_overflow += drop_count;

        log_router.warn("Shard {}: Local route buffer overflow, dropped {} oldest routes "
                       "(total dropped: {})",
                       seastar::this_shard_id(), drop_count,
                       state.stats.local_routes_dropped_overflow);
    }

    state.pending_local_routes.push_back(PendingLocalRoute{std::move(tokens), backend});
    state.stats.local_routes_batched++;

    return state.pending_local_routes.size() >= RouteBatchConfig::MAX_BATCH_SIZE;
}

seastar::future<> RouterService::buffer_local_route(std::vector<int32_t> tokens, BackendId backend) {
    // Rule 22: coroutine converts any pre-future throw into a failed future
    if (!g_shard_state) co_return;
    auto& state = shard_state();

    if (push_local_route(state, std::move(tokens), backend)) {
        log_router.debug("Shard {}: Local batch buffer full ({} routes), triggering immediate flush",
                         seastar::this_shard_id(), state.pending_local_routes.size());
        co_await flush_local_route_batch();
    }
}

seastar::future<> RouterService::flush_local_route_batch() {
    if (!g_shard_state) return seastar::make_ready_future<>();
    auto& state = shard_state();

    // Rule #5: Acquire shard-local gate holder to prevent use-after-free during shutdown
    seastar::gate::holder holder;
    try {
        holder = state.local_flush_gate.hold();
    } catch (const seastar::gate_closed_exception&) {
        return seastar::make_ready_future<>();
    }

    if (state.pending_local_routes.empty()) {
        return seastar::make_ready_future<>();
    }

    // Atomically take ownership of pending routes. The swap leaves the shard a
    // pre-reserved empty buffer, so the next fill cycle doesn't regrow through
    // multiple reallocations (0→1→2→4→...→128).
    std::vector<PendingLocalRoute> batch;
    batch.reserve(RouteBatchConfig::MAX_BATCH_SIZE);
    batch.swap(state.pending_local_routes);
    state.stats.local_batch_flushes++;

    // Deduplicate: same (token_hash, backend) → keep first, skip rest
    size_t deduped = deduplicate_local_batch(batch);
    state.stats.local_routes_deduplicated += deduped;

    log_router.debug("Shard {}: Flushing local batch of {} routes ({} deduplicated) to {} shards",
                     seastar::this_shard_id(), batch.size(), deduped, ranvier::reactor_shard_count());

    // Apply to local tree directly (no SMP needed for THIS shard)
    apply_local_batch_to_tree(batch);

    bool should_gossip = state.gossip_enabled;
    unsigned this_shard = seastar::this_shard_id();

    // Broadcast batch to all other shards + gossip via shard 0
    //
    // CRITICAL MEMORY SAFETY (Rule #14): Use foreign_ptr to safely pass data
    // across shards. The batch is allocated on the calling shard. Each target
    // shard receives a foreign_ptr-wrapped copy, reads from it, and creates
    // LOCAL allocations. foreign_ptr destructor returns cleanup to source shard.
    return seastar::do_with(std::move(holder), std::move(batch),
        [should_gossip, this_shard](seastar::gate::holder&, std::vector<PendingLocalRoute>& batch) {
            // Broadcast to all OTHER shards
            auto shard_future = seastar::parallel_for_each(
                boost::irange(0u, ranvier::reactor_shard_count()),
                [&batch, this_shard](unsigned shard_id) {
                    if (shard_id == this_shard) {
                        // Already applied to local tree above
                        return seastar::make_ready_future<>();
                    }

                    // Wrap batch copy in foreign_ptr for safe cross-shard transfer
                    auto batch_ptr = std::make_unique<std::vector<PendingLocalRoute>>(batch);
                    auto foreign_batch = seastar::make_foreign(std::move(batch_ptr));

                    return seastar::smp::submit_to(shard_id,
                        [foreign_batch = std::move(foreign_batch)]() mutable {
                            // Force local allocation on THIS shard by copying from foreign_ptr
                            std::vector<PendingLocalRoute> local_batch;
                            local_batch.reserve(foreign_batch->size());
                            for (const auto& route : *foreign_batch) {
                                local_batch.push_back(PendingLocalRoute{
                                    std::vector<int32_t>(route.tokens.begin(), route.tokens.end()),
                                    route.backend
                                });
                            }
                            apply_local_batch_to_tree(local_batch);
                            return seastar::make_ready_future<>();
                        });
                });

            // Gossip: submit batch to shard 0 for cluster broadcast
            seastar::future<> gossip_future = seastar::make_ready_future<>();
            if (should_gossip && !batch.empty()) {
                auto gossip_batch = std::make_unique<std::vector<PendingLocalRoute>>(batch);
                auto foreign_gossip = seastar::make_foreign(std::move(gossip_batch));

                gossip_future = seastar::smp::submit_to(0,
                    [foreign_gossip = std::move(foreign_gossip)]() mutable {
                        if (!g_shard_state || !g_shard_state->gossip_ptr) {
                            return seastar::make_ready_future<>();
                        }
                        auto* gossip = g_shard_state->gossip_ptr;
                        if (!gossip->is_enabled()) {
                            return seastar::make_ready_future<>();
                        }

                        // Create local copies of each route and broadcast via gossip
                        // Use parallel_for_each to avoid sequential-await (Rule #2)
                        auto local_routes = std::make_unique<std::vector<PendingLocalRoute>>();
                        local_routes->reserve(foreign_gossip->size());
                        for (const auto& route : *foreign_gossip) {
                            local_routes->push_back(PendingLocalRoute{
                                std::vector<int32_t>(route.tokens.begin(), route.tokens.end()),
                                route.backend
                            });
                        }

                        return seastar::do_with(std::move(local_routes),
                            [gossip](std::unique_ptr<std::vector<PendingLocalRoute>>& routes) {
                                return seastar::parallel_for_each(
                                    routes->begin(), routes->end(),
                                    [gossip](const PendingLocalRoute& route) {
                                        return gossip->broadcast_route(route.tokens, route.backend);
                                    });
                            });
                    });
            }

            return seastar::when_all_succeed(
                std::move(shard_future), std::move(gossip_future)).discard_result();
        });
}

// ============================================================================
// Local Batch Flush Timer (per-shard)
// ============================================================================
//
// HARD RULE #5 (Timer Ownership):
// The timer callback accesses shard-local state (g_shard_state) to call
// flush_local_route_batch(). Safety is ensured by stop_local_batch_timer():
//   1. Closes local_flush_gate - waits for in-flight flushes to complete
//   2. Cancels timer - prevents new callbacks
//   3. Drains remaining buffer with one final flush
//

void RouterService::start_local_batch_timer(std::chrono::milliseconds flush_interval) {
    if (!g_shard_state) return;
    auto& state = shard_state();

    state.local_flush_timer.set_callback([] {
        // Timer callbacks can't return futures, so handle errors inline
        (void)flush_local_route_batch().handle_exception([](std::exception_ptr ep) {
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                log_router.error("Shard {}: Local route batch flush failed: {}",
                                 seastar::this_shard_id(), e.what());
            }
        });
    });

    state.local_flush_timer.arm_periodic(flush_interval);
    log_router.info("Shard {}: Local route batch flush timer started (interval: {}ms)",
                    seastar::this_shard_id(), flush_interval.count());
}

seastar::future<> RouterService::stop_local_batch_timer() {
    if (!g_shard_state) return seastar::make_ready_future<>();
    auto& state = shard_state();

    // Shutdown sequence:
    // 1. Close gate - waits for any in-flight flush callbacks to complete
    // 2. Cancel timer - prevents new callbacks
    // 3. Final flush - drains any remaining buffered routes
    return state.local_flush_gate.close().then([] {
        if (!g_shard_state) return seastar::make_ready_future<>();
        g_shard_state->local_flush_timer.cancel();

        // Final flush of any remaining routes (gate is closed, so flush_local_route_batch
        // will skip the gate check - we do a manual drain here instead)
        if (g_shard_state->pending_local_routes.empty()) {
            return seastar::make_ready_future<>();
        }

        log_router.info("Shard {}: Draining {} remaining local routes on shutdown",
                        seastar::this_shard_id(), g_shard_state->pending_local_routes.size());

        // Apply remaining routes to local tree only (skip cross-shard broadcast during shutdown)
        apply_local_batch_to_tree(g_shard_state->pending_local_routes);
        g_shard_state->pending_local_routes.clear();
        return seastar::make_ready_future<>();
    });
}

// ============================================================================
// Cross-Shard Load Synchronization (per-shard)
// ============================================================================
//
// Prevents cross-shard burst-routing hot-spotting by giving each shard a
// global view of backend load across all shards.
//
// Pattern: Each shard periodically snapshots its own active_requests map and
// broadcasts it to all other shards via fire-and-forget smp::submit_to.
// On receipt, each shard stores the snapshot indexed by source shard_id and
// recomputes the aggregated cross_shard_load map.
//
// The cross_shard_load map is read by get_backend_load() on the hot path,
// adding O(1) hash lookup overhead per routing decision.
//
// HARD RULE #5 (Timer Ownership):
// Timer callback accesses g_shard_state. Safety: stop_load_sync_timer() closes
// load_sync_gate before cancelling the timer, waiting for in-flight broadcasts.
//
// HARD RULE #14 (Cross-Shard Dispatch):
// Load snapshots are small (BackendId -> uint64_t, typically <16 entries).
// We use foreign_ptr to transfer them safely across shards.
//

// Receive a load snapshot from another shard and update cross_shard_load
// incrementally. Called on the receiving shard via smp::submit_to.
//
// Incremental update: subtract the OLD snapshot for source_shard from the
// aggregate, then add the NEW snapshot. This is O(old_entries + new_entries)
// instead of O(shards * backends) for a full recomputation on every receive.
static void apply_load_snapshot(unsigned source_shard,
                                const std::vector<std::pair<BackendId, uint64_t>>& snapshot_pairs) {
    if (!g_shard_state) return;
    auto& state = *g_shard_state;

    if (source_shard >= state.shard_load_snapshots.size()) return;
    state.stats.load_sync_snapshots_received++;

    // Step 1: Subtract old snapshot values from cross_shard_load
    auto& old_snapshot = state.shard_load_snapshots[source_shard];
    for (const auto& [backend_id, old_load] : old_snapshot) {
        auto it = state.cross_shard_load.find(backend_id);
        if (it != state.cross_shard_load.end()) {
            if (it->second <= old_load) {
                state.cross_shard_load.erase(it);
            } else {
                it->second -= old_load;
            }
        }
    }

    // Step 2: Store new snapshot (convert pairs to map)
    old_snapshot.clear();
    for (const auto& [backend_id, load] : snapshot_pairs) {
        old_snapshot[backend_id] = load;
    }

    // Step 3: Add new snapshot values to cross_shard_load
    for (const auto& [backend_id, load] : old_snapshot) {
        state.cross_shard_load[backend_id] += load;
    }
}

// Broadcast this shard's current active_requests to all other shards.
// Called from the per-shard load sync timer callback.
//
// Optimization: Serialize snapshot as vector<pair<BackendId, uint64_t>> (POD
// pairs, cheaper to copy than flat_hash_map). A single foreign_ptr wraps the
// snapshot and is shared read-only across the parallel_for_each on the sending
// shard. Each target shard receives a foreign_ptr to its own copy and reads
// directly from it — one allocation per target instead of two, and one
// foreign_ptr destructor return instead of N-1.
static seastar::future<> broadcast_load_snapshot() {
    if (!g_shard_state) return seastar::make_ready_future<>();
    auto& state = *g_shard_state;

    // Rule #5: Acquire gate holder for the async lifetime of this broadcast
    seastar::gate::holder holder;
    try {
        holder = state.load_sync_gate.hold();
    } catch (const seastar::gate_closed_exception&) {
        return seastar::make_ready_future<>();
    }

    // Build snapshot as flat vector of pairs (cheaper to copy than hash map).
    // Only include backends with non-zero load to minimize transfer size.
    using SnapshotVec = std::vector<std::pair<BackendId, uint64_t>>;
    auto snapshot = std::make_unique<SnapshotVec>();
    for (const auto& [id, info] : state.backends) {
        if (info.active_requests > 0) {
            snapshot->emplace_back(id, info.active_requests);
        }
    }

    state.stats.load_sync_broadcasts++;
    unsigned this_shard = seastar::this_shard_id();

    // Wrap in foreign_ptr for safe cross-shard read access (Rule #14).
    // The parallel_for_each runs on THIS shard; it reads from the foreign_ptr
    // to create per-target copies. Only one foreign_ptr destructor return.
    auto foreign_snapshot = seastar::make_foreign(std::move(snapshot));

    return seastar::do_with(std::move(holder), std::move(foreign_snapshot),
        [this_shard](seastar::gate::holder&,
                     seastar::foreign_ptr<std::unique_ptr<SnapshotVec>>& snapshot) {
            return seastar::parallel_for_each(
                boost::irange(0u, ranvier::reactor_shard_count()),
                [this_shard, &snapshot](unsigned target_shard) {
                    if (target_shard == this_shard) {
                        return seastar::make_ready_future<>();
                    }

                    // Rule #14: Create a copy for the target shard wrapped in
                    // foreign_ptr. The target reads directly from the foreign_ptr
                    // data (safe for read-only access) and passes it to
                    // apply_load_snapshot which builds a local map.
                    auto copy = std::make_unique<SnapshotVec>(*snapshot);
                    auto foreign_copy = seastar::make_foreign(std::move(copy));

                    return seastar::smp::submit_to(target_shard,
                        [source = this_shard, foreign_copy = std::move(foreign_copy)]() mutable {
                            // Read from foreign_ptr (safe) and apply snapshot.
                            // apply_load_snapshot builds a local map internally.
                            apply_load_snapshot(source, *foreign_copy);
                            return seastar::make_ready_future<>();
                        });
                });
        });
}

void RouterService::start_load_sync_timer() {
    if (!g_shard_state) return;
    auto& state = shard_state();

    if (!state.config.cross_shard_load_sync) {
        log_router.debug("Shard {}: Cross-shard load sync disabled", seastar::this_shard_id());
        return;
    }

    // Only meaningful with multiple shards
    if (ranvier::reactor_shard_count() < 2) {
        log_router.debug("Shard {}: Cross-shard load sync skipped (single shard)", seastar::this_shard_id());
        return;
    }

    state.load_sync_timer.set_callback([] {
        // Timer callbacks can't return futures, so handle errors inline
        (void)broadcast_load_snapshot().handle_exception([](std::exception_ptr ep) {
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                log_router.error("Shard {}: Load sync broadcast failed: {}",
                                 seastar::this_shard_id(), e.what());
            }
        });
    });

    state.load_sync_timer.arm_periodic(state.config.cross_shard_load_sync_interval);
    log_router.info("Shard {}: Cross-shard load sync timer started (interval: {}ms)",
                    seastar::this_shard_id(), state.config.cross_shard_load_sync_interval.count());
}

seastar::future<> RouterService::stop_load_sync_timer() {
    if (!g_shard_state) return seastar::make_ready_future<>();
    auto& state = shard_state();

    // Shutdown sequence:
    // 1. Close gate - waits for any in-flight broadcast callbacks to complete
    // 2. Cancel timer - prevents new callbacks
    return state.load_sync_gate.close().then([] {
        if (!g_shard_state) return seastar::make_ready_future<>();
        g_shard_state->load_sync_timer.cancel();
        log_router.info("Shard {}: Cross-shard load sync timer stopped", seastar::this_shard_id());
        return seastar::make_ready_future<>();
    });
}

// ============================================================================
// GPU Load Broadcast (shard 0 → all shards)
// ============================================================================
//
// Called from HealthService::run_loop() on shard 0 after scraping vLLM /metrics.
// Distributes GPU load scores to all shards so routing decisions on every shard
// can incorporate GPU-level signals without cross-shard calls on the hot path.
//
// Uses foreign_ptr to safely transfer the shared map across shards (Rule #0).
// Takes scores by value (Rule #22: coroutine params by value).
//
seastar::future<> RouterService::broadcast_gpu_load(
        absl::flat_hash_map<BackendId, double> scores) {
    auto shared = seastar::make_foreign(
        std::make_unique<absl::flat_hash_map<BackendId, double>>(std::move(scores)));

    // Rule #20: inside a coroutine, the frame keeps `shared` alive across the
    // co_await -- no do_with anchor needed.
    co_await seastar::smp::invoke_on_all(
        [&shared] {
            if (!g_shard_state) return;
            auto& cache = g_shard_state->gpu_load_cache;
            cache.scores.clear();
            for (const auto& [id, score] : *shared) {
                if (cache.scores.size() >= ShardLocalState::GpuLoadCache::MAX_ENTRIES) break;
                cache.scores[id] = score;
            }
            cache.updated_at = std::chrono::steady_clock::now();
        });
}

seastar::future<> RouterService::broadcast_fail_open(bool active) {
    // Plain scalar — no heap crosses the shard boundary, so no foreign_ptr needed
    // (unlike broadcast_gpu_load). Each shard sets its own fail_open_active; the
    // hot path reads it shard-locally (finding I-6, Rule #1/#14).
    return seastar::smp::invoke_on_all([active] {
        if (!g_shard_state) return;
        g_shard_state->fail_open_active = active;
    });
}

seastar::future<> RouterService::broadcast_cache_headroom(
        absl::flat_hash_map<BackendId, double> pressure_map) {
    auto shared = seastar::make_foreign(
        std::make_unique<absl::flat_hash_map<BackendId, double>>(std::move(pressure_map)));

    // Rule #20: see broadcast_gpu_load() above.
    co_await seastar::smp::invoke_on_all(
        [&shared] {
            if (!g_shard_state) return;
            auto& cache = g_shard_state->cache_headroom_cache;
            cache.pressure.clear();
            for (const auto& [id, p] : *shared) {
                if (cache.pressure.size() >= ShardLocalState::CacheHeadroomCache::MAX_ENTRIES) break;
                cache.pressure[id] = p;
            }
            cache.updated_at = std::chrono::steady_clock::now();
        });
}

seastar::future<> RouterService::broadcast_routing_weights_overrides(
        RoutingWeightsSnapshot overrides) {
    // Rule #0/#14: cross the map to every shard via foreign_ptr; each shard
    // whole-map-replaces its own (local-allocator) override map. Same shape as
    // broadcast_gpu_load. Runs off the request path (the refresh timer), so the
    // hot-path scorer only ever reads an already-published snapshot.
    auto shared = seastar::make_foreign(
        std::make_unique<RoutingWeightsSnapshot>(std::move(overrides)));

    // Rule #20: the coroutine frame keeps `shared` alive across the co_await.
    co_await seastar::smp::invoke_on_all(
        [&shared] {
            if (!g_shard_state) return;
            auto& dst = g_shard_state->scoring_weights_overrides;
            dst.clear();
            for (const auto& [key, weights] : *shared) {
                if (dst.size() >= ShardLocalState::MAX_WEIGHT_OVERRIDES) break;
                // Copy-construct key+value LOCALLY on this shard (the key owns a
                // std::string) — never move the foreign heap in (Rule #14).
                dst.insert_or_assign(key, weights);
            }
        });
}

seastar::future<> RouterService::broadcast_cache_state_global(
        absl::flat_hash_map<BackendId, CacheStateSample> samples) {
    // Rule #0/#14: transfer the shared map across shards via foreign_ptr; each
    // shard reads it and updates its own (local-allocator) residency cache.
    auto shared = seastar::make_foreign(
        std::make_unique<absl::flat_hash_map<BackendId, CacheStateSample>>(std::move(samples)));

    // 1. Upsert residency into every shard's cache so routing on each shard sees
    //    this node's freshly-scraped values. Per-entry upsert (no wholesale
    //    clear) preserves residency for peer-reported backends this node doesn't
    //    scrape. Rule #20: the coroutine frame keeps `shared` alive across the
    //    co_await — no do_with anchor needed.
    co_await seastar::smp::invoke_on_all(
        [&shared] {
            if (!g_shard_state) return;
            for (const auto& [id, s] : *shared) {
                g_shard_state->apply_residency(id, s.residency_weight);
            }
        });

    // 2. Gossip each backend's cache state to cluster peers. invoke_on_all
    //    resumed us on the calling shard (shard 0), where gossip_ptr is set.
    //    Receiving peers update their own residency caches via apply_peer_cache_state.
    if (g_shard_state && g_shard_state->gossip_ptr) {
        auto* gossip = g_shard_state->gossip_ptr;
        // Rule #16: pass a plain future-returning lambda (NOT a coroutine lambda)
        // to parallel_for_each. Reading *shared on its home shard (0) is safe.
        co_await seastar::parallel_for_each(*shared,
            [gossip](const std::pair<const BackendId, CacheStateSample>& kv) {
                return gossip->broadcast_cache_state(kv.first, kv.second.cache_usage,
                                                     kv.second.residency_weight)
                    .handle_exception([id = kv.first](std::exception_ptr ep) {
                        try {
                            std::rethrow_exception(ep);
                        } catch (const std::exception& e) {
                            log_router.debug("cache_state gossip for backend {} failed: {}", id, e.what());
                        }
                    });
            });
    }
}

seastar::future<> RouterService::broadcast_hot_prefix_digest_global(
        BackendId self_id, std::vector<uint64_t> prefix_hashes,
        std::vector<uint64_t> verified_hashes) {
    // Runs on shard 0 (telemetry emitter home), where gossip_ptr is set.
    // No-op without gossip. Best-effort (Rule #18): a dropped digest self-corrects
    // next window since digests are latest-value-wins.
    if (!g_shard_state || !g_shard_state->gossip_ptr) {
        return seastar::make_ready_future<>();
    }
    return g_shard_state->gossip_ptr
        ->broadcast_hot_prefix_digest(self_id, std::move(prefix_hashes), std::move(verified_hashes))
        .handle_exception([](std::exception_ptr ep) {
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                log_router.debug("hot-prefix digest gossip failed: {}", e.what());
            }
        });
}

void RouterService::attach_shard0_telemetry(TelemetryService* telemetry) {
    // Called on shard 0 once telemetry is up; shard 0's ShardLocalState exists
    // by then (router constructed before init_telemetry_service).
    if (g_shard_state) {
        g_shard_state->telemetry_ptr = telemetry;
    }
}

bool RouterService::cache_topology_quorum_degraded() {
    // Shard 0 only (gossip_ptr is set there). No gossip => single node => never
    // split-brain => HEALTHY.
    return g_shard_state && g_shard_state->gossip_ptr
        && g_shard_state->gossip_ptr->is_degraded();
}

std::vector<uint64_t> RouterService::verified_resident_subset(
        BackendId self_id, const std::vector<uint64_t>& hashes) {
    // BACKLOG §21 P3. Runs on shard 0 (telemetry emitter home). No state,
    // KV-events disabled (ttl 0), or no fresh native trust for self_id => no
    // verified subset; the caller keeps the membership-only digest. This gate
    // mirrors the routing decision-time check (route_request's verified-residency
    // branch) so the emitted subset means exactly what routing means by "resident."
    std::vector<uint64_t> resident;
    if (!g_shard_state) return resident;
    auto& state = *g_shard_state;
    if (state.config.kv_residency_freshness_ttl.count() <= 0 ||
        !state.native_residency_fresh(self_id)) {
        return resident;
    }
    // Exact per-(hash, backend) residency mirror, fed by vLLM BlockStored/Removed.
    resident.reserve(hashes.size());
    for (uint64_t h : hashes) {
        auto it = state.prefix_hash_index.find(h);
        if (it != state.prefix_hash_index.end() && it->second.contains(self_id)) {
            resident.push_back(h);
        }
    }
    return resident;
}

seastar::future<> RouterService::apply_peer_cache_state(
        BackendId backend_id, double /*cache_usage*/, double residency_weight) {
    // Peer-reported residency arrives on shard 0 (gossip receive loop). Upsert it
    // into every shard's residency cache. We intentionally do NOT re-gossip — the
    // originating node already broadcast to all peers, so relaying would echo.
    // cache_usage is carried on the wire for completeness/future signals; routing
    // keys off residency_weight, so only that is stored.
    co_await seastar::smp::invoke_on_all([backend_id, residency_weight] {
        if (!g_shard_state) return;
        g_shard_state->apply_residency(backend_id, residency_weight);
    });
}

seastar::future<> RouterService::register_backend_global(BackendId id, seastar::socket_address addr,
                                                          uint32_t weight, uint32_t priority,
                                                          bool supports_token_ids,
                                                          double compression_ratio,
                                                          BackendType type,
                                                          PoolRole pool_role) {
    // Non-GPU backend classes don't speak vLLM's prompt_token_ids field;
    // forwarding it produces 400 rejections. Auto-downgrade so operators
    // don't have to set both flags consistently — type is the source of truth.
    if ((type == BackendType::CEREBRAS || type == BackendType::OPENAI_COMPATIBLE)
            && supports_token_ids) {
        log_router.info("Backend {}: type={} forces supports_token_ids=false "
                        "(prompt_token_ids is a vLLM-specific field)",
                        id, backend_type_to_string(type));
        supports_token_ids = false;
    }

    // Operator warning: non-vLLM backends have no /metrics scrape, so
    // get_backend_load_score() always returns 0.0 for them. Under
    // load_aware_routing they look idle and attract more traffic.
    // Usually acceptable for managed-API backends (Cerebras and
    // similar) where the provider handles queueing internally and is
    // sized to absorb the implied traffic skew — but it is a footgun
    // worth surfacing once at registration time. Rule #17: not per-
    // scrape, no log flood.
    if (type != BackendType::VLLM && g_shard_state
            && g_shard_state->config.load_aware_routing) {
        log_router.info("Backend {} ({}): metrics scraping disabled; "
                        "load-aware routing will treat this backend as zero-load",
                        id, backend_type_to_string(type));
    }

    // Surface non-default topology once at registration: DECODE pools are
    // affinity-only routing targets, an operationally significant property.
    if (pool_role != PoolRole::UNIFIED) {
        log_router.info("Backend {}: pool_role={} ({})", id, pool_role_to_string(pool_role),
                        pool_role == PoolRole::DECODE
                            ? "affinity-only: excluded from fresh-miss and divert targets"
                            : "eligible for fresh-miss placement");
    }

    // One timestamp for the whole broadcast so every shard starts the
    // capacity-weighted-uptime segment at the same instant (steady_clock —
    // never a wall clock for durations). time_point is trivially copyable, so
    // it rides the cross-shard captures by value with no foreign_ptr.
    auto now = std::chrono::steady_clock::now();

    return seastar::do_with(addr, weight, priority, supports_token_ids, compression_ratio, type,
        pool_role,
        [id, now](seastar::socket_address& shared_addr, uint32_t& shared_weight,
             uint32_t& shared_priority, bool& shared_supports_token_ids,
             double& shared_compression_ratio, BackendType& shared_type,
             PoolRole& shared_pool_role) {
        return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
            [id, now, &shared_addr, &shared_weight, &shared_priority, &shared_supports_token_ids,
             &shared_compression_ratio, &shared_type, &shared_pool_role] (unsigned shard_id) {
            return seastar::smp::submit_to(shard_id, [id, now, addr = shared_addr,
                                                       weight = shared_weight,
                                                       priority = shared_priority,
                                                       supports_token_ids = shared_supports_token_ids,
                                                       compression_ratio = shared_compression_ratio,
                                                       type = shared_type,
                                                       pool_role = shared_pool_role] {
                if (!g_shard_state) return seastar::make_ready_future<>();
                auto& state = shard_state();
                state.backends[id] = BackendInfo{addr, weight, priority, supports_token_ids,
                                                  compression_ratio, type, pool_role};

                // Begin a fresh capacity-weighted-uptime segment. Wholesale
                // BackendInfo replacement already zeroed the accumulator (a
                // re-registered backend accounts from scratch, matching how
                // gpu_count resets); a backend still quarantined in
                // dead_backends starts not-live and only begins accruing when
                // set_backend_status_global marks it up.
                auto& info = state.backends[id];
                info.gpu_seconds_segment_start = now;
                info.gpu_seconds_live = !state.dead_backends.contains(id);

                // Update vector (check for duplicates)
                bool exists = false;
                for (auto existing : state.backend_ids) {
                    if (existing == id) { exists = true; break; }
                }
                if (!exists) {
                    state.backend_ids.push_back(id);
                }

                return seastar::make_ready_future<>();
            });
        });
    });
}

seastar::future<> RouterService::unregister_backend_global(BackendId id) {
    return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()), [id] (unsigned shard_id) {
        return seastar::smp::submit_to(shard_id, [id] {
            if (!g_shard_state) return seastar::make_ready_future<>();
            auto& state = shard_state();

            // Remove from backends map
            state.backends.erase(id);

            // Remove from backend IDs vector
            auto it = std::find(state.backend_ids.begin(), state.backend_ids.end(), id);
            if (it != state.backend_ids.end()) {
                state.backend_ids.erase(it);
            }

            // Also remove from dead backends set if present
            state.dead_backends.erase(id);

            // Clean up the API key side-map. Keeps the credential boundary
            // tight — a re-registered ID never inherits a stale key.
            state.backend_api_keys.erase(id);

            // Clean up circuit breaker entry (Rule #4: bounded container cleanup)
            if (state.circuit_cleanup_callback) {
                state.circuit_cleanup_callback(id);
                log_router.debug("Shard {}: Cleaned up circuit for deregistered backend {}",
                                 seastar::this_shard_id(), id);
            }

            return seastar::make_ready_future<>();
        });
    });
}

std::vector<BackendId> RouterService::get_all_backend_ids() const {
    if (!g_shard_state) return {};
    return shard_state().backend_ids;
}

// Broadcast the API key to every shard. Mirrors register_backend_global's
// parallel_for_each shape but keeps the key out of the persistence/admin/K8s
// paths — the side-map is the credential boundary. Keys are NEVER logged.
seastar::future<> RouterService::set_backend_api_key_global(BackendId id, std::string api_key) {
    // Rule #14: std::string owns heap storage. Capturing it into the
    // submit_to closure by value would copy-construct on the calling shard
    // and then free on the target shard when the map entry is later
    // destroyed — cross-shard free via do_foreign_free. Use foreign_ptr
    // for the cross-shard hop and reallocate locally on each target shard,
    // matching the pattern at the load-snapshot broadcast above.
    return seastar::do_with(std::move(api_key),
        [id](std::string& shared_key) {
            return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
                [id, &shared_key](unsigned shard_id) {
                    auto clone = std::make_unique<std::string>(shared_key);
                    auto foreign = seastar::make_foreign(std::move(clone));
                    return seastar::smp::submit_to(shard_id,
                        [id, foreign = std::move(foreign)]() mutable {
                            if (!g_shard_state) return seastar::make_ready_future<>();
                            auto& state = shard_state();
                            // Rule #4: bound the side-map. The cap matches
                            // HealthService's MAX_TRACKED_BACKENDS; existing
                            // entries can always be overwritten.
                            if (state.backend_api_keys.size() >= ShardLocalState::MAX_API_KEYS
                                && !state.backend_api_keys.contains(id)) {
                                log_router.warn("API key store full ({} entries), dropping key for backend {}",
                                                ShardLocalState::MAX_API_KEYS, id);
                                return seastar::make_ready_future<>();
                            }
                            // Reallocate locally so the map entry's heap
                            // storage lives on this shard (Rule #14).
                            state.backend_api_keys[id] = std::string(foreign->data(), foreign->size());
                            return seastar::make_ready_future<>();
                        });
                });
        });
}

std::string RouterService::get_backend_api_key(BackendId id) const {
    if (!g_shard_state) return {};
    const auto& state = shard_state();
    auto it = state.backend_api_keys.find(id);
    if (it != state.backend_api_keys.end()) return it->second;
    return {};
}

// Broadcast telemetry-sink labels to every shard. Mirrors
// set_backend_api_key_global's shape: foreign_ptr for the cross-shard
// hop, local reallocation on each target shard (Rule #14). No-op silently
// when the backend isn't (yet) registered on a shard — labels can land
// either before or after the registration broadcast; whichever arrives
// second wins, since both flows take the per-shard reactor in serial.
seastar::future<> RouterService::set_backend_labels_global(
    BackendId id, HardwareLabel hardware_label, std::string model_family) {

    return seastar::do_with(std::move(model_family),
        [id, hardware_label](std::string& shared_family) {
            return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
                [id, hardware_label, &shared_family](unsigned shard_id) {
                    auto clone = std::make_unique<std::string>(shared_family);
                    auto foreign = seastar::make_foreign(std::move(clone));
                    return seastar::smp::submit_to(shard_id,
                        [id, hardware_label, foreign = std::move(foreign)]() mutable {
                            if (!g_shard_state) return seastar::make_ready_future<>();
                            auto& state = shard_state();
                            auto it = state.backends.find(id);
                            if (it == state.backends.end()) {
                                // Benign race against register_backend_global;
                                // labels stay UNSPECIFIED/"" and degrade
                                // gracefully via telemetry_labels().
                                return seastar::make_ready_future<>();
                            }
                            it->second.hardware_label = hardware_label;
                            // Rule #14: reallocate locally so the map entry's
                            // heap lives on this shard.
                            it->second.model_family = std::string(foreign->data(), foreign->size());
                            return seastar::make_ready_future<>();
                        });
                });
        });
}

// Broadcast hardware-tier / cost fields to every shard. Mirrors
// set_backend_labels_global's shape: foreign_ptr for the cross-shard hop,
// local reallocation on each target shard (Rule #14). No-op silently when
// the backend isn't registered on a shard; register_backend_global resets
// both fields, so callers broadcast this after registration resolves.
seastar::future<> RouterService::set_backend_hardware_cost_global(
    BackendId id, std::string gpu_tier, double cost_per_hour) {

    return seastar::do_with(std::move(gpu_tier),
        [id, cost_per_hour](std::string& shared_tier) {
            return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
                [id, cost_per_hour, &shared_tier](unsigned shard_id) {
                    auto clone = std::make_unique<std::string>(shared_tier);
                    auto foreign = seastar::make_foreign(std::move(clone));
                    return seastar::smp::submit_to(shard_id,
                        [id, cost_per_hour, foreign = std::move(foreign)]() mutable {
                            if (!g_shard_state) return seastar::make_ready_future<>();
                            auto& state = shard_state();
                            auto it = state.backends.find(id);
                            if (it == state.backends.end()) {
                                return seastar::make_ready_future<>();
                            }
                            it->second.cost_per_hour = cost_per_hour;
                            // Rule #14: reallocate locally so the map entry's
                            // heap lives on this shard.
                            it->second.gpu_tier = std::string(foreign->data(), foreign->size());
                            return seastar::make_ready_future<>();
                        });
                });
        });
}

// Broadcast the operator-declared GPU count to every shard. Simpler than
// set_backend_hardware_cost_global: a plain double carries no heap, so no
// foreign_ptr / local-reallocation dance (Rule #14) is needed. Observe-only —
// gpu_count never feeds routing or cost. No-op on shards where the backend
// isn't registered; register_backend_global resets it to the 1.0 default, so
// callers broadcast this after registration resolves.
seastar::future<> RouterService::set_backend_gpu_count_global(
    BackendId id, double gpu_count) {

    // Shared transition instant: the in-progress capacity-weighted-uptime
    // segment is finalized at the OLD gpu_count up to `now`, then the new count
    // takes effect — so a mid-life gpu_count change splits cleanly into two
    // segments. steady_clock; time_point rides the captures by value.
    auto now = std::chrono::steady_clock::now();

    return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
        [id, gpu_count, now](unsigned shard_id) {
            return seastar::smp::submit_to(shard_id, [id, gpu_count, now] {
                if (!g_shard_state) return seastar::make_ready_future<>();
                auto& state = shard_state();
                auto it = state.backends.find(id);
                if (it == state.backends.end()) {
                    return seastar::make_ready_future<>();
                }
                auto& info = it->second;
                double elapsed = std::chrono::duration<double>(
                    now - info.gpu_seconds_segment_start).count();
                info.accumulated_gpu_seconds = gpu_seconds_with_in_progress(
                    info.accumulated_gpu_seconds, info.gpu_seconds_live,
                    info.gpu_count /* old count for the segment just ending */, elapsed);
                info.gpu_seconds_segment_start = now;
                info.gpu_count = gpu_count;
                return seastar::make_ready_future<>();
            });
        });
}

RouterService::BackendTelemetryLabels
RouterService::telemetry_labels(BackendId id) const {
    BackendTelemetryLabels out;
    if (!g_shard_state) return out;
    const auto& state = shard_state();
    auto it = state.backends.find(id);
    if (it == state.backends.end()) return out;
    // All backend-derived dimensions come from this one lookup.
    out.backend_type   = it->second.type;
    out.hardware_label = it->second.hardware_label;
    out.model_family   = it->second.model_family;
    return out;
}

uint64_t RouterService::get_local_routes_evicted() {
    if (!g_shard_state) return 0;
    return g_shard_state->stats.routes_evicted;
}

void RouterService::set_hot_prefix_tracking(bool enabled) {
    if (!g_shard_state) return;
    g_shard_state->track_hot_prefixes = enabled;
}

HotPrefixWindow RouterService::snapshot_hot_prefixes() {
    HotPrefixWindow window;
    if (!g_shard_state) return window;

    auto& summary = g_shard_state->hot_prefixes;
    window.total_touches = summary.total();
    auto entries = summary.snapshot();  // sorted desc, size <= K
    window.entries.reserve(entries.size());
    for (const auto& e : entries) {
        window.entries.push_back(HotPrefixEntry{e.key, e.count});
    }
    summary.clear();  // window boundary: reset for the next interval
    return window;
}

std::vector<RouterService::BackendState> RouterService::get_all_backend_states() const {
    if (!g_shard_state) return {};
    auto& shard = shard_state();
    std::vector<BackendState> result;
    result.reserve(shard.backends.size());

    for (const auto& [id, info] : shard.backends) {
        BackendState bs;
        bs.id = id;

        // Extract address and port from socket_address.
        // Uses fmt::format (stack-friendly) instead of std::ostringstream (heap alloc).
        // Seastar formats: IPv4 "192.168.1.1:8080", IPv6 "[::1]:8080"
        auto addr_str = fmt::format("{}", info.addr);
        bs.port = 0;

        // Find the port separator (last ':' that's not inside an IPv6 address)
        auto colon_pos = addr_str.find_last_of(':');
        if (colon_pos != std::string::npos && colon_pos > 0) {
            bool is_port_separator = (addr_str[colon_pos - 1] == ']') ||  // IPv6: [::1]:8080
                                     (addr_str.find('[') == std::string::npos);  // IPv4: no brackets
            if (is_port_separator) {
                bs.address = addr_str.substr(0, colon_pos);
                bs.port = parse_port(std::string_view(addr_str).substr(colon_pos + 1)).value_or(0);
            } else {
                bs.address = std::move(addr_str);
            }
        } else {
            bs.address = std::move(addr_str);
        }

        bs.weight = info.weight;
        bs.priority = info.priority;
        bs.is_draining = info.is_draining;
        bs.is_dead = shard.dead_backends.contains(id);
        bs.supports_token_ids = info.supports_token_ids;
        bs.compression_ratio = info.compression_ratio;
        bs.type = info.type;
        bs.pool_role = info.pool_role;

        if (info.is_draining) {
            // Convert steady_clock to wall-clock time:
            // Calculate elapsed time since drain started, then subtract from current wall time
            auto elapsed = std::chrono::steady_clock::now() - info.drain_start_time;
            auto wall_start = std::chrono::system_clock::now() - elapsed;
            bs.drain_start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                wall_start.time_since_epoch()).count();
        } else {
            bs.drain_start_ms = 0;
        }

        result.push_back(std::move(bs));
    }

    return result;
}

RadixTree::DumpNode RouterService::get_tree_dump() const {
    RadixTree* tree = local_tree();
    if (!tree) {
        return RadixTree::DumpNode{"empty", {}, std::nullopt, "LOCAL", 0, {}};
    }
    return tree->dump();
}

std::optional<RadixTree::DumpNode> RouterService::get_tree_dump_with_prefix(const std::vector<TokenId>& prefix) const {
    RadixTree* tree = local_tree();
    if (!tree) {
        return std::nullopt;
    }
    return tree->dump_with_prefix(prefix);
}

seastar::future<> RouterService::set_backend_status_global(BackendId id, bool is_alive) {
    // Check local state (Core 0) to deduplicate logs
    if (!g_shard_state) return seastar::make_ready_future<>();
    bool is_currently_marked_dead = shard_state().dead_backends.contains(id);

    // No state change needed
    if (is_alive != is_currently_marked_dead) {
        return seastar::make_ready_future<>();
    }

    // State change detected - log it
    if (is_alive) {
        log_health.info("Backend {} is UP (Recovered)", id);
    } else {
        log_health.warn("Backend {} is DOWN (Quarantined)", id);
    }

    // One transition instant shared by every shard (steady_clock).
    auto now = std::chrono::steady_clock::now();

    // Broadcast to all cores
    return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()), [id, is_alive, now] (unsigned shard_id) {
        return seastar::smp::submit_to(shard_id, [id, is_alive, now] {
            if (!g_shard_state) return seastar::make_ready_future<>();
            auto& state = shard_state();
            if (is_alive) {
                state.dead_backends.erase(id);
            } else {
                state.dead_backends.insert(id);
            }
            // Capacity-weighted-uptime transition: going down finalizes the
            // in-progress segment into the accumulator; coming up opens a new
            // one. No-op if the backend isn't registered on this shard.
            auto it = state.backends.find(id);
            if (it != state.backends.end()) {
                auto& info = it->second;
                if (!is_alive) {
                    double elapsed = std::chrono::duration<double>(
                        now - info.gpu_seconds_segment_start).count();
                    info.accumulated_gpu_seconds = gpu_seconds_with_in_progress(
                        info.accumulated_gpu_seconds, info.gpu_seconds_live,
                        info.gpu_count, elapsed);
                    info.gpu_seconds_live = false;
                } else {
                    info.gpu_seconds_live = true;
                }
                info.gpu_seconds_segment_start = now;
            }
            return seastar::make_ready_future<>();
        });
    });
}

seastar::future<> RouterService::update_routing_config(const RoutingConfig& config) {
    // Update local config on shard 0
    _config = config;

    const char* mode_str = config.routing_mode == RoutingConfig::RoutingMode::PREFIX ? "prefix" :
                           config.routing_mode == RoutingConfig::RoutingMode::HASH ? "hash" :
                           config.routing_mode == RoutingConfig::RoutingMode::LEAST_LOADED ? "least_loaded" :
                           "random";
    log_main.info("Hot-reload: Updating routing config on all shards (max_routes={}, ttl={}s, drain_timeout={}s, mode={}, prefix_len={})",
                  config.max_routes, config.ttl_seconds.count(), config.backend_drain_timeout.count(),
                  mode_str, config.prefix_token_length);

    // Broadcast to all shards using Seastar's async message passing
    // Copy config for cross-shard transfer
    RoutingConfig cfg = config;
    return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
        [cfg](unsigned shard_id) {
            return seastar::smp::submit_to(shard_id, [cfg] {
                if (!g_shard_state) return seastar::make_ready_future<>();
                shard_state().update_config(cfg);
                return seastar::make_ready_future<>();
            });
        });
}

seastar::future<> RouterService::drain_backend_global(BackendId id) {
    // Check if backend exists and get its address for logging
    if (!g_shard_state) return seastar::make_ready_future<>();
    auto& shard = shard_state();
    auto it = shard.backends.find(id);
    if (it == shard.backends.end()) {
        log_router.warn("Cannot drain backend {}: not found", id);
        return seastar::make_ready_future<>();
    }

    log_router.info("Starting drain for backend {} (timeout: {}s)", id, _config.backend_drain_timeout.count());

    auto now = std::chrono::steady_clock::now();

    // Broadcast draining state to all shards
    return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()), [id, now](unsigned shard_id) {
        return seastar::smp::submit_to(shard_id, [id, now] {
            if (!g_shard_state) return seastar::make_ready_future<>();
            auto& state = shard_state();
            auto it = state.backends.find(id);
            if (it != state.backends.end()) {
                it->second.is_draining = true;
                it->second.drain_start_time = now;
            }
            return seastar::make_ready_future<>();
        });
    });
}

void RouterService::set_pool_cleanup_callback(PoolCleanupCallback callback) {
    _pool_cleanup_callback = std::move(callback);
}

// ============================================================================
// Draining Reaper Timer
// ============================================================================
//
// HARD RULE #5 (Timer Ownership):
// This timer callback captures `this` to access backend state and call
// unregister_backend_global(). Safety is ensured by stop() calling
// stop_draining_reaper() before any member destruction.
//
// The callback accesses:
//   - g_shard_state (thread-local, safe)
//   - _config.backend_drain_timeout (member, safe because stop() cancels first)
//   - _pool_cleanup_callback (member, safe because stop() cancels first)
//
void RouterService::start_draining_reaper() {
    // Run the draining reaper every 5 seconds
    _draining_reaper_timer.set_callback([this] { run_draining_reaper(); });
    _draining_reaper_timer.arm_periodic(std::chrono::seconds(5));
    log_main.info("Backend draining reaper started (interval: 5s, timeout: {}s)",
                  _config.backend_drain_timeout.count());
}

void RouterService::stop_draining_reaper() {
    _draining_reaper_timer.cancel();
    log_main.info("Backend draining reaper stopped");
}

void RouterService::run_draining_reaper() {
    // Rule #5: Acquire gate holder to prevent use-after-free during shutdown.
    seastar::gate::holder holder;
    try {
        holder = _timer_gate.hold();
    } catch (const seastar::gate_closed_exception&) {
        log_main.debug("Draining reaper skipped: service is stopping");
        return;
    }

    if (!g_shard_state) return;
    auto& shard = shard_state();
    auto now = std::chrono::steady_clock::now();

    // Find backends on shard 0 that have been draining longer than the timeout
    std::vector<std::pair<BackendId, seastar::socket_address>> to_remove;

    for (const auto& [id, info] : shard.backends) {
        if (info.is_draining) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - info.drain_start_time);
            if (elapsed >= shard.config.backend_drain_timeout) {
                to_remove.emplace_back(id, info.addr);
            }
        }
    }

    if (to_remove.empty()) return;

    // Call pool cleanup callbacks synchronously before launching async removal
    for (const auto& [id, addr] : to_remove) {
        log_router.info("Backend {} drain timeout expired, removing from all shards", id);
        if (_pool_cleanup_callback) {
            _pool_cleanup_callback(addr);
        }
    }

    // Rule #5: Keep gate holder alive for the full async lifetime of all
    // unregister_backend_global() futures via do_with. Without this, the holder
    // would drop when run_draining_reaper() returns, leaving the futures
    // unprotected — stop() could close the gate and destroy members while the
    // futures are still in flight.
    (void)seastar::do_with(std::move(holder), std::move(to_remove),
        [this](seastar::gate::holder&, std::vector<std::pair<BackendId, seastar::socket_address>>& to_remove) {
            return seastar::parallel_for_each(to_remove,
                [this](const std::pair<BackendId, seastar::socket_address>& entry) {
                    return unregister_backend_global(entry.first);
                });
        }).handle_exception([](std::exception_ptr ep) {
            // Rule #9: every catch must log at warn level
            try {
                std::rethrow_exception(ep);
            } catch (const std::exception& e) {
                log_router.warn("Failed to unregister drained backends: {}", e.what());
            }
        });
}

// ============================================================================
// Routing-Score Weights Provider Refresh Timer (shard 0, off request path)
// ============================================================================
//
// HARD RULE #5 (Timer Ownership):
// The callback captures `this` to reach _weights_provider and the shard-0
// backend set. It acquires a _timer_gate holder at entry and moves it into the
// async chain's .finally(), so the gate stays held for the whole refresh; stop()
// closes _timer_gate (waiting for any in-flight refresh) BEFORE
// stop_weights_refresh() cancels the timer.
//
void RouterService::start_weights_refresh(std::unique_ptr<RoutingWeightsProvider> provider,
                                          std::chrono::seconds interval) {
    _weights_provider = std::move(provider);
    _weights_refresh_timer.set_callback([this] {
        seastar::gate::holder holder;
        try {
            holder = _timer_gate.hold();
        } catch (const seastar::gate_closed_exception&) {
            return;  // service is stopping
        }
        // Rule #5: move the holder into .finally() so it outlives the whole
        // async refresh, not just this synchronous callback body.
        (void)refresh_routing_weights()
            .handle_exception([](std::exception_ptr ep) {
                // Rule #9: every catch logs at warn minimum. A provider fault
                // leaves the last-published snapshot in place (or the empty
                // stock snapshot) — routing keeps working on configured weights.
                try {
                    std::rethrow_exception(ep);
                } catch (const std::exception& e) {
                    log_router.warn("Routing-weights refresh failed: {}", e.what());
                }
            })
            .finally([holder = std::move(holder)] {});
    });
    _weights_refresh_timer.arm_periodic(interval);
    log_main.info("Routing-weights provider refresh started (interval: {}s)",
                  interval.count());
}

void RouterService::stop_weights_refresh() {
    _weights_refresh_timer.cancel();
}

seastar::future<> RouterService::refresh_routing_weights() {
    if (!_weights_provider || !g_shard_state) {
        co_return;
    }

    // Gather the DISTINCT anchor keys from shard 0's registered backends. The
    // backend set is operator-bounded (Rule #4/#17: <= 256, no yield needed),
    // and dedup keeps the provider query count at the number of distinct label
    // triples, not the backend count.
    std::vector<RoutingWeightsKey> keys;
    absl::flat_hash_set<RoutingWeightsKey, RoutingWeightsKeyHash> seen;
    for (const auto& [id, info] : shard_state().backends) {
        RoutingWeightsKey key{info.model_family, info.type, info.hardware_label};
        if (seen.insert(key).second) {
            keys.push_back(std::move(key));
        }
    }

    // Consult the provider OFF the request path. build_routing_weights_snapshot
    // is synchronous (per the provider contract, weights_for() is a non-blocking
    // local lookup), so there is no sequential-await loop here (Rule #2 N/A).
    RoutingWeightsSnapshot snapshot =
        build_routing_weights_snapshot(*_weights_provider, keys);

    co_await broadcast_routing_weights_overrides(std::move(snapshot));
}

seastar::future<> RouterService::remove_routes_for_backend(BackendId b_id) {
    // Remove all REMOTE routes pointing to this backend
    // This is called when a cluster peer fails and we need to prune orphaned routes
    if (!g_shard_state) co_return;
    auto& state = shard_state();
    RadixTree* tree = state.tree.get();
    if (!tree) {
        co_return;
    }

    size_t removed = tree->remove_routes_by_backend(b_id, RouteOrigin::REMOTE);
    if (removed > 0) {
        state.stats.cluster_routes_pruned += removed;
        log_router.info("Shard {}: Pruned {} orphaned routes for failed peer backend {}",
                        seastar::this_shard_id(), removed, b_id);
    }

    // Rule #17: Yield after tree traversal to avoid reactor stall.
    // remove_routes_by_backend traverses potentially large tree (up to max_routes).
    co_await seastar::coroutine::maybe_yield();
}

seastar::future<> RouterService::handle_node_state_change(BackendId backend, NodeState node_state) {
    if (node_state == NodeState::DRAINING) {
        log_router.info("Received DRAINING notification for backend {} - marking as draining", backend);

        // Broadcast draining state to all shards to stop new traffic to this backend.
        // The is_draining flag is checked by get_live_backends()/get_live_backend_infos(),
        // which all routing paths use.  We intentionally preserve the original weight so
        // it is restored correctly when the backend returns to ACTIVE.
        return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
            [backend](unsigned shard_id) {
                return seastar::smp::submit_to(shard_id, [backend] {
                    if (!g_shard_state) return seastar::make_ready_future<>();
                    auto& state = shard_state();
                    auto it = state.backends.find(backend);
                    if (it != state.backends.end()) {
                        it->second.is_draining = true;
                        it->second.drain_start_time = std::chrono::steady_clock::now();
                        log_router.debug("Shard {}: Backend {} marked draining (weight {} preserved)",
                                        seastar::this_shard_id(), backend, it->second.weight);
                    }
                    return seastar::make_ready_future<>();
                });
            });
    } else if (node_state == NodeState::ACTIVE) {
        log_router.info("Received ACTIVE notification for backend {} - restoring to active", backend);
        return seastar::parallel_for_each(boost::irange(0u, ranvier::reactor_shard_count()),
            [backend](unsigned shard_id) {
                return seastar::smp::submit_to(shard_id, [backend] {
                    if (!g_shard_state) return seastar::make_ready_future<>();
                    auto& state = shard_state();
                    auto it = state.backends.find(backend);
                    if (it != state.backends.end() && it->second.is_draining) {
                        it->second.is_draining = false;
                        log_router.debug("Shard {}: Backend {} restored to active (weight {})",
                                        seastar::this_shard_id(), backend, it->second.weight);
                    }
                    return seastar::make_ready_future<>();
                });
            });
    }

    return seastar::make_ready_future<>();
}

// ============================================================================
// Cache Event Support (Push-Based Cache Eviction Notifications)
// ============================================================================

uint32_t RouterService::evict_by_prefix_hash_local(
    uint64_t prefix_hash, BackendId backend_id, uint64_t event_timestamp_ms) {
    if (!g_shard_state) return 0;
    auto& state = shard_state();

    // Timestamp conflict resolution: discard events older than last state change
    auto key = ShardLocalState::PrefixBackendKey{prefix_hash, backend_id};
    auto ts_it = state.cache_event_timestamps.find(key);
    if (ts_it != state.cache_event_timestamps.end() &&
        event_timestamp_ms <= ts_it->second.timestamp_ms) {
        state.cache_event_stats.evictions_stale++;
        return 0;
    }

    // Bound timestamp map (Rule #4)
    if (state.cache_event_timestamps.size() >= ShardLocalState::MAX_CACHE_TIMESTAMPS &&
        ts_it == state.cache_event_timestamps.end()) {
        // At capacity and this is a new key — skip storing to stay bounded.
        // The eviction itself still proceeds.
        log_router.warn("Cache event timestamp map at capacity ({}) on shard {}, "
                        "skipping timestamp storage for new entry",
                        ShardLocalState::MAX_CACHE_TIMESTAMPS, seastar::this_shard_id());
    } else {
        state.cache_event_timestamps[key] = {event_timestamp_ms};
    }

    // Look up the prefix hash in the reverse index
    auto idx_it = state.prefix_hash_index.find(prefix_hash);
    if (idx_it == state.prefix_hash_index.end() ||
        idx_it->second.find(backend_id) == idx_it->second.end()) {
        state.cache_event_stats.evictions_unknown++;
        return 0;
    }

    // Remove the backend from the reverse index
    idx_it->second.erase(backend_id);
    if (idx_it->second.empty()) {
        state.prefix_hash_index.erase(idx_it);
    }

    // Remove routes from the RadixTree for this backend
    // Use remove_routes_by_backend which removes all routes for a backend+origin.
    // For push-eviction, we remove both LOCAL and REMOTE routes since the backend
    // is authoritative about its own cache state.
    RadixTree* tree = state.tree.get();
    if (!tree) return 0;

    size_t removed = tree->remove_routes_by_backend(backend_id, RouteOrigin::LOCAL);
    removed += tree->remove_routes_by_backend(backend_id, RouteOrigin::REMOTE);

    if (removed > 0) {
        state.cache_event_stats.evictions_applied++;
        log_router.debug("Shard {}: Evicted {} routes for backend {} via push event (hash={})",
                         seastar::this_shard_id(), removed, backend_id, prefix_hash);
    }
    return static_cast<uint32_t>(removed);
}

seastar::future<uint32_t> RouterService::evict_by_prefix_hash_global(
    uint64_t prefix_hash, BackendId backend_id, uint64_t event_timestamp_ms) {
    // Dispatch eviction to all shards and sum results
    // Rule #14: use invoke_on_all pattern via parallel_for_each
    uint32_t total_evicted = 0;
    co_await seastar::parallel_for_each(
        boost::irange(0u, ranvier::reactor_shard_count()),
        [prefix_hash, backend_id, event_timestamp_ms, &total_evicted](unsigned shard_id) {
            return seastar::smp::submit_to(shard_id,
                [prefix_hash, backend_id, event_timestamp_ms] {
                    return RouterService::evict_by_prefix_hash_local(
                        prefix_hash, backend_id, event_timestamp_ms);
                }).then([&total_evicted](uint32_t count) {
                    total_evicted += count;
                });
        });
    co_return total_evicted;
}

RouterService::CacheEventStatsSnapshot RouterService::get_cache_event_stats() {
    if (!g_shard_state) return {};
    auto& s = shard_state().cache_event_stats;
    return {s.events_received, s.evictions_applied, s.evictions_stale,
            s.evictions_unknown, s.auth_failures, s.parse_errors,
            s.loads_applied, s.loads_ignored_stale, s.loads_ignored_unknown,
            s.loads_ignored_different_backend};
}

// ----------------------------------------------------------------------------
// Loaded events
//
// See router_service.hpp doc on load_route_global for the design rationale.
// Strict subset: we do not have token IDs in the wire format, and the
// RadixTree is keyed on tokens, so we cannot materialize a brand-new route
// from a loaded event. The most we can do is refresh the timestamp/liveness
// state for (prefix_hash, backend_id) pairs we already know about, so that
// subsequent evict events resolve correctly.
// ----------------------------------------------------------------------------

uint32_t RouterService::load_route_local(
    uint64_t prefix_hash, BackendId backend_id, uint64_t event_timestamp_ms) {
    if (!g_shard_state) return 0;
    auto& state = shard_state();

    // Conflict resolution: discard loads older than the most recent state
    // change for this (prefix_hash, backend_id).
    auto key = ShardLocalState::PrefixBackendKey{prefix_hash, backend_id};
    auto ts_it = state.cache_event_timestamps.find(key);
    if (ts_it != state.cache_event_timestamps.end() &&
        event_timestamp_ms <= ts_it->second.timestamp_ms) {
        state.cache_event_stats.loads_ignored_stale++;
        metrics().record_cache_event_load_ignored_stale_ts();
        return 0;
    }

    // Bound timestamp map (Rule #4)
    if (state.cache_event_timestamps.size() >= ShardLocalState::MAX_CACHE_TIMESTAMPS &&
        ts_it == state.cache_event_timestamps.end()) {
        log_router.warn("Cache event timestamp map at capacity ({}) on shard {}, "
                        "skipping timestamp storage for new load entry",
                        ShardLocalState::MAX_CACHE_TIMESTAMPS, seastar::this_shard_id());
    } else {
        state.cache_event_timestamps[key] = {event_timestamp_ms};
    }

    // Strict subset: only "applied" if we already track this
    // (hash, backend) on this shard. Anything else is ignored.
    auto idx_it = state.prefix_hash_index.find(prefix_hash);
    if (idx_it == state.prefix_hash_index.end()) {
        state.cache_event_stats.loads_ignored_unknown++;
        metrics().record_cache_event_load_ignored_unknown_hash();
        return 0;
    }
    if (idx_it->second.find(backend_id) == idx_it->second.end()) {
        state.cache_event_stats.loads_ignored_different_backend++;
        metrics().record_cache_event_load_ignored_different_backend();
        return 0;
    }

    state.cache_event_stats.loads_applied++;
    log_router.debug("Shard {}: Refreshed load for backend {} (hash={}) via push event",
                     seastar::this_shard_id(), backend_id, prefix_hash);
    return 1;
}

seastar::future<uint32_t> RouterService::load_route_global(
    uint64_t prefix_hash, BackendId backend_id, uint64_t event_timestamp_ms) {
    // Rule #14: fan out to all shards. Each shard checks its own
    // prefix_hash_index and updates its own timestamp map.
    uint32_t total_applied = 0;
    co_await seastar::parallel_for_each(
        boost::irange(0u, ranvier::reactor_shard_count()),
        [prefix_hash, backend_id, event_timestamp_ms, &total_applied](unsigned shard_id) {
            return seastar::smp::submit_to(shard_id,
                [prefix_hash, backend_id, event_timestamp_ms] {
                    return RouterService::load_route_local(
                        prefix_hash, backend_id, event_timestamp_ms);
                }).then([&total_applied](uint32_t count) {
                    total_applied += count;
                });
        });
    co_return total_applied;
}

void RouterService::record_cache_event_received() {
    if (g_shard_state) shard_state().cache_event_stats.events_received++;
}

void RouterService::record_cache_event_auth_failure() {
    if (g_shard_state) shard_state().cache_event_stats.auth_failures++;
}

void RouterService::record_cache_event_parse_error() {
    if (g_shard_state) shard_state().cache_event_stats.parse_errors++;
}

// ============================================================================
// Native KV-Event Application
// ============================================================================
// Translated ops arrive from the subscriber's OS thread via alien::run_on on
// shard 0, already reallocated reactor-side. UPSERT/REMOVE maintain
// prefix_hash_index as an exact residency mirror; the RadixTree is untouched
// on per-block evictions (stale routes are neutralized by the
// verified-residency check at decision time — see apply_native_kv_ops docs
// in router_service.hpp).

void RouterService::apply_native_kv_ops_local(const NativeKvOp* ops, size_t count) {
    if (!g_shard_state || ops == nullptr) return;
    auto& state = shard_state();

    for (size_t i = 0; i < count; ++i) {
        const NativeKvOp& op = ops[i];
        switch (op.kind) {
        case NativeKvOp::Kind::UPSERT: {
            if (state.recent_routing_keys.contains(op.prefix_hash)) {
                state.stats.native_routing_key_matches++;
            }
            // Shares the bespoke-protocol timestamp map so a native store at
            // t=2 blocks a stale HTTP evict at t=1 (and vice versa).
            auto key = ShardLocalState::PrefixBackendKey{op.prefix_hash, op.backend};
            auto ts_it = state.cache_event_timestamps.find(key);
            if (ts_it != state.cache_event_timestamps.end() &&
                op.ts_ms <= ts_it->second.timestamp_ms) {
                break;  // stale (reorder / duplicate shipment)
            }
            if (ts_it != state.cache_event_timestamps.end() ||
                state.cache_event_timestamps.size() < ShardLocalState::MAX_CACHE_TIMESTAMPS) {
                state.cache_event_timestamps[key] = {op.ts_ms};
            }

            uint32_t& entries = state.native_kv.index_entries[op.backend];
            auto idx_it = state.prefix_hash_index.find(op.prefix_hash);
            bool present = idx_it != state.prefix_hash_index.end() &&
                           idx_it->second.contains(op.backend);
            if (!present) {
                if (entries >= ShardLocalState::NativeKvState::MAX_ENTRIES_PER_BACKEND) {
                    state.stats.native_index_overflow++;
                    break;  // ledger caps make this unreachable in practice (Rule #4 backstop)
                }
                state.prefix_hash_index[op.prefix_hash].insert(op.backend);
                entries++;
            }
            state.stats.native_upserts++;
            state.touch_native_fresh(op.backend);
            break;
        }
        case NativeKvOp::Kind::REMOVE: {
            auto key = ShardLocalState::PrefixBackendKey{op.prefix_hash, op.backend};
            auto ts_it = state.cache_event_timestamps.find(key);
            if (ts_it != state.cache_event_timestamps.end() &&
                op.ts_ms <= ts_it->second.timestamp_ms) {
                break;
            }
            if (ts_it != state.cache_event_timestamps.end() ||
                state.cache_event_timestamps.size() < ShardLocalState::MAX_CACHE_TIMESTAMPS) {
                state.cache_event_timestamps[key] = {op.ts_ms};
            }

            auto idx_it = state.prefix_hash_index.find(op.prefix_hash);
            if (idx_it != state.prefix_hash_index.end() &&
                idx_it->second.erase(op.backend) > 0) {
                if (idx_it->second.empty()) {
                    state.prefix_hash_index.erase(idx_it);
                }
                auto cnt = state.native_kv.index_entries.find(op.backend);
                if (cnt != state.native_kv.index_entries.end() && cnt->second > 0) {
                    cnt->second--;
                }
                state.stats.native_removes++;
            }
            state.touch_native_fresh(op.backend);
            break;
        }
        case NativeKvOp::Kind::ALIVE:
            // Liveness only. Deliberately does not restore completeness after
            // a RESET: the subscription being alive says nothing about the
            // blocks the purged index no longer lists.
            state.touch_native_fresh(op.backend);
            break;
        case NativeKvOp::Kind::COMPLETE:
            // The subscriber saw this stream from publisher sequence 0 (a full
            // connect-backfill, or a live frame from a (re)started engine):
            // absence from the index is now a verified eviction.
            state.mark_native_complete(op.backend);
            state.touch_native_fresh(op.backend);
            state.stats.native_completes++;
            break;
        case NativeKvOp::Kind::MATERIALIZE: {
            if (op.boundary_step == 0 || op.tokens.empty() ||
                op.first_new_token_count == 0 ||
                op.first_new_token_count > op.tokens.size()) {
                break;
            }
            RadixTree* tree = state.tree.get();
            if (!tree) break;

            // Rule #14: the tree's insert contract requires locally-allocated
            // tokens; the op's vector may be a cross-shard read through the
            // shipment's foreign_ptr. One local copy serves every boundary.
            std::vector<int32_t> local_tokens(op.tokens.begin(), op.tokens.end());

            for (size_t count = op.first_new_token_count;
                 count <= local_tokens.size(); count += op.boundary_step) {
                if (count < state.config.min_token_length) continue;
                if (state.config.max_route_tokens > 0 &&
                    count > state.config.max_route_tokens) {
                    break;
                }
                if (state.config.max_routes > 0) {
                    while (tree->route_count() >= state.config.max_routes) {
                        if (tree->evict_lowest_trust()) {
                            state.stats.routes_evicted++;
                        } else {
                            break;
                        }
                    }
                }
                auto inserted = tree->insert_if_trusted(
                    std::span<const TokenId>(local_tokens.data(), count),
                    op.backend, RouteOrigin::PUSH);
                if (inserted == TrustInsertResult::INSERTED_NEW ||
                    inserted == TrustInsertResult::OVERWROTE) {
                    state.stats.native_routes_materialized++;
                } else if (inserted == TrustInsertResult::REFUSED) {
                    state.stats.native_materialize_trust_skips++;
                }
            }
            // Deliberately NO touch_native_fresh here: freshness is earned by
            // the ops that maintain the prefix_hash_index mirror (UPSERT /
            // REMOVE / ALIVE / CLEAR). A MATERIALIZE alone marking the stream
            // fresh would flip the anchor into verified mode with no index
            // entry behind it — and the next lookup would verdict the
            // just-created route "verified evicted" and divert off it. The
            // ledger always ships the boundary UPSERTs in the same shipment,
            // so production freshness is unaffected.
            break;
        }
        case NativeKvOp::Kind::CLEAR:
        case NativeKvOp::Kind::RESET:
            // Dispatched through native_purge_backend_local by the shard-0
            // coroutine; ignored here so a misrouted op cannot bypass the
            // sweep semantics.
            break;
        }
        state.stats.native_ops_applied++;
    }
}

// Per-shard purge for CLEAR (AllBlocksCleared: cache is empty — index AND
// routes go) and RESET (stream fault: index entries go, routes stay, and
// verified trust drops so routing falls back to the probabilistic signal).
// Synchronous sweep over prefix_hash_index — restart-class rarity, same
// posture as the existing remove_routes_for_backend sweep.
static void native_purge_backend_local(BackendId backend, bool clear_routes,
                                       bool drop_trust) {
    if (!g_shard_state) return;
    auto& state = shard_state();

    // Two passes: collect, then erase — flat_hash_map iterators don't
    // survive erasure during iteration. Bounded by index size (<= max_routes
    // + native cap).
    std::vector<uint64_t> to_erase;
    for (auto& [hash, backends] : state.prefix_hash_index) {
        if (backends.contains(backend)) {
            to_erase.push_back(hash);
        }
    }
    for (uint64_t hash : to_erase) {
        auto it = state.prefix_hash_index.find(hash);
        if (it == state.prefix_hash_index.end()) continue;
        it->second.erase(backend);
        if (it->second.empty()) {
            state.prefix_hash_index.erase(it);
        }
    }
    state.native_kv.index_entries.erase(backend);

    if (clear_routes) {
        if (RadixTree* tree = state.tree.get()) {
            size_t removed = tree->remove_routes_by_backend(backend, RouteOrigin::LOCAL);
            removed += tree->remove_routes_by_backend(backend, RouteOrigin::REMOTE);
            if (removed > 0) {
                log_router.debug("Shard {}: native AllBlocksCleared purged {} routes for backend {}",
                                 seastar::this_shard_id(), removed, backend);
            }
        }
        state.stats.native_clears++;
        // Stream is alive and exact (it just told us the cache is empty), and
        // empty is a known starting point: every later store is reported, so
        // absence is a verified eviction from here on.
        state.touch_native_fresh(backend);
        state.mark_native_complete(backend);
    }
    if (drop_trust) {
        // The ledger and this backend's index entries were just wiped while its
        // cache stays warm: absence stays untrusted until a CLEAR or COMPLETE,
        // however soon ALIVE heartbeats make the stream fresh again.
        state.native_kv.fresh.erase(backend);
        state.native_kv.complete.erase(backend);
        state.stats.native_resets++;
    }
}

seastar::future<> RouterService::apply_native_kv_ops(std::vector<NativeKvOp> ops) {
    // Wire order is semantically load-bearing: a shipment can interleave
    // op batches with CLEAR/RESET (e.g. [UPSERT(t1), CLEAR(t2), UPSERT(t2)]
    // when an engine restarts mid-cycle), and applying the purge out of
    // order would let pre-clear upserts resurrect afterwards. So: walk the
    // ops in order, broadcasting each contiguous UPSERT/REMOVE/ALIVE segment,
    // and dispatch each CLEAR/RESET as its own per-backend sweep at its
    // position. Segments and sweeps are both rare-multiplicity per shipment
    // (one segment, zero sweeps in steady state); the sequential co_awaits
    // here are control-plane application, not a data-plane fan-out.
    //
    // Rule #14: shards READ the ops through the foreign_ptr (index ranges,
    // no captures of raw data) and write only their own shard state;
    // MATERIALIZE token payloads are copied locally before tree insertion.
    // Rule #20: the coroutine frame keeps `shared` alive across co_awaits.
    auto shared = seastar::make_foreign(
        std::make_unique<std::vector<NativeKvOp>>(std::move(ops)));

    const size_t count = shared->size();
    size_t segment_start = 0;
    for (size_t i = 0; i <= count; ++i) {
        const bool is_sweep = i < count &&
            ((*shared)[i].kind == NativeKvOp::Kind::CLEAR ||
             (*shared)[i].kind == NativeKvOp::Kind::RESET);
        if (i < count && !is_sweep) continue;

        if (i > segment_start) {
            const size_t a = segment_start;
            const size_t b = i;
            co_await seastar::smp::invoke_on_all([&shared, a, b] {
                if (!g_shard_state) return;
                apply_native_kv_ops_local(shared->data() + a, b - a);
            });
        }
        if (is_sweep) {
            const BackendId backend = (*shared)[i].backend;
            const bool clear_routes = (*shared)[i].kind == NativeKvOp::Kind::CLEAR;
            const bool drop_trust = (*shared)[i].kind == NativeKvOp::Kind::RESET;
            co_await seastar::smp::invoke_on_all([backend, clear_routes, drop_trust] {
                native_purge_backend_local(backend, clear_routes, drop_trust);
            });
        }
        segment_start = i + 1;
    }
}

RouterService::NativeKvStatsSnapshot RouterService::get_native_kv_stats() {
    if (!g_shard_state) return {};
    auto& st = shard_state().stats;
    return {st.native_ops_applied, st.native_upserts, st.native_removes,
            st.native_clears, st.native_resets, st.native_index_overflow,
            st.native_verified_hits, st.native_verified_downgrades,
            st.native_verified_cold_honored, st.native_holder_redirects,
            st.native_routes_materialized, st.native_materialize_trust_skips,
            st.native_completes, st.native_absence_untrusted,
            st.native_verified_depth_skips, st.replica_dispatches,
            st.replica_designations, st.replica_holders_saturated,
            st.native_routing_key_matches};
}

RouterService::NativeStreamProbeState RouterService::native_stream_probe_state(BackendId id) {
    if (!g_shard_state) return {};
    const auto& state = shard_state();
    NativeStreamProbeState out;
    // Live, not native_residency_fresh: a quarantined stream must stay
    // probe-eligible so a restart with the right model can lift it.
    out.fresh = state.config.kv_residency_freshness_ttl.count() > 0 &&
                state.native_stream_live(id);
    if (auto it = state.native_kv.complete_epoch.find(id);
        it != state.native_kv.complete_epoch.end()) {
        out.complete_epoch = it->second;
    }
    return out;
}

void RouterService::set_native_alignment_local(BackendId id, NativeAlignmentState s) {
    if (!g_shard_state) return;
    auto& alignment = g_shard_state->native_kv.alignment;
    if (s.verdict == NativeAlignment::PENDING && !s.quarantined) {
        alignment.erase(id);
        return;
    }
    if (!alignment.contains(id) &&
        alignment.size() >= ShardLocalState::NativeKvState::MAX_BACKENDS) {
        return;  // bounded; an untracked backend is never quarantined
    }
    alignment[id] = s;
}

seastar::future<> RouterService::set_native_alignment_global(BackendId id,
                                                             NativeAlignmentState s) {
    // Trivially copyable: no heap crosses the shard boundary (Rule #14).
    return seastar::smp::invoke_on_all([id, s] { set_native_alignment_local(id, s); });
}

RouterService::NativeAlignmentState RouterService::native_alignment(BackendId id) {
    if (!g_shard_state) return {};
    const auto& alignment = g_shard_state->native_kv.alignment;
    auto it = alignment.find(id);
    return it == alignment.end() ? NativeAlignmentState{} : it->second;
}

void RouterService::set_native_fresh_for_testing(BackendId id, bool complete) {
    if (!g_shard_state) return;
    g_shard_state->touch_native_fresh(id);
    if (complete) {
        g_shard_state->mark_native_complete(id);
    } else {
        g_shard_state->native_kv.complete.erase(id);
    }
}

void RouterService::native_purge_backend_local_for_testing(BackendId backend,
                                                           bool clear_routes,
                                                           bool drop_trust) {
    native_purge_backend_local(backend, clear_routes, drop_trust);
}

void RouterService::set_fail_open_for_testing(bool active) {
    if (!g_shard_state) return;
    g_shard_state->fail_open_active = active;
}

void RouterService::update_prefix_hash_index_for_testing(uint64_t prefix_hash, BackendId backend_id) {
    if (!g_shard_state) return;
    shard_state().prefix_hash_index[prefix_hash].insert(backend_id);
}

bool RouterService::check_native_key_alignment_for_testing() {
    if (!g_shard_state) return false;
    return check_native_key_alignment(shard_state());
}

std::vector<BackendId> RouterService::replica_probe_order_for_testing(
        const std::vector<int32_t>& tokens) {
    std::vector<BackendId> order;
    if (!g_shard_state) return order;
    auto& state = shard_state();
    const auto live = state.get_live_backends();
    const size_t prefix_len = std::min(tokens.size(), state.config.prefix_token_length);
    const uint64_t hash = hash_prefix(tokens.data(), prefix_len, state.config.block_alignment);
    const auto n = static_cast<int32_t>(live.size());
    order.reserve(live.size());
    for (int32_t probe = 0; probe < n; ++probe) {
        const BackendId id =
            live[static_cast<size_t>(jump_consistent_hash(hash + static_cast<uint64_t>(probe), n))];
        if (std::find(order.begin(), order.end(), id) == order.end()) {
            order.push_back(id);
        }
    }
    return order;
}

void RouterService::learn_route_for_testing(std::vector<int32_t> tokens, BackendId backend) {
    if (!g_shard_state) return;
    std::vector<PendingLocalRoute> batch;
    batch.push_back(PendingLocalRoute{std::move(tokens), backend});
    apply_local_batch_to_tree(batch);
}

void RouterService::learn_remote_route_for_testing(std::vector<int32_t> tokens, BackendId backend) {
    if (!g_shard_state) return;
    std::vector<PendingRemoteRoute> batch;
    batch.push_back(PendingRemoteRoute{std::move(tokens), backend});
    apply_route_batch_to_local_tree(batch);
}

size_t RouterService::ttl_cleanup_phases_for_testing(
    std::chrono::steady_clock::time_point default_cutoff) {
    if (!g_shard_state) return 0;
    auto& state = shard_state();
    RadixTree* tree = state.tree.get();
    if (!tree) return 0;
    size_t removed = tree->remove_expired(default_cutoff);
    state.stats.routes_expired += removed;
    tree->compact();
    auto rebuilt = collect_live_route_index(state);
    swap_in_rebuilt_index(state, std::move(rebuilt));
    return removed;
}

bool RouterService::prefix_hash_index_contains_for_testing(uint64_t prefix_hash,
                                                           BackendId backend_id) {
    if (!g_shard_state) return false;
    auto& index = shard_state().prefix_hash_index;
    auto it = index.find(prefix_hash);
    return it != index.end() && it->second.contains(backend_id);
}

size_t RouterService::prefix_hash_index_size_for_testing() {
    if (!g_shard_state) return 0;
    return shard_state().prefix_hash_index.size();
}

uint64_t RouterService::headroom_redirects_for_testing() {
    if (!g_shard_state) return 0;
    return shard_state().stats.headroom_redirects;
}

uint64_t RouterService::load_aware_fallbacks_for_testing() {
    if (!g_shard_state) return 0;
    return shard_state().stats.load_aware_fallbacks;
}

bool RouterService::eager_learn_on_miss() {
    if (!g_shard_state) return false;
    return shard_state().config.miss_placement == RoutingConfig::MissPlacement::LEAST_LOADED;
}

uint64_t RouterService::remote_routes_trust_refused_for_testing() {
    if (!g_shard_state) return 0;
    return shard_state().stats.remote_routes_trust_refused;
}

uint64_t RouterService::remote_routes_converged_for_testing() {
    if (!g_shard_state) return 0;
    return shard_state().stats.remote_routes_converged;
}

uint64_t RouterService::local_routes_converged_for_testing() {
    if (!g_shard_state) return 0;
    return shard_state().stats.local_routes_converged;
}

std::optional<BackendId> RouterService::lookup_backend_for_testing(
    const std::vector<int32_t>& tokens) {
    if (!g_shard_state) return std::nullopt;
    RadixTree* tree = shard_state().tree.get();
    if (!tree) return std::nullopt;
    return tree->lookup(tokens);
}

uint32_t RouterService::native_index_entries_for_testing(BackendId id) {
    if (!g_shard_state) return 0;
    auto& entries = shard_state().native_kv.index_entries;
    auto it = entries.find(id);
    return it == entries.end() ? 0 : it->second;
}

// ============================================================================
// Testing Support
// ============================================================================

void RouterService::reset_shard_state_for_testing(const RoutingConfig* cfg) {
    if (g_shard_state) {
        g_shard_state->reset_for_testing(cfg);
    } else if (cfg) {
        // If no state exists but config provided, create new state
        g_shard_state = std::make_unique<ShardLocalState>();
        g_shard_state->init(*cfg);
    }
}

void RouterService::set_circuit_cleanup_callback(CircuitCleanupCallback callback) {
    if (g_shard_state) {
        g_shard_state->circuit_cleanup_callback = std::move(callback);
    }
}

void RouterService::register_backend_for_testing(BackendId id, seastar::socket_address addr,
                                                   uint32_t weight, uint32_t priority,
                                                   bool supports_token_ids,
                                                   double compression_ratio,
                                                   BackendType type,
                                                   PoolRole pool_role) {
    if (!g_shard_state) return;
    auto& state = *g_shard_state;
    // Mirror register_backend_global()'s auto-downgrade so tests see the
    // same invariant: non-vLLM types never carry supports_token_ids=true.
    if ((type == BackendType::CEREBRAS || type == BackendType::OPENAI_COMPATIBLE)
            && supports_token_ids) {
        supports_token_ids = false;
    }
    state.backends[id] = BackendInfo{addr, weight, priority, supports_token_ids,
                                      compression_ratio, type, pool_role};

    // Mirror register_backend_global()'s capacity-weighted-uptime stamp so the
    // gpu_seconds accounting behaves identically under test.
    auto& info = state.backends[id];
    info.gpu_seconds_segment_start = std::chrono::steady_clock::now();
    info.gpu_seconds_live = !state.dead_backends.contains(id);

    bool exists = false;
    for (auto existing : state.backend_ids) {
        if (existing == id) { exists = true; break; }
    }
    if (!exists) {
        state.backend_ids.push_back(id);
    }
}

void RouterService::insert_route_for_testing(const std::vector<int32_t>& tokens, BackendId backend) {
    if (!g_shard_state) return;
    RadixTree* tree = g_shard_state->tree.get();
    if (!tree) return;
    tree->insert(tokens, backend, RouteOrigin::LOCAL);
}

void RouterService::set_backend_draining_for_testing(BackendId id) {
    if (!g_shard_state) return;
    auto it = g_shard_state->backends.find(id);
    if (it != g_shard_state->backends.end()) {
        it->second.is_draining = true;
        it->second.drain_start_time = std::chrono::steady_clock::now();
    }
}

void RouterService::clear_backend_draining_for_testing(BackendId id) {
    if (!g_shard_state) return;
    auto it = g_shard_state->backends.find(id);
    if (it != g_shard_state->backends.end()) {
        it->second.is_draining = false;
    }
}

void RouterService::mark_backend_dead_for_testing(BackendId id) {
    if (!g_shard_state) return;
    g_shard_state->dead_backends.insert(id);
}

void RouterService::unregister_backend_for_testing(BackendId id) {
    if (!g_shard_state) return;
    auto& state = *g_shard_state;
    state.backends.erase(id);
    auto it = std::find(state.backend_ids.begin(), state.backend_ids.end(), id);
    if (it != state.backend_ids.end()) {
        state.backend_ids.erase(it);
    }
    state.dead_backends.erase(id);
    // Keep the for_testing helper symmetric with the production unregister
    // path, which clears the api-key side-map.
    state.backend_api_keys.erase(id);
}

void RouterService::set_backend_api_key_for_testing(BackendId id, std::string api_key) {
    if (!g_shard_state) return;
    g_shard_state->backend_api_keys[id] = std::move(api_key);
}

size_t RouterService::get_route_count_for_testing() {
    if (!g_shard_state) return 0;
    RadixTree* tree = g_shard_state->tree.get();
    if (!tree) return 0;
    return tree->route_count();
}

void RouterService::set_cache_headroom_for_testing(BackendId id, double pressure) {
    if (!g_shard_state) return;
    auto& cache = g_shard_state->cache_headroom_cache;
    if (cache.pressure.size() >= ShardLocalState::CacheHeadroomCache::MAX_ENTRIES) return;
    cache.pressure[id] = pressure;
    cache.updated_at = std::chrono::steady_clock::now();
}

void RouterService::set_residency_for_testing(BackendId id, double residency) {
    if (!g_shard_state) return;
    g_shard_state->apply_residency(id, residency);
}

void RouterService::set_backend_hardware_cost_for_testing(BackendId id, std::string gpu_tier,
                                                           double cost_per_hour) {
    if (!g_shard_state) return;
    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) return;
    it->second.gpu_tier = std::move(gpu_tier);
    it->second.cost_per_hour = cost_per_hour;
}

void RouterService::set_backend_gpu_count_for_testing(BackendId id, double gpu_count) {
    if (!g_shard_state) return;
    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) return;
    it->second.gpu_count = gpu_count;
}

void RouterService::set_backend_gpu_tier_for_testing(BackendId id, std::string gpu_tier) {
    if (!g_shard_state) return;
    auto it = g_shard_state->backends.find(id);
    if (it == g_shard_state->backends.end()) return;
    it->second.gpu_tier = std::move(gpu_tier);
}

} // namespace ranvier
