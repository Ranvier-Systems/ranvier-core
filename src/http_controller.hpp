#pragma once

#include "agent_registry.hpp"
#include "async_persistence.hpp"
#include "health_service.hpp"
#include "chat_template.hpp"
#include "circuit_breaker.hpp"
#include "config.hpp"
#include "connection_pool.hpp"
#include "admission_policy.hpp"
#include "cross_shard_request.hpp"
#include "intent_classifier.hpp"
#include "metrics_service.hpp"
#include "proxy_retry_policy.hpp"
#include "rate_limiter.hpp"
#include "request_scheduler.hpp"
#include "router_service.hpp"
#include "shard_load_balancer.hpp"
#include "shard_load_metrics.hpp"
#include "stream_parser.hpp"
#include "telemetry_service.hpp"
#include "tokenizer_service.hpp"
#include "usage_ledger_sink.hpp"

#include <array>
#include <functional>
#include <limits>

#include <seastar/core/condition-variable.hh>
#include <seastar/core/gate.hh>
#include <seastar/core/semaphore.hh>
#include <seastar/core/sharded.hh>
#include <seastar/http/httpd.hh>
#include <seastar/http/request.hh>
#include <seastar/http/reply.hh>

namespace ranvier {

// Retry configuration
struct RetrySettings {
    uint32_t max_retries = 3;
    std::chrono::milliseconds initial_backoff{100};
    std::chrono::milliseconds max_backoff{5000};
    double backoff_multiplier = 2.0;
};

// Circuit breaker settings
struct CircuitBreakerSettings {
    bool enabled = true;
    uint32_t failure_threshold = 5;
    uint32_t success_threshold = 2;
    std::chrono::seconds recovery_timeout{30};
    bool fallback_enabled = true;
};

// Backpressure settings for concurrency control
struct BackpressureSettings {
    size_t max_concurrent_requests = 1000;            // Max concurrent requests per shard (0 = unlimited)
    bool enable_persistence_backpressure = true;      // Throttle writes when persistence queue is full
    double persistence_queue_threshold = 0.8;         // Start throttling at 80% of max_queue_depth
    uint32_t retry_after_seconds = 1;                 // Retry-After header value for 503 responses

    // Priority queue scheduling (defaults mirror BackpressureConfig)
    bool enable_priority_queue = false;
    std::array<uint32_t, NUM_PRIORITY_TIERS> tier_capacity = {
        BackpressureConfig::DEFAULT_TIER_CAPACITY_CRITICAL,
        BackpressureConfig::DEFAULT_TIER_CAPACITY_HIGH,
        BackpressureConfig::DEFAULT_TIER_CAPACITY_NORMAL,
        BackpressureConfig::DEFAULT_TIER_CAPACITY_LOW,
    };

    // Per-agent queue depth limit
    uint32_t max_per_agent_queued = 128;
};

// Shard load balancing settings
// NOTE: Cross-shard dispatch is not yet implemented (requires foreign_ptr plumbing
// per Hard Rule #14). These settings control the ShardLoadBalancer snapshot cache
// and P2C algorithm, which will be used when dispatch is implemented.
struct LoadBalancingSettings {
    bool enabled = false;                             // Disabled until cross-shard dispatch is implemented
    double min_load_difference = 0.2;                 // Min load difference (ratio) to trigger dispatch
    uint64_t local_processing_threshold = 10;         // Process locally if active < this threshold
    uint64_t snapshot_refresh_interval_us = 1000;     // Snapshot cache refresh interval (microseconds)
};

// Context struct for proxy request state - reduces parameter passing and improves readability
// This bundles all state that flows through the proxy request lifecycle
struct ProxyContext {
    // Request identification
    std::string request_id;
    std::string backend_traceparent;
    std::string routing_mode;
    std::string endpoint;  // API endpoint path (e.g., "/v1/chat/completions" or "/v1/completions")
    // Client-requested "model" string, extracted during the single request-body
    // parse. Empty if absent. Carried only for the usage-ledger sink's
    // UsageEvent (gen_ai.request.model uses the same source on the trace span);
    // routing never reads it.
    std::string model;

    // Request body and tokens
    std::string forwarded_body;
    std::vector<int32_t> tokens;
    size_t prefix_boundary = 0;  // Token count of shared prefix (e.g., system messages)
    std::vector<size_t> prefix_boundaries;  // Multi-depth boundaries for Option C routing

    // Target backend
    BackendId target_id;
    seastar::socket_address target_addr;
    BackendId current_backend;            // May differ from target_id after fallback
    seastar::socket_address current_addr;

