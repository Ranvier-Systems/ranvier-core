# Prefix-Affinity Routing

Prefix-affinity routing ensures that requests sharing the same token prefix are routed to the same backend, enabling vLLM's KV cache reuse across requests.

## Prerequisites

Prefix-affinity routing requires that backends have **prefix caching enabled**. Ranvier determines *which* backend should receive a request based on token prefix matching, but the backend itself must cache KV state for previously-seen prefixes. Without backend-side caching, routing to the "right" backend provides no benefit — there is no cached state to reuse.

| Backend | How to Enable |
|---------|---------------|
| **vLLM** | `--enable-prefix-caching` (Automatic Prefix Caching / APC) |
| **SGLang** | RadixAttention is enabled by default |
| **TensorRT-LLM** | KV cache reuse is enabled by default |

## Backend Type Applicability

Ranvier's `BackendType` enum (`src/types.hpp`) tags each registered backend. The type drives three independent gates: whether routes are learned into the ART, whether the vLLM-shaped `/metrics` endpoint is scraped, and whether `prompt_token_ids` is forwarded in the request body. The headline benefits in this document apply to types that pass the first gate; the rest stay live in the fleet for traffic-management value (rate limiting, circuit breaking, fair scheduling, auth header injection) but do **not** earn the cache-hit numbers below.

| `BackendType` | ART learning | vLLM `/metrics` scrape | `prompt_token_ids` forwarded | Notes |
|---|---|---|---|---|
| `vllm` | ✓ | ✓ | ✓ | The canonical path. Everything in this document applies. |
| `sglang` | ✓ | ✗ | ✓ | RadixAttention is the backend-side cache. Metrics scrape skipped — SGLang's `/metrics` schema differs from vLLM's. |
| `trt_llm` | ✓ | ✗ | ✓ | KV cache reuse is the backend-side cache. |
| `ollama` | ✓ | ✗ | ✗ | Has a KV cache; prefix affinity helps. No Prometheus endpoint. Does not accept `prompt_token_ids` — strip it at registration time. |
| `lm_studio` | ✓ | ✗ | ✗ | Same shape as Ollama. |
| `cerebras` | ✗ | ✗ | ✗ | Cerebras has a KV cache like every autoregressive transformer; on the WSE it lives in on-wafer SRAM (~44 GB, ~21 PB/s) rather than GPU HBM. The reason ART learning is off isn't the absence of a cache — it's that requests go to a single managed-API URL (`api.cerebras.ai`) whose internal scheduler chooses which physical instance handles each request. Ranvier can't pin a prefix to a specific wafer, so an ART entry pointing at this backend means "send prefix P to the same opaque load balancer we already send everything to" — i.e. it earns nothing. Cache reuse, where possible, is handled inside Cerebras's own scheduler. Auto-downgraded to `supports_token_ids=false` at registration. |
| `openai_compatible` | ✓ | ✗ | ✗ | Catch-all for self-hosted shims (e.g. SGLang behind an OpenAI-compatible API) where Ranvier IS the entity choosing which instance to hit. ART learning stays on for that reason; opt out per-deployment if your shim is an opaque managed API rather than a self-hosted instance. Auto-downgraded to `supports_token_ids=false`. |

The truth table above is enforced in three places:

- `RouterService::should_cache_routes_for()` (`src/router_service.cpp`) gates the ART-learn sites.
- `HealthService::scrape_one_backend()` (`src/health_service.cpp`) gates the `/metrics` scrape.
- `RouterService::register_backend_global()` (`src/router_service.cpp`) auto-downgrades `supports_token_ids` for `cerebras` and `openai_compatible`.

For non-vLLM backends, `get_backend_load_score()` always returns `0.0` (no scrape signal). Under `load_aware_routing: true` this makes them look idle and attract more traffic — usually acceptable for managed-API backends where the provider absorbs the implied skew, worth knowing for self-hosted backends that don't expose vLLM-shaped metrics. Ranvier emits a one-line `info` log at registration time for each non-VLLM backend under load-aware routing so this is visible to operators. See [Hybrid Fleets](../guides/hybrid-fleets.md) for the operator-facing walkthrough.

## Overview

When multiple requests share a common prefix (e.g., the same system prompt), routing them to the same backend allows that backend's KV cache to serve subsequent requests faster. Without prefix-affinity, requests are distributed randomly, resulting in ~50% cache hit rate with 2 backends.

**Benchmark Results:**

| Metric | Random Routing | Prefix-Affinity |
|--------|----------------|-----------------|
| Cache Hit Rate | ~49% | **81%** |
| Routing Overhead | - | 0.15ms |

These numbers measure what Ranvier's ART layer accomplishes when it can actually steer requests — i.e. when backends are individually addressable. Managed-API backends in a hybrid fleet (the `cerebras` row above) don't contribute to either the cache-hit or the TTFT-improvement headline: not because the backend has no cache, but because Ranvier can't influence which physical instance handles each request, so cache locality is the provider's concern, not ours.

## How It Works

Ranvier uses a hybrid approach combining the Adaptive Radix Tree (ART) with consistent hashing:

