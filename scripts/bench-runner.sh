#!/bin/bash
# =============================================================================
# Ranvier Benchmark Runner - Multi-Run Orchestrator
# =============================================================================
#
# Runs a series of benchmark configurations sequentially via bench.sh.
# Tracks progress, captures results, and produces a summary report.
#
# Usage:
#   ./scripts/bench-runner.sh                          # Default: --suite headline (x3 repeats)
#   ./scripts/bench-runner.sh --suite headline         # The figures to quote: open loop, realistic prompts, x3
#   ./scripts/bench-runner.sh --suite rebaseline       # Historical: the 4-config matrix of 2026, x3
#   ./scripts/bench-runner.sh --suite epsilon          # Historical Leg V1: bounded-load epsilon 0.5, x3
#   ./scripts/bench-runner.sh --suite fitted           # 13B (10u, 20u, 30u) with a prefix set that fits its KV cache, x3
#   ./scripts/bench-runner.sh --suite low              # Exploratory: 70B, 64-user stress
#   ./scripts/bench-runner.sh --suite kvrepl           # Rows 17/18 with replication by diversion (BACKLOG §28 Step 8), x3
#   ./scripts/bench-runner.sh --suite all              # rebaseline + epsilon + fitted + low
#   ./scripts/bench-runner.sh --suite custom --file runs.txt  # Custom run file
#   ./scripts/bench-runner.sh --dry-run                # Preview what would run
#   ./scripts/bench-runner.sh --resume 3               # Resume from run #3
#
# Custom run file format (one bench.sh invocation per line):
#   # Comments start with #
#   --compare --model meta-llama/Llama-3.1-8B-Instruct --warmup --duration 10m --users 20
#   --compare --model meta-llama/CodeLlama-13b-Instruct-hf --warmup --duration 10m --users 30 --max-model-len 8192
#
# =============================================================================

set -euo pipefail

# -----------------------------------------------------------------------------
# Configuration
# -----------------------------------------------------------------------------

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BENCH_SH="${SCRIPT_DIR}/bench.sh"
RUNNER_OUTPUT_DIR="benchmark-reports"
PAUSE_BETWEEN_RUNS=60  # seconds between runs for GPU cooldown

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
BOLD='\033[1m'
NC='\033[0m'

# Capture original command for logging
ORIGINAL_CMD="$0 $*"

# State
RESUME_FROM=0
DRY_RUN=false
SUITE="headline"
REPEAT_SET=false   # true when --repeat was passed; most suites default to 3
CUSTOM_FILE=""
STOP_ON_FAILURE=false
STARTUP_RETRY_SECS=180   # --startup-retry N: re-run once a run that fails within N s (0 = off)
BUILD_IMAGE=false
IMAGE=""                 # --image REF: forward to every bench.sh run
MAX_BAD_RATE=""          # --max-bad-rate PCT: forward to every bench.sh run
ALLOW_STALE_IMAGE=false  # --allow-stale-image: forward to every bench.sh run (image older than this checkout's src/)
SKIP_RUNS_RAW=""   # comma-separated list from --skip
REPEAT=1           # --repeat N: run each config N times, then aggregate (median/IQR)

# -----------------------------------------------------------------------------
# Logging
# -----------------------------------------------------------------------------

log_header()  { echo -e "\n${BOLD}${CYAN}$1${NC}"; echo -e "${CYAN}$(printf '═%.0s' {1..60})${NC}"; }
log_info()    { echo -e "${BLUE}▸${NC} $1"; }
log_ok()      { echo -e "${GREEN}✓${NC} $1"; }
log_warn()    { echo -e "${YELLOW}⚠${NC} $1"; }
log_error()   { echo -e "${RED}✗${NC} $1"; }
log_run()     { echo -e "${BOLD}${CYAN}[$1/$2]${NC} $3"; }

# Format seconds as Xh Ym Zs
fmt_duration() {
    local secs=$1
    local h=$((secs / 3600))
    local m=$(( (secs % 3600) / 60 ))
    local s=$((secs % 60))
    if [[ $h -gt 0 ]]; then
        echo "${h}h ${m}m ${s}s"
    elif [[ $m -gt 0 ]]; then
        echo "${m}m ${s}s"
    else
        echo "${s}s"
    fi
}

# Parse a duration string (e.g., "10m", "1h", "30s") to seconds
parse_duration() {
    local duration="$1"
    local num="${duration%[smhSMH]}"
    local unit="${duration##*[0-9]}"
    case "$unit" in
        s|S) echo "$num" ;;
        m|M) echo $((num * 60)) ;;
        h|H) echo $((num * 3600)) ;;
        *)   echo "$num" ;;
    esac
}

# Splits a run's argument string into ARGS the way a shell would read it: quotes group
# words, and nothing is expanded or executed.
split_args() {
    mapfile -t ARGS < <(printf '%s\n' "$1" | xargs -n1 printf '%s\n')
}

# Estimate total benchmark seconds for a set of bench.sh args.
# Accounts for --duration, --compare (2x), --warmup (+130s per arm), and vLLM startup (~300s).
estimate_run_seconds() {
    local args="$1"
    local duration="5m"  # bench.sh default
    local has_compare=false
    local has_warmup=false

    # Parse relevant flags from the arg string
    split_args "$args"
    set -- "${ARGS[@]}"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --duration)  duration="$2"; shift 2 ;;
            --compare)   has_compare=true; shift ;;
            --warmup)    has_warmup=true; shift ;;
            *)           shift ;;
        esac
    done

    local secs
    secs=$(parse_duration "$duration")

    if [[ "$has_warmup" == true ]]; then
        secs=$((secs + 120 + 10))  # 2m warmup + 10s pause, in each arm
    fi
    if [[ "$has_compare" == true ]]; then
        secs=$((secs * 2 + 30))  # two benchmarks + 30s pause between
    fi

    # Add estimated overhead: vLLM startup (~5min) + Ranvier startup (~30s)
    secs=$((secs + 330))

    echo "$secs"
}

# Check if a run number should be skipped (via --resume or --skip).
# Returns 0 (true) if the run should be skipped, 1 (false) if it should execute.
should_skip() {
    local run_num=$1
    # --resume: skip everything before the resume point
    if [[ $RESUME_FROM -gt 0 && $run_num -lt $RESUME_FROM ]]; then
        return 0
    fi
    # --skip: skip specific run numbers
    [[ " ${SKIP_RUNS[*]:-} " == *" $run_num "* ]] && return 0
    return 1
}

# One line of key figures from a benchmark.log, read from its BENCHMARK_STATS_JSON block
# (per-bucket stats repeat the same keys, so grep would find several).
extract_metrics() {
    python3 - "$1" 2>/dev/null <<'PY' || true
import json, sys
stats = None
with open(sys.argv[1], errors="replace") as log:
    for line in log:
        if "BENCHMARK_STATS_JSON:" in line:
            stats = json.loads(line.split("BENCHMARK_STATS_JSON:", 1)[1])
if stats:
    def show(label, key, form):
        value = stats.get(key)
        return [f"{label} {form.format(value)}"] if value is not None else []
    bad = stats.get("failed_requests", 0) + stats.get("incomplete_requests", 0)
    print(", ".join(
        show("TTFT P50", "ttft_p50_ms", "{:.0f} ms") + show("P99", "ttft_p99_ms", "{:.0f} ms")
        + show("KV hit", "kv_prefix_cache_hit_rate_pct", "{:.0f}%")
        + show("same backend", "route_consistency_pct", "{:.0f}%")
        + [f"{stats.get('total_requests', 0)} requests, {bad} failed or incomplete"]))
PY
}

# -----------------------------------------------------------------------------
# Help
# -----------------------------------------------------------------------------