    // Backend the ART should learn from after a successful response.
    // 0 = skip learning entirely (fast-lane redirects: transient signal,
    // no stable affinity target).
    // Otherwise the consistent-hash assignment from before any routing-time
    // load/cost override, so the ART converges on cache-affinity targets
    // rather than transient diversions. Re-pointed at current_backend when
    // a circuit-breaker or connection-failure fallback fires post-routing
    // (the original is unreachable; learning it would pin future requests
    // of this prefix to a dead path).
    BackendId learn_target_backend = 0;

    // Timing
    std::chrono::steady_clock::time_point request_start;
    std::chrono::steady_clock::time_point connect_start;
    seastar::lowres_clock::time_point request_deadline;

    // Configuration (captured from HttpControllerConfig)
    std::chrono::seconds connect_timeout;
    std::chrono::seconds request_timeout;
    RetrySettings retry_config;
    bool fallback_enabled;

    // Backend HTTP status code parsed from the upstream response status line
    // (e.g. 200, 429, 500). 0 until the backend's headers are seen — remains
    // 0 if the request fails before any response (timeout, connection failure).
    // Used for per-API-key attribution (request_attribution.status_code).
    int backend_status_code = 0;
    std::string backend_content_type;  // its Content-Type, used for error replies

    // Backend response in progress. Kept here because it is read in two steps:
    // up to the first body bytes while the client's reply is held, then the rest.
    StreamParser response_parser;
    seastar::sstring pending_body;   // parsed body bytes not yet written to the client
    bool response_done = false;      // the backend's response is complete
    std::string response_error;     // why the response could not be parsed; empty if it could

    // State flags
    bool timed_out = false;
    bool connection_failed = false;
    bool connection_error = false;
    bool client_disconnected = false;
    bool stream_closed = false;
    bool response_latency_recorded = false;
    bool client_expects_streaming = true;  // True if client request had "stream":true (SSE); false for JSON

    // Retry tracking
    uint32_t retry_attempt = 0;
    std::chrono::milliseconds current_backoff;
    uint32_t fallback_attempts = 0;
    static constexpr uint32_t MAX_FALLBACK_ATTEMPTS = 3;

    // Stale connection retry tracking
    size_t bytes_written_to_client = 0;   // Total bytes written to client output stream
    uint32_t chunks_received = 0;         // Chunks received from backend
    uint32_t stale_retry_attempt = 0;     // Number of stale connection retries attempted
    bool send_hit_stale_connection = false;  // The send failed on a pooled connection; it can be repeated

    // Cost estimation (populated before routing)
    uint64_t estimated_input_tokens = 0;   // Heuristic: content chars / 4
    uint64_t estimated_output_tokens = 0;  // max_tokens from request, or input * output_multiplier
    double estimated_cost_units = 0.0;     // input + (output * output_multiplier)

    // Engine-reported actual usage, snooped from the response `usage` object
    // during streaming (§20.2 P1.5/P1.6 follow-up). When present, the terminal
    // attribution/ledger path prefers these over the estimates above and
    // recomputes cost. actual_usage_present stays false for streaming responses
    // that don't carry usage (no stream_options.include_usage), falling back to
    // estimates. See src/response_usage_parser.hpp.
    int64_t actual_input_tokens = 0;
    int64_t actual_output_tokens = 0;
    bool    actual_usage_present = false;

    // Priority tier (populated by extract_priority before routing)
    PriorityLevel priority = PriorityLevel::NORMAL;

    // Intent classification (populated by classify_intent before routing)
    // Routing preference derived from intent — advisory, not enforced yet.
    // AUTOCOMPLETE → prefer lowest-latency backend
    // EDIT → prefer highest-capability backend
    // CHAT → use normal prefix/cost routing
    // Actual intent-based route selection is not yet implemented.
    RequestIntent intent = RequestIntent::CHAT;

    // Retained outcome signals for the optional telemetry sink (zero when
    // telemetry is disabled — fields are set unconditionally because the
    // cost is a memcpy and the disabled hot-path branch in
    // TelemetryService::record_outcome skips the recording anyway).
    // Captured from RouteResult at routing time.
    bool     telemetry_cache_hit         = false;
    bool     telemetry_was_load_redirect = false;
    bool     telemetry_was_cost_redirect = false;
    bool     telemetry_was_fast_lane     = false;
    uint32_t telemetry_matched_prefix_depth = 0;
    // Captured at the TTFT recording site so the completion site can read
    // the seconds value (the existing record_first_byte_latency_by_id only
    // pushed it into a histogram and dropped it).
    double   telemetry_first_byte_latency_seconds = 0.0;

