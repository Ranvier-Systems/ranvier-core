# Benchmark Accuracy Audit, 2026-12-31

**Scope:** the path of a real-GPU benchmark, before the next campaign: `scripts/bench.sh`,
`bench-runner.sh`, `bench-archive.sh`, `bench-preflight.sh`, `docker-compose.benchmark-real.yml`,
`tests/integration/locustfile_real.py`, `prompt_loader.py`, `results_parser.py`. Follow-up to
`benchmark-accuracy-audit-2026-09-30.md`.

**Method:** three independent readings; the raw October 2026 runs that are attached to the releases; the
sources of vLLM 0.15.1 and Locust 2.24.0; and runs without GPUs (last section). Everything under "Found"
was reproduced or traced in the code.

## Verdict

The October comparisons keep their direction. Their figures do not all hold:

| Published as | Actually |
|---|---|
| Zero or 1–2% incomplete requests | 20–25% of requests failed on the 50-prefix set, 4–6% on the fitted set, counted as 2–6 ms answers |
| 1.3–2.1% timeouts on 13B, 50 prefixes | Prompts of 8,378 tokens for a context of 8,192; vLLM answered 400 |
| 13B KV hit rate | Lookups, with waiting requests counted again on every scheduling attempt (4–6 per prompt token) |
| `Xlarge Hit P50` N/A on six round-robin arms | 3–6 ms (failed requests), hidden by a 100 ms floor in the parser |
| Tokens per second | The average of each request's own rate, not throughput |

Corrected estimates per row: `docs/benchmarks/benchmark-results-current.md`, "Correction of December 2026".

## Found and fixed

### Ranvier

1. **Large requests on connections that vLLM had closed failed and were not repeated.** BACKLOG §31.

### Client (`locustfile_real.py`, `prompt_loader.py`)

2. Error events and replies that broke off counted as successes. They are now failures with a reason, and the
   run fails above 1%.
3. Prefix lengths were estimates, so some prompts were too long for the model. Prefixes are now measured with
   the backend's own `/tokenize` and cut to fit.
4. The client did not check that the servers run the routing mode the arm is named after, and could run with no
   backend registered. Both now stop the run.
5. With a prompt file each request was the last turn of a random line, sometimes ending with the assistant's
   reply. `--prompt-sampling replay` plays whole conversations; the other modes end with the user's turn.
6. New figures: output tokens per second over all requests, time per output token, share of prompt tokens cached.

### `bench.sh`

7. A vLLM backend that died during an arm went unnoticed. It now fails the arm, and each arm keeps its part of
   the vLLM logs.
8. The KV reset between arms was attempted while requests could still be running, and a refusal was only visible
   in vLLM's log, because the endpoint always answers 200. It now happens while Ranvier is down, and a refusal
   stops the run.
9. A run with one arm was always warmed up as the prefix arm, whatever routing mode the servers ran in.
10. `--dry-run`, `--help` and an unknown option could stop a running benchmark's processes. Cleanup is now set
    up only when a run starts, and a second run at the same time is refused.
11. Several options were accepted without effect or with any value (`--hash-strategy`, `--priority-queue`,
    `--duration`). Values are checked before anything starts, and `RANVIER_*` variables that the compose file
    does not pass on produce a warning.
12. The image under test was whatever `ranvier:latest` meant on that machine. `--image` names it, and the manifest
    records its id, tags and digest.
13. `--setup` reported success when an installation had failed.

### `bench-runner.sh`

14. Ctrl+C could lose the summary, and an interrupted run was retried.
15. `--resume` and `--skip` overwrote the aggregates without the earlier repeats. Finished runs are now remembered in
    `runner_state.tsv`.
16. After a start-up retry the failed attempt's directory voided the aggregate. Single-arm configs were never
    aggregated. `--suite all` ran each config once, without alternating the arms.

### `results_parser.py`

17. No verdict considered failed requests. Above 1% none is called reliable now, and the comparison shows Ranvier's
    own count next to the client's.
18. Only the workload was compared between runs. Differences in image, commit, vLLM version, hardware, procedure and
    routing settings are now listed too.
19. `compare` accepted arms marked `FAILED`; `aggregate` did when given the log instead of the directory; an empty log
    was printed as zeros.
20. `--metric` took any name and guessed the direction. Changes of more than 1000% were called artifacts without a
    direction. The summary's "prefix improvement" compared requests within one arm.

## Open

- Request order and think times are not seeded, so two arms send the same prompts in a different order.
- Locust's ramp-up is part of the measured time.
- Bucket names (large, xlarge) rest on estimated sizes: actual/estimated is 0.64–1.16 for CodeLlama and 0.52–0.89
  for Llama 3.
- `--prefix-ratio` applies only to the medium prompts of the `stress` distribution.
- With three repeats "reliable" means that all three agree. It is not a significance test.

## What was run

No GPU and no Ranvier build was available. The client ran against a fake node and a fake vLLM (seven scenarios).
`bench.sh` and `bench-runner.sh` ran against stand-ins for docker, curl, vLLM and nvidia-smi: 33 scenarios of
options, failures and signals, and 9 of suites, retries, resuming and interrupting. The parser ran on the raw
October runs: same figures as published, now marked not reliable. The first real run is still a test of the scripts.