print_help() {
    cat << 'EOF'
Ranvier Benchmark Runner - Multi-Run Orchestrator

Runs a series of benchmark configurations sequentially via bench.sh,
tracking progress and producing a summary report.

USAGE:
    ./scripts/bench-runner.sh [OPTIONS]

OPTIONS:
    --suite NAME        Which benchmark suite to run: headline (default), rebaseline, epsilon, fitted, placement, baseline, saturation, kvevents, kvablate, kvreset, kvrepl, low, all, custom
                          custom - use a custom run file (requires --file)
    --file FILE         Path to custom run file (one bench.sh arg set per line)
    --dry-run           Preview runs without executing
    --resume N          Resume from run number N (1-indexed, skips runs before N)
                        Finished runs are remembered in <output-dir>/runner_state.tsv,
                        so the aggregates still include their results.
    --skip LIST         Skip specific runs by number (e.g., --skip 9,10 or --skip 4-9)
    --pause SECONDS     Pause between runs for GPU cooldown (default: 60)
    --stop-on-failure   Stop the suite if any run fails (default: continue)
    --startup-retry N   Re-run a failed run once, immediately, when it failed within
                        N seconds, i.e. before any measurement (a vLLM engine-core
                        init failure, a port still held by the previous run). 0
                        disables. Default 180. The 2026-10-06 rebaseline lost its
                        13B 20u rep 2 to a 47 s start-up failure and needed a
                        manual rerun; measured runs that fail are never retried.
    --build-image       Build ranvier:latest from this checkout once, before the
                        first run. REQUIRED when the suite is the acceptance test
                        for a C++ change on a branch: bench.sh otherwise reuses
                        whatever ranvier:latest exists (and refuses if it predates
                        the newest src/ commit).
    --image REF         Forward bench.sh's --image to every run: benchmark this Ranvier
                        image, for example ghcr.io/ranvier-systems/ranvier:2.6.1
    --max-bad-rate PCT  Forward bench.sh's --max-bad-rate to every run (default there: 1)
    --allow-stale-image Forward bench.sh's --allow-stale-image to every run: benchmark
                        the existing ranvier:latest although this checkout has newer
                        src/ commits. For suites that deliberately run on the current
                        image (kvablate: the knobs are env, the depth defect is masked
                        by --kv-events-depth 4096); every manifest records the override.
    --output-dir DIR    Output directory (default: benchmark-reports)
    --repeat N          Run each config N times, then aggregate median/IQR per
                        config and print a verdict (default: 1). Variance is the
                        top benchmark confound; a single run is not a result.
                        Aggregates are written to <output-dir>/aggregates/.
                        For --compare configs, the A/B arm order alternates across
                        repeats (rr-first / prefix-first) to cancel order bias,
                        unless the config already pins --order. Each repeat also gets
                        its own workload seed (42, 43, ...), the same in both arms;
                        the historical suites keep seed 42.
    -h, --help          Show this help

BUILT-IN SUITES:
    headline (4 configs x 2 arms x 3 repeats, ~6h15m) — the DEFAULT, and the figures
      to quote. The validity audit of January 2027 found that the suites below
      overstate prefix routing (.dev-context/benchmark-validity-audit-2027-01-02.md).
      This one has an open loop (the same requests at the same times in both arms),
      a question of its own in every request, popular and rare prefixes (Zipf 1), replies
      of up to 200 tokens, vLLM's default share of GPU memory, and two real baselines:
      1. 8B   20 requests/s   vs least_loaded
      2. 8B   20 requests/s   vs direct (round robin over the backends, no Ranvier)
      3. 13B   3 requests/s   vs least_loaded, 16 prefixes of 2000..4000 tokens
      4. 13B   3 requests/s   vs direct, same prefixes
      Decide before the run: P99 TTFT decides each row, and the verdict line gives it.
      P50, P95, whole-reply time and KV hit rate describe it. Rows 1 and 2 must never be
      used to tune a default; they are the check on defaults tuned elsewhere.
      The rates come from a simulation fitted to the October 2026 runs, so try them first:
        ./scripts/bench-runner.sh --repeat 1 --skip 2,4      (about 1 hour)
      If requests started late, or the baseline's P99 is above ~5 s, lower the rate.

    ALL SUITES BELOW ARE HISTORICAL. They keep the workload their results were measured
    with: nearly every request repeats an earlier one (--question-tokens 0), all prefixes
    are equally popular, the loop is closed, and the "round-robin" baseline is the
    server's RANDOM mode (--baseline-mode random), whose P99 is much worse than round
    robin's. Use them to compare with those results, not for new claims. Only the
    warm-up differs: 2 minutes at the run's load instead of 1 minute with 2 users.

    rebaseline (4 configs x 2 arms x 3 repeats, ~8h):
      The 2026-07-13 headline matrix, re-run on the fixed tooling (audit
      2026-09-30: routing DB no longer carried across arms, seeded prefix
      pool, exact TTFT percentiles, route consistency + KV hit rate).
      Unflagged, so the prefix arm runs whatever defaults the image ships
      (2.2.0: epsilon 1.0, live in-flight signal, least-loaded placement).
      It was the citable README table until the headline suite.
      1. 8B  20 users 10m   --compare --warmup
      2. 13B 30 users 30m   --compare --warmup
      3. 13B 20 users 10m   --compare --warmup
      4. 13B 10 users 10m   --compare --warmup
      Pre-registered rule: the July headline is REPRODUCED only if the
      aggregate prints CONSISTENT IMPROVEMENT for 1 and 2 and CONSISTENT
      REGRESSION for 4. MIXED or NO RELIABLE EFFECT is reported as such.

    epsilon (2 configs x 2 arms x 3 repeats, ~4h) — HISTORICAL. Leg V1 of the
      load-gating proposal, designed when 0.25 was the default: the knob that
      actually moves diversion under the shipped bounded_load strategy
      (--bounded-load-epsilon 0.5 vs the then-default 0.25). Since 2.2.0 the
      default is 1.0, so this suite now pins a TIGHTER threshold than
      shipping; the open question is 0.1 on the fitted set, not 0.5.
      5. 13B 30 users 30m   --compare --warmup --bounded-load-epsilon 0.5
      6. 13B 10 users 10m   --compare --warmup --bounded-load-epsilon 0.5
      The treatment is each run's PREFIX arm; compare it against the
      rebaseline suite's prefix arm for the same config:
        results_parser.py aggregate <eps0.5 prefix dirs> --baseline <rebaseline prefix dirs>
      Rule: adopt 0.5 only if median P99 improves >= 10% with no incomplete-
      rate regression; record whether it WORSENS 13B/10u (Option 0 evidence).
      For the factor/floor variant add --hash-strategy jump, or bench.sh refuses.

    fitted (3 configs x 2 arms x 3 repeats, ~6.5h) — 13B in the regime where routing
      can matter. The rebaseline 13B rows run a ~250k-token hot set against
      ~11.6k tokens of KV per backend (measured 2026-10-01 on A100-40GB: KV
      hit rate 5% round-robin vs 14% prefix at 30 users, with preemptions),
      so every backend evicts whatever the router does. These rows shrink
      the set to 16 prefixes of 2000..4000 tokens (~48k, ~6k per backend):
      7. 13B 10 users 10m   --compare --warmup --num-prefixes 16 --prefix-max-tokens 4000
         A backend's share plus 10 users' in-flight requests fits comfortably.
      8. 13B 20 users 10m   same set. Marginal: ~6k share + ~7.5k in-flight
         slightly exceeds 11.6k, so expect some eviction; it is the load
         gradient point between row 7 and the rebaseline rows, not a clean fit.
      9. 13B 30 users 30m   same set. The rebaseline 30u row times out in both
         arms (eviction regime: 50 prefixes x 2000..8000 tokens against 11.6k
         KV tokens per backend); this row gives the high-load regime a
         measurement without timeouts. Measured 2026-10-06/07 on 2.2.0:
         -43.1 / -42.0 / -34.1% P99, zero incompletes both arms, +15% rps.
      Compare row 7 with rebaseline row 4, row 8 with rebaseline row 3 and
      row 9 with rebaseline row 2 (same load, default set). If the low-load
      regression persists on the fitted set, it is not a cache-capacity
      artefact. (Resolved 2026-10-05: it was the divert policy, see
      docs/benchmarks/benchmark-results-current.md; rows 7 and 8 under the
      2.2.0 defaults measured -34.5% and -57.5% median P99.)

    low (2 runs, exploratory, not part of any headline):
      10. 70B model test (16 users, TP auto)
      11. 8B high-concurrency stress (64 users, single arm)

    baseline (2 configs x 2 arms x 3 repeats, ~4.5h) — prefix vs LEAST-LOADED, the
      strongest no-affinity baseline (--baseline-mode least_loaded: lowest live
      in-flight count, no ART, no learning; the same load signal the prefix
      divert policy reads). Fitted set, 13B 20u/10m and 30u/30m: the two rows
      where the prefix-vs-round-robin win is largest (-57% / -42% P99). Reads:
      the prefix arm's margin here is what affinity adds over load balancing;
      least_loaded's own margin over round-robin is the fitted-suite number
      minus this one on the same row. Requires an image with the least_loaded
      routing mode (2.3.0+); bench.sh aborts the arm on a mode mismatch.
      12. 13B 20 users 10m   --compare --baseline-mode least_loaded --num-prefixes 16 --prefix-max-tokens 4000
      13. 13B 30 users 30m   same
      Measured 2026-10-08: 20u P99 -14.6/-13.8/-20.8% (3/3), 30u -6.5/+6.6/+11.3%
      (mixed); P50 -27..-29% and rps +6..+9% at both loads. Least-loaded alone is
      ~-50%/-41% P99 vs round-robin, so the tail win is mostly load balancing.

    saturation (3 configs x 2 arms x 3 repeats, ~8h) — can a tighter divert cap recover
      the saturation tail against LEAST-LOADED without giving back P50 / KV?
      The baseline suite (2026-10-08) found prefix has no reliable P99 edge over
      least_loaded at 30 users (-6.5 / +6.6 / +11.3) because the prefix arm's
      concentration (Gini 0.08-0.11 vs 0.002-0.005) is itself the tail; the 2x
      cap (epsilon 1.0) permits it. Same fitted 30u/30m row, baseline arm
      least_loaded, prefix arm at epsilon 0.5 and 0.25; plus the 50-prefix 20u
      row vs least_loaded, which has one repeat (P99 parity, P50 -16.6%).
      Pre-registered reading: an epsilon that matches least_loaded's P99 at 30u
      (MIXED or better, no CONSISTENT REGRESSION) while keeping P50 within 5
      points of -28% and KV above 40% becomes the default; if none does both,
      1.0 stays and the docs state the trade-off. Compare rows 14/15 with the
      baseline suite's 30u row (epsilon 1.0) in results/2026-10-08-baseline-least-loaded/.
      14. 13B 30 users 30m   --compare --baseline-mode least_loaded --bounded-load-epsilon 0.5  (fitted set)
      15. 13B 30 users 30m   same at --bounded-load-epsilon 0.25
      16. 13B 20 users 10m   --compare --baseline-mode least_loaded  (50-prefix set)
      Measured 2026-10-09 (KV reset 8/8 every arm): epsilon 0.5 P99 -7.3/+6.0/+1.3 (MIXED,
      KV 42-44%, diverts 24%); epsilon 0.25 +11.1/+4.8/+25.4 (CONSISTENT REGRESSION, KV
      32-37%, diverts 30%); no epsilon recovers the tail, 1.0 stays. 50-prefix 20u vs
      least_loaded: +22.9/+24.9/+21.7 P99 (the 10-08 carry-over rep's parity was the
      cache), P50 -9..-16%, KV 3-5x, fewer timeouts. Record: results/2026-10-09-saturation/.

    kvevents (2 configs x 2 arms x 3 repeats, ~2h50m) — the native KV-event subscriber
      on GPUs for the first time: bench.sh --kv-events launches every vLLM with
      --kv-events-config (ZMQ publisher), the nodes with RANVIER_KV_EVENTS_ENABLED=true,
      and Locust registers each backend with kv_events_port. Both arms get the stream.
      Read the FIRST compare's "Native KV events" header line and "native KV events"
      counter rows before anything else: router_native_kv_ops_total must be > 0 on
      the prefix arm and stream_resets ~0, or the stream never connected and the suite
      measured probabilistic residency again (bench.sh also logs an error). Then the
      question: does block-exact residency (verified evictions downgrade hits to a
      backend that no longer holds the prefix; PUSH routes learned from BlockStored)
      move the rows prefix ties or loses against least_loaded?
      Pre-registered reading: row 17 (fitted 20u; baseline suite -14.6/-13.8/-20.8%
      P99 without the stream) must not regress. Row 18 (50-prefix 20u; saturation
      suite +22.9/+24.9/+21.7% P99 vs least_loaded) is the eviction-regime acceptance
      row: a consistent improvement is the finding; MIXED with KV above today's 23-32%
      is progress; an unchanged consistent regression means verified residency alone
      does not fix the eviction regime and the holder-aware divert (BACKLOG section 27)
      is the next change.
      17. 13B 20 users 10m   --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --chat-template llama2 --num-prefixes 16 --prefix-max-tokens 4000
      18. 13B 20 users 10m   --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --chat-template llama2  (50-prefix set)
      Measured 2026-10-13 with materialization ON (verified-cold policy, image a298ad6;
      0 evictions, 107-134 cold hits re-prefilled per arm): row 17 +73.0 / -10.3 / +25.7,
      row 18 +24.6 / +2.1 / +12.5. The prefix-first reps (-10.3, +2.1) sat at or above the
      stream-off control; every rep where the prefix arm ran SECOND regressed, with 3.4x
      the materialized routes from the replayed first-arm history. The kvmat ablation the
      same day (row 17, materialization off, x3) read -13.2 / -10.1 / -12.7 (control
      -12.5) with the replay still applied: materialization was the whole second-arm
      effect, so it is now off by default and these rows pass --kv-events-materialize off
      explicitly (identical on an image with the new default). Row 17 verdict: neutral.
      Row 18 measured 2026-10-14 with materialization off (image ee8283a, --resume 4, x3):
      +23.1 / +14.7 / +18.9 against +22.9 / +24.9 / +21.7 stream-off, same P50 / KV /
      timeouts / throughput; the 10-13 +2.1 rep did not reproduce and is withdrawn.
      holder_redirects 0 on every arm (one home per prefix, no second holder to go to).
      Row 18 verdict: neutral; the stream fixes neither row's standing vs least_loaded and
      is closed as a signal question. The eviction regime is a replication question
      (BACKLOG section 27). Both rows stay in the suite as the stream-on regression check.
      UNALIGNED (2026-10-16, BACKLOG section 29): every number in this entry routed on GPT-2
      ids of untemplated text while vLLM cached CodeLlama ids of the llama2 template, so no
      event could match a routing key; the P99s stand, the stream readings do not. The rows
      now pass --chat-template llama2 (tokenizer from the HF cache under --kv-events); read
      the compare's routing_key_matches > 0 before anything else.
      Measured ALIGNED 2026-10-17 (image e46cb25, x3): row 17 -18.1 / -21.8 / -17.3 (3/3,
      KV 70-74%), row 18 -1.7 / -13.4 / +4.0 (no reliable effect, KV 29-37%);
      routing_key_matches 1.5k-3.8k, holder_redirects 100-208. Aligned stream-off control
      (x1, 2026-10-18): row 17 -6.4, row 18 +13.5, so the stream is the gain.

    kvablate (3 configs x 2 arms x 1 repeat, ~1h25m) — separates the two things the native
      stream does to routing, after kvevents run 1 (2026-10-10, stream live: kv_ops 2.0M)
      turned the fitted 20u row from -12.5% P99 vs least_loaded (control, stream off) into
      +84.8%, with KV hits 68% -> 27%, route consistency 53% -> 37%, Gini 0.08 -> 0.14,
      87,015 routes materialized and 98 verified-eviction downgrades (3.4%).
      Suspect A, route materialization: PUSH routes at every block boundary up to 128
      tokens of every prefill, so a short header shared by prompts becomes an affinity
      anchor that funnels unrelated prefixes onto one backend. Suspect B, the verified
      lookup at a routing depth beyond the 2,048-token index: the fitted prefixes are
      2,000-4,000 tokens, so a deep hit is "absent" by construction and downgraded with
      certainty (fixed on the branch by skipping verification beyond the indexed depth;
      --kv-events-depth 4096 masks it on an image without the fix).
      20. 13B 20 users 10m   --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off   (fitted set)
      21. 13B 20 users 10m   same, --kv-events-depth 4096 (materialize on)
      22. 13B 20 users 10m   same, --kv-events-materialize off --kv-events-depth 4096
      Reading: row 20 back near -12% with KV ~65% => materialization is the damage; row 21
      alone recovering => the depth defect dominates; row 22 is the configuration the
      kvevents suite should rerun with. One repeat each; promote the winner to x3.
      (HISTORICAL: these rows measured the pre-2026-10-11 downgrade policy; row 20's
      question was re-asked under the new policy as the kvmat custom run, see kvevents.)
      Runs on the CURRENT image by design: pass --allow-stale-image, since this checkout's
      src/ is newer than the image (the depth-gate fix) and bench.sh refuses otherwise.
      Measured 2026-10-11: row 20 +163.2% P99 (KV 22.5%, Gini 0.19, 119 verified evictions),
      row 21 +77.0% (KV 25%, Gini 0.15, 109 evictions), row 22 +187.8% (KV 24.5%, Gini 0.14,
      97 evictions; P99 5.05 s failed the validation gate). Neither knob is the driver: the
      downgrade of a verified-cold hit to miss placement re-learned the prefix elsewhere on
      every evicted block (~110 home migrations per arm). Policy changed on the branch
      (verified-cold -> another verified holder, else stay home); rerun kvevents on that image.
      UNALIGNED (2026-10-16, BACKLOG section 29): no event could match a routing key, so the
      "verified evictions" were not block evictions and materialized routes were never read.
      Not re-flagged: worth one aligned rep (pass --chat-template llama2 via a custom row).

    kvreset (1 config x 2 arms x 3 repeats, ~1h15m) — the 8B 20u row with the between-arm
      KV reset acknowledged. The reset exists for this row (2026-10-06: prefix-first
      repeats ~9 points weaker because round-robin inherited the prefix arm's warm cache)
      and has never run on it: it 404'd on 2026-10-08 and worked on 13B rows only on
      2026-10-09. Expected: rr-first and prefix-first repeats converge on the -27% median
      and the compare header reads "backends acked: 8/8" for both arms.
      19. 8B 20 users 10m    --compare  (50-prefix set; matrix row 1 with the reset working)
      Measured 2026-10-13, 8/8 acked every arm: -23.7 / -19.4 / -21.3 (median -21.3, 3/3);
      the order gap fell from 9 points to 4 and the row's number moves from -26.7 to -21.3.

    kvrepl (2 configs x 2 arms x 3 repeats, ~2h50m) — replication by diversion (BACKLOG
      section 28): kvevents rows 17 and 18 with --replication 2 (routing.replication
      .max_holders), so an over-allowance ART hit goes to a verified holder of its prefix,
      else to one probe-order designated replica, and at two holders stays on the
      least-loaded holder instead of minting a third copy.
      1. 13B 20 users 10m   --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --replication 2 --chat-template llama2 --num-prefixes 16 --prefix-max-tokens 4000  (row 17)
      2. 13B 20 users 10m   --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --replication 2 --chat-template llama2  (row 18, 50-prefix set)
      Read first: router_replica_designations_total > 0 on the prefix arm of the first
      compare ("replication" row), else designation never fired and the suite measured
      holder-aware dispatch alone; then router_replica_dispatches_total > 0, else the
      stream never confirmed a replica (replicas evaporated before overflow reached them)
      and the mechanism is untested, not refuted.
      Pre-registered reading, row 18 (+23.1 / +14.7 / +18.9% P99 vs least_loaded without
      replication). Read the KV hit rate before P99; replication can move it either way:
        CONSISTENT IMPROVEMENT (3/3 negative) with KV hit >= 23%: the finding. Flip
          max_holders to 2 by default ONLY if row 17 also holds.
        MIXED with replica_dispatches >> 0 and KV >= 23-30%: the mechanism works and
          capacity does not; next is the cap (try 3) or KV-aware dispatch, not more
          replication logic.
        CONSISTENT REGRESSION with replica_dispatches ~ 0 and designations >> 0: replicas
          do not survive long enough to be read; replication by diversion is refuted on
          this fleet (the next idea needs a pinned, engine-side replica).
        CONSISTENT REGRESSION with replica_dispatches >> 0 and KV below 23%: replicas
          evicted the rest of the set; replication costs more cache than it saves here.
          Stop; the README line is the "which regime you are in" claim.
      Row 17 (fitted 20u, control -12.5%) must not regress: 3/3 within a point of the
      control. If it regresses while row 18 improves, the hotness gate (section 28 Step 9).
      Ran 2026-10-16 UNALIGNED (BACKLOG section 29): designations 143-174 per prefix arm,
      replica_dispatches / holder_redirects 0 everywhere, so no replica was ever visible;
      row 17 -12.5/-20.0/-15.1, row 18 +1.0/-2.5/+10.9 (designation alone; inconclusive).
      Read routing_key_matches > 0 first, then the replication row.
      Measured ALIGNED 2026-10-18 (image e46cb25, x3): row 17 -23.1 / -24.2 / -21.9 (3/3,
      KV 80-82%, dispatches 79-109 > designations 47-61); row 18 +2.9 / -6.4 / -11.8 (MIXED,
      KV 26-33%, designations 133-162 per 33-52 dispatches). Row 17 holds; row 18 is the
      "mechanism works, capacity does not" outcome, so max_holders stays 0 by default.
      Needs an image carrying section 28 Steps 1-6; --resume 4 runs row 18 alone.

    all = rebaseline + epsilon + fitted + placement + baseline + saturation + kvevents +
      kvablate + kvreset + low + kvrepl (every suite but headline; the epsilon and placement
      rows included — pass --skip to drop them).

    Retired (see .dev-context/benchmark-accuracy-audit-2026-09-30.md):
      - prefix-ratio 0.5/0.7 sweep: SHARED_PREFIX_RATIO only governs 20% of the
        stress distribution, so those rows never measured what they said.
      - client-tokenization comparison: client tokenization runs outside the
        TTFT timer and server tokenization inside it (finding 13); re-add once
        the timer is placed consistently.
      - 8B 16K-prefix run: superseded by the KV-regime check (manifest now
        records each backend's KV capacity next to the prefix working set).

    placement (2 configs x 2 arms x 3 repeats, ~3h) — HISTORICAL. The fitted 20u
      and 10u rows with --miss-placement least_loaded: the acceptance test for
      least-loaded cache-miss placement (BACKLOG section 27), run as v1..v4 on
      2026-10-03..05. least_loaded is the default since 2.2.0, so this suite is
      now identical to fitted on a 2.2.0 image; keep it for re-running the leg
      against an older image or with --miss-placement hash on the rr arm.

    headline, rebaseline, epsilon, fitted, placement, baseline, saturation, kvevents, kvreset and kvrepl default to --repeat 3; pass --repeat 1 for a smoke run.

ADDING NEW RUNS:
    Edit define_runs() in this script. Each run is one line:
      add_run <suite> "<label>" <bench.sh args...>     # suite: headline | rebaseline | epsilon | fitted | placement | baseline | saturation | kvevents | kvablate | kvreset | kvrepl | low
    Use --dry-run to verify numbering after changes.

CUSTOM RUN FILE FORMAT:
    # One set of bench.sh arguments per line
    # Lines starting with # are comments, blank lines are skipped
    --compare --model meta-llama/Llama-3.1-8B-Instruct --warmup --duration 10m --users 20
    --compare --model meta-llama/CodeLlama-13b-Instruct-hf --warmup --duration 10m --users 30 --max-model-len 8192

EXAMPLES:
    # Preview the default headline suite (12 runs: 4 configs x 3 repeats)
    ./scripts/bench-runner.sh --dry-run

    # Run the Leg V1 epsilon suite
    export HF_TOKEN=hf_xxx
    ./scripts/bench-runner.sh --suite epsilon

    # Run all benchmarks, stop if one fails
    ./scripts/bench-runner.sh --suite all --stop-on-failure

    # Resume from run #4 after a failure
    ./scripts/bench-runner.sh --suite all --resume 4

    # Skip specific runs (e.g., skip 70B if GPUs are only 40GB)
    ./scripts/bench-runner.sh --suite all --skip 10

    # Skip multiple runs
    ./scripts/bench-runner.sh --suite all --skip 9,10

    # Use a custom list of runs
    ./scripts/bench-runner.sh --suite custom --file my-runs.txt

EOF
}

# -----------------------------------------------------------------------------
# Argument parsing
# -----------------------------------------------------------------------------

while [[ $# -gt 0 ]]; do
    case $1 in
        --suite)            SUITE="$2"; shift 2 ;;
        --file)             CUSTOM_FILE="$2"; shift 2 ;;
        --dry-run)          DRY_RUN=true; shift ;;
        --resume)           RESUME_FROM="$2"; shift 2 ;;
        --skip)             SKIP_RUNS_RAW="$2"; shift 2 ;;
        --pause)            PAUSE_BETWEEN_RUNS="$2"; shift 2 ;;
        --stop-on-failure)  STOP_ON_FAILURE=true; shift ;;
        --startup-retry)    STARTUP_RETRY_SECS="$2"; shift 2 ;;
        --build-image)      BUILD_IMAGE=true; shift ;;
        --image)            IMAGE="$2"; shift 2 ;;
        --max-bad-rate)     MAX_BAD_RATE="$2"; shift 2 ;;
        --allow-stale-image) ALLOW_STALE_IMAGE=true; shift ;;
        --output-dir)       RUNNER_OUTPUT_DIR="$2"; shift 2 ;;
        --repeat)           REPEAT="$2"; REPEAT_SET=true; shift 2 ;;
        -h|--help)          print_help; exit 0 ;;
        *)                  log_error "Unknown option: $1"; echo "Run with --help for usage."; exit 1 ;;
    esac