    // Per-API-key attribution (populated by resolve_api_key() on entry to
    // handle_proxy(), before any routing decisions). Empty api_key_id means the
    // request arrived without authentication on the data plane — see
    // docs/architecture/per-api-key-attribution.md §5 (Option A).
    std::string api_key_id;       // ApiKey::name, or "" if unauthenticated/invalid
    std::string api_key_label;    // sanitised label for metrics; one of:
                                  //   sanitise(api_key_id) | "_unauthenticated"
                                  //   | "_invalid" | "_overflow"

    // Agent identification for fair scheduling (User-Agent header value)
    std::string user_agent;

    // Normalized agent registry key (empty if unidentified).
    // The raw user_agent stays for backward compatibility with RequestScheduler;
    // agent_id is the normalized registry key used for agent-aware metrics and
    // pause/resume control and per-agent fair scheduling.
    std::string agent_id;

    // Queue timing (set by RequestScheduler::enqueue)
    std::chrono::steady_clock::time_point enqueue_time;

    // Promise fulfilled by process_priority_queue() when this request is dequeued
    // and a semaphore unit has been acquired. The handle_proxy coroutine awaits
    // the corresponding future before proceeding with the streaming lambda.
    seastar::promise<seastar::semaphore_units<>> dequeue_promise;
};

// Type alias: production scheduler uses ProxyContext
using RequestScheduler = BasicRequestScheduler<ProxyContext>;

// HTTP controller configuration
struct HttpControllerConfig {
    ConnectionPoolConfig pool;
    size_t min_token_length = 4;  // Minimum tokens before caching a route
    std::chrono::seconds connect_timeout{5};    // Timeout for backend connection
    std::chrono::seconds request_timeout{300};  // Total timeout for request
    AuthConfig auth;                            // Authentication configuration (multi-key support)
    RateLimiterConfig rate_limit;               // Rate limiting configuration
    RetrySettings retry;                        // Retry configuration
    CircuitBreakerSettings circuit_breaker;     // Circuit breaker configuration
    BackpressureSettings backpressure;          // Backpressure configuration
    LoadBalancingSettings load_balancing;       // Shard load balancing configuration
    std::chrono::seconds drain_timeout{30};     // Max time to wait for in-flight requests during shutdown
    bool enable_token_forwarding = false;       // Forward pre-computed token IDs to backends (vLLM prompt_token_ids)
    bool accept_client_tokens = false;          // Accept pre-tokenized prompt_token_ids from clients for routing
    int32_t max_token_id = 200000;              // Maximum valid token ID (auto-set from tokenizer vocab)
    RoutingConfig::RoutingMode routing_mode = RoutingConfig::RoutingMode::PREFIX;  // Routing mode
    uint32_t block_alignment = 16;              // vLLM PagedAttention block size for route alignment
    bool enable_prefix_boundary = true;         // Enable automatic prefix boundary detection
    size_t min_prefix_boundary_tokens = 4;      // Minimum system message tokens for prefix boundary
    bool accept_client_prefix_boundary = false; // Accept client-provided prefix_token_count
    bool enable_multi_depth_routing = false;    // Enable multi-depth route storage (Option C)
    ChatTemplate chat_template;                 // Pre-compiled chat template for vLLM-aligned tokenization
    uint32_t max_stale_retries = 1;              // Max retries for empty backend responses on stale pooled connections (0 = disabled)
    size_t max_request_body_bytes = 10 * 1024 * 1024;  // Max request body size for proxy endpoints (default: 10MB, 0 = unlimited)
    uint32_t dns_resolution_timeout_seconds = 5;        // Timeout for DNS resolution in backend registration (seconds)

    // Cost estimation settings
    bool cost_estimation_enabled = true;               // Enable cost estimation
    double cost_estimation_output_multiplier = 2.0;    // Default output token multiplier
    uint64_t cost_estimation_max_tokens = 1000000;     // Sanity cap on estimated tokens
    bool inject_stream_usage = false;                  // Inject stream_options.include_usage to capture actual usage

    // Priority tier settings (copied from PriorityTierConfig at init)
    bool priority_tier_enabled = true;
    std::string priority_tier_default = "normal";
    double priority_tier_cost_threshold_high = 100.0;
    double priority_tier_cost_threshold_low = 10.0;
    bool priority_tier_respect_header = true;
    std::vector<PriorityTierUserAgentEntry> priority_tier_known_user_agents = {
        {"Cursor",      0},   // CRITICAL
        {"claude-code", 0},   // CRITICAL
        {"cline",       1},   // HIGH
        {"aider",       1},   // HIGH
    };

    // Intent classification settings (copied from IntentClassificationConfig at init)
    bool intent_classification_enabled = true;
    IntentClassifierConfig intent_classifier;

    // Local mode settings (copied from LocalModeConfig at init)
    LocalModeConfig local_mode;

