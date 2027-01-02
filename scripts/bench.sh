#!/bin/bash
# =============================================================================
# Ranvier Benchmark - Consolidated Edition
# =============================================================================
#
# One-command benchmarking for Lambda Labs multi-GPU instances.
# Auto-detects GPUs, starts vLLM, runs Ranvier benchmark, cleans up.
#
# This script consolidates functionality from:
#   - setup-lambda-benchmark.sh (use --setup)
#   - run-multi-gpu-benchmark.sh (use --skip-vllm --vllm-endpoints)
#
# Usage:
#   export HF_TOKEN=your_huggingface_token
#   ./scripts/bench.sh                                    # Defaults
#   ./scripts/bench.sh --model meta-llama/Llama-3.1-8B-Instruct
#   ./scripts/bench.sh --gpus 4 --duration 10m --users 20
#   ./scripts/bench.sh --compare                          # A/B test
#
# First-time setup on fresh instance:
#   ./scripts/bench.sh --setup
#
# Using external vLLM endpoints:
#   ./scripts/bench.sh --skip-vllm --vllm-endpoints 10.0.0.1:8000,10.0.0.2:8000
#
# From a fresh Lambda instance:
#   curl -fsSL https://raw.githubusercontent.com/Ranvier-Systems/ranvier-core/main/scripts/bench.sh | bash -s -- --setup
#
# =============================================================================

set -e

# -----------------------------------------------------------------------------
# Configuration
# -----------------------------------------------------------------------------

# Defaults
# Note: 8B model recommended for meaningful KV cache benchmarks
# 1B models are too small to show cache benefits (prefill is already fast)
DEFAULT_MODEL="meta-llama/Llama-3.1-8B-Instruct"
DEFAULT_DURATION="5m"
DEFAULT_USERS="10"
DEFAULT_SPAWN_RATE="2"
DEFAULT_VLLM_PORT_START=8000
DEFAULT_PROMPT_DIST="stress"
DEFAULT_PREFIX_RATIO="0.9"
DEFAULT_OUTPUT_DIR="benchmark-reports"
DEFAULT_WARMUP_DURATION="2m"  # at the run's own load: 2 users for 1m left most prefixes cold
DEFAULT_STOP_TIMEOUT="90"
DEFAULT_MAX_TOKENS="100"
DEFAULT_VLLM_VERSION="0.15.1"
GHCR_IMAGE="ghcr.io/ranvier-systems/ranvier:latest"
# An arm where more requests than this failed or stayed incomplete is no measurement.
DEFAULT_MAX_BAD_RATE="1"

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
BOLD='\033[1m'
NC='\033[0m'

# Capture original command for logging (before arg parsing shifts $@)
ORIGINAL_CMD="$0 $*"

# State
VLLM_PIDS=()
CLEANUP_DONE=false
RUN_PID_FILE="${TMPDIR:-/tmp}/ranvier-bench.pid"
VLLM_LOG_DIR="${VLLM_LOG_DIR:-/tmp}"   # vllm_gpu<N>.log of the running backends
VLLM_ENDPOINTS=()  # Array of host:port pairs for external vLLM

# Early exit for --help (before trap is set)
for arg in "$@"; do
    if [[ "$arg" == "-h" || "$arg" == "--help" ]]; then
        # Help is printed later after print_help is defined
        SHOW_HELP=true
        break
    fi
done

# Check for no arguments (before trap is set)
if [[ $# -eq 0 ]]; then
    NO_ARGS=true
fi

# -----------------------------------------------------------------------------
# Logging
# -----------------------------------------------------------------------------

log_header() { echo -e "\n${BOLD}${CYAN}$1${NC}"; echo -e "${CYAN}$(printf '─%.0s' {1..50})${NC}"; }
log_info()   { echo -e "${BLUE}▸${NC} $1"; }
log_ok()     { echo -e "${GREEN}✓${NC} $1"; }
log_warn()   { echo -e "${YELLOW}⚠${NC} $1"; }
log_error()  { echo -e "${RED}✗${NC} $1"; }
log_step()   { echo -e "  ${BLUE}[$1/$2]${NC} $3"; }

# Parse duration string (e.g., "10m", "1h", "30s") to seconds
parse_duration() {
    local duration="$1"
    local num="${duration%[smhSMH]}"
    local unit="${duration##*[0-9]}"
    case "$unit" in
        s|S) echo "$num" ;;
        m|M) echo $((num * 60)) ;;
        h|H) echo $((num * 3600)) ;;
        *)   echo "$num" ;;  # Assume seconds if no unit
    esac
}

# -----------------------------------------------------------------------------
# vLLM process management
# -----------------------------------------------------------------------------

# Patterns that match vLLM processes (parent launcher + renamed children)
VLLM_PATTERNS=("vllm.entrypoints" "vllm.engine" "VLLM::")

# Detect any running vLLM processes (returns 0 if found, 1 if none)
detect_vllm_processes() {
    for pattern in "${VLLM_PATTERNS[@]}"; do
        if pgrep -f "$pattern" >/dev/null 2>&1; then
            return 0
        fi
    done
    return 1
}

# Kill all vLLM processes (graceful then forced)
# Usage: kill_vllm_processes [--force-only]
kill_vllm_processes() {
    local force_only=false
    [[ "${1:-}" == "--force-only" ]] && force_only=true

    if ! "$force_only"; then
        for pattern in "${VLLM_PATTERNS[@]}"; do
            pkill -f "$pattern" 2>/dev/null || true
        done
        sleep 2
    fi

    # Force kill any survivors
    for pattern in "${VLLM_PATTERNS[@]}"; do
        pkill -9 -f "$pattern" 2>/dev/null || true
    done
    sleep 1

    # Final check: kill any processes still holding GPUs (nuclear option)
    if command -v nvidia-smi &>/dev/null; then
        local gpu_pids
        gpu_pids=$(nvidia-smi --query-compute-apps=pid --format=csv,noheader 2>/dev/null | sort -u)
        if [ -n "$gpu_pids" ]; then
            for pid in $gpu_pids; do
                # Only kill if it looks like a vLLM process
                local cmdline
                cmdline=$(cat /proc/"$pid"/cmdline 2>/dev/null | tr '\0' ' ' || true)
                if echo "$cmdline" | grep -qi "vllm"; then
                    kill -9 "$pid" 2>/dev/null || true
                fi
            done
        fi
    fi
}

# -----------------------------------------------------------------------------
# Cleanup handler
# -----------------------------------------------------------------------------

cleanup() {
    if [ "$CLEANUP_DONE" = true ]; then
        return
    fi
    CLEANUP_DONE=true
    set +e  # one failing step must not skip the rest

    echo ""
    log_header "Cleaning up"

    # Kill vLLM processes (stored PIDs first, then broad sweep for children)
    if [ ${#VLLM_PIDS[@]} -gt 0 ]; then
        log_info "Stopping vLLM processes..."
        for pid in "${VLLM_PIDS[@]}"; do
            if kill -0 "$pid" 2>/dev/null; then
                kill "$pid" 2>/dev/null || true
            fi
        done
        sleep 2
        for pid in "${VLLM_PIDS[@]}"; do
            if kill -0 "$pid" 2>/dev/null; then
                kill -9 "$pid" 2>/dev/null || true
            fi
        done
    fi

    # Sweep for any remaining vLLM processes (renamed children like VLLM::EngineCore).
    # Never with --skip-vllm: those backends belong to somebody else.
    if [[ "$SKIP_VLLM" != true ]]; then
        if detect_vllm_processes; then
            log_info "Killing remaining vLLM child processes..."
            kill_vllm_processes --force-only
        fi
        log_ok "vLLM processes stopped"
    fi

    # Stop Docker containers
    if [ -f docker-compose.benchmark-real.yml ]; then
        log_info "Stopping Ranvier containers..."
        docker compose -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real \
            --profile benchmark down -v --remove-orphans 2>/dev/null || true
        log_ok "Ranvier containers stopped"
    fi
    rm -f "$RUN_PID_FILE"
}

# Ctrl+C, kill or a closed terminal: clean up once, then exit with the usual code.
on_signal() {
    trap '' INT TERM HUP PIPE
    cleanup
    exit "$1"
}

# -----------------------------------------------------------------------------
# Help (check early, before trap is set)
# -----------------------------------------------------------------------------

print_help() {
    cat << 'EOF'
Ranvier Benchmark - Consolidated Edition

USAGE:
    ./scripts/bench.sh [OPTIONS]

REQUIRED:
    HF_TOKEN        Hugging Face token (env var) for gated models

SETUP OPTIONS:
    --setup             One-time system setup (Docker, limits, dependencies)
    --install-deps      Install vLLM and dependencies before running

BENCHMARK OPTIONS:
    --model MODEL       Model to benchmark (default: meta-llama/Llama-3.1-8B-Instruct)
    --gpus N            Number of GPUs to use (default: auto-detect)
    --duration TIME     Duration per benchmark run (default: 5m). Note: with --compare
                        this is applied to EACH benchmark, doubling total runtime.
    --users N           Concurrent users (default: 10; with --rate, the limit on requests
                        in flight, default 20 seconds' worth of requests, at least 50)
    --rate R            Open loop: start R requests per second at random times, however
                        slow the replies are, the same times in both arms. Use this to
                        compare latencies. Without it the users wait for their replies
                        (closed loop), so a faster arm gets more requests, and requests/s
                        only restates the latency. An arm where over 1% of the requests
                        start late, because all users are busy, gives no reliable verdict.
    --spawn-rate N      Users spawned per second (default: 2)
    --prompt-dist DIST  Prompt distribution: short|medium|long|mixed|stress|churn (default: stress)
                        "churn" rotates the active prefix working set over a large
                        universe so backends genuinely evict prefixes (for cache-
                        pressure / residency benchmarks). Knobs (env vars, defaults
                        in parens): CHURN_PREFIX_UNIVERSE (200), CHURN_ACTIVE_PREFIXES
                        (24), CHURN_ROTATION_SECONDS (20), CHURN_ROTATION_STEP (8),
                        CHURN_SEED (42).
    --prompt-file FILE  Path to JSONL prompt file (ShareGPT/OpenAI format)
                        See tests/integration/data/prompts/ for examples
    --prompt-sampling S How requests are taken from --prompt-file: random (default),
                        sequential, weighted (each request is one line's last user turn)
                        or replay (each user plays whole conversations turn by turn; use
                        this for chat data such as LMSYS or ShareGPT, where the earlier
                        turns are what a cache can reuse)
    --prefix-ratio R    Shared prefix ratio 0.0-1.0 (default: 0.9)
    --prefix-max-tokens N  Maximum prefix size in tokens (default: 8000)
    --num-prefixes N    Number of distinct large prefixes in the stress pool (default: 50,
                        the locustfile's). Sets NUM_LARGE_PREFIXES for warm-up and both
                        arms; with --prefix-max-tokens it sizes the hot working set, so a
                        13B fleet (~11.6k KV tokens/backend) can be given a set that fits.
    --question-tokens N Average size of the text after a shared prefix that no other
                        request has (default: 300). 0 repeats the same questions, as all
                        runs before 2027 did: nearly every request was then a copy of an
                        earlier one, and a cache hit left nothing to compute.
    --prefix-skew S     Zipf exponent of the prefixes' popularity: 0 = all equal (default),
                        1 = the n-th most popular gets 1/n of the first one's requests.
                        Equal popularity is the worst case for the baseline's cache.
    --seed N            Workload seed: prefixes, questions and --rate's start times
                        (default: 42). bench-runner.sh gives every repeat its own.
    --ranvier-nodes N   How many of the 3 Ranvier nodes get requests (default: 3). A node
                        sees only its own requests in flight, so 3 nodes at a low rate
                        balance load worse than 1.
    --pacing S          Every user starts a request every S seconds, as long as the reply
                        took less than that (users / S requests/s). --rate is the better
                        choice: its requests come at random times and never wait.
    --cache-residency-threshold F
                        Cache-residency downgrade threshold (#527). ART hits whose
                        backend reports residency < F are diverted. 0.0 disables
                        residency routing entirely; server default is 0.2. This is
                        the toggle for residency on/off A/B benchmarks (see
                        scripts/bench-residency-ab.sh).
    --compare           Run A/B comparison (prefix vs --baseline-mode). Restarts Ranvier
                        with the correct routing mode for each run and resets Prometheus
                        histograms. Total runtime is ~2x duration + ~90s (restarts).
    --order ORD         A/B arm order for --compare: rr-first (default) or prefix-first.
                        A fixed order lets thermal drift / cache carry-over always
                        favor one side; bench-runner alternates this across --repeat
                        runs. "rr" stands for the baseline arm, whatever its mode.
    --baseline-mode M   The --compare baseline arm:
                          least_loaded  (default) the backend with the fewest requests in
                                        flight from that node. Prefix routing against this
                                        arm is what affinity adds over load balancing.
                          direct        no Ranvier: the client sends each request to the
                                        next vLLM backend in turn. This is real round
                                        robin, and includes what Ranvier itself costs.
                          random        a random backend (what a Kubernetes Service does).
                                        Random queues collide, so its P99 is much worse
                                        than round robin's.
                          hash          consistent hash of the prefix, no learned routes
                          round_robin   the server's other name for random, NOT round robin.
                                        All results before 2027 that say "round-robin" are
                                        random.
    --no-kv-reset       Do not POST /reset_prefix_cache to every vLLM backend before
                        each --compare arm. By default the cache is reset so the arm
                        that runs second does not inherit the first arm's warm KV
                        (measured 2026-10-06: 8B prefix-first repeats ~9 points weaker
                        because round-robin started warm). The compare header records
                        which it was and how many backends acknowledged. vLLM serves
                        the endpoint only with VLLM_SERVER_DEV_MODE=1, which bench.sh
                        sets on the vLLM it launches; externally managed backends
                        (--skip-vllm, --vllm-endpoints) need it set by the operator.
    --kv-events         Native KV-event mode. Each vLLM instance is launched with
                        --kv-events-config (ZMQ publisher on port 5557+i, replay socket
                        +100) and the Ranvier nodes with RANVIER_KV_EVENTS_ENABLED=true;
                        Locust registers each backend with kv_events_port so the
                        subscriber mirrors every backend's KV cache block-exactly
                        (BlockStored/BlockRemoved) instead of estimating residency from
                        the /metrics scrape. Both --compare arms get it. The compare
                        header prints router_native_kv_ops_total per arm: 0 means the
                        stream never connected and the arm ran on probabilistic
                        residency after all. With --skip-vllm / --vllm-endpoints the
                        operator must have launched backend i publishing on
                        --kv-events-port-start + i - 1 on its own host.
    --kv-events-port-start N
                        Publisher port of the first backend (default 5557).
    --kv-events-materialize on|off
                        Route materialization from BlockStored chains (PUSH routes at
                        every block boundary up to 128 tokens). Server default OFF since
                        2026-10-13: with it on, the second --compare arm replays the
                        first arm's history and materializes routes that capture the
                        first requests, regressing P99 12-73 points vs least_loaded
                        (four reps); off, the same reps read -13.2/-10.1/-12.7% against
                        a -12.5% control. "on" is now the ablation arm.
    --kv-events-depth N Native index depth, kv_events.max_indexed_token_depth (default
                        2048). Fitted-set prefixes are 2,000-4,000 tokens; 4096 covers
                        them so verified lookups at the full prefix depth can succeed.
    --replication N     Replication by diversion, routing.replication.max_holders (BACKLOG
                        section 28; sets RANVIER_REPLICATION_MAX_HOLDERS, server default 0
                        = off). 1 = an over-allowance ART hit goes to a verified holder
                        before any stranger; >= 2 = also designate one probe-order replica
                        per prefix and stop at N holders. Needs --kv-events: without the
                        stream there are no verified holders and the knob does nothing
                        (warned in the log and the compare header). Both --compare arms
                        get it; only the prefix arm reads it.
    --chat-template FMT Ranvier's chat template (RANVIER_CHAT_TEMPLATE_FORMAT; also sent to
                        Locust): none | llama3 | chatml | mistral | llama2 (alias codellama)
                        | kimi. Must render the backend's template, or Ranvier's routing
                        keys never match what vLLM caches (BACKLOG section 29). CodeLlama
                        Instruct is llama2.
    --tokenizer PATH    The model's tokenizer.json for Ranvier (bind-mounted read-only into
                        the three nodes as /app/tokenizer/tokenizer.json). With --kv-events
                        and no --tokenizer, the model's tokenizer.json is taken from the
                        host's Hugging Face cache (where vLLM loaded it). Without either,
                        Ranvier uses the bundled GPT-2 tokenizer, which matches no
                        production model; --kv-events then warns in the log and header.
    --warmup            Run a short warm-up before the main benchmark (adds ~2m 10s).
                        With --compare, warm-up runs PER ARM after each mode restart so
                        both arms are identically primed. It lasts 2m at the run's load.
    --output-dir DIR    Custom output directory (default: benchmark-reports)
    --client-tokenize   Tokenize on client (locust) instead of Ranvier server
    --multi-depth       Enable multi-depth route storage (Option C). Stores routes at
                        each message boundary, not just system message. Useful for
                        conversation continuations and branching scenarios.
    --priority-queue    Enable priority queue scheduler and agent simulation.
                        Sets RANVIER_BACKPRESSURE_ENABLE_PRIORITY_QUEUE=true and
                        SIMULATE_AGENTS=true. Use for A/B testing with vs. without
                        the priority queue.
    --compression-ratio R
                        Set default KV-cache compression ratio for all backends (default: 1.0).
                        Use with TurboQuant-enabled vLLM backends (e.g., --compression-ratio 6.0).
                        Sets RANVIER_DEFAULT_COMPRESSION_RATIO for the cluster.
    --no-load-aware     Disable load-aware backend selection. Routes always go to the
                        cached backend regardless of queue depth. Useful for A/B testing
                        cache hit rates vs load balancing trade-offs.
    --load-imbalance-factor F
                        Divert when preferred > factor * median load (default: 2.0).
                        Higher values reduce sensitivity (fewer fallbacks).
    --load-imbalance-floor N
                        Additive floor to prevent flapping at low load (default: 2).
                        Threshold = median * factor + floor.
                        NOTE: factor/floor govern the divert allowance ONLY under
                        --hash-strategy jump|modular. The shipped default is
                        bounded_load, where --bounded-load-epsilon is the knob;
                        bench.sh refuses to run a mislabelled combination.
    --hash-strategy S   Ranvier hash strategy: bounded_load (default), p2c, jump, modular.
                        Sets RANVIER_HASH_STRATEGY for the cluster.
    --miss-placement M  Where a cache miss (new prefix) is placed: least_loaded (default:
                        fewest learned-route tokens, then fewest routes, lowest load,
                        probe order) or hash (the strategy's bucket). Sets
                        RANVIER_MISS_PLACEMENT. The fitted-suite leg A finding:
                        hash placement alone costs +8..12% P99 at 13B/20u.
    --bounded-load-epsilon E
                        Divert allowance under bounded_load: cap = avg * (1 + E)
                        (default: 1.0). Sets RANVIER_BOUNDED_LOAD_EPSILON.
    --vllm-version VER  The vLLM version to install and to require (default: 0.15.1).
                        A run stops when another version is installed.
    --max-model-len N   Max sequence length for vLLM (reduces memory for large models).
                        Auto-clamped to fit the KV cache when omitted, so models with a
                        large native context (e.g. CodeLlama-13b @ 16384) start instead
                        of OOMing on smaller GPUs. Pass a value to override the estimate.
    --tp N              Tensor parallelism size per vLLM instance (default: auto).
                        Auto-detected from GPU VRAM for large models (70B, 65B, 34B).
                        Override: --tp 4 for 70B on 40GB GPUs (2 backends).
                        Override: --tp 2 for 70B on 80GB GPUs (4 backends).
                        Number of backends = total GPUs / tp.
    --gpu-mem-util F    GPU memory utilization for vLLM (default: 0.85, auto-raised
                        to 0.92 for large models on <48GB GPUs).
    --max-tokens N      Max tokens to generate per request (default: 100)
                        Lower values (e.g., 20) reduce GPU contention and incomplete
                        rates without affecting TTFT. Use 20-50 for TTFT-focused runs.
    --stop-timeout N    Seconds to wait for in-flight requests at benchmark end (default: 90)
                        Increase for large models or high load to reduce incomplete requests
    --max-bad-rate PCT  An arm where more than PCT percent of the requests failed or stayed
                        incomplete is marked FAILED and the run stops (default: 1). Latency
                        figures leave such requests out, so they can't be compared.

EXTERNAL VLLM OPTIONS:
    --skip-vllm             Don't start vLLM (use existing endpoints)
    --vllm-host HOST        vLLM host IP (default: localhost, assumes sequential ports)
    --vllm-endpoints LIST   Comma-separated host:port pairs (alternative to --vllm-host)
                            Example: --vllm-endpoints 10.0.0.1:8000,10.0.0.2:8000

OTHER OPTIONS:
    --image REF         Benchmark this Ranvier image, for example
                        ghcr.io/ranvier-systems/ranvier:2.6.1 (pulled when missing). The
                        manifest records its id, tags and digest.
    --build-image       Build ranvier:latest from this checkout before running
                        (instead of reusing an existing image or pulling GHCR,
                        which tracks main). REQUIRED when benchmarking C++
                        changes from a branch — otherwise the run silently
                        uses a stale server build.
    --allow-stale-image Run even when the existing ranvier:latest predates the
                        newest server-source commit in this checkout. Without
                        it bench.sh refuses, because the run would benchmark a
                        server build that does not contain the change under test.
    --skip-setup        Skip system configuration (for repeated runs)
    --dry-run           Show what would be done without executing
    --no-log            Disable full output logging (logging is ON by default)
    --cpuset RANGE      Pin Ranvier nodes to specific CPU cores. Uses numactl to
                        auto-detect NUMA-local cores by default. Override with a
                        comma-separated list of 3 ranges: "0-7,8-15,16-23".
                        "off" skips the auto-detection and keeps the compose file's
                        0-7, 8-15 and 16-23.
    --debug             Build with debug symbols (CMAKE_BUILD_TYPE=Debug)
    -h, --help          Show this help message

EXAMPLES:
    # First-time setup on fresh Lambda instance
    ./scripts/bench.sh --setup

    # Simple run with defaults (auto-detects GPUs, starts vLLM)
    export HF_TOKEN=hf_xxx
    ./scripts/bench.sh

    # 8x A100 with larger model
    ./scripts/bench.sh --model meta-llama/Llama-3.1-8B-Instruct --duration 10m --users 30

    # Use only 4 of 8 GPUs
    ./scripts/bench.sh --gpus 4

    # A/B comparison test (prefix vs least-loaded)
    ./scripts/bench.sh --compare --duration 10m

    # With warm-up run before main benchmark
    ./scripts/bench.sh --warmup --duration 10m

    # Use external vLLM endpoints (explicit list)
    ./scripts/bench.sh --skip-vllm --vllm-endpoints 10.0.0.1:8000,10.0.0.2:8000,10.0.0.3:8000

    # Use external vLLM on single host with sequential ports
    ./scripts/bench.sh --skip-vllm --vllm-host 10.0.0.1 --gpus 8

    # Disable output logging (logging is ON by default)
    ./scripts/bench.sh --no-log --duration 10m

EOF
}

print_usage() {
    echo -e "${BOLD}Ranvier Benchmark${NC}"
    echo ""
    echo "Usage: ./scripts/bench.sh [OPTIONS]"
    echo ""
    echo -e "${CYAN}Quick start:${NC}"
    echo "  ./scripts/bench.sh --setup                    # First-time setup"
    echo "  ./scripts/bench.sh --duration 5m              # Quick sanity check"
    echo "  ./scripts/bench.sh --compare --duration 10m   # A/B comparison"
    echo ""
    echo -e "${CYAN}Preview what will run:${NC}"
    echo "  ./scripts/bench.sh --dry-run --duration 10m"
    echo ""
    echo "Run './scripts/bench.sh --help' for all options."
}

# Handle early --help (before trap is set)
if [[ "${SHOW_HELP:-}" == "true" ]]; then
    print_help
    exit 0
fi

# Handle no arguments (before trap is set)
if [[ "${NO_ARGS:-}" == "true" ]]; then
    print_usage
    exit 0
fi

# -----------------------------------------------------------------------------
# Pre-flight check for stale processes
# -----------------------------------------------------------------------------

preflight_check() {
    local stale_found=false

    # Check for existing ranvier benchmark containers
    local existing_containers
    existing_containers=$(docker ps --filter "name=ranvier-bench" --format "{{.Names}}" 2>/dev/null | head -5)
    if [ -n "$existing_containers" ]; then
        log_warn "Found existing Ranvier benchmark containers:"
        echo "$existing_containers" | sed 's/^/    /'
        stale_found=true
    fi

    # Check for existing vLLM processes (parent + renamed children like VLLM::EngineCore)
    if [[ "$SKIP_VLLM" != true ]] && detect_vllm_processes; then
        log_warn "Found existing vLLM processes"
        stale_found=true
    fi

    if [ "$stale_found" = true ]; then
        echo ""
        log_info "Cleaning up stale processes from previous run..."

        # Kill all vLLM processes (handles renamed children and GPU-holding processes)
        [[ "$SKIP_VLLM" != true ]] && kill_vllm_processes

        # Stop containers
        docker compose -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real \
            --profile benchmark down -v --remove-orphans 2>/dev/null || true

        # Verify GPUs are free
        if [[ "$SKIP_VLLM" != true ]] && command -v nvidia-smi &>/dev/null; then
            local gpu_pids
            gpu_pids=$(nvidia-smi --query-compute-apps=pid --format=csv,noheader 2>/dev/null | sort -u)
            if [ -n "$gpu_pids" ]; then
                log_warn "GPUs still occupied after cleanup (PIDs: $(echo $gpu_pids | tr '\n' ' '))"
                log_warn "You may need to manually kill these processes"
            else
                log_ok "All GPUs are free"
            fi
        fi

        log_ok "Cleanup complete"
        echo ""
    fi
}

# -----------------------------------------------------------------------------
# Argument parsing
# -----------------------------------------------------------------------------

MODEL="$DEFAULT_MODEL"
GPUS=""
DURATION="$DEFAULT_DURATION"
USERS=""                    # default depends on --rate
SPAWN_RATE=""               # default depends on --rate
OPEN_RATE=""                     # --rate: open loop, requests per second
RANVIER_NODES_USED=3        # --ranvier-nodes
PROMPT_DIST="$DEFAULT_PROMPT_DIST"
PREFIX_RATIO="$DEFAULT_PREFIX_RATIO"
PREFIX_MAX_TOKENS=""
PACING_S=""                 # --pacing: seconds between a user's request starts
NUM_PREFIXES_FLAG=""        # --num-prefixes: exported as NUM_LARGE_PREFIXES after parsing
OUTPUT_DIR="$DEFAULT_OUTPUT_DIR"
COMPARE=false
ORDER="rr-first"   # --order: arm order in --compare (rr-first | prefix-first)
KV_RESET=true      # --no-kv-reset: keep vLLM's KV cache across the arm switch
BASELINE_MODE="least_loaded" # --baseline-mode: routing mode of the --compare baseline arm
KV_EVENTS=false              # --kv-events: vLLM publishes KV-cache events over ZMQ; Ranvier subscribes (native residency)
KV_EVENTS_PORT_START=5557    # --kv-events-port-start: publisher port of vLLM instance 0 (instance i: +i)
KV_EVENTS_REPLAY_OFFSET=100  # replay ROUTER socket of each instance = its publisher port + 100
KV_EVENTS_MATERIALIZE=""     # --kv-events-materialize on|off: PUSH routes from BlockStored chains (server default off since 2026-10-13)
KV_EVENTS_DEPTH=""           # --kv-events-depth N: kv_events.max_indexed_token_depth (server default 2048)
REPLICATION=""               # --replication N: routing.replication.max_holders (server default 0 = off)
CHAT_TEMPLATE=""             # --chat-template FMT: RANVIER_CHAT_TEMPLATE_FORMAT (server default none)
TOKENIZER=""                 # --tokenizer PATH: the model's tokenizer.json (default with --kv-events: HF cache)
SKIP_SETUP=false
SKIP_VLLM=false
VLLM_HOST="localhost"
VLLM_ENDPOINTS_RAW=""
INSTALL_DEPS=false
DRY_RUN=false
SETUP_ONLY=false
WARMUP=false
LOG_ALL=true  # Enabled by default - benchmarks should always be logged
CLIENT_TOKENIZE=false
MULTI_DEPTH=false
LOAD_AWARE=true
LOAD_IMBALANCE_FACTOR=""
LOAD_IMBALANCE_FLOOR=""
HASH_STRATEGY=""            # --hash-strategy: bounded_load | p2c | jump | modular
MISS_PLACEMENT=""           # --miss-placement: hash | least_loaded
BOUNDED_LOAD_EPSILON=""     # --bounded-load-epsilon: divert allowance under bounded_load
CACHE_RESIDENCY_THRESHOLD=""
COMPRESSION_RATIO=""
PRIORITY_QUEUE=false
PROMPT_FILE=""
PROMPT_SAMPLING_FLAG=""     # --prompt-sampling: random | sequential | weighted | replay
MAX_BAD_RATE="$DEFAULT_MAX_BAD_RATE"
STOP_TIMEOUT="$DEFAULT_STOP_TIMEOUT"
MAX_TOKENS="$DEFAULT_MAX_TOKENS"
VLLM_VERSION="$DEFAULT_VLLM_VERSION"
TP_SIZE=1
GPU_MEM_UTIL="0.85"
CPUSET_OVERRIDE=""
BUILD_IMAGE=false
ALLOW_STALE_IMAGE=false
IMAGE_FLAG="${RANVIER_IMAGE:-}"   # --image: benchmark this image instead of ranvier:latest

while [[ $# -gt 0 ]]; do
    case $1 in
        --model)          MODEL="$2"; shift 2 ;;
        --gpus)           GPUS="$2"; shift 2 ;;
        --duration)       DURATION="$2"; shift 2 ;;
        --users)          USERS="$2"; shift 2 ;;
        --spawn-rate)     SPAWN_RATE="$2"; shift 2 ;;
        --prompt-dist)    PROMPT_DIST="$2"; shift 2 ;;
        --prompt-file)    PROMPT_FILE="$2"; shift 2 ;;
        --prompt-sampling) PROMPT_SAMPLING_FLAG="$2"; shift 2 ;;
        --prefix-ratio)   PREFIX_RATIO="$2"; shift 2 ;;
        --prefix-max-tokens) PREFIX_MAX_TOKENS="$2"; shift 2 ;;
        --pacing)         PACING_S="$2"; shift 2 ;;
        --rate)           OPEN_RATE="$2"; shift 2 ;;
        --question-tokens) export QUESTION_TOKENS="$2"; shift 2 ;;
        --prefix-skew)    export PREFIX_SKEW="$2"; shift 2 ;;
        --seed)           export PREFIX_SEED="$2"; shift 2 ;;
        --ranvier-nodes)  RANVIER_NODES_USED="$2"; shift 2 ;;
        --num-prefixes)   NUM_PREFIXES_FLAG="$2"; shift 2 ;;
        --output-dir)     OUTPUT_DIR="$2"; shift 2 ;;
        --compare)        COMPARE=true; shift ;;
        --order)          ORDER="$2"; shift 2 ;;
        --no-kv-reset)    KV_RESET=false; shift ;;
        --baseline-mode)  BASELINE_MODE="$2"; shift 2 ;;
        --kv-events)      KV_EVENTS=true; shift ;;
        --kv-events-port-start) KV_EVENTS_PORT_START="$2"; shift 2 ;;
        --kv-events-materialize) KV_EVENTS_MATERIALIZE="$2"; shift 2 ;;
        --kv-events-depth) KV_EVENTS_DEPTH="$2"; shift 2 ;;
        --replication)    REPLICATION="$2"; shift 2 ;;
        --chat-template)  CHAT_TEMPLATE="$2"; shift 2 ;;
        --tokenizer)      TOKENIZER="$2"; shift 2 ;;
        --skip-setup)     SKIP_SETUP=true; shift ;;
        --skip-vllm)      SKIP_VLLM=true; shift ;;
        --vllm-host)      VLLM_HOST="$2"; shift 2 ;;
        --vllm-endpoints) VLLM_ENDPOINTS_RAW="$2"; shift 2 ;;
        --install-deps)   INSTALL_DEPS=true; shift ;;
        --dry-run)        DRY_RUN=true; shift ;;
        --setup)          SETUP_ONLY=true; shift ;;
        --warmup)         WARMUP=true; shift ;;
        --log-all)        LOG_ALL=true; shift ;;  # Kept for backwards compatibility (now default)
        --no-log)         LOG_ALL=false; shift ;;
        --client-tokenize) CLIENT_TOKENIZE=true; shift ;;
        --multi-depth)    MULTI_DEPTH=true; shift ;;
        --no-load-aware)  LOAD_AWARE=false; shift ;;
        --compression-ratio) COMPRESSION_RATIO="$2"; shift 2 ;;
        --load-imbalance-factor) LOAD_IMBALANCE_FACTOR="$2"; shift 2 ;;
        --load-imbalance-floor)  LOAD_IMBALANCE_FLOOR="$2"; shift 2 ;;
        --hash-strategy)  HASH_STRATEGY="$2"; shift 2 ;;
        --miss-placement) MISS_PLACEMENT="$2"; shift 2 ;;
        --bounded-load-epsilon) BOUNDED_LOAD_EPSILON="$2"; shift 2 ;;
        --cache-residency-threshold) CACHE_RESIDENCY_THRESHOLD="$2"; shift 2 ;;
        --max-model-len)  MAX_MODEL_LEN="$2"; shift 2 ;;
        --tp)             TP_SIZE="$2"; shift 2 ;;
        --gpu-mem-util)   GPU_MEM_UTIL="$2"; shift 2 ;;
        --vllm-version)   VLLM_VERSION="$2"; shift 2 ;;
        --max-tokens)     MAX_TOKENS="$2"; shift 2 ;;
        --stop-timeout)   STOP_TIMEOUT="$2"; shift 2 ;;
        --max-bad-rate)   MAX_BAD_RATE="$2"; shift 2 ;;
        --cpuset)          CPUSET_OVERRIDE="$2"; shift 2 ;;
        --priority-queue) PRIORITY_QUEUE=true; shift ;;
        --build-image)    BUILD_IMAGE=true; shift ;;
        --image)          IMAGE_FLAG="$2"; shift 2 ;;
        --allow-stale-image) ALLOW_STALE_IMAGE=true; shift ;;
        --debug)          DEBUG_BUILD=true; shift ;;
        -h|--help)        print_help; exit 0 ;;
        *)                log_error "Unknown option: $1 (see --help)"; exit 1 ;;
    esac
