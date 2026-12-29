// Ranvier Core - Router Service Integration Tests (Seastar-dependent)
//
// Tests for the core routing brain: RouterService + RadixTree + ShardLocalState.
// Exercises shard-local paths of RouterService methods using test helpers that
// bypass async cross-shard broadcast (which requires a running Seastar reactor).
//
// Test cases:
//   1. Route learning from proxied requests (ART insert + lookup)
//   2. Route TTL expiration and cleanup
//   3. Cross-shard route broadcast (batch application to local tree)
//   4. Backend registration/deregistration with route cleanup
//   5. Draining mode with timeout

#include "router_service.hpp"
#include "backend_registry.hpp"
#include "parse_utils.hpp"
#include "config.hpp"
#include "radix_tree.hpp"
#include "node_slab.hpp"
#include "types.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <seastar/net/inet_address.hh>
#include <seastar/net/socket_defs.hh>

using namespace ranvier;

// =============================================================================
// Helper
// =============================================================================
static seastar::socket_address make_addr(const char* ip, uint16_t port) {
    return seastar::socket_address(seastar::net::inet_address(ip), port);
}

// =============================================================================
// Fixture
// =============================================================================
class RouterServiceTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        // Use block_alignment=1 so small token vectors work with RadixTree.
        // RadixTree::insert truncates to (tokens.size()/alignment)*alignment.
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        cfg_.load_aware_routing = false;  // Deterministic tests
        cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;  // Deterministic: no load-aware hash

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        // Destroy router first to deregister metrics before clearing shard state
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }

    // Helper: destroy existing router before creating a new one.
    // Prevents Seastar metric name collisions (old metrics must be
    // deregistered before new ones with the same names are registered).
    template<typename... Args>
    void recreate_router(Args&&... args) {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
        router_ = std::make_unique<RouterService>(std::forward<Args>(args)...);
    }

    void register_two_backends() {
        RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
        RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
    }

    void register_three_backends() {
        register_two_backends();
        RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));
    }

    // Replication-by-diversion fixture: BOUNDED_LOAD with its load term on at
    // the shipped epsilon (1.0), the given holder cap, three backends.
    void configure_replication(uint32_t max_holders, size_t backends = 3) {
        cfg_.load_aware_routing = true;
        cfg_.hash_strategy = RoutingConfig::HashStrategy::BOUNDED_LOAD;
        cfg_.bounded_load_epsilon = 1.0;
        cfg_.replication_max_holders = max_holders;
        recreate_router(cfg_);
        for (size_t i = 1; i <= backends; ++i) {
            std::string ip = "10.0.0." + std::to_string(i);
            RouterService::register_backend_for_testing(static_cast<BackendId>(i),
                                                        make_addr(ip.c_str(), 8080));
        }
    }

    // A backend's fresh native stream showing `tokens`' routing prefix stored.
    static void mark_verified_holder(const std::vector<int32_t>& tokens, BackendId id) {
        RouterService::set_native_fresh_for_testing(id);
        RouterService::update_prefix_hash_index_for_testing(
            hash_prefix(tokens.data(), tokens.size(), 1), id);
    }
};

// =============================================================================
// 1. Route Learning from Proxied Requests
// =============================================================================

TEST_F(RouterServiceTest, LearnedRouteIsFoundByLookup) {
    register_two_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->lookup(tokens);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value(), 1);
}

TEST_F(RouterServiceTest, LearnedRouteReturnsViaRouteRequest) {
    register_two_backends();
    std::vector<int32_t> tokens = {100, 200, 300, 400};

    RouterService::insert_route_for_testing(tokens, 2);

    auto result = router_->route_request(tokens);
    EXPECT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
    EXPECT_EQ(result.routing_mode, "prefix");
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, HashFallbackReportsCacheMiss) {
    register_two_backends();
    // No ART route inserted → route_request must use hash fallback
    std::vector<int32_t> tokens = {100, 200, 300, 400};

    auto result = router_->route_request(tokens);
    EXPECT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.routing_mode, "prefix");
    EXPECT_FALSE(result.cache_hit);  // hash fallback, not ART hit
}

// =============================================================================
// Fail-Open Routing (finding I-6): shard-local flag forces random routing
// =============================================================================
// route_request() reads the fail-open posture from shard-local state
// (g_shard_state->fail_open_active), mirrored onto every shard by
// broadcast_fail_open() on quorum transitions. Verify the flag flips routing to
// availability-first random selection and back, with no gossip instance involved.

TEST_F(RouterServiceTest, FailOpenFlagForcesRandomRoutingOverArtHit) {
    register_two_backends();
    std::vector<int32_t> tokens = {100, 200, 300, 400};

    // A route that WOULD produce an ART hit under normal prefix routing.
    RouterService::insert_route_for_testing(tokens, 2);

    // Baseline: normal prefix routing returns the learned backend as a cache hit.
    auto normal = router_->route_request(tokens);
    ASSERT_TRUE(normal.backend_id.has_value());
    EXPECT_EQ(normal.routing_mode, "prefix");
    EXPECT_TRUE(normal.cache_hit);

    // Engage fail-open: routing must bypass the ART and pick a random backend.
    RouterService::set_fail_open_for_testing(true);
    auto failed_open = router_->route_request(tokens);
    ASSERT_TRUE(failed_open.backend_id.has_value());
    EXPECT_EQ(failed_open.routing_mode, "random");
    EXPECT_FALSE(failed_open.cache_hit);

    // Disengage: normal prefix routing resumes and the ART hit returns.
    RouterService::set_fail_open_for_testing(false);
    auto recovered = router_->route_request(tokens);
    ASSERT_TRUE(recovered.backend_id.has_value());
    EXPECT_EQ(recovered.routing_mode, "prefix");
    EXPECT_TRUE(recovered.cache_hit);
}

TEST_F(RouterServiceTest, LookupMissReturnsNullopt) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 1);

    auto result = router_->lookup({9, 8, 7});
    EXPECT_FALSE(result.has_value());
}

TEST_F(RouterServiceTest, MultipleRoutesAreDistinct) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 1);
    RouterService::insert_route_for_testing({4, 5, 6}, 2);

    EXPECT_EQ(router_->lookup({1, 2, 3}).value(), 1);
    EXPECT_EQ(router_->lookup({4, 5, 6}).value(), 2);
}

TEST_F(RouterServiceTest, RouteCountTracking) {
    register_two_backends();
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 0u);

    RouterService::insert_route_for_testing({1, 2, 3}, 1);
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 1u);

    RouterService::insert_route_for_testing({4, 5, 6}, 2);
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 2u);
}

TEST_F(RouterServiceTest, RouteOverwritesSamePrefix) {
    register_two_backends();
    std::vector<int32_t> tokens = {10, 20, 30};

    RouterService::insert_route_for_testing(tokens, 1);
    EXPECT_EQ(router_->lookup(tokens).value(), 1);

    RouterService::insert_route_for_testing(tokens, 2);
    EXPECT_EQ(router_->lookup(tokens).value(), 2);
}

// =============================================================================
// 1b. Cache-Residency-Aware Routing
// =============================================================================
// An ART prefix hit is downgraded to load-based selection when the owning
// backend's reported cache residency falls below cache_residency_threshold
// (default 0.2): the backend likely evicted the prefix, so the "hit" is stale.

TEST_F(RouterServiceTest, HighResidencyHonorsArtHit) {
    register_two_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40};
    RouterService::insert_route_for_testing(tokens, 1);
    // Backend 1 reports plenty of residency — route should be honored.
    RouterService::set_residency_for_testing(1, 0.9);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, LowResidencyDowngradesAndSkipsColdBackend) {
    register_two_backends();
    std::vector<int32_t> tokens = {11, 22, 33, 44};
    RouterService::insert_route_for_testing(tokens, 1);
    // Backend 1's cache is nearly full → residency below the 0.2 default.
    RouterService::set_residency_for_testing(1, 0.05);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    // Must be treated as a miss and routed to the OTHER backend (cold one skipped).
    EXPECT_FALSE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), 2);
}

TEST_F(RouterServiceTest, LowResidencySkipsColdBackendWithThreeBackends) {
    register_three_backends();
    std::vector<int32_t> tokens = {12, 23, 34, 45};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.01);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
    // The cache-cold backend (1) must be excluded from the fallback candidates.
    EXPECT_NE(result.backend_id.value(), 1);
}

TEST_F(RouterServiceTest, NoResidencyDataHonorsArtHit) {
    register_two_backends();
    std::vector<int32_t> tokens = {13, 24, 35, 46};
    RouterService::insert_route_for_testing(tokens, 1);
    // No residency reported for backend 1 → no signal → honor the route.

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, ResidencyThresholdZeroDisablesDowngrade) {
    cfg_.cache_residency_threshold = 0.0;  // disabled
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {14, 25, 36, 47};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.0);  // as cold as possible

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    // Threshold 0.0 means "never downgrade" → ART hit is honored.
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, ResidencyCacheEvictsUnderChurnSoNewBackendsTracked) {
    // Drive the residency cache past capacity with many distinct (churned)
    // backend ids, then set residency for a live backend. Eviction must make
    // room so the live backend's value still takes effect — without it the
    // upsert-only cache would silently drop the new entry once full, and the
    // downgrade below would never fire.
    register_two_backends();
    for (int id = 1000; id < 1400; ++id) {  // 400 > MAX_ENTRIES (256)
        RouterService::set_residency_for_testing(id, 0.9);
    }

    std::vector<int32_t> tokens = {61, 62, 63, 64};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.01);  // cache-cold, set after full

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), 2);
}

TEST_F(RouterServiceTest, LowResidencySingleBackendKeepsRoute) {
    // Only one backend: there is nowhere to divert, so even a cache-cold ART
    // hit still routes to that backend (downgrade path requires an alternative).
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    std::vector<int32_t> tokens = {15, 26, 37, 48};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.0);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
}

// =============================================================================
// 1c. Hardware-Cost-Aware Cache-Miss Routing
// =============================================================================
// Operators price backends via cost_per_hour. Cache-MISS requests prefer the
// cheapest priced live backend — the prefix must be recomputed anyway, so the
// hash choice has no cache advantage. Cache HITS stay on the warm backend
// regardless of cost. Unpriced backends (cost_per_hour == 0, the default) are
// never preferred and never diverted from.

TEST_F(RouterServiceTest, CacheMissPrefersCheaperBackend) {
    register_two_backends();
    std::vector<int32_t> tokens = {71, 72, 73, 74};

    // Establish the deterministic hash choice with no costs set.
    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    EXPECT_FALSE(baseline.cache_hit);
    BackendId hash_choice = baseline.backend_id.value();
    BackendId other = (hash_choice == 1) ? 2 : 1;

    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "h100", 4.50);
    RouterService::set_backend_hardware_cost_for_testing(other, "a10g", 1.20);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), other);
    // The divert IS the miss-path selection, not a transient redirect:
    // original_selected must follow it so route learning pins the prefix to
    // the backend that actually computes it.
    EXPECT_EQ(result.original_selected, other);
}

TEST_F(RouterServiceTest, CacheMissKeepsHashChoiceWhenAlreadyCheapest) {
    register_two_backends();
    std::vector<int32_t> tokens = {75, 76, 77, 78};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();
    BackendId other = (hash_choice == 1) ? 2 : 1;

    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "a10g", 1.20);
    RouterService::set_backend_hardware_cost_for_testing(other, "h100", 4.50);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), hash_choice);
}

TEST_F(RouterServiceTest, CacheHitStaysOnWarmBackendRegardlessOfCost) {
    register_two_backends();
    std::vector<int32_t> tokens = {81, 82, 83, 84};
    // Backend 1 is the expensive tier; backend 2 is far cheaper.
    RouterService::set_backend_hardware_cost_for_testing(1, "h100", 4.50);
    RouterService::set_backend_hardware_cost_for_testing(2, "a10g", 1.20);
    // The prefix is warm on the EXPENSIVE backend.
    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    // Recompute cost dominates the hardware saving: the warm backend wins.
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), 1);
}

TEST_F(RouterServiceTest, UnpricedSelectedBackendIsNeverDiverted) {
    register_two_backends();
    std::vector<int32_t> tokens = {85, 86, 87, 88};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();
    BackendId other = (hash_choice == 1) ? 2 : 1;

    // Only the alternative is priced. The hash choice has unknown cost, so
    // there is nothing to compare — selection must be unchanged.
    RouterService::set_backend_hardware_cost_for_testing(other, "a10g", 1.20);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), hash_choice);
    EXPECT_EQ(result.original_selected, hash_choice);
}

TEST_F(RouterServiceTest, UnpricedAlternativeIsNeverPreferred) {
    register_two_backends();
    std::vector<int32_t> tokens = {91, 92, 93, 94};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();

    // Only the hash choice is priced; the alternative's cost is unknown and
    // must not be treated as "cheaper than 4.50".
    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "h100", 4.50);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), hash_choice);
}

TEST_F(RouterServiceTest, EqualCostKeepsHashChoice) {
    register_two_backends();
    std::vector<int32_t> tokens = {95, 96, 97, 98};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();

    // Same tier, same price: the deterministic hash spread must be preserved.
    RouterService::set_backend_hardware_cost_for_testing(1, "a10g", 2.00);
    RouterService::set_backend_hardware_cost_for_testing(2, "a10g", 2.00);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), hash_choice);
}

TEST_F(RouterServiceTest, CostDivertSkipsOverloadedCheapBackend) {
    register_three_backends();
    std::vector<int32_t> tokens = {101, 102, 103, 104};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();
    std::vector<BackendId> others;
    for (BackendId id : {1, 2, 3}) {
        if (id != hash_choice) others.push_back(id);
    }

    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "h100", 4.50);
    RouterService::set_backend_hardware_cost_for_testing(others[0], "a10g", 1.00);
    // others[1] stays unpriced — not an eligible divert target.

    // Overload the cheap backend past median * factor + floor (= 0*2 + 2):
    // five in-flight requests make it a load outlier the guard must skip.
    std::vector<BackendRequestGuard> guards;
    guards.reserve(5);
    for (int i = 0; i < 5; ++i) {
        guards.emplace_back(others[0]);
    }

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), hash_choice);

    // Once the in-flight requests drain, the cheap backend is eligible again.
    guards.clear();
    auto after_drain = router_->route_request(tokens);
    ASSERT_TRUE(after_drain.backend_id.has_value());
    EXPECT_EQ(after_drain.backend_id.value(), others[0]);
}

TEST_F(RouterServiceTest, CostDivertFallsBackToNextCheapestUnderLoad) {
    register_three_backends();
    std::vector<int32_t> tokens = {105, 106, 107, 108};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();
    std::vector<BackendId> others;
    for (BackendId id : {1, 2, 3}) {
        if (id != hash_choice) others.push_back(id);
    }

    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "h100", 4.50);
    RouterService::set_backend_hardware_cost_for_testing(others[0], "a10g", 1.00);
    RouterService::set_backend_hardware_cost_for_testing(others[1], "l4", 2.00);

    // Cheapest is overloaded; the mid-priced idle backend must win instead.
    std::vector<BackendRequestGuard> guards;
    guards.reserve(5);
    for (int i = 0; i < 5; ++i) {
        guards.emplace_back(others[0]);
    }

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), others[1]);
}

TEST_F(RouterServiceTest, EqualCostDivertTieBreaksTowardLowerLoad) {
    register_three_backends();
    std::vector<int32_t> tokens = {111, 112, 113, 114};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();
    std::vector<BackendId> others;
    for (BackendId id : {1, 2, 3}) {
        if (id != hash_choice) others.push_back(id);
    }

    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "h100", 4.50);
    RouterService::set_backend_hardware_cost_for_testing(others[0], "a10g", 1.00);
    RouterService::set_backend_hardware_cost_for_testing(others[1], "a10g", 1.00);

    // One in-flight request on others[0] (still under the overload threshold
    // of 2): the equally-priced idle backend must win the tie.
    BackendRequestGuard guard(others[0]);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), others[1]);
}

TEST_F(RouterServiceTest, CostDivertNeverTargetsDrainingBackend) {
    register_two_backends();
    std::vector<int32_t> tokens = {115, 116, 117, 118};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();
    BackendId other = (hash_choice == 1) ? 2 : 1;

    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "h100", 4.50);
    RouterService::set_backend_hardware_cost_for_testing(other, "a10g", 0.50);
    RouterService::set_backend_draining_for_testing(other);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    // The cheap backend is draining (not live) — no divert target exists.
    EXPECT_EQ(result.backend_id.value(), hash_choice);
}

TEST_F(RouterServiceTest, ResidencyDowngradedMissPrefersCheapestEligible) {
    register_three_backends();
    std::vector<int32_t> tokens = {121, 122, 123, 124};
    RouterService::insert_route_for_testing(tokens, 1);
    // Backend 1 is the CHEAPEST but cache-cold: the residency downgrade
    // excludes it from the fallback candidates, so the cost preference must
    // pick the cheapest of the REMAINING backends, never the excluded one.
    RouterService::set_residency_for_testing(1, 0.01);
    RouterService::set_backend_hardware_cost_for_testing(1, "a10g", 0.50);
    RouterService::set_backend_hardware_cost_for_testing(2, "h100", 3.00);
    RouterService::set_backend_hardware_cost_for_testing(3, "l4", 1.00);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), 3);
}

// =============================================================================
// 1d. Unified Weighted Scoring (default-weight parity + tunability)
// =============================================================================
// The post-anchor decision is one weighted ranking (route_scorer.hpp). At the
// neutral default weights it must reproduce the former per-strategy override
// rules exactly; the new RoutingConfig::scoring weights then shift behavior
// continuously. These cases pin both through the public routing API.

TEST_F(RouterServiceTest, JumpLoadDivertGoesToLeastLoadedAtDefaults) {
    cfg_.load_aware_routing = true;  // fixture default is off
    recreate_router(cfg_);
    register_three_backends();
    std::vector<int32_t> tokens = {131, 132, 133, 134};
    RouterService::insert_route_for_testing(tokens, 1);

    // Loads [7, 1, 0]: median 1 -> threshold 1*2 + 2 = 4; 7 > 4 diverts to
    // the least-loaded backend. The hit flag survives (the route WAS warm;
    // the divert is transient) and placement stays on the warm backend.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 7; ++i) guards.emplace_back(1);
    guards.emplace_back(2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.original_selected, 1);
    // No GPU metrics in shard state: the gpu-presence heuristic keeps the
    // load-redirect flag clear even though the divert happened.
    EXPECT_FALSE(result.was_load_redirect);
}

TEST_F(RouterServiceTest, JumpLoadKeepsAnchorWithinThresholdAtDefaults) {
    cfg_.load_aware_routing = true;
    recreate_router(cfg_);
    register_three_backends();
    std::vector<int32_t> tokens = {135, 136, 137, 138};
    RouterService::insert_route_for_testing(tokens, 1);

    // Loads [3, 1, 0]: median 1 -> threshold 4; 3 <= 4 keeps the warm route.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 3; ++i) guards.emplace_back(1);
    guards.emplace_back(2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, P2cArtOverrideKeepsAtBiasBoundaryDivertsAbove) {
    cfg_.load_aware_routing = true;
    cfg_.hash_strategy = RoutingConfig::HashStrategy::P2C;
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {141, 142, 143, 144};
    RouterService::insert_route_for_testing(tokens, 1);

    // Allowance = least(0) + bias(2). Load exactly AT the boundary keeps the
    // anchor (the former trigger was strict: least + bias < load).
    std::vector<BackendRequestGuard> guards;
    guards.emplace_back(1);
    guards.emplace_back(1);
    auto at_boundary = router_->route_request(tokens);
    ASSERT_TRUE(at_boundary.backend_id.has_value());
    EXPECT_EQ(at_boundary.backend_id.value(), 1);

    // One more in-flight request crosses the bias: divert to the idle backend.
    guards.emplace_back(1);
    auto above = router_->route_request(tokens);
    ASSERT_TRUE(above.backend_id.has_value());
    EXPECT_EQ(above.backend_id.value(), 2);
    EXPECT_TRUE(above.cache_hit);
    EXPECT_EQ(above.original_selected, 1);
}

TEST_F(RouterServiceTest, PrefixWeightKeepsWarmRouteUnderLoad) {
    cfg_.load_aware_routing = true;
    cfg_.hash_strategy = RoutingConfig::HashStrategy::P2C;
    cfg_.scoring.prefix_weight = 4.0;  // absorb up to 4 load units over allowance
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {145, 146, 147, 148};
    RouterService::insert_route_for_testing(tokens, 1);

    // Hinge = 3 - (0 + 2) = 1 load unit over allowance: the neutral default
    // diverts (previous test), but prefix_weight 4.0 buys the headroom.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 3; ++i) guards.emplace_back(1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, ResidencyWeightModulatesAffinityContinuously) {
    cfg_.load_aware_routing = true;
    cfg_.hash_strategy = RoutingConfig::HashStrategy::P2C;
    cfg_.cache_residency_threshold = 0.0;  // disable the hard gate
    cfg_.scoring.prefix_weight = 2.0;
    cfg_.scoring.residency_weight = 1.0;
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {151, 152, 153, 154};
    RouterService::insert_route_for_testing(tokens, 1);

    // Hinge = 3 - 2 = 1. High residency keeps most of the 2.0 bonus:
    // 2.0 * (1 - 1.0*(1-0.9)) = 1.8 > 1 -> keep.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 3; ++i) guards.emplace_back(1);
    RouterService::set_residency_for_testing(1, 0.9);
    auto warm = router_->route_request(tokens);
    ASSERT_TRUE(warm.backend_id.has_value());
    EXPECT_EQ(warm.backend_id.value(), 1);

    // Low residency melts the bonus: 2.0 * (1 - 0.9) = 0.2 < 1 -> divert.
    RouterService::set_residency_for_testing(1, 0.1);
    auto cooled = router_->route_request(tokens);
    ASSERT_TRUE(cooled.backend_id.has_value());
    EXPECT_EQ(cooled.backend_id.value(), 2);
}

TEST_F(RouterServiceTest, BoundedLoadArtOverCapDivertsOffWarmBackend) {
    cfg_.load_aware_routing = true;
    cfg_.hash_strategy = RoutingConfig::HashStrategy::BOUNDED_LOAD;
    cfg_.bounded_load_epsilon = 0.25;  // the cap arithmetic below assumes 1.25x (default is 1.0 since 2026-10-05)
    recreate_router(cfg_);
    register_three_backends();
    std::vector<int32_t> tokens = {155, 156, 157, 158};
    RouterService::insert_route_for_testing(tokens, 1);

    // Loads [5, 0, 0]: cap = max(1, ceil(5/3 * 1.25)) = 3; 5 >= 3 forfeits
    // the warm route. The spillover target is probe-order-deterministic, so
    // only assert it left the over-cap backend.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 5; ++i) guards.emplace_back(1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_NE(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.original_selected, 1);
}

TEST_F(RouterServiceTest, LoadAwareDisabledNeverDivertsRegardlessOfStrategy) {
    // The fixture default (load_aware_routing=false) must hold under the
    // scorer for every strategy: the warm route wins no matter the load skew.
    for (auto strategy : {RoutingConfig::HashStrategy::JUMP,
                          RoutingConfig::HashStrategy::P2C,
                          RoutingConfig::HashStrategy::BOUNDED_LOAD}) {
        cfg_.load_aware_routing = false;
        cfg_.hash_strategy = strategy;
        recreate_router(cfg_);
        register_two_backends();
        std::vector<int32_t> tokens = {161, 162, 163, 164};
        RouterService::insert_route_for_testing(tokens, 1);

        std::vector<BackendRequestGuard> guards;
        for (int i = 0; i < 50; ++i) guards.emplace_back(1);

        auto result = router_->route_request(tokens);
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 1)
            << "strategy=" << static_cast<int>(strategy);
    }
}

// =============================================================================
// 1e. Pool-Role Routing (disaggregated prefill/decode awareness)
// =============================================================================
// DECODE pools are affinity-only routing targets: never a fresh-miss target,
// never a divert target, reachable only through a learned/ART route. The
// availability valve waives the filter when only decode pools are live.
// An unlabeled fleet (all UNIFIED) must route identically to before.

TEST_F(RouterServiceTest, MissNeverLandsOnDecodePool) {
    // Two unified + one decode. Many distinct prefixes: every miss must
    // avoid the decode pool regardless of where the hash points.
    register_two_backends();
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    for (int32_t seed = 0; seed < 40; ++seed) {
        std::vector<int32_t> tokens = {200 + seed, 300 + seed, 400 + seed, 500 + seed};
        auto result = router_->route_request(tokens);
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_NE(result.backend_id.value(), 3) << "seed=" << seed;
        EXPECT_FALSE(result.cache_hit);
    }
}

TEST_F(RouterServiceTest, ArtHitOnDecodePoolIsHonored) {
    // A learned route to a decode pool IS the affinity the role exists for.
    register_two_backends();
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);
    std::vector<int32_t> tokens = {601, 602, 603, 604};
    RouterService::insert_route_for_testing(tokens, 3);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, OnlyDecodePoolsLiveValveStillRoutes) {
    // Topology gap: every live backend is decode-role. The valve must route
    // anyway (availability outranks topology) and count the event.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    std::vector<int32_t> tokens = {611, 612, 613, 614};
    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
}