    // Emit OpenTelemetry GenAI semantic-convention attributes (gen_ai.*) on the
    // request span. Copied from TelemetryConfig::genai_semconv at init.
    bool genai_semconv = true;

    // Dashboard settings (CORS gating)
    DashboardConfig dashboard;

    // Agent registry settings
    AgentRegistryConfig agent_registry;

    // Cost-based routing settings (copied from CostBasedRoutingConfig at init)
    bool cost_routing_enabled = false;
    double cost_routing_max_cost = 10000.0;
    double cost_routing_small_threshold = 500.0;
    bool cost_routing_fast_lane = true;
    double cost_routing_imbalance_factor = 2.0;

    // Compression-aware load scoring: fleet-wide default when not specified per-backend
    double default_compression_ratio = 1.0;

    // Cache events configuration (push-based cache eviction notifications)
    CacheEventsConfig cache_events;

    // Per-API-key attribution configuration (memo §6, §7, §8). Copied from
    // AttributionConfig at init.
    AttributionConfig attribution;

    // Prefix token length for X-Ranvier-Prefix-Hash header injection
    size_t prefix_token_length = 128;

    // Partial tokenization for routing: truncate input to a byte budget before
    // tokenizing so the router only pays for the first `prefix_token_length`
    // tokens. Full tokenization is deferred to the forwarding path only when
    // token forwarding is enabled for /v1/completions (uncommon). Disabled
    // automatically when multi-depth routing is active, because that path
    // needs all message boundaries. See RoutingConfig::enable_partial_tokenization.
    bool enable_partial_tokenization = true;
    size_t partial_tokenize_bytes_per_token = 6;

    // Helper methods for routing mode checks
    bool is_prefix_mode() const { return routing_mode == RoutingConfig::RoutingMode::PREFIX; }
    bool is_hash_mode() const { return routing_mode == RoutingConfig::RoutingMode::HASH; }
    bool is_random_mode() const { return routing_mode == RoutingConfig::RoutingMode::RANDOM; }
    bool is_least_loaded_mode() const { return routing_mode == RoutingConfig::RoutingMode::LEAST_LOADED; }
    bool uses_art() const { return routing_mode == RoutingConfig::RoutingMode::PREFIX; }
    bool should_learn_routes() const { return routing_mode == RoutingConfig::RoutingMode::PREFIX; }
};

// ============================================================================
// SHUTDOWN CONTRACT (cross-cutting; see audits/request-lifecycle-crash-audit.md
// "Lifetime contract for shutdown")
// ----------------------------------------------------------------------------
// Three invariants MUST hold for clean shutdown. They are enforced by
// Application::stop() and by gate-holder discipline at request callsites:
//
//   (a) `_request_gate` is awaited (closed) before ~HttpController. Application
//       calls _controller.stop(), which co_awaits _request_gate.close()
//       (http_controller.cpp HttpController::stop), so all in-flight request
//       coroutines complete before the controller is destroyed.
//
//   (b) TokenizerThreadPool workers are joined (stop_worker()) before the
//       seastar::alien::instance owned by app_template goes away. Worker
//       threads capture the alien by reference and call alien::run_on() on
//       completion; see TokenizerThreadPool's class comment.
//
//   (c) Every fire-and-forget future spawned during a request MUST be
//       tracked by `_request_gate`. The standard pattern is to capture
//       `_request_gate.hold()` into the lambda (or .finally) so that
//       _request_gate.close() blocks on the tail. Raw `[this]` capture in a
//       discarded `.then()` is a use-after-free hazard — the surrounding
//       coroutine's holder is released before the chain resolves. See the
//       single-depth route-learning chain in stream_backend_response for an
//       example.
// ============================================================================
class HttpController {
public:
    // Takes sharded<TokenizerService> to access the local shard's tokenizer (thread-safe)
    HttpController(seastar::sharded<TokenizerService>& t, RouterService& r, HttpControllerConfig config = {})
        : _tokenizer(t), _router(r), _pool(config.pool), _config(config),
          _rate_limiter(config.rate_limit),
          _circuit_breaker(CircuitBreaker::Config{
              config.circuit_breaker.failure_threshold,
              config.circuit_breaker.success_threshold,
              config.circuit_breaker.recovery_timeout,
              config.circuit_breaker.enabled
          }),
          _persistence(nullptr),
          _load_balancer(nullptr),
          // Backpressure: 0 means unlimited (use max size_t as semaphore limit)
          _request_semaphore(effective_semaphore_limit(config.backpressure.max_concurrent_requests)),
          _scheduler(SchedulerSettings{config.backpressure.tier_capacity,
                                       config.backpressure.max_per_agent_queued}) {
        // Initialize agent registry
        if (config.agent_registry.enabled) {
            _agent_registry = std::make_unique<AgentRegistry>(config.agent_registry);
            // Wire pause check into scheduler so paused agents are
            // skipped during dequeue rather than rejected at the gate.
            _scheduler.set_pause_check([this](std::string_view agent_id) {
                return _agent_registry->is_paused(std::string(agent_id));
            });
        }
        // Initialize load balancer configuration
        _lb_config.enabled = config.load_balancing.enabled;
        _lb_config.min_load_difference = config.load_balancing.min_load_difference;
        _lb_config.local_processing_threshold = config.load_balancing.local_processing_threshold;
        _lb_config.snapshot_refresh_interval_us = config.load_balancing.snapshot_refresh_interval_us;
    }

private:
    // Helper to compute effective semaphore limit (0 = unlimited)
    static size_t effective_semaphore_limit(size_t configured_limit) {
        return configured_limit > 0 ? configured_limit : std::numeric_limits<size_t>::max();
    }

public:

    // Set optional async persistence manager (call before serving requests)
    // Uses fire-and-forget queueing to avoid blocking the reactor
    void set_persistence(AsyncPersistenceManager* manager) {
        _persistence = manager;
        _persistence_backpressure_active = (manager != nullptr && _config.backpressure.enable_persistence_backpressure);
    }

    // Set optional shard load balancer (call before serving requests)
    // Enables cross-shard request dispatch using Power of Two Choices algorithm
    void set_load_balancer(seastar::sharded<ShardLoadBalancer>* lb) { _load_balancer = lb; }

    // Set optional HealthService pointer (for /admin/backends/metrics endpoint)
    void set_health_service(HealthService* hs) { _health_service = hs; }

    // Set optional TelemetryService pointer (nullable, not owned). When set,
    // the proxy completion path records a per-request outcome to the per-
    // shard counter map that backs the periodic window report. When null,
    // the recording call is skipped (the disabled cost is one null check).
    // See src/telemetry_sink.hpp for the sink contract.
    void set_telemetry_service(TelemetryService* ts) { _telemetry_service = ts; }

    // Native KV-event subscription seam (BACKLOG §20.1 P0.1). Installed by
    // Application on every shard when kv_events.enabled and the build has
    // WITH_KV_EVENTS; left empty otherwise, and POST /admin/backends then
    // reports "kv_events": "unavailable" for a request that asked for it.
    // The handler calls it with tcp://<resolved-ip>:<kv_events_port> and the
    // replay endpoint (or ""), the admin-API equivalent of static YAML
    // `kv_events_port` and the ranvier.io/kv-events-port annotation; an empty
    // endpoint means "drop this backend's stream" (kv_events_port=0). The
    // callee is KvEventSubscriberService::add/remove_subscription, a lock-free
    // MPSC enqueue that is legal from any shard (Rule #1). Returns false when
    // the subscriber's command queue is full; the handler reports that too.
    using KvEventsSubscribeCallback =
        std::function<bool(BackendId id, std::string endpoint, std::string replay_endpoint)>;
    void set_kv_events_subscribe_callback(KvEventsSubscribeCallback cb) {
        _kv_events_subscribe = std::move(cb);
    }

    // Install this shard's usage-ledger sink (owned). When set, the proxy
    // completion path hands one UsageEvent per request to record(). When unset
    // (the default, and whenever usage_ledger.enabled is false), the completion
    // path skips the build entirely — one null check. Called once per shard at
    // startup (Application::init_usage_ledger) via the process-wide factory.
    // See src/usage_ledger_sink.hpp for the sink contract.
    void set_usage_ledger_sink(std::unique_ptr<UsageLedgerSink> sink) {
        _usage_sink = std::move(sink);
    }

    // Install this shard's admission policy (owned). When set, the proxy path
    // consults decide() once per request after priority classification and
    // before backpressure/scheduler admission. When unset (the default, and
    // whenever no factory was installed), the consult is skipped — one null
    // check, behaviour bit-for-bit unchanged. Called once per shard at startup
    // (Application::init_admission_policy) via the process-wide factory.
    // See src/admission_policy.hpp for the policy contract.
    void set_admission_policy(std::unique_ptr<AdmissionPolicy> policy) {
        _admission_policy = std::move(policy);
    }

    // Set config reload callback (for /admin/keys/reload endpoint)
    // Callback returns true on success, false on failure
    // The callback is synchronous as it should just trigger the reload process
    using ConfigReloadCallback = std::function<bool()>;
    void set_config_reload_callback(ConfigReloadCallback callback) { _config_reload_callback = std::move(callback); }