```
Request arrives with tokens
        │
        ▼
┌─────────────────────────────────────────┐
│  1. ART Lookup (Longest Prefix Match)   │
│     O(k) lookup for known prefixes      │
└─────────────────────────────────────────┘
        │
   Found in ART?
   ├─ YES → preferred = learned backend (cache hit)
   │
   └─ NO ──┐
           ▼
┌─────────────────────────────────────────┐
│  2. Hash Fallback (Deterministic)       │
│     FNV-1a over block-aligned tokens →  │
│     configured hash strategy (default:  │
│     bounded-load + jump consistent hash)│
└─────────────────────────────────────────┘
        │
        ▼
┌─────────────────────────────────────────┐
│  3. Unified Weighted Scoring            │
│     One ranked pass over the live       │
│     candidates (route_scorer.hpp):      │
│                                         │
│     PLACEMENT score (stable terms):     │
│       prefix affinity + hardware price  │
│       → original_selected (learned)     │
│                                         │
│     DISPATCH score (adds transients):   │
│       − load hinge over the strategy    │
│         allowance                       │
│       − cost-budget hinge               │
│       → final backend (this request)    │
│                                         │
│     Neutral default weights reproduce   │
│     the strategy/threshold rules        │
│     exactly (routing.scoring.* tunes).  │
└─────────────────────────────────────────┘
        │
        ▼
┌─────────────────────────────────────────┐
│  4. Learn Prefix (After Success)        │
│     Store the PLACEMENT winner (not the │
│     load/cost-budget dispatch target)   │
│     so cache affinity survives          │
│     transient load spikes. A hardware-  │
│     price divert moves placement, so it │
│     IS learned. Future requests get an  │
│     ART hit on the learned backend.     │
└─────────────────────────────────────────┘
```

### Why Hybrid?

Each component serves a specific purpose:

| Component | Purpose |
|-----------|---------|
| **ART (Radix Tree)** | O(k) longest prefix matching - finds known prefixes efficiently, even partial matches |
| **Consistent Hashing** | Deterministic fallback for new prefixes - no "cold start" problem |
| **Prefix Learning** | Store only first N tokens, so requests with same system prompt share one route |

The ART enables **partial prefix matching**: if request B shares a prefix with previously-seen request A, it routes to the same backend even if B is longer. Simple hashing alone cannot do this.

## Hardware-Cost-Aware Cache-Miss Placement

Clusters often mix GPU types with very different hourly cost (e.g. H100 next to A10G capacity). Operators can price each backend via two optional static-config fields (`backends:` array in YAML):

- `gpu_tier` — coarse informational hardware label (`"h100"`, `"a10g"`, …), surfaced in routing logs.
- `cost_per_hour` — the operator's hourly price for the backend. `0` (the default) means *unpriced*.

When a request **misses** the ART (step 2 above), the prefix must be recomputed wherever it lands — the hash choice has no cache advantage. If both the hash-selected backend and a cheaper live backend are priced, the selection is diverted to the cheapest priced candidate (the hardware-price term of the unified route score; `price_weight` in `routing.scoring`, default `1.0`, `0.0` disables). When a request **hits** the ART, price is ignored entirely: recomputing a warm prefix on a cold cheaper box costs more GPU-seconds than the hardware saving, so cache-warm traffic always stays on the warm backend.

Three properties bound the behavior:

- **Unpriced = untouched.** Backends with `cost_per_hour` unset are never preferred and never diverted from. A fleet with no priced backends routes exactly as before; a partially priced fleet only re-routes among priced backends. Equal prices never divert (the deterministic hash spread is preserved within a tier).
- **Overload guard.** A cheaper backend is skipped when its composite load exceeds `median · load_imbalance_factor + load_imbalance_floor` — the same "overloaded" definition the legacy median load threshold uses — so the preference cannot pile unbounded load onto the cheapest box. Cost ties break toward lower load.
- **The divert feeds route learning.** Unlike the transient load/cost-budget terms (which move only the dispatch target, never the learn target), the hardware-price term is part of the PLACEMENT score: `original_selected` follows it. The learned route therefore pins the prefix to the backend that actually computed it, and follow-up requests ART-hit warm on the cheap hardware. Since `cost_per_hour` is static operator config, this is a stable placement policy rather than a flapping redirect.

Observability: `router_hardware_cost_diverts_total` counts misses diverted to cheaper hardware; the per-divert debug log includes both backends' `gpu_tier` and price.

## Prefix Boundary Detection

### The Multi-Turn Problem

In multi-turn conversations, the tokenized request includes both shared content (system messages) and unique content (user queries). When using a fixed `prefix_token_length`, requests with the same system prompt but different user messages may hash to different backends:

```
Request 1: [system tokens...][user: "What is 2+2?"]  → Backend 1
Request 2: [system tokens...][user: "Hello!"]        → Backend 2  ❌ Cache miss!
```

Both requests share the same system prompt, but the user query difference causes different routing.

### Solution: Prefix Boundary

Ranvier detects the "shared prefix boundary" - the point where common content (system messages) ends and unique content (user queries) begins. Routes are stored at this boundary instead of `prefix_token_length`:

```
Request 1: [system tokens] | [user: "What is 2+2?"]  → Backend 1
Request 2: [system tokens] | [user: "Hello!"]        → Backend 1  ✓ Cache hit!
                          ↑
                   prefix boundary
```

### Detection Methods

Ranvier supports two methods for determining the prefix boundary:

#### 1. Automatic System Message Detection (Default)

Ranvier automatically extracts and tokenizes system messages from chat completion requests:

```json
{
  "messages": [
    {"role": "system", "content": "You are a helpful assistant."},
    {"role": "user", "content": "Hello!"}
  ]
}
```

The system message tokens become the prefix boundary. This works transparently without client changes.

**Short system messages:** routes are stored in whole blocks of `block_alignment` tokens (16 by default), so a boundary shorter than one block could never be remembered. "You are a helpful assistant." is 6 tokens. Ranvier ignores such a boundary, from automatic detection or from the client, and uses the first `prefix_token_length` tokens of the conversation instead, as if there were no system message. The rule is `routing_key_length()` in `parse_utils.hpp`; lookup and both learn paths call it, so they always agree on the key.

#### 2. Client-Provided Prefix Boundary (Opt-in)

Clients can explicitly specify their prefix length using the `prefix_token_count` field:

```json
{
  "messages": [...],
  "prompt_token_ids": [1, 2, 3, ...],
  "prefix_token_count": 256
}
```

This is useful when:
- Clients pre-tokenize requests (know exact token counts)
- System message detection doesn't capture the full shared prefix
- Complex multi-part system prompts need custom boundaries

Client-provided boundaries take precedence over automatic detection.

**Important: Tokenization Format**