done

# Parse --vllm-endpoints into array if provided
if [[ -n "$VLLM_ENDPOINTS_RAW" ]]; then
    IFS=',' read -ra VLLM_ENDPOINTS <<< "$VLLM_ENDPOINTS_RAW"
    SKIP_VLLM=true  # Implicit --skip-vllm when endpoints are provided
fi

# If prompt file is specified, automatically set distribution to "file"
if [[ -n "$PROMPT_FILE" ]]; then
    PROMPT_DIST="file"
fi

# --num-prefixes rides the existing NUM_LARGE_PREFIXES env path (forwarded to
# warm-up and both arms only when set; banner; manifest; regime estimate).
if [[ -n "$NUM_PREFIXES_FLAG" ]]; then
    if ! [[ "$NUM_PREFIXES_FLAG" =~ ^[0-9]+$ ]] || [[ "$NUM_PREFIXES_FLAG" -lt 1 ]]; then
        log_error "--num-prefixes must be a positive integer (got: $NUM_PREFIXES_FLAG)"
        exit 1
    fi
    export NUM_LARGE_PREFIXES="$NUM_PREFIXES_FLAG"
fi

# Validate --baseline-mode (only meaningful with --compare; harmless otherwise).
case "$BASELINE_MODE" in
    round_robin|random|hash|least_loaded|direct) ;;
    *)
        log_error "--baseline-mode must be least_loaded, direct, random, hash or round_robin (got: $BASELINE_MODE)"
        exit 1 ;;
esac
# Human label for the baseline arm, used in logs and the compare header.
case "$BASELINE_MODE" in
    round_robin|random) BASELINE_LABEL="Random" ;;
    direct)             BASELINE_LABEL="Round-Robin without Ranvier" ;;
    hash)               BASELINE_LABEL="Consistent-Hash" ;;
    least_loaded)       BASELINE_LABEL="Least-Loaded" ;;
esac

# Everything else a typo can break is checked here, before minutes of GPU time
# go into starting vLLM. The servers and Locust would reject most of it only later,
# and the server ignores an unknown hash strategy without an error.
need() {  # need <flag> <value> <allowed values...>: an empty value means "not given"
    local flag="$1" value="$2" allowed; shift 2
    [[ -z "$value" ]] && return 0
    for allowed in "$@"; do [[ "$value" == "$allowed" ]] && return 0; done
    log_error "$flag must be one of: $* (got: $value)"
    exit 1
}
need_number() {  # need_number <flag> <value> <regex> <description>
    [[ -z "$2" || "$2" =~ ^($3)$ ]] && return 0
    log_error "$1 must be $4 (got: $2)"
    exit 1
}
INT_RE='[0-9]+'; POSITIVE_RE='[1-9][0-9]*'; DECIMAL_RE='[0-9]+([.][0-9]+)?|[.][0-9]+'
need --order "$ORDER" rr-first prefix-first
need --prompt-sampling "$PROMPT_SAMPLING_FLAG" random sequential weighted replay
need --hash-strategy "$HASH_STRATEGY" bounded_load p2c jump modular
need --miss-placement "$MISS_PLACEMENT" hash least_loaded
need --kv-events-materialize "$KV_EVENTS_MATERIALIZE" on off
need --chat-template "$CHAT_TEMPLATE" none llama3 chatml mistral llama2 codellama kimi
need --prompt-dist "$PROMPT_DIST" short medium long mixed stress large-prefix large_prefix churn file
need_number --duration "$DURATION" "$POSITIVE_RE[smhSMH]?" "a number with s, m or h, such as 10m"
need_number --users "$USERS" "$POSITIVE_RE" "a positive integer"
need_number --spawn-rate "$SPAWN_RATE" "$DECIMAL_RE" "a number"
need_number --gpus "$GPUS" "$POSITIVE_RE" "a positive integer"
need_number --tp "$TP_SIZE" "$POSITIVE_RE" "a positive integer"
need_number --max-tokens "$MAX_TOKENS" "$POSITIVE_RE" "a positive integer"
need_number --max-model-len "$MAX_MODEL_LEN" "$POSITIVE_RE" "a positive integer"
need_number --stop-timeout "$STOP_TIMEOUT" "$INT_RE" "a number of seconds"
need_number --prefix-max-tokens "$PREFIX_MAX_TOKENS" "$POSITIVE_RE" "a positive integer"
need_number --prefix-ratio "$PREFIX_RATIO" "0([.][0-9]+)?|[.][0-9]+|1([.]0+)?" "between 0 and 1"
need_number --pacing "$PACING_S" "$DECIMAL_RE" "a number of seconds"
need_number --rate "$OPEN_RATE" "$DECIMAL_RE" "a number of requests per second"
need_number --question-tokens "${QUESTION_TOKENS:-}" "$INT_RE" "a number of tokens"
need_number --prefix-skew "${PREFIX_SKEW:-}" "$DECIMAL_RE" "a number"
need_number --seed "${PREFIX_SEED:-}" "$INT_RE" "an integer"
need_number --ranvier-nodes "$RANVIER_NODES_USED" "[1-3]" "1, 2 or 3"
need_number --max-bad-rate "$MAX_BAD_RATE" "$DECIMAL_RE" "a percentage"
need_number --gpu-mem-util "$GPU_MEM_UTIL" "0?[.][0-9]+|1([.]0+)?" "between 0 and 1"
need_number --bounded-load-epsilon "$BOUNDED_LOAD_EPSILON" "$DECIMAL_RE" "a number"
need_number --load-imbalance-factor "$LOAD_IMBALANCE_FACTOR" "$DECIMAL_RE" "a number"
need_number --load-imbalance-floor "$LOAD_IMBALANCE_FLOOR" "$INT_RE" "an integer"
need_number --cache-residency-threshold "$CACHE_RESIDENCY_THRESHOLD" "$DECIMAL_RE" "a number"
need_number --compression-ratio "$COMPRESSION_RATIO" "$DECIMAL_RE" "a number"
need_number --kv-events-depth "$KV_EVENTS_DEPTH" "$INT_RE" "an integer"
need_number --replication "$REPLICATION" "[0-9]|[1-5][0-9]|6[0-4]" "an integer from 0 to 64"

[[ "$OPEN_RATE" =~ ^[0.]*$ ]] && OPEN_RATE=""   # 0 = no open loop
if [[ -n "$OPEN_RATE" && ( "${PACING_S:-0}" =~ [1-9] || "$PROMPT_SAMPLING_FLAG" == "replay" ) ]]; then
    log_error "--rate can't be combined with --pacing or --prompt-sampling replay"
    exit 1
fi
if [[ -n "$OPEN_RATE" ]]; then
    # Requests in flight are rate x reply time; the users must never be what limits them.
    : "${USERS:=$(awk -v r="$OPEN_RATE" 'BEGIN { n = int(20 * r + 0.999); print (n < 50 ? 50 : n) }')}"
    : "${SPAWN_RATE:=$USERS}"
fi
: "${USERS:=$DEFAULT_USERS}"
: "${SPAWN_RATE:=$DEFAULT_SPAWN_RATE}"

# The load in words, for the banner and the log
LOAD_DESC="$USERS users"
[[ -n "$OPEN_RATE" ]] && LOAD_DESC="$OPEN_RATE requests/s, at most $USERS at once"

if [[ "$SETUP_ONLY" != true ]]; then
    for given in "--prompt-file:$PROMPT_FILE" "--tokenizer:$TOKENIZER"; do
        if [[ -n "${given#*:}" && ! -f "${given#*:}" ]]; then
            log_error "${given%%:*}: no such file: ${given#*:}"
            exit 1
        fi
    done
fi
# A path given relative to the caller's directory must survive the cd to the repo.
[[ -n "$PROMPT_FILE" && -f "$PROMPT_FILE" ]] && PROMPT_FILE="$(readlink -f "$PROMPT_FILE")"
[[ -n "$TOKENIZER" && -f "$TOKENIZER" ]] && TOKENIZER="$(readlink -f "$TOKENIZER")"
if [[ -n "$PROMPT_SAMPLING_FLAG" ]]; then
    if [[ -z "$PROMPT_FILE" ]]; then
        log_error "--prompt-sampling needs --prompt-file"
        exit 1
    fi
    export PROMPT_SAMPLING="$PROMPT_SAMPLING_FLAG"
