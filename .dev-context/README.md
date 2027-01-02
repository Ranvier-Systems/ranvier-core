# .dev-context/ — Index

This directory holds the project's **reference docs** (kept current) and **historical records** (frozen — quote them, never edit them). Workflows live as skills in `.claude/skills/`; start any session with `/orient`.

The former `claude-*-prompt.md` templates were converted into skills (2026-07-03) and removed; git history has the originals. Mapping: impl→`/implement`, review→`/review`, debug→`/debug-build`, perf→`/perf`, planning→`/plan`, doc→`/doc`, refactor→`/refactor`, audit→`/audit`, adversarial-audit→`/adversarial-audit`, incident→`/incident`, pattern-extractor→`/extract-pattern`, strategic-alignment→`/strategic-review`.

## Living references (update when the code changes)

| File | Contents | Kept current by |
|------|----------|-----------------|
| `claude-context.md` | **The core doc.** Architecture, source layout, key types, conventions, the 24 Hard Rules. Read every session. | `/doc` (layout sync), `/extract-pattern` (rules) |
| `seastar-pitfalls-reference.md` | Seastar pitfalls not (yet) elevated to Hard Rules — the "minor leagues" | `/extract-pattern` promotes entries |
| `invariants.md` | Hot-path invariant catalog: what must always be true (counters, side-indexes, hash identity, trust ladders) with verified/violated status | `/invariant-audit` (appends + flips status) |
| `claude-locust-sync-map.md` | Python↔C++ couplings (FNV hash pipeline, metrics names) that break *silently* when one side drifts. Check before touching `router_service.cpp`, `http_controller.cpp`, `request_rewriter.hpp`, or the locustfiles; bump "Last verified" when re-checked | `/doc`, `/benchmark` |
| `cheatsheet.md` | ~2500-line operational runbook: dev-container commands, cluster bring-up, backend registration, benchmark recipes, troubleshooting. **Grep it, don't read it whole.** | Ad hoc |

## Historical records (frozen)

| File(s) | What happened |
|---------|---------------|
| `adversarial-audit-2026-01-14.md`, `adversarial-audit-2026-02-12.md` | Adversarial audit reports (the 02-12 one includes the post-fix verification pass — findings A1–A10/E1/... are cited by skills as worked examples) |
| `invariant-audit-2026-07-03.md` | First invariant audit (semantic correctness, hot path): findings I-1…I-8; seeded `invariants.md`; 2026-07-04 verification note appended (all fixed, residual V-1) |
| `holistic-audit-2026-07-04.md` | Hard Rules / async-integrity audit of post-February churn (application, telemetry, config, gossip_protocol, http_controller delta): findings V1–V9 → BACKLOG §23 |
| `adversarial-audit-2026-07-04.md` | Pass A: edge-case/scale sweep of the unfuzzed untrusted surfaces (KV-event msgpack decoder, ZMQ subscriber, GIE EPP bridge): findings A1/A2/S1/S2 → BACKLOG §24; produced `tests/fuzz/kv_event_decoder_fuzz.cpp` |
| `audit-fix-prompts.md` | Self-contained fix prompts generated from the 2026-01-14 audit — the template `/adversarial-audit` follows for new findings |
| `investigation-289-routing-regression.md` → `investigation-may22-affinity-thrashing-reproduction.md` → `next-benchmark-checklist.md` | The affinity-thrashing investigation arc, in reading order. `next-benchmark-checklist.md` also documents the bench.sh flag gotchas `/benchmark` cites |
| `benchmark-tooling-review-2026-07-05.md` | Planning review of the benchmark tooling/methodology (bench.sh, bench-runner, 8xA100 guide + ecosystem): findings F1–F7 and the prioritized P0–P3 change plan, incl. the 50-prefix re-baseline campaign |
| `benchmark-validity-audit-2027-01-02.md` | Audit of whether the GPU A/B supports the claims made from it. The "round-robin" baseline was random, the prompts were mostly copies, and three repeats with the same sign counted as proof. Read it before quoting an October 2026 figure or designing a run | Record |
| `benchmark-accuracy-audit-2026-09-30.md`, `benchmark-accuracy-audit-2026-12-31.md` | Audits of whether the benchmark code measures what it claims. The second covers `bench.sh`, `bench-runner.sh`, the client and the parser, and found that 4–25% of the October 2026 requests had failed unnoticed |
| `investigations/` | Long-running investigation write-ups (one file per topic). **New investigations go here** — see the post-incident section of `/incident` for the expected structure |
| `http-controller-review.md`, `router-service-review.md` | Deep component reviews (point-in-time) |

## Conventions

- New investigation → `investigations/<topic>.md`; new audit report → `adversarial-audit-YYYY-MM-DD.md` or `invariant-audit-YYYY-MM-DD.md` (root).
- A dated record is never edited after the fact, with one exception: appending a clearly-marked verification/correction note (see the `*Corrected 2026-05-05*` trail in claude-context.md's Hard Rules, or the 2026-02-13 verification note in the 02-12 audit).
- If you add/remove/rename files under `src/`, update the Source Code Layout in `claude-context.md` in the same PR.