TEST_F(RouterServiceTest, LoadDivertOffDecodeAnchorTargetsEligibleOnly) {
    // Warm route on an overloaded decode pool: load protection still outranks
    // affinity, but the divert target must be a prefill backend, never the
    // idle decode pool — which would win the least-loaded tie-break if it
    // were (illegally) in the dispatch set.
    cfg_.load_aware_routing = true;
    recreate_router(cfg_);  // JUMP strategy from fixture
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::PREFILL);
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::PREFILL);
    RouterService::register_backend_for_testing(4, make_addr("10.0.0.4", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);
    std::vector<int32_t> tokens = {621, 622, 623, 624};
    RouterService::insert_route_for_testing(tokens, 1);

    // Eligible dispatch set {anchor=1, prefill=2, prefill=3} with loads
    // [7, 1, 1]: median 1 -> threshold 4 -> anchor diverts. The idle decode
    // pool 4 (load 0) would be the least-loaded winner if included; with it
    // excluded, the prefill tie breaks toward the lower id.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 7; ++i) guards.emplace_back(1);
    guards.emplace_back(2);
    guards.emplace_back(3);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.original_selected, 1);
}

TEST_F(RouterServiceTest, PriceTermNeverTargetsDecodePool) {
    // Cache miss with a cheap PRICED decode pool: the hardware-price
    // placement must ignore it (decode is not a legal fresh-miss target).
    register_two_backends();  // ids 1, 2 unified
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);
    std::vector<int32_t> tokens = {631, 632, 633, 634};

    auto baseline = router_->route_request(tokens);
    ASSERT_TRUE(baseline.backend_id.has_value());
    BackendId hash_choice = baseline.backend_id.value();
    ASSERT_NE(hash_choice, 3);

    // The decode pool is by far the cheapest; the unified alternative is
    // priced higher than the anchor, so the only strictly-cheaper candidate
    // is the (ineligible) decode pool -> selection must not move.
    RouterService::set_backend_hardware_cost_for_testing(hash_choice, "h100", 4.50);
    RouterService::set_backend_hardware_cost_for_testing(3, "a10g", 0.10);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), hash_choice);
    EXPECT_EQ(result.original_selected, hash_choice);
}

TEST_F(RouterServiceTest, RandomModeExcludesDecodePools) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::RANDOM;
    recreate_router(cfg_);
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::UNIFIED);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    for (int i = 0; i < 50; ++i) {
        auto result = router_->route_request({1, 2, 3});
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 1) << "draw " << i;
    }
}

TEST_F(RouterServiceTest, RandomModeAllDecodeValveStillRoutes) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::RANDOM;
    recreate_router(cfg_);
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    auto result = router_->route_request({1, 2, 3});
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
}

TEST_F(RouterServiceTest, HashModeExcludesDecodePools) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::HASH;
    recreate_router(cfg_);
    register_two_backends();  // unified
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    for (int32_t seed = 0; seed < 40; ++seed) {
        std::vector<int32_t> tokens = {700 + seed, 800 + seed, 900 + seed};
        auto result = router_->route_request(tokens);
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_NE(result.backend_id.value(), 3) << "seed=" << seed;
    }
}

// ---------------------------------------------------------------------------
// LEAST_LOADED routing mode: the strongest no-affinity baseline arm. Lowest
// capacity-adjusted composite load (in-flight count here: no GPU score cached,
// headroom weight 0), ties uniformly at random, never consults the ART.
// ---------------------------------------------------------------------------

TEST_F(RouterServiceTest, LeastLoadedModePicksLowestInFlight) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    recreate_router(cfg_);
    register_two_backends();  // ids 1, 2
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));

    BackendRequestGuard g1(1), g2(1), g3(1);  // backend 1: 3 in flight
    BackendRequestGuard g4(2);                // backend 2: 1 in flight
                                              // backend 3: idle

    for (int i = 0; i < 20; ++i) {
        auto result = router_->route_request({1, 2, 3});
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 3) << "draw " << i;
        EXPECT_EQ(result.original_selected, 3);
        EXPECT_EQ(result.routing_mode, "least_loaded");
        EXPECT_FALSE(result.cache_hit);
        EXPECT_EQ(result.matched_prefix_depth, 0u);
        EXPECT_DOUBLE_EQ(result.backend_load_at_decision, 0.0);
    }
}

TEST_F(RouterServiceTest, LeastLoadedModeTieBreaksAcrossIdleBackends) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    recreate_router(cfg_);
    register_two_backends();
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));

    // An idle fleet must not herd onto one id: ties are broken at random.
    std::map<BackendId, int> seen;
    for (int i = 0; i < 300; ++i) {
        auto result = router_->route_request({1, 2, 3});
        ASSERT_TRUE(result.backend_id.has_value());
        seen[result.backend_id.value()]++;
    }
    EXPECT_EQ(seen.size(), 3u);
    for (const auto& [id, n] : seen) {
        EXPECT_GT(n, 0) << "backend " << id << " never chosen";
    }
}

TEST_F(RouterServiceTest, LeastLoadedModeIgnoresLearnedRoutes) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    recreate_router(cfg_);
    register_two_backends();

    // A learned route points this prefix at backend 1; backend 1 is also the
    // busier one. PREFIX mode would honour the route; LEAST_LOADED must not.
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};
    RouterService::insert_route_for_testing(tokens, 1);
    BackendRequestGuard g1(1), g2(1);

    for (int i = 0; i < 10; ++i) {
        auto result = router_->route_request(tokens);
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 2) << "draw " << i;
        EXPECT_FALSE(result.cache_hit);
    }
}

TEST_F(RouterServiceTest, LeastLoadedModeExcludesDecodePools) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    recreate_router(cfg_);
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::UNIFIED);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    // The decode pool is idle and the unified backend is busy: still unified.
    BackendRequestGuard g1(1), g2(1);
    for (int i = 0; i < 20; ++i) {
        auto result = router_->route_request({1, 2, 3});
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 1) << "draw " << i;
    }
}

TEST_F(RouterServiceTest, LeastLoadedModeAllDecodeValveStillRoutes) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    recreate_router(cfg_);
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    auto result = router_->route_request({1, 2, 3});
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
}

TEST_F(RouterServiceTest, LeastLoadedModeStaysInHighestPriorityGroup) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    recreate_router(cfg_);
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080), 100, 0);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080), 100, 1);

    // Priority groups come before load, as in RANDOM mode: the busy priority-0
    // backend still wins over the idle priority-1 one.
    BackendRequestGuard g1(1), g2(1);
    for (int i = 0; i < 20; ++i) {
        auto result = router_->route_request({1, 2, 3});
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 1) << "draw " << i;
    }
}

TEST_F(RouterServiceTest, LeastLoadedModeNoBackendsIsAnError) {
    cfg_.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    recreate_router(cfg_);

    auto result = router_->route_request({1, 2, 3});
    EXPECT_FALSE(result.backend_id.has_value());
    EXPECT_EQ(result.routing_mode, "least_loaded");
    EXPECT_FALSE(result.error_message.empty());
}

TEST_F(RouterServiceTest, ResidencyColdAndDecodeExclusionsCompose) {
    // The warm backend is cache-cold (residency downgrade) AND a decode pool
    // exists: the miss fallback must land on the remaining unified backend.
    register_two_backends();  // ids 1, 2 unified
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);
    std::vector<int32_t> tokens = {641, 642, 643, 644};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.01);  // below 0.2 default

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), 2);
}

TEST_F(RouterServiceTest, PrefillRoleIsMissEligible) {
    // PREFILL is a first-class miss target, indistinguishable from UNIFIED
    // on the placement path.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::PREFILL);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::DECODE);

    std::vector<int32_t> tokens = {651, 652, 653, 654};
    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
}

TEST_F(RouterServiceTest, PoolRoleRoundTripsThroughBackendState) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0,
                                                 BackendType::VLLM, PoolRole::PREFILL);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 2u);
    for (const auto& s : states) {
        if (s.id == 1) {
            EXPECT_EQ(s.pool_role, PoolRole::PREFILL);
        } else {
            EXPECT_EQ(s.pool_role, PoolRole::UNIFIED);
        }
    }
}

TEST_F(RouterServiceTest, PoolRoleToStringRoundTrip) {
    for (auto r : {PoolRole::UNIFIED, PoolRole::PREFILL, PoolRole::DECODE}) {
        auto s = pool_role_to_string(r);
        auto parsed = parse_pool_role(s);
        ASSERT_TRUE(parsed.has_value()) << s;
        EXPECT_EQ(*parsed, r);
    }
    EXPECT_FALSE(parse_pool_role("Prefill").has_value());  // case-sensitive
    EXPECT_FALSE(parse_pool_role("").has_value());
}

// =============================================================================
// 1f. Native KV-Event Verified Residency
// =============================================================================
// When a backend's native KV stream is fresh, an ART hit is checked EXACTLY
// against prefix_hash_index: present = verified resident (overrides the
// probabilistic gossip gate); absent = verified cold, which does NOT downgrade
// to miss placement (measured 2026-10-10/11: that re-placed and re-learned the
// prefix on every evicted block, a migration storm) — the request goes to
// another verified holder of the hash as a hit if one is live, else stays on
// the home to re-prefill. Without freshness, the probabilistic path is unchanged.
// Trust is asymmetric: a fresh stream makes PRESENCE a verified hit, but ABSENCE
// is a verified eviction only while the stream is also complete since a
// known-empty cache (COMPLETE / CLEAR, no RESET since). set_native_fresh_for_testing
// defaults to complete; `false` models a stream after a reset or trimmed backfill.
// A redirect target must have a fresh stream of its own.
// Fixture note: block_alignment=1 and prefix_token_length=128, so the
// request's routing hash is hash_prefix(tokens, tokens.size(), 1).

TEST_F(RouterServiceTest, NativeVerifiedResidentOverridesProbabilisticGate) {
    register_two_backends();
    std::vector<int32_t> tokens = {701, 702, 703, 704};
    RouterService::insert_route_for_testing(tokens, 1);
    // Gossip says nearly-evicted (would downgrade under the 0.2 default)...
    RouterService::set_residency_for_testing(1, 0.01);
    // ...but the native stream verifies the prefix IS resident.
    RouterService::set_native_fresh_for_testing(1);
    RouterService::update_prefix_hash_index_for_testing(
        hash_prefix(tokens.data(), tokens.size(), 1), 1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, NativeVerifiedColdWithoutHolderStaysHome) {
    register_two_backends();
    std::vector<int32_t> tokens = {711, 712, 713, 714};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.01);  // gossip would downgrade
    // Fresh stream, no entry at this prefix on any backend: verified cold on
    // the home and nobody else holds it. The home keeps the request and
    // re-prefills; no re-placement, no downgrade counted.
    RouterService::set_native_fresh_for_testing(1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.verified_cold_honored, 1u);
    EXPECT_EQ(stats.verified_downgrades, 0u);
    EXPECT_EQ(stats.holder_redirects, 0u);
}

TEST_F(RouterServiceTest, NativeVerifiedColdRedirectsToVerifiedHolder) {
    register_two_backends();
    std::vector<int32_t> tokens = {715, 716, 717, 718};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);
    RouterService::set_native_fresh_for_testing(1);
    RouterService::set_native_fresh_for_testing(2);
    // The stream says backend 2 holds this prefix and the home (1) does not:
    // the request is a verified hit on 2, and 2 becomes the learned home.
    RouterService::update_prefix_hash_index_for_testing(
        hash_prefix(tokens.data(), tokens.size(), 1), 2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.original_selected, 2);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.holder_redirects, 1u);
    EXPECT_EQ(stats.verified_cold_honored, 0u);
    EXPECT_EQ(stats.verified_downgrades, 0u);
    EXPECT_EQ(stats.verified_hits, 0u);
}

TEST_F(RouterServiceTest, NativeVerifiedColdRedirectsToLeastLoadedHolder) {
    // Two fresh holders of an evicted home's prefix: the lighter takes the
    // hit and becomes the learned home; equal loads go to the lower id.
    register_three_backends();
    std::vector<int32_t> tokens = {721, 722, 723, 724};
    const uint64_t hash = hash_prefix(tokens.data(), tokens.size(), 1);
    RouterService::insert_route_for_testing(tokens, 1);
    for (BackendId id : {1, 2, 3}) RouterService::set_native_fresh_for_testing(id);
    RouterService::update_prefix_hash_index_for_testing(hash, 2);
    RouterService::update_prefix_hash_index_for_testing(hash, 3);

    {
        BackendRequestGuard g2a(2), g2b(2), g3(3);  // loads: 2 -> 2, 3 -> 1
        auto result = router_->route_request(tokens);
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 3);
        EXPECT_EQ(result.original_selected, 3);
        EXPECT_TRUE(result.cache_hit);
    }
    {
        BackendRequestGuard g2(2), g3(3);  // equal loads
        auto result = router_->route_request(tokens);
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), 2);
        EXPECT_EQ(result.original_selected, 2);
    }
    // Honored, redirected and verified-hit stay pairwise disjoint (I-8).
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.holder_redirects, 2u);
    EXPECT_EQ(stats.verified_cold_honored, 0u);
    EXPECT_EQ(stats.verified_hits, 0u);
    EXPECT_EQ(stats.verified_downgrades, 0u);
}

TEST_F(RouterServiceTest, NativeHolderWithoutFreshStreamIsNotARedirectTarget) {
    register_two_backends();
    std::vector<int32_t> tokens = {781, 782, 783, 784};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);
    RouterService::set_native_fresh_for_testing(1);
    // Backend 2 appears in the index for this prefix but has no fresh stream of
    // its own, so the entry may be a learned-route claim rather than a stored
    // block. It must not be treated as a verified holder: the home keeps the
    // request and re-prefills.
    RouterService::update_prefix_hash_index_for_testing(
        hash_prefix(tokens.data(), tokens.size(), 1), 2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.holder_redirects, 0u);
    EXPECT_EQ(stats.verified_cold_honored, 1u);
}

TEST_F(RouterServiceTest, NativePresenceTrustedOnIncompleteStream) {
    register_two_backends();
    std::vector<int32_t> tokens = {785, 786, 787, 788};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.01);  // gossip would downgrade
    // Fresh but NOT complete: a stored-block entry is still exact evidence.
    RouterService::set_native_fresh_for_testing(1, /*complete=*/false);
    RouterService::update_prefix_hash_index_for_testing(
        hash_prefix(tokens.data(), tokens.size(), 1), 1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.verified_hits, 1u);
    EXPECT_EQ(stats.absence_untrusted, 0u);
}

TEST_F(RouterServiceTest, NativeAbsenceOnIncompleteStreamDefersToGossip) {
    register_two_backends();
    std::vector<int32_t> tokens = {791, 792, 793, 794};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);  // gossip: resident
    // Fresh, incomplete home; a fresh holder 2 is in the index. Absence on the
    // home is "unknown", so there is no verified-cold verdict and no redirect:
    // the probabilistic gate keeps the route, exactly as with the stream off.
    RouterService::set_native_fresh_for_testing(1, /*complete=*/false);
    RouterService::set_native_fresh_for_testing(2);
    RouterService::update_prefix_hash_index_for_testing(
        hash_prefix(tokens.data(), tokens.size(), 1), 2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.absence_untrusted, 1u);
    EXPECT_EQ(stats.holder_redirects, 0u);
    EXPECT_EQ(stats.verified_cold_honored, 0u);
    EXPECT_EQ(stats.verified_hits, 0u);
}

TEST_F(RouterServiceTest, NativeAbsenceOnIncompleteStreamDowngradesLikeStreamOff) {
    register_two_backends();
    std::vector<int32_t> tokens = {795, 796, 797, 798};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.05);  // gossip: cold
    RouterService::set_native_fresh_for_testing(1, /*complete=*/false);

    // Same outcome as LowResidencyDowngradesAndSkipsColdBackend: the gossip
    // gate, not the incomplete index, decides.
    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), 2);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.absence_untrusted, 1u);
    EXPECT_EQ(stats.verified_cold_honored, 0u);
}

TEST_F(RouterServiceTest, NativeResetRevokesAbsenceTrustUntilComplete) {
    register_two_backends();
    std::vector<int32_t> tokens = {801, 802, 803, 804};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);
    RouterService::set_native_fresh_for_testing(1);  // fresh and complete

    // A stream fault: the ledger and index entries are wiped, trust dropped.
    RouterService::native_purge_backend_local_for_testing(1, /*clear_routes=*/false,
                                                          /*drop_trust=*/true);
    // The next heartbeat makes the stream fresh again, but must not restore
    // absence trust: the purged index no longer lists what the cache holds.
    NativeKvOp alive{NativeKvOp::Kind::ALIVE, 1, 0, 1000};
    RouterService::apply_native_kv_ops_local(&alive, 1);

    auto after_reset = router_->route_request(tokens);
    ASSERT_TRUE(after_reset.backend_id.has_value());
    EXPECT_EQ(after_reset.backend_id.value(), 1);
    EXPECT_TRUE(after_reset.cache_hit);
    auto s1 = RouterService::get_native_kv_stats();
    EXPECT_EQ(s1.resets, 1u);
    EXPECT_EQ(s1.absence_untrusted, 1u);
    EXPECT_EQ(s1.verified_cold_honored, 0u);

    // COMPLETE (a live frame at publisher sequence 0: the engine restarted
    // empty) restores it: absence is now a verified eviction again.
    NativeKvOp complete{NativeKvOp::Kind::COMPLETE, 1, 0, 2000};
    RouterService::apply_native_kv_ops_local(&complete, 1);
    auto after_complete = router_->route_request(tokens);
    ASSERT_TRUE(after_complete.backend_id.has_value());
    EXPECT_EQ(after_complete.backend_id.value(), 1);
    auto s2 = RouterService::get_native_kv_stats();
    EXPECT_EQ(s2.completes, 1u);
    EXPECT_EQ(s2.absence_untrusted, 1u);
    EXPECT_EQ(s2.verified_cold_honored, 1u);
}

TEST_F(RouterServiceTest, NativeClearGrantsAbsenceTrust) {
    register_two_backends();
    std::vector<int32_t> tokens = {805, 806, 807, 808};
    RouterService::set_residency_for_testing(1, 0.9);
    // Fresh but incomplete (e.g. a connect-backfill trimmed by the publisher's
    // buffer), then AllBlocksCleared: the cache is known empty, so every later
    // store is reported and absence becomes trustworthy.
    RouterService::set_native_fresh_for_testing(1, /*complete=*/false);
    RouterService::native_purge_backend_local_for_testing(1, /*clear_routes=*/true,
                                                          /*drop_trust=*/false);
    // CLEAR removed the backend's routes; learn one afterwards.
    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.clears, 1u);
    EXPECT_EQ(stats.absence_untrusted, 0u);
    EXPECT_EQ(stats.verified_cold_honored, 1u);
}

TEST_F(RouterServiceTest, NoNativeFreshnessFallsBackToProbabilistic) {
    register_two_backends();
    std::vector<int32_t> tokens = {721, 722, 723, 724};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);
    // No native freshness: index absence means nothing; gossip keeps the route.

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, NativeVerifiedEvictedSingleBackendKeepsRoute) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    std::vector<int32_t> tokens = {731, 732, 733, 734};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_native_fresh_for_testing(1);

    // Verified evicted but nowhere to divert: route anyway.
    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
}

// ----- Invariant R9/R11 (I-8): hits, downgrades, cold-honored are disjoint -----

TEST_F(RouterServiceTest, NativeVerifiedColdSingleBackendCountsHonoredNotDowngrade) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    std::vector<int32_t> tokens = {761, 762, 763, 764};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_native_fresh_for_testing(1);
    // Request hash absent from the fresh index: verified cold, but the only
    // live backend serves it — one decision, counted once as an honored cold
    // hit (cache_hit stays true), never also as a downgrade.

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);

    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.verified_cold_honored, 1u);
    EXPECT_EQ(stats.verified_downgrades, 0u);
}

TEST_F(RouterServiceTest, NativeVerifiedColdTwoBackendsNoHolderCountsHonoredOnce) {
    register_two_backends();
    std::vector<int32_t> tokens = {771, 772, 773, 774};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_native_fresh_for_testing(1);

    // An alternative backend exists but the stream does not show it holding
    // the prefix: no re-placement. One decision, counted once as honored.
    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);

    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.verified_downgrades, 0u);
    EXPECT_EQ(stats.verified_cold_honored, 1u);
}

TEST_F(RouterServiceTest, FreshnessTtlZeroDisablesVerifiedPath) {
    cfg_.kv_residency_freshness_ttl = std::chrono::seconds(0);
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {741, 742, 743, 744};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_native_fresh_for_testing(1);
    // TTL 0 (the loader's value whenever kv_events is disabled): the verified
    // path must never trigger, so the absent index entry is NOT an eviction.

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);
}

TEST_F(RouterServiceTest, NativeVerifiedPathSkippedBeyondIndexedDepth) {
    // The ledger indexes chains only to max_indexed_token_depth tokens. A hit
    // routed deeper than that (fixture: alignment 1, so 4 tokens = depth 4 >
    // depth cap 2) can never be in prefix_hash_index; its absence is "unknown",
    // not "evicted", and the probabilistic gate decides. First hardware contact
    // 2026-10-10: fitted-set prefixes of 2,000-4,000 tokens were downgraded
    // with certainty by a 2,048-token index.
    cfg_.kv_native_indexed_depth = 2;
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {751, 752, 753, 754};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);  // gossip: resident
    RouterService::set_native_fresh_for_testing(1);    // stream fresh, index empty

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_TRUE(result.cache_hit);

    auto skipped = RouterService::get_native_kv_stats();
    EXPECT_EQ(skipped.verified_hits, 0u);
    EXPECT_EQ(skipped.verified_cold_honored, 0u);  // verification never ran

    // Within the indexed depth the verified verdict applies (cap 4): cold on
    // the home with no other holder is counted as honored.
    cfg_.kv_native_indexed_depth = 4;
    recreate_router(cfg_);
    register_two_backends();
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);
    RouterService::set_native_fresh_for_testing(1);
    auto verified = router_->route_request(tokens);
    ASSERT_TRUE(verified.backend_id.has_value());
    EXPECT_EQ(verified.backend_id.value(), 1);
    EXPECT_TRUE(verified.cache_hit);
    EXPECT_EQ(RouterService::get_native_kv_stats().verified_cold_honored, 1u);
}

// =============================================================================
// 1g. Replication by Diversion (routing.replication.max_holders, BACKLOG §28)
// =============================================================================
// When an ART hit's home forfeits its BOUNDED_LOAD allowance, a verified holder
// under allowance outranks every colder stranger (rule 1). Loads below are in
// flight on this shard; epsilon 1.0 over three backends. The home is marked a
// verified holder too, so the hit path's verified-cold redirect never fires
// and the anchor stays backend 1.

TEST_F(RouterServiceTest, ReplicaDispatchPrefersVerifiedHolderOverColderStranger) {
    configure_replication(1);
    std::vector<int32_t> tokens = {1801, 1802, 1803, 1804};
    RouterService::insert_route_for_testing(tokens, 1);
    mark_verified_holder(tokens, 1);
    mark_verified_holder(tokens, 2);

    // Loads [6, 1, 0]: cap = ceil(7/3 * 2) = 5, allowance 4; the home
    // forfeits. Least-loaded alone would pick stranger 3.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 6; ++i) guards.emplace_back(1);
    guards.emplace_back(2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.original_selected, 1);  // the home stays the learned target
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.replica_dispatches, 1u);
    EXPECT_EQ(stats.replica_designations, 0u);
    EXPECT_EQ(stats.replica_holders_saturated, 0u);
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 1u);
}

TEST_F(RouterServiceTest, ReplicaDispatchIgnoresHolderWithoutFreshStream) {
    configure_replication(1);
    std::vector<int32_t> tokens = {1811, 1812, 1813, 1814};
    RouterService::insert_route_for_testing(tokens, 1);
    mark_verified_holder(tokens, 1);
    // Backend 2 is in the index but its own stream is not fresh: the entry
    // may be a learned-route claim. Today's least-loaded spillover applies.
    RouterService::update_prefix_hash_index_for_testing(
        hash_prefix(tokens.data(), tokens.size(), 1), 2);

    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 6; ++i) guards.emplace_back(1);
    guards.emplace_back(2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);
    EXPECT_EQ(result.original_selected, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().replica_dispatches, 0u);
}

TEST_F(RouterServiceTest, ReplicaDispatchOffAtZeroMaxHolders) {
    configure_replication(0);
    std::vector<int32_t> tokens = {1821, 1822, 1823, 1824};
    RouterService::insert_route_for_testing(tokens, 1);
    mark_verified_holder(tokens, 1);
    mark_verified_holder(tokens, 2);

    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 6; ++i) guards.emplace_back(1);
    guards.emplace_back(2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);  // least-loaded, as today
    EXPECT_EQ(result.original_selected, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().replica_dispatches, 0u);
}

TEST_F(RouterServiceTest, ReplicaDispatchOffWhenStreamDisabled) {
    // TTL 0 is the loader's value whenever kv_events is disabled.
    cfg_.kv_residency_freshness_ttl = std::chrono::seconds(0);
    configure_replication(2);
    std::vector<int32_t> tokens = {1826, 1827, 1828, 1829};
    RouterService::insert_route_for_testing(tokens, 1);
    mark_verified_holder(tokens, 1);
    mark_verified_holder(tokens, 2);

    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 6; ++i) guards.emplace_back(1);
    guards.emplace_back(2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.replica_dispatches, 0u);
    EXPECT_EQ(stats.replica_designations, 0u);
    EXPECT_EQ(stats.replica_holders_saturated, 0u);
}

TEST_F(RouterServiceTest, ReplicaDispatchSkippedBeyondIndexedDepth) {
    // Routing depth 4 > indexed depth 2: the index cannot vouch for this
    // prefix, so the spillover is today's. The hit path counted the depth
    // skip once; the spillover must not count it again.
    cfg_.kv_native_indexed_depth = 2;
    configure_replication(1);
    std::vector<int32_t> tokens = {1831, 1832, 1833, 1834};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);  // gossip: resident
    mark_verified_holder(tokens, 1);
    mark_verified_holder(tokens, 2);

    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 6; ++i) guards.emplace_back(1);
    guards.emplace_back(2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);
    EXPECT_EQ(result.original_selected, 1);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.replica_dispatches, 0u);
    EXPECT_EQ(stats.verified_depth_skips, 1u);
}