fi
if [[ -n "$IMAGE_FLAG" && ( "$BUILD_IMAGE" = true || "${DEBUG_BUILD:-}" == "true" ) ]]; then
    log_error "--image can't be combined with --build-image or --debug"
    exit 1
fi
if [[ -n "$CPUSET_OVERRIDE" && "$CPUSET_OVERRIDE" != "off" ]]; then
    IFS=',' read -ra CPUSETS <<< "$CPUSET_OVERRIDE"
    if [[ ${#CPUSETS[@]} -ne 3 ]]; then
        log_error "--cpuset needs exactly 3 comma-separated ranges, such as 0-7,8-15,16-23 (got: $CPUSET_OVERRIDE)"
        exit 1
    fi
fi
# factor/floor govern the divert allowance only under jump and modular (router_service.cpp
# compute_load_allowance). A run labelled "factor 3.0" under bounded_load measured the defaults.
case "${HASH_STRATEGY:-${RANVIER_HASH_STRATEGY:-bounded_load}}" in
    jump|modular) ;;
    *)
        if [[ -n "$LOAD_IMBALANCE_FACTOR$LOAD_IMBALANCE_FLOOR${RANVIER_LOAD_IMBALANCE_FACTOR:-}${RANVIER_LOAD_IMBALANCE_FLOOR:-}" ]]; then
            log_error "--load-imbalance-factor and --load-imbalance-floor have no effect under hash strategy '${HASH_STRATEGY:-${RANVIER_HASH_STRATEGY:-bounded_load}}'."
            log_error "Use --bounded-load-epsilon (bounded_load), or add --hash-strategy jump so factor/floor apply."
            exit 1
        fi
        ;;
esac

# -----------------------------------------------------------------------------
# Preflight checks
# -----------------------------------------------------------------------------

log_header "Ranvier Benchmark (Lambda Labs Edition)"

# Check if running from repo root or need to clone
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ -f "$SCRIPT_DIR/../docker-compose.benchmark-real.yml" ]]; then
    REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
    cd "$REPO_DIR"
elif [[ -f "./docker-compose.benchmark-real.yml" ]]; then
    REPO_DIR="$(pwd)"
else
    # Running from curl pipe - need to clone repo
    log_info "Cloning Ranvier repository..."
    REPO_DIR="${HOME}/ranvier-core"
    if [[ -d "$REPO_DIR" ]]; then
        cd "$REPO_DIR"
        git pull origin main 2>/dev/null || true
    else
        git clone https://github.com/Ranvier-Systems/ranvier-core.git "$REPO_DIR"
        cd "$REPO_DIR"
    fi
    log_ok "Repository ready at $REPO_DIR"
fi

# Check HF_TOKEN (not required for --setup mode)
if [[ "$SETUP_ONLY" != true ]]; then
    if [[ -z "${HF_TOKEN:-}" ]]; then
        log_warn "HF_TOKEN not set - required for gated models like Llama"
        log_info "Set with: export HF_TOKEN=your_token"
        if [[ "$DRY_RUN" != true && "$SKIP_VLLM" != true && "$MODEL" == *[Ll]lama* ]]; then
            log_error "Llama models require HF_TOKEN. Exiting."
            exit 1
        fi
    else
        log_ok "HF_TOKEN found"
    fi
fi

# Check Docker (--setup installs it, and a dry run or --install-deps doesn't use it)
DOCKER_COMPOSE="docker compose"
if [[ "$SETUP_ONLY" != true && "$INSTALL_DEPS" != true && "$DRY_RUN" != true ]]; then
if ! command -v docker &> /dev/null; then
    log_error "Docker not found. Please install Docker first."
    exit 1
fi

# Check if user can run docker
if ! docker ps &> /dev/null; then
    log_error "Cannot run docker commands. You may need to add yourself to the docker group:"
    log_info "  sudo usermod -aG docker \$USER"
    log_info "  newgrp docker  # or log out and back in"
    exit 1
fi
log_ok "Docker available"

# Check docker compose
if ! docker compose version &> /dev/null; then
    log_error "Docker Compose not found"
    exit 1
fi
log_ok "Docker Compose available"
fi

# Detect GPUs
if command -v nvidia-smi &> /dev/null; then
    GPU_NAME=$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null | head -1 || true)
fi
if [[ -z "$GPUS" ]]; then
    if command -v nvidia-smi &> /dev/null; then
        GPUS=$(nvidia-smi --list-gpus 2>/dev/null | wc -l)
        if [[ "$GPUS" -gt 0 ]]; then
            log_ok "Detected $GPUS GPUs: $GPU_NAME"
        else
            log_warn "No GPUs detected, defaulting to 2"
            GPUS=2
        fi
    else
        log_warn "nvidia-smi not found, defaulting to 2 GPUs"
        GPUS=2
    fi
fi

# Cap at 8 GPUs for now (can be increased)
if [[ "$GPUS" -gt 8 ]]; then
    log_warn "Capping at 8 GPUs (detected $GPUS)"
    GPUS=8
fi

# Tensor parallelism: compute number of vLLM instances (backends)
TOTAL_GPUS=$GPUS

# Detect GPU VRAM (in MiB) from nvidia-smi. Used for both tensor-parallel
# sizing and the max-model-len autosizing further down.
GPU_VRAM_MIB=""
if command -v nvidia-smi &> /dev/null; then
    GPU_VRAM_MIB=$(nvidia-smi --query-gpu=memory.total --format=csv,noheader,nounits 2>/dev/null | head -1 | tr -d ' ')
fi

# Estimate model size (billions of params) from the model name (FP16 = 2 bytes/param).
# Ordered longest-digit-first so e.g. 13B is not swallowed by the 3B rule and
# 70B is not swallowed by the 7B rule.
MODEL_PARAMS_B=""
if   echo "$MODEL" | grep -qiP '(^|[-/._])70[bB]'; then MODEL_PARAMS_B=70
elif echo "$MODEL" | grep -qiP '(^|[-/._])65[bB]'; then MODEL_PARAMS_B=65
elif echo "$MODEL" | grep -qiP '(^|[-/._])34[bB]'; then MODEL_PARAMS_B=34
elif echo "$MODEL" | grep -qiP '(^|[-/._])13[bB]'; then MODEL_PARAMS_B=13
elif echo "$MODEL" | grep -qiP '(^|[-/._])8[bB]';  then MODEL_PARAMS_B=8
elif echo "$MODEL" | grep -qiP '(^|[-/._])7[bB]';  then MODEL_PARAMS_B=7
elif echo "$MODEL" | grep -qiP '(^|[-/._])3[bB]';  then MODEL_PARAMS_B=3
fi

# Auto-detect TP if not explicitly set and model appears to need it
if [[ "$TP_SIZE" -eq 1 ]]; then
    if [[ -n "$MODEL_PARAMS_B" && -n "$GPU_VRAM_MIB" && "$GPU_VRAM_MIB" -gt 0 ]]; then
        # Model weight size in MiB (FP16: params * 2 bytes, convert to MiB)
        MODEL_WEIGHT_MIB=$(( MODEL_PARAMS_B * 2 * 1000 ))  # rough: 70B * 2B = 140GB ≈ 140000 MiB

        # Check fit at 0.92 utilization to find the minimum TP that maximizes
        # the number of backends (critical for routing benchmarks). We always
        # check at 0.92 because gpu-mem-util can be auto-raised if needed.
        MIN_HEADROOM_MIB=2048  # minimum 2 GiB for KV cache + activations
        if command -v bc &> /dev/null; then
            FIT_BUDGET=$(echo "$GPU_VRAM_MIB * 0.92" | bc | cut -d. -f1)
        else
            FIT_BUDGET=$(( GPU_VRAM_MIB * 92 / 100 ))
        fi

        # Find minimum TP that fits: weight/tp + headroom <= budget_at_0.92
        AUTO_TP=1
        for tp_candidate in 1 2 4 8; do
            WEIGHT_PER_GPU=$(( MODEL_WEIGHT_MIB / tp_candidate ))
            if [[ $((WEIGHT_PER_GPU + MIN_HEADROOM_MIB)) -le $FIT_BUDGET ]]; then
                AUTO_TP=$tp_candidate
                break
            fi
        done

        if [[ $AUTO_TP -gt 1 ]]; then
            if [[ $AUTO_TP -le $TOTAL_GPUS ]]; then
                TP_SIZE=$AUTO_TP
                NUM_AUTO_BACKENDS=$((TOTAL_GPUS / TP_SIZE))
                log_ok "Auto-detected --tp $TP_SIZE for ${MODEL_PARAMS_B}B model on ${GPU_VRAM_MIB}MiB GPUs ($NUM_AUTO_BACKENDS backends)"
            else
                log_error "Model ${MODEL_PARAMS_B}B requires TP=$AUTO_TP but only $TOTAL_GPUS GPUs available"
                exit 1
            fi

            # Check if the chosen TP fits at the user's current gpu-mem-util.
            # If not, auto-raise to 0.92 (only raise what's actually needed).
            # awk, not bc: bc is absent on minimal images, and the old integer
            # fallback hardcoded 85%, silently mis-sizing every non-0.85 run.
            DEFAULT_BUDGET=$(awk -v v="$GPU_VRAM_MIB" -v u="$GPU_MEM_UTIL" 'BEGIN{printf "%d", v*u}')
            WEIGHT_PER_GPU=$(( MODEL_WEIGHT_MIB / TP_SIZE ))
            if [[ $((WEIGHT_PER_GPU + MIN_HEADROOM_MIB)) -gt $DEFAULT_BUDGET ]]; then
                GPU_MEM_UTIL="0.92"
                log_info "Auto-raised --gpu-mem-util to $GPU_MEM_UTIL (${MODEL_PARAMS_B}B model tight at default 0.85)"
            fi

            # Auto-set max-model-len based on actual KV cache headroom
            if [[ -z "$MAX_MODEL_LEN" ]]; then
                ACTUAL_BUDGET=$(awk -v v="$GPU_VRAM_MIB" -v u="$GPU_MEM_UTIL" 'BEGIN{printf "%d", v*u}')
                KV_HEADROOM=$(( ACTUAL_BUDGET - WEIGHT_PER_GPU ))
                # Less than 4 GiB headroom → constrain context to 4096 tokens
                if [[ $KV_HEADROOM -lt 4096 ]]; then
                    MAX_MODEL_LEN=4096
                    log_info "Auto-set --max-model-len $MAX_MODEL_LEN (${KV_HEADROOM}MiB KV headroom)"
                fi
            fi
        fi
    fi
fi