done

for given in "--resume:$RESUME_FROM" "--pause:$PAUSE_BETWEEN_RUNS" "--startup-retry:$STARTUP_RETRY_SECS"; do
    if ! [[ "${given#*:}" =~ ^[0-9]+$ ]]; then
        log_error "${given%%:*} must be a number (got: ${given#*:})"
        exit 1
    fi
done
if [[ -n "$IMAGE" && "$BUILD_IMAGE" = true ]]; then
    log_error "--image can't be combined with --build-image"
    exit 1
fi

# --skip 2,5-7 becomes the list 2 5 6 7
SKIP_RUNS=()
IFS=',' read -ra SKIP_ITEMS <<< "$SKIP_RUNS_RAW"
for item in ${SKIP_ITEMS[@]+"${SKIP_ITEMS[@]}"}; do
    item="${item//[[:space:]]/}"
    if [[ "$item" =~ ^([0-9]+)(-([0-9]+))?$ ]]; then
        for ((n=BASH_REMATCH[1]; n<=${BASH_REMATCH[3]:-BASH_REMATCH[1]}; n++)); do SKIP_RUNS+=("$n"); done
    else
        log_error "--skip takes run numbers and ranges, such as 2,5-7 (got: $SKIP_RUNS_RAW)"
        exit 1
    fi