TEST_F(RouterServiceTest, ReplicaDispatchLeavesCleanHomeAlone) {
    configure_replication(2);
    std::vector<int32_t> tokens = {1836, 1837, 1838, 1839};
    RouterService::insert_route_for_testing(tokens, 1);
    mark_verified_holder(tokens, 1);
    mark_verified_holder(tokens, 2);

    // Idle fleet: cap 1, allowance 0, the home at load 0 is clean and keeps
    // its seat over a verified holder (the clean-placement key ranks first).
    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.replica_dispatches, 0u);
    EXPECT_EQ(stats.replica_designations, 0u);
    EXPECT_EQ(stats.replica_holders_saturated, 0u);
}

// Rules 2 and 3 (max_holders >= 2), six backends: with epsilon 1.0 a backend
// is over allowance only above twice the mean, and two heavy backends need
// more than four live ones. Every backend's stream is fresh unless a test says
// otherwise; the home is a verified holder.
class ReplicaDesignationTest : public RouterServiceTest {
protected:
    // Probe order over the six backends is [2, 1, 6, 5, 3] (backend 4 is
    // never reached in six probes, so it carries no probe rank).
    std::vector<int32_t> tokens_ = {1911, 1912, 1913, 1914};

    // Probe-ranked strangers (live backends other than the home, 1) in probe
    // order.
    std::vector<BackendId> setup(uint32_t max_holders, bool strangers_fresh = true) {
        configure_replication(max_holders, 6);
        RouterService::insert_route_for_testing(tokens_, 1);
        mark_verified_holder(tokens_, 1);
        if (strangers_fresh) {
            for (BackendId id = 2; id <= 6; ++id) RouterService::set_native_fresh_for_testing(id);
        }
        std::vector<BackendId> strangers;
        for (BackendId id : RouterService::replica_probe_order_for_testing(tokens_)) {
            if (id != 1) strangers.push_back(id);
        }
        EXPECT_GE(strangers.size(), 3u);  // every test below needs three
        return strangers;
    }

    static void load(std::vector<BackendRequestGuard>& guards, BackendId id, int n) {
        for (int i = 0; i < n; ++i) guards.emplace_back(id);
    }
};

TEST_F(ReplicaDesignationTest, DesignatesProbeOrderCandidateNotColdest) {
    // Same live set and hash in two independent fixtures (two nodes, or two
    // shards): the same replica both times, with no shared state.
    std::optional<BackendId> first_run;
    for (int run = 0; run < 2; ++run) {
        auto strangers = setup(2);
        const BackendId probe_first = strangers[0];
        // Loads [10 home, 1 probe-first, 0 elsewhere]: cap = ceil(11/6 * 2) = 4,
        // allowance 3. Least-loaded alone would pick a load-0 stranger.
        std::vector<BackendRequestGuard> guards;
        load(guards, 1, 10);
        load(guards, probe_first, 1);

        auto result = router_->route_request(tokens_);
        ASSERT_TRUE(result.backend_id.has_value());
        EXPECT_EQ(result.backend_id.value(), probe_first);
        EXPECT_TRUE(result.cache_hit);
        EXPECT_EQ(result.original_selected, 1);
        auto stats = RouterService::get_native_kv_stats();
        EXPECT_EQ(stats.replica_designations, 1u);
        EXPECT_EQ(stats.replica_dispatches, 0u);
        EXPECT_EQ(stats.replica_holders_saturated, 0u);
        if (first_run) {
            EXPECT_EQ(result.backend_id.value(), *first_run);
        }
        first_run = result.backend_id.value();
    }
}

TEST_F(ReplicaDesignationTest, SkipsProbeFirstCandidateOverAllowance) {
    auto strangers = setup(2);
    // Loads [10 home, 10 probe-first, 1 probe-second, 0 elsewhere]:
    // cap = ceil(21/6 * 2) = 7, allowance 6.
    std::vector<BackendRequestGuard> guards;
    load(guards, 1, 10);
    load(guards, strangers[0], 10);
    load(guards, strangers[1], 1);

    auto result = router_->route_request(tokens_);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), strangers[1]);
    EXPECT_EQ(result.original_selected, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().replica_designations, 1u);
}

TEST_F(ReplicaDesignationTest, CapOneNeverDesignates) {
    auto strangers = setup(1);
    std::vector<BackendRequestGuard> guards;
    load(guards, 1, 10);
    load(guards, strangers[0], 1);

    // Today's spillover: least loaded, equal loads in probe order.
    auto result = router_->route_request(tokens_);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), strangers[1]);
    EXPECT_EQ(result.original_selected, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().replica_designations, 0u);
}

TEST_F(ReplicaDesignationTest, DesignationNeedsCandidateWithFreshStream) {
    // A replica no stream can confirm would never count toward the cap.
    auto strangers = setup(2, /*strangers_fresh=*/false);
    std::vector<BackendRequestGuard> guards;
    load(guards, 1, 10);
    load(guards, strangers[0], 1);

    auto result = router_->route_request(tokens_);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), strangers[1]);
    EXPECT_EQ(RouterService::get_native_kv_stats().replica_designations, 0u);
}

TEST_F(ReplicaDesignationTest, BelowCapCountsOverAllowanceHoldersAndDesignates) {
    // Cap 3, holders = home + backend 2, both over allowance: below the cap,
    // so a third replica is designated among the non-holders.
    auto strangers = setup(3);
    mark_verified_holder(tokens_, 2);
    std::vector<BackendId> non_holders;
    for (BackendId id : strangers) {
        if (id != 2) non_holders.push_back(id);
    }
    std::vector<BackendRequestGuard> guards;
    load(guards, 1, 10);
    load(guards, 2, 10);
    load(guards, non_holders[0], 1);

    auto result = router_->route_request(tokens_);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), non_holders[0]);
    EXPECT_EQ(result.original_selected, 1);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.replica_designations, 1u);
    EXPECT_EQ(stats.replica_holders_saturated, 0u);
}

TEST_F(ReplicaDesignationTest, AtCapDispatchesToLeastLoadedHolderNotStranger) {
    setup(2);
    mark_verified_holder(tokens_, 2);
    // Loads [10 home, 8 holder, 0 elsewhere]: cap = ceil(18/6 * 2) = 6,
    // allowance 5; both holders over allowance, the cap (2) is reached.
    std::vector<BackendRequestGuard> guards;
    load(guards, 1, 10);
    load(guards, 2, 8);

    auto result = router_->route_request(tokens_);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.original_selected, 1);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.replica_holders_saturated, 1u);
    EXPECT_EQ(stats.replica_dispatches, 1u);
    EXPECT_EQ(stats.replica_designations, 0u);
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 1u);  // left the home
}

TEST_F(ReplicaDesignationTest, AtCapKeepsHomeWhenItIsTheLightestHolder) {
    setup(2);
    mark_verified_holder(tokens_, 2);
    std::vector<BackendRequestGuard> guards;
    load(guards, 1, 8);
    load(guards, 2, 10);

    auto result = router_->route_request(tokens_);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_EQ(result.original_selected, 1);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.replica_holders_saturated, 1u);
    EXPECT_EQ(stats.replica_dispatches, 0u);
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 0u);
}

// =============================================================================
// 1h. Native key-space self-check (BACKLOG §29)
// =============================================================================
// A native UPSERT proves alignment only by landing on a key the router looked
// up. Fixture: alignment 1, so a 4-token request hashes at depth 4.

namespace {
NativeKvOp upsert_op(BackendId backend, uint64_t hash, uint64_t ts_ms = 1000) {
    return NativeKvOp{NativeKvOp::Kind::UPSERT, backend, hash, ts_ms};
}
}  // namespace

TEST_F(RouterServiceTest, NativeUpsertOnRecentRoutingKeyCountsAsMatch) {
    register_two_backends();
    std::vector<int32_t> tokens = {2001, 2002, 2003, 2004};
    router_->route_request(tokens);  // a miss: the hash fallback looks the key up

    NativeKvOp op = upsert_op(1, hash_prefix(tokens.data(), tokens.size(), 1));
    RouterService::apply_native_kv_ops_local(&op, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().routing_key_matches, 1u);
}

TEST_F(RouterServiceTest, NativeUpsertOnUnroutedKeyIsNotAMatch) {
    register_two_backends();
    std::vector<int32_t> tokens = {2011, 2012, 2013, 2014};
    router_->route_request(tokens);

    NativeKvOp op = upsert_op(1, hash_prefix(tokens.data(), tokens.size(), 1) + 1);
    RouterService::apply_native_kv_ops_local(&op, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().routing_key_matches, 0u);
}

TEST_F(RouterServiceTest, RoutingKeysNotRecordedWithStreamOff) {
    cfg_.kv_residency_freshness_ttl = std::chrono::seconds(0);  // kv_events disabled
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {2021, 2022, 2023, 2024};
    router_->route_request(tokens);

    NativeKvOp op = upsert_op(1, hash_prefix(tokens.data(), tokens.size(), 1));
    RouterService::apply_native_kv_ops_local(&op, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().routing_key_matches, 0u);
}

TEST_F(RouterServiceTest, RoutingKeysBeyondIndexedDepthNotRecorded) {
    // The ledger never publishes past the indexed depth, so such a key could
    // never match and must not count toward the self-check.
    cfg_.kv_native_indexed_depth = 2;
    recreate_router(cfg_);
    register_two_backends();
    std::vector<int32_t> tokens = {2031, 2032, 2033, 2034};
    router_->route_request(tokens);

    NativeKvOp op = upsert_op(1, hash_prefix(tokens.data(), tokens.size(), 1));
    RouterService::apply_native_kv_ops_local(&op, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().routing_key_matches, 0u);
}

TEST_F(RouterServiceTest, RecentRoutingKeysEvictOldestPastCapacity) {
    register_two_backends();
    std::vector<std::vector<int32_t>> requests;
    for (int32_t i = 0; i < 65; ++i) {
        requests.push_back({3000 + 4 * i, 3001 + 4 * i, 3002 + 4 * i, 3003 + 4 * i});
        router_->route_request(requests.back());
    }

    NativeKvOp oldest = upsert_op(1, hash_prefix(requests[0].data(), 4, 1));
    RouterService::apply_native_kv_ops_local(&oldest, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().routing_key_matches, 0u);

    NativeKvOp newest = upsert_op(1, hash_prefix(requests[64].data(), 4, 1));
    RouterService::apply_native_kv_ops_local(&newest, 1);
    EXPECT_EQ(RouterService::get_native_kv_stats().routing_key_matches, 1u);
}

TEST_F(RouterServiceTest, KeyAlignmentWarnsOncePastTheUpsertFloor) {
    register_two_backends();
    std::vector<NativeKvOp> unrelated;
    unrelated.reserve(10000);
    for (uint64_t i = 0; i < 10000; ++i) {
        unrelated.push_back(upsert_op(1, 0x5eed0000ULL + i));
    }

    // Floor not reached: 9,999 upserts.
    RouterService::apply_native_kv_ops_local(unrelated.data(), 9999);
    std::vector<int32_t> tokens = {2041, 2042, 2043, 2044};
    router_->route_request(tokens);
    EXPECT_FALSE(RouterService::check_native_key_alignment_for_testing());

    // Floor reached with zero matches: warns, then never again.
    RouterService::apply_native_kv_ops_local(&unrelated[9999], 1);
    EXPECT_TRUE(RouterService::check_native_key_alignment_for_testing());
    EXPECT_FALSE(RouterService::check_native_key_alignment_for_testing());
}

TEST_F(RouterServiceTest, KeyAlignmentSilentWithoutRoutingOrWithAMatch) {
    register_two_backends();
    std::vector<NativeKvOp> unrelated;
    unrelated.reserve(10000);
    for (uint64_t i = 0; i < 10000; ++i) {
        unrelated.push_back(upsert_op(1, 0x5eed0000ULL + i));
    }
    RouterService::apply_native_kv_ops_local(unrelated.data(), unrelated.size());
    // Nothing routed with the stream on yet (a cold-start backfill): no verdict.
    EXPECT_FALSE(RouterService::check_native_key_alignment_for_testing());

    std::vector<int32_t> tokens = {2051, 2052, 2053, 2054};
    router_->route_request(tokens);
    NativeKvOp match = upsert_op(2, hash_prefix(tokens.data(), tokens.size(), 1));
    RouterService::apply_native_kv_ops_local(&match, 1);
    EXPECT_FALSE(RouterService::check_native_key_alignment_for_testing());
}

// ----- BACKLOG §21 Phase 5a: verified_resident_subset seam -----
// The telemetry emitter calls this each window to find which of its hot-prefix
// membership hashes its own backend verifies resident. It mirrors the routing
// decision-time verified-residency check: subset = hashes present in
// prefix_hash_index for self_id, but only while self_id's native stream is fresh.

TEST_F(RouterServiceTest, VerifiedResidentSubsetReturnsOnlyResidentHashesWhenFresh) {
    register_two_backends();
    RouterService::set_native_fresh_for_testing(1);
    // h1, h3 resident for self (backend 1); h2 never stored.
    RouterService::update_prefix_hash_index_for_testing(/*hash=*/111, 1);
    RouterService::update_prefix_hash_index_for_testing(/*hash=*/333, 1);

    auto subset = RouterService::verified_resident_subset(1, {111, 222, 333});
    EXPECT_EQ(subset, (std::vector<uint64_t>{111, 333}));
}

TEST_F(RouterServiceTest, VerifiedResidentSubsetEmptyWithoutNativeTrust) {
    register_two_backends();
    // Index has entries, but the native stream was never marked fresh: the
    // verified path must not trigger (falls back to membership-only).
    RouterService::update_prefix_hash_index_for_testing(111, 1);

    auto subset = RouterService::verified_resident_subset(1, {111, 222});
    EXPECT_TRUE(subset.empty());
}

TEST_F(RouterServiceTest, VerifiedResidentSubsetIgnoresOtherBackendsResidency) {
    register_two_backends();
    RouterService::set_native_fresh_for_testing(1);
    // Hash resident for backend 2, not for self (backend 1).
    RouterService::update_prefix_hash_index_for_testing(111, 2);

    auto subset = RouterService::verified_resident_subset(1, {111});
    EXPECT_TRUE(subset.empty());
}

TEST_F(RouterServiceTest, VerifiedResidentSubsetEmptyWhenFreshnessTtlZero) {
    cfg_.kv_residency_freshness_ttl = std::chrono::seconds(0);
    recreate_router(cfg_);
    register_two_backends();
    RouterService::set_native_fresh_for_testing(1);
    RouterService::update_prefix_hash_index_for_testing(111, 1);
    // KV-events disabled (ttl 0): no verified tier even though the index has the
    // entry — mirrors FreshnessTtlZeroDisablesVerifiedPath for the emit seam.
    auto subset = RouterService::verified_resident_subset(1, {111});
    EXPECT_TRUE(subset.empty());
}

TEST_F(RouterServiceTest, VerifiedResidentSubsetEmptyForEmptyInput) {
    register_two_backends();
    RouterService::set_native_fresh_for_testing(1);
    auto subset = RouterService::verified_resident_subset(1, {});
    EXPECT_TRUE(subset.empty());
}

TEST_F(RouterServiceTest, ApplyNativeOpsLocalUpsertRemoveAndStaleness) {
    register_two_backends();
    std::vector<int32_t> tokens = {751, 752, 753, 754};
    RouterService::insert_route_for_testing(tokens, 1);
    uint64_t h = hash_prefix(tokens.data(), tokens.size(), 1);

    // The stream starts the way the subscriber opens one seen from publisher
    // sequence 0: COMPLETE first, so absence later counts as an eviction.
    // Without it, the REMOVE below would leave absence "unknown" and the gossip
    // gate would decide (NativeAbsenceOnIncompleteStreamDefersToGossip).
    NativeKvOp complete{NativeKvOp::Kind::COMPLETE, 1, 0, 900};
    RouterService::apply_native_kv_ops_local(&complete, 1);

    // UPSERT at t=1000 marks resident + fresh.
    NativeKvOp upsert{NativeKvOp::Kind::UPSERT, 1, h, 1000};
    RouterService::apply_native_kv_ops_local(&upsert, 1);
    auto r1 = router_->route_request(tokens);
    ASSERT_TRUE(r1.backend_id.has_value());
    EXPECT_EQ(r1.backend_id.value(), 1);

    // Stale REMOVE (t=500) must be ignored.
    NativeKvOp stale{NativeKvOp::Kind::REMOVE, 1, h, 500};
    RouterService::apply_native_kv_ops_local(&stale, 1);
    auto r2 = router_->route_request(tokens);
    ASSERT_TRUE(r2.backend_id.has_value());
    EXPECT_EQ(r2.backend_id.value(), 1);

    // Fresh REMOVE (t=2000) verifies eviction on the home. Nobody else holds
    // the prefix, so the home keeps the request and re-prefills (honored), not
    // a downgrade to backend 2 (that re-placement was the 2026-10-10 storm).
    NativeKvOp remove{NativeKvOp::Kind::REMOVE, 1, h, 2000};
    RouterService::apply_native_kv_ops_local(&remove, 1);
    auto r3 = router_->route_request(tokens);
    ASSERT_TRUE(r3.backend_id.has_value());
    EXPECT_TRUE(r3.cache_hit);
    EXPECT_EQ(r3.backend_id.value(), 1);

    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.completes, 1u);
    EXPECT_EQ(stats.upserts, 1u);
    EXPECT_EQ(stats.removes, 1u);
    // r1 and r2 both verified resident (the stale remove left the entry).
    EXPECT_EQ(stats.verified_hits, 2u);
    EXPECT_EQ(stats.verified_cold_honored, 1u);
    EXPECT_EQ(stats.verified_downgrades, 0u);
    EXPECT_EQ(stats.absence_untrusted, 0u);
}

// =============================================================================
// 1g. Native Route Materialization (MATERIALIZE ops)
// =============================================================================
// BlockStored token chains insert RouteOrigin::PUSH routes at every newly
// covered block boundary. Higher-trust LOCAL routes are never clobbered.
// Fixture: block_alignment=1, so boundary_step can be small in tests.

namespace {
NativeKvOp materialize_op(BackendId backend, std::vector<int32_t> tokens,
                          uint32_t first_new, uint32_t step, uint64_t ts) {
    NativeKvOp op;
    op.kind = NativeKvOp::Kind::MATERIALIZE;
    op.backend = backend;
    op.ts_ms = ts;
    op.tokens = std::move(tokens);
    op.first_new_token_count = first_new;
    op.boundary_step = step;
    return op;
}
}  // namespace

TEST_F(RouterServiceTest, MaterializeInsertsRoutesAtBoundaries) {
    register_two_backends();
    std::vector<int32_t> tokens = {801, 802, 803, 804, 805, 806, 807, 808};

    // Boundaries 4 and 8 are new: both depths must become routable.
    auto op = materialize_op(1, tokens, 4, 4, 1000);
    RouterService::apply_native_kv_ops_local(&op, 1);

    auto full = router_->route_request(tokens);
    ASSERT_TRUE(full.backend_id.has_value());
    EXPECT_TRUE(full.cache_hit);
    EXPECT_EQ(full.backend_id.value(), 1);

    std::vector<int32_t> shallow(tokens.begin(), tokens.begin() + 4);
    auto part = router_->route_request(shallow);
    ASSERT_TRUE(part.backend_id.has_value());
    EXPECT_TRUE(part.cache_hit);
    EXPECT_EQ(part.backend_id.value(), 1);

    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.routes_materialized, 2u);
}

TEST_F(RouterServiceTest, MaterializeNeverClobbersLocalRoute) {
    register_two_backends();
    std::vector<int32_t> tokens = {811, 812, 813, 814};
    RouterService::insert_route_for_testing(tokens, 1);  // LOCAL origin

    auto op = materialize_op(2, tokens, 4, 4, 1000);
    RouterService::apply_native_kv_ops_local(&op, 1);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);  // LOCAL wins over PUSH

    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.materialize_trust_skips, 1u);
    EXPECT_EQ(stats.routes_materialized, 0u);
}

TEST_F(RouterServiceTest, MaterializeRespectsMinTokenLength) {
    // Fixture min_token_length default is 4: a 2-token boundary is skipped,
    // the 4-token boundary lands.
    register_two_backends();
    std::vector<int32_t> tokens = {821, 822, 823, 824};

    auto op = materialize_op(1, tokens, 2, 2, 1000);
    RouterService::apply_native_kv_ops_local(&op, 1);

    std::vector<int32_t> two(tokens.begin(), tokens.begin() + 2);
    auto shallow = router_->route_request(two);
    ASSERT_TRUE(shallow.backend_id.has_value());
    EXPECT_FALSE(shallow.cache_hit);  // below min_token_length: not materialized

    auto full = router_->route_request(tokens);
    ASSERT_TRUE(full.backend_id.has_value());
    EXPECT_TRUE(full.cache_hit);
    EXPECT_EQ(full.backend_id.value(), 1);
}

TEST_F(RouterServiceTest, MaterializeMakesVerifiedResidencyHit) {
    // The same shipment carries the UPSERT for the boundary hash, so a
    // materialized route on a stream-fresh backend verifies resident.
    register_two_backends();
    std::vector<int32_t> tokens = {831, 832, 833, 834};
    uint64_t h = hash_prefix(tokens.data(), tokens.size(), 1);

    NativeKvOp ops[2];
    ops[0] = NativeKvOp{NativeKvOp::Kind::UPSERT, 1, h, 1000};
    ops[1] = materialize_op(1, tokens, 4, 4, 1000);
    RouterService::apply_native_kv_ops_local(ops, 2);

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.backend_id.value(), 1);
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.verified_hits, 1u);
}

// =============================================================================
// 1i. Stream state for the alignment probe (BACKLOG §30)
// =============================================================================
// The probe re-runs when a stream's complete epoch changes (a publisher
// restart or a cleared cache), and only while the stream is fresh.

TEST_F(RouterServiceTest, ProbeStateCountsCompleteEpochs) {
    auto before = RouterService::native_stream_probe_state(1);
    EXPECT_FALSE(before.fresh);
    EXPECT_EQ(before.complete_epoch, 0u);

    NativeKvOp complete{NativeKvOp::Kind::COMPLETE, 1, 0, 1000};
    RouterService::apply_native_kv_ops_local(&complete, 1);
    auto first = RouterService::native_stream_probe_state(1);
    EXPECT_TRUE(first.fresh);
    EXPECT_EQ(first.complete_epoch, 1u);

    // Heartbeats keep the stream fresh without starting a new epoch.
    NativeKvOp alive{NativeKvOp::Kind::ALIVE, 1, 0, 2000};
    RouterService::apply_native_kv_ops_local(&alive, 1);
    EXPECT_EQ(RouterService::native_stream_probe_state(1).complete_epoch, 1u);

    // A restarted publisher completes again: a new epoch, so the probe re-runs.
    complete.ts_ms = 3000;
    RouterService::apply_native_kv_ops_local(&complete, 1);
    EXPECT_EQ(RouterService::native_stream_probe_state(1).complete_epoch, 2u);
    EXPECT_EQ(RouterService::native_stream_probe_state(2).complete_epoch, 0u);
}

TEST_F(RouterServiceTest, ProbeStateIsNeverFreshWithStreamOff) {
    cfg_.kv_residency_freshness_ttl = std::chrono::seconds(0);  // kv_events disabled
    recreate_router(cfg_);
    NativeKvOp complete{NativeKvOp::Kind::COMPLETE, 1, 0, 1000};
    RouterService::apply_native_kv_ops_local(&complete, 1);
    EXPECT_FALSE(RouterService::native_stream_probe_state(1).fresh);
}

// A quarantined stream (misaligned verdict, kv_events.alignment_probe:
// quarantine) stops vouching for anything: the home's ART hit is not checked
// against the index at all, so neither verified-cold nor verified-hit fires.
TEST_F(RouterServiceTest, QuarantinedStreamIsNotConsultedForTheHome) {
    register_two_backends();
    std::vector<int32_t> tokens = {721, 722, 723, 724};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_native_fresh_for_testing(1);
    RouterService::set_native_alignment_local(
        1, {RouterService::NativeAlignment::MISALIGNED, 0, /*quarantined=*/true});

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.verified_cold_honored, 0u);
    EXPECT_EQ(stats.verified_hits, 0u);
    EXPECT_EQ(stats.absence_untrusted, 0u);
    // Still probe-eligible, so a restart with the right model can lift it.
    EXPECT_TRUE(RouterService::native_stream_probe_state(1).fresh);
}

TEST_F(RouterServiceTest, QuarantinedBackendIsNeverAVerifiedHolder) {
    register_two_backends();
    std::vector<int32_t> tokens = {725, 726, 727, 728};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_residency_for_testing(1, 0.9);
    RouterService::set_native_fresh_for_testing(1);
    RouterService::set_native_fresh_for_testing(2);
    RouterService::update_prefix_hash_index_for_testing(
        hash_prefix(tokens.data(), tokens.size(), 1), 2);
    RouterService::set_native_alignment_local(
        2, {RouterService::NativeAlignment::MISALIGNED, 3, /*quarantined=*/true});

    auto result = router_->route_request(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);  // verified cold on the home, no holder
    auto stats = RouterService::get_native_kv_stats();
    EXPECT_EQ(stats.holder_redirects, 0u);
    EXPECT_EQ(stats.verified_cold_honored, 1u);
}