When using client-provided `prompt_token_ids` with `prefix_token_count`, the tokenization must match Ranvier's internal format. The internal format depends on the configured chat template:

- **No chat template (default)**: Messages are concatenated with `\n` separators: `{system_content}\n{user_content}\n...`
- **With chat template**: Messages are formatted using the template, matching vLLM's `apply_chat_template()` output

| `chat_template_format` | Models | Notes |
|---|---|---|
| `none` (default) | none | Contents joined with `\n`; matches no served model's chat path |
| `llama3` | Llama 3 / 3.1 Instruct | Header tokens per message |
| `chatml` | Qwen 2 / 2.5, Yi, DeepSeek | `<\|im_start\|>role\n…<\|im_end\|>` |
| `mistral` | Mistral Instruct | `[INST] … [/INST]` |
| `llama2` (aliases `llama-2`, `codellama`) | Llama 2 chat, CodeLlama Instruct | `<s>[INST] <<SYS>>\n…\n<</SYS>>\n\n…`, contents trimmed; the boundary is the tokenized system prefix, never the character estimate |
| `kimi` | Kimi K2 / K3 | No BOS, turns concatenated |

The template only helps with the matching tokenizer: `assets.tokenizer_path`
(`RANVIER_TOKENIZER_PATH`) must be the served model's `tokenizer.json`. Affinity itself only needs
self-consistent keys, so the bundled GPT-2 tokenizer works for it, but the native KV-event stream
needs both to match the backend exactly (`cache-residency-routing.md`, "Requirement: Ranvier must
tokenize as the backend does"). With `kv_events` on, the alignment probe checks this per backend
against its `/tokenize` and reports the verdict in `/admin/backends/metrics` (`kv_alignment`,
`kv_quarantined`); a misaligned backend's stream is quarantined by default.

Ensure your `prefix_token_count` is computed against the same format Ranvier uses. When in doubt, use the automatic system message detection (Option 1) instead of client-provided boundaries.

### Multi-Depth Route Storage (Option C)

For optimal cache reuse in multi-turn conversations, Ranvier can store routes at multiple depths:

```
[system: 256 tokens][user1: 50 tokens][assistant1: 100 tokens][user2: 30 tokens]
       ↑                    ↑                    ↑                    ↑
   depth 1 (256)        depth 2 (306)       depth 3 (406)       depth 4 (436)
```

With multi-depth routing enabled:
- Routes are stored at each message boundary (not just the system message boundary)
- A request continuing an existing conversation can match at any previous depth
- Enables cache reuse for branching conversations and conversation continuations

Multi-depth route storage is implemented by `RouterService::learn_route_global_multi()` in `router_service.cpp`, which inserts one ART entry per boundary. Per-message char offsets are pre-computed during JSON parsing (`message_char_ends` in `TextWithBoundaryInfo`) and translated to token boundaries by `boundary_detector.hpp` — either by re-tokenizing each formatted message or by proportional char-to-token estimation, depending on tokenizer availability.

#### Enabling Multi-Depth Routing

```bash
# Enable multi-depth route storage
RANVIER_ENABLE_MULTI_DEPTH_ROUTING=true
```

#### Client-Provided Boundaries

Clients can specify multiple boundaries using the `prefix_boundaries` array:

```json
{
  "prompt_token_ids": [...],
  "prefix_boundaries": [256, 306, 406]
}
```

This tells Ranvier to store routes at tokens 256, 306, and 406. The first boundary is also used as the hash-fallback prefix length so that hash routing matches the system-message depth.

Client-provided `prefix_boundaries` is gated on **both** `accept_client_prefix_boundary` AND `enable_multi_depth_routing` — if either is disabled, the array is ignored and Ranvier falls back to single-boundary detection (`prefix_token_count` or automatic system-message detection).

### Prefix Boundary Configuration

| Option | Default | Env Variable | Description |
|--------|---------|--------------|-------------|
| `enable_prefix_boundary` | `true` | `RANVIER_ENABLE_PREFIX_BOUNDARY` | Enable automatic system message detection |
| `min_prefix_boundary_tokens` | `4` | `RANVIER_MIN_PREFIX_BOUNDARY_TOKENS` | Minimum tokens for valid boundary. Values below `block_alignment` act as `block_alignment` |
| `accept_client_prefix_boundary` | `false` | `RANVIER_ACCEPT_CLIENT_PREFIX_BOUNDARY` | Accept client-provided `prefix_token_count` |
| `enable_multi_depth_routing` | `false` | `RANVIER_ENABLE_MULTI_DEPTH_ROUTING` | Store routes at multiple message depths |

### Metrics

| Metric | Description |
|--------|-------------|
| `prefix_boundary_used` | System message boundary detected and used |
| `prefix_boundary_skipped` | Boundary skipped (no system messages, too short, etc.) |
| `prefix_boundary_client` | Client-provided `prefix_token_count` or `prefix_boundaries` was used |
| `router_multi_depth_routes_stored` | Total routes stored via multi-depth learning |

## Configuration

### Environment Variables

```bash
# Legacy toggle: true=PREFIX mode, false=RANDOM mode
# Superseded by RANVIER_ROUTING_MODE — kept for backward compatibility
RANVIER_PREFIX_AFFINITY_ENABLED=true

# Number of tokens to use as routing key (default: 128)
RANVIER_PREFIX_TOKEN_LENGTH=128

# Routing mode: "prefix" (ART + hash), "hash" (hash only, no learning),
# or "random" (weighted random, no affinity). "round_robin" is accepted
# as a legacy alias for "random".
RANVIER_ROUTING_MODE=prefix

# Hash strategy used by both PREFIX-mode fallback and HASH mode.
# Values: "bounded_load" (default), "p2c", "jump", "modular"
RANVIER_HASH_STRATEGY=bounded_load
RANVIER_BOUNDED_LOAD_EPSILON=0.25   # capacity headroom for BOUNDED_LOAD
RANVIER_P2C_LOAD_BIAS=2             # primary affinity bias for P2C

# Where a cache miss (prefix with no learned route) is placed:
# "hash" (default, the strategy's bucket) or "least_loaded" (fewest learned-route
# tokens, then fewest routes, then lowest load, then probe order). See
# "Cache-miss placement".
RANVIER_MISS_PLACEMENT=hash

# Replication by diversion (needs kv_events): 0 = off (default), 1 = holder-aware
# dispatch, >= 2 = designate one replica per prefix and cap the holders. See
# cache-residency-routing.md "Replication by diversion".
RANVIER_REPLICATION_MAX_HOLDERS=0

# vLLM PagedAttention block alignment for the FNV-1a prefix hash (default: 16)
RANVIER_BLOCK_ALIGNMENT=16

# Prefix boundary detection (for multi-turn conversations)
RANVIER_ENABLE_PREFIX_BOUNDARY=true
RANVIER_MIN_PREFIX_BOUNDARY_TOKENS=4
RANVIER_ACCEPT_CLIENT_PREFIX_BOUNDARY=false
RANVIER_ENABLE_MULTI_DEPTH_ROUTING=false

# Tokenizer and chat template (must match the served model; required for kv_events)
RANVIER_TOKENIZER_PATH=/path/to/model/tokenizer.json
RANVIER_CHAT_TEMPLATE_FORMAT=llama2   # none | llama3 | chatml | mistral | llama2 | kimi
```

### YAML Configuration

```yaml
routing:
  routing_mode: prefix          # "prefix", "hash", "random", or "least_loaded"
  prefix_token_length: 128
  block_alignment: 16           # Align to vLLM's PagedAttention block size
  hash_strategy: bounded_load   # bounded_load | p2c | jump | modular
  bounded_load_epsilon: 1.0     # divert only at 2x the mean in-flight load
  p2c_load_bias: 2
  cross_shard_load_sync: true   # node-local in-flight count as the load signal
  gpu_load_weight: 0.0          # scraped GPU score out of the divert signal
  capacity_headroom_weight: 0.0
  miss_placement: least_loaded  # hash | least_loaded (cache-miss placement)
  replication:
    max_holders: 0              # replication by diversion (needs kv_events); 0 = off
  enable_prefix_boundary: true  # Detect system message boundaries
  min_prefix_boundary_tokens: 4
  accept_client_prefix_boundary: false  # Accept prefix_token_count / prefix_boundaries
  enable_multi_depth_routing: false     # Store routes at multiple message depths
```

`prefix_affinity_enabled: true|false` is also accepted as a legacy alias that maps to `routing_mode: prefix` or `routing_mode: random` respectively.

### Configuration Options

| Option | Default | Description |
|--------|---------|-------------|
| `routing_mode` | `prefix` | `prefix` (ART + hash), `hash` (hash-only), `random` (uniform weighted random; `round_robin` is an alias), or `least_loaded` (lowest live in-flight count, no affinity; the benchmark's strongest no-affinity baseline, `bench.sh --baseline-mode least_loaded`) |
| `prefix_token_length` | `128` | Number of tokens used as routing key when no boundary is available |
| `block_alignment` | `16` | Align prefix to vLLM block boundaries before hashing |
| `hash_strategy` | `bounded_load` | `bounded_load`, `p2c`, `jump`, or `modular` |
| `bounded_load_epsilon` | `1.0` | Per-backend capacity headroom = `ceil(avg_load * (1 + ε))`; a divert needs a backend at twice the mean. Was `0.25` until 2026-10-05 (see "Load signal" below) |
| `cross_shard_load_sync` | `true` | Shards broadcast their in-flight counts every 100 ms so bounded-load reads the node's queue, not one shard's. Was `false` until 2026-10-05 |
| `gpu_load_weight` | `0.0` | Weight of the scraped vLLM load score in the divert signal. Was `10.0` until 2026-10-05 |
| `capacity_headroom_weight` | `0.0` | Weight of scraped KV usage in the divert signal. Was `5.0` until 2026-10-05 |
| `p2c_load_bias` | `2` | Switch to secondary only when `secondary + bias < primary` |
| `replication.max_holders` | `0` | Replication by diversion (0–64, needs `kv_events`); see Unified Route Scoring and [cache-residency-routing.md](cache-residency-routing.md) |
| `miss_placement` | `least_loaded` | Was `hash` until 2026-10-05. `hash` places a new prefix in its hash bucket; `least_loaded` on the candidate holding the fewest learned-route tokens, then fewest routes, then lowest load, then probe order |
| `enable_prefix_boundary` | `true` | Detect system message boundaries for multi-turn |
| `min_prefix_boundary_tokens` | `4` | Minimum system message tokens to use as boundary (at least `block_alignment` applies) |
| `accept_client_prefix_boundary` | `false` | Accept client-provided `prefix_token_count` / `prefix_boundaries` |
| `enable_multi_depth_routing` | `false` | Store routes at multiple message depths |

## Implementation Details

### Key Files

- `src/router_service.cpp` - `route_request()` (top-level dispatch), `get_backend_for_prefix()` (hybrid ART+hash + scoring pass), `bounded_load_select()`, `p2c_select()`, `jump_consistent_hash()`, `compute_load_allowance()`
- `src/route_scorer.hpp` - Pure unified-score decision core: term definitions, placement/dispatch argmaxes, tie-break order (reactor-free unit-testable)
- `src/router_service.cpp` - `learn_route_global()` (single boundary) and `learn_route_global_multi()` (multi-depth)
- `src/radix_tree.hpp` - Adaptive Radix Tree with longest prefix match
- `src/parse_utils.hpp` - `hash_prefix()` (FNV-1a + block alignment) shared by router, header injection, and cache-event eviction
- `src/http_controller.cpp` - Routing decision, prefix-boundary detection, `X-Backend-ID` header
- `src/request_rewriter.hpp` - `extract_text_with_boundary_info()`, `extract_prefix_token_count()`, `extract_prefix_boundaries()`
- `src/boundary_detector.hpp` - Translates char-level system-prefix boundary into token-level boundary
- `src/config_schema.hpp` - `RoutingConfig` struct (the `config.hpp` header is a thin facade)
- `src/config_loader.cpp` - YAML and environment-variable parsing

### System Message Boundary Detection

Ranvier determines the prefix boundary through a single-pass JSON extraction (`extract_text_with_boundary_info()` in `request_rewriter.hpp`) that builds one combined text string from all messages while tracking the character offset where system messages end. This combined text is formatted using the configured chat template (llama3, chatml, mistral, or plain newline-joining), so tokenization aligns with vLLM's internal representation.

The system prefix substring is then tokenized to produce the token-level boundary. Because the prefix is a substring of the same combined text that produces the full token sequence, the system tokens are guaranteed to be an exact prefix of the full tokenization — no special delimiter or trailing newline needed.

When system messages are interleaved with non-system messages (non-contiguous), Ranvier falls back to using the pre-extracted raw system text as an approximation.

### Cluster-Wide Hash Consistency

In multi-node deployments, each Ranvier node learns routes independently. Before routes are learned, the hash fallback must be deterministic across all nodes.

When a prefix boundary is available, Ranvier uses it (instead of `prefix_token_length`) as the hash input length. This ensures that requests sharing the same system message hash to the same backend across all nodes, even before routes are learned — regardless of differing user queries.

### Hash Function

The hash fallback uses FNV-1a over the raw token bytes, with the token count first rounded down to the nearest `block_alignment` boundary (defaulting to 16, matching vLLM's PagedAttention block size). This alignment ensures that two prefixes differing only in trailing partial-block tokens hash identically. When the available token count is smaller than `block_alignment`, all available tokens are hashed (no truncation). See `hash_prefix()` in `parse_utils.hpp` for the implementation; the same helper is reused for the `X-Ranvier-Prefix-Hash` header and cache-event eviction lookups so that all three views agree byte-for-byte.

### Hash Strategies

The 64-bit FNV-1a hash is fed into one of four bucket-selection strategies, configurable via `hash_strategy` (env: `RANVIER_HASH_STRATEGY`). The strategy controls the **hash-fallback path** in `prefix` mode and the entire selection in `hash` mode.

| Strategy | Behavior | Built-in load awareness |
|----------|----------|-------------------------|
| `bounded_load` (default) | Jump consistent hash + per-backend cap of `ceil(avg_load · (1 + ε))`. On overflow, sequentially probes adjacent buckets, then falls back to least-loaded. | Yes — the scorer's load term skips bounded-load hash anchors (load already vetted). |
| `p2c` | Power-of-two-choices: hashes to a primary and a secondary (XORed with a per-request salt). Sticks to primary unless secondary's load is lower by at least `p2c_load_bias`. | Yes — the scorer's load term skips P2C hash anchors (load already vetted). |
| `jump` | Plain Lamping/Veach jump consistent hash. Topology changes remap only ~1/n keys. | No — the scorer's load term applies the median allowance to both ART and hash anchors. |
| `modular` | `hash % num_backends`. **Benchmark only**: any topology change reshuffles all keys. | No — the scorer's load term applies the median allowance to both ART and hash anchors. |

`bounded_load_epsilon` (default `1.0`) and `p2c_load_bias` (default `2`) tune the corresponding strategies. All strategies honor the `load_aware_routing` toggle: when set to `false`, every strategy degrades to plain jump consistent hash with no diversion, giving operators a uniform escape hatch.

Both `bounded_load` and `p2c` use **capacity-adjusted load** (active requests blended with cache headroom and GPU load) when `capacity_headroom_weight > 0` and headroom data is available, so backends near KV-cache exhaustion are deprioritized for large requests.

### Cache-miss placement

`miss_placement` (env `RANVIER_MISS_PLACEMENT`) decides where a prefix with **no learned route** goes. `hash` (the default until 2026-10-05) uses the strategy's bucket, which is cluster-consistent but places prefixes like balls into bins: with 16 prefixes over 8 backends the busiest backend holds about twice the mean, and because P99 TTFT is set by the busiest backend's queue, pure affinity lost 8–12% on P99 against round-robin in the 2026-10-02 fitted suite with one backend taking 23% of requests and another 0.6%. `least_loaded` places the new prefix on the live candidate holding the fewest learned-route **tokens** (`RadixTree::route_tokens_by_backend`, the sum of each live route's key length; it includes gossiped routes and so converges on cluster placement), then the fewest routes, then the lowest capacity-adjusted load, then jump-probe order for determinism. Tokens rather than counts because real traffic mixes long shared prefixes with short one-off prompts that are learned as routes too: the first placement run (2026-10-03) balanced counts, about 70 one-off routes outvoted the 16 long prefixes, and those landed almost as unevenly as by hash. A 3000-token prefix weighs thirty 100-token one-offs. A miss has no cache to preserve, so this costs nothing in cache terms; ART hits are untouched. Because placement is a local decision, every shard and node that sees a brand-new prefix before its route arrives places it independently; each keeps its LOCAL route under the trust ladder and the prefix ends up warm on two backends. Routes are normally learned at first byte, which left that window at about one TTFT, and the first placement run saw route consistency fall from ~48% to 37–42%. Under `least_loaded` the controller therefore learns a placed miss at dispatch as well, shrinking the window to one route-batch flush (`route_batch_flush_interval`, 20 ms) plus gossip; the first-byte learn still runs, dedups, and owns multi-depth learning. That alone was not enough: on the 2026-10-03 run about 800 gossiped routes per 10-minute arm were still refused on shard 0 because the receiving node already held its own LOCAL route to a different backend, and under the trust ladder each node keeps its own forever. So under `least_loaded` a gossiped REMOTE route that meets a LOCAL or REMOTE route to a different backend is settled by a total order, lowest backend id wins, on every node alike; both sides apply the same rule, the cluster converges on one backend, and nothing flaps. PUSH routes are outside the rule and the default `hash` placement keeps the plain trust ladder. `router_remote_routes_converged_total` counts the moves; `router_remote_routes_trust_refused_total` should sit near zero once converged. The same order governs the node's own learns at the local batch flush: a placed miss is learned at placement but lands ~20 ms later on every shard, and if a peer's lower-id route arrived by gossip in that window a latest-wins insert would move the prefix back and re-split it (placement v3, 2026-10-03: converged = 0 while ~220 announcements per node were refused). So under `least_loaded` a LOCAL learn that meets a lower-id LOCAL or REMOTE route is dropped from the batch before fan-out and gossip and counted in `router_local_routes_converged_total`; a lower-id learn still displaces a higher-id route. `backend_resident_route_tokens` (per backend, sum over shards) exports the placement weight so an uneven placement can be told from a popular prefix.

### Load signal and divert threshold (defaults since 2026-10-05)

Bounded-load diversion is only as good as the load it reads. Until 2026-10-05 the composite load was shard-local in-flight requests plus `gpu_load_weight` (10) times the scraped vLLM score plus `capacity_headroom_weight` (5) times scraped KV usage, refreshed once per health interval (5 s) and identical on every shard of a node. On a 3-node × 8-shard deployment that made the in-flight term ~1/24 of the node's queue and the scraped terms a 5 s-old blend that moved every backend together, so the policy either never diverted or diverted everything, and with `bounded_load_epsilon` 0.25 the cap at ~1 in-flight per backend was 1–2: nearly any load diverted (25–30% of requests), spending the affinity without reaching the tail. The 13B 20-user fitted row sat at +3…+21% P99 against round-robin across twelve runs of placement and divert variants.

The defaults now read the node-local in-flight count (`cross_shard_load_sync: true`, 100 ms broadcast), drop the scraped terms from the divert signal (`gpu_load_weight` and `capacity_headroom_weight` 0; the scrape still runs for observability and residency routing), and divert only at twice the mean (`bounded_load_epsilon` 1.0). Measured on 8×A100 with 3 Ranvier nodes (`docs/benchmarks/benchmark-results-current.md`, combo and confirmation legs): 13B 20 users P99 TTFT −60.4 / −57.5 / −55.2% in three repeats across both arm orders, P50 −28%, KV prefix hits 69–73%, diverts 23–27%, route consistency 50–53%; 13B 10 users −34.5% with KV hits 82%; 8B 20 users −22.6% (was −17%); 13B 30 users −16.4% in the eviction regime. The request distribution across backends stayed uneven (Gini 0.09–0.12): the tail was queue depth, not request count, and a divert policy that sees the queue live and acts only on a real one removes it without giving back affinity. Set `cross_shard_load_sync: false` on a single-shard process (the timer is skipped anyway) or where the ~1,100 SMP messages/s on 8 shards matter more than tail latency. `miss_placement: least_loaded` is the third default from the same day: on its own it never moved the tail, but under the live divert policy it needs fewer diverts (one home per prefix), and against `hash` with the same signal, three repeats each, it gave −57.5% vs −51.8% median P99, 69–73% vs 49–55% KV hits, 50–53% vs 39–45% consistency and 23–27% vs 30–33% diverts. `hash` is the right choice on a single node without gossip, where the convergence rules have nothing to do. The counter `router_miss_placements_rebalanced_total` counts misses placed off their hash bucket. Placement balances prefix *count*, not popularity: a single prefix carrying a large share of traffic still needs replication, which this knob does not do (`routing.replication.max_holders` does it by diversion; see [cache-residency-routing.md](cache-residency-routing.md)).

### X-Backend-ID Header

Ranvier adds an `X-Backend-ID` response header containing the backend ID that served the request. This enables accurate cache hit tracking in benchmarks and monitoring.

```
HTTP/1.1 200 OK
X-Request-ID: req-12345
X-Backend-ID: 2
Content-Type: text/event-stream
```

## Metrics

| Metric | Description |
|--------|-------------|
| `router_prefix_affinity_routes` | Counter of prefix-affinity routing decisions |
| `router_cache_hits` | ART cache hits (known prefix) |
| `router_cache_misses` | Hash fallback (new prefix) |
| `router_hardware_cost_diverts_total` | Cache misses diverted to a backend with lower `cost_per_hour` |

## Comparison with Legacy Routing

| Aspect | Legacy (ART + Random) | Prefix-Affinity (ART + Hash) |
|--------|----------------------|------------------------------|
| Cache miss fallback | Random backend | Deterministic (hash) |
| Same prefix consistency | Only after learning | Immediate |
| First request | Random | Deterministic |
| Partial prefix match | Yes (ART) | Yes (ART) |

## Load-Aware Routing

When enabled (`load_aware_routing: true`, the default), the router considers backend queue depth before routing to the prefix-preferred backend. This prevents hot spots when a single backend becomes overloaded with requests.

How load awareness is applied depends on the active `hash_strategy`:

- **`bounded_load`** and **`p2c`** bake load awareness into hash selection itself (cap probing for bounded-load, secondary comparison for P2C). For ART hits, the unified score's **load term** hinges the anchor against the strategy's allowance (the cap for bounded-load, `least + bias` for P2C) and diverts when the anchor exceeds it.
- **`jump`** and **`modular`** are load-blind at selection, so the load term applies its **median allowance** (`median · load_imbalance_factor + load_imbalance_floor`) to both ART and hash anchors.

When `load_aware_routing: false`, the load term is disabled and all strategies skip diversion entirely.

### Problem

Prefix-affinity routing maximizes KV cache reuse by sending requests with the same prefix to the same backend. However, under heavy concurrent load, this can create hot spots:

```
Backend 1: [||||||||||||] 12 in-flight (overloaded)
Backend 2: [||          ]  2 in-flight (underutilized)

Request with prefix P1 → Backend 1 (prefix affinity)
                       → Long queue wait → High TTFT
```

### Solution

Load-aware routing checks the preferred backend's in-flight request count before routing. If the backend is overloaded and a significantly less-loaded alternative exists, the request is diverted to reduce tail latency.

### Algorithm (load term of the unified score)

The load term hinges every candidate's load against the active strategy's **allowance** — the load level a candidate may carry penalty-free:

```
allowance:
  bounded_load:   cap - 1, cap = max(1, ceil(avg_load * (1 + epsilon)))
  p2c:            least_load + p2c_load_bias
  jump / modular: median * load_imbalance_factor + load_imbalance_floor

dispatch score(b) = prefix_weight * affinity(b)
                  - load_weight   * max(0, load(b) - allowance)
                  - cost_weight   * cost_hinge(b)
                  [+ price terms on the miss path]
```

At the neutral defaults (`prefix_weight 0`, `load_weight 1`) the anchor keeps its seat exactly while at or under the allowance, and forfeits past it — the same keep/divert frontier as the per-strategy rules. Divert targets are encoded in the deterministic tie-break order: least-loaded for every strategy, with jump-probe order breaking equal loads under bounded-load (then lowest id). With `routing.replication.max_holders >= 1` and the native stream on, a bounded-load ART divert prefers a verified holder of the prefix, then a designated replica, ahead of load (see Unified Route Scoring). Bounded-load used to spill to the first under-cap bucket in probe order; that pushed load off hot anchors without ever pulling it toward the coldest backend and stranded one backend per fleet in the 2026-10-02 fitted suite (BACKLOG §27), so the divert now goes to the coldest candidate. The median allowance auto-adapts to any workload, model size, or cluster size — no per-model tuning needed; `bounded_load`/`p2c` use capacity-adjusted load, `jump`/`modular` use composite load (`local_active_requests + gpu_load_score * gpu_load_weight`).

See `route_scorer.hpp` for the scorer and `compute_load_allowance()` in `router_service.cpp` for the allowance math; the miss-path hash strategies keep their own integrated load logic — see `bounded_load_select()` and `p2c_select()`.

Regardless of which candidate wins dispatch, route learning (Step 4 of the high-level flow) uses the **placement winner**, not the load-diversion target. This preserves long-term cache affinity across transient load spikes.

### Configuration

| Option | Default | Environment Variable | Description |
|--------|---------|---------------------|-------------|
| `load_aware_routing` | `true` | `RANVIER_LOAD_AWARE_ROUTING` | Enable load-aware backend selection |
| `load_imbalance_factor` | `2.0` | `RANVIER_LOAD_IMBALANCE_FACTOR` | Divert when preferred load > factor * median load |
| `load_imbalance_floor` | `2` | `RANVIER_LOAD_IMBALANCE_FLOOR` | Additive floor to prevent flapping at low load |

The threshold is computed as: `median_load * load_imbalance_factor + load_imbalance_floor`. This relative approach auto-adapts to any workload without per-model tuning.

#### YAML Configuration

```yaml
routing:
  load_aware_routing: true
  load_imbalance_factor: 2.0
  load_imbalance_floor: 2
```

### Load Tracking

In-flight requests are tracked per-backend using shard-local counters:

- **BackendRequestGuard**: Move-only RAII guard (`router_service.hpp`) that increments the backend's `active_requests` on construction and decrements on destruction, ensuring correct counting on any exit path (including exceptions and early co_await returns)
- **Lock-free**: Plain `uint64_t` in thread-local `ShardLocalState` — no atomics needed since each Seastar shard runs on a single reactor thread
- **Shard-local**: Each shard maintains its own counters; cross-shard load visibility requires the optional load sync feature (see `shard-load-balancing.md`)

### Metrics

| Metric | Description |
|--------|-------------|
| `router_load_aware_fallbacks_total` | Requests diverted due to backend overload |
| `backend_active_requests` | Current in-flight requests per backend (gauge, labeled by backend) |

### Trade-offs

| Aspect | Pro | Con |
|--------|-----|-----|
| **Tail Latency** | Reduces P95/P99 TTFT by >35% under heavy load | — |
| **Cache Efficiency** | — | May cause temporary cache misses when load spikes |
| **Complexity** | — | Additional per-request overhead (median computation over backends) |
| **Observability** | Metrics show load distribution | Debugging routing decisions requires trace logs |

### Recommendations

1. **Keep enabled by default**: The latency benefits outweigh the occasional cache miss
2. **Tune thresholds based on backend capacity**:
   - High-throughput backends: Increase `load_imbalance_factor` (e.g., 3.0-4.0) to tolerate more skew before diverting
   - Low-latency requirements: Decrease `load_imbalance_factor` for faster diversion
   - Increase `load_imbalance_floor` to prevent flapping when overall load is low
3. **Monitor metrics**: Watch `router_load_aware_fallbacks_total` to understand diversion frequency
4. **Combine with shard load balancing**: Load-aware routing handles backend imbalance; shard load balancing handles CPU core imbalance

### Benchmark Results

Under heavy load (30 concurrent users, 300 total requests):

| Metric | Without Load-Aware | With Load-Aware | Improvement |
|--------|-------------------|-----------------|-------------|
| TTFT P50 | 45ms | 42ms | 7% |
| TTFT P95 | 180ms | 115ms | **36%** |
| TTFT P99 | 320ms | 175ms | **45%** |
| Cache Hit Rate | 82% | 78% | -5% |

The small reduction in cache hit rate is offset by significantly improved tail latency.

## Unified Route Scoring (`routing.scoring.*`)

Everything after the anchor — the residency-gated affinity, the load divert, the cost-budget divert, and the hardware-price preference — is a single weighted ranking over the live candidates (`src/route_scorer.hpp`), computed in one pass per request:

```
placement(b) = prefix_weight * affinity(b) + price_weight * price_advantage(b)
dispatch(b)  = placement(b)
             - load_weight * max(0, load(b) - allowance)
             - cost_weight * cost_hinge(b)
```

`placement` argmax → `original_selected` (the learn target, stable inputs only); `dispatch` argmax → the backend serving this request. Tie-breaks are deterministic: placement prefers the anchor then lower composite load then lower id; dispatch prefers a clean placement winner (no forfeited term), then lower `holder_rank`, then lower cost pressure, then lower load, then jump-probe order, then lower id.

`holder_rank` is the replication-by-diversion key (0 verified holder, 1 designated replica, 2 none). It is filled only when an ART hit's anchor forfeits under bounded-load with `routing.replication.max_holders >= 1` and a fresh native stream, so it is inert (all 2) otherwise. It is a tie key, not a weight: with `prefix_weight` at its default 0 affinity is inert, and stickiness has to live in the dispatch tie order. It never touches placement, so a holder is a dispatch target and never the learned home. See [cache-residency-routing.md](cache-residency-routing.md) § Replication by diversion.

| Weight | Default | Env | Meaning |
|--------|---------|-----|---------|
| `prefix_weight` | `0.0` | `RANVIER_SCORING_PREFIX_WEIGHT` | Extra load units a cache-warm anchor may carry beyond the strategy allowance. `0` = stickiness governed entirely by the strategy parameters (legacy behavior). |
| `load_weight` | `1.0` | `RANVIER_SCORING_LOAD_WEIGHT` | Scale of the over-allowance penalty. `0` disables load diverts. |
| `residency_weight` | `0.0` | `RANVIER_SCORING_RESIDENCY_WEIGHT` | Discounts the affinity bonus by reported cache-cooling: `affinity *= 1 - w*(1-residency)`. `0` = hard gate at `cache_residency_threshold` only. |
| `cost_weight` | `1.0` | `RANVIER_SCORING_COST_WEIGHT` | Scale of the cost-budget hinge (inert unless `cost_routing.enabled`). |
| `price_weight` | `1.0` | `RANVIER_SCORING_PRICE_WEIGHT` | Hardware-price preference strength; `0` disables the cache-miss cheaper-hardware divert. |
| `slo_weight` | `0.0` | `RANVIER_SCORING_SLO_WEIGHT` | Reserved seam for a future latency/SLO term; parsed but not read. |

| Option | Default | Env | Meaning |
|--------|---------|-----|---------|
| `replication.max_holders` | `0` | `RANVIER_REPLICATION_MAX_HOLDERS` | Replication by diversion, 0–64. `0` = off (least-loaded spillover). `1` = an over-allowance ART hit goes to an under-allowance verified holder before any stranger. `>= 2` = also designate one probe-order replica per prefix while no holder is under allowance and holders < cap, and at the cap stay on the least-loaded holder. Needs `kv_events`. |

**Default-weight parity:** at the defaults above, every term reduces to its legacy rule — the per-step keys (`bounded_load_epsilon`, `p2c_load_bias`, `load_imbalance_factor/floor`, `cache_residency_threshold`, `cost_routing.*`, per-backend `cost_per_hour`) keep their authority and an un-tuned config routes exactly as the former sequential override pipeline did. The weights are the seam for BACKLOG §20.1: precise KV-event residency (P0.1) grades `affinity(b)` per backend instead of gating it, and an SLO term plugs into the reserved weight. Pool-role awareness (P0.3, below) composes as a candidate *filter* on this same pass.

## Pool-Role Routing (disaggregated prefill/decode)

For fleets running disaggregated serving (separate prefill and decode pools; KV transfer between them belongs to the serving stack — NIXL/LMCache/Mooncake — not to Ranvier), each backend carries a `PoolRole`: `unified` (default), `prefill`, or `decode`. Role is a **hard eligibility filter** on the scoring pass, not a weight — topology is a constraint, not a preference:

| Path | Rule |
|---|---|
| Cache miss (hash anchor) | Candidates are live `prefill` + `unified` backends only; fresh prefixes never land on decode pools. Composes with the residency-cold exclusion. |
| ART hit | The anchor is honored regardless of role — a learned route to a decode pool is exactly the affinity the role exists for. |
| Dispatch diverts (load/cost/price) | The dispatch set is the anchor plus role-eligible candidates; non-anchor decode pools never receive diverted traffic, and the load allowance is computed over that eligible set. |
| `random` / `hash` modes, fail-open | Decode pools excluded (no affinity concept on those paths). |
| Availability valve | If filtering would leave zero candidates (only decode pools live), the filter is waived for that request, a debug log fires, and `router_pool_role_fallbacks_total` counts it. Availability outranks topology — labeling can never introduce a new 503 mode. |

An unlabeled fleet (all `unified`) routes bit-identically to before the field existed — the same "unset = untouched" posture as `cost_per_hour`.

**Labeling sources:** K8s EndpointSlice annotation `ranvier.io/pool-role`, static-backend YAML `pool_role:`, admin API `POST /admin/backends?...&pool_role=prefill`. Role is part of registration proper (it survives re-registration; it is not a side-broadcast) and persists in SQLite alongside `backend_type`. Local discovery always registers `unified`.

P0.1 sharpens this model: with exact per-backend block residency, decode-pool affinity becomes *measured* (the affinity term scores resident blocks) rather than learned-route-driven.

## References

- [Ray Serve PrefixCacheAffinityRouter](https://docs.ray.io/en/latest/serve/advanced-guides/llm-serving.html) - Similar approach in Ray Serve
- [vLLM Automatic Prefix Caching](https://docs.vllm.ai/en/latest/automatic_prefix_caching/apc.html) - Backend KV cache reuse
- [Consistent Hashing](https://en.wikipedia.org/wiki/Consistent_hashing) - Karger et al., 1997
- [Adaptive Radix Trees](https://db.in.tum.de/~leis/papers/ART.pdf) - Leis et al., 2013