done

# -----------------------------------------------------------------------------
# Define benchmark suites
# -----------------------------------------------------------------------------
# Each run is defined as:  add_run <suite> <label> <bench.sh args...>
#
# Suites (not cumulative, except `all`):
#   headline   = the figures to quote, default          (--suite headline)
#   rebaseline = the 4-config A/B matrix of 2026        (--suite rebaseline, all)
#   epsilon    = Leg V1 bounded-load epsilon 0.5 leg    (--suite epsilon, all)
#   fitted     = 13B with a KV-fitting prefix set         (--suite fitted, all)
#   placement  = fitted set, --miss-placement least_loaded (--suite placement; historical, default since 2.2.0)
#   kvevents   = fitted 20u + 50-prefix 20u vs least_loaded with --kv-events (--suite kvevents)
#   kvablate   = fitted 20u vs least_loaded, --kv-events with materialize off / depth 4096 / both, x1 (--suite kvablate)
#   kvreset    = 8B 20u vs round-robin with the between-arm KV reset working (--suite kvreset)
#   kvrepl     = kvevents rows 17/18 with --replication 2, replication by diversion (--suite kvrepl)
#   low        = exploratory runs outside any headline  (--suite low, all)
#
# Run numbers are assigned in definition order within the selected suite.
# Use --dry-run to verify numbering after changes.

add_run() {
    local suite="$1"
    local label="$2"
    shift 2
    local args="$*"

    # The older suites keep the workload and the baseline of their published results.
    if [[ "$suite" != headline ]]; then
        args+=" --question-tokens 0"
        [[ "$args" != *--seed* ]] && args+=" --seed 42"
        [[ "$args" == *--compare* && "$args" != *--baseline-mode* ]] && args+=" --baseline-mode random"
    fi

    case "$SUITE" in
        headline|rebaseline|epsilon|fitted|placement|baseline|saturation|kvevents|kvablate|kvreset|kvrepl|low) [[ "$suite" != "$SUITE" ]] && return ;;
        all)    ;;  # include everything
        *)      return ;;  # custom suite doesn't use add_run
    esac

    LABELS+=("$label")
    RUNS+=("$args")
}