TEST_F(RouterServiceTest, WarnOnlyVerdictLeavesTheStreamTrusted) {
    register_two_backends();
    std::vector<int32_t> tokens = {729, 730, 731, 732};
    RouterService::insert_route_for_testing(tokens, 1);
    RouterService::set_native_fresh_for_testing(1);
    RouterService::set_native_alignment_local(
        1, {RouterService::NativeAlignment::MISALIGNED, 0, /*quarantined=*/false});

    router_->route_request(tokens);
    EXPECT_EQ(RouterService::get_native_kv_stats().verified_cold_honored, 1u);
}

TEST_F(RouterServiceTest, AlignmentStateRoundTripsAndPendingClears) {
    RouterService::set_native_alignment_local(
        4, {RouterService::NativeAlignment::MISALIGNED, 17, true});
    auto s = RouterService::native_alignment(4);
    EXPECT_EQ(s.verdict, RouterService::NativeAlignment::MISALIGNED);
    EXPECT_EQ(s.first_divergence, 17u);
    EXPECT_TRUE(s.quarantined);

    RouterService::set_native_alignment_local(4, {});
    s = RouterService::native_alignment(4);
    EXPECT_EQ(s.verdict, RouterService::NativeAlignment::PENDING);
    EXPECT_FALSE(s.quarantined);
}

// =============================================================================
// 2. Route TTL Expiration and Cleanup
// =============================================================================
// TTL cleanup requires the Seastar reactor (run_ttl_cleanup uses smp::submit_to).
// We verify the tree's remove_expired API works correctly through the test surface.

TEST_F(RouterServiceTest, TreeDumpReflectsInsertedRoutes) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 1);

    auto dump = router_->get_tree_dump();
    // After inserting a route, the tree should have content
    // (either the root has children or a backend value)
    EXPECT_TRUE(dump.backend.has_value() || !dump.children.empty());
}

TEST_F(RouterServiceTest, ResetClearsAllRoutes) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 1);
    RouterService::insert_route_for_testing({4, 5, 6}, 2);
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 2u);

    RouterService::reset_shard_state_for_testing(&cfg_);
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 0u);
}

TEST_F(RouterServiceTest, RouteCountDropsAfterReset) {
    register_two_backends();
    for (int i = 0; i < 10; ++i) {
        RouterService::insert_route_for_testing({i * 100, i * 100 + 1}, 1);
    }
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 10u);

    RouterService::reset_shard_state_for_testing(&cfg_);
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 0u);

    // Routes should no longer be found
    EXPECT_FALSE(router_->lookup({0, 1}).has_value());
}

// =============================================================================
// 3. Cross-Shard Route Broadcast (Shard-Local Batch Application)
// =============================================================================
// Actual cross-shard broadcast needs a reactor. We verify the batch data
// structures and the local tree insertion path that each shard executes.

TEST_F(RouterServiceTest, BatchConfigConstants) {
    EXPECT_GT(RouteBatchConfig::MAX_BATCH_SIZE, 0u);
    EXPECT_GT(RouteBatchConfig::MAX_BUFFER_SIZE, RouteBatchConfig::MAX_BATCH_SIZE);
    EXPECT_GT(RouteBatchConfig::OVERFLOW_DROP_COUNT, 0u);
    EXPECT_LE(RouteBatchConfig::OVERFLOW_DROP_COUNT, RouteBatchConfig::MAX_BUFFER_SIZE);
    EXPECT_GT(RouteBatchConfig::DEFAULT_FLUSH_INTERVAL.count(), 0);
}

TEST_F(RouterServiceTest, PendingRemoteRouteStructure) {
    PendingRemoteRoute route;
    route.tokens = {1, 2, 3, 4, 5};
    route.backend = 42;

    EXPECT_EQ(route.tokens.size(), 5u);
    EXPECT_EQ(route.backend, 42);

    PendingRemoteRoute moved = std::move(route);
    EXPECT_EQ(moved.tokens.size(), 5u);
    EXPECT_EQ(moved.backend, 42);
}

TEST_F(RouterServiceTest, MultipleRouteInsertionsSimulateBroadcast) {
    // Simulate what each shard does when receiving a route batch:
    // insert routes into the local RadixTree
    register_three_backends();

    std::vector<std::pair<std::vector<int32_t>, BackendId>> batch = {
        {{10, 20, 30}, 1},
        {{40, 50, 60}, 2},
        {{70, 80, 90}, 3},
    };

    for (const auto& [tokens, backend] : batch) {
        RouterService::insert_route_for_testing(tokens, backend);
    }

    EXPECT_EQ(RouterService::get_route_count_for_testing(), 3u);
    EXPECT_EQ(router_->lookup({10, 20, 30}).value(), 1);
    EXPECT_EQ(router_->lookup({40, 50, 60}).value(), 2);
    EXPECT_EQ(router_->lookup({70, 80, 90}).value(), 3);
}

// =============================================================================
// 4. Backend Registration / Deregistration with Route Cleanup
// =============================================================================

TEST_F(RouterServiceTest, RegisterBackendMakesItAvailable) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    auto ids = router_->get_all_backend_ids();
    ASSERT_EQ(ids.size(), 1u);
    EXPECT_EQ(ids[0], 1);
}

TEST_F(RouterServiceTest, RegisterMultipleBackends) {
    register_three_backends();

    auto ids = router_->get_all_backend_ids();
    EXPECT_EQ(ids.size(), 3u);
}

TEST_F(RouterServiceTest, GetBackendAddressAfterRegister) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 9090));

    auto addr = router_->get_backend_address(1);
    ASSERT_TRUE(addr.has_value());
}

TEST_F(RouterServiceTest, GetBackendAddressNonexistent) {
    auto addr = router_->get_backend_address(999);
    EXPECT_FALSE(addr.has_value());
}

TEST_F(RouterServiceTest, UnregisterBackendRemovesIt) {
    register_two_backends();
    EXPECT_EQ(router_->get_all_backend_ids().size(), 2u);

    RouterService::unregister_backend_for_testing(1);
    auto ids = router_->get_all_backend_ids();
    ASSERT_EQ(ids.size(), 1u);
    EXPECT_EQ(ids[0], 2);
}

TEST_F(RouterServiceTest, UnregisterNonexistentBackendIsNoOp) {
    register_two_backends();
    RouterService::unregister_backend_for_testing(999);
    EXPECT_EQ(router_->get_all_backend_ids().size(), 2u);
}

TEST_F(RouterServiceTest, DuplicateRegisterDoesNotDuplicate) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 9090));

    auto ids = router_->get_all_backend_ids();
    EXPECT_EQ(ids.size(), 1u);
}

// =============================================================================
// supports_token_ids tests
// =============================================================================

TEST_F(RouterServiceTest, BackendSupportsTokenIdsDefaultTrue) {
    // Default registration should support token IDs (backward compatibility)
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    EXPECT_TRUE(router_->backend_supports_token_ids(1));
}

TEST_F(RouterServiceTest, BackendSupportsTokenIdsExplicitFalse) {
    // Register a non-vLLM backend (e.g., Ollama) that doesn't support prompt_token_ids
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, false);
    EXPECT_FALSE(router_->backend_supports_token_ids(1));
}

TEST_F(RouterServiceTest, BackendSupportsTokenIdsExplicitTrue) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true);
    EXPECT_TRUE(router_->backend_supports_token_ids(1));
}

TEST_F(RouterServiceTest, BackendSupportsTokenIdsNonexistentReturnsFalse) {
    // Non-existent backend should return false (safe default: don't inject)
    EXPECT_FALSE(router_->backend_supports_token_ids(999));
}

TEST_F(RouterServiceTest, BackendSupportsTokenIdsUpdatedOnReregister) {
    // Register with token support, then re-register without
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true);
    EXPECT_TRUE(router_->backend_supports_token_ids(1));

    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, false);
    EXPECT_FALSE(router_->backend_supports_token_ids(1));
}

TEST_F(RouterServiceTest, BackendSupportsTokenIdsMixedFleet) {
    // Mixed fleet: vLLM backend with token support, Ollama without
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true);   // vLLM
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 11434),
                                                 100, 0, false);  // Ollama

    EXPECT_TRUE(router_->backend_supports_token_ids(1));
    EXPECT_FALSE(router_->backend_supports_token_ids(2));
}

TEST_F(RouterServiceTest, BackendStatesIncludeSupportsTokenIds) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 11434),
                                                 100, 0, false);

    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 2u);

    // Find each backend in the states
    for (const auto& s : states) {
        if (s.id == 1) {
            EXPECT_TRUE(s.supports_token_ids);
        } else if (s.id == 2) {
            EXPECT_FALSE(s.supports_token_ids);
        }
    }
}

// =============================================================================
// Compression Ratio Tests
// =============================================================================

TEST_F(RouterServiceTest, CompressionRatioDefaultIsOne) {
    // Default registration should have compression_ratio = 1.0
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 1u);
    EXPECT_DOUBLE_EQ(states[0].compression_ratio, 1.0);
}

TEST_F(RouterServiceTest, CompressionRatioExplicitValue) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 6.0);
    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 1u);
    EXPECT_DOUBLE_EQ(states[0].compression_ratio, 6.0);
}

TEST_F(RouterServiceTest, CompressionRatioMixedFleet) {
    // Heterogeneous fleet: TurboQuant backend (6x) vs standard (1x)
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 6.0);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, true, 1.0);
    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 2u);
    for (const auto& s : states) {
        if (s.id == 1) {
            EXPECT_DOUBLE_EQ(s.compression_ratio, 6.0);
        } else if (s.id == 2) {
            EXPECT_DOUBLE_EQ(s.compression_ratio, 1.0);
        }
    }
}

TEST_F(RouterServiceTest, CompressionRatioSurvivesReregister) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 6.0);
    auto states = router_->get_all_backend_states();
    EXPECT_DOUBLE_EQ(states[0].compression_ratio, 6.0);

    // Re-register with different ratio
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 3.0);
    states = router_->get_all_backend_states();
    EXPECT_DOUBLE_EQ(states[0].compression_ratio, 3.0);
}

// =============================================================================
// BackendType Tests (BACKLOG §19.1)
// =============================================================================

TEST_F(RouterServiceTest, BackendTypeDefaultsToVllm) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    EXPECT_EQ(router_->backend_type(1), BackendType::VLLM);
}

TEST_F(RouterServiceTest, BackendTypeNonexistentReturnsVllm) {
    EXPECT_EQ(router_->backend_type(999), BackendType::VLLM);
}

TEST_F(RouterServiceTest, BackendTypeRoundTripsThroughRegistration) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0, BackendType::SGLANG);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, false, 1.0, BackendType::OLLAMA);
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);

    EXPECT_EQ(router_->backend_type(1), BackendType::SGLANG);
    EXPECT_EQ(router_->backend_type(2), BackendType::OLLAMA);
    EXPECT_EQ(router_->backend_type(3), BackendType::CEREBRAS);
}

TEST_F(RouterServiceTest, BackendTypeRoundTripsThroughAbstractRegistry) {
    // §19.3: BackendRegistry exposes backend_type() so HealthService can
    // proactively skip non-vLLM backends without depending on RouterService
    // directly. Verify that calls through the abstract interface dispatch to
    // the concrete override — if RouterService::backend_type() loses its
    // `override` keyword, this test catches the silent fallback to the
    // BackendRegistry inline default (which would always return VLLM).
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0, BackendType::VLLM);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080),
                                                 100, 0, false, 1.0, BackendType::OLLAMA);

    BackendRegistry* registry = router_.get();
    EXPECT_EQ(registry->backend_type(1), BackendType::VLLM);
    EXPECT_EQ(registry->backend_type(2), BackendType::CEREBRAS);
    EXPECT_EQ(registry->backend_type(3), BackendType::OLLAMA);

    // Unknown backend: matches RouterService's conservative default. The
    // HealthService scrape predicate relies on this so a race between gossip
    // and local registration doesn't silently mute a real vLLM backend.
    EXPECT_EQ(registry->backend_type(999), BackendType::VLLM);
}

TEST_F(RouterServiceTest, BackendStatesIncludeType) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, true, 1.0, BackendType::VLLM);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);

    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 2u);
    for (const auto& s : states) {
        if (s.id == 1) {
            EXPECT_EQ(s.type, BackendType::VLLM);
        } else if (s.id == 2) {
            EXPECT_EQ(s.type, BackendType::CEREBRAS);
        }
    }
}

TEST_F(RouterServiceTest, CerebrasForcesSupportsTokenIdsFalse) {
    // Auto-downgrade: even when caller passes supports_token_ids=true,
    // CEREBRAS overrides it to false so the existing strip_prompt_token_ids
    // path activates without per-deployment config.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, /*supports_token_ids=*/true,
                                                 1.0, BackendType::CEREBRAS);
    EXPECT_EQ(router_->backend_type(1), BackendType::CEREBRAS);
    EXPECT_FALSE(router_->backend_supports_token_ids(1));
}

TEST_F(RouterServiceTest, OpenAiCompatibleForcesSupportsTokenIdsFalse) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, /*supports_token_ids=*/true,
                                                 1.0, BackendType::OPENAI_COMPATIBLE);
    EXPECT_FALSE(router_->backend_supports_token_ids(1));
}

TEST_F(RouterServiceTest, VllmRespectsExplicitSupportsTokenIdsFalse) {
    // The auto-downgrade only fires for CEREBRAS / OPENAI_COMPATIBLE. For
    // VLLM-class types, explicit false should pass through untouched.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, /*supports_token_ids=*/false,
                                                 1.0, BackendType::VLLM);
    EXPECT_FALSE(router_->backend_supports_token_ids(1));
}

TEST_F(RouterServiceTest, ParseBackendTypeKnownStrings) {
    EXPECT_EQ(parse_backend_type("vllm"), BackendType::VLLM);
    EXPECT_EQ(parse_backend_type("sglang"), BackendType::SGLANG);
    EXPECT_EQ(parse_backend_type("trt_llm"), BackendType::TRT_LLM);
    EXPECT_EQ(parse_backend_type("ollama"), BackendType::OLLAMA);
    EXPECT_EQ(parse_backend_type("lm_studio"), BackendType::LM_STUDIO);
    EXPECT_EQ(parse_backend_type("cerebras"), BackendType::CEREBRAS);
    EXPECT_EQ(parse_backend_type("openai_compatible"), BackendType::OPENAI_COMPATIBLE);
}

TEST_F(RouterServiceTest, ParseBackendTypeUnknownReturnsNullopt) {
    EXPECT_FALSE(parse_backend_type("").has_value());
    EXPECT_FALSE(parse_backend_type("VLLM").has_value());  // case-sensitive
    EXPECT_FALSE(parse_backend_type("bogus").has_value());
}

TEST_F(RouterServiceTest, BackendTypeToStringRoundTrip) {
    for (auto t : {BackendType::VLLM, BackendType::SGLANG, BackendType::TRT_LLM,
                   BackendType::OLLAMA, BackendType::LM_STUDIO,
                   BackendType::CEREBRAS, BackendType::OPENAI_COMPATIBLE}) {
        auto round_tripped = parse_backend_type(backend_type_to_string(t));
        ASSERT_TRUE(round_tripped.has_value());
        EXPECT_EQ(*round_tripped, t);
    }
}

// =============================================================================
// should_cache_routes_for() — Route-Learning Gate Predicate
// =============================================================================

TEST_F(RouterServiceTest, ShouldCacheRoutesTrueForCacheableTypes) {
    BackendId next_id = 1;
    for (auto t : {BackendType::VLLM, BackendType::SGLANG, BackendType::TRT_LLM,
                   BackendType::OLLAMA, BackendType::LM_STUDIO,
                   BackendType::OPENAI_COMPATIBLE}) {
        RouterService::register_backend_for_testing(next_id, make_addr("10.0.0.1", 8080),
                                                     100, 0, false, 1.0, t);
        EXPECT_TRUE(router_->should_cache_routes_for(next_id))
            << "type=" << backend_type_to_string(t);
        RouterService::unregister_backend_for_testing(next_id);
        ++next_id;
    }
}

TEST_F(RouterServiceTest, ShouldCacheRoutesFalseForCerebras) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);
    EXPECT_FALSE(router_->should_cache_routes_for(1));
}

TEST_F(RouterServiceTest, ShouldCacheRoutesTrueForMissingBackend) {
    // Safe default: missing backend means downstream learn_route_global
    // will reject the call; we don't pre-empt that with a silent skip.
    EXPECT_TRUE(router_->should_cache_routes_for(999));
}

TEST_F(RouterServiceTest, LookupHonorsExistingCerebrasRoute) {
    // The gate suppresses *new* ART learning on Cerebras backends; it
    // does not retroactively delete or hide existing entries. If an
    // entry already exists (e.g. inserted via the admin POST route,
    // which is intentionally ungated as an operator command), lookup
    // still returns it.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};
    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->lookup(tokens);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value(), 1);
}

TEST_F(RouterServiceTest, UnregisterClearsDeadStatus) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::mark_backend_dead_for_testing(1);
    RouterService::unregister_backend_for_testing(1);

    // Re-register: should not be marked dead
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    auto result = router_->get_random_backend();
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result.value(), 1);
}

TEST_F(RouterServiceTest, BackendStateReportsCorrectFields) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080), 200, 1);

    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 1u);
    EXPECT_EQ(states[0].id, 1);
    EXPECT_EQ(states[0].weight, 200u);
    EXPECT_EQ(states[0].priority, 1u);
    EXPECT_FALSE(states[0].is_draining);
    EXPECT_FALSE(states[0].is_dead);
}

TEST_F(RouterServiceTest, RouteToDeregisteredBackendTreatedAsMiss) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 1);

    // Deregister backend 1
    RouterService::unregister_backend_for_testing(1);

    // Route should still be in tree but backend 1 is not live
    // route_request should fall back to hash/other backend
    auto result = router_->route_request({1, 2, 3});
    // Should still return a backend (backend 2 via hash fallback)
    EXPECT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
}

// =============================================================================
// 5. Draining Mode
// =============================================================================

TEST_F(RouterServiceTest, DrainingBackendSkippedByRandomRouting) {
    register_two_backends();
    RouterService::set_backend_draining_for_testing(1);

    // Random routing should only pick non-draining backends
    for (int i = 0; i < 20; ++i) {
        auto result = router_->get_random_backend();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), 2);
    }
}

TEST_F(RouterServiceTest, DrainingBackendSkippedByPrefixRouting) {
    register_two_backends();
    RouterService::set_backend_draining_for_testing(1);

    // Even with a route pointing to backend 1, it should be skipped
    RouterService::insert_route_for_testing({1, 2, 3}, 1);

    auto result = router_->get_backend_for_prefix({1, 2, 3});
    ASSERT_TRUE(result.backend_id.has_value());
    // Should fall back to backend 2 (hash fallback skips draining backends)
    EXPECT_EQ(result.backend_id.value(), 2);
    EXPECT_FALSE(result.art_hit);  // Draining ART backend → hash fallback
}

TEST_F(RouterServiceTest, DrainingBackendStateReported) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::set_backend_draining_for_testing(1);

    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 1u);
    EXPECT_TRUE(states[0].is_draining);
}

TEST_F(RouterServiceTest, CustomWeightPreservedAcrossDrainCycle) {
    // Register with a custom weight (not the default 100)
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080), 200, 0);

    auto before = router_->get_all_backend_states();
    ASSERT_EQ(before.size(), 1u);
    EXPECT_EQ(before[0].weight, 200u);

    // Drain and then restore
    RouterService::set_backend_draining_for_testing(1);
    RouterService::clear_backend_draining_for_testing(1);

    auto after = router_->get_all_backend_states();
    ASSERT_EQ(after.size(), 1u);
    EXPECT_EQ(after[0].weight, 200u);  // Original weight must survive drain cycle
    EXPECT_FALSE(after[0].is_draining);
}

TEST_F(RouterServiceTest, AllBackendsDrainingReturnsNullopt) {
    register_two_backends();
    RouterService::set_backend_draining_for_testing(1);
    RouterService::set_backend_draining_for_testing(2);

    auto result = router_->get_random_backend();
    EXPECT_FALSE(result.has_value());

    auto prefix_result = router_->get_backend_for_prefix({1, 2, 3});
    EXPECT_FALSE(prefix_result.backend_id.has_value());
}

TEST_F(RouterServiceTest, RouteRequestReturnsErrorWhenAllDraining) {
    register_two_backends();
    RouterService::set_backend_draining_for_testing(1);
    RouterService::set_backend_draining_for_testing(2);

    auto result = router_->route_request({1, 2, 3});
    EXPECT_FALSE(result.backend_id.has_value());
    EXPECT_FALSE(result.error_message.empty());
}

// =============================================================================
// 6. Dead Backend (Circuit Breaker) Integration
// =============================================================================

TEST_F(RouterServiceTest, DeadBackendSkippedByRandomRouting) {
    register_two_backends();
    RouterService::mark_backend_dead_for_testing(1);

    for (int i = 0; i < 20; ++i) {
        auto result = router_->get_random_backend();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), 2);
    }
}

TEST_F(RouterServiceTest, DeadBackendCacheHitTreatedAsMiss) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 1);
    RouterService::mark_backend_dead_for_testing(1);

    // lookup should return nullopt because the cached backend is dead
    auto result = router_->lookup({1, 2, 3});
    EXPECT_FALSE(result.has_value());
}

TEST_F(RouterServiceTest, DeadBackendStateReported) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::mark_backend_dead_for_testing(1);

    auto states = router_->get_all_backend_states();
    ASSERT_EQ(states.size(), 1u);
    EXPECT_TRUE(states[0].is_dead);
}

TEST_F(RouterServiceTest, AllBackendsDeadReturnsNoBackends) {
    register_two_backends();
    RouterService::mark_backend_dead_for_testing(1);
    RouterService::mark_backend_dead_for_testing(2);

    auto result = router_->get_random_backend();
    EXPECT_FALSE(result.has_value());
}

// =============================================================================
// 7. Routing Mode Dispatch
// =============================================================================

TEST_F(RouterServiceTest, PrefixModeRoutesViaART) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 2);

    auto result = router_->route_request({1, 2, 3});
    EXPECT_EQ(result.routing_mode, "prefix");
    EXPECT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
}

TEST_F(RouterServiceTest, HashModeIgnoresART) {
    RoutingConfig hash_cfg = cfg_;
    hash_cfg.routing_mode = RoutingConfig::RoutingMode::HASH;
    recreate_router(hash_cfg);
    register_two_backends();

    // Insert a route — hash mode should NOT use it
    RouterService::insert_route_for_testing({1, 2, 3}, 1);

    auto result = router_->route_request({1, 2, 3});
    EXPECT_EQ(result.routing_mode, "hash");
    EXPECT_TRUE(result.backend_id.has_value());
    // Hash mode picks deterministically but does NOT consult ART
}

TEST_F(RouterServiceTest, RandomModeReturnsAnyBackend) {
    RoutingConfig random_cfg = cfg_;
    random_cfg.routing_mode = RoutingConfig::RoutingMode::RANDOM;
    recreate_router(random_cfg);
    register_two_backends();

    auto result = router_->route_request({1, 2, 3});
    EXPECT_EQ(result.routing_mode, "random");
    EXPECT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
}

TEST_F(RouterServiceTest, HashModeNoBackendsError) {
    RoutingConfig hash_cfg = cfg_;
    hash_cfg.routing_mode = RoutingConfig::RoutingMode::HASH;
    recreate_router(hash_cfg);

    auto result = router_->route_request({1, 2, 3});
    EXPECT_EQ(result.routing_mode, "hash");
    EXPECT_FALSE(result.backend_id.has_value());
    EXPECT_EQ(result.error_message, "No backends registered");
}

TEST_F(RouterServiceTest, RandomModeNoBackendsError) {
    RoutingConfig random_cfg = cfg_;
    random_cfg.routing_mode = RoutingConfig::RoutingMode::RANDOM;
    recreate_router(random_cfg);

    auto result = router_->route_request({1, 2, 3});
    EXPECT_EQ(result.routing_mode, "random");
    EXPECT_FALSE(result.backend_id.has_value());
    EXPECT_EQ(result.error_message, "No backends registered");
}

// =============================================================================
// 8. Consistent Hash Determinism
// =============================================================================

TEST_F(RouterServiceTest, SameTokensGetSameHashBackend) {
    register_three_backends();
    std::vector<int32_t> tokens = {100, 200, 300, 400, 500};

    auto first = router_->get_backend_by_hash(tokens);
    auto second = router_->get_backend_by_hash(tokens);

    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(first.value(), second.value());
}

TEST_F(RouterServiceTest, PrefixHashFallbackIsDeterministic) {
    register_three_backends();
    // No ART route → hash fallback
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    auto first = router_->get_backend_for_prefix(tokens);
    auto second = router_->get_backend_for_prefix(tokens);

    ASSERT_TRUE(first.backend_id.has_value());
    ASSERT_TRUE(second.backend_id.has_value());
    EXPECT_EQ(first.backend_id.value(), second.backend_id.value());
    EXPECT_FALSE(first.art_hit);   // No ART route → hash fallback
    EXPECT_FALSE(second.art_hit);
}