# -----------------------------------------------------------------------------
# Auto-size --max-model-len to fit the KV cache (when the user didn't pass it).
#
# Models such as CodeLlama-13b ship with a large native context (16384) whose
# KV cache will not fit alongside the weights on smaller GPUs (e.g. 40GB A100),
# so vLLM aborts at startup: "KV cache memory ... is larger than available".
# We read the model's real attention config (so GQA / head_dim are exact),
# estimate KV headroom for the chosen TP, and clamp ONLY when the native context
# genuinely will not fit -- larger GPUs keep their full context untouched.
# -----------------------------------------------------------------------------
if [[ -z "$MAX_MODEL_LEN" && "$SKIP_VLLM" = false && "$DRY_RUN" = false \
      && -n "$MODEL_PARAMS_B" && -n "$GPU_VRAM_MIB" && "$GPU_VRAM_MIB" -gt 0 ]]; then

    # KV bytes/token and native context length, derived from the model config.
    # Prints "<kv_bytes_per_token> <native_ctx>"; stays empty on any failure
    # (missing transformers, gated model, network) so we simply skip the clamp.
    KV_INFO=$(HF_TOKEN="${HF_TOKEN:-}" python3 -c '
import sys
try:
    from transformers import AutoConfig
    cfg = AutoConfig.from_pretrained(sys.argv[1])
    def pick(*names, default=None):
        for n in names:
            v = getattr(cfg, n, None)
            if v:
                return v
        return default
    layers   = pick("num_hidden_layers", "n_layer")
    heads    = pick("num_attention_heads", "n_head")
    hidden   = pick("hidden_size", "n_embd")
    kv_heads = pick("num_key_value_heads", default=heads)
    head_dim = pick("head_dim", default=(hidden // heads if hidden and heads else None))
    native   = pick("max_position_embeddings", "n_positions", default=0)
    if not (layers and kv_heads and head_dim):
        raise ValueError("missing attention dims")
    # fp16/bf16: 2 bytes * 2 (K and V) * layers * kv_heads * head_dim
    print("%d %d" % (2 * 2 * int(layers) * int(kv_heads) * int(head_dim), int(native or 0)))
except Exception:
    pass
' "$MODEL" 2>/dev/null || true)

    KV_BYTES_PER_TOK="${KV_INFO%% *}"
    NATIVE_CTX="${KV_INFO##* }"

    if [[ -n "$KV_INFO" && "$KV_BYTES_PER_TOK" =~ ^[0-9]+$ && "$KV_BYTES_PER_TOK" -gt 0 ]]; then
        # KV headroom (MiB) = VRAM*util - weights/TP - activation/graph reserve.
        # awk, not bc: bc is absent on minimal images, and the old integer
        # fallback hardcoded 85% — at --gpu-mem-util 0.80 it overstated the
        # budget, concluded "native context fits", skipped the clamp silently,
        # and vLLM died at startup (observed on Lambda 8xA100, June 2026).
        MODEL_WEIGHT_MIB=$(( MODEL_PARAMS_B * 2 * 1000 ))
        WEIGHT_PER_GPU=$(( MODEL_WEIGHT_MIB / TP_SIZE ))
        BUDGET_MIB=$(awk -v v="$GPU_VRAM_MIB" -v u="$GPU_MEM_UTIL" 'BEGIN{printf "%d", v*u}')
        KV_HEADROOM_MIB=$(( BUDGET_MIB - WEIGHT_PER_GPU - 1024 ))

        if [[ $KV_HEADROOM_MIB -gt 0 ]]; then
            # Tokens whose KV cache fits in the headroom.
            FIT_TOKENS=$(( KV_HEADROOM_MIB * 1024 * 1024 / KV_BYTES_PER_TOK ))
            if [[ "$NATIVE_CTX" =~ ^[0-9]+$ && "$NATIVE_CTX" -gt 0 && "$FIT_TOKENS" -ge "$NATIVE_CTX" ]]; then
                log_info "KV fit check: ~${FIT_TOKENS} tokens fit at util ${GPU_MEM_UTIL}; native ctx ${NATIVE_CTX} fits — no clamp"
            else
                # Apply a 10% safety margin and round down to a multiple of 256.
                SAFE_LEN=$(( (FIT_TOKENS * 9 / 10 / 256) * 256 ))
                if [[ $SAFE_LEN -ge 2048 ]]; then
                    MAX_MODEL_LEN=$SAFE_LEN
                    log_ok "Auto-set --max-model-len $MAX_MODEL_LEN (${MODEL_PARAMS_B}B model, ${KV_HEADROOM_MIB}MiB KV headroom on ${GPU_VRAM_MIB}MiB GPUs, native ctx ${NATIVE_CTX})"
                else
                    log_warn "KV headroom (${KV_HEADROOM_MIB}MiB) too low for ${MODEL_PARAMS_B}B weights; consider --tp 2 or a smaller model"
                fi
            fi
        else
            log_warn "Weights leave no KV headroom at --gpu-mem-util $GPU_MEM_UTIL; consider --tp 2"
        fi
    else
        # An unclamped large-context model can kill vLLM at startup ("KV cache
        # needed is larger than available"), so never skip this check silently.
        log_warn "Could not estimate KV fit for $MODEL (transformers missing, or config fetch failed)."
        log_warn "If vLLM fails to start with a KV-cache error, pass --max-model-len explicitly (e.g. 8192)."
    fi
fi

if [[ "$TP_SIZE" -gt 1 ]]; then
    if [[ $((TOTAL_GPUS % TP_SIZE)) -ne 0 ]]; then
        log_error "GPU count ($TOTAL_GPUS) is not evenly divisible by --tp $TP_SIZE"
        exit 1
    fi
    NUM_BACKENDS=$((TOTAL_GPUS / TP_SIZE))
    log_ok "Tensor parallelism: TP=$TP_SIZE, $NUM_BACKENDS vLLM instances (each using $TP_SIZE GPUs)"
else
    NUM_BACKENDS=$GPUS
fi

if [[ ${#VLLM_ENDPOINTS[@]} -gt 0 ]]; then
    NUM_BACKENDS=${#VLLM_ENDPOINTS[@]}
    TOTAL_GPUS=$NUM_BACKENDS  # names the report directories; the real count isn't known
fi

# Where every backend is reached. One on this machine is "localhost" for this script
# and "host.docker.internal" inside the containers.
[[ "$SKIP_VLLM" = true ]] || VLLM_HOST="localhost"
BACKEND_HOSTS=()
BACKEND_PORTS=()
BACKEND_ARGS=()   # -e options for the Locust container
for ((i=0; i<NUM_BACKENDS; i++)); do
    if [[ ${#VLLM_ENDPOINTS[@]} -gt 0 ]]; then
        BACKEND_HOST="${VLLM_ENDPOINTS[$i]%:*}"
        BACKEND_PORT="${VLLM_ENDPOINTS[$i]##*:}"
        if [[ "${VLLM_ENDPOINTS[$i]}" != *:* || ! "$BACKEND_PORT" =~ ^[0-9]+$ ]]; then
            log_error "--vllm-endpoints: '${VLLM_ENDPOINTS[$i]}' is not host:port"
            exit 1
        fi
    else
        BACKEND_HOST="$VLLM_HOST"
        BACKEND_PORT=$((DEFAULT_VLLM_PORT_START + i))
    fi
    BACKEND_HOSTS+=("$BACKEND_HOST")
    BACKEND_PORTS+=("$BACKEND_PORT")
    case "$BACKEND_HOST" in localhost|127.*|0.0.0.0) BACKEND_HOST="host.docker.internal" ;; esac
    BACKEND_ARGS+=(-e "BACKEND$((i+1))_IP=$BACKEND_HOST" -e "BACKEND$((i+1))_PORT=$BACKEND_PORT")
done

# -----------------------------------------------------------------------------
# Full output logging (enabled by default, disable with --no-log)
# -----------------------------------------------------------------------------

if [[ "$LOG_ALL" = true && "$DRY_RUN" != true ]]; then
    # Create output directory early for logging
    mkdir -p "$OUTPUT_DIR"
    RUN_LOG="${OUTPUT_DIR}/run_$(date +%Y%m%d_%H%M%S).log"
    log_ok "Logging all output to: $RUN_LOG"

    # Redirect stdout and stderr to both terminal and log file
    # tee must outlive a Ctrl+C, or the cleanup writes into a closed pipe
    exec > >(trap '' INT TERM HUP; exec tee -a "$RUN_LOG") 2>&1

    # Log system info at the start
    echo "============================================="
    echo "Ranvier Benchmark Run Log"
    echo "Started: $(date)"
    echo "Host: $(hostname)"
    echo "User: $(whoami)"
    echo "PWD: $(pwd)"
    echo "Command: $ORIGINAL_CMD"
    echo "Git Commit: $(git rev-parse --short HEAD 2>/dev/null || echo 'unknown')"
    echo "vLLM Version: $VLLM_VERSION"
    echo "---------------------------------------------"
    echo "Ranvier Environment Overrides:"
    env | grep '^RANVIER_' | sort || echo "  (none)"
    echo "---------------------------------------------"
    echo "Route Batch Flush Interval: ${RANVIER_ROUTE_BATCH_FLUSH_INTERVAL_MS:-20}ms"
    echo "============================================="
    echo ""
fi

# -----------------------------------------------------------------------------
# Setup-only mode (--setup flag)
# -----------------------------------------------------------------------------

# importlib reads the package's metadata; "import vllm" takes about ten seconds.
installed_vllm_version() {
    python3 -c 'from importlib.metadata import version; print(version("vllm"))' 2>/dev/null || true
}

# pip for the same python3 that runs vLLM. Shows pip's own words when it fails.
install_python_packages() {
    local out
    if out=$(python3 -m pip install "$@" 2>&1); then
        echo "$out" | tail -2
        return 0
    fi
    log_error "pip install $* failed:"
    echo "$out" | tail -8
    return 1
}

if [[ "$SETUP_ONLY" = true ]]; then
    log_header "One-Time System Setup"
    SETUP_PROBLEMS=()

    # Check/install Docker
    if ! command -v docker &> /dev/null; then
        log_info "Docker not found. Installing..."
        if command -v curl &> /dev/null; then
            curl -fsSL https://get.docker.com | sh
            sudo usermod -aG docker "$USER" 2>/dev/null || true
            log_ok "Docker installed"
            log_warn "Run 'newgrp docker' or log out/in for Docker group membership"
        else
            log_error "curl not available. Please install Docker manually."
            exit 1
        fi
    else
        log_ok "Docker already installed"
    fi

    # Ensure user is in docker group (even if Docker was pre-installed)
    if ! docker ps &> /dev/null 2>&1; then
        log_info "Adding user to docker group..."
        sudo usermod -aG docker "$USER" 2>/dev/null || true
        log_warn "Run 'newgrp docker' or log out/in to apply docker group membership"
        log_info "Then re-run: ./scripts/bench.sh --setup"
    fi

    # Check docker compose
    if docker compose version &> /dev/null; then
        log_ok "Docker Compose available"
    else
        log_warn "Docker Compose not available - may need to install docker-compose-plugin"
        SETUP_PROBLEMS+=("Docker Compose is missing (package docker-compose-plugin)")
    fi

    # System limits for Seastar
    log_info "Configuring system limits..."
    if [[ -w /proc/sys/fs/aio-max-nr ]] || command -v sudo &> /dev/null; then
        sudo sysctl -w fs.aio-max-nr=1048576 2>/dev/null && log_ok "Set fs.aio-max-nr=1048576" || log_warn "Could not set aio-max-nr"
    fi

    # Persist the setting
    if [[ -w /etc/sysctl.conf ]] || command -v sudo &> /dev/null; then
        if ! grep -q "fs.aio-max-nr" /etc/sysctl.conf 2>/dev/null; then
            echo "fs.aio-max-nr=1048576" | sudo tee -a /etc/sysctl.conf > /dev/null 2>&1 && \
                log_ok "Persisted aio-max-nr setting" || log_warn "Could not persist setting"
        fi
    fi

    # Enable core dumps for crash debugging
    log_info "Configuring core dumps..."
    echo "/tmp/core.%e.%p.%t" | sudo tee /proc/sys/kernel/core_pattern > /dev/null 2>&1 && \
        log_ok "Set core pattern to /tmp/core.%e.%p.%t" || log_warn "Could not set core pattern"
    # Persist core pattern
    if ! grep -q "kernel.core_pattern" /etc/sysctl.conf 2>/dev/null; then
        echo "kernel.core_pattern=/tmp/core.%e.%p.%t" | sudo tee -a /etc/sysctl.conf > /dev/null 2>&1 && \
            log_ok "Persisted core pattern setting" || log_warn "Could not persist core pattern"
    fi

    # Create directories
    mkdir -p "$OUTPUT_DIR"
    log_ok "Created $OUTPUT_DIR directory"

    # Install vLLM (for running LLM backends)
    INSTALLED_VLLM=$(installed_vllm_version)
    if [[ "$INSTALLED_VLLM" == "$VLLM_VERSION" ]]; then
        log_ok "vLLM v${INSTALLED_VLLM} already installed"
    else
        [[ -n "$INSTALLED_VLLM" ]] && log_warn "vLLM v${INSTALLED_VLLM} is installed; replacing it with v${VLLM_VERSION}"
        log_info "Installing vLLM v${VLLM_VERSION} (this may take a few minutes)..."
        if install_python_packages "vllm==${VLLM_VERSION}" "numpy<2" && [[ "$(installed_vllm_version)" == "$VLLM_VERSION" ]]; then
            log_ok "vLLM v${VLLM_VERSION} installed"
        else
            SETUP_PROBLEMS+=("vLLM ${VLLM_VERSION} is not installed (python3 -m pip install 'vllm==${VLLM_VERSION}' 'numpy<2'; a virtual environment avoids most conflicts)")
        fi
    fi

    # Install tokenizers (for client-side tokenization option)
    if python3 -c "import tokenizers" 2>/dev/null; then
        log_ok "tokenizers already installed"
    elif install_python_packages tokenizers; then
        log_ok "tokenizers installed"
    else
        SETUP_PROBLEMS+=("the Python package tokenizers is not installed")
    fi

    # Pre-build Docker images (only if docker is accessible)
    if ! docker ps &> /dev/null; then
        log_warn "Docker not accessible - skipping image builds"
        log_info "After running 'newgrp docker', re-run: ./scripts/bench.sh --setup"
        SETUP_PROBLEMS+=("this user can't run docker yet (newgrp docker, then --setup again)")
    elif [[ "${DEBUG_BUILD:-}" == "true" ]]; then
        # Debug builds must be built locally
        log_info "Building Ranvier Docker image (Debug mode)..."
        docker build --build-arg BUILD_TYPE=Debug -t ranvier:latest -f Dockerfile.production . > /dev/null 2>&1 && \
            log_ok "Ranvier image built (Debug)" || SETUP_PROBLEMS+=("the Ranvier image did not build")
    else
        # Try to pull from GHCR first (much faster), fall back to local build
        log_info "Pulling Ranvier image from GHCR..."
        if docker pull "$GHCR_IMAGE" > /dev/null 2>&1; then
            docker tag "$GHCR_IMAGE" ranvier:latest
            log_ok "Ranvier image pulled from GHCR"
        elif [[ -f "Dockerfile.production" ]]; then
            log_warn "GHCR pull failed, building locally (this may take a while)..."
            docker build -t ranvier:latest -f Dockerfile.production . > /dev/null 2>&1 && \
                log_ok "Ranvier image built" || SETUP_PROBLEMS+=("the Ranvier image could be neither pulled nor built")
        fi
    fi

    if docker ps &> /dev/null && [[ -f "tests/integration/Dockerfile.locust" ]]; then
        log_info "Pre-building Locust Docker image..."
        docker build -t ranvier-locust:latest -f tests/integration/Dockerfile.locust tests/integration/ > /dev/null 2>&1 && \
            log_ok "Locust image built" || SETUP_PROBLEMS+=("the Locust image did not build")
    fi

    # Summary
    if [[ ${#SETUP_PROBLEMS[@]} -gt 0 ]]; then
        log_header "Setup Incomplete"
        for problem in "${SETUP_PROBLEMS[@]}"; do log_error "$problem"; done
        exit 1
    fi
    log_header "Setup Complete"
    echo ""
    echo "Next steps:"
    echo ""
    echo "  1. Set HuggingFace token (for gated models):"
    echo "     export HF_TOKEN=hf_your_token_here"
    echo ""
    echo "  2. Run benchmark:"
    echo "     ./scripts/bench.sh --model meta-llama/Llama-3.1-8B-Instruct --duration 10m"
    echo ""
    echo "  3. Or run with warm-up:"
    echo "     ./scripts/bench.sh --warmup --duration 10m --users 30"
    echo ""
    echo "  4. For A/B comparison (prefix vs least-loaded):"
    echo "     ./scripts/bench.sh --compare --duration 10m"
    echo ""
    exit 0
fi

# -----------------------------------------------------------------------------
# System setup (one-time)
# -----------------------------------------------------------------------------

if [[ "$SKIP_SETUP" = false ]]; then
    log_header "System Configuration"

    # Increase AIO limit for Seastar
    if [[ -w /proc/sys/fs/aio-max-nr ]] || command -v sudo &> /dev/null; then
        sudo sysctl -w fs.aio-max-nr=1048576 2>/dev/null && log_ok "Set fs.aio-max-nr=1048576" || log_warn "Could not set aio-max-nr"
    fi

    # Create reports directory
    mkdir -p "$OUTPUT_DIR"
    log_ok "Created $OUTPUT_DIR directory"
fi

# -----------------------------------------------------------------------------
# Install dependencies (optional)
# -----------------------------------------------------------------------------

if [[ "$INSTALL_DEPS" = true ]]; then
    log_header "Installing Dependencies"

    log_info "Installing vLLM v${VLLM_VERSION} (this may take a few minutes)..."
    install_python_packages "vllm==${VLLM_VERSION}" "numpy<2" || exit 1
    log_ok "vLLM v$(installed_vllm_version) installed"

    log_header "Dependencies Installed"
    echo ""
    echo "Now run your benchmark:"
    echo "  ./scripts/bench.sh --model meta-llama/Llama-3.1-8B-Instruct --duration 10m"
    echo ""
    exit 0
fi

# -----------------------------------------------------------------------------
# Dry run output
# -----------------------------------------------------------------------------

if [[ "$DRY_RUN" = true ]]; then
    log_header "Dry Run - Configuration"
    echo "  Model:           $MODEL"
    echo "  GPUs:            $TOTAL_GPUS"
    if [[ "$TP_SIZE" -gt 1 ]]; then
        echo "  Tensor Parallel: $TP_SIZE (${NUM_BACKENDS} backends)"
    fi
    echo "  Backends:        $NUM_BACKENDS"
    echo "  GPU Mem Util:    $GPU_MEM_UTIL"
    echo "  Duration:        $DURATION (per benchmark)"
    echo "  Load:            $LOAD_DESC"
    echo "  Spawn Rate:      $SPAWN_RATE/s"
    echo "  Prompt Dist:     $PROMPT_DIST"
    if [[ -n "$PROMPT_FILE" ]]; then
        echo "  Prompt File:     $PROMPT_FILE"
    fi
    echo "  Prefix Ratio:    $PREFIX_RATIO"
    [[ -n "$PREFIX_MAX_TOKENS" ]] && echo "  Prefix Max Tok:  $PREFIX_MAX_TOKENS"
    [[ -n "$NUM_PREFIXES_FLAG" ]] && echo "  Num Prefixes:    $NUM_PREFIXES_FLAG"
    echo "  Output Dir:      $OUTPUT_DIR"
    echo "  Compare Mode:    $COMPARE"
    echo "  Warmup:          $WARMUP"
    echo "  Log All:         $LOG_ALL"
    echo "  Client Tokenize: $CLIENT_TOKENIZE"
    echo "  Multi-Depth:     $MULTI_DEPTH"
    echo "  Load-Aware:      $LOAD_AWARE"
    [[ -n "$LOAD_IMBALANCE_FACTOR" ]] && echo "  Imbalance Factor: $LOAD_IMBALANCE_FACTOR"
    [[ -n "$LOAD_IMBALANCE_FLOOR" ]] && echo "  Imbalance Floor:  $LOAD_IMBALANCE_FLOOR"
    [[ -n "$HASH_STRATEGY" ]] && echo "  Hash Strategy:   $HASH_STRATEGY"
    [[ -n "${PROMPT_SAMPLING:-}" ]] && echo "  Prompt Sampling: $PROMPT_SAMPLING"
    [[ -n "$IMAGE_FLAG" ]] && echo "  Ranvier Image:   $IMAGE_FLAG"
    [[ -n "$BOUNDED_LOAD_EPSILON" ]] && echo "  Bounded Epsilon: $BOUNDED_LOAD_EPSILON"
    [[ -n "$CACHE_RESIDENCY_THRESHOLD" ]] && echo "  Residency Thresh: $CACHE_RESIDENCY_THRESHOLD"
    [[ -n "$REPLICATION" ]] && echo "  Replication:     max_holders=$REPLICATION"
    [[ -n "$CHAT_TEMPLATE" ]] && echo "  Chat Template:   $CHAT_TEMPLATE"
    [[ -n "$TOKENIZER" ]] && echo "  Tokenizer:       $TOKENIZER"
    echo "  Max Tokens:      $MAX_TOKENS"
    echo "  Stop Timeout:    ${STOP_TIMEOUT}s"
    echo "  vLLM Version:    $VLLM_VERSION"
    echo "  Skip vLLM:       $SKIP_VLLM"
    if [[ ${#VLLM_ENDPOINTS[@]} -gt 0 ]]; then
        echo "  vLLM Endpoints:  ${VLLM_ENDPOINTS[*]}"
    else
        echo "  vLLM Host:       $VLLM_HOST"
    fi

    # Calculate and display total estimated benchmark time
    DURATION_SECS=$(parse_duration "$DURATION")
    TOTAL_SECS=$DURATION_SECS
    if [[ "$WARMUP" = true ]]; then
        WARMUP_SECS=$(parse_duration "$DEFAULT_WARMUP_DURATION")
        TOTAL_SECS=$((TOTAL_SECS + WARMUP_SECS + 10))  # +10s pause after warmup
        # --compare warms each arm, so a second warm-up run.
        [[ "$COMPARE" = true ]] && TOTAL_SECS=$((TOTAL_SECS + WARMUP_SECS + 10))
    fi
    if [[ "$COMPARE" = true ]]; then
        TOTAL_SECS=$((TOTAL_SECS + DURATION_SECS + 30))  # Second benchmark + 30s pause
    fi
    TOTAL_MINS=$((TOTAL_SECS / 60))
    TOTAL_SECS_REM=$((TOTAL_SECS % 60))
    echo ""
    echo -e "  ${BOLD}Est. Total Time: ${TOTAL_MINS}m ${TOTAL_SECS_REM}s${NC} (benchmark time only, excludes setup)"

    echo ""
    if [[ "$SKIP_VLLM" = false ]]; then
        if [[ "$TP_SIZE" -gt 1 ]]; then
            log_info "Would start $NUM_BACKENDS vLLM instances (TP=$TP_SIZE) on ports $DEFAULT_VLLM_PORT_START-$((DEFAULT_VLLM_PORT_START + NUM_BACKENDS - 1))"
        else
            log_info "Would start $NUM_BACKENDS vLLM instances on ports $DEFAULT_VLLM_PORT_START-$((DEFAULT_VLLM_PORT_START + NUM_BACKENDS - 1))"
        fi
    else
        if [[ ${#VLLM_ENDPOINTS[@]} -gt 0 ]]; then
            log_info "Would use ${#VLLM_ENDPOINTS[@]} external vLLM endpoints"
        else
            log_info "Would use $NUM_BACKENDS external vLLM endpoints at $VLLM_HOST:$DEFAULT_VLLM_PORT_START-$((DEFAULT_VLLM_PORT_START + NUM_BACKENDS - 1))"
        fi
    fi
    if [[ "$KV_EVENTS" = true ]]; then
        log_info "Would enable native KV events: vLLM --kv-events-config (zmq on ports ${KV_EVENTS_PORT_START}-$((KV_EVENTS_PORT_START + NUM_BACKENDS - 1)), replay +${KV_EVENTS_REPLAY_OFFSET}), RANVIER_KV_EVENTS_ENABLED=true, backends registered with kv_events_port"
    fi
    log_info "Would start Ranvier cluster (3 nodes)"
    if [[ "$WARMUP" = true ]]; then
        log_info "Would run warm-up ($DEFAULT_WARMUP_DURATION, $LOAD_DESC)"
    fi
    if [[ "$COMPARE" = true ]]; then
        log_info "Would run benchmark 1: ${BASELINE_LABEL} baseline, mode ${BASELINE_MODE} ($DURATION, $LOAD_DESC)"
        log_info "Would pause 30s between benchmarks"
        log_info "Would run benchmark 2: Prefix-Aware ($DURATION, $LOAD_DESC)"
    else
        log_info "Would run Locust benchmark ($DURATION, $LOAD_DESC)"
    fi
    exit 0
fi

# -----------------------------------------------------------------------------
# From here on this run owns the containers (and vLLM, unless --skip-vllm)
# -----------------------------------------------------------------------------

PROMPT_FILE_SHA=""
[[ -n "$PROMPT_FILE" ]] && PROMPT_FILE_SHA=$(sha256sum "$PROMPT_FILE" | cut -c1-16)
# The locustfile reads these; exported here so the estimate, the manifest and Locust agree.
[[ -n "$PREFIX_MAX_TOKENS" ]] && export LARGE_PREFIX_MAX_TOKENS="$PREFIX_MAX_TOKENS"
[[ -n "$PROMPT_FILE" ]] && log_ok "Prompt file: $PROMPT_FILE (sampling: ${PROMPT_SAMPLING:-random})"

# Two runs at once would stop each other's containers and vLLM.
OTHER_RUN=$(cat "$RUN_PID_FILE" 2>/dev/null || true)
if [[ "$OTHER_RUN" =~ ^[0-9]+$ && "$OTHER_RUN" != "$$" ]] \
        && tr '\0' ' ' < "/proc/$OTHER_RUN/cmdline" 2>/dev/null | grep -q 'bench\.sh'; then
    log_error "Another bench.sh is running (process $OTHER_RUN). Stop it or wait for it."
    exit 1
fi
echo "$$" > "$RUN_PID_FILE"
trap cleanup EXIT
trap 'on_signal 130' INT
trap 'on_signal 143' TERM
trap 'on_signal 129' HUP
preflight_check

# -----------------------------------------------------------------------------
# Docker images (before vLLM: a failure here should not cost GPU time)
# -----------------------------------------------------------------------------

log_header "Preparing Docker Images"

build_image() {  # build_image <tag> <docker build arguments...>
    local tag="$1" log="${TMPDIR:-/tmp}/${1%%:*}_image_build.log"; shift
    if ! docker build -t "$tag" "$@" > "$log" 2>&1; then
        log_error "Building $tag failed; the end of $log:"
        tail -20 "$log"
        exit 1
    fi
}

# Get Ranvier image if needed
if [[ "${DEBUG_BUILD:-}" == "true" ]]; then
    # Debug builds must be built locally
    log_info "Debug build requested - building with debug symbols..."
    build_image ranvier:latest --build-arg BUILD_TYPE=Debug -f Dockerfile.production .
    log_ok "Ranvier image built (Debug)"
elif [[ -n "$IMAGE_FLAG" ]]; then
    # The operator names the server to measure, so its age against this checkout
    # doesn't matter. The compose file reads RANVIER_IMAGE.
    if ! docker image inspect "$IMAGE_FLAG" &> /dev/null; then
        log_info "Pulling $IMAGE_FLAG..."
        docker pull "$IMAGE_FLAG" || { log_error "Could not pull $IMAGE_FLAG"; exit 1; }
    fi
    export RANVIER_IMAGE="$IMAGE_FLAG"
    log_ok "Benchmarking $IMAGE_FLAG"
elif [[ "$BUILD_IMAGE" = true ]]; then
    # Forced local build: the only way branch C++ changes reach the benchmark
    # (GHCR tracks main, and an existing ranvier:latest is reused blindly).
    log_info "Building Ranvier image from this checkout (--build-image)..."
    build_image ranvier:latest -f Dockerfile.production .
    log_ok "Ranvier image built from commit $(git rev-parse --short HEAD 2>/dev/null || echo 'unknown')"
elif ! docker image inspect ranvier:latest &> /dev/null; then
    # Try to pull from GHCR first (much faster), fall back to local build
    log_info "Pulling Ranvier image from GHCR..."
    if docker pull "$GHCR_IMAGE" > /dev/null 2>&1; then
        docker tag "$GHCR_IMAGE" ranvier:latest
        PULLED_FROM_GHCR=true
        log_ok "Ranvier image pulled from GHCR (tracks main — not this branch's C++ changes)"
    else
        log_warn "GHCR pull failed, building locally..."
        build_image ranvier:latest -f Dockerfile.production .
        BUILT_FALLBACK=true
        log_ok "Ranvier image built"
    fi
else
    # Reusing an existing image is the classic way to benchmark the wrong
    # server: the checkout moves (branch with C++ changes) but ranvier:latest
    # does not, and the manifest still records the checkout's commit. Refuse
    # when the image predates the newest commit that touched the server
    # sources, unless --allow-stale-image says the operator knows.
    IMAGE_CREATED_RAW=$(docker image inspect -f '{{.Created}}' ranvier:latest 2>/dev/null)
    IMAGE_CREATED=$(echo "$IMAGE_CREATED_RAW" | cut -dT -f1)
    IMAGE_TS=$(date -d "$IMAGE_CREATED_RAW" +%s 2>/dev/null || echo 0)
    SRC_TS=$(git log -1 --format=%ct -- src CMakeLists.txt Dockerfile.production 2>/dev/null || echo 0)
    SRC_DESC=$(git log -1 --format='%h %s' -- src CMakeLists.txt Dockerfile.production 2>/dev/null || echo unknown)
    if [[ "$IMAGE_TS" -gt 0 && "$SRC_TS" -gt 0 && "$IMAGE_TS" -lt "$SRC_TS" ]]; then
        if [[ "$ALLOW_STALE_IMAGE" = true ]]; then
            log_warn "ranvier:latest (built $(date -d "@$IMAGE_TS" '+%Y-%m-%d %H:%M' 2>/dev/null)) predates the newest server-source commit ($SRC_DESC); running anyway (--allow-stale-image). The manifest records this."
        else
            log_error "ranvier:latest was built $(date -d "@$IMAGE_TS" '+%Y-%m-%d %H:%M' 2>/dev/null), BEFORE the newest commit touching src/ in this checkout:"
            log_error "  $SRC_DESC ($(date -d "@$SRC_TS" '+%Y-%m-%d %H:%M' 2>/dev/null))"
            log_error "The run would benchmark a server that does not contain that change, while the manifest records this commit."
            log_error "Fix: ./scripts/bench.sh --build-image ...   (or: docker build -t ranvier:latest -f Dockerfile.production .)"
            log_error "Override only if you know the image is right: --allow-stale-image"
            exit 1
        fi
    else
        log_info "Using existing ranvier:latest (created ${IMAGE_CREATED:-unknown}; newest server-source commit: $SRC_DESC) — pass --build-image to rebuild from this checkout"
    fi
    if [[ -n "$(git status --porcelain -- src CMakeLists.txt 2>/dev/null)" ]]; then
        log_warn "Uncommitted changes under src/ — the existing image cannot contain them; pass --build-image if they are the change under test."
    fi
fi

# Record what server actually ran, independent of the checkout's commit.
SERVER_IMAGE_REF="${RANVIER_IMAGE:-ranvier:latest}"
SERVER_IMAGE_ID=$(docker image inspect -f '{{.Id}}' "$SERVER_IMAGE_REF" 2>/dev/null | sed 's/^sha256://' | cut -c1-12)
SERVER_IMAGE_CREATED=$(docker image inspect -f '{{.Created}}' "$SERVER_IMAGE_REF" 2>/dev/null)
SERVER_IMAGE_TAGS=$(docker image inspect -f '{{join .RepoTags " "}}' "$SERVER_IMAGE_REF" 2>/dev/null)
SERVER_IMAGE_DIGESTS=$(docker image inspect -f '{{join .RepoDigests " "}}' "$SERVER_IMAGE_REF" 2>/dev/null)
SERVER_IMAGE_SOURCE="existing"
[[ "$BUILD_IMAGE" = true || "${DEBUG_BUILD:-}" == "true" || "${BUILT_FALLBACK:-false}" = true ]] && SERVER_IMAGE_SOURCE="built_from_checkout"
[[ "${PULLED_FROM_GHCR:-false}" = true ]] && SERVER_IMAGE_SOURCE="ghcr_main"
[[ -n "$IMAGE_FLAG" ]] && SERVER_IMAGE_SOURCE="image_flag"
log_info "Server image: $SERVER_IMAGE_REF, id $SERVER_IMAGE_ID, tags: ${SERVER_IMAGE_TAGS:-none}"

# Build locust image unconditionally: the locustfiles are baked into the image
# (Dockerfile.locust COPY), so reusing a stale image silently runs an outdated
# workload. With layer caching this is a no-op when nothing changed.
log_info "Building Locust image..."
build_image ranvier-locust:latest -f tests/integration/Dockerfile.locust tests/integration/
log_ok "Locust image ready"

# -----------------------------------------------------------------------------
# Start vLLM backends
# -----------------------------------------------------------------------------

BACKENDS_VISIBLE=true   # false: the operator said to go on although this host can't reach them
if [[ "$SKIP_VLLM" = false ]]; then
    log_header "Starting vLLM Backends"

    # The installed vLLM must be the version the run is labelled with
    INSTALLED_VLLM=$(installed_vllm_version)
    if [[ "$INSTALLED_VLLM" != "$VLLM_VERSION" ]]; then
        log_error "vLLM ${VLLM_VERSION} is needed, but ${INSTALLED_VLLM:-none} is installed."
        log_info "Install it:  $0 --install-deps${INSTALLED_VLLM:+   (or pass --vllm-version $INSTALLED_VLLM)}"
        exit 1
    fi

    # Download the model once, before eight processes wait for it and the start-up
    # limit below runs. vLLM reads the same Hugging Face cache.
    if [[ ! -d "$MODEL" ]]; then
        log_info "Downloading $MODEL (skipped when it is in the Hugging Face cache)..."
        if ! python3 -c 'import sys
from huggingface_hub import snapshot_download
snapshot_download(sys.argv[1], allow_patterns=["*.safetensors", "*.json", "*.model", "*.txt", "*.jinja"],
                  ignore_patterns=["original/*"])' "$MODEL"; then
            log_warn "The download failed (see above). vLLM will try by itself."
        fi
    fi

    for ((i=0; i<NUM_BACKENDS; i++)); do
        PORT=$((DEFAULT_VLLM_PORT_START + i))
        LOG_FILE="${VLLM_LOG_DIR}/vllm_gpu${i}.log"
        # Each vLLM instance needs a unique MASTER_PORT for PyTorch distributed
        # to avoid port conflicts when running multiple instances
        DIST_PORT=$((29500 + i))

        # Compute CUDA_VISIBLE_DEVICES for this instance
        if [[ "$TP_SIZE" -gt 1 ]]; then
            # Multi-GPU: assign a contiguous range of GPUs
            GPU_START=$((i * TP_SIZE))
            GPU_IDS=""
            for ((g=GPU_START; g<GPU_START+TP_SIZE; g++)); do
                [[ -n "$GPU_IDS" ]] && GPU_IDS+=","
                GPU_IDS+="$g"
            done
            log_step "$((i+1))" "$NUM_BACKENDS" "GPUs $GPU_IDS: Starting vLLM on :$PORT (TP=$TP_SIZE)..."
        else
            GPU_IDS=$i
            log_step "$((i+1))" "$NUM_BACKENDS" "GPU $i: Starting vLLM on :$PORT..."
        fi

        # --kv-events: vLLM publishes block-granular KV-cache events
        # (BlockStored / BlockRemoved / AllBlocksCleared) over ZMQ PUB; Ranvier's
        # native subscriber (kv_events.enabled, WITH_KV_EVENTS) mirrors each
        # backend's cache block-exactly instead of estimating residency from the
        # /metrics scrape. One publisher per instance on all interfaces so the
        # Ranvier containers reach it over the docker bridge; the replay ROUTER
        # socket (sequence-gap recovery) sits +100. The endpoint MUST be
        # "tcp://*:PORT": vLLM's publisher binds only when the endpoint contains
        # "*" and connect()s otherwise, so "tcp://0.0.0.0:PORT" published into
        # the void (2026-10-10, first contact: two runs with kv_ops=0).
        # VLLM_KV_EVENTS_USE_INT_BLOCK_HASHES=1 makes vLLM send 64-bit int block
        # hashes instead of 32-byte sha256 strings; the decoder accepts both,
        # ints are a quarter of the bytes. The between-arm /reset_prefix_cache
        # shows up on the stream as AllBlocksCleared.
        KV_EVENTS_VLLM_ARGS=()
        KV_EVENTS_VLLM_ENV=()
        if [[ "$KV_EVENTS" = true ]]; then
            KV_PUB_PORT=$((KV_EVENTS_PORT_START + i))
            KV_REPLAY_PORT=$((KV_PUB_PORT + KV_EVENTS_REPLAY_OFFSET))
            KV_EVENTS_VLLM_ARGS=(--kv-events-config "{\"enable_kv_cache_events\": true, \"publisher\": \"zmq\", \"endpoint\": \"tcp://*:${KV_PUB_PORT}\", \"replay_endpoint\": \"tcp://*:${KV_REPLAY_PORT}\"}")
            KV_EVENTS_VLLM_ENV=(VLLM_KV_EVENTS_USE_INT_BLOCK_HASHES=1)
        fi

        # VLLM_SERVER_DEV_MODE=1: vLLM exposes POST /reset_prefix_cache (used
        # between --compare arms, see reset_vllm_prefix_cache) only as a
        # "development" endpoint behind this env var; without it the call is a
        # 404 (observed on vLLM 0.15.1, 2026-10-08) and the arms carry over KV.
        env CUDA_VISIBLE_DEVICES=$GPU_IDS HF_TOKEN="${HF_TOKEN:-}" MASTER_PORT=$DIST_PORT \
            VLLM_SERVER_DEV_MODE=1 "${KV_EVENTS_VLLM_ENV[@]}" \
            python3 -m vllm.entrypoints.openai.api_server \
            --model "$MODEL" \
            --host 0.0.0.0 \
            --port "$PORT" \
            --enable-prefix-caching \
            --gpu-memory-utilization "$GPU_MEM_UTIL" \
            --disable-frontend-multiprocessing \
            ${MAX_MODEL_LEN:+--max-model-len "$MAX_MODEL_LEN"} \
            $( [[ "$TP_SIZE" -gt 1 ]] && echo "--tensor-parallel-size $TP_SIZE" ) \
            "${KV_EVENTS_VLLM_ARGS[@]}" \
            > "$LOG_FILE" 2>&1 &

        VLLM_PIDS+=($!)
    done

    # Wait for all vLLM instances to be healthy
    log_info "Waiting for vLLM backends to be ready..."

    MAX_WAIT=600  # 10 minutes; a process that dies is noticed at once
    WAIT_INTERVAL=5
    ELAPSED=0

    while [[ $ELAPSED -lt $MAX_WAIT ]]; do
        ALL_HEALTHY=true

        for ((i=0; i<NUM_BACKENDS; i++)); do
            PORT=$((DEFAULT_VLLM_PORT_START + i))
            if ! curl -sf --connect-timeout 2 "http://localhost:$PORT/health" > /dev/null 2>&1; then
                ALL_HEALTHY=false
                break
            fi
        done

        if [[ "$ALL_HEALTHY" = true ]]; then
            break
        fi

        # Check if any vLLM process died
        for ((i=0; i<${#VLLM_PIDS[@]}; i++)); do
            if ! kill -0 "${VLLM_PIDS[$i]}" 2>/dev/null; then
                # Keep the dead instance's log under the output dir: the next run
                # overwrites /tmp/vllm_gpu${i}.log, which is how the cause of the
                # 2026-10-06 rebaseline run 8 (engine-core init failure on GPU 5,
                # 47 s in) was lost before anyone read it.
                mkdir -p "$OUTPUT_DIR"
                KEPT_LOG="${OUTPUT_DIR}/vllm_gpu${i}_startup_failure_$(date +%Y%m%d_%H%M%S).log"
                cp "${VLLM_LOG_DIR}/vllm_gpu${i}.log" "$KEPT_LOG" 2>/dev/null || true
                log_error "vLLM instance $i died during start-up. Log kept at $KEPT_LOG (tail below)"
                tail -40 "${VLLM_LOG_DIR}/vllm_gpu${i}.log" 2>/dev/null | grep -v '^\s*$' | tail -25
                exit 1
            fi
        done

        sleep $WAIT_INTERVAL
        ELAPSED=$((ELAPSED + WAIT_INTERVAL))
        echo -ne "\r  Waiting... ${ELAPSED}s / ${MAX_WAIT}s"
    done

    echo ""

    if [[ "$ALL_HEALTHY" = true ]]; then
        # --kv-events: prove each publisher is actually listening before Ranvier
        # subscribes. The engine binds the PUB socket during init, so by the time
        # the API server is healthy the port is either listening or never will be
        # (a connect()ing publisher, see the endpoint note above, shows nothing).
        if [[ "$KV_EVENTS" = true ]]; then
            for ((i=0; i<NUM_BACKENDS; i++)); do
                KV_PUB_PORT=$((KV_EVENTS_PORT_START + i))
                if ss -ltn 2>/dev/null | grep -qE "[:.]${KV_PUB_PORT}[[:space:]]"; then
                    log_ok "Instance $i: KV-event publisher listening on :${KV_PUB_PORT}"
                else
                    log_warn "Instance $i: nothing is listening on KV-event publisher port :${KV_PUB_PORT}; Ranvier's subscriber will receive no events from it (check --kv-events-config in ${VLLM_LOG_DIR}/vllm_gpu${i}.log)"
                fi
            done
        fi
        for ((i=0; i<NUM_BACKENDS; i++)); do
            PORT=$((DEFAULT_VLLM_PORT_START + i))
            if [[ "$TP_SIZE" -gt 1 ]]; then
                GPU_START=$((i * TP_SIZE))
                GPU_END=$((GPU_START + TP_SIZE - 1))
                log_ok "Instance $i (GPUs $GPU_START-$GPU_END): vLLM healthy on :$PORT"
            else
                log_ok "GPU $i: vLLM healthy on :$PORT"
            fi
        done
    else
        log_error "vLLM backends did not become healthy within ${MAX_WAIT}s"
        exit 1
    fi
else
    log_header "Using External vLLM"

    FAILED=0
    for ((i=0; i<NUM_BACKENDS; i++)); do
        if curl -sf --connect-timeout 5 "http://${BACKEND_HOSTS[$i]}:${BACKEND_PORTS[$i]}/health" > /dev/null 2>&1; then
            log_ok "Backend $((i+1)): ${BACKEND_HOSTS[$i]}:${BACKEND_PORTS[$i]} healthy"
        else
            log_warn "Backend $((i+1)): ${BACKEND_HOSTS[$i]}:${BACKEND_PORTS[$i]} unreachable"
            FAILED=$((FAILED + 1))
        fi
    done

    if [[ $FAILED -gt 0 ]]; then
        log_warn "$FAILED endpoint(s) unreachable from this host"
        log_info "Docker containers may still be able to reach them"
        REPLY=n
        read -p "Continue anyway? [y/N] " -n 1 -r || true
        echo
        if [[ ! $REPLY =~ ^[Yy]$ ]]; then
            log_error "Aborted."
            exit 1
        fi
        BACKENDS_VISIBLE=false
    fi
fi

# What vLLM itself says it is, for the manifest and the compare header.
if [[ "$BACKENDS_VISIBLE" = true ]]; then
    RUNNING_VLLM=$(curl -sf --max-time 10 "http://${BACKEND_HOSTS[0]}:${BACKEND_PORTS[0]}/version" 2>/dev/null \
        | sed -n 's/.*"version"[^"]*"\([^"]*\)".*/\1/p' || true)
    if [[ -n "$RUNNING_VLLM" && "$RUNNING_VLLM" != "$VLLM_VERSION" ]]; then
        log_warn "The backends run vLLM $RUNNING_VLLM, not $VLLM_VERSION; the manifest records $RUNNING_VLLM"
        VLLM_VERSION="$RUNNING_VLLM"
    fi
fi

# -----------------------------------------------------------------------------
# Settings of the Ranvier cluster (the servers read them from this environment)
# -----------------------------------------------------------------------------

log_header "Ranvier Settings"

# Export multi-depth routing setting for docker-compose
if [[ "$MULTI_DEPTH" = true ]]; then
    export RANVIER_ENABLE_MULTI_DEPTH_ROUTING=true
    log_info "Multi-depth routing enabled (Option C)"
fi

# Export load-aware routing settings for docker-compose. --no-load-aware wins;
# otherwise an explicit host env RANVIER_LOAD_AWARE_ROUTING=false is honored
# (it used to be silently overwritten to true, which turned a "pure affinity"
# leg into another default-config run; the manifest records the effective value).
if [[ "$LOAD_AWARE" = false ]]; then
    export RANVIER_LOAD_AWARE_ROUTING=false
    log_info "Load-aware routing disabled (pure affinity mode, --no-load-aware)"
elif [[ "${RANVIER_LOAD_AWARE_ROUTING:-true}" == "false" ]]; then
    export RANVIER_LOAD_AWARE_ROUTING=false
    log_info "Load-aware routing disabled (pure affinity mode, RANVIER_LOAD_AWARE_ROUTING=false in env)"
else
    export RANVIER_LOAD_AWARE_ROUTING=true
fi
if [[ -n "$LOAD_IMBALANCE_FACTOR" ]]; then
    export RANVIER_LOAD_IMBALANCE_FACTOR="$LOAD_IMBALANCE_FACTOR"
    log_info "Load imbalance factor: $LOAD_IMBALANCE_FACTOR"
fi
if [[ -n "$LOAD_IMBALANCE_FLOOR" ]]; then
    export RANVIER_LOAD_IMBALANCE_FLOOR="$LOAD_IMBALANCE_FLOOR"
    log_info "Load imbalance floor: $LOAD_IMBALANCE_FLOOR"
fi
if [[ -n "$HASH_STRATEGY" ]]; then
    export RANVIER_HASH_STRATEGY="$HASH_STRATEGY"
    log_info "Hash strategy: $HASH_STRATEGY"
fi
if [[ -n "$MISS_PLACEMENT" ]]; then
    export RANVIER_MISS_PLACEMENT="$MISS_PLACEMENT"
    log_info "Cache-miss placement: $MISS_PLACEMENT"
fi
if [[ -n "$BOUNDED_LOAD_EPSILON" ]]; then
    export RANVIER_BOUNDED_LOAD_EPSILON="$BOUNDED_LOAD_EPSILON"
    log_info "Bounded-load epsilon: $BOUNDED_LOAD_EPSILON"
fi
# --kv-events, server side. The compose file forwards RANVIER_KV_EVENTS_ENABLED
# to all three nodes; each backend's publisher port reaches every node through
# Locust's POST /admin/backends?kv_events_port=... (KV_EVENTS_ARGS below), the
# admin-API form of the static-YAML / K8s-annotation opt-in.
KV_EVENTS_ARGS=()
if [[ "$KV_EVENTS" = true ]]; then
    export RANVIER_KV_EVENTS_ENABLED=true
    case "$KV_EVENTS_MATERIALIZE" in
        on)  export RANVIER_KV_EVENTS_MATERIALIZE=true ;;
        off) export RANVIER_KV_EVENTS_MATERIALIZE=false ;;
    esac
    if [[ -n "$KV_EVENTS_DEPTH" ]]; then
        export RANVIER_KV_EVENTS_MAX_INDEXED_TOKEN_DEPTH="$KV_EVENTS_DEPTH"
    fi
    KV_EVENTS_ARGS=(-e "KV_EVENTS_PORT_START=$KV_EVENTS_PORT_START" -e "KV_EVENTS_REPLAY_PORT_START=$((KV_EVENTS_PORT_START + KV_EVENTS_REPLAY_OFFSET))")
    log_info "Native KV events: vLLM --kv-events-config zmq on ports ${KV_EVENTS_PORT_START}-$((KV_EVENTS_PORT_START + NUM_BACKENDS - 1)) (replay +${KV_EVENTS_REPLAY_OFFSET}); RANVIER_KV_EVENTS_ENABLED=true"
    if [[ "$SKIP_VLLM" = true || ${#VLLM_ENDPOINTS[@]} -gt 0 ]]; then
        log_warn "--kv-events with externally managed vLLM: backend i must already publish on port $((KV_EVENTS_PORT_START))+i-1 of its own host (--kv-events-config), or the subscriber connects to nothing and the compare header shows router_native_kv_ops_total=0."
    fi
fi
# --replication: replication by diversion (BACKLOG section 28).
if [[ -n "$REPLICATION" ]]; then
    export RANVIER_REPLICATION_MAX_HOLDERS="$REPLICATION"
    log_info "Replication by diversion: max_holders=$REPLICATION (RANVIER_REPLICATION_MAX_HOLDERS)"
    if [[ "$REPLICATION" -ge 1 && "$KV_EVENTS" != true ]]; then
        log_warn "--replication $REPLICATION without --kv-events: no native stream means no verified holders, so replication cannot fire and this run measures plain least-loaded spillover."
    fi
fi
# --chat-template / --tokenizer (BACKLOG section 29). The native KV index only
# answers for a request when Ranvier tokenizes exactly as vLLM does, so with
# --kv-events the model's own tokenizer.json is the default: vLLM ran on this
# host and left it in the Hugging Face cache. A snapshot's tokenizer.json is a
# symlink into ../../blobs, so the resolved file is bind-mounted on its own
# (mounting the snapshot directory would leave the link dangling).
resolve_hf_tokenizer() {
    local hub="${HF_HUB_CACHE:-${HF_HOME:-$HOME/.cache/huggingface}/hub}"
    local snapshots="$hub/models--${1//\//--}/snapshots"
    ls -t "$snapshots"/*/tokenizer.json 2>/dev/null | head -1
}
[[ -n "$CHAT_TEMPLATE" ]] && export RANVIER_CHAT_TEMPLATE_FORMAT="$CHAT_TEMPLATE"
if [[ -z "$TOKENIZER" && "$KV_EVENTS" = true ]]; then
    TOKENIZER="$(resolve_hf_tokenizer "$MODEL")"
    if [[ -n "$TOKENIZER" ]]; then
        log_info "Tokenizer: $TOKENIZER (model's own, from the Hugging Face cache)"
    else
        log_warn "--kv-events: no tokenizer.json for $MODEL in the Hugging Face cache (${HF_HUB_CACHE:-${HF_HOME:-$HOME/.cache/huggingface}/hub}); pass --tokenizer PATH. Falling back to the bundled GPT-2 tokenizer."
    fi
fi
if [[ -n "$TOKENIZER" ]]; then
    export RANVIER_TOKENIZER_HOST_FILE="$(readlink -f "$TOKENIZER")"
    export RANVIER_TOKENIZER_PATH="/app/tokenizer/tokenizer.json"
fi
TOKENIZER_ALIGNMENT_WARNING=""
if [[ "$KV_EVENTS" = true ]]; then
    if [[ -z "$TOKENIZER" ]]; then
        TOKENIZER_ALIGNMENT_WARNING="Ranvier uses the bundled GPT-2 tokenizer"
    fi
    if [[ "${RANVIER_CHAT_TEMPLATE_FORMAT:-none}" == "none" ]]; then
        TOKENIZER_ALIGNMENT_WARNING="${TOKENIZER_ALIGNMENT_WARNING:+$TOKENIZER_ALIGNMENT_WARNING and }the chat template is 'none'"
    fi
    if [[ -n "$TOKENIZER_ALIGNMENT_WARNING" ]]; then
        log_warn "--kv-events but ${TOKENIZER_ALIGNMENT_WARNING}: Ranvier will not tokenize as vLLM does, so native KV events can never match a routing key (router_native_routing_key_matches_total stays 0). Pass --chat-template and --tokenizer (BACKLOG section 29)."
    fi
fi
# Residency routing toggle (#527). The flag takes precedence over a bare
# RANVIER_CACHE_RESIDENCY_THRESHOLD=... env prefix; both reach the servers now
# that docker-compose.benchmark-real.yml passes the variable through.
if [[ -n "$CACHE_RESIDENCY_THRESHOLD" ]]; then
    export RANVIER_CACHE_RESIDENCY_THRESHOLD="$CACHE_RESIDENCY_THRESHOLD"
    log_info "Cache-residency threshold: $CACHE_RESIDENCY_THRESHOLD"
fi
# The scheduler runs in the servers, so they need the setting when they start.
if [[ "$PRIORITY_QUEUE" = true ]]; then
    export RANVIER_BACKPRESSURE_ENABLE_PRIORITY_QUEUE=true
    log_info "Priority queue scheduler enabled; Locust simulates agents"
fi
# Only the variables named in the compose file reach the containers.
for var in $(compgen -e | grep '^RANVIER_' || true); do
    if ! grep -q "\${$var[:}]" docker-compose.benchmark-real.yml; then
        log_warn "$var is set, but docker-compose.benchmark-real.yml doesn't pass it to the servers: it has NO effect"
    fi
done

# Effective routing config the server is about to launch with. Printed at
# second 0 so a misconfigured load-aware experiment is caught immediately
# rather than after a 30-minute run. --no-load-aware and
# --load-imbalance-factor/floor are the preferred way to override load-aware
# behavior; a `RANVIER_LOAD_AWARE_ROUTING=false ./bench.sh` env prefix is
# honored too (see the export above).
# KV-cache regime. Prefix routing can only pay off when the hot prefix set does
# not fit in one backend's KV cache but does fit when split across backends;
# below that, the baseline already hits, and above it every backend thrashes
# whatever the router does. Record both sides so each run states its regime.
# vLLM prints its capacity at startup: V1 "GPU KV cache size: N tokens",
# V0 "# GPU blocks: N" (16-token blocks). External/--skip-vllm backends: unknown.
KV_CACHE_TOKENS_JSON="{}"
KV_CACHE_TOKENS_MIN=""
capture_kv_capacity() {
    local json="" sep="" i tokens blocks
    for ((i=0; i<NUM_BACKENDS; i++)); do
        # With --skip-vllm these files, if any, are left over from an earlier run.
        [[ "$SKIP_VLLM" = true ]] && break
        local log="${VLLM_LOG_DIR}/vllm_gpu${i}.log"
        [[ -f "$log" ]] || continue
        tokens=$(grep -oE 'GPU KV cache size: *[0-9,]+ tokens' "$log" | tail -1 | grep -oE '[0-9,]+ tokens' | tr -d ', tokens' || true)
        if [[ -z "$tokens" ]]; then
            blocks=$(grep -oE '# GPU blocks: *[0-9]+' "$log" | tail -1 | grep -oE '[0-9]+$' || true)
            [[ -n "$blocks" ]] && tokens=$((blocks * 16))
        fi
        [[ -n "$tokens" ]] || continue
        json+="${sep}\"$((i+1))\": $tokens"; sep=", "
        if [[ -z "$KV_CACHE_TOKENS_MIN" || "$tokens" -lt "$KV_CACHE_TOKENS_MIN" ]]; then
            KV_CACHE_TOKENS_MIN="$tokens"
        fi
    done
    KV_CACHE_TOKENS_JSON="{${json}}"
}
capture_kv_capacity
# Prefix working set the stress workload keeps hot: NUM_LARGE_PREFIXES prefixes
# of LARGE_PREFIX_MIN..MAX tokens (locustfile defaults 50, 2000..8000; the
# --prefix-max-tokens flag raises MAX). Mean size x count, as an estimate.
_WS_MIN="${LARGE_PREFIX_MIN_TOKENS:-2000}"
_WS_MAX="${LARGE_PREFIX_MAX_TOKENS:-8000}"
PREFIX_WORKING_SET_TOKENS=$(( ${NUM_LARGE_PREFIXES:-50} * (_WS_MIN + _WS_MAX) / 2 ))

log_header "Effective Routing Config"
log_info "RANVIER_ROUTING_MODE          = ${RANVIER_ROUTING_MODE:-prefix} (default prefix)"
log_info "RANVIER_LOAD_AWARE_ROUTING    = ${RANVIER_LOAD_AWARE_ROUTING}"
log_info "RANVIER_LOAD_IMBALANCE_FACTOR = ${RANVIER_LOAD_IMBALANCE_FACTOR:-2.0 (compose default)}"
log_info "RANVIER_LOAD_IMBALANCE_FLOOR  = ${RANVIER_LOAD_IMBALANCE_FLOOR:-2 (compose default)}"
log_info "RANVIER_HASH_STRATEGY         = ${RANVIER_HASH_STRATEGY:-bounded_load (compose default)}"
log_info "RANVIER_BOUNDED_LOAD_EPSILON  = ${RANVIER_BOUNDED_LOAD_EPSILON:-1.0 (compose default)}"
log_info "RANVIER_MISS_PLACEMENT        = ${RANVIER_MISS_PLACEMENT:-least_loaded (compose default)}"
# Residency routing (#527) is a SECOND diversion mechanism, on by default
# (threshold 0.2). It is NOT controlled by --no-load-aware — only by
# --cache-residency-threshold (or the env var; 0.0 disables). Surfaced here
# because a silently-on residency threshold confounds any load-aware A/B.
log_info "RANVIER_CACHE_RESIDENCY_THRESHOLD = ${RANVIER_CACHE_RESIDENCY_THRESHOLD:-0.2 (compose default — residency routing ON)}"
if [[ "$LOAD_AWARE" = true ]]; then
    log_warn "Load-aware routing is ON. For a no-diversion A/B, pass --no-load-aware AND set RANVIER_CACHE_RESIDENCY_THRESHOLD=0.0."
fi
if [[ "${RANVIER_CACHE_RESIDENCY_THRESHOLD:-0.2}" != "0.0" ]]; then
    log_warn "Residency routing is ON (threshold=${RANVIER_CACHE_RESIDENCY_THRESHOLD:-0.2}). It diverts ART hits independently of load-aware."
fi
# Workload knob: unique large-prefix count. With 8 backends, the default 5
# pins all prefixes to <=5 backends under pure affinity (forced concentration,
# Gini ~0.5). Raise (e.g. 50) to relax that. Auditable here because it changes
# how to read the per-backend distribution.
# Fallback literal must match locustfile_real.py's NUM_LARGE_PREFIXES default: it
# is only a display/pigeonhole-check value here; bench.sh no longer injects it.
log_info "NUM_LARGE_PREFIXES            = ${NUM_LARGE_PREFIXES:-50 (locust default)}  [workload, not routing]"
log_info "PREFIX_WORKING_SET            ~ ${PREFIX_WORKING_SET_TOKENS} tokens (${NUM_LARGE_PREFIXES:-50} prefixes x ${_WS_MIN}..${_WS_MAX})  [estimate]"
if [[ -n "$KV_CACHE_TOKENS_MIN" ]]; then
    log_info "KV_CACHE_PER_BACKEND          = min ${KV_CACHE_TOKENS_MIN} tokens  ${KV_CACHE_TOKENS_JSON}"
    _WS_PER_BACKEND=$(( PREFIX_WORKING_SET_TOKENS / (NUM_BACKENDS > 0 ? NUM_BACKENDS : 1) ))
    if [[ "$_WS_PER_BACKEND" -gt "$KV_CACHE_TOKENS_MIN" ]]; then
        log_warn "KV regime: even split ${NUM_BACKENDS} ways (~${_WS_PER_BACKEND} tokens/backend) the hot set exceeds a backend's KV cache (${KV_CACHE_TOKENS_MIN}). Every backend evicts regardless of routing; P99 here measures eviction, not affinity."
    elif [[ "$PREFIX_WORKING_SET_TOKENS" -le "$KV_CACHE_TOKENS_MIN" ]]; then
        log_warn "KV regime: the whole hot set (~${PREFIX_WORKING_SET_TOKENS}) fits in ONE backend's KV cache (${KV_CACHE_TOKENS_MIN}). The baseline will also hit once warm; affinity has little to gain."
    else
        log_ok "KV regime: hot set fits when split across backends but not in one — the regime where affinity can pay."
    fi
else
    log_info "KV_CACHE_PER_BACKEND          = unknown (no vLLM startup log; external backends?)"
fi
if [[ "${NUM_LARGE_PREFIXES:-50}" -le "${NUM_BACKENDS:-0}" ]] 2>/dev/null; then
    log_warn "NUM_LARGE_PREFIXES (${NUM_LARGE_PREFIXES:-50}) <= backends (${NUM_BACKENDS:-?}): pure affinity cannot use all backends (pigeonhole concentration; intentional only for a stress test)."
fi
if [[ "$PROMPT_DIST" == "churn" ]]; then
    log_info "CHURN workload                = universe=${CHURN_PREFIX_UNIVERSE:-200} active=${CHURN_ACTIVE_PREFIXES:-24} step=${CHURN_ROTATION_STEP:-8}/${CHURN_ROTATION_SECONDS:-20}s seed=${CHURN_SEED:-42}  [workload, not routing]"
fi

# Export compression ratio for docker-compose
if [[ -n "$COMPRESSION_RATIO" ]]; then
    export RANVIER_DEFAULT_COMPRESSION_RATIO="$COMPRESSION_RATIO"
    log_info "KV-cache compression ratio: $COMPRESSION_RATIO"
fi

# -------------------------------------------------------------------------
# NUMA-aware CPU pinning
# -------------------------------------------------------------------------
# Each Ranvier node gets 8 dedicated cores. Without pinning, all 3 nodes
# compete for the same cores, defeating Seastar's thread-per-core model.
CORES_PER_NODE=8
TOTAL_CORES_NEEDED=$((CORES_PER_NODE * 3))

if [[ "$CPUSET_OVERRIDE" == "off" ]]; then
    log_info "CPU pinning: the compose file's default ranges 0-7, 8-15, 16-23 (--cpuset off)"
    unset RANVIER_CPUSET_1 RANVIER_CPUSET_2 RANVIER_CPUSET_3
elif [[ -n "$CPUSET_OVERRIDE" ]]; then
    # Manual override, split and checked with the other arguments
    export RANVIER_CPUSET_1="${CPUSETS[0]}"
    export RANVIER_CPUSET_2="${CPUSETS[1]}"
    export RANVIER_CPUSET_3="${CPUSETS[2]}"
    log_ok "CPU pinning (manual): node1=${CPUSETS[0]} node2=${CPUSETS[1]} node3=${CPUSETS[2]}"
elif command -v numactl &> /dev/null; then
    # Auto-detect: pick 24 cores from the largest NUMA node
    BEST_NODE=""
    BEST_COUNT=0
    while IFS= read -r line; do
        if [[ "$line" =~ ^node\ ([0-9]+)\ cpus:\ (.+)$ ]]; then
            NODE_ID="${BASH_REMATCH[1]}"
            IFS=' ' read -ra NODE_CPUS <<< "${BASH_REMATCH[2]}"
            COUNT=${#NODE_CPUS[@]}
            if (( COUNT > BEST_COUNT )); then
                BEST_COUNT=$COUNT
                BEST_NODE=$NODE_ID
                BEST_CPUS=("${NODE_CPUS[@]}")
            fi
        fi
    done < <(numactl --hardware 2>/dev/null)

    if (( BEST_COUNT >= TOTAL_CORES_NEEDED )); then
        # Take the first 24 cores of the best NUMA node. Their numbers need not be
        # consecutive (often every second one), so they are listed one by one.
        for ((n=0; n<3; n++)); do
            CPUS=$(IFS=,; echo "${BEST_CPUS[*]:$((n * CORES_PER_NODE)):$CORES_PER_NODE}")
            export "RANVIER_CPUSET_$((n+1))=$CPUS"
        done
        log_ok "CPU pinning (auto, NUMA node $BEST_NODE): node1=$RANVIER_CPUSET_1 node2=$RANVIER_CPUSET_2 node3=$RANVIER_CPUSET_3"
    else
        log_warn "NUMA node $BEST_NODE has only $BEST_COUNT cores (need $TOTAL_CORES_NEEDED). Using defaults 0-7, 8-15, 16-23."
    fi
else
    log_info "numactl not found — using default cpuset ranges (0-7, 8-15, 16-23)"
    log_info "Install numactl for NUMA-aware auto-pinning: apt install numactl"
fi

log_info "Routing DB is a container-local tmpfs (RANVIER_DB_PATH in the compose file): no routes or backends carry over from earlier runs or arms."

# -----------------------------------------------------------------------------
# Run manifest
# -----------------------------------------------------------------------------
# Write manifest.json into a report dir so a run is self-describing: commit, argv,
# the effective routing config (the same values as the "Effective Routing Config"
# banner), the workload knobs, hardware, and vLLM version. results_parser.py reads
# this to loudly warn when it is asked to compare or aggregate runs whose WORKLOAD
# knobs differ — the mechanism that ends the hand-copied-table failure mode.
# See BACKLOG §25 (item 8) and the benchmark review F5.
_json_escape() { printf '%s' "${1:-}" | sed 's/\\/\\\\/g; s/"/\\"/g'; }

write_manifest() {
    local dir="$1"
    local mode="$2"   # routing arm for this dir (prefix / least_loaded / direct / ...)
    [[ -z "$dir" || ! -d "$dir" ]] && return 0

    local commit host ts client_tok
    commit="$(git rev-parse --short HEAD 2>/dev/null || echo unknown)"
    host="$(hostname 2>/dev/null || echo unknown)"
    ts="$(date -Iseconds 2>/dev/null || date)"
    client_tok=false
    [[ "$CLIENT_TOKENIZE" = true ]] && client_tok=true

    {
        printf '{\n'
        printf '  "schema_version": 1,\n'
        printf '  "timestamp": "%s",\n' "$(_json_escape "$ts")"
        printf '  "commit": "%s",\n' "$(_json_escape "$commit")"
        # The server that actually ran. "commit" above is the CHECKOUT; the
        # image may be older (reused) or built from main (GHCR). Readers must
        # not infer the server's code from "commit" when source != built_from_checkout.
        printf '  "server_image": { "ref": "%s", "tags": "%s", "digests": "%s",\n' \
            "$(_json_escape "$SERVER_IMAGE_REF")" "$(_json_escape "$SERVER_IMAGE_TAGS")" "$(_json_escape "$SERVER_IMAGE_DIGESTS")"
        printf '                    "id": "%s", "created": "%s", "source": "%s", "stale_override": %s },\n' \
            "$(_json_escape "${SERVER_IMAGE_ID:-unknown}")" "$(_json_escape "${SERVER_IMAGE_CREATED:-unknown}")" \
            "$(_json_escape "${SERVER_IMAGE_SOURCE:-unknown}")" "$([[ "${ALLOW_STALE_IMAGE:-false}" = true ]] && echo true || echo false)"
        printf '  "host": "%s",\n' "$(_json_escape "$host")"
        printf '  "command": "%s",\n' "$(_json_escape "$ORIGINAL_CMD")"
        printf '  "vllm_version": "%s",\n' "$(_json_escape "$VLLM_VERSION")"
        printf '  "hardware": { "gpu_name": "%s", "gpu_count": "%s" },\n' \
            "$(_json_escape "${GPU_NAME:-unknown}")" "${TOTAL_GPUS:-0}"
        # How the run was made. "kv_reset" is <backends that did it>/<all backends>, or "off".
        printf '  "procedure": { "arm_order": "%s", "warmup": "%s", "kv_reset": "%s", "stop_timeout_s": "%s", "max_bad_request_rate_pct": "%s" },\n' \
            "$([[ "$COMPARE" = true ]] && echo "$ORDER" || echo single)" "$WARMUP" "$(_json_escape "${KV_RESET_ACKED:-off}")" \
            "$STOP_TIMEOUT" "$MAX_BAD_RATE"
        # KV-cache regime: per-backend capacity from vLLM's startup log beside the
        # prefix working set the workload keeps hot (see capture_kv_capacity).
        printf '  "regime": { "kv_cache_tokens_per_backend": %s, "kv_cache_tokens_min": %s, "prefix_working_set_tokens_est": %s },\n' \
            "${KV_CACHE_TOKENS_JSON:-{\}}" "${KV_CACHE_TOKENS_MIN:-null}" "${PREFIX_WORKING_SET_TOKENS:-null}"
        printf '  "routing": {\n'
        printf '    "mode": "%s",\n' "$(_json_escape "$mode")"
        printf '    "load_aware_routing": "%s",\n' "$(_json_escape "${RANVIER_LOAD_AWARE_ROUTING:-}")"
        printf '    "load_imbalance_factor": "%s",\n' "$(_json_escape "${RANVIER_LOAD_IMBALANCE_FACTOR:-2.0}")"
        printf '    "load_imbalance_floor": "%s",\n' "$(_json_escape "${RANVIER_LOAD_IMBALANCE_FLOOR:-2}")"
        printf '    "cache_residency_threshold": "%s",\n' "$(_json_escape "${RANVIER_CACHE_RESIDENCY_THRESHOLD:-0.2}")"
        # Every other RANVIER_* knob the compose file forwards from the host env.
        # Defaults mirror docker-compose.benchmark-real.yml so an unset knob is
        # recorded as the value the server actually ran with.
        printf '    "hash_strategy": "%s",\n' "$(_json_escape "${RANVIER_HASH_STRATEGY:-bounded_load}")"
        printf '    "miss_placement": "%s",\n' "$(_json_escape "${RANVIER_MISS_PLACEMENT:-least_loaded}")"
        printf '    "bounded_load_epsilon": "%s",\n' "$(_json_escape "${RANVIER_BOUNDED_LOAD_EPSILON:-1.0}")"
        printf '    "cross_shard_load_sync": "%s",\n' "$(_json_escape "${RANVIER_CROSS_SHARD_LOAD_SYNC:-true}")"
        printf '    "gpu_load_weight": "%s",\n' "$(_json_escape "${RANVIER_ROUTING_GPU_LOAD_WEIGHT:-0}")"
        printf '    "capacity_headroom_weight": "%s",\n' "$(_json_escape "${RANVIER_CAPACITY_HEADROOM_WEIGHT:-0}")"
        printf '    "health_check_interval_s": "%s",\n' "$(_json_escape "${RANVIER_HEALTH_CHECK_INTERVAL:-5}")"
        printf '    "min_token_length": "%s",\n' "$(_json_escape "${RANVIER_MIN_TOKEN_LENGTH:-10}")"
        printf '    "route_batch_flush_interval_ms": "%s",\n' "$(_json_escape "${RANVIER_ROUTE_BATCH_FLUSH_INTERVAL_MS:-20}")"
        printf '    "enable_multi_depth_routing": "%s",\n' "$(_json_escape "${RANVIER_ENABLE_MULTI_DEPTH_ROUTING:-false}")"
        printf '    "default_compression_ratio": "%s",\n' "$(_json_escape "${RANVIER_DEFAULT_COMPRESSION_RATIO:-1.0}")"
        printf '    "backpressure_enable_priority_queue": "%s",\n' "$(_json_escape "${RANVIER_BACKPRESSURE_ENABLE_PRIORITY_QUEUE:-false}")"
        printf '    "backpressure_tier_capacity": "%s",\n' "$(_json_escape "${RANVIER_BACKPRESSURE_TIER_CAPACITY:-64,128,256,512}")"
        printf '    "chat_template_format": "%s",\n' "$(_json_escape "${RANVIER_CHAT_TEMPLATE_FORMAT:-none}")"
        printf '    "tokenizer_path": "%s",\n' "$(_json_escape "${RANVIER_TOKENIZER_HOST_FILE:-assets/gpt2.json (bundled)}")"
        printf '    "tokenizer_thread_pool_enabled": "%s",\n' "$(_json_escape "${RANVIER_TOKENIZER_THREAD_POOL_ENABLED:-true}")"
        printf '    "health_vllm_metrics_timeout_ms": "%s",\n' "$(_json_escape "${RANVIER_HEALTH_VLLM_METRICS_TIMEOUT_MS:-1000}")"
        # Native KV-event mode (--kv-events). results_parser prints the native
        # counters whenever this says true, so a stream that never connected
        # shows up as kv_ops=0 in the compare instead of passing silently.
        printf '    "kv_events_enabled": "%s",\n' "$(_json_escape "${RANVIER_KV_EVENTS_ENABLED:-false}")"
        printf '    "kv_events_materialize": "%s",\n' "$(_json_escape "${RANVIER_KV_EVENTS_MATERIALIZE:-false}")"
        printf '    "kv_events_max_indexed_token_depth": "%s",\n' "$(_json_escape "${RANVIER_KV_EVENTS_MAX_INDEXED_TOKEN_DEPTH:-2048}")"
        printf '    "replication_max_holders": "%s",\n' "$(_json_escape "${RANVIER_REPLICATION_MAX_HOLDERS:-0}")"
        printf '    "kv_events_port_start": "%s"\n' "$(_json_escape "$([[ "$KV_EVENTS" = true ]] && echo "$KV_EVENTS_PORT_START")")"
        printf '  },\n'
        # workload knobs — the block results_parser.py compares for comparability.
        printf '  "workload": {\n'
        printf '    "model": "%s",\n' "$(_json_escape "$MODEL")"
        printf '    "num_backends": "%s",\n' "$(_json_escape "${NUM_BACKENDS:-0}")"
        printf '    "users": "%s",\n' "$(_json_escape "$USERS")"
        printf '    "duration": "%s",\n' "$(_json_escape "$DURATION")"
        printf '    "spawn_rate": "%s",\n' "$(_json_escape "${SPAWN_RATE:-}")"
        printf '    "prompt_distribution": "%s",\n' "$(_json_escape "$PROMPT_DIST")"
        printf '    "shared_prefix_ratio": "%s",\n' "$(_json_escape "$PREFIX_RATIO")"
        printf '    "num_large_prefixes": "%s",\n' "$(_json_escape "${NUM_LARGE_PREFIXES:-50}")"
        printf '    "prefix_seed": "%s",\n' "$(_json_escape "${PREFIX_SEED:-42}")"
        printf '    "max_output_tokens": "%s",\n' "$(_json_escape "${MAX_TOKENS:-}")"
        printf '    "pacing_s": "%s",\n' "$(_json_escape "${PACING_S:-0}")"
        printf '    "rate_rps": "%s",\n' "$(_json_escape "${OPEN_RATE:-0}")"
        printf '    "question_tokens": "%s",\n' "$(_json_escape "${QUESTION_TOKENS:-300}")"
        printf '    "prefix_skew": "%s",\n' "$(_json_escape "${PREFIX_SKEW:-0}")"
        printf '    "ranvier_nodes": "%s",\n' "$RANVIER_NODES_USED"
        printf '    "prefix_min_tokens": "%s",\n' "$(_json_escape "${LARGE_PREFIX_MIN_TOKENS:-2000}")"
        printf '    "prefix_max_tokens": "%s",\n' "$(_json_escape "${LARGE_PREFIX_MAX_TOKENS:-8000}")"
        printf '    "prompt_file": "%s",\n' "$(_json_escape "${PROMPT_FILE:+$(basename "$PROMPT_FILE") sha256:$PROMPT_FILE_SHA}")"
        printf '    "prompt_sampling": "%s",\n' "$(_json_escape "${PROMPT_FILE:+${PROMPT_SAMPLING:-random}}")"
        printf '    "simulate_agents": "%s",\n' "$PRIORITY_QUEUE"
        printf '    "tensor_parallel": "%s",\n' "$TP_SIZE"
        printf '    "gpu_memory_utilization": "%s",\n' "$(_json_escape "$([[ "$SKIP_VLLM" = true ]] && echo external || echo "$GPU_MEM_UTIL")")"
        printf '    "max_model_len": "%s",\n' "$(_json_escape "$([[ "$SKIP_VLLM" = true ]] && echo external || echo "${MAX_MODEL_LEN:-model default}")")"
        printf '    "client_tokenize": "%s"' "$client_tok"
        if [[ "$PROMPT_DIST" == "churn" ]]; then
            printf ',\n    "churn": { "universe": "%s", "active": "%s", "rotation_step": "%s", "rotation_seconds": "%s", "seed": "%s" }\n' \
                "$(_json_escape "${CHURN_PREFIX_UNIVERSE:-200}")" \
                "$(_json_escape "${CHURN_ACTIVE_PREFIXES:-24}")" \
                "$(_json_escape "${CHURN_ROTATION_STEP:-8}")" \
                "$(_json_escape "${CHURN_ROTATION_SECONDS:-20}")" \
                "$(_json_escape "${CHURN_SEED:-42}")"
        else
            printf '\n'
        fi
        printf '  }\n'
        printf '}\n'
    } > "$dir/manifest.json"
}

# -----------------------------------------------------------------------------
# Shared by the warm-up and both arms
# -----------------------------------------------------------------------------

# Everything the load generator is told, so the warm-up and the arms can't differ by
# accident. A workload setting is passed on only when it is set: locustfile_real.py
# owns the defaults. Usage: build_locust_env <routing mode>, then "${LOCUST_ENV[@]}".
build_locust_env() {
    local mode="$1" name
    LOCUST_ENV=(
        -e "NUM_BACKENDS=$NUM_BACKENDS"
        -e "VLLM_MODEL=$MODEL"
        -e "RANVIER_ROUTING_MODE=$mode"
        -e "BENCHMARK_MODE=$mode"
        -e "PROMPT_DISTRIBUTION=$PROMPT_DIST"
        -e "SHARED_PREFIX_RATIO=$PREFIX_RATIO"
        -e "CLIENT_TOKENIZE=$CLIENT_TOKENIZE"
        -e "MAX_OUTPUT_TOKENS=$MAX_TOKENS"
        -e "MAX_BAD_REQUEST_RATE_PCT=$MAX_BAD_RATE"
        -e "BENCH_PACING_S=${PACING_S:-0}"
        -e "BENCH_RATE=${OPEN_RATE:-0}"
        -e "NUM_RANVIER_NODES=$RANVIER_NODES_USED"
        -e "SIMULATE_AGENTS=$PRIORITY_QUEUE"
        "${BACKEND_ARGS[@]}"
        "${KV_EVENTS_ARGS[@]}"
    )
    [[ -n "${HF_TOKEN:-}" ]] && LOCUST_ENV+=(-e HF_TOKEN)  # by name: "ps" shows arguments
    if [[ -n "$PROMPT_FILE" ]]; then
        LOCUST_ENV+=(-v "$PROMPT_FILE:/mnt/locust/prompts/custom_prompts.jsonl:ro"
                     -e "PROMPT_FILE=/mnt/locust/prompts/custom_prompts.jsonl")
    fi
    for name in PROMPT_SAMPLING NUM_LARGE_PREFIXES PREFIX_SEED PREFIX_SKEW QUESTION_TOKENS LARGE_PREFIX_MIN_TOKENS \
                LARGE_PREFIX_MAX_TOKENS CHURN_PREFIX_UNIVERSE CHURN_ACTIVE_PREFIXES \
                CHURN_ROTATION_SECONDS CHURN_ROTATION_STEP CHURN_SEED P99_LATENCY_THRESHOLD_MS; do
        [[ -n "${!name:-}" ]] && LOCUST_ENV+=(-e "$name=${!name}")
    done
    return 0
}

# Prints what is wrong with the vLLM backends; nothing when all of them answer.
# An arm that loses a backend compares 7 GPUs with 8.
vllm_problems() {
    local i found=""
    [[ "$BACKENDS_VISIBLE" = true ]] || return 0
    for ((i=0; i<NUM_BACKENDS; i++)); do
        if [[ -n "${VLLM_PIDS[$i]:-}" ]] && ! kill -0 "${VLLM_PIDS[$i]}" 2>/dev/null; then
            found+="${found:+, }vLLM backend $((i+1)) has exited"
        elif ! curl -sf --connect-timeout 5 --max-time 30 \
                "http://${BACKEND_HOSTS[$i]}:${BACKEND_PORTS[$i]}/health" > /dev/null 2>&1; then
            found+="${found:+, }vLLM backend $((i+1)) does not answer /health"
        fi
    done
    echo "$found"
}

# Prints "<rate in percent> <failed> <incomplete> <all>" from an arm's stats block.
bad_request_rate() {
    python3 - "$1" 2>/dev/null <<'PY'
import json, sys
stats = None
with open(sys.argv[1], errors="replace") as log:
    for line in log:
        if "BENCHMARK_STATS_JSON:" in line:
            stats = json.loads(line.split("BENCHMARK_STATS_JSON:", 1)[1])
failed, incomplete, total = (stats[k] for k in ("failed_requests", "incomplete_requests", "total_requests"))
killed = stats.get("killed_in_flight") or 0  # still without an answer when the run ended; not in the total
incomplete, total = incomplete + killed, total + killed
print(f"{100.0 * (failed + incomplete) / total if total else 100.0:.2f} {failed} {incomplete} {total}")
PY
}

# -----------------------------------------------------------------------------
# Run benchmark function
# -----------------------------------------------------------------------------

run_benchmark() {
    local ROUTING_MODE="$1"
    local LABEL="$2"
    local STEP="${3:-}"  # Optional step indicator like "[1/2]"

    # Calculate expected end time
    local DURATION_SECS
    DURATION_SECS=$(parse_duration "$DURATION")
    local START_TIME
    START_TIME=$(date +%H:%M)
    local END_TIME
    END_TIME=$(date -d "+${DURATION_SECS} seconds" +%H:%M 2>/dev/null || date -v+${DURATION_SECS}S +%H:%M 2>/dev/null || echo "")

    # Prominent banner for visibility
    # Note: Output to stderr so it displays when run_benchmark is called with $()
    {
        echo ""
        echo -e "${BOLD}${CYAN}══════════════════════════════════════════════════${NC}"
        if [[ -n "$STEP" ]]; then
            echo -e "${BOLD}${CYAN}  RUNNING: ${LABEL}    ${STEP}${NC}"
        else
            echo -e "${BOLD}${CYAN}  RUNNING: ${LABEL}${NC}"
        fi
        echo -e "${BOLD}${CYAN}══════════════════════════════════════════════════${NC}"
        echo "  Model:        $MODEL"
        echo "  vLLM:         v${VLLM_VERSION}"
        echo "  Backends:     $NUM_BACKENDS"
        if [[ "$TP_SIZE" -gt 1 ]]; then
            echo "  Tensor Par:   $TP_SIZE GPUs/backend"
        fi
        if [[ -n "$END_TIME" ]]; then
            echo "  Duration:     $DURATION (${START_TIME} -> ~${END_TIME})"
        else
            echo "  Duration:     $DURATION"
        fi
        echo "  Load:         $LOAD_DESC"
        echo "  Routing:      $ROUTING_MODE"
        echo "  Prompt Dist:  $PROMPT_DIST"
        echo "  Git Commit:   $(git rev-parse --short HEAD 2>/dev/null || echo 'unknown')"
        # Show non-default Ranvier env overrides
        RANVIER_OVERRIDES=$(env | grep '^RANVIER_' | grep -v 'ROUTING_MODE' | sort | tr '\n' ', ' | sed 's/,$//')
        if [[ -n "$RANVIER_OVERRIDES" ]]; then
            echo "  Env Overrides: $RANVIER_OVERRIDES"
        fi
        echo -e "${CYAN}══════════════════════════════════════════════════${NC}"
        echo ""
    } >&2

    TIMESTAMP=$(date +%Y%m%d_%H%M%S)
    REPORT_DIR="${OUTPUT_DIR}/${TIMESTAMP}_${TOTAL_GPUS}gpu_${ROUTING_MODE}"
    mkdir -p "$REPORT_DIR"
    chmod a+rwx "$REPORT_DIR"  # Locust writes into it with its own user id
    local REPORT_DIR_ABS
    REPORT_DIR_ABS="$(cd "$REPORT_DIR" && pwd)"

    # Self-describing run manifest (commit, argv, effective config, workload knobs).
    write_manifest "$REPORT_DIR" "$ROUTING_MODE"

    local PROBLEMS i
    PROBLEMS=$(vllm_problems)
    if [[ -n "$PROBLEMS" ]]; then
        echo "before the arm: $PROBLEMS" > "$REPORT_DIR/FAILED"
        log_error "Arm '$ROUTING_MODE' not started: $PROBLEMS (see ${VLLM_LOG_DIR}/vllm_gpu*.log)" >&2
        echo "$REPORT_DIR"
        return 1
    fi
    # vLLM keeps writing to one log per backend; this arm's part starts here.
    local VLLM_LOG_START=()
    if [[ "$SKIP_VLLM" != true ]]; then
        for ((i=0; i<NUM_BACKENDS; i++)); do
            VLLM_LOG_START[i]=$(stat -c %s "${VLLM_LOG_DIR}/vllm_gpu${i}.log" 2>/dev/null || echo 0)
        done
    fi

    build_locust_env "$ROUTING_MODE"

    # Run locust via docker compose
    # Mount report dir as volume so files persist after container exits
    LOCUST_RUN_TIME_SECS=$(parse_duration "$DURATION")
    log_info "Locust --run-time: ${LOCUST_RUN_TIME_SECS}s (from DURATION=$DURATION)" >&2
    BENCHMARK_START_TS=$(date +%s)

    # Start-of-run /metrics snapshot per node. Counters are cumulative since the
    # arm's Ranvier start, which includes the warm-up; results_parser subtracts
    # these from the end-of-run dumps so diversion/routed counters cover the
    # main run only. Filename deliberately does not match prometheus_metrics_node*.
    if command -v docker &> /dev/null; then
        node_idx=0
        for node in ranvier-bench1 ranvier-bench2 ranvier-bench3; do
            node_idx=$((node_idx + 1))
            start_file="$REPORT_DIR/prometheus_metrics_start_node${node_idx}.txt"
            docker exec "$node" curl -sf http://localhost:9180/metrics > "$start_file" 2>/dev/null \
                || rm -f "$start_file"
        done
    fi

    # Capture GPU clocks/throttle state at start of run for environmental-drift
    # auditing between runs. See .dev-context/investigation-289-routing-regression.md.
    if command -v nvidia-smi &> /dev/null; then
        nvidia-smi --query-gpu=index,clocks.sm,clocks.mem,clocks_throttle_reasons.active \
                   --format=csv > "$REPORT_DIR/nvidia_smi_start.csv" 2>/dev/null || true
    fi

    # Start memory sampler (captures docker stats every 30s)
    MEM_LOG="$REPORT_DIR/memory_stats.csv"
    echo "# Memory stats for benchmark: $LABEL" > "$MEM_LOG"
    echo "# Started: $(date -Iseconds)" >> "$MEM_LOG"
    echo "# Format: container_name,mem_usage" >> "$MEM_LOG"
    echo "# START $(date -Iseconds)" >> "$MEM_LOG"
    docker stats --no-stream --format '{{.Name}},{{.MemUsage}}' 2>/dev/null | grep ranvier >> "$MEM_LOG" || true
    # Its output goes nowhere: run_benchmark is called as $(...), which would otherwise
    # wait for the sampler's last sleep. It ends by itself when this script is gone.
    (
        while sleep 30; kill -0 "$$" 2>/dev/null; do
            echo "# SAMPLE $(date -Iseconds)" >> "$MEM_LOG"
            docker stats --no-stream --format '{{.Name}},{{.MemUsage}}' 2>/dev/null | grep ranvier >> "$MEM_LOG" || true
        done
    ) < /dev/null > /dev/null 2>&1 &
    MEM_SAMPLER_PID=$!
    log_info "Memory sampler started (PID: $MEM_SAMPLER_PID, log: $MEM_LOG)" >&2

    # Note: Output to stderr (via tee /dev/stderr) so it displays when run_benchmark is called with $()
    $DOCKER_COMPOSE -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real \
        --profile benchmark run --rm \
        -v "$REPORT_DIR_ABS:/mnt/locust/output" \
        "${LOCUST_ENV[@]}" \
        locust \
        --headless \
        --users "$USERS" \
        --spawn-rate "$SPAWN_RATE" \
        --run-time "${LOCUST_RUN_TIME_SECS}s" \
        --stop-timeout "$STOP_TIMEOUT" \
        --csv "/mnt/locust/output/results" \
        --html "/mnt/locust/output/report.html" \
        2>&1 | tee "$REPORT_DIR/benchmark.log" /dev/stderr > /dev/null
    # tee masks locust's status (no pipefail); keep it for the arm check below.
    LOCUST_RC=${PIPESTATUS[0]}

    BENCHMARK_END_TS=$(date +%s)
    ACTUAL_DURATION=$((BENCHMARK_END_TS - BENCHMARK_START_TS))
    EXPECTED_DURATION=$LOCUST_RUN_TIME_SECS
    DURATION_DIFF=$((ACTUAL_DURATION - EXPECTED_DURATION))
    log_info "Benchmark timing: expected=${EXPECTED_DURATION}s, actual=${ACTUAL_DURATION}s, diff=${DURATION_DIFF}s" >&2
    if [[ $DURATION_DIFF -gt 60 ]]; then
        log_warn "Benchmark ran ${DURATION_DIFF}s longer than expected (>1min overhead)" >&2
    fi

    # Stop memory sampler and capture final state
    if [[ -n "${MEM_SAMPLER_PID:-}" ]] && kill -0 "$MEM_SAMPLER_PID" 2>/dev/null; then
        kill "$MEM_SAMPLER_PID" 2>/dev/null
        wait "$MEM_SAMPLER_PID" 2>/dev/null || true
        echo "# END $(date -Iseconds)" >> "$MEM_LOG"
        docker stats --no-stream --format '{{.Name}},{{.MemUsage}}' 2>/dev/null | grep ranvier >> "$MEM_LOG" || true
        log_info "Memory stats saved to: $MEM_LOG" >&2
        unset MEM_SAMPLER_PID  # Clear so cleanup doesn't try again
    fi

    # End-of-run nvidia-smi snapshot (paired with start snapshot above).
    if command -v nvidia-smi &> /dev/null; then
        nvidia-smi --query-gpu=index,clocks.sm,clocks.mem,clocks_throttle_reasons.active \
                   --format=csv > "$REPORT_DIR/nvidia_smi_end.csv" 2>/dev/null || true
    fi

    # Scrape Prometheus /metrics from EVERY ranvier node so the parser sees the
    # whole cluster. Previously this loop wrote all nodes to the SAME file and
    # broke on the first success, so diversion counters and the per-backend
    # distribution came from ranvier-bench1 only — undercounting on a 3-node
    # cluster (review F5). Now each node lands in prometheus_metrics_node{N}.txt
    # and the parser sums across them; a concatenated prometheus_metrics.txt is
    # also written so older single-file readers still get cluster totals.
    # Container names must match docker-compose.benchmark-real.yml (ranvier-bench1..3).
    if command -v docker &> /dev/null; then
        node_idx=0
        : > "$REPORT_DIR/prometheus_metrics.txt"
        for node in ranvier-bench1 ranvier-bench2 ranvier-bench3; do
            node_idx=$((node_idx + 1))
            node_file="$REPORT_DIR/prometheus_metrics_node${node_idx}.txt"
            if docker exec "$node" curl -sf http://localhost:9180/metrics \
                    > "$node_file" 2>/dev/null; then
                cat "$node_file" >> "$REPORT_DIR/prometheus_metrics.txt"
            else
                # Drop the empty file a failed curl left behind so the parser's
                # node count reflects only nodes actually scraped.
                rm -f "$node_file"
            fi
            # Keep this arm's Ranvier log next to its metrics. The containers
            # are recreated per arm and removed at the end of the suite, so
            # the log is gone unless captured here; it holds the info-level
            # route-learning lines ("Buffering route: N tokens -> backend B")
            # that give the per-node route map the counters cannot (placement
            # v3, 2026-10-03: the logs were wanted after the run and were gone).
            if ! docker logs "$node" > "$REPORT_DIR/ranvier_node${node_idx}.log" 2>&1; then
                rm -f "$REPORT_DIR/ranvier_node${node_idx}.log"
            fi
        done
        # If nothing scraped at all, remove the empty combined file too.
        [[ -s "$REPORT_DIR/prometheus_metrics.txt" ]] || rm -f "$REPORT_DIR/prometheus_metrics.txt"
    fi

    if [[ "$SKIP_VLLM" != true ]]; then
        for ((i=0; i<NUM_BACKENDS; i++)); do
            tail -c "+$((VLLM_LOG_START[i] + 1))" "${VLLM_LOG_DIR}/vllm_gpu${i}.log" 2>/dev/null \
                | gzip > "$REPORT_DIR/vllm_gpu${i}.log.gz" || true
        done
    fi

    # Arm validity. A crashed locust (no stats block), a server running a different
    # routing mode than the arm's label, a lost backend or too many failed requests
    # must not reach compare or aggregate as a "pass". Locust's own exit code is NOT
    # by itself a failure: it also exits 1 when its P99 check tripped, which is a
    # measurement. It is recorded for the log.
    local ARM_FAILURE=""
    if ! grep -q "BENCHMARK_STATS_JSON:" "$REPORT_DIR/benchmark.log" 2>/dev/null; then
        ARM_FAILURE="no BENCHMARK_STATS_JSON in benchmark.log (locust exit ${LOCUST_RC:-?})"
    fi
    if grep -q "ROUTING MODE MISMATCH" "$REPORT_DIR/benchmark.log" 2>/dev/null; then
        ARM_FAILURE="${ARM_FAILURE:+$ARM_FAILURE; }server routing mode != arm label '$ROUTING_MODE' (ROUTING MODE MISMATCH in log)"
    fi
    PROBLEMS=$(vllm_problems)
    [[ -n "$PROBLEMS" ]] && ARM_FAILURE="${ARM_FAILURE:+$ARM_FAILURE; }after the arm: $PROBLEMS"
    local BAD_RATE BAD_FAILED BAD_INCOMPLETE BAD_TOTAL
    if [[ -z "$ARM_FAILURE" ]]; then
        read -r BAD_RATE BAD_FAILED BAD_INCOMPLETE BAD_TOTAL < <(bad_request_rate "$REPORT_DIR/benchmark.log") || true
        if [[ -z "$BAD_RATE" ]]; then
            ARM_FAILURE="the stats block in benchmark.log can't be read"
        elif awk -v rate="$BAD_RATE" -v limit="$MAX_BAD_RATE" 'BEGIN { exit !(rate > limit) }'; then
            ARM_FAILURE="${BAD_RATE}% of $BAD_TOTAL requests failed ($BAD_FAILED) or stayed incomplete ($BAD_INCOMPLETE); the limit is ${MAX_BAD_RATE}% (--max-bad-rate). The end of benchmark.log lists the reasons"
        fi
    fi
    if [[ -n "$ARM_FAILURE" ]]; then
        echo "$ARM_FAILURE" > "$REPORT_DIR/FAILED"
        log_error "Arm '$ROUTING_MODE' FAILED: $ARM_FAILURE" >&2
        log_error "Marker written: $REPORT_DIR/FAILED — this dir must not be compared or aggregated." >&2
        echo "$REPORT_DIR"
        return 1
    fi
    if [[ "${LOCUST_RC:-0}" -ne 0 ]]; then
        log_warn "locust exited ${LOCUST_RC} (its own P99 or request check); stats block present, arm kept." >&2
    fi
    log_info "Requests: $BAD_TOTAL, failed $BAD_FAILED, incomplete $BAD_INCOMPLETE (${BAD_RATE}%)" >&2

    log_ok "Results saved to: $REPORT_DIR/" >&2

    # Return the report directory path (only stdout that gets captured by $())
    echo "$REPORT_DIR"
}

# -----------------------------------------------------------------------------
# Warm-up run (optional), as a function so --compare can prime EACH arm after its
# mode restart — otherwise only the first cluster is warmed and the two arms are
# not identically primed (review F4). Takes the routing mode to warm in.
# -----------------------------------------------------------------------------

run_warmup() {
    local WARMUP_MODE="${1:-prefix}"
    log_header "Warm-up Run (${WARMUP_MODE})"
    log_info "Running short warm-up to prime KV caches and model weights..."
    log_info "Duration: $DEFAULT_WARMUP_DURATION, $LOAD_DESC"
    echo ""

    # Save original values
    local ORIG_DURATION="$DURATION"

    DURATION="$DEFAULT_WARMUP_DURATION"

    # Create warmup directory (mode-tagged so per-arm warm-ups don't collide)
    WARMUP_DIR="${OUTPUT_DIR}/warmup_${WARMUP_MODE}_$(date +%Y%m%d_%H%M%S)"
    mkdir -p "$WARMUP_DIR"

    # Manifest for the warm-up dir too (in the arm's routing mode).
    write_manifest "$WARMUP_DIR" "$WARMUP_MODE"

    build_locust_env "$WARMUP_MODE"

    # Run warm-up benchmark
    $DOCKER_COMPOSE -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real \
        --profile benchmark run --rm \
        "${LOCUST_ENV[@]}" \
        -e BENCH_PHASE=warmup \
        locust \
        --headless \
        --users "$USERS" \
        --spawn-rate "$SPAWN_RATE" \
        --run-time "$(parse_duration "$DURATION")s" \
        --stop-timeout "$STOP_TIMEOUT" \
        2>&1 | tee "$WARMUP_DIR/warmup.log"
    local WARMUP_RC=${PIPESTATUS[0]}

    # A warm-up in which nothing worked says that the measured run would fail too.
    local RATE FAILED_REQS INCOMPLETE_REQS ALL_REQS
    read -r RATE FAILED_REQS INCOMPLETE_REQS ALL_REQS < <(bad_request_rate "$WARMUP_DIR/warmup.log") || true
    if [[ -z "$RATE" || "$RATE" == "100.00" ]]; then
        log_error "The warm-up failed (locust exit $WARMUP_RC, ${ALL_REQS:-no} requests, none succeeded); see $WARMUP_DIR/warmup.log"
        exit 1
    fi
    log_ok "Warm-up complete ($ALL_REQS requests, failed $FAILED_REQS, incomplete $INCOMPLETE_REQS)"
    log_info "Pausing 10s before main benchmark..."
    sleep 10

    # Restore original values
    DURATION="$ORIG_DURATION"
}

# -----------------------------------------------------------------------------
# Restart Ranvier with a specific routing mode (used in --compare)
# -----------------------------------------------------------------------------

restart_ranvier_with_mode() {
    local MODE="$1"
    log_info "Starting a fresh Ranvier cluster with RANVIER_ROUTING_MODE=$MODE..."

    # Stop and remove existing containers. Removal also discards the routing DB
    # (container-local tmpfs), so the new arm starts with an empty ART.
    # These three compose calls used to run with stderr discarded under set -e,
    # so a transient failure (a name still held by a container being removed, a
    # network with a lingering endpoint) killed the whole run with no message
    # (leg B rep 2, 2026-10-03: exit 1 two minutes in, nothing logged). stop/rm
    # are best effort; up is retried and its error shown.
    local out
    if ! out=$($DOCKER_COMPOSE -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real \
                 stop ranvier1 ranvier2 ranvier3 2>&1); then
        log_warn "compose stop (ignored): $(echo "$out" | tail -2 | tr '\n' ' ')"
    fi
    if ! out=$($DOCKER_COMPOSE -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real \
                 rm -f ranvier1 ranvier2 ranvier3 2>&1); then
        log_warn "compose rm (ignored): $(echo "$out" | tail -2 | tr '\n' ' ')"
    fi

    # Ranvier is down, so the backends can drain and drop the previous arm's KV blocks.
    if [[ "$COMPARE" = true && "$KV_RESET" = true ]]; then
        reset_vllm_prefix_cache "$MODE"
    fi

    # Restart with the desired routing mode. In a "direct" arm the nodes get no requests.
    export RANVIER_ROUTING_MODE="${MODE/#direct/random}"
    local UP_OK=false attempt
    for attempt in 1 2 3; do
        if out=$($DOCKER_COMPOSE -f docker-compose.benchmark-real.yml -p ranvier-benchmark-real \
                   up -d ranvier1 ranvier2 ranvier3 2>&1); then
            UP_OK=true
            break
        fi
        log_warn "compose up (attempt $attempt/3) failed: $(echo "$out" | tail -3 | tr '\n' ' ')"
        [[ $attempt -lt 3 ]] && sleep 5
    done
    if [[ "$UP_OK" != true ]]; then
        log_error "Ranvier containers did not start after 3 attempts (mode=$MODE); last error above"
        exit 1
    fi

    # Wait for all 3 nodes to be healthy
    local MAX_WAIT=60
    local ELAPSED=0
    local HEALTHY=0
    while [[ $ELAPSED -lt $MAX_WAIT ]]; do
        HEALTHY=0
        for node in ranvier-bench1 ranvier-bench2 ranvier-bench3; do
            if docker exec "$node" curl -sf http://localhost:9180/metrics > /dev/null 2>&1; then
                HEALTHY=$((HEALTHY + 1))
            fi
        done
        if [[ $HEALTHY -eq 3 ]]; then
            break
        fi
        sleep 2
        ELAPSED=$((ELAPSED + 2))
    done

    if [[ $HEALTHY -eq 3 ]]; then
        log_ok "Ranvier cluster healthy (mode=$MODE)"
    else
        log_error "Ranvier cluster did not become healthy after restart"
        exit 1
    fi
}

# -----------------------------------------------------------------------------
# Execute benchmarks
# -----------------------------------------------------------------------------

# vLLM keeps its KV cache across the Ranvier restart between --compare arms, so
# the arm that runs second starts cache-warm (review F4). Measured 2026-10-06 on
# 8B/20u: round-robin running second inherited the prefix arm's warm cache
# (KV hit 76% vs 72%, P99 843 vs 882-890 ms) and the prefix-first repeat read
# -17.7% against -26.7/-27.1% rr-first; same pattern on 2026-10-01. The 13B
# rows showed no such effect (round-robin never concentrates a prefix, so it
# has nothing to inherit). vLLM's OpenAI server exposes POST /reset_prefix_cache,
# which frees every cached block, but refuses while a request still holds one, and
# answers HTTP 200 all the same: only its log says so. So the reset waits until the
# backends are idle (Ranvier is stopped by then), and a new "Failed to reset" line
# counts as a refusal. A run whose cache could not be reset stops, because its second
# arm would start warm.
KV_RESET_LOG=""
KV_RESET_ACKED=""   # "<acked>/<backends>" of the current arm, for the manifest
# Sum of router_native_kv_ops_total over an arm's per-node end-of-run dumps
# (prometheus_metrics_node*.txt; Seastar emits one series per shard, all
# summed). Prints 0 when the counter is absent, as on an image without it.
native_kv_ops_total() {
    local dir="$1"
    cat "$dir"/prometheus_metrics_node*.txt 2>/dev/null \
        | awk '/^(seastar_)?ranvier_router_native_kv_ops_total/ { s += $NF } END { printf "%d", s }'
}
# Alignment-probe verdicts at the end of an arm (BACKLOG section 30): the
# router_native_<verdict>_backends gauges summed over nodes, as
# "aligned=A misaligned=M unsupported=U quarantined=Q". Empty on images
# without the probe.
native_alignment_summary() {
    local dir="$1"
    cat "$dir"/prometheus_metrics_node*.txt 2>/dev/null | awk '
        /^(seastar_)?ranvier_router_native_(aligned|misaligned|unsupported|quarantined)_backends/ {
            name = $1; sub(/\{.*/, "", name); sub(/^(seastar_)?ranvier_router_native_/, "", name)
            sub(/_backends$/, "", name); v[name] += $NF; seen = 1
        }
        END { if (seen) printf "aligned=%d misaligned=%d unsupported=%d quarantined=%d",
                               v["aligned"], v["misaligned"], v["unsupported"], v["quarantined"] }'
}
vllm_active_requests() {  # running + waiting, over all backends
    local i
    for ((i=0; i<NUM_BACKENDS; i++)); do
        curl -sf --connect-timeout 5 --max-time 10 "http://${BACKEND_HOSTS[$i]}:${BACKEND_PORTS[$i]}/metrics" 2>/dev/null || true
    done | awk '/^vllm:num_requests_(running|waiting)[{ ]/ { s += $NF } END { printf "%d", s }'
}
vllm_reset_refusals() {  # refusal lines in backend $1's log so far
    [[ "$SKIP_VLLM" = true ]] && { echo 0; return; }
    grep -c "Failed to reset prefix cache" "${VLLM_LOG_DIR}/vllm_gpu$1.log" 2>/dev/null || true
}
reset_vllm_prefix_cache() {
    local label="$1" acked=0 i code waited=0 active refusals=()
    active=$(vllm_active_requests)
    while [[ "$active" -gt 0 && $waited -lt 120 ]]; do
        [[ $waited -eq 0 ]] && log_info "Waiting for vLLM to finish or drop $active requests..."
        sleep 2; waited=$((waited + 2))
        active=$(vllm_active_requests)
    done
    [[ "$active" -gt 0 ]] && log_warn "$active requests are still active in vLLM after ${waited}s; they will be preempted"

    local answered=()
    for ((i=0; i<NUM_BACKENDS; i++)); do
        refusals[i]=$(vllm_reset_refusals "$i")
        code=$(curl -s -o /dev/null -w '%{http_code}' --connect-timeout 5 --max-time 60 -X POST \
                    "http://${BACKEND_HOSTS[$i]}:${BACKEND_PORTS[$i]}/reset_prefix_cache?reset_running_requests=true" 2>/dev/null) || code=000
        answered[i]="$code"
    done
    sleep 1  # the engine writes its log line after the answer
    for ((i=0; i<NUM_BACKENDS; i++)); do
        if [[ "${answered[$i]}" == "404" ]]; then
            log_error "vLLM backend $((i+1)): no /reset_prefix_cache (HTTP 404). vLLM serves it only when started with VLLM_SERVER_DEV_MODE=1."
        elif [[ "${answered[$i]}" != "200" ]]; then
            log_error "vLLM backend $((i+1)): /reset_prefix_cache returned HTTP ${answered[$i]}"
        elif [[ "$(vllm_reset_refusals "$i")" -gt "${refusals[$i]:-0}" ]]; then
            log_error "vLLM backend $((i+1)) refused the cache reset (\"Failed to reset prefix cache\" in ${VLLM_LOG_DIR}/vllm_gpu${i}.log)"
        else
            acked=$((acked + 1))
        fi
    done
    KV_RESET_ACKED="${acked}/${NUM_BACKENDS}"
    KV_RESET_LOG+="${label}=${KV_RESET_ACKED} "
    if [[ $acked -ne $NUM_BACKENDS ]]; then
        log_error "Only $acked of $NUM_BACKENDS backends reset their prefix cache before the $label arm. Stopping: the arms would not start equal (--no-kv-reset compares them anyway)."
        exit 1
    fi
    log_ok "vLLM prefix cache reset on $KV_RESET_ACKED backends before the $label arm"
}

if [[ "$COMPARE" = true ]]; then
    log_header "A/B Comparison Mode"
    # Calculate total time for comparison mode (extra 60s for container restart + health check)
    COMPARE_DURATION_SECS=$(parse_duration "$DURATION")
    COMPARE_TOTAL_SECS=$((COMPARE_DURATION_SECS * 2 + 90))  # 2 benchmarks + restart + health
    COMPARE_TOTAL_MINS=$((COMPARE_TOTAL_SECS / 60))
    COMPARE_TOTAL_SECS_REM=$((COMPARE_TOTAL_SECS % 60))
    log_info "Running two benchmarks: ${BASELINE_LABEL} (baseline, mode ${BASELINE_MODE}) vs Prefix-Aware (optimized)"
    log_info "Each benchmark: $DURATION | Total estimated time: ${COMPARE_TOTAL_MINS}m ${COMPARE_TOTAL_SECS_REM}s"

    # Arm order (review F4): a fixed order lets thermal drift and cache carry-over
    # always land on the same side. --order picks it; bench-runner alternates it
    # across --repeat runs to cancel the bias. The comparison below always treats
    # the --baseline-mode arm as the baseline regardless of which arm ran first.
    if [[ "$ORDER" == "prefix-first" ]]; then
        ARMS=("prefix" "$BASELINE_MODE")
    else
        ARMS=("$BASELINE_MODE" "prefix")
    fi
    log_info "Arm order: ${ARMS[0]} → ${ARMS[1]} (--order $ORDER)"

    # vLLM KV cache carry-over (review F4): only the Ranvier containers are
    # restarted between arms — the vLLM processes keep their KV cache, so the
    # second arm would start vLLM-warm. Since 2026-10-07 every backend's prefix
    # cache is reset before each arm (reset_vllm_prefix_cache above) unless
    # --no-kv-reset asks for the old carry-over behaviour.
    if [[ "$KV_RESET" = true ]]; then
        log_info "vLLM prefix cache is reset before each arm (POST /reset_prefix_cache; --no-kv-reset to keep the carry-over)."
    else
        log_warn "vLLM KV cache is NOT reset between arms (--no-kv-reset; only Ranvier restarts). The arm that runs second starts vLLM-warm."
    fi

    declare -A ARM_REPORT
    arm_i=0
    for arm in "${ARMS[@]}"; do
        arm_i=$((arm_i + 1))
        # Restart Ranvier in this arm's mode (also resets its Prometheus histograms), and
        # drop the previous arm's (or previous run's) KV blocks while it is down
        restart_ranvier_with_mode "$arm"
        # Warm THIS arm's freshly-restarted cluster in its own mode so both arms
        # are identically primed (was previously warmed once, before the restart).
        [[ "$WARMUP" = true ]] && run_warmup "$arm"
        if [[ "$arm" == "$BASELINE_MODE" ]]; then
            ARM_REPORT[baseline]=$(run_benchmark "$BASELINE_MODE" "${BASELINE_LABEL} (Baseline)" "[${arm_i}/2]")
        else
            ARM_REPORT[prefix]=$(run_benchmark "prefix" "Prefix-Aware (Optimized)" "[${arm_i}/2]")
        fi
    done
    REPORT_RR="${ARM_REPORT[baseline]}"
    REPORT_PREFIX="${ARM_REPORT[prefix]}"

    log_header "A/B Comparison Complete"
    echo ""
    echo "Results:"
    echo "  ${BASELINE_LABEL} (baseline, ${BASELINE_MODE}): $REPORT_RR"
    echo "  Prefix-Aware: $REPORT_PREFIX"
    echo ""

    # --kv-events liveness: the one number that says whether the stream was
    # connected, summed across the three nodes' end-of-arm dumps. 0 on the
    # prefix arm means that arm ran on probabilistic residency after all; the
    # compare header says so instead of letting the run pass as a KV-event
    # measurement. The baseline arm subscribes too (the ledger and route
    # materialization run in every routing mode), so both should be nonzero.
    NATIVE_OPS_BASELINE="n/a"
    NATIVE_OPS_PREFIX="n/a"
    NATIVE_ALIGNMENT_PREFIX=""
    if [[ "$KV_EVENTS" = true ]]; then
        NATIVE_OPS_BASELINE=$(native_kv_ops_total "$REPORT_RR")
        NATIVE_OPS_PREFIX=$(native_kv_ops_total "$REPORT_PREFIX")
        NATIVE_ALIGNMENT_PREFIX=$(native_alignment_summary "$REPORT_PREFIX")
        if [[ "$NATIVE_ALIGNMENT_PREFIX" =~ misaligned=([1-9][0-9]*) ]]; then
            log_warn "Alignment probe: ${BASH_REMATCH[1]} backend-node pair(s) MISALIGNED at the end of the prefix arm (${NATIVE_ALIGNMENT_PREFIX}): Ranvier and those backends tokenize differently. Check --chat-template and --tokenizer (BACKLOG section 30)."
        fi
        if [[ "$NATIVE_OPS_PREFIX" == "0" ]]; then
            log_error "--kv-events requested but router_native_kv_ops_total is 0 at the end of the prefix arm: the ZMQ stream never delivered. Check ${VLLM_LOG_DIR}/vllm_gpu*.log for the --kv-events-config publisher and the Ranvier logs for 'KV-event subscriber'. The compare header records it; read this run as probabilistic residency."
        else
            log_ok "Native KV events live: router_native_kv_ops_total ${BASELINE_MODE}=${NATIVE_OPS_BASELINE} prefix=${NATIVE_OPS_PREFIX}"
        fi
    fi

    # Run automatic comparison analysis
    COMPARE_OUTPUT="${OUTPUT_DIR}/compare_$(date +%Y%m%d_%H%M%S).txt"
    # Log run configuration at the top of the compare file for reproducibility
    {
        echo "Command: $ORIGINAL_CMD"
        echo "Git Commit: $(git rev-parse --short HEAD 2>/dev/null || echo 'unknown')"
        echo "Server image: $SERVER_IMAGE_REF, id $SERVER_IMAGE_ID, created $SERVER_IMAGE_CREATED, source $SERVER_IMAGE_SOURCE, tags ${SERVER_IMAGE_TAGS:-none}"
        echo "vLLM Version: $VLLM_VERSION"
        echo "Arm order: ${ARMS[0]} -> ${ARMS[1]} (--order $ORDER); warm-up per-arm: $WARMUP"
        echo "Baseline arm routing mode: ${BASELINE_MODE} (--baseline-mode)"
        if [[ "$KV_RESET" = true ]]; then
            echo "vLLM KV cache reset before each arm via POST /reset_prefix_cache (backends acked: ${KV_RESET_LOG% })"
        else
            echo "vLLM KV cache NOT reset between arms (--no-kv-reset; Ranvier-only restart)"
        fi
        if [[ "$KV_EVENTS" = true ]]; then
            echo "Native KV events: ON (--kv-events; vLLM --kv-events-config zmq on ports ${KV_EVENTS_PORT_START}+, RANVIER_KV_EVENTS_ENABLED=true, materialize=${RANVIER_KV_EVENTS_MATERIALIZE:-false}, indexed depth=${RANVIER_KV_EVENTS_MAX_INDEXED_TOKEN_DEPTH:-2048}, replication=${RANVIER_REPLICATION_MAX_HOLDERS:-0}, chat template=${RANVIER_CHAT_TEMPLATE_FORMAT:-none}, tokenizer=${RANVIER_TOKENIZER_HOST_FILE:-bundled gpt2}); router_native_kv_ops_total at end of arm: ${BASELINE_MODE}=${NATIVE_OPS_BASELINE} prefix=${NATIVE_OPS_PREFIX}; alignment probe (prefix arm, backend-node pairs): ${NATIVE_ALIGNMENT_PREFIX:-n/a}"
            if [[ -n "$TOKENIZER_ALIGNMENT_WARNING" ]]; then
                echo "WARNING: --kv-events but ${TOKENIZER_ALIGNMENT_WARNING}: Ranvier did not tokenize as vLLM does, so no native KV event could match a routing key; read every native counter below as unaligned (BACKLOG section 29)."
            fi
        else
            echo "Native KV events: off (residency estimated from the vLLM /metrics scrape)"
            if [[ "${RANVIER_REPLICATION_MAX_HOLDERS:-0}" -ge 1 ]]; then
                echo "WARNING: --replication ${RANVIER_REPLICATION_MAX_HOLDERS} without --kv-events: replication cannot fire without verified holders; this run measured plain least-loaded spillover."
            fi
        fi
        echo "Ranvier Env: $(env | grep '^RANVIER_' | sort | tr '\n' ' ')"
        echo ""
    } > "$COMPARE_OUTPUT"
    if [[ -f "tests/integration/results_parser.py" ]]; then
        log_info "Running comparison analysis..."
        if python3 tests/integration/results_parser.py compare \
            "${REPORT_RR}/benchmark.log" \
            "${REPORT_PREFIX}/benchmark.log" \
            >> "$COMPARE_OUTPUT" 2>&1; then
            # Print comparison to terminal
            cat "$COMPARE_OUTPUT"
            echo ""
            log_ok "Comparison saved to: $COMPARE_OUTPUT"
        else
            log_warn "Comparison analysis failed - check logs manually"
            cat "$COMPARE_OUTPUT" 2>/dev/null || true
        fi
    else
        log_info "Compare TTFT improvements in the benchmark logs"
    fi
else
    # The arm label, manifest and BENCHMARK_MODE follow the mode the servers get from the
    # host environment (compose default: prefix), not a literal.
    SINGLE_ARM_MODE="${RANVIER_ROUTING_MODE:-prefix}"
    [[ "$SKIP_VLLM" = true ]] && log_warn "Single-arm run on running backends: their KV cache keeps whatever earlier runs left in it."
    restart_ranvier_with_mode "$SINGLE_ARM_MODE"
    [[ "$WARMUP" = true ]] && run_warmup "$SINGLE_ARM_MODE"
    run_benchmark "$SINGLE_ARM_MODE" "Single arm (${SINGLE_ARM_MODE})"
fi

log_header "Benchmark Complete"
log_ok "All results saved to $OUTPUT_DIR/"
echo ""

# Display quick summary if results exist
LATEST_REPORT=$(ls -td ${OUTPUT_DIR}/*/ 2>/dev/null | head -1)
if [[ -n "$LATEST_REPORT" && -f "${LATEST_REPORT}/benchmark.log" ]]; then
    log_info "Quick Summary (from ${LATEST_REPORT}):"
    echo ""
    # Extract key metrics from log if available
    if grep -q "TTFT" "${LATEST_REPORT}/benchmark.log" 2>/dev/null; then
        grep -E "(P50|P99|Cache hit|Requests/s|Error)" "${LATEST_REPORT}/benchmark.log" | head -10 || true
    fi
    echo ""
    log_info "Full results:"
    echo "  Log:    ${LATEST_REPORT}/benchmark.log"
    echo "  Stats:  ${LATEST_REPORT}/results_stats.csv"
    echo "  Report: ${LATEST_REPORT}/report.html"
    if [[ "$LOG_ALL" = true && -n "${RUN_LOG:-}" ]]; then
        echo "  Run:    $RUN_LOG"
    fi
fi

echo ""
log_info "To compare results, use:"
echo "  python3 tests/integration/results_parser.py compare <baseline/benchmark.log> <new/benchmark.log>"