    // Hot-reload: Update configuration at runtime
    void update_config(const HttpControllerConfig& config) {
        _config = config;
        _rate_limiter.update_config(config.rate_limit);
        _circuit_breaker.update_config(CircuitBreaker::Config{
            config.circuit_breaker.failure_threshold,
            config.circuit_breaker.success_threshold,
            config.circuit_breaker.recovery_timeout,
            config.circuit_breaker.enabled
        });
        // Update cached persistence backpressure flag
        _persistence_backpressure_active = (_persistence != nullptr && config.backpressure.enable_persistence_backpressure);
        // Update load balancer config
        _lb_config.enabled = config.load_balancing.enabled;
        _lb_config.min_load_difference = config.load_balancing.min_load_difference;
        _lb_config.local_processing_threshold = config.load_balancing.local_processing_threshold;
        _lb_config.snapshot_refresh_interval_us = config.load_balancing.snapshot_refresh_interval_us;
        if (_load_balancer) {
            _load_balancer->local().update_config(_lb_config);
        }
    }

    // Register all endpoints
    void register_routes(seastar::httpd::routes& r);

    // Rate limit helper - public for handler wrapper access
    bool check_rate_limit(const seastar::http::request& req);

    // Seastar sharded<> lifecycle: orderly per-shard cleanup (Hard Rule #5/#6).
    // Stops rate limiter timer and closes request gate. Safe to call even if
    // wait_for_drain() was already called (idempotent).
    seastar::future<> stop();

    // Graceful shutdown: Start draining (reject new requests)
    void start_draining();

    // Graceful shutdown: Wait for in-flight requests to complete or timeout
    seastar::future<> wait_for_drain();

    // Check if currently draining
    bool is_draining() const;

    // Remove circuit breaker entry for a deregistered backend (Rule #4: bounded container cleanup)
    // Called via RouterService callback when a backend is unregistered from all shards
    void remove_circuit(BackendId backend_id) {
        _circuit_breaker.remove_circuit(backend_id);
    }

    // Get circuit breaker metrics for Prometheus
    uint64_t get_circuits_removed() const { return _circuit_breaker.get_circuits_removed(); }

private:
    seastar::sharded<TokenizerService>& _tokenizer;  // Access via local() for thread safety
    RouterService& _router;
    ConnectionPool _pool;
    HttpControllerConfig _config;
    RateLimiter _rate_limiter;
    CircuitBreaker _circuit_breaker;
    AsyncPersistenceManager* _persistence;  // Async persistence (fire-and-forget, non-blocking)
    bool _persistence_backpressure_active{false};  // Cached: persistence != null && backpressure enabled
    ConfigReloadCallback _config_reload_callback;  // Callback for config hot-reload

    // Shard load balancing (P2C algorithm)
    seastar::sharded<ShardLoadBalancer>* _load_balancer;  // Cross-shard load balancer
    ShardLoadBalancerConfig _lb_config;  // Local copy of load balancer config

    // HealthService pointer for admin metrics endpoint (nullable, not owned)
    HealthService* _health_service = nullptr;

    // Native KV-event subscription seam for POST /admin/backends (empty when
    // kv_events is disabled or compiled out); see set_kv_events_subscribe_callback.
    KvEventsSubscribeCallback _kv_events_subscribe;

    // TelemetryService pointer for aggregate metrics export (nullable, not
    // owned). Each shard's HttpController is wired to its LOCAL shard's
    // TelemetryService instance via set_telemetry_service() during startup
    // (Application::init_telemetry_service). When null, the proxy
    // completion path's record_outcome call is skipped — zero cost.
    TelemetryService* _telemetry_service = nullptr;

    // Per-shard usage-ledger sink (owned, nullable). Null unless
    // usage_ledger.enabled installed one at startup. Drained in stop().
    // See src/usage_ledger_sink.hpp.
    std::unique_ptr<UsageLedgerSink> _usage_sink;

    // Per-shard admission policy (owned, nullable). Null unless a downstream
    // build installed a factory (no config gate — installed by embedder code).
    // Consulted once per request on the proxy path; decide() is synchronous and
    // shard-local. See src/admission_policy.hpp.
    std::unique_ptr<AdmissionPolicy> _admission_policy;

    // Graceful shutdown state
    // Plain bool: set/read only from this shard's reactor via invoke_on_all/local handler
    bool _draining{false};
    bool _stopped{false};                // Guards against double-stop (wait_for_drain + stop)
    seastar::gate _request_gate;         // Tracks in-flight requests

    // Backpressure: semaphore for concurrency limiting
    // Uses try_get_units() for immediate rejection (no queueing)
    seastar::semaphore _request_semaphore;