TEST_F(RouterServiceTest, JumpHashMinimalRemapOnBackendAddition) {
    // With 3 backends, record hash assignments for many token sequences.
    // Add a 4th backend, then verify that at most ~1/4 of assignments change.
    // This is the core property of jump consistent hash vs modular hash.
    register_three_backends();

    constexpr int NUM_PROBES = 200;
    std::vector<BackendId> assignments_before;
    assignments_before.reserve(NUM_PROBES);

    for (int i = 0; i < NUM_PROBES; ++i) {
        std::vector<int32_t> tokens = {i * 7, i * 13 + 1, i * 31 + 2, i * 53 + 3, i * 97 + 4};
        auto result = router_->get_backend_by_hash(tokens);
        ASSERT_TRUE(result.has_value());
        assignments_before.push_back(result.value());
    }

    // Add a 4th backend
    RouterService::register_backend_for_testing(4, make_addr("10.0.0.4", 8080));

    int changed = 0;
    for (int i = 0; i < NUM_PROBES; ++i) {
        std::vector<int32_t> tokens = {i * 7, i * 13 + 1, i * 31 + 2, i * 53 + 3, i * 97 + 4};
        auto result = router_->get_backend_by_hash(tokens);
        ASSERT_TRUE(result.has_value());
        if (result.value() != assignments_before[i]) {
            ++changed;
        }
    }

    // Jump consistent hash should remap ~1/4 of keys (new bucket gets ~25%).
    // Modular hash would remap ~75%.  Allow generous margin: at most 40%.
    EXPECT_LE(changed, NUM_PROBES * 40 / 100)
        << "Too many keys remapped (" << changed << "/" << NUM_PROBES
        << "); jump consistent hash should remap ~25%";
}

TEST_F(RouterServiceTest, JumpHashMinimalRemapOnBackendRemoval) {
    // With 4 backends, record assignments. Remove one, verify minimal remap.
    register_three_backends();
    RouterService::register_backend_for_testing(4, make_addr("10.0.0.4", 8080));

    constexpr int NUM_PROBES = 200;
    std::vector<BackendId> assignments_before;
    assignments_before.reserve(NUM_PROBES);

    for (int i = 0; i < NUM_PROBES; ++i) {
        std::vector<int32_t> tokens = {i * 11, i * 17 + 5, i * 37 + 7};
        auto result = router_->get_backend_by_hash(tokens);
        ASSERT_TRUE(result.has_value());
        assignments_before.push_back(result.value());
    }

    // Kill backend 4 (mark dead so it's excluded from live_backends)
    RouterService::mark_backend_dead_for_testing(4);

    int changed = 0;
    for (int i = 0; i < NUM_PROBES; ++i) {
        std::vector<int32_t> tokens = {i * 11, i * 17 + 5, i * 37 + 7};
        auto result = router_->get_backend_by_hash(tokens);
        ASSERT_TRUE(result.has_value());
        if (result.value() != assignments_before[i]) {
            ++changed;
        }
    }

    // Removing 1 of 4 backends should remap ~25% of keys, not 75%.
    EXPECT_LE(changed, NUM_PROBES * 40 / 100)
        << "Too many keys remapped (" << changed << "/" << NUM_PROBES
        << "); jump consistent hash should remap ~25%";
}

// =============================================================================
// 9. Weighted Random Selection
// =============================================================================

TEST_F(RouterServiceTest, ZeroWeightBackendNeverSelected) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080), 0);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080), 100);

    for (int i = 0; i < 50; ++i) {
        auto result = router_->get_random_backend();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), 2);
    }
}

TEST_F(RouterServiceTest, PriorityGroupSelection) {
    // Priority 0 (highest) should be preferred over priority 1
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080), 100, 0);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080), 100, 1);

    for (int i = 0; i < 50; ++i) {
        auto result = router_->get_random_backend();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), 1);  // Always priority 0
    }
}

TEST_F(RouterServiceTest, FallbackToPriority1WhenPriority0Dead) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080), 100, 0);
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080), 100, 1);
    RouterService::mark_backend_dead_for_testing(1);

    for (int i = 0; i < 20; ++i) {
        auto result = router_->get_random_backend();
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result.value(), 2);
    }
}

// =============================================================================
// 10. Prefix Boundary Routing
// =============================================================================

TEST_F(RouterServiceTest, PrefixBoundaryAffectsRouting) {
    register_three_backends();
    // With different prefix boundaries on the same tokens, hash may differ
    std::vector<int32_t> tokens(200, 42);

    auto result1 = router_->route_request(tokens, "", 0);
    auto result2 = router_->route_request(tokens, "", 50);

    EXPECT_TRUE(result1.backend_id.has_value());
    EXPECT_TRUE(result2.backend_id.has_value());
    // The backends MAY differ depending on hash — just verify both succeed
}

// =============================================================================
// 11. BackendRequestGuard
// =============================================================================

TEST_F(RouterServiceTest, GuardActivatesForRegisteredBackend) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    BackendRequestGuard guard(1);
    EXPECT_TRUE(guard.is_active());
    EXPECT_EQ(guard.backend_id(), 1);

    EXPECT_EQ(get_backend_load(1), 1u);
}

TEST_F(RouterServiceTest, GuardDecrementsOnDestruction) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    {
        BackendRequestGuard guard(1);
        EXPECT_EQ(get_backend_load(1), 1u);
    }
    EXPECT_EQ(get_backend_load(1), 0u);
}

TEST_F(RouterServiceTest, GuardInactiveForUnknownBackend) {
    BackendRequestGuard guard(999);
    EXPECT_FALSE(guard.is_active());
}

TEST_F(RouterServiceTest, GuardMoveTransfersOwnership) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    BackendRequestGuard guard1(1);
    EXPECT_EQ(get_backend_load(1), 1u);

    BackendRequestGuard guard2(std::move(guard1));
    EXPECT_FALSE(guard1.is_active());
    EXPECT_TRUE(guard2.is_active());
    EXPECT_EQ(get_backend_load(1), 1u);  // Still 1, not 2
}

TEST_F(RouterServiceTest, MultipleGuardsSameBackend) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    BackendRequestGuard g1(1);
    BackendRequestGuard g2(1);
    BackendRequestGuard g3(1);
    EXPECT_EQ(get_backend_load(1), 3u);
}

// =============================================================================
// 12. Load Tracking Helpers
// =============================================================================

TEST_F(RouterServiceTest, GetBackendLoadReturnsZeroForUnknown) {
    EXPECT_EQ(get_backend_load(999), 0u);
}

// Observe-only GPU-count accessor backing the backend_gpu_count gauge.
// Unlike get_backend_load (0 for unknown), this returns the 1.0 default so a
// shard missing the backend can't drag down the gauge's min/max aggregation.
TEST_F(RouterServiceTest, GetBackendGpuCountDefaultsToOneForUnknown) {
    EXPECT_DOUBLE_EQ(get_backend_gpu_count(999), 1.0);
}

TEST_F(RouterServiceTest, GetBackendGpuCountDefaultsToOneForRegisteredUnset) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    EXPECT_DOUBLE_EQ(get_backend_gpu_count(1), 1.0);
}

TEST_F(RouterServiceTest, GetBackendGpuCountReflectsSetter) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    RouterService::set_backend_gpu_count_for_testing(1, 8.0);   // tensor-parallel
    RouterService::set_backend_gpu_count_for_testing(2, 0.5);   // MIG slice

    EXPECT_DOUBLE_EQ(get_backend_gpu_count(1), 8.0);
    EXPECT_DOUBLE_EQ(get_backend_gpu_count(2), 0.5);
}

// Observe-only GPU-tier accessor: resolves backend_id -> hardware label. Unlike
// the gpu_count gauge (1.0 default), an unregistered or tier-less backend reads
// back as "" — there is no numeric series to skew, so empty is the honest "no
// label" value.
TEST_F(RouterServiceTest, GetBackendGpuTierEmptyForUnknown) {
    EXPECT_EQ(get_backend_gpu_tier(999), "");
}

TEST_F(RouterServiceTest, GetBackendGpuTierEmptyForRegisteredUnset) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    EXPECT_EQ(get_backend_gpu_tier(1), "");
}

TEST_F(RouterServiceTest, GetBackendGpuTierReflectsSetter) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    RouterService::set_backend_gpu_tier_for_testing(1, "h100");
    RouterService::set_backend_gpu_tier_for_testing(2, "a10g");

    EXPECT_EQ(get_backend_gpu_tier(1), "h100");
    EXPECT_EQ(get_backend_gpu_tier(2), "a10g");
}

TEST_F(RouterServiceTest, GetLeastLoadedBackend) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    // Backend 1 has 2 in-flight, backend 2 has 0
    BackendRequestGuard g1a(1);
    BackendRequestGuard g1b(1);

    auto [id, load] = get_least_loaded_backend({1, 2});
    EXPECT_EQ(id, 2);
    EXPECT_EQ(load, 0u);
}

TEST_F(RouterServiceTest, GetLeastLoadedSkipsDraining) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
    RouterService::set_backend_draining_for_testing(2);

    auto [id, load] = get_least_loaded_backend({1, 2});
    EXPECT_EQ(id, 1);
}

TEST_F(RouterServiceTest, GetLeastLoadedSkipsDead) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
    RouterService::mark_backend_dead_for_testing(2);

    auto [id, load] = get_least_loaded_backend({1, 2});
    EXPECT_EQ(id, 1);
}

TEST_F(RouterServiceTest, GetLeastLoadedEmptyCandidates) {
    auto [id, load] = get_least_loaded_backend({});
    EXPECT_EQ(id, 0);
    EXPECT_EQ(load, UINT64_MAX);
}

// =============================================================================
// 13. Constructor Variants
// =============================================================================

TEST_F(RouterServiceTest, DefaultConstructor) {
    // Destroy existing router first to avoid metric name collision
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    RouterService router;

    auto ids = router.get_all_backend_ids();
    EXPECT_TRUE(ids.empty());
}

TEST_F(RouterServiceTest, ConstructWithDisabledCluster) {
    ClusterConfig cluster_cfg;
    cluster_cfg.enabled = false;

    // Destroy existing router first to avoid metric name collision
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    RouterService router(cfg_, cluster_cfg);

    EXPECT_EQ(router.gossip_service(), nullptr);
}

// =============================================================================
// 14. Configuration Hot-Reload (via test reset)
// =============================================================================

TEST_F(RouterServiceTest, ConfigChangeViaReset) {
    RoutingConfig new_cfg = cfg_;
    new_cfg.routing_mode = RoutingConfig::RoutingMode::RANDOM;
    recreate_router(new_cfg);

    auto result = router_->route_request({1, 2, 3});
    EXPECT_EQ(result.routing_mode, "random");
}

// =============================================================================
// 15. Tree Dump API
// =============================================================================

TEST_F(RouterServiceTest, TreeDumpEmptyTree) {
    auto dump = router_->get_tree_dump();
    EXPECT_FALSE(dump.backend.has_value());
}

TEST_F(RouterServiceTest, TreeDumpWithPrefixNotFound) {
    auto dump = router_->get_tree_dump_with_prefix({1, 2, 3});
    EXPECT_FALSE(dump.has_value());
}

TEST_F(RouterServiceTest, TreeDumpReflectsRoutes) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2, 3}, 1);

    auto dump = router_->get_tree_dump();
    EXPECT_TRUE(dump.backend.has_value() || !dump.children.empty());
}

// =============================================================================
// 16. Edge Cases
// =============================================================================

TEST_F(RouterServiceTest, EmptyTokenVector) {
    register_two_backends();
    auto result = router_->route_request({});
    // Empty tokens: prefix mode returns first live backend or error
    EXPECT_TRUE(result.backend_id.has_value() || !result.error_message.empty());
}

TEST_F(RouterServiceTest, LargeTokenVector) {
    register_two_backends();
    std::vector<int32_t> tokens(10000, 42);
    auto result = router_->route_request(tokens);
    EXPECT_TRUE(result.backend_id.has_value());
}

TEST_F(RouterServiceTest, SingleTokenVector) {
    register_two_backends();
    auto result = router_->route_request({42});
    EXPECT_TRUE(result.backend_id.has_value());
}

TEST_F(RouterServiceTest, ResetWithNullConfigClearsState) {
    register_two_backends();
    RouterService::insert_route_for_testing({1, 2}, 1);

    RouterService::reset_shard_state_for_testing(nullptr);
    auto ids = router_->get_all_backend_ids();
    EXPECT_TRUE(ids.empty());
}

TEST_F(RouterServiceTest, MultipleResetsAreIdempotent) {
    RouterService::reset_shard_state_for_testing(&cfg_);
    RouterService::reset_shard_state_for_testing(&cfg_);
    RouterService::reset_shard_state_for_testing(nullptr);
    RouterService::reset_shard_state_for_testing(&cfg_);

    auto ids = router_->get_all_backend_ids();
    EXPECT_TRUE(ids.empty());
}

// =============================================================================
// 17. Callback Registration
// =============================================================================

TEST_F(RouterServiceTest, SetCircuitCleanupCallback) {
    bool called = false;
    RouterService::set_circuit_cleanup_callback([&called](BackendId) {
        called = true;
    });
    EXPECT_FALSE(called);
}

TEST_F(RouterServiceTest, SetPoolCleanupCallback) {
    bool called = false;
    router_->set_pool_cleanup_callback([&called](seastar::socket_address) {
        called = true;
    });
    EXPECT_FALSE(called);
}

// =============================================================================
// 18. RoutingConfig Helpers
// =============================================================================

TEST(RoutingConfigTest, ModeHelpers) {
    RoutingConfig cfg;

    cfg.routing_mode = RoutingConfig::RoutingMode::PREFIX;
    EXPECT_TRUE(cfg.is_prefix_mode());
    EXPECT_FALSE(cfg.is_hash_mode());
    EXPECT_FALSE(cfg.is_random_mode());
    EXPECT_TRUE(cfg.uses_art());
    EXPECT_TRUE(cfg.should_learn_routes());

    cfg.routing_mode = RoutingConfig::RoutingMode::HASH;
    EXPECT_FALSE(cfg.is_prefix_mode());
    EXPECT_TRUE(cfg.is_hash_mode());
    EXPECT_FALSE(cfg.uses_art());
    EXPECT_FALSE(cfg.should_learn_routes());

    cfg.routing_mode = RoutingConfig::RoutingMode::RANDOM;
    EXPECT_TRUE(cfg.is_random_mode());
    EXPECT_FALSE(cfg.is_least_loaded_mode());
    EXPECT_FALSE(cfg.uses_art());
    EXPECT_FALSE(cfg.should_learn_routes());

    cfg.routing_mode = RoutingConfig::RoutingMode::LEAST_LOADED;
    EXPECT_TRUE(cfg.is_least_loaded_mode());
    EXPECT_FALSE(cfg.is_prefix_mode());
    EXPECT_FALSE(cfg.is_hash_mode());
    EXPECT_FALSE(cfg.is_random_mode());
    EXPECT_FALSE(cfg.uses_art());
    EXPECT_FALSE(cfg.should_learn_routes());
}

TEST(RoutingConfigTest, DefaultValues) {
    RoutingConfig cfg;
    EXPECT_EQ(cfg.max_routes, 100000u);
    EXPECT_EQ(cfg.ttl_seconds.count(), 3600);
    EXPECT_EQ(cfg.prefix_token_length, 128u);
    EXPECT_EQ(cfg.block_alignment, 16u);
    EXPECT_TRUE(cfg.is_prefix_mode());
    EXPECT_EQ(cfg.hash_strategy, RoutingConfig::HashStrategy::BOUNDED_LOAD);
    EXPECT_DOUBLE_EQ(cfg.bounded_load_epsilon, 1.0);   // 2026-10-05: was 0.25 (see config_schema.hpp)
    EXPECT_EQ(cfg.p2c_load_bias, 2u);
    EXPECT_TRUE(cfg.cross_shard_load_sync);              // 2026-10-05: node-local in-flight signal on
    EXPECT_DOUBLE_EQ(cfg.gpu_load_weight, 0.0);          // 2026-10-05: scraped score out of the divert signal
    EXPECT_DOUBLE_EQ(cfg.capacity_headroom_weight, 0.0);
}

// =============================================================================
// 19. RouteResult Structure
// =============================================================================

TEST(RouteResultTest, DefaultConstruction) {
    RouteResult r;
    EXPECT_FALSE(r.backend_id.has_value());
    EXPECT_TRUE(r.routing_mode.empty());
    EXPECT_FALSE(r.cache_hit);
    EXPECT_TRUE(r.error_message.empty());
}

// =============================================================================
// 20. BackendState Structure
// =============================================================================

TEST(BackendStateTest, FieldAssignment) {
    RouterService::BackendState bs{};
    bs.id = 1;
    bs.address = "10.0.0.1";
    bs.port = 8080;
    bs.weight = 100;
    bs.priority = 0;
    bs.is_draining = false;
    bs.is_dead = false;
    bs.drain_start_ms = 0;

    EXPECT_EQ(bs.id, 1);
    EXPECT_EQ(bs.port, 8080);
    EXPECT_FALSE(bs.is_draining);
}

// =============================================================================
// 21. Hash Strategy: Bounded-Load Consistent Hashing
// =============================================================================

class BoundedLoadTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        // Built-in load awareness (cap/probe) is gated on load_aware_routing.
        cfg_.load_aware_routing = true;
        cfg_.hash_strategy = RoutingConfig::HashStrategy::BOUNDED_LOAD;
        cfg_.bounded_load_epsilon = 0.25;

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }

    void register_four_backends() {
        RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
        RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
        RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));
        RouterService::register_backend_for_testing(4, make_addr("10.0.0.4", 8080));
    }
};

TEST_F(BoundedLoadTest, BasicRoutingWorks) {
    register_four_backends();
    std::vector<int32_t> tokens = {100, 200, 300, 400, 500};

    auto result = router_->route_request(tokens);
    EXPECT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.routing_mode, "prefix");
}

TEST_F(BoundedLoadTest, DeterministicWhenUnloaded) {
    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Without load, same tokens should hash to same backend
    auto first = router_->get_backend_for_prefix(tokens);
    auto second = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(first.backend_id.has_value());
    ASSERT_TRUE(second.backend_id.has_value());
    EXPECT_EQ(first.backend_id.value(), second.backend_id.value());
}

TEST_F(BoundedLoadTest, DivertsWhenOverCapacity) {
    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Find which backend the hash prefers
    auto preferred = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(preferred.backend_id.has_value());
    BackendId preferred_id = preferred.backend_id.value();

    // Load that backend heavily (create guards that increment active_requests)
    // With 4 backends, 0 load avg, cap = max(1, ceil(0 * 1.25)) = 1
    // So even 1 in-flight should trigger probing
    BackendRequestGuard g1(preferred_id);
    BackendRequestGuard g2(preferred_id);
    BackendRequestGuard g3(preferred_id);

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    // With 3 in-flight on preferred and 0 on others, avg=0.75, cap=max(1, ceil(0.75*1.25))=1
    // preferred has 3 >= 1, so it should divert
    EXPECT_NE(result.backend_id.value(), preferred_id);
}

TEST_F(BoundedLoadTest, SpreadLoadAcrossBackends) {
    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Simulate 20 concurrent requests all with same prefix.
    // Bounded-load should spread them across backends, not pile on one.
    std::vector<BackendRequestGuard> guards;
    std::map<BackendId, int> counts;

    for (int i = 0; i < 20; ++i) {
        auto result = router_->get_backend_for_prefix(tokens);
        ASSERT_TRUE(result.backend_id.has_value());
        BackendId id = result.backend_id.value();
        counts[id]++;
        guards.emplace_back(id);
    }

    // With 4 backends and 20 requests, ideal distribution is 5 each.
    // With epsilon=0.25, cap = ceil(avg * 1.25).
    // No single backend should have more than ~40% of requests.
    for (auto& [id, count] : counts) {
        EXPECT_LE(count, 8) << "Backend " << id << " has " << count
                            << "/20 requests — bounded-load should prevent this";
    }

    // Should use at least 3 of 4 backends
    EXPECT_GE(counts.size(), 3u) << "Bounded-load should spread across most backends";
}

TEST_F(BoundedLoadTest, ARTHitRespectedWhenUnderCap) {
    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Insert ART route to backend 3
    RouterService::insert_route_for_testing(tokens, 3);

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);
    EXPECT_TRUE(result.art_hit);
}

TEST_F(BoundedLoadTest, ARTHitOverriddenWhenOverCap) {
    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Insert ART route to backend 3
    RouterService::insert_route_for_testing(tokens, 3);

    // Load backend 3 heavily
    BackendRequestGuard g1(3);
    BackendRequestGuard g2(3);
    BackendRequestGuard g3(3);
    BackendRequestGuard g4(3);

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    // Backend 3 has 4 in-flight, avg=1.0, cap=max(1, ceil(1.0*1.25))=2
    // 4 >= 2, so bounded-load should divert
    EXPECT_NE(result.backend_id.value(), 3)
        << "Bounded-load should override ART hit when backend is over cap";
}

// ---- load_aware_routing=false disables built-in bounded-load awareness ----
//
// These tests pin the semantics introduced when bounded_load_select and the
// Step 3 ART re-check were gated on load_aware_routing: with the flag off,
// BOUNDED_LOAD must behave like pure jump-hash (no cap/probe, no ART override).

TEST_F(BoundedLoadTest, NoDivertWhenLoadAwareDisabled) {
    cfg_.load_aware_routing = false;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    auto preferred = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(preferred.backend_id.has_value());
    BackendId primary = preferred.backend_id.value();

    // Load the primary heavily — with LA enabled this would trigger probing.
    BackendRequestGuard g1(primary);
    BackendRequestGuard g2(primary);
    BackendRequestGuard g3(primary);

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), primary)
        << "With load_aware_routing=false, bounded-load should stay on the primary "
           "regardless of load (pure jump-hash behavior)";
}

TEST_F(BoundedLoadTest, NoARTOverrideWhenLoadAwareDisabled) {
    cfg_.load_aware_routing = false;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    RouterService::insert_route_for_testing(tokens, 3);

    // Overload backend 3 — with LA enabled, Step 3 would re-check the cap and
    // divert away from the ART hit. With LA disabled, the ART hit must stick.
    BackendRequestGuard g1(3);
    BackendRequestGuard g2(3);
    BackendRequestGuard g3(3);
    BackendRequestGuard g4(3);

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3)
        << "With load_aware_routing=false, Step 3 ART re-check is a no-op — "
           "the ART hit must be respected even when the backend is over cap";
    EXPECT_TRUE(result.art_hit);
}

// ---- least-loaded diversion (fitted-suite finding, 2026-10-02) ----
//
// An over-cap primary diverts to the LEAST-LOADED live candidate, not to the
// first under-cap bucket in jump-probe order. The former rule pushed load away
// from hot anchors but never pulled it toward the coldest backend, leaving one
// backend 35-45% below the fleet mean in every fitted-suite prefix arm.

TEST_F(BoundedLoadTest, OverCapPrimaryDivertsToColdestBackend) {
    register_four_backends();
    std::vector<int32_t> tokens = {71, 72, 73, 74, 75};

    // Discover the primary hash bucket while the fleet is idle.
    auto idle = router_->get_backend_for_prefix(tokens, "ll-probe");
    ASSERT_TRUE(idle.backend_id.has_value());
    const BackendId primary = idle.backend_id.value();
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 0u);

    // Loads: primary 6, two peers 2 each, one peer 0. avg = 2.5,
    // cap = ceil(2.5 * 1.25) = 4; 6 >= 4 forfeits the primary. Both warm peers
    // are under cap, so the first-under-cap rule could have landed on either;
    // least-loaded must land on the idle one.
    std::vector<BackendId> peers;
    for (BackendId id = 1; id <= 4; ++id) {
        if (id != primary) peers.push_back(id);
    }
    const BackendId coldest = peers[2];
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 6; ++i) guards.emplace_back(primary);
    for (int i = 0; i < 2; ++i) guards.emplace_back(peers[0]);
    for (int i = 0; i < 2; ++i) guards.emplace_back(peers[1]);

    auto result = router_->get_backend_for_prefix(tokens, "ll-divert");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), coldest)
        << "primary=" << primary << " must divert to the idle backend, not the "
           "first under-cap probe";
    EXPECT_FALSE(result.art_hit);
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 1u);
}

TEST_F(BoundedLoadTest, UnderCapPrimaryKeepsAffinityEvenWithColderPeer) {
    // No pull rule: while the primary is under cap, a colder peer does not
    // attract the request. Affinity only breaks at the cap.
    register_four_backends();
    std::vector<int32_t> tokens = {81, 82, 83, 84, 85};

    auto idle = router_->get_backend_for_prefix(tokens, "keep-probe");
    ASSERT_TRUE(idle.backend_id.has_value());
    const BackendId primary = idle.backend_id.value();

    // Loads: primary 1, two peers 2 each, one peer 0. avg = 1.25,
    // cap = ceil(1.25 * 1.25) = 2; 1 < 2 keeps the primary although a peer
    // sits at 0.
    std::vector<BackendId> peers;
    for (BackendId id = 1; id <= 4; ++id) {
        if (id != primary) peers.push_back(id);
    }
    std::vector<BackendRequestGuard> guards;
    guards.emplace_back(primary);
    for (int i = 0; i < 2; ++i) guards.emplace_back(peers[0]);
    for (int i = 0; i < 2; ++i) guards.emplace_back(peers[1]);

    auto result = router_->get_backend_for_prefix(tokens, "keep");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), primary);
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 0u);
}

TEST_F(BoundedLoadTest, UniformSaturationStaysOnPrimaryWithoutCountingDivert) {
    // epsilon 0 makes cap == avg, so a uniformly loaded fleet puts every
    // backend at cap. Nothing is colder than the primary: stay put, and do
    // not count a divert that did not happen.
    cfg_.bounded_load_epsilon = 0.0;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();
    std::vector<int32_t> tokens = {91, 92, 93, 94, 95};

    auto idle = router_->get_backend_for_prefix(tokens, "sat-probe");
    ASSERT_TRUE(idle.backend_id.has_value());
    const BackendId primary = idle.backend_id.value();

    std::vector<BackendRequestGuard> guards;
    for (BackendId id = 1; id <= 4; ++id) {
        guards.emplace_back(id);
        guards.emplace_back(id);
    }

    auto result = router_->get_backend_for_prefix(tokens, "sat");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), primary);
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 0u);
}