define_runs() {
    RUNS=()
    LABELS=()

    # --- headline: what the audit of January 2027 asked for --------------------
    local headline_args=(--compare --warmup --duration 10m --prefix-skew 1 --max-tokens 200 --gpu-mem-util 0.90)
    local m8b=(--model meta-llama/Llama-3.1-8B-Instruct --rate 20)
    local m13b=(--model meta-llama/CodeLlama-13b-Instruct-hf --max-model-len 8192
                --num-prefixes 16 --prefix-max-tokens 4000 --rate 3)
    if [[ "$SUITE" == headline ]]; then
        add_run headline "8B 20 req/s vs least_loaded" "${headline_args[@]}" "${m8b[@]}" --baseline-mode least_loaded
        add_run headline "8B 20 req/s vs round robin without Ranvier" "${headline_args[@]}" "${m8b[@]}" --baseline-mode direct
        add_run headline "13B 3 req/s vs least_loaded, 16 prefixes" "${headline_args[@]}" "${m13b[@]}" --baseline-mode least_loaded
        add_run headline "13B 3 req/s vs round robin without Ranvier, 16 prefixes" "${headline_args[@]}" "${m13b[@]}" --baseline-mode direct
    fi

    # --- rebaseline: the 2026-07-13 headline matrix on the fixed tooling -----
    # Same four configs, same durations and user counts, so the new numbers are
    # comparable in design to the July campaign (not in value: those runs carried
    # the routing DB across arms and generated different prefixes per arm).
    add_run rebaseline "8B 20u/10m A/B" \
        --compare --model meta-llama/Llama-3.1-8B-Instruct \
        --warmup --duration 10m --users 20

    add_run rebaseline "13B 30u/30m A/B" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 30m --users 30 --max-model-len 8192

    add_run rebaseline "13B 20u/10m A/B" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192

    add_run rebaseline "13B 10u/10m A/B" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 10 --max-model-len 8192

    # --- epsilon: Leg V1 (prefix-routing-load-gating-proposal.md §5) ----------
    # Historical. Treatment = the prefix arm at epsilon 0.5; baseline = the
    # rebaseline suite's prefix arm at the 0.25 that shipped before 2.2.0.
    # The default is 1.0 since 2.2.0 (combo leg, 2026-10-05), so 0.5 is now
    # tighter than shipping, not looser.
    add_run epsilon "13B 30u/30m A/B, bounded-load epsilon 0.5" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 30m --users 30 --max-model-len 8192 \
        --bounded-load-epsilon 0.5

    add_run epsilon "13B 10u/10m A/B, bounded-load epsilon 0.5" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 10 --max-model-len 8192 \
        --bounded-load-epsilon 0.5

    # --- fitted: 13B inside its KV cache ----------------------------------------
    # 16 prefixes x 2000..4000 tokens (~48k) against ~11.6k KV tokens/backend: a
    # backend's share (~6k) plus 10 users' in-flight requests fits. Pairs with
    # rebaseline row 4 to separate the low-load regression from cache capacity.
    add_run fitted "13B 10u/10m A/B, fitted prefix set (16 x 2000..4000)" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 10 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    # Same set at 20 users: a backend's ~6k share plus ~7.5k in-flight slightly
    # exceeds 11.6k, so this is the gradient point between row 7 and the
    # rebaseline rows rather than a clean fit. Pairs with rebaseline row 3.
    add_run fitted "13B 20u/10m A/B, fitted prefix set (16 x 2000..4000, marginal)" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    # Same set at 30 users for 30 minutes. The rebaseline 30u/30m row times out
    # in both arms (eviction regime), so the high-load point of the matrix had
    # no valid measurement; on the fitted set the hot set fits and the row
    # reports real TTFT percentiles. Pairs with rebaseline row 2. Measured
    # 2026-10-06/07 on 2.2.0: -42.0% median P99, zero incompletes, +15% rps.
    add_run fitted "13B 30u/30m A/B, fitted prefix set (16 x 2000..4000)" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 30m --users 30 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    # --- placement: least-loaded cache-miss placement on the fitted set -----------
    # Historical (v1..v4, 2026-10-03..05): least_loaded is the default since
    # 2.2.0, so on a 2.2.0 image these rows are the fitted rows. Kept so the
    # leg can be re-run against an older image.
    # Leg A (2026-10-02) showed the 13B 20u regression is hash placement itself:
    # pure affinity, zero diverts, +8..12% P99 with one backend at 23% of requests
    # and one at 0.6%. --miss-placement least_loaded places each new prefix on the
    # backend holding the fewest learned-route tokens. Acceptance: 20u turns negative with
    # the prefix arm's Gini near round-robin's and P50 still ~-25%.
    add_run placement "13B 20u/10m A/B, fitted set, miss placement least_loaded" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000 \
        --miss-placement least_loaded

    add_run placement "13B 10u/10m A/B, fitted set, miss placement least_loaded" \
        --compare --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 10 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000 \
        --miss-placement least_loaded

    # --- baseline: prefix vs least-loaded (no affinity) ----------------------------
    # Every headline number is prefix vs the round-robin arm, the weakest baseline
    # there is. These rows run the same fitted 20u and 30u configs with the
    # baseline arm in least_loaded mode: lowest live in-flight count, no ART, no
    # learning, the same load signal the prefix mode's divert policy reads. The
    # prefix arm's margin over this arm is what affinity adds beyond load
    # balancing; least_loaded's margin over round-robin follows by subtraction
    # from the fitted suite on the same rows.
    add_run baseline "13B 20u/10m A/B vs least_loaded, fitted set" \
        --compare --baseline-mode least_loaded \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    add_run baseline "13B 30u/30m A/B vs least_loaded, fitted set" \
        --compare --baseline-mode least_loaded \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 30m --users 30 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    # --- saturation: tighter divert cap vs least_loaded at 30 users -----------------
    # The baseline suite showed prefix with no reliable P99 edge over least_loaded
    # at 30 users: the prefix arm's concentration (two backends at ~2,100-2,460
    # requests vs ~1,300) is the tail there, and the 2x cap (epsilon 1.0) permits
    # it. These rows tighten the cap on the same row against the same baseline.
    # The env var reaches both arms; the least_loaded arm has no divert path, so it
    # is a no-op there and the baseline is identical across rows 14 and 15.
    add_run saturation "13B 30u/30m A/B vs least_loaded, fitted set, epsilon 0.5" \
        --compare --baseline-mode least_loaded --bounded-load-epsilon 0.5 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 30m --users 30 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    add_run saturation "13B 30u/30m A/B vs least_loaded, fitted set, epsilon 0.25" \
        --compare --baseline-mode least_loaded --bounded-load-epsilon 0.25 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 30m --users 30 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    # The 50-prefix 20u row vs least_loaded: one carry-over repeat 2026-10-08 (P99 parity),
    # three clean repeats 2026-10-09 (+22.9/+24.9/+21.7 P99, P50 -9..-16%; see --help).
    add_run saturation "13B 20u/10m A/B vs least_loaded, 50-prefix set" \
        --compare --baseline-mode least_loaded \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192

    # --- kvevents: native KV-event subscriber, first hardware contact ------------
    # Every campaign so far ran with the subscriber off (router_native_* all 0 in
    # the saturation dumps), so residency was the /metrics scrape estimate and no
    # per-backend holder signal existed. --kv-events turns the block-exact stream
    # on for both arms. Row 17 is the control (fitted 20u, -14.6% P99 vs
    # least_loaded without the stream: must not regress); row 18 is the
    # eviction-regime acceptance row (+22.9/+24.9/+21.7% P99 vs least_loaded on
    # 2026-10-09). Read the first compare's kv_ops counter before trusting any of it.
    # Measured: row 17 -13.2/-10.1/-12.7 (kvmat 2026-10-13), row 18 +23.1/+14.7/+18.9
    # (2026-10-14), both with materialization off: the stream is neutral on both rows.
    # Those numbers are UNALIGNED (BACKLOG section 29): Ranvier hashed GPT-2 ids of the
    # untemplated text, vLLM CodeLlama ids of the llama2 template, so no event ever
    # matched a routing key. --chat-template llama2 aligns them; with --kv-events the
    # model's tokenizer.json comes from the HF cache. Read the compare's
    # routing_key_matches before anything else.
    add_run kvevents "13B 20u/10m A/B vs least_loaded, fitted set, native KV events" \
        --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --chat-template llama2 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    add_run kvevents "13B 20u/10m A/B vs least_loaded, 50-prefix set, native KV events" \
        --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --chat-template llama2 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192

    # --- kvablate: which half of the native stream broke affinity? ------------------
    # One repeat each (not in the --repeat 3 default list): these are diagnostic
    # arms to pick the configuration the kvevents suite reruns with, not headline
    # rows. See --help for the first-contact numbers behind them.
    add_run kvablate "13B 20u/10m A/B vs least_loaded, fitted set, kv-events, materialize off" \
        --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    add_run kvablate "13B 20u/10m A/B vs least_loaded, fitted set, kv-events, depth 4096" \
        --compare --baseline-mode least_loaded --kv-events --kv-events-depth 4096 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    add_run kvablate "13B 20u/10m A/B vs least_loaded, fitted set, kv-events, materialize off + depth 4096" \
        --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --kv-events-depth 4096 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    # --- kvreset: the 8B order effect with the between-arm KV reset working -------
    # Same args as rebaseline row 1. The reset was built for this row and has not
    # yet run on it with vLLM acknowledging (2026-10-08: 404; 2026-10-09: 13B only).
    add_run kvreset "8B 20u/10m A/B, KV reset verified" \
        --compare --model meta-llama/Llama-3.1-8B-Instruct \
        --warmup --duration 10m --users 20

    # --- low: exploratory, outside any headline --------------------------------
    # TP, max-model-len, and gpu-mem-util are auto-detected from GPU VRAM.
    # Explicit overrides: --tp 4 --max-model-len 4096 --gpu-mem-util 0.92 (for 40GB)
    add_run low "70B model test (16 users)" \
        --compare --model meta-llama/Llama-3.1-70B-Instruct \
        --warmup --duration 15m --users 16

    add_run low "8B high concurrency stress (64 users)" \
        --warmup --duration 15m --users 64 --spawn-rate 4 \
        --model meta-llama/Llama-3.1-8B-Instruct

    # --- kvrepl: replication by diversion (BACKLOG section 28 Step 8) ------------
    # The kvevents rows with --replication 2. Defined last so the existing rows keep
    # their --suite all numbers. Read the compare's "replication" row first:
    # designations > 0, then dispatches > 0, before any P99 (see --help).
    # Aligned as the kvevents rows are (--chat-template llama2; tokenizer from the HF cache).
    add_run kvrepl "13B 20u/10m A/B vs least_loaded, fitted set, kv-events, replication 2" \
        --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --replication 2 --chat-template llama2 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192 \
        --num-prefixes 16 --prefix-max-tokens 4000

    add_run kvrepl "13B 20u/10m A/B vs least_loaded, 50-prefix set, kv-events, replication 2" \
        --compare --baseline-mode least_loaded --kv-events --kv-events-materialize off --replication 2 --chat-template llama2 \
        --model meta-llama/CodeLlama-13b-Instruct-hf \
        --warmup --duration 10m --users 20 --max-model-len 8192

    # --- Custom file ----------------------------------------------------------
    if [[ "$SUITE" == "custom" ]]; then
        if [[ -z "$CUSTOM_FILE" ]]; then
            log_error "--suite custom requires --file <path>"
            exit 1
        fi
        if [[ ! -f "$CUSTOM_FILE" ]]; then
            log_error "Custom run file not found: $CUSTOM_FILE"
            exit 1
        fi
        local line_num=0
        while IFS= read -r line || [[ -n "$line" ]]; do
            line_num=$((line_num + 1))
            # Skip comments and blank lines
            line="$(printf '%s\n' "$line" | sed -E 's/(^|[[:space:]])#.*//; s/^[[:space:]]+//; s/[[:space:]]+$//')"
            [[ -z "$line" ]] && continue
            if ! printf '%s\n' "$line" | xargs -n1 true 2>/dev/null; then
                log_error "$CUSTOM_FILE line $line_num: unbalanced quotes"
                exit 1
            fi
            LABELS+=("custom run #${line_num}")
            RUNS+=("$line")
        done < "$CUSTOM_FILE"
    fi
}