    // Agent registry: shard-local agent identification & control.
    // unique_ptr (Rule #0: no shared_ptr). Null when agent_registry.enabled is false.
    std::unique_ptr<AgentRegistry> _agent_registry;
    seastar::metrics::metric_groups _agent_metrics;  // Deregistered in stop() (Rule #6)

    // Priority-aware request scheduler
    RequestScheduler _scheduler;
    seastar::condition_variable _queue_cv;  // Signaled by enqueue(), waited by process_priority_queue()
    seastar::gate _queue_gate;              // Gate for background dequeue fiber (Rule #5)
    seastar::metrics::metric_groups _scheduler_metrics;  // Deregistered in stop() (Rule #6)

    // Backpressure metrics (shard-local — no cross-shard access)
    uint64_t _requests_rejected_concurrency{0};   // Rejected due to concurrency limit
    uint64_t _requests_rejected_persistence{0};   // Rejected due to persistence backpressure
    uint64_t _requests_rejected_body_size{0};     // Rejected due to request body size limit
    uint64_t _retries_skipped_circuit_open{0};    // Retries skipped because circuit breaker opened

    // Shard load balancing metrics (reserved for future cross-shard dispatch)
    uint64_t _requests_local_dispatch{0};         // Requests processed locally
    uint64_t _requests_cross_shard_dispatch{0};   // Requests dispatched cross-shard (always 0 until dispatch is implemented)

    // Check if persistence queue is under backpressure
    bool is_persistence_backpressured() const;

    // Extract request body size from Content-Length header or actual content.
    // Returns 0 if Content-Length is missing/unparseable and content is empty.
    // max_request_body_bytes is the configured limit (0 = unlimited); a parsed
    // Content-Length above the limit or above SIZE_MAX returns SIZE_MAX so the
    // caller's body-size check fires (audit H2).
    static size_t get_request_body_size(const seastar::http::request& req,
                                        size_t max_request_body_bytes);

    // Select target shard for request processing using P2C algorithm
    // Returns local shard if load balancing disabled or not beneficial
    uint32_t select_target_shard();