TEST_F(BoundedLoadTest, ArtHitOverAllowanceDivertsToColdestBackend) {
    // Same rule on the ART-hit path, which goes through the scorer: the
    // under-allowance candidates tie on score and the least-loaded key wins
    // ahead of probe rank.
    register_four_backends();
    std::vector<int32_t> tokens = {101, 102, 103, 104, 105};
    RouterService::insert_route_for_testing(tokens, 1);

    // Loads [1:6, 2:2, 3:2, 4:0]: allowance = cap - 1 = 3; 6 > 3 forfeits the
    // warm route; backend 4 is the coldest under-allowance candidate.
    std::vector<BackendRequestGuard> guards;
    for (int i = 0; i < 6; ++i) guards.emplace_back(1);
    for (int i = 0; i < 2; ++i) guards.emplace_back(2);
    for (int i = 0; i < 2; ++i) guards.emplace_back(3);

    auto result = router_->route_request(tokens, "art-coldest");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 4);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.original_selected, 1) << "load diverts are transient, never learned";
    EXPECT_EQ(RouterService::load_aware_fallbacks_for_testing(), 1u);
}

// ---- cache-miss placement: least_loaded (fitted-suite leg A, 2026-10-02) ----
//
// Pure affinity regressed P99 by 8-12% with zero diverts because hash placement
// is balls-into-bins (16 prefixes over 8 backends: one backend at 23% of
// requests, one at 0.6%). miss_placement=least_loaded places a NEW prefix on
// the candidate with the fewest learned routes, then the lowest load, then
// jump-probe order. Hits and the default (hash) placement are unchanged.

TEST_F(BoundedLoadTest, DefaultMissPlacementIsLeastLoaded) {
    // 2026-10-05: was HASH. See the MissPlacement comment in config_schema.hpp.
    EXPECT_EQ(RoutingConfig{}.miss_placement, RoutingConfig::MissPlacement::LEAST_LOADED);
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementSpreadsNewPrefixesEvenly) {
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    // Eight distinct prefixes, each learned where it was placed (as the
    // HttpController does on response). Balls-into-bins by hash would leave
    // some backend with 0 and some with 3-4; least-loaded gives 2 each.
    std::vector<int> placed(5, 0);
    for (int p = 0; p < 8; ++p) {
        std::vector<int32_t> tokens = {1000 + p * 10, 1001 + p * 10, 1002 + p * 10, 1003 + p * 10};
        auto r = router_->get_backend_for_prefix(tokens, "place-" + std::to_string(p));
        ASSERT_TRUE(r.backend_id.has_value());
        EXPECT_FALSE(r.art_hit);
        RouterService::insert_route_for_testing(tokens, *r.backend_id);
        placed[static_cast<size_t>(*r.backend_id)]++;
    }
    for (BackendId id = 1; id <= 4; ++id) {
        EXPECT_EQ(placed[static_cast<size_t>(id)], 2)
            << "backend " << id << " should anchor exactly 2 of 8 prefixes";
    }
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementWeighsRoutesByTokens) {
    // The first placement run (2026-10-03) balanced route COUNTS, and ~70
    // short one-off prompts outvoted the 16 long shared prefixes. Placement
    // must weigh routes by key length: a backend holding one 64-token route
    // is fuller than one holding eight 4-token routes.
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    std::vector<int32_t> long_route(64);
    for (int i = 0; i < 64; ++i) long_route[static_cast<size_t>(i)] = 5000 + i;
    RouterService::insert_route_for_testing(long_route, 1);          // b1: 1 route, 64 tokens
    for (int p = 0; p < 8; ++p) {
        std::vector<int32_t> t = {6000 + p * 10, 6001 + p * 10, 6002 + p * 10, 6003 + p * 10};
        RouterService::insert_route_for_testing(t, 2);              // b2: 8 routes, 32 tokens
    }

    std::vector<int32_t> fresh = {7001, 7002, 7003, 7004};
    auto r = router_->get_backend_for_prefix(fresh, "place-tokens");
    ASSERT_TRUE(r.backend_id.has_value());
    EXPECT_EQ(*r.backend_id, 2) << "fewer route tokens wins over fewer routes";
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementBreaksRouteTiesByLoadThenProbeOrder) {
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    // No learned routes anywhere (all tie at 0); in-flight loads [2, 2, 1, 0]
    // -> the idle backend 4 takes the new prefix regardless of its hash bucket.
    std::vector<BackendRequestGuard> guards;
    guards.emplace_back(1); guards.emplace_back(1);
    guards.emplace_back(2); guards.emplace_back(2);
    guards.emplace_back(3);
    std::vector<int32_t> tokens = {2001, 2002, 2003, 2004};
    auto r = router_->get_backend_for_prefix(tokens, "place-load");
    ASSERT_TRUE(r.backend_id.has_value());
    EXPECT_EQ(*r.backend_id, 4);

    // Everything tied (no routes, no load): placement is deterministic for a
    // given prefix, so the same prefix asked twice lands on the same backend.
    guards.clear();
    std::vector<int32_t> other = {2101, 2102, 2103, 2104};
    auto a = router_->get_backend_for_prefix(other, "tie-a");
    auto b = router_->get_backend_for_prefix(other, "tie-b");
    ASSERT_TRUE(a.backend_id.has_value() && b.backend_id.has_value());
    EXPECT_EQ(*a.backend_id, *b.backend_id);
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementLeavesArtHitsAlone) {
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    // Backend 1 anchors the most routes by far; a learned prefix still goes
    // to it — placement only decides misses.
    std::vector<int32_t> warm = {3001, 3002, 3003, 3004};
    RouterService::insert_route_for_testing(warm, 1);
    for (int p = 0; p < 5; ++p) {
        std::vector<int32_t> t = {3100 + p * 10, 3101 + p * 10, 3102 + p * 10, 3103 + p * 10};
        RouterService::insert_route_for_testing(t, 1);
    }
    auto r = router_->get_backend_for_prefix(warm, "hit");
    ASSERT_TRUE(r.backend_id.has_value());
    EXPECT_EQ(*r.backend_id, 1);
    EXPECT_TRUE(r.art_hit);
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementConvergesConflictingGossipRoutes) {
    // Two nodes placed the same new prefix on different backends; each gossips
    // its LOCAL route. Under least_loaded the receiver moves to the lower id
    // instead of refusing, so the cluster converges and the prefix is warm on
    // exactly one backend.
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    std::vector<int32_t> tokens = {8001, 8002, 8003, 8004};
    RouterService::insert_route_for_testing(tokens, 3);            // our LOCAL placement
    RouterService::learn_remote_route_for_testing(tokens, 2);      // peer placed it lower
    EXPECT_EQ(RouterService::lookup_backend_for_testing(tokens).value_or(0), 2);
    EXPECT_EQ(RouterService::remote_routes_converged_for_testing(), 1u);

    RouterService::learn_remote_route_for_testing(tokens, 4);      // another peer, higher id
    EXPECT_EQ(RouterService::lookup_backend_for_testing(tokens).value_or(0), 2);
    EXPECT_EQ(RouterService::remote_routes_trust_refused_for_testing(), 1u);
    EXPECT_EQ(RouterService::remote_routes_converged_for_testing(), 1u);
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementLocalLearnYieldsToLowerGossipedRoute) {
    // The eager learn is buffered at placement and lands ~20 ms later; if a
    // peer's lower-id route arrived by gossip in between, the flush must not
    // move the prefix back (placement v3, 2026-10-03: the flush used plain
    // latest-wins, converged stayed 0 and ~220 announcements per node were
    // refused). The losing learn is dropped from the batch so it is never
    // fanned out or gossiped.
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    std::vector<int32_t> tokens = {8301, 8302, 8303, 8304};
    RouterService::learn_remote_route_for_testing(tokens, 2);   // peer placed it first
    RouterService::learn_route_for_testing(tokens, 3);          // our late local flush
    EXPECT_EQ(RouterService::lookup_backend_for_testing(tokens).value_or(0), 2);
    EXPECT_EQ(RouterService::local_routes_converged_for_testing(), 1u);

    RouterService::learn_route_for_testing(tokens, 1);          // a lower id still wins
    EXPECT_EQ(RouterService::lookup_backend_for_testing(tokens).value_or(0), 1);
    EXPECT_EQ(RouterService::local_routes_converged_for_testing(), 1u);
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementKeepsSubAlignmentLearnsInTheBatch) {
    // A learn shorter than block_alignment stores nothing (plain insert() and
    // insert_if_trusted() both refuse it), but under hash placement it still
    // rode the batch to the other shards and over gossip. The least-loaded
    // flush must not read that refusal as a convergence yield: the counter
    // stays at zero and nothing is dropped. (Caught by the mock-cluster
    // integration suite, whose prompts are shorter than one 16-token block:
    // router_cluster_sync_sent stayed at 0, 2026-10-05.)
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    cfg_.block_alignment = 16;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    std::vector<int32_t> tokens = {8501, 8502, 8503, 8504, 8505};  // 5 < 16: aligned length 0
    RouterService::learn_route_for_testing(tokens, 2);
    EXPECT_EQ(RouterService::local_routes_converged_for_testing(), 0u);
    EXPECT_FALSE(RouterService::lookup_backend_for_testing(tokens).has_value());
}

// A system prompt shorter than one 16-token block cannot be stored as a route.
// Up to 2.5.0 it was still used as the key, so such a conversation was never
// remembered and every turn was placed as a new prompt.

TEST_F(BoundedLoadTest, SharedPrefixShorterThanABlockIsIgnoredForPlacement) {
    cfg_.block_alignment = 16;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    std::set<BackendId> used;
    for (int32_t c = 0; c < 64; ++c) {
        std::vector<int32_t> tokens = {1, 2, 3, 4, 5, 6};  // the same short system prompt
        for (int32_t i = 0; i < 60; ++i) tokens.push_back(1000 * (c + 1) + i);
        auto with_boundary = router_->route_request(tokens, "", 6);
        auto without = router_->route_request(tokens, "", 0);
        ASSERT_TRUE(with_boundary.backend_id.has_value());
        ASSERT_TRUE(without.backend_id.has_value());
        EXPECT_EQ(*with_boundary.backend_id, *without.backend_id) << "conversation " << c;
        used.insert(*with_boundary.backend_id);
    }
    // Keyed on the six shared tokens, all 64 went to one backend.
    EXPECT_GT(used.size(), 1u);
}

TEST_F(BoundedLoadTest, SharedPrefixOfOneBlockStillDecidesPlacement) {
    cfg_.block_alignment = 16;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    std::set<BackendId> used;
    for (int32_t c = 0; c < 64; ++c) {
        std::vector<int32_t> tokens;
        for (int32_t i = 1; i <= 16; ++i) tokens.push_back(i);  // the same system prompt
        for (int32_t i = 0; i < 60; ++i) tokens.push_back(1000 * (c + 1) + i);
        auto result = router_->route_request(tokens, "", 16);
        ASSERT_TRUE(result.backend_id.has_value());
        used.insert(*result.backend_id);
    }
    EXPECT_EQ(used.size(), 1u);
}

TEST_F(BoundedLoadTest, LearnIgnoresASharedPrefixShorterThanABlock) {
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    cfg_.block_alignment = 16;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    std::vector<int32_t> turn1;
    for (int32_t i = 0; i < 40; ++i) turn1.push_back(9000 + i);
    RouterService::insert_route_for_testing(turn1, 2);  // stored at 32 tokens

    // Learning looks for an existing route under the key it would store. With
    // the 6-token boundary as the key there is none, and it would buffer a route
    // that stores nothing. As in LeastLoadedPlacementDoesNotRelearnASettledPrefix,
    // the found route returns a ready future, so no reactor is needed.
    auto fut = router_->learn_route_global(turn1, 2, "short-prefix", 6);
    ASSERT_TRUE(fut.available());
    EXPECT_FALSE(fut.get());

    // Backend 2 now holds the most route tokens, so a turn placed as a new
    // prompt would go elsewhere. The next turn must find the route instead.
    std::vector<int32_t> turn2 = turn1;
    for (int32_t i = 0; i < 160; ++i) turn2.push_back(20000 + i);
    auto result = router_->route_request(turn2, "", 6);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(*result.backend_id, 2);
    EXPECT_TRUE(result.cache_hit);
    EXPECT_EQ(result.matched_prefix_depth, 128u);  // the default key, not 6
}

TEST_F(BoundedLoadTest, HashPlacementLocalLearnStillOverridesGossip) {
    // Hash placement: the flush is the plain insert it always was (a
    // node's own learn outranks a gossiped route, latest wins among LOCAL).
    cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();
    std::vector<int32_t> tokens = {8401, 8402, 8403, 8404};
    RouterService::learn_remote_route_for_testing(tokens, 2);
    RouterService::learn_route_for_testing(tokens, 3);
    EXPECT_EQ(RouterService::lookup_backend_for_testing(tokens).value_or(0), 3);
    EXPECT_EQ(RouterService::local_routes_converged_for_testing(), 0u);
}

TEST_F(BoundedLoadTest, LeastLoadedPlacementDoesNotRelearnASettledPrefix) {
    // A first-byte learn that disagrees with the settled (placed + converged)
    // backend is dropped while that backend is live, so a request dispatched
    // before convergence cannot re-open the conflict.
    cfg_.miss_placement = RoutingConfig::MissPlacement::LEAST_LOADED;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();

    std::vector<int32_t> tokens = {8201, 8202, 8203, 8204};
    RouterService::insert_route_for_testing(tokens, 2);   // settled
    // The guard short-circuits with a ready future (no buffering, no reactor
    // needed), so .get() is safe here. The dead-backend branch buffers through
    // the batch coroutine and is not exercised reactor-free.
    auto fut = router_->learn_route_global(tokens, 3, "late-learn", 0);
    ASSERT_TRUE(fut.available());
    EXPECT_FALSE(fut.get());
    EXPECT_EQ(RouterService::lookup_backend_for_testing(tokens).value_or(0), 2);
}

TEST_F(BoundedLoadTest, HashPlacementKeepsTrustLadderForGossipConflicts) {
    // Hash placement: a gossiped route for a different backend never
    // displaces this node's LOCAL route (invariant T7 unchanged).
    cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();
    std::vector<int32_t> tokens = {8101, 8102, 8103, 8104};
    RouterService::insert_route_for_testing(tokens, 3);
    RouterService::learn_remote_route_for_testing(tokens, 2);
    EXPECT_EQ(RouterService::lookup_backend_for_testing(tokens).value_or(0), 3);
    EXPECT_EQ(RouterService::remote_routes_trust_refused_for_testing(), 1u);
    EXPECT_EQ(RouterService::remote_routes_converged_for_testing(), 0u);
}

TEST_F(BoundedLoadTest, HashPlacementIgnoresRouteCounts) {
    // Hash mode: a backend holding every learned route still receives the
    // prefixes whose hash bucket it is. (Pin so the knob is a real A/B.)
    cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_four_backends();
    std::vector<int32_t> tokens = {4001, 4002, 4003, 4004};
    auto idle = router_->get_backend_for_prefix(tokens, "hash-probe");
    ASSERT_TRUE(idle.backend_id.has_value());
    const BackendId primary = *idle.backend_id;
    for (int p = 0; p < 6; ++p) {
        std::vector<int32_t> t = {4100 + p * 10, 4101 + p * 10, 4102 + p * 10, 4103 + p * 10};
        RouterService::insert_route_for_testing(t, primary);
    }
    auto again = router_->get_backend_for_prefix(tokens, "hash-again");
    ASSERT_TRUE(again.backend_id.has_value());
    EXPECT_EQ(*again.backend_id, primary);
    EXPECT_FALSE(again.art_hit);
}

// =============================================================================
// 22. Hash Strategy: Power of Two Choices (P2C)
// =============================================================================

class P2CTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        // Built-in load awareness (primary-vs-secondary bias) is gated on load_aware_routing.
        cfg_.load_aware_routing = true;
        cfg_.hash_strategy = RoutingConfig::HashStrategy::P2C;
        cfg_.p2c_load_bias = 2;

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }

    void register_four_backends() {
        RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
        RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
        RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));
        RouterService::register_backend_for_testing(4, make_addr("10.0.0.4", 8080));
    }
};

TEST_F(P2CTest, BasicRoutingWorks) {
    register_four_backends();
    std::vector<int32_t> tokens = {100, 200, 300, 400, 500};

    auto result = router_->route_request(tokens);
    EXPECT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.routing_mode, "prefix");
}

TEST_F(P2CTest, PrefersLessLoadedSecondary) {
    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Find primary backend
    auto preferred = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(preferred.backend_id.has_value());
    BackendId primary = preferred.backend_id.value();

    // Load the primary heavily (more than p2c_load_bias=2 above secondary)
    BackendRequestGuard g1(primary);
    BackendRequestGuard g2(primary);
    BackendRequestGuard g3(primary);
    BackendRequestGuard g4(primary);
    BackendRequestGuard g5(primary);

    // With primary at 5 and all others at 0, and bias=2:
    // s_load(0) + bias(2) < p_load(5) => true => switch to secondary
    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_NE(result.backend_id.value(), primary)
        << "P2C should switch to less-loaded secondary when primary is heavily loaded";
}

TEST_F(P2CTest, SticksWithPrimaryWhenLoadBalanced) {
    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Find primary backend
    auto preferred = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(preferred.backend_id.has_value());
    BackendId primary = preferred.backend_id.value();

    // Load primary with just 1 in-flight (bias=2, so s_load(0) + 2 < 1 is false)
    BackendRequestGuard g1(primary);

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), primary)
        << "P2C should stick with primary when load difference is within bias";
}

TEST_F(P2CTest, NoSecondarySwitchWhenLoadAwareDisabled) {
    // With load_aware_routing=false, p2c_select returns the primary without
    // reading the secondary's load — pure jump-hash behavior.
    cfg_.load_aware_routing = false;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_four_backends();
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    auto preferred = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(preferred.backend_id.has_value());
    BackendId primary = preferred.backend_id.value();

    // Heavily load the primary — with LA enabled this would trigger the
    // primary→secondary switch. With LA disabled it must stick.
    BackendRequestGuard g1(primary);
    BackendRequestGuard g2(primary);
    BackendRequestGuard g3(primary);
    BackendRequestGuard g4(primary);
    BackendRequestGuard g5(primary);

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), primary)
        << "With load_aware_routing=false, P2C should stay on the primary "
           "regardless of load (pure jump-hash behavior)";
}

// =============================================================================
// 23. Hash Strategy: Modular Hash (Benchmark Baseline)
// =============================================================================

class ModularHashTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        cfg_.load_aware_routing = false;
        cfg_.hash_strategy = RoutingConfig::HashStrategy::MODULAR;

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }
};

TEST_F(ModularHashTest, BasicRoutingWorks) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    std::vector<int32_t> tokens = {100, 200, 300, 400};
    auto result = router_->route_request(tokens);
    EXPECT_TRUE(result.backend_id.has_value());
}

TEST_F(ModularHashTest, DeterministicRouting) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));

    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};
    auto first = router_->get_backend_for_prefix(tokens);
    auto second = router_->get_backend_for_prefix(tokens);

    ASSERT_TRUE(first.backend_id.has_value());
    ASSERT_TRUE(second.backend_id.has_value());
    EXPECT_EQ(first.backend_id.value(), second.backend_id.value());
}

// =============================================================================
// 24. Hash Strategy: Jump (backward compatibility)
// =============================================================================

class JumpHashStrategyTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        cfg_.load_aware_routing = false;
        cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }
};

TEST_F(JumpHashStrategyTest, BackwardCompatible) {
    // JUMP strategy should behave identically to the original pre-strategy code
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));

    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    auto first = router_->get_backend_for_prefix(tokens);
    auto second = router_->get_backend_for_prefix(tokens);

    ASSERT_TRUE(first.backend_id.has_value());
    ASSERT_TRUE(second.backend_id.has_value());
    EXPECT_EQ(first.backend_id.value(), second.backend_id.value());
    EXPECT_FALSE(first.art_hit);
}

TEST_F(JumpHashStrategyTest, UsesLoadAwareLegacyPath) {
    // With JUMP strategy and load_aware_routing=true, should use median threshold
    cfg_.load_aware_routing = true;
    cfg_.load_imbalance_factor = 2.0;
    cfg_.load_imbalance_floor = 2;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
}

// =============================================================================
// 25. Hash Strategy Configuration
// =============================================================================

TEST(HashStrategyConfigTest, DefaultIsBoundedLoad) {
    RoutingConfig cfg;
    EXPECT_EQ(cfg.hash_strategy, RoutingConfig::HashStrategy::BOUNDED_LOAD);
}

TEST(HashStrategyConfigTest, EnumValues) {
    // Verify all enum values are distinct
    EXPECT_NE(static_cast<int>(RoutingConfig::HashStrategy::JUMP),
              static_cast<int>(RoutingConfig::HashStrategy::BOUNDED_LOAD));
    EXPECT_NE(static_cast<int>(RoutingConfig::HashStrategy::P2C),
              static_cast<int>(RoutingConfig::HashStrategy::MODULAR));
    EXPECT_NE(static_cast<int>(RoutingConfig::HashStrategy::BOUNDED_LOAD),
              static_cast<int>(RoutingConfig::HashStrategy::P2C));
}

// =============================================================================
// 26. Local Route Batching (PendingLocalRoute + Simulated Batch Application)
// =============================================================================
// Tests for the local route batching system introduced to eliminate per-request
// SMP storms. Actual async batch/flush/timer functions require a Seastar reactor,
// so we verify:
//   - PendingLocalRoute struct construction and move semantics
//   - Simulated batch application to the local tree (what apply_local_batch_to_tree does)
//   - Overwrite semantics when batches contain duplicate or conflicting prefixes
//   - Multi-depth route buffering observable via lookup

TEST_F(RouterServiceTest, PendingLocalRouteStructure) {
    PendingLocalRoute route;
    route.tokens = {10, 20, 30, 40, 50};
    route.backend = 7;

    EXPECT_EQ(route.tokens.size(), 5u);
    EXPECT_EQ(route.backend, 7);

    // Move semantics: vector should transfer ownership
    PendingLocalRoute moved = std::move(route);
    EXPECT_EQ(moved.tokens.size(), 5u);
    EXPECT_EQ(moved.backend, 7);
}

TEST_F(RouterServiceTest, SimulatedLocalBatchApplication) {
    // Simulate what apply_local_batch_to_tree() does: insert a batch of routes
    // into the local RadixTree and verify they're all findable via lookup.
    register_three_backends();

    // Simulate a batch of locally-learned routes
    std::vector<std::pair<std::vector<int32_t>, BackendId>> local_batch = {
        {{1, 2, 3, 4, 5}, 1},
        {{6, 7, 8, 9, 10}, 2},
        {{11, 12, 13, 14, 15}, 3},
        {{16, 17, 18, 19, 20}, 1},
        {{21, 22, 23, 24, 25}, 2},
    };

    for (const auto& [tokens, backend] : local_batch) {
        RouterService::insert_route_for_testing(tokens, backend);
    }

    EXPECT_EQ(RouterService::get_route_count_for_testing(), 5u);
    EXPECT_EQ(router_->lookup({1, 2, 3, 4, 5}).value(), 1);
    EXPECT_EQ(router_->lookup({6, 7, 8, 9, 10}).value(), 2);
    EXPECT_EQ(router_->lookup({11, 12, 13, 14, 15}).value(), 3);
    EXPECT_EQ(router_->lookup({16, 17, 18, 19, 20}).value(), 1);
    EXPECT_EQ(router_->lookup({21, 22, 23, 24, 25}).value(), 2);
}

TEST_F(RouterServiceTest, SimulatedBatchDeduplicationEffect) {
    // When the same prefix is inserted multiple times for the same backend,
    // the tree should contain only one route (the tree overwrites on same
    // prefix). This confirms that even without deduplicate_local_batch
    // pre-filtering, the tree stays compact.
    register_two_backends();

    // Insert the same route 5 times (simulating duplicates in a batch)
    for (int i = 0; i < 5; ++i) {
        RouterService::insert_route_for_testing({1, 2, 3, 4, 5}, 1);
    }

    // Tree should have exactly 1 route (same prefix overwrites)
    EXPECT_EQ(RouterService::get_route_count_for_testing(), 1u);
    EXPECT_EQ(router_->lookup({1, 2, 3, 4, 5}).value(), 1);
}

TEST_F(RouterServiceTest, BatchInsertionAllRoutesAccessible) {
    // insert_route_for_testing bypasses the eviction loop in
    // apply_local_batch_to_tree, so all routes survive regardless of
    // max_routes. Verify they're all accessible after batch-style insertion.
    register_two_backends();

    constexpr int COUNT = 8;
    for (int i = 0; i < COUNT; ++i) {
        RouterService::insert_route_for_testing({i * 100 + 1, i * 100 + 2, i * 100 + 3}, 1);
    }

    EXPECT_EQ(RouterService::get_route_count_for_testing(), static_cast<size_t>(COUNT));

    // Every route should be findable
    for (int i = 0; i < COUNT; ++i) {
        EXPECT_TRUE(router_->lookup({i * 100 + 1, i * 100 + 2, i * 100 + 3}).has_value());
    }
}

TEST_F(RouterServiceTest, BatchOverwriteUpdatesBackend) {
    // When a batch contains an older route for backend 1 followed by a
    // newer route for the same prefix on backend 2, the tree should
    // reflect the final (most recent) write for each prefix.
    register_two_backends();

    // First "batch": all on backend 1
    RouterService::insert_route_for_testing({1, 1, 1}, 1);
    RouterService::insert_route_for_testing({2, 2, 2}, 1);
    RouterService::insert_route_for_testing({3, 3, 3}, 1);

    // Second "batch": overwrite two of them to backend 2
    RouterService::insert_route_for_testing({1, 1, 1}, 2);
    RouterService::insert_route_for_testing({3, 3, 3}, 2);

    EXPECT_EQ(RouterService::get_route_count_for_testing(), 3u);

    // Overwritten routes reflect latest backend
    EXPECT_EQ(router_->lookup({1, 1, 1}).value(), 2);
    EXPECT_EQ(router_->lookup({2, 2, 2}).value(), 1);  // untouched
    EXPECT_EQ(router_->lookup({3, 3, 3}).value(), 2);
}