define_runs

# --repeat N: expand each defined config into N consecutive runs. We expand the
# flat RUNS/LABELS arrays (rather than adding an inner loop) so all existing
# machinery — adaptive ETA, --skip/--resume numbering, the SIGINT summary — works
# unchanged. GROUP_OF[i] records which original config an expanded run belongs to,
# so the post-suite aggregation can gather each config's repeats. See BACKLOG §25.
# A single run is not a result (review F3): the headline suites default to
# three repeats so the aggregate can issue a CONSISTENT / MIXED verdict.
if [[ "$REPEAT_SET" = false && ( "$SUITE" == "headline" || "$SUITE" == "rebaseline" || "$SUITE" == "epsilon" || "$SUITE" == "fitted" || "$SUITE" == "placement" || "$SUITE" == "baseline" || "$SUITE" == "saturation" || "$SUITE" == "kvevents" || "$SUITE" == "kvreset" || "$SUITE" == "kvrepl" || "$SUITE" == "all" ) ]]; then
    REPEAT=3
    log_info "Suite '$SUITE' defaults to --repeat 3 (pass --repeat 1 for a smoke run)"
fi
if ! [[ "$REPEAT" =~ ^[0-9]+$ ]] || [[ "$REPEAT" -lt 1 ]]; then
    log_error "--repeat must be a positive integer (got: $REPEAT)"
    exit 1
fi

