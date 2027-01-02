---
name: benchmark
description: Plan, run, and interpret Locust load benchmarks (mock-backend and real-GPU) including A/B routing experiments. Use when the user wants to measure cache-hit ratio, TTFT, or throughput, compare routing modes, chase a benchmark regression, or design a benchmark experiment.
argument-hint: [what-to-measure]
---

## BENCHMARK TASK

**Goal:** $ARGUMENTS

> Ref: `.dev-context/claude-context.md` for architecture. Benchmarks run on the developer's machine or GPU rig, **never in this sandbox** — your deliverables are the exact commands, the experiment design, and the interpretation of results the developer pastes back.

---

## RUNNERS

| Runner | Command | What it measures |
|--------|---------|------------------|
| Mock-backend load test | `make benchmark` | Routing/proxy behavior without GPUs. Docker Compose benchmark profile; builds images inline (set `SKIP_BUILD=1` to reuse); reports to `benchmark-reports/` |
| CI regression | `.github/workflows/benchmark.yml` | Same, on PRs and main; baseline in `tests/integration/benchmark-baseline.json` |
| Real GPU A/B | `scripts/bench-runner.sh` (suite `headline`, three repeats), `scripts/bench.sh` for one run | TTFT / cache-hit against real vLLM backends |
| Regression bisect | `tests/integration/bisect-benchmark.sh` | Which commit moved the number |
| Micro/EPP | `make bench-hot-prefix`, `make bench-epp`, `make bench-inline-vs-sidecar` | Component-level costs |

## HARD-WON GOTCHAS (read before any long run)

These come from real lost benchmark days — see `.dev-context/next-benchmark-checklist.md`:

1. **Env-var prefixes do NOT work with bench.sh.** `bench.sh` unconditionally exports `RANVIER_LOAD_AWARE_ROUTING=true`, overwriting any `VAR=x ./bench.sh` prefix. Use the CLI flags: `--no-load-aware`, `--load-imbalance-factor <N>`, `--load-imbalance-floor <N>`, `--cache-residency-threshold <N>`, `--client-tokenize`, `--multi-depth`, `--compare`.
2. **Confirm the "Effective Routing Config" banner** bench.sh prints at startup matches the intended experiment *before* letting a 30-minute run proceed. A mislabeled run is worse than no run.
3. **Routing has multiple diversion layers** (prefix affinity, load-aware override, cache-residency override — unified scoring in `src/route_scorer.hpp`). An A/B that toggles one layer while another stays active measures nothing. State explicitly which layers are on in each arm.
4. **Python/C++ coupling is silent.** If the change touched `router_service.cpp`, `http_controller.cpp`, `request_rewriter.hpp`, or metrics names, verify `.dev-context/claude-locust-sync-map.md` first — drift produces *wrong metrics*, not errors.
5. **SQLite state is container-local since 2026-09-30.** `docker-compose.benchmark-real.yml` keeps the routing DB on a tmpfs inside each node, so removing the Ranvier containers (which `bench.sh` does per arm) clears it. Before that date the DB sat on the host `/tmp` bind mount, shared by all three nodes and never deleted, so every prefix-mode start replayed the previous run's routes; treat pre-2026-09-30 report dirs accordingly. Still re-register backends and warm up identically per arm.
6. **Read the failure count before any latency figure.** In October 2026 20–25% of the requests failed and were counted as 2–6 ms answers. `bench.sh` now stops above 1% (`--max-bad-rate`), and the compare output shows Ranvier's own `http_requests_failed` beside the client's count.
7. **Name the server image.** `--image ghcr.io/ranvier-systems/ranvier:<version>` for a release, `--build-image` for this checkout. Without either, bench.sh uses whatever `ranvier:latest` is on the machine. Check the image id in the manifest or the compare header.
8. **`round_robin` is random.** So are all "round-robin" figures of 2026. Use `--baseline-mode least_loaded` (default) to show what affinity adds, and `direct` for a real round robin without Ranvier.
9. **Compare latencies with `--rate`.** With `--users` alone the faster arm gets more requests, and requests/s only restates the latency. It is not capacity.
10. **The older suites are for comparing with 2026 only.** Nearly all of their requests are copies of earlier ones (`--question-tokens 0`). See `.dev-context/benchmark-validity-audit-2027-01-02.md`.
11. **Chat data needs `--prompt-sampling replay`.** Otherwise each request is one line's last turn, whose earlier turns were never sent.

## EXPERIMENT DESIGN (A/B discipline)

- One variable per experiment. Same model, duration, user count, spawn rate, prompt distribution, and prefix ratio across arms.
- At least three repeats. P99 TTFT moves by about 7% from noise alone, so three repeats find a 15% change in 9 of 10 cases and a 10% change in half.
- Decide the discriminating metric and the decision rule **before** running ("if p99 TTFT gap < X%, the override is not the cause").
- Do not write a code fix until the data points to one — run the smoking-gun experiment first.
- Record every run: date, commit (`git rev-parse --short HEAD`), full command line, banner config, and the report path. Multi-run campaigns get a checklist file in `.dev-context/` (follow `next-benchmark-checklist.md` as the format).

## INTERPRETING RESULTS

Key metrics and where they come from:
- **Cache-hit ratio** — `ranvier_router` metrics (`:9180`); the point of the product. Prefix mode target vs consistent-hash baseline is documented in `docs/internals/prefix-affinity-routing.md` (~81% vs 49%).
- **TTFT p50/p99** — Locust report. The citable figures are the October 2026 matrix in `docs/benchmarks/benchmark-results-current.md`, read together with its December 2026 correction (failed requests), the note on the delay that 2.4.0 removed, and the January 2027 validity audit (random baseline, repeated prompts). Runs of 2.4.0 or later are therefore not comparable with them in absolute terms. The July 2026 figures and the older ~48% / 33–44% ones are superseded and not a baseline.
- **Affinity thrashing** — cache-hit oscillation + backend flip-flopping under load; see `.dev-context/investigation-may22-affinity-thrashing-reproduction.md` for the signature.
- Compare against `tests/integration/benchmark-baseline.json`; results parser: `tests/integration/results_parser.py`.

---

## OUTPUT FORMAT

1. **Experiment plan:** arms, fixed variables, discriminating metric, decision rule
2. **Exact commands** for each arm (flags, not env prefixes), plus reset steps between arms
3. **What to paste back** (report files, banner output, metric snapshots)
4. **Interpretation** once results arrive: verdict against the decision rule, and next step (fix / more data / `/incident` if it's a regression)