TEST_F(RouterServiceTest, SimulatedMultiDepthBatchBuffering) {
    // Simulate what learn_route_global_multi does: insert routes at multiple
    // prefix boundaries for the same token sequence. Each boundary creates a
    // separate route at a different prefix length.
    register_two_backends();

    // Full token sequence
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};

    // Simulate boundaries at positions 3, 6, and 10
    // This creates 3 routes with different prefix lengths
    std::vector<int32_t> prefix_3(tokens.begin(), tokens.begin() + 3);   // {10, 20, 30}
    std::vector<int32_t> prefix_6(tokens.begin(), tokens.begin() + 6);   // {10, 20, 30, 40, 50, 60}
    std::vector<int32_t> prefix_10(tokens.begin(), tokens.begin() + 10); // full sequence

    RouterService::insert_route_for_testing(prefix_3, 1);
    RouterService::insert_route_for_testing(prefix_6, 1);
    RouterService::insert_route_for_testing(prefix_10, 1);

    EXPECT_EQ(RouterService::get_route_count_for_testing(), 3u);

    // All three prefixes should resolve to the correct backend
    EXPECT_EQ(router_->lookup(prefix_3).value(), 1);
    EXPECT_EQ(router_->lookup(prefix_6).value(), 1);
    EXPECT_EQ(router_->lookup(prefix_10).value(), 1);
}

TEST_F(RouterServiceTest, SimulatedMultiDepthWithDifferentBackends) {
    // Multi-depth routes where different conversation depths route to
    // different backends (e.g., system message cached on backend 1,
    // but user turn cached on backend 2).
    register_two_backends();

    std::vector<int32_t> tokens = {10, 20, 30, 40, 50, 60, 70, 80};

    // Simulate: system prefix on backend 1, full conversation on backend 2
    std::vector<int32_t> system_prefix(tokens.begin(), tokens.begin() + 4);
    std::vector<int32_t> full_prefix(tokens.begin(), tokens.begin() + 8);

    RouterService::insert_route_for_testing(system_prefix, 1);
    RouterService::insert_route_for_testing(full_prefix, 2);

    EXPECT_EQ(RouterService::get_route_count_for_testing(), 2u);
    EXPECT_EQ(router_->lookup(system_prefix).value(), 1);
    EXPECT_EQ(router_->lookup(full_prefix).value(), 2);
}

TEST_F(RouterServiceTest, LargeBatchInsertionStressTest) {
    // Simulate a large batch (exceeding MAX_BATCH_SIZE) to verify the tree
    // handles many insertions correctly. In production, flush_local_route_batch
    // processes up to MAX_BATCH_SIZE routes per flush.
    register_three_backends();

    constexpr int BATCH_SIZE = 200;  // 2x MAX_BATCH_SIZE
    for (int i = 0; i < BATCH_SIZE; ++i) {
        BackendId backend = static_cast<BackendId>((i % 3) + 1);
        RouterService::insert_route_for_testing({i * 10 + 1, i * 10 + 2, i * 10 + 3}, backend);
    }

    EXPECT_EQ(RouterService::get_route_count_for_testing(), static_cast<size_t>(BATCH_SIZE));

    // Spot-check a few routes (backend = (i % 3) + 1)
    EXPECT_EQ(router_->lookup({1, 2, 3}).value(), 1);       // i=0: (0%3)+1 = 1
    EXPECT_EQ(router_->lookup({11, 12, 13}).value(), 2);     // i=1: (1%3)+1 = 2
    EXPECT_EQ(router_->lookup({21, 22, 23}).value(), 3);     // i=2: (2%3)+1 = 3
    EXPECT_EQ(router_->lookup({1991, 1992, 1993}).value(), 2); // i=199: (199%3)+1 = 2
}

// =============================================================================
// Cross-Shard Load Synchronization Tests
// =============================================================================
// Tests for the cross-shard load sync feature (BACKLOG 20.11).
// These test the shard-local logic: config propagation, get_backend_load()
// including cross-shard hints, and the effect on routing decisions.
// The actual periodic timer and SMP broadcast require a reactor; we test
// the data structures and merge logic via the testing helpers.

class CrossShardLoadSyncTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        cfg_.load_aware_routing = false;  // Control load-aware separately
        cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;
        // Enable cross-shard load sync
        cfg_.cross_shard_load_sync = true;
        cfg_.cross_shard_load_sync_interval = std::chrono::milliseconds(5);

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }
};

TEST_F(CrossShardLoadSyncTest, GetBackendLoadReturnsLocalOnlyWhenSyncDisabled) {
    // Disable cross-shard sync, verify get_backend_load returns only local
    cfg_.cross_shard_load_sync = false;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    BackendRequestGuard guard(1);
    EXPECT_EQ(get_backend_load(1), 1u);
}

TEST_F(CrossShardLoadSyncTest, GetBackendLoadIncludesCrossShardHints) {
    // This test verifies that when cross_shard_load_sync is enabled and
    // cross_shard_load has entries, get_backend_load() returns the sum.
    // Since we can't call apply_load_snapshot directly (it's static in the .cpp),
    // we test via the public interface: when cross_shard_load_sync is enabled
    // but no snapshots have been received, get_backend_load returns local only.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    BackendRequestGuard guard(1);
    // With sync enabled but no snapshots received, should still be local only
    EXPECT_EQ(get_backend_load(1), 1u);
}

TEST_F(CrossShardLoadSyncTest, ConfigPropagatedToShardState) {
    // Verify that the cross-shard sync config is properly stored.
    // If the config wasn't propagated, cross_shard_load_sync would be false
    // and get_backend_load would skip the cross-shard lookup entirely.
    // We verify this indirectly: with sync=true, the function attempts the
    // cross_shard_load lookup (even if empty); with sync=false, it doesn't.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));

    BackendRequestGuard guard(1);
    // Load should be 1 (local) + 0 (no cross-shard data yet) = 1
    EXPECT_EQ(get_backend_load(1), 1u);
}

TEST_F(CrossShardLoadSyncTest, LoadAwareRoutingWithCrossShardHints) {
    // Test that bounded-load hash strategy works correctly when cross_shard_load_sync is enabled.
    // The load values used by bounded_load_select come from get_backend_load(),
    // which now includes cross-shard hints when enabled.
    // Built-in bounded-load awareness is gated on load_aware_routing.
    cfg_.load_aware_routing = true;
    cfg_.hash_strategy = RoutingConfig::HashStrategy::BOUNDED_LOAD;
    cfg_.bounded_load_epsilon = 0.25;
    cfg_.cross_shard_load_sync = true;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));
    RouterService::register_backend_for_testing(3, make_addr("10.0.0.3", 8080));
    RouterService::register_backend_for_testing(4, make_addr("10.0.0.4", 8080));

    std::vector<int32_t> tokens = {1, 2, 3, 4, 5, 6, 7, 8};

    // With no load anywhere, routing should work normally
    auto result = router_->get_backend_for_prefix(tokens);
    ASSERT_TRUE(result.backend_id.has_value());
}

TEST_F(CrossShardLoadSyncTest, GetBackendLoadReturnsZeroForUnknownWithSync) {
    // Unknown backends should return 0 even with sync enabled
    EXPECT_EQ(get_backend_load(999), 0u);
}

TEST_F(CrossShardLoadSyncTest, MultipleGuardsWithSyncEnabled) {
    // Multiple guards should still correctly track local load with sync enabled
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    BackendRequestGuard g1(1);
    BackendRequestGuard g2(1);
    BackendRequestGuard g3(2);

    EXPECT_EQ(get_backend_load(1), 2u);
    EXPECT_EQ(get_backend_load(2), 1u);
}

TEST_F(CrossShardLoadSyncTest, LeastLoadedBackendWithSyncEnabled) {
    // get_least_loaded_backend should work correctly with sync enabled
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 8080));

    BackendRequestGuard g1(1);
    BackendRequestGuard g2(1);

    auto [id, load] = get_least_loaded_backend({1, 2});
    EXPECT_EQ(id, 2);
    EXPECT_EQ(load, 0u);
}

// =============================================================================
// Cost-Based Routing Tests
// =============================================================================
//
// Tests for per-backend cost budget tracking and cost-aware routing overlay.
// Exercises reserve/release/get cost budget functions and the Step 4 routing
// logic (small-request fast lane, large-request budget check).

class CostBasedRoutingTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        cfg_.load_aware_routing = false;  // Isolate cost routing from load routing
        cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;  // Deterministic

        // Cost routing config is now embedded in RoutingConfig
        cfg_.cost_routing.enabled = true;
        cfg_.cost_routing.max_cost_per_backend = 10000.0;
        cfg_.cost_routing.small_request_threshold = 500.0;
        cfg_.cost_routing.enable_fast_lane = true;
        cfg_.cost_routing.cost_imbalance_factor = 2.0;

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }

    void register_backends(int count) {
        for (int i = 1; i <= count; ++i) {
            std::string ip = "10.0.0." + std::to_string(i);
            RouterService::register_backend_for_testing(
                i, make_addr(ip.c_str(), 8080));
        }
    }
};

// ---------------------------------------------------------------------------
// reserve_cost_budget / release_cost_budget / get_backend_cost basics
// ---------------------------------------------------------------------------

TEST_F(CostBasedRoutingTest, ReserveCostBudgetIncrementsBackendCost) {
    register_backends(1);
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);

    EXPECT_TRUE(reserve_cost_budget(1, 1000.0));
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 1000.0);

    EXPECT_TRUE(reserve_cost_budget(1, 500.0));
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 1500.0);
}

TEST_F(CostBasedRoutingTest, ReleaseCostBudgetDecrementsBackendCost) {
    register_backends(1);
    reserve_cost_budget(1, 2000.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 2000.0);

    release_cost_budget(1, 800.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 1200.0);

    release_cost_budget(1, 1200.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
}

TEST_F(CostBasedRoutingTest, ReleaseClampsToZero) {
    register_backends(1);
    reserve_cost_budget(1, 100.0);
    // Release more than reserved — should clamp to zero, not go negative
    release_cost_budget(1, 200.0);
    EXPECT_GE(get_backend_cost(1), 0.0);
}

TEST_F(CostBasedRoutingTest, ReserveReturnsFalseWhenOverBudget) {
    register_backends(1);
    // Fill up to just under max
    reserve_cost_budget(1, 9500.0);
    // This would push over 10000 max — returns false but still adds (symmetric with release)
    EXPECT_FALSE(reserve_cost_budget(1, 600.0));
    // Cost IS added (always-add policy ensures symmetric reserve/release)
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 10100.0);
}

TEST_F(CostBasedRoutingTest, ReserveExactlyAtMaxSucceeds) {
    register_backends(1);
    // Exactly at max should succeed (not >)
    EXPECT_TRUE(reserve_cost_budget(1, 10000.0));
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 10000.0);
}

TEST_F(CostBasedRoutingTest, GetBackendCostReturnsZeroForUnknown) {
    EXPECT_DOUBLE_EQ(get_backend_cost(999), 0.0);
}

TEST_F(CostBasedRoutingTest, ReserveForUnknownBackendReturnsFalse) {
    EXPECT_FALSE(reserve_cost_budget(999, 100.0));
}

TEST_F(CostBasedRoutingTest, ReleaseForUnknownBackendIsNoOp) {
    // Should not crash
    release_cost_budget(999, 100.0);
}

TEST_F(CostBasedRoutingTest, ZeroCostReserveIsNoOp) {
    register_backends(1);
    EXPECT_TRUE(reserve_cost_budget(1, 0.0));
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
}

TEST_F(CostBasedRoutingTest, NegativeCostReserveIsNoOp) {
    register_backends(1);
    EXPECT_TRUE(reserve_cost_budget(1, -100.0));
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
}

// ---------------------------------------------------------------------------
// Cost-aware routing: fast lane (small request -> least-cost backend)
// ---------------------------------------------------------------------------

TEST_F(CostBasedRoutingTest, FastLaneRedirectsSmallRequestToLeastCostBackend) {
    register_backends(3);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    // Load up backend 1 and 2 with high cost, leave backend 3 empty
    reserve_cost_budget(1, 8000.0);
    reserve_cost_budget(2, 7000.0);
    // Backend 3: cost = 0 (least cost)

    // Insert ART route pointing to backend 1 (the expensive one)
    RouterService::insert_route_for_testing(tokens, 1);

    // Route a small request (cost 100 < threshold 500)
    auto result = router_->route_request(tokens, "test-fl", 0, 100.0);

    ASSERT_TRUE(result.backend_id.has_value());
    // Backend 1 cost (8000) > backend 3 cost (0) * imbalance_factor (2.0)
    // So fast lane should redirect to backend 3
    EXPECT_EQ(result.backend_id.value(), 3);
    EXPECT_TRUE(result.was_cost_redirect);
    EXPECT_TRUE(result.was_fast_lane);
}

TEST_F(CostBasedRoutingTest, FastLaneNoRedirectWhenCostsBalanced) {
    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    // Both backends have similar cost — no redirect needed
    reserve_cost_budget(1, 100.0);
    reserve_cost_budget(2, 80.0);

    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->route_request(tokens, "test-bal", 0, 50.0);
    ASSERT_TRUE(result.backend_id.has_value());
    // Backend 1 cost (100) < backend 2 cost (80) * 2.0 = 160 → no redirect
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_FALSE(result.was_cost_redirect);
    EXPECT_FALSE(result.was_fast_lane);
}

TEST_F(CostBasedRoutingTest, FastLaneDisabledWhenConfigOff) {
    cfg_.cost_routing.enable_fast_lane = false;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};
    reserve_cost_budget(1, 8000.0);  // Heavy load on backend 1

    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->route_request(tokens, "test-nofl", 0, 100.0);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.was_fast_lane);
}

// ---------------------------------------------------------------------------
// Cost-aware routing: large request budget check
// ---------------------------------------------------------------------------

TEST_F(CostBasedRoutingTest, LargeRequestRedirectsWhenBudgetExceeded) {
    register_backends(3);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    // Backend 1 nearly full, backends 2 and 3 have room
    reserve_cost_budget(1, 9000.0);
    reserve_cost_budget(2, 1000.0);
    reserve_cost_budget(3, 2000.0);

    RouterService::insert_route_for_testing(tokens, 1);

    // Large request (cost 2000 >= threshold 500, and 9000 + 2000 > 10000 max)
    auto result = router_->route_request(tokens, "test-lg", 0, 2000.0);

    ASSERT_TRUE(result.backend_id.has_value());
    // Backend 1 would exceed budget, should redirect to 2 or 3
    EXPECT_NE(result.backend_id.value(), 1);
    EXPECT_TRUE(result.was_cost_redirect);
    EXPECT_FALSE(result.was_fast_lane);  // Not fast lane — this is budget check
}

TEST_F(CostBasedRoutingTest, LargeRequestStaysWhenBudgetAvailable) {
    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    // Backend 1 has plenty of room
    reserve_cost_budget(1, 2000.0);

    RouterService::insert_route_for_testing(tokens, 1);

    // Large request that fits within budget (2000 + 3000 = 5000 < 10000)
    auto result = router_->route_request(tokens, "test-lgok", 0, 3000.0);

    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 1);
    EXPECT_FALSE(result.was_cost_redirect);
}

TEST_F(CostBasedRoutingTest, BestEffortWhenAllBudgetsExhausted) {
    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    // Both backends nearly full
    reserve_cost_budget(1, 9500.0);
    reserve_cost_budget(2, 9500.0);

    RouterService::insert_route_for_testing(tokens, 1);

    // Request that exceeds budget everywhere — should still route (best effort)
    auto result = router_->route_request(tokens, "test-exh", 0, 1000.0);

    ASSERT_TRUE(result.backend_id.has_value());
    // Route should succeed (advisory budget, never blocks)
}

// ---------------------------------------------------------------------------
// Cost budget reservation via routing
// ---------------------------------------------------------------------------

TEST_F(CostBasedRoutingTest, CostBudgetGuardReservesOnConstruction) {
    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    RouterService::insert_route_for_testing(tokens, 1);

    double cost = 750.0;
    auto result = router_->route_request(tokens, "test-res", 0, cost);

    ASSERT_TRUE(result.backend_id.has_value());
    BackendId routed_to = result.backend_id.value();

    // CostBudgetGuard reserves cost on the routed backend (mirrors http_controller usage)
    CostBudgetGuard guard(routed_to, cost);
    EXPECT_TRUE(guard.is_active());
    EXPECT_GE(get_backend_cost(routed_to), cost);
}

TEST_F(CostBasedRoutingTest, NoCostReservationWhenDisabled) {
    cfg_.cost_routing.enabled = false;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    RouterService::insert_route_for_testing(tokens, 1);

    router_->route_request(tokens, "test-dis", 0, 500.0);

    // No cost should be reserved when cost routing is disabled
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(2), 0.0);
}

TEST_F(CostBasedRoutingTest, NoCostReservationWhenZeroCost) {
    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    RouterService::insert_route_for_testing(tokens, 1);

    // estimated_cost = 0 should skip all cost routing logic
    router_->route_request(tokens, "test-zero", 0, 0.0);

    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(2), 0.0);
}

// ---------------------------------------------------------------------------
// RouteResult fields populated correctly
// ---------------------------------------------------------------------------

TEST_F(CostBasedRoutingTest, RouteResultCostFieldsDefaultWhenNoRedirect) {
    register_backends(2);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    RouterService::insert_route_for_testing(tokens, 1);

    // Small cost that doesn't trigger any redirect
    auto result = router_->route_request(tokens, "test-def", 0, 100.0);

    ASSERT_TRUE(result.backend_id.has_value());
    // backend_cost_at_decision should reflect the selected backend's cost
    // before this request was added (it was 0 since no prior requests)
    EXPECT_GE(result.backend_cost_at_decision, 0.0);
}

// ---------------------------------------------------------------------------
// Multiple sequential requests accumulate cost
// ---------------------------------------------------------------------------

TEST_F(CostBasedRoutingTest, SequentialGuardsAccumulateCost) {
    register_backends(2);

    // Simulate multiple in-flight requests via guards (mirrors http_controller)
    CostBudgetGuard g1(1, 1000.0);
    CostBudgetGuard g2(1, 1000.0);
    CostBudgetGuard g3(2, 1000.0);

    // Cost accumulates on both backends
    double total = get_backend_cost(1) + get_backend_cost(2);
    EXPECT_GE(total, 3000.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 2000.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(2), 1000.0);
}

TEST_F(CostBasedRoutingTest, GuardReleasesOnDestruction) {
    register_backends(1);

    {
        CostBudgetGuard guard(1, 500.0);
        EXPECT_DOUBLE_EQ(get_backend_cost(1), 500.0);
    }
    // Guard destroyed — cost released
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
}

TEST_F(CostBasedRoutingTest, GuardMoveTransfersOwnership) {
    register_backends(1);

    CostBudgetGuard g1(1, 300.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 300.0);

    CostBudgetGuard g2(std::move(g1));
    EXPECT_FALSE(g1.is_active());
    EXPECT_TRUE(g2.is_active());
    // Cost still 300, not doubled
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 300.0);
}

TEST_F(CostBasedRoutingTest, GuardInactiveWhenCostRoutingDisabled) {
    cfg_.cost_routing.enabled = false;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);
    register_backends(1);

    CostBudgetGuard guard(1, 500.0);
    EXPECT_FALSE(guard.is_active());
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
}

TEST_F(CostBasedRoutingTest, CostBudgetResetOnBackendUnregister) {
    register_backends(1);
    reserve_cost_budget(1, 5000.0);
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 5000.0);

    RouterService::unregister_backend_for_testing(1);
    // After unregister, backend is gone — cost should be 0 (unknown backend)
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 0.0);
}

// ---------------------------------------------------------------------------
// Effective Capacity: compression_ratio scales cost budget ceiling
// ---------------------------------------------------------------------------

TEST_F(CostBasedRoutingTest, ReserveBudgetScaledByCompressionRatio) {
    // Backend with 6x compression: effective max = 10000 * 6 = 60000
    RouterService::register_backend_for_testing(
        1, make_addr("10.0.0.1", 8080), 100, 0, true, 6.0);

    // 55000 is over flat 10000 but under effective 60000
    EXPECT_TRUE(reserve_cost_budget(1, 55000.0));
    EXPECT_DOUBLE_EQ(get_backend_cost(1), 55000.0);

    // 6000 more would push to 61000 > 60000 effective max
    EXPECT_FALSE(reserve_cost_budget(1, 6000.0));
}

TEST_F(CostBasedRoutingTest, ReserveBudgetDefaultCompressionIsFlat) {
    // Backend with default compression 1.0: effective max = 10000
    register_backends(1);

    reserve_cost_budget(1, 9500.0);
    // 600 more would push to 10100 > 10000
    EXPECT_FALSE(reserve_cost_budget(1, 600.0));
}

TEST_F(CostBasedRoutingTest, CostRedirectRespectsEffectiveCapacity) {
    // Backend 1: 6x compression (effective max = 60000)
    // Backend 2: no compression (effective max = 10000)
    RouterService::register_backend_for_testing(
        1, make_addr("10.0.0.1", 8080), 100, 0, true, 6.0);
    RouterService::register_backend_for_testing(
        2, make_addr("10.0.0.2", 8080), 100, 0, true, 1.0);

    // Load backend 1 to 50000 — over flat 10000 but well under effective 60000
    reserve_cost_budget(1, 50000.0);
    // Backend 2 is empty
    reserve_cost_budget(2, 0.0);

    // Route a request with estimated_cost=5000. Tokens hash to backend 1.
    // With effective capacity, backend 1 still has room (50000+5000 < 60000).
    // The route should NOT redirect away from backend 1.
    std::vector<int32_t> tokens(128, 42);
    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->get_backend_for_prefix(tokens, "test", 0, 5000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    // Backend 1 should keep the request (within effective budget)
    EXPECT_EQ(*result.backend_id, 1);
    EXPECT_FALSE(result.was_cost_redirect);
}

TEST_F(CostBasedRoutingTest, CostRedirectWhenOverEffectiveCapacity) {
    // Backend 1: 2x compression (effective max = 20000)
    // Backend 2: no compression (effective max = 10000)
    RouterService::register_backend_for_testing(
        1, make_addr("10.0.0.1", 8080), 100, 0, true, 2.0);
    RouterService::register_backend_for_testing(
        2, make_addr("10.0.0.2", 8080), 100, 0, true, 1.0);

    // Load backend 1 to 18000 — under effective 20000 but over flat 10000
    reserve_cost_budget(1, 18000.0);

    // Route with estimated_cost=3000 to backend 1: 18000+3000=21000 > 20000 effective max
    std::vector<int32_t> tokens(128, 42);
    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->get_backend_for_prefix(tokens, "test", 0, 3000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    // Should redirect to backend 2 (has budget room)
    EXPECT_EQ(*result.backend_id, 2);
    EXPECT_TRUE(result.was_cost_redirect);
}

TEST_F(CostBasedRoutingTest, FindBackendWithBudgetPrefersCompressedBackend) {
    // Backend 1: no compression (effective max = 10000), already at 9000
    // Backend 2: 4x compression (effective max = 40000), already at 9000
    // Backend 3: no compression (effective max = 10000), already at 9000
    RouterService::register_backend_for_testing(
        1, make_addr("10.0.0.1", 8080), 100, 0, true, 1.0);
    RouterService::register_backend_for_testing(
        2, make_addr("10.0.0.2", 8080), 100, 0, true, 4.0);
    RouterService::register_backend_for_testing(
        3, make_addr("10.0.0.3", 8080), 100, 0, true, 1.0);

    reserve_cost_budget(1, 9000.0);
    reserve_cost_budget(2, 9000.0);
    reserve_cost_budget(3, 9000.0);

    // Route with cost=2000 to backend 1. 9000+2000=11000 > 10000 flat max.
    // Should redirect. Backend 2 has room (9000+2000=11000 < 40000).
    // Backends 1 and 3 do NOT have room (11000 > 10000).
    std::vector<int32_t> tokens(128, 42);
    RouterService::insert_route_for_testing(tokens, 1);

    auto result = router_->get_backend_for_prefix(tokens, "test", 0, 2000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    // Only backend 2 has effective budget room
    EXPECT_EQ(*result.backend_id, 2);
    EXPECT_TRUE(result.was_cost_redirect);
}

// =============================================================================
// 10. Capacity-Aware Hash Fallback
// =============================================================================
//
// Tests that hash fallback selection factors in effective cache headroom
// when capacity_headroom_weight > 0 and headroom data is available.

class CapacityAwareHashTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        // Keep built-in bounded-load awareness on (it's what consumes the
        // capacity-adjusted load); the legacy median override is not used
        // by BOUNDED_LOAD regardless.
        cfg_.load_aware_routing = true;
        cfg_.hash_strategy = RoutingConfig::HashStrategy::BOUNDED_LOAD;
        cfg_.bounded_load_epsilon = 0.25;
        cfg_.capacity_headroom_weight = 10.0;  // Strong signal for test visibility

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }

    void register_backends(int count, double compression_ratio = 1.0) {
        for (int i = 1; i <= count; ++i) {
            std::string ip = "10.0.0." + std::to_string(i);
            RouterService::register_backend_for_testing(
                i, make_addr(ip.c_str(), 8080), 100, 0, true, compression_ratio);
        }
    }
};

TEST_F(CapacityAwareHashTest, HeadroomPenalizesFullCacheBackend) {
    // Backend 1: cache nearly full (pressure=0.9)
    // Backend 2: cache nearly empty (pressure=0.1)
    // Both have zero in-flight requests. Without headroom, bounded-load picks
    // whichever the hash lands on. With headroom, backend 2 should be preferred
    // because backend 1 gets a load penalty from cache pressure.
    register_backends(2);
    RouterService::set_cache_headroom_for_testing(1, 0.9);  // 90% full
    RouterService::set_cache_headroom_for_testing(2, 0.1);  // 10% full

    // Route many requests — with bounded-load and headroom, backend 2 should
    // receive a disproportionate share because backend 1 appears "loaded" due
    // to cache pressure penalty.
    int backend1_count = 0, backend2_count = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);  // Different prefix each time
        auto result = router_->get_backend_for_prefix(tokens, "test-" + std::to_string(i), 0, 5000.0);
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_count++;
        if (*result.backend_id == 2) backend2_count++;
    }

    // Backend 2 (low pressure) should handle more requests than backend 1 (high pressure)
    EXPECT_GT(backend2_count, backend1_count);
}