    // Helper handlers
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_proxy(
        std::unique_ptr<seastar::http::request> req,
        std::unique_ptr<seastar::http::reply> rep,
        std::string endpoint = "/v1/chat/completions");
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_broadcast_route(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_broadcast_backend(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);

    // Admin handlers
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_delete_backend(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_delete_routes(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_clear_all(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_keys_reload(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);

    // GET /admin/keys/usage — per-API-key historical usage (memo §8).
    // Reads from the request_attribution SQLite table via the persistence
    // worker. Bounded by AttributionConfig::admin_query_max_window_hours and
    // ::admin_query_max_rows.
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_keys_usage(
        std::unique_ptr<seastar::http::request> req,
        std::unique_ptr<seastar::http::reply> rep);

    // State inspection handlers (for rvctl CLI)
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_dump_tree(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_dump_cluster(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_dump_backends(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_dump_config(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_drain_backend(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);

    // Backend vLLM metrics handler (admin, auth required)
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_backend_metrics(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);

    // Health check handler (public, no auth required)
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_health(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);

    // Scheduler stats handler (admin, auth required)
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_scheduler_stats(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);

    // Agent registry admin handlers
    // Note: these are shard-local. Each shard tracks its own agent counters
    // independently. Cross-shard aggregation is deferred to a future session.
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_list_agents(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_agent_stats(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_pause_agent(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_resume_agent(std::unique_ptr<seastar::http::request> req, std::unique_ptr<seastar::http::reply> rep);

    // Cache event handler (push-based cache eviction notifications)
    seastar::future<std::unique_ptr<seastar::http::reply>> handle_cache_events(
        std::unique_ptr<seastar::http::request> req,
        std::unique_ptr<seastar::http::reply> rep);

    // Cache event metrics (shard-local, deregistered in stop() — Rule #6)
    seastar::metrics::metric_groups _cache_event_metrics;

    // Background dequeue loop for priority queue (gate-guarded, Rule #5)
    seastar::future<> process_priority_queue();

    // Dispatch a dequeued request through the normal proxy pipeline
    // Fire-and-forget with gate guard (Rule #18: no discarded futures)
    seastar::future<> dispatch_proxied_request(std::unique_ptr<ProxyContext> ctx, seastar::semaphore_units<> units);

    // Acquire a concurrency slot, either directly (try_get_units) or via the
    // priority queue scheduler.  Returns nullopt when the request should be
    // rejected with 503 (queue full / concurrency limit).
    // Rule #22: all params by value.
    struct AcquireResult {
        std::optional<seastar::semaphore_units<>> units;
        bool rejected = false;          // true → caller should 503
        std::string rejection_reason;   // populated when rejected
    };
    seastar::future<AcquireResult> acquire_concurrency_slot(
        PriorityLevel priority,
        std::string request_id,
        std::string user_agent,
        std::string agent_id,                              // For pause-aware scheduling
        std::chrono::steady_clock::time_point request_start,
        std::optional<seastar::semaphore_units<>> early_units);

    // Auth helper - returns true if authorized, false otherwise
    bool check_admin_auth(const seastar::http::request& req) const;

    // Auth helper with detailed info - returns pair<authorized, error_or_key_name>
    std::pair<bool, std::string> check_admin_auth_with_info(const seastar::http::request& req) const;

    // Per-API-key attribution: parse the Authorization header and return
    // (api_key_id, api_key_label). Does NOT enforce auth on the data plane —
    // requests without a valid key still proceed; their label is one of the
    // sentinels ("_unauthenticated", "_invalid"). See
    // docs/architecture/per-api-key-attribution.md §5 (Option A).
    struct ApiKeyAttribution {
        std::string id;
        std::string label;
    };
    ApiKeyAttribution resolve_api_key(const seastar::http::request& req) const;

    // Sanitise an api_key_id into a Prometheus-safe label value.
    // Lowercase, [^a-z0-9_] → '_', truncated to 64 chars, "_unnamed" if empty.
    static std::string sanitise_api_key_label(std::string_view name);

    // Get client IP from request (checks X-Forwarded-For header)
    static std::string get_client_ip(const seastar::http::request& req);

    // Try to get an alternative backend when primary fails (fallback routing)
    std::optional<BackendId> get_fallback_backend(BackendId failed_id);

    // Proxy request helper methods - break down handle_proxy into manageable pieces

    // Extract priority level from request headers, user-agent, and cost estimation.
    // Pure computation — no I/O, no futures.
    // Cascade: X-Ranvier-Priority header → User-Agent match → cost-based default.
    PriorityLevel extract_priority(const seastar::http::request& req,
                                   double estimated_cost_units,
                                   std::string_view body_view) const;

    // Estimate request cost from body content and max_tokens fields.
    // Pure computation — no I/O, no futures, no JSON ownership retained.
    struct CostEstimate {
        uint64_t input_tokens = 0;
        uint64_t output_tokens = 0;
        double cost_units = 0.0;
    };
    CostEstimate estimate_request_cost(size_t content_chars, uint64_t max_tokens_from_request) const;

    // Establish connection to backend with retry and fallback logic
    // Returns connected bundle or sets ctx->connection_failed on failure
    // Rule #21: pointers are values — safe across coroutine suspend points
    seastar::future<ConnectionBundle> establish_backend_connection(ProxyContext* ctx);

    // Send HTTP request to backend
    // Returns true on success, false on failure (sets appropriate ctx flags)
    seastar::future<bool> send_backend_request(ProxyContext* ctx, ConnectionBundle* bundle);

    // Replace a pooled connection that the backend had closed, and send the request
    // again. Returns false, with a ctx flag set, if that fails too.
    seastar::future<bool> resend_on_fresh_connection(ProxyContext* ctx, ConnectionBundle* bundle);

    // Read the backend's response: read loop, parsing, route learning, and client
    // writes. With a null client_out, stops at the first body bytes and leaves
    // them in ctx->pending_body for the next call.
    seastar::future<> stream_backend_response(
        ProxyContext* ctx,
        ConnectionBundle* bundle,
        seastar::output_stream<char>* client_out);

    // Wait for the backend's first body bytes, retrying a stale pooled connection
    // once. Ends with the bytes in ctx->pending_body or a failure flag set.
    seastar::future<> await_backend_response(ProxyContext* ctx, ConnectionBundle* bundle);

    // Log, count and attribute a request whose outcome is known.
    void record_proxy_outcome(ProxyContext* ctx);

    // Return the backend connection to the pool, or close it if it can't be reused.
    seastar::future<> release_backend_connection(ProxyContext* ctx, ConnectionBundle* bundle);

    // Write error message to client, handling disconnected clients gracefully.
    // When is_streaming is true (chunked/SSE), writes SSE-formatted error: data: {"error": "..."}\n\n
    // When is_streaming is false (Content-Length), writes plain JSON: {"error": "..."}
    seastar::future<> write_client_error(
        seastar::output_stream<char>* client_out,
        std::string error_msg,
        bool is_streaming);

    // Record final metrics and clean up after proxy request completes
    void record_proxy_completion_metrics(
        const ProxyContext& ctx,
        const std::chrono::steady_clock::time_point& backend_end);
};

} // namespace ranvier