GROUP_OF=()        # group index (0-based, over original configs) per expanded run
GROUP_LABELS=()    # one label per group
if [[ "$REPEAT" -gt 1 ]]; then
    BASE_RUNS=("${RUNS[@]}")
    BASE_LABELS=("${LABELS[@]}")
    RUNS=()
    LABELS=()
    for ((g=0; g<${#BASE_RUNS[@]}; g++)); do
        GROUP_LABELS+=("${BASE_LABELS[$g]}")
        for ((r=1; r<=REPEAT; r++)); do
            run_args="${BASE_RUNS[$g]}"
            # A/B fairness: alternate the arm order across repeats so thermal drift
            # and vLLM cache carry-over cancel out instead of always favoring one
            # side (review F4). Only for --compare configs that don't already pin
            # --order; odd repeats rr-first, even repeats prefix-first.
            if [[ "$run_args" == *"--compare"* && "$run_args" != *"--order"* ]]; then
                if (( r % 2 == 1 )); then
                    run_args+=" --order rr-first"
                else
                    run_args+=" --order prefix-first"
                fi
            fi
            # Three repeats of one workload measure the noise of the run. Three workloads
            # also measure how much the result depends on the prefixes drawn.
            [[ "$run_args" != *"--seed"* ]] && run_args+=" --seed $((41 + r))"
            RUNS+=("$run_args")
            LABELS+=("${BASE_LABELS[$g]} [rep ${r}/${REPEAT}]")
            GROUP_OF+=("$g")
        done
    done
else
    for ((g=0; g<${#RUNS[@]}; g++)); do
        GROUP_LABELS+=("${LABELS[$g]}")
        GROUP_OF+=("$g")
    done
fi

TOTAL_RUNS=${#RUNS[@]}

if [[ $TOTAL_RUNS -eq 0 ]]; then
    log_error "No runs defined for suite '$SUITE'"
    exit 1
fi

# -----------------------------------------------------------------------------
# Validate
# -----------------------------------------------------------------------------

if [[ ! -x "$BENCH_SH" ]]; then
    log_error "bench.sh not found or not executable at: $BENCH_SH"
    exit 1
fi

if [[ $RESUME_FROM -gt $TOTAL_RUNS ]]; then
    log_error "--resume $RESUME_FROM exceeds total runs ($TOTAL_RUNS)"
    exit 1
fi

# -----------------------------------------------------------------------------
# Dry run
# -----------------------------------------------------------------------------

if [[ "$DRY_RUN" == true ]]; then
    log_header "Dry Run - Suite: $SUITE ($TOTAL_RUNS runs)"
    echo ""
    TOTAL_EST=0
    DRY_ACTIVE=0
    for ((i=0; i<TOTAL_RUNS; i++)); do
        local_num=$((i + 1))
        skip=""
        if should_skip "$local_num"; then
            skip=" ${YELLOW}(skip)${NC}"
        fi
        EST_SECS=$(estimate_run_seconds "${RUNS[$i]}")
        echo -e "  ${BOLD}[$local_num/$TOTAL_RUNS]${NC} ${LABELS[$i]}  ${BLUE}~$(fmt_duration $EST_SECS)${NC}${skip}"
        echo -e "           ${CYAN}./scripts/bench.sh ${RUNS[$i]}${NC}"
        echo ""
        if ! should_skip "$local_num"; then
            TOTAL_EST=$((TOTAL_EST + EST_SECS + PAUSE_BETWEEN_RUNS))
            DRY_ACTIVE=$((DRY_ACTIVE + 1))
        fi
    done
    # Remove trailing pause (none after last run)
    ACTIVE_RUNS=$DRY_ACTIVE
    if [[ $ACTIVE_RUNS -gt 0 ]]; then
        TOTAL_EST=$((TOTAL_EST - PAUSE_BETWEEN_RUNS))
    fi
    echo -e "  ${BOLD}Estimated total time: $(fmt_duration $TOTAL_EST)${NC}"
    echo ""
    log_info "Pause between runs: ${PAUSE_BETWEEN_RUNS}s"
    if [[ "$STOP_ON_FAILURE" == true ]]; then
        log_info "Will stop on first failure"
    else
        log_info "Will continue past failures"
    fi
    exit 0
fi

# -----------------------------------------------------------------------------
# Pre-flight
# -----------------------------------------------------------------------------

log_header "Ranvier Benchmark Runner"
log_info "Suite: $SUITE ($TOTAL_RUNS runs)"
log_info "Output: $RUNNER_OUTPUT_DIR"
if [[ $RESUME_FROM -gt 0 ]]; then
    log_info "Resuming from run #$RESUME_FROM"
fi
if [[ -n "$SKIP_RUNS_RAW" ]]; then
    log_info "Skipping runs: $SKIP_RUNS_RAW"
fi
echo ""

# Check HF_TOKEN
if [[ -z "${HF_TOKEN:-}" ]]; then
    log_error "HF_TOKEN not set. Export it before running:"
    log_info "  export HF_TOKEN=hf_your_token_here"
    exit 1
fi

# Create output directory and runner log
mkdir -p "$RUNNER_OUTPUT_DIR"
RUNNER_LOG="${RUNNER_OUTPUT_DIR}/runner_$(date +%Y%m%d_%H%M%S).log"
RUNNER_SUMMARY="${RUNNER_OUTPUT_DIR}/runner_summary_$(date +%Y%m%d_%H%M%S).md"

# Log to file and terminal
# tee must outlive a Ctrl+C, or the summary writes into a closed pipe
exec > >(trap '' INT TERM HUP; exec tee -a "$RUNNER_LOG") 2>&1

# Compute total estimated time
TOTAL_EST=0
PRE_ACTIVE=0
for ((idx=0; idx<TOTAL_RUNS; idx++)); do
    run_n=$((idx + 1))
    if should_skip "$run_n"; then
        continue
    fi
    est=$(estimate_run_seconds "${RUNS[$idx]}")
    TOTAL_EST=$((TOTAL_EST + est + PAUSE_BETWEEN_RUNS))
    PRE_ACTIVE=$((PRE_ACTIVE + 1))
done
# Remove trailing pause (none after last active run)
if [[ $PRE_ACTIVE -gt 0 ]]; then
    TOTAL_EST=$((TOTAL_EST - PAUSE_BETWEEN_RUNS))
fi

echo "============================================="
echo "Benchmark Runner Log"
echo "Started: $(date)"
echo "Host: $(hostname)"
echo "Command: $ORIGINAL_CMD"
echo "Suite: $SUITE ($TOTAL_RUNS runs)"
echo "Estimated total time: $(fmt_duration $TOTAL_EST)"
echo "============================================="
echo ""

# -----------------------------------------------------------------------------
# Server image: build once from this checkout when asked. Every bench.sh run
# then reuses it (and passes bench.sh's freshness check).
# -----------------------------------------------------------------------------
# Flags forwarded verbatim to every bench.sh invocation.
EXTRA_BENCH_ARGS=()
[[ -n "$IMAGE" ]] && EXTRA_BENCH_ARGS+=(--image "$IMAGE")
[[ -n "$MAX_BAD_RATE" ]] && EXTRA_BENCH_ARGS+=(--max-bad-rate "$MAX_BAD_RATE")
if [[ "$ALLOW_STALE_IMAGE" = true ]]; then
    EXTRA_BENCH_ARGS+=(--allow-stale-image)
    log_warn "--allow-stale-image: every run benchmarks the existing ranvier:latest even though this checkout has newer src/ commits; each manifest records the override"
fi

if [[ "$BUILD_IMAGE" = true ]]; then
    log_info "Building ranvier:latest from commit $(git rev-parse --short HEAD 2>/dev/null || echo unknown) (--build-image)..."
    BUILD_START_TS=$(date +%s)
    if docker build -t ranvier:latest -f "${SCRIPT_DIR}/../Dockerfile.production" "${SCRIPT_DIR}/.." > "${RUNNER_OUTPUT_DIR}/image_build.log" 2>&1; then
        log_ok "ranvier:latest built in $(fmt_duration $(( $(date +%s) - BUILD_START_TS ))) (log: ${RUNNER_OUTPUT_DIR}/image_build.log)"
    else
        log_error "Image build failed — tail of ${RUNNER_OUTPUT_DIR}/image_build.log:"
        tail -20 "${RUNNER_OUTPUT_DIR}/image_build.log"
        exit 1
    fi
fi

# -----------------------------------------------------------------------------
# Execute runs
# -----------------------------------------------------------------------------

RESULTS=()       # "pass", "earlier" (passed in an earlier session), "fail" or "skipped" per run
DURATIONS=()     # elapsed seconds per run
REPORT_DIRS=()   # output directory per run (may have multiple for --compare)
RUN_METRICS=()   # short metric summary per run
RUNNER_START_TS=$(date +%s)
PASSED=0
FAILED=0
SKIPPED=0
INTERRUPTED=false

# Adaptive ETA: track cumulative actual vs estimated seconds
ACTUAL_SUM=0
ESTIMATED_SUM=0

# Ctrl+C reaches bench.sh too, which cleans up and exits. The loop below then ends, and
# the summary covers whatever completed.
handle_signal() {
    echo ""
    log_warn "Interrupted: writing the summary for the completed runs..."
    INTERRUPTED=true
}
trap handle_signal INT TERM HUP

# One line per finished run: <number> <result> <report dirs> <arguments>. A later
# --resume or --skip takes the results of the runs it leaves out from here.
STATE_FILE="${RUNNER_OUTPUT_DIR}/runner_state.tsv"
earlier_dirs() {  # report dirs of run $1 with arguments $2, if its last recorded result is a pass
    [[ -f "$STATE_FILE" ]] || return 0
    awk -F'\t' -v num="$1" -v args="$2" \
        '$1 == num && $4 == args { dirs = ($2 == "pass") ? $3 : "" } END { print dirs }' "$STATE_FILE"
}

# Runs bench.sh for run $i. Sets EXIT_CODE, and NEW_DIRS to the report directories it made.
execute_run() {
    local before after
    split_args "${RUNS[$i]}"
    before=$(ls -d "${RUNNER_OUTPUT_DIR}"/*/ 2>/dev/null | sort) || true
    EXIT_CODE=0
    bash "$BENCH_SH" "${ARGS[@]}" --output-dir "$RUNNER_OUTPUT_DIR" ${EXTRA_BENCH_ARGS[@]+"${EXTRA_BENCH_ARGS[@]}"} || EXIT_CODE=$?
    after=$(ls -d "${RUNNER_OUTPUT_DIR}"/*/ 2>/dev/null | sort) || true
    NEW_DIRS=$(comm -13 <(echo "$before") <(echo "$after") 2>/dev/null || echo "")
    # bench.sh was stopped by a signal, whether or not this script saw it
    case "$EXIT_CODE" in 129|130|143) INTERRUPTED=true ;; esac
}

for ((i=0; i<TOTAL_RUNS; i++)); do
    [[ "$INTERRUPTED" == true ]] && break
    RUN_NUM=$((i + 1))

    # Handle --resume / --skip
    if should_skip "$RUN_NUM"; then
        KNOWN_DIRS=$(earlier_dirs "$RUN_NUM" "${RUNS[$i]}")
        if [[ -n "$KNOWN_DIRS" ]]; then
            RESULTS+=("earlier")
            REPORT_DIRS+=("$KNOWN_DIRS")
        else
            RESULTS+=("skipped")
            REPORT_DIRS+=("-")
        fi
        DURATIONS+=(0)
        RUN_METRICS+=("")
        SKIPPED=$((SKIPPED + 1))
        continue
    fi

    echo ""

    # Progress and ETA
    NOW_TS=$(date +%s)
    SUITE_ELAPSED=$((NOW_TS - RUNNER_START_TS))
    RUN_EST=$(estimate_run_seconds "${RUNS[$i]}")

    # Apply adaptive scaling if we have prior data
    if [[ $ESTIMATED_SUM -gt 0 ]]; then
        # Scale factor: how much longer runs actually take vs estimates
        # Use integer math: (actual * 100) / estimated, then apply
        SCALE_100=$((ACTUAL_SUM * 100 / ESTIMATED_SUM))
        RUN_EST=$((RUN_EST * SCALE_100 / 100))
    fi

    # Calculate remaining estimate: this run + future runs + pauses
    REMAINING_EST=$RUN_EST
    for ((k=i+1; k<TOTAL_RUNS; k++)); do
        should_skip "$((k + 1))" && continue
        FUTURE_EST=$(estimate_run_seconds "${RUNS[$k]}")
        if [[ $ESTIMATED_SUM -gt 0 ]]; then
            FUTURE_EST=$((FUTURE_EST * SCALE_100 / 100))
        fi
        REMAINING_EST=$((REMAINING_EST + FUTURE_EST + PAUSE_BETWEEN_RUNS))
    done
    ETA_TS=$((NOW_TS + REMAINING_EST))
    ETA_TIME=$(date -d "@$ETA_TS" +%H:%M 2>/dev/null || date -r "$ETA_TS" +%H:%M 2>/dev/null || echo "")

    log_header "Run $RUN_NUM of $TOTAL_RUNS: ${LABELS[$i]}"
    echo -e "  ${CYAN}./scripts/bench.sh ${RUNS[$i]}${NC}"
    echo ""
    log_info "Elapsed: $(fmt_duration $SUITE_ELAPSED) | This run: ~$(fmt_duration $RUN_EST) | Remaining: ~$(fmt_duration $REMAINING_EST)${ETA_TIME:+ | ETA: $ETA_TIME}"

    RUN_START_TS=$(date +%s)
    execute_run
    RUN_END_TS=$(date +%s)
    RUN_ELAPSED=$((RUN_END_TS - RUN_START_TS))

    # A run that dies within STARTUP_RETRY_SECS never measured anything (vLLM
    # or Ranvier failed to come up), so one immediate retry costs nothing in
    # comparability. A run that fails later is a real failure and stays one.
    if [[ $EXIT_CODE -ne 0 && "$INTERRUPTED" != true && $STARTUP_RETRY_SECS -gt 0 && $RUN_ELAPSED -lt $STARTUP_RETRY_SECS ]]; then
        log_warn "Run $RUN_NUM failed after ${RUN_ELAPSED}s (< ${STARTUP_RETRY_SECS}s: start-up failure, nothing measured); retrying once in ${PAUSE_BETWEEN_RUNS}s"
        sleep "$PAUSE_BETWEEN_RUNS" || true
        if [[ "$INTERRUPTED" != true ]]; then
            RETRY_START_TS=$(date +%s)
            execute_run
            RUN_END_TS=$(date +%s)
            RUN_ELAPSED=$((RUN_END_TS - RETRY_START_TS))
            if [[ $EXIT_CODE -eq 0 ]]; then
                log_ok "Run $RUN_NUM retry succeeded"
                LABELS[$i]="${LABELS[$i]} (retried after start-up failure)"
            else
                log_error "Run $RUN_NUM retry failed too (exit code $EXIT_CODE after ${RUN_ELAPSED}s)"
            fi
        fi
    fi
    DURATIONS+=($RUN_ELAPSED)

    # Update adaptive ETA data
    RAW_EST=$(estimate_run_seconds "${RUNS[$i]}")
    ACTUAL_SUM=$((ACTUAL_SUM + RUN_ELAPSED))
    ESTIMATED_SUM=$((ESTIMATED_SUM + RAW_EST))

    if [[ -n "$NEW_DIRS" ]]; then
        REPORT_DIRS+=("$(echo "$NEW_DIRS" | tr '\n' ',' | sed 's/,$//')")
    else
        REPORT_DIRS+=("-")
    fi

    printf '%s\t%s\t%s\t%s\n' "$RUN_NUM" "$([[ $EXIT_CODE -eq 0 ]] && echo pass || echo fail)" \
        "${REPORT_DIRS[$i]}" "${RUNS[$i]}" >> "$STATE_FILE"

    if [[ $EXIT_CODE -eq 0 ]]; then
        log_ok "Run $RUN_NUM completed in $(fmt_duration $RUN_ELAPSED)"
        RESULTS+=("pass")
        PASSED=$((PASSED + 1))

        # Extract and display key metrics from new benchmark.log(s)
        METRIC_SUMMARY=""
        if [[ -n "$NEW_DIRS" ]]; then
            echo ""
            while IFS= read -r dir; do
                [[ -z "$dir" ]] && continue
                [[ -f "${dir}benchmark.log" ]] || continue
                mode_label=$(basename "$dir" | sed -E 's/^[0-9]+_[0-9]+_[0-9]+gpu_//')
                figures=$(extract_metrics "${dir}benchmark.log")
                [[ -z "$figures" ]] && continue
                echo -e "    ${BOLD}${mode_label}:${NC} ${figures}"
                METRIC_SUMMARY+="${METRIC_SUMMARY:+; }${mode_label}: ${figures}"
            done <<< "$NEW_DIRS"
        fi
        RUN_METRICS+=("$METRIC_SUMMARY")
    else
        log_error "Run $RUN_NUM failed (exit code $EXIT_CODE) after $(fmt_duration $RUN_ELAPSED)"
        RESULTS+=("fail")
        RUN_METRICS+=("")
        FAILED=$((FAILED + 1))

        if [[ "$STOP_ON_FAILURE" == true ]]; then
            log_error "Stopping suite due to --stop-on-failure"
            # Mark remaining as skipped
            for ((j=i+1; j<TOTAL_RUNS; j++)); do
                RESULTS+=("skipped")
                DURATIONS+=(0)
                REPORT_DIRS+=("-")
                RUN_METRICS+=("")
                SKIPPED=$((SKIPPED + 1))
            done
            break
        fi
    fi

    # Pause between runs (unless this is the last one or next will be skipped)
    if [[ $((i + 1)) -lt $TOTAL_RUNS && "$INTERRUPTED" != true ]]; then
        # Find the next run that won't be skipped
        NEXT_ACTIVE=""
        for ((na=i+1; na<TOTAL_RUNS; na++)); do
            if ! should_skip $((na + 1)); then
                NEXT_ACTIVE=$((na + 1))
                break
            fi
        done
        if [[ -n "$NEXT_ACTIVE" ]]; then
            log_info "Pausing ${PAUSE_BETWEEN_RUNS}s before next run (GPU cooldown)..."
            sleep "$PAUSE_BETWEEN_RUNS" || true
        fi
    fi
done

# Restore the default signal behaviour for the summary
trap - INT TERM HUP

# Runs that an interruption kept from starting
while [[ ${#RESULTS[@]} -lt $TOTAL_RUNS ]]; do
    RESULTS+=("skipped"); DURATIONS+=(0); REPORT_DIRS+=("-"); RUN_METRICS+=("")
    SKIPPED=$((SKIPPED + 1))
done

RUNNER_END_TS=$(date +%s)
RUNNER_ELAPSED=$((RUNNER_END_TS - RUNNER_START_TS))

# -----------------------------------------------------------------------------
# Summary
# -----------------------------------------------------------------------------

echo ""
log_header "Benchmark Runner Summary"
echo ""
echo "Suite:     $SUITE"
echo "Total:     $TOTAL_RUNS runs"
echo "Passed:    $PASSED"
echo "Failed:    $FAILED"
echo "Skipped:   $SKIPPED"
echo "Duration:  $(fmt_duration $RUNNER_ELAPSED)"
echo ""

# Print per-run table
printf "  %-4s  %-8s  %-10s  %-40s  %s\n" "#" "Status" "Duration" "Label" "Key Metrics"
printf "  %-4s  %-8s  %-10s  %-40s  %s\n" "---" "------" "--------" "-----" "-----------"
for ((i=0; i<TOTAL_RUNS; i++)); do
    RUN_NUM=$((i + 1))
    STATUS="${RESULTS[$i]}"
    DUR="${DURATIONS[$i]}"
    LABEL="${LABELS[$i]}"
    METRICS="${RUN_METRICS[$i]:-}"

    case "$STATUS" in
        pass)    STATUS_FMT="${GREEN}pass${NC}" ;;
        fail)    STATUS_FMT="${RED}FAIL${NC}" ;;
        skipped) STATUS_FMT="${YELLOW}skip${NC}" ;;
        earlier) STATUS_FMT="${GREEN}done${NC}" ;;  # in an earlier session
    esac

    if [[ "$DUR" -eq 0 ]]; then
        DUR_FMT="-"
    else
        DUR_FMT="$(fmt_duration $DUR)"
    fi

    printf "  %-4s  " "$RUN_NUM"
    echo -ne "$STATUS_FMT"
    printf "      %-10s  %-40s  %s\n" "$DUR_FMT" "$LABEL" "$METRICS"
done

echo ""
log_info "Runner log: $RUNNER_LOG"

# -----------------------------------------------------------------------------
# Generate markdown summary
# -----------------------------------------------------------------------------

{
    echo "# Benchmark Runner Summary"
    echo ""
    echo "- **Date:** $(date)"
    echo "- **Host:** $(hostname)"
    echo "- **Command:** \`$ORIGINAL_CMD\`"
    echo "- **Suite:** $SUITE ($TOTAL_RUNS runs)"
    echo "- **Total duration:** $(fmt_duration $RUNNER_ELAPSED)"
    echo "- **Results:** $PASSED passed, $FAILED failed, $SKIPPED skipped"
    echo ""
    echo "## Runs"
    echo ""
    echo "| # | Status | Duration | Label | Key Metrics | Report Dir |"
    echo "|---|--------|----------|-------|-------------|------------|"
    for ((i=0; i<TOTAL_RUNS; i++)); do
        RUN_NUM=$((i + 1))
        STATUS="${RESULTS[$i]}"
        DUR="${DURATIONS[$i]}"
        LABEL="${LABELS[$i]}"
        RDIR="${REPORT_DIRS[$i]}"
        METRICS="${RUN_METRICS[$i]:-}"

        if [[ "$DUR" -eq 0 ]]; then
            DUR_FMT="-"
        else
            DUR_FMT="$(fmt_duration $DUR)"
        fi

        echo "| $RUN_NUM | $STATUS | $DUR_FMT | $LABEL | ${METRICS:-—} | ${RDIR:-—} |"
    done
    echo ""
    echo "## Commands"
    echo ""
    for ((i=0; i<TOTAL_RUNS; i++)); do
        RUN_NUM=$((i + 1))
        echo "**Run $RUN_NUM — ${LABELS[$i]}:**"
        echo '```bash'
        echo "./scripts/bench.sh ${RUNS[$i]}"
        echo '```'
        echo ""
    done
    echo "---"
    echo "*Generated by bench-runner.sh*"
} > "$RUNNER_SUMMARY"

log_ok "Summary report: $RUNNER_SUMMARY"

# -----------------------------------------------------------------------------
# Repeat aggregation (median/IQR + refuse-to-conclude verdict) — only --repeat > 1
# -----------------------------------------------------------------------------
# For each original config, gather the report dirs of its passing repeats, split
# them into the baseline and prefix (treatment) arms by dir name,
# and hand them to results_parser.py aggregate. A/B configs (--compare) produce a
# paired verdict; single-arm configs get median/IQR. This is what turns N runs
# into one defensible number instead of a hand-picked best run (BACKLOG §25).
if [[ "$REPEAT" -gt 1 ]]; then
    PARSER="${SCRIPT_DIR}/../tests/integration/results_parser.py"
    AGG_DIR="${RUNNER_OUTPUT_DIR}/aggregates"
    mkdir -p "$AGG_DIR"
    echo ""
    log_header "Repeat Aggregation (${REPEAT}× per config)"

    NUM_GROUPS=${#GROUP_LABELS[@]}
    for ((g=0; g<NUM_GROUPS; g++)); do
        PREFIX_DIRS=()
        RR_DIRS=()
        SINGLE_DIRS=()
        for ((i=0; i<TOTAL_RUNS; i++)); do
            [[ "${GROUP_OF[$i]}" == "$g" ]] || continue
            [[ "${RESULTS[$i]}" == "pass" || "${RESULTS[$i]}" == "earlier" ]] || continue
            rdir_csv="${REPORT_DIRS[$i]}"
            [[ -z "$rdir_csv" || "$rdir_csv" == "-" ]] && continue
            IFS=',' read -ra _dirs <<< "$rdir_csv" || true
            for d in "${_dirs[@]}"; do
                base="$(basename "$d")"
                # Per-arm warm-up dirs (warmup_prefix_*, warmup_round_robin_*) also match the
                # arm patterns below but hold warmup.log, not benchmark.log; passing one to the
                # aggregator makes it exit before writing anything. They are not results.
                [[ "$base" == warmup_* || -f "$d/FAILED" ]] && continue
                if echo "$base" | grep -qE 'round_robin|random|least_loaded|_hash|_direct'; then
                    RR_DIRS+=("$d")
                elif echo "$base" | grep -qE 'prefix'; then
                    PREFIX_DIRS+=("$d")
                else
                    SINGLE_DIRS+=("$d")
                fi
            done
        done

        glabel="${GROUP_LABELS[$g]}"
        safe="$(echo "$glabel" | tr -c 'A-Za-z0-9._-' '_')"
        out_json="${AGG_DIR}/agg_$(printf '%02d' "$g")_${safe}.json"

        if [[ ${#PREFIX_DIRS[@]} -ge 2 && ${#RR_DIRS[@]} -ge 2 ]]; then
            log_info "A/B aggregate: $glabel (${#PREFIX_DIRS[@]} prefix vs ${#RR_DIRS[@]} baseline)"
            python3 "$PARSER" aggregate "${PREFIX_DIRS[@]}" --baseline "${RR_DIRS[@]}" \
                ${MAX_BAD_RATE:+--max-bad-rate "$MAX_BAD_RATE"} \
                --json "$out_json" || log_warn "aggregate failed for: $glabel"
        elif [[ ${#RR_DIRS[@]} -eq 0 && ${#PREFIX_DIRS[@]} -ge 2 ]]; then
            log_info "Single-arm aggregate: $glabel (${#PREFIX_DIRS[@]} prefix runs)"
            python3 "$PARSER" aggregate "${PREFIX_DIRS[@]}" \
                --json "$out_json" || log_warn "aggregate failed for: $glabel"
        elif [[ ${#SINGLE_DIRS[@]} -ge 2 ]]; then
            log_info "Single-arm aggregate: $glabel (${#SINGLE_DIRS[@]} runs)"
            python3 "$PARSER" aggregate "${SINGLE_DIRS[@]}" \
                --json "$out_json" || log_warn "aggregate failed for: $glabel"
        else
            log_warn "No aggregation for '$glabel': need >=2 passing repeats per arm (prefix=${#PREFIX_DIRS[@]}, baseline=${#RR_DIRS[@]}, single=${#SINGLE_DIRS[@]})"
        fi
    done
    log_info "Aggregate JSON under: $AGG_DIR"
fi

# Final status
echo ""
if [[ $FAILED -eq 0 && $SKIPPED -eq 0 ]]; then
    log_ok "All $TOTAL_RUNS benchmarks completed successfully"
elif [[ $FAILED -eq 0 ]]; then
    log_ok "All executed benchmarks passed ($SKIPPED skipped)"
else
    log_warn "$FAILED of $TOTAL_RUNS benchmarks failed"
fi

if [[ $PASSED -ge 1 ]]; then
    echo ""
    log_info "Per-run comparisons: ${RUNNER_OUTPUT_DIR}/compare_*.txt"
fi

[[ "$INTERRUPTED" == true ]] && exit 130
exit $FAILED