// ----- Invariant R9: headroom_redirects counts diverts, not data-presence -----

TEST_F(CapacityAwareHashTest, HeadroomRedirectNotCountedWhenSelectionCannotMove) {
    // One live backend: pressure data is present (adjusted load != base load)
    // but the selection cannot move off the primary bucket, so the divert
    // counter must not increment.
    register_backends(1);
    RouterService::set_cache_headroom_for_testing(1, 0.5);

    std::vector<int32_t> tokens(128, 7);
    auto result = router_->get_backend_for_prefix(tokens, "i7-single", 0, 5000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(*result.backend_id, 1);
    EXPECT_EQ(RouterService::headroom_redirects_for_testing(), 0u);
}

TEST_F(CapacityAwareHashTest, HeadroomRedirectCountedWhenPressurePushesPrimaryOverCap) {
    register_backends(2);

    // Discover the primary hash bucket: with zero load and no headroom data,
    // bounded-load returns the primary unchanged (and counts no divert).
    std::vector<int32_t> tokens(128, 8);
    auto probe = router_->get_backend_for_prefix(tokens, "i7-probe", 0, 5000.0);
    ASSERT_TRUE(probe.backend_id.has_value());
    BackendId primary = *probe.backend_id;
    BackendId other = (primary == 1) ? 2 : 1;
    EXPECT_EQ(RouterService::headroom_redirects_for_testing(), 0u);

    // Pressure pushes the primary over the bounded-load cap (weight 10 *
    // pressure 0.9 >= 9 vs cap = ceil(avg * 1.25)); the divert target keeps
    // nonzero pressure so headroom stays part of the moved decision.
    RouterService::set_cache_headroom_for_testing(primary, 0.9);
    RouterService::set_cache_headroom_for_testing(other, 0.1);

    auto result = router_->get_backend_for_prefix(tokens, "i7-divert", 0, 5000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(*result.backend_id, other);
    EXPECT_EQ(RouterService::headroom_redirects_for_testing(), 1u);
}

TEST_F(CapacityAwareHashTest, NoEffectWhenWeightIsZero) {
    // Set weight to 0 — headroom should not influence routing
    cfg_.capacity_headroom_weight = 0.0;
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_backends(2);
    RouterService::set_cache_headroom_for_testing(1, 0.95);  // Nearly full
    RouterService::set_cache_headroom_for_testing(2, 0.05);  // Nearly empty

    // With weight=0, both backends should get roughly equal share
    int backend1_count = 0, backend2_count = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);
        auto result = router_->get_backend_for_prefix(tokens, "test-" + std::to_string(i), 0, 5000.0);
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_count++;
        if (*result.backend_id == 2) backend2_count++;
    }

    // Both should be roughly balanced (within 30/70 range at minimum)
    EXPECT_GT(backend1_count, 20);
    EXPECT_GT(backend2_count, 20);
}

TEST_F(CapacityAwareHashTest, NoEffectWithoutHeadroomData) {
    // Don't set any headroom data — should fall back to pure load-based routing
    register_backends(2);

    // Both backends have no headroom data, should get roughly equal share
    int backend1_count = 0, backend2_count = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);
        auto result = router_->get_backend_for_prefix(tokens, "test-" + std::to_string(i), 0, 5000.0);
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_count++;
        if (*result.backend_id == 2) backend2_count++;
    }

    EXPECT_GT(backend1_count, 20);
    EXPECT_GT(backend2_count, 20);
}

TEST_F(CapacityAwareHashTest, LargerCostAmplifiesHeadroomPenalty) {
    // With 3 backends, one nearly full:
    // Backend 1: pressure=0.8 (80% full)
    // Backend 2: pressure=0.2 (20% full)
    // Backend 3: pressure=0.2 (20% full)
    register_backends(3);
    RouterService::set_cache_headroom_for_testing(1, 0.8);
    RouterService::set_cache_headroom_for_testing(2, 0.2);
    RouterService::set_cache_headroom_for_testing(3, 0.2);

    // Large cost request: backend 1 should be avoided more strongly
    int backend1_large = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);
        auto result = router_->get_backend_for_prefix(tokens, "large-" + std::to_string(i), 0, 9000.0);
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_large++;
    }

    // Small cost request: backend 1 penalty is smaller
    int backend1_small = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);
        auto result = router_->get_backend_for_prefix(tokens, "small-" + std::to_string(i), 0, 100.0);
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_small++;
    }

    // Large requests should route to backend 1 less often than small requests
    EXPECT_LE(backend1_large, backend1_small);
}

TEST_F(CapacityAwareHashTest, CompressedBackendHasLowerEffectivePressure) {
    // Backend 1: no compression, 50% raw cache usage -> pressure = 0.5
    // Backend 2: 6x compression, 50% raw cache usage -> effective_pressure = 0.5/6 ≈ 0.083
    // The HealthService computes this, but here we set it directly.
    register_backends(2);
    RouterService::register_backend_for_testing(
        2, make_addr("10.0.0.2", 8080), 100, 0, true, 6.0);

    RouterService::set_cache_headroom_for_testing(1, 0.5);   // No compression, high pressure
    RouterService::set_cache_headroom_for_testing(2, 0.083);  // 6x compressed, low effective pressure

    int backend1_count = 0, backend2_count = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);
        auto result = router_->get_backend_for_prefix(tokens, "test-" + std::to_string(i), 0, 5000.0);
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_count++;
        if (*result.backend_id == 2) backend2_count++;
    }

    // Backend 2 (compressed, low effective pressure) should handle more
    EXPECT_GT(backend2_count, backend1_count);
}

TEST_F(CapacityAwareHashTest, P2CStrategyRespectsHeadroom) {
    // Switch to P2C strategy and verify headroom influences selection
    cfg_.hash_strategy = RoutingConfig::HashStrategy::P2C;
    cfg_.p2c_load_bias = 0;  // No bias — pure load comparison
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_backends(2);
    RouterService::set_cache_headroom_for_testing(1, 0.9);  // Nearly full
    RouterService::set_cache_headroom_for_testing(2, 0.1);  // Nearly empty

    int backend1_count = 0, backend2_count = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);
        auto result = router_->get_backend_for_prefix(tokens, "p2c-" + std::to_string(i), 0, 5000.0);
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_count++;
        if (*result.backend_id == 2) backend2_count++;
    }

    // Backend 2 (low pressure) should handle more requests
    EXPECT_GT(backend2_count, backend1_count);
}

TEST_F(CapacityAwareHashTest, P2CARTOverrideUsesCapacityAdjustedLoad) {
    // Regression: before metric alignment, the P2C Step 3 ART override used
    // get_composite_backend_load(), which ignores cache-pressure. That meant
    // an ART hit on a cache-full backend would stick, even though the
    // hash-fallback path (p2c_select) would have diverted via capacity-
    // adjusted load. With the fix, both paths see the same signal.
    cfg_.hash_strategy = RoutingConfig::HashStrategy::P2C;
    cfg_.p2c_load_bias = 0;  // No bias — any load difference triggers a switch
    router_.reset();
    RouterService::reset_shard_state_for_testing(nullptr);
    router_ = std::make_unique<RouterService>(cfg_);

    register_backends(2);

    // Backend 1 has a hot KV cache (high pressure); backend 2 is nearly empty.
    // Zero in-flight requests on both, so composite load is identical.
    RouterService::set_cache_headroom_for_testing(1, 0.9);
    RouterService::set_cache_headroom_for_testing(2, 0.1);

    // Pin an ART route for each distinct prefix to backend 1 — this forces
    // the Step 3 ART override path (not the hash-fallback path).
    int redirected = 0;
    int stuck_on_1 = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, 1000 + i);  // Distinct prefix per iteration
        RouterService::insert_route_for_testing(tokens, 1);

        auto result = router_->get_backend_for_prefix(tokens, "art-" + std::to_string(i), 0, 5000.0);
        ASSERT_TRUE(result.backend_id.has_value());
        ASSERT_TRUE(result.art_hit) << "Expected ART hit for freshly-inserted route";

        if (*result.backend_id == 1) {
            stuck_on_1++;
        } else if (*result.backend_id == 2) {
            redirected++;
        }
    }

    // Because the override now uses capacity-adjusted load, backend 1's cache
    // pressure is visible to Step 3 and the ART hit gets diverted to backend 2.
    // Pre-fix, `redirected` would be ~0 (composite load identical on both).
    EXPECT_GT(redirected, stuck_on_1)
        << "P2C ART override should see cache-pressure penalty and divert "
           "to the low-pressure backend (capacity-adjusted metric alignment)";
}

TEST_F(CapacityAwareHashTest, ZeroEstimatedCostUsesBaselineHeadroom) {
    // With estimated_cost=0, the cost_scale factor is 0, but the base
    // headroom penalty still applies (weight * pressure * 1.0).
    register_backends(2);
    RouterService::set_cache_headroom_for_testing(1, 0.9);
    RouterService::set_cache_headroom_for_testing(2, 0.1);

    int backend1_count = 0, backend2_count = 0;
    for (int i = 0; i < 100; ++i) {
        std::vector<int32_t> tokens(128, i);
        // estimated_cost=0.0 (default)
        auto result = router_->get_backend_for_prefix(tokens, "zero-" + std::to_string(i));
        ASSERT_TRUE(result.backend_id.has_value());
        if (*result.backend_id == 1) backend1_count++;
        if (*result.backend_id == 2) backend2_count++;
    }

    // Even with zero cost, base headroom penalty should steer traffic
    EXPECT_GT(backend2_count, backend1_count);
}

TEST_F(CapacityAwareHashTest, SetCacheHeadroomForTestingStoresData) {
    register_backends(1);
    // Initially no headroom data
    // After setting, the test helper should have stored it
    RouterService::set_cache_headroom_for_testing(1, 0.75);

    // Route a request to verify it doesn't crash and data is accessible
    std::vector<int32_t> tokens(128, 42);
    auto result = router_->get_backend_for_prefix(tokens, "test", 0, 1000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(*result.backend_id, 1);
}

// =============================================================================
// Route-learning policy under transient diverts (Finding D follow-up)
// =============================================================================
//
// When Step 3 (load-aware) or Step 4b (cost budget) overrides the consistent-
// hash assignment, the request runs on the diverted backend but the ART must
// learn the *original* backend so future requests with the same prefix converge
// on the cache-affinity target. Step 4a fast-lane redirects skip learning
// entirely (transient cheapest-now signal). These tests pin those semantics by
// inspecting RouteResult.original_selected — the field HttpController uses to
// pick the learn target.

class OriginalSelectedTest : public ::testing::Test {
protected:
    RoutingConfig cfg_;
    std::unique_ptr<RouterService> router_;

    void SetUp() override {
        cfg_ = RoutingConfig{};
        // These fixtures test hash-bucket / probe-order / divert semantics; pin the
        // placement knob (default least_loaded since 2026-10-05). Least-loaded
        // tests set cfg_.miss_placement = LEAST_LOADED explicitly.
        cfg_.miss_placement = RoutingConfig::MissPlacement::HASH;
        cfg_.routing_mode = RoutingConfig::RoutingMode::PREFIX;
        cfg_.max_routes = 1000;
        cfg_.ttl_seconds = std::chrono::seconds(3600);
        cfg_.prefix_token_length = 128;
        cfg_.block_alignment = 1;
        cfg_.backend_drain_timeout = std::chrono::seconds(2);
        cfg_.load_aware_routing = true;
        cfg_.hash_strategy = RoutingConfig::HashStrategy::BOUNDED_LOAD;
        cfg_.bounded_load_epsilon = 0.25;

        router_ = std::make_unique<RouterService>(cfg_);
    }

    void TearDown() override {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
    }

    void register_backends(int count) {
        for (int i = 1; i <= count; ++i) {
            std::string ip = "10.0.0." + std::to_string(i);
            RouterService::register_backend_for_testing(
                i, make_addr(ip.c_str(), 8080));
        }
    }

    void recreate_with_cfg() {
        router_.reset();
        RouterService::reset_shard_state_for_testing(nullptr);
        router_ = std::make_unique<RouterService>(cfg_);
    }
};

// Step 3 ART override (BOUNDED_LOAD): request runs on the diverted backend,
// but original_selected exposes the ART hit so HttpController learns it.
TEST_F(OriginalSelectedTest, BoundedLoadARTOverrideExposesOriginalART) {
    register_backends(4);
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Pin the ART to backend 3 — this is what we want to keep learning.
    RouterService::insert_route_for_testing(tokens, 3);

    // Overload backend 3 so the Step 3 ART re-check diverts away from it.
    BackendRequestGuard g1(3);
    BackendRequestGuard g2(3);
    BackendRequestGuard g3(3);
    BackendRequestGuard g4(3);

    auto result = router_->route_request(tokens, "art-divert");

    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_NE(result.backend_id.value(), 3)
        << "Step 3 ART override should divert away from over-cap backend 3";
    EXPECT_EQ(result.original_selected, 3)
        << "original_selected must hold the pre-divert ART hit so HttpController "
           "learns the consistent-hash target, not the transiently-loaded one";
    EXPECT_TRUE(result.cache_hit) << "cache_hit observability still reports the ART hit";
}

// Regression guard: a straight ART hit (no divert) must report
// original_selected == backend_id, so HttpController's learn path is unchanged.
TEST_F(OriginalSelectedTest, StraightARTHitOriginalEqualsBackend) {
    register_backends(4);
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    RouterService::insert_route_for_testing(tokens, 2);

    auto result = router_->route_request(tokens, "art-clean");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 2);
    EXPECT_EQ(result.original_selected, result.backend_id.value());
    EXPECT_FALSE(result.was_load_redirect);
    EXPECT_FALSE(result.was_cost_redirect);
    EXPECT_FALSE(result.was_fast_lane);
}

// Hash fallback with no Step 3/4 divert: original_selected matches backend_id.
// Internal bounded-load probing inside the hash strategy is treated as part of
// the strategy's own decision, not a divert.
TEST_F(OriginalSelectedTest, HashFallbackOriginalEqualsBackend) {
    register_backends(4);
    std::vector<int32_t> tokens = {11, 21, 31, 41, 51};

    auto result = router_->route_request(tokens, "hash-clean");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_FALSE(result.cache_hit);
    EXPECT_EQ(result.original_selected, result.backend_id.value())
        << "post-probe bounded-load result is the strategy's choice — original_selected "
           "must equal backend_id when no Step 3/4 override fires";
    EXPECT_FALSE(result.was_load_redirect);
    EXPECT_FALSE(result.was_cost_redirect);
}

// Step 4b cost budget redirect (non-fast-lane): original_selected reflects the
// pre-divert backend, so HttpController learns the consistent-hash target.
TEST_F(OriginalSelectedTest, CostBudgetRedirectExposesOriginalART) {
    // Cost-routing config: small_threshold=500, max_cost=10000. A 2000-unit
    // request bypasses the fast lane (>=500) and triggers the budget check.
    cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;
    cfg_.load_aware_routing = false;  // Isolate cost from load behavior
    cfg_.cost_routing.enabled = true;
    cfg_.cost_routing.max_cost_per_backend = 10000.0;
    cfg_.cost_routing.small_request_threshold = 500.0;
    cfg_.cost_routing.enable_fast_lane = true;
    cfg_.cost_routing.cost_imbalance_factor = 2.0;
    recreate_with_cfg();

    register_backends(3);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    // Pin ART to backend 1 (the one we want preserved).
    RouterService::insert_route_for_testing(tokens, 1);

    // Backend 1 nearly full, others have room — Step 4b will divert.
    reserve_cost_budget(1, 9000.0);
    reserve_cost_budget(2, 1000.0);
    reserve_cost_budget(3, 2000.0);

    auto result = router_->route_request(tokens, "cost-divert", 0, 2000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_NE(result.backend_id.value(), 1) << "Cost budget should divert from backend 1";
    EXPECT_TRUE(result.was_cost_redirect);
    EXPECT_FALSE(result.was_fast_lane);
    EXPECT_EQ(result.original_selected, 1)
        << "Cost budget redirect is transient — learn the original ART target";
}

// Step 4a fast-lane: HttpController checks RouteResult.was_fast_lane and skips
// learning entirely. Pin both flags so the policy is observable from the unit.
TEST_F(OriginalSelectedTest, FastLaneSetsFastLaneFlagForSkipPolicy) {
    cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;
    cfg_.load_aware_routing = false;
    cfg_.cost_routing.enabled = true;
    cfg_.cost_routing.max_cost_per_backend = 10000.0;
    cfg_.cost_routing.small_request_threshold = 500.0;
    cfg_.cost_routing.enable_fast_lane = true;
    cfg_.cost_routing.cost_imbalance_factor = 2.0;
    recreate_with_cfg();

    register_backends(3);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    // Pin ART to backend 1 (expensive) — fast-lane redirects to cheapest.
    RouterService::insert_route_for_testing(tokens, 1);
    reserve_cost_budget(1, 8000.0);
    reserve_cost_budget(2, 7000.0);
    // Backend 3 is cheapest.

    // Small request (cost 100 < threshold 500) triggers fast lane.
    auto result = router_->route_request(tokens, "fl-skip", 0, 100.0);
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_EQ(result.backend_id.value(), 3);
    EXPECT_TRUE(result.was_cost_redirect);
    EXPECT_TRUE(result.was_fast_lane)
        << "was_fast_lane must be set so HttpController can skip learning entirely "
           "(fast-lane is a transient per-request signal, not an affinity target)";
    // original_selected still reflects the ART hit for completeness, but the
    // HttpController policy keys on was_fast_lane to skip learning.
    EXPECT_EQ(result.original_selected, 1);
}

// Observability check: was_cost_redirect still reports the divert even though
// learning will use the original. The two signals are independent — operators
// see the divert in metrics; the ART converges on the affinity target.
//
// (was_load_redirect would be the analogous assertion, but it only fires when
// GPU load metrics exist for the original backend — see route_request's
// get_cached_gpu_load() check — and there's no shard-local test hook for that.
// was_cost_redirect is deterministic from cost-routing config alone.)
TEST_F(OriginalSelectedTest, DivertObservabilityPreservedOnCostRedirect) {
    cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;
    cfg_.load_aware_routing = false;
    cfg_.cost_routing.enabled = true;
    cfg_.cost_routing.max_cost_per_backend = 10000.0;
    cfg_.cost_routing.small_request_threshold = 500.0;
    cfg_.cost_routing.enable_fast_lane = true;
    cfg_.cost_routing.cost_imbalance_factor = 2.0;
    recreate_with_cfg();

    register_backends(3);
    std::vector<int32_t> tokens = {1, 2, 3, 4, 5};

    RouterService::insert_route_for_testing(tokens, 1);
    reserve_cost_budget(1, 9000.0);
    reserve_cost_budget(2, 1000.0);
    reserve_cost_budget(3, 2000.0);

    auto result = router_->route_request(tokens, "obs-cost", 0, 2000.0);
    ASSERT_TRUE(result.backend_id.has_value());
    // Both signals fire: divert observability AND original-target preservation.
    EXPECT_TRUE(result.was_cost_redirect)
        << "Operators must still see the divert in metrics even though learning "
           "uses the original backend";
    EXPECT_FALSE(result.was_fast_lane);
    EXPECT_NE(result.backend_id.value(), 1);
    EXPECT_EQ(result.original_selected, 1);
    EXPECT_TRUE(result.cache_hit);
}

// Step 3 P2C ART override (separate code path from BOUNDED_LOAD): same
// invariant — original_selected exposes the pre-divert ART hit.
TEST_F(OriginalSelectedTest, P2CARTOverrideExposesOriginalART) {
    cfg_.hash_strategy = RoutingConfig::HashStrategy::P2C;
    cfg_.p2c_load_bias = 0;  // Any load difference triggers divert
    recreate_with_cfg();

    register_backends(4);
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    // Pin ART to backend 3.
    RouterService::insert_route_for_testing(tokens, 3);

    // Load backend 3; others are idle. Step 3 P2C ART override compares
    // sel_load vs least_load; least_load=0 < sel_load=4 with bias=0 -> divert.
    BackendRequestGuard g1(3);
    BackendRequestGuard g2(3);
    BackendRequestGuard g3(3);
    BackendRequestGuard g4(3);

    auto result = router_->route_request(tokens, "p2c-art-divert");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_NE(result.backend_id.value(), 3)
        << "P2C Step 3 ART override should divert away from over-loaded backend 3";
    EXPECT_EQ(result.original_selected, 3)
        << "P2C divert is transient — original_selected must hold the ART hit";
    EXPECT_TRUE(result.cache_hit);
}

// Step 3 legacy median LA override (JUMP strategy via apply_load_aware_selection):
// third divert source — same invariant.
TEST_F(OriginalSelectedTest, LegacyMedianLAOverrideExposesOriginalART) {
    cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;
    cfg_.load_aware_routing = true;
    cfg_.load_imbalance_factor = 2.0;
    cfg_.load_imbalance_floor = 2;
    recreate_with_cfg();

    register_backends(4);
    std::vector<int32_t> tokens = {10, 20, 30, 40, 50};

    RouterService::insert_route_for_testing(tokens, 3);

    // Backend 3 load=3, others=0. median=0, threshold=0*2.0+2=2. 3 > 2 -> divert.
    BackendRequestGuard g1(3);
    BackendRequestGuard g2(3);
    BackendRequestGuard g3(3);

    auto result = router_->route_request(tokens, "jump-la-divert");
    ASSERT_TRUE(result.backend_id.has_value());
    EXPECT_NE(result.backend_id.value(), 3)
        << "Legacy median LA override should divert away from outlier backend 3";
    EXPECT_EQ(result.original_selected, 3)
        << "Legacy LA divert is transient — original_selected must hold the ART hit";
    EXPECT_TRUE(result.cache_hit);
}

// Hash-fallback regression guard: no Step 3/4 divert under JUMP + load_aware
// off, original_selected matches backend_id end-to-end.
TEST_F(OriginalSelectedTest, JumpHashNoDivertOriginalMatches) {
    cfg_.hash_strategy = RoutingConfig::HashStrategy::JUMP;
    cfg_.load_aware_routing = false;
    recreate_with_cfg();

    register_backends(4);
    std::vector<int32_t> tokens = {7, 14, 21, 28, 35};

    auto first = router_->route_request(tokens, "jump-1");
    ASSERT_TRUE(first.backend_id.has_value());
    EXPECT_EQ(first.original_selected, first.backend_id.value());

    // Repeat: deterministic hashing — same backend, same original.
    auto second = router_->route_request(tokens, "jump-2");
    ASSERT_TRUE(second.backend_id.has_value());
    EXPECT_EQ(second.backend_id.value(), first.backend_id.value());
    EXPECT_EQ(second.original_selected, second.backend_id.value());
}

// =============================================================================
// API Key Side-Map
// =============================================================================
// HealthService-style: the broadcast path uses parallel_for_each across shards
// and needs a reactor, so we exercise the synchronous getters via the testing
// helper that writes directly into shard-local state.

TEST_F(RouterServiceTest, ApiKeyMissingReturnsEmpty) {
    EXPECT_TRUE(router_->get_backend_api_key(42).empty());
}

TEST_F(RouterServiceTest, ApiKeyRoundTrips) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 443),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);
    RouterService::set_backend_api_key_for_testing(1, "sk-test-cerebras-key");
    EXPECT_EQ(router_->get_backend_api_key(1), "sk-test-cerebras-key");
}

TEST_F(RouterServiceTest, ApiKeyClearedOnUnregister) {
    // The credential boundary closes when the backend is unregistered —
    // a re-registered ID must not inherit the previous tenant's key.
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 443),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);
    RouterService::set_backend_api_key_for_testing(1, "sk-tenant-a");
    EXPECT_EQ(router_->get_backend_api_key(1), "sk-tenant-a");

    RouterService::unregister_backend_for_testing(1);
    EXPECT_TRUE(router_->get_backend_api_key(1).empty());

    RouterService::register_backend_for_testing(1, make_addr("10.0.0.2", 443),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);
    EXPECT_TRUE(router_->get_backend_api_key(1).empty())
        << "Re-registered backend should start without a key";
}

TEST_F(RouterServiceTest, ApiKeyPerBackendIndependent) {
    RouterService::register_backend_for_testing(1, make_addr("10.0.0.1", 8080));
    RouterService::register_backend_for_testing(2, make_addr("10.0.0.2", 443),
                                                 100, 0, false, 1.0, BackendType::CEREBRAS);
    RouterService::set_backend_api_key_for_testing(2, "sk-only-on-2");

    EXPECT_TRUE(router_->get_backend_api_key(1).empty());
    EXPECT_EQ(router_->get_backend_api_key(2), "sk-only-on-2");
}
