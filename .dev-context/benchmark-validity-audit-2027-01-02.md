# Benchmark Validity Audit, 2027-01-02

**Question:** does the GPU benchmark measure the right things in the right way? The two earlier audits
(`benchmark-accuracy-audit-2026-09-30.md`, `benchmark-accuracy-audit-2026-12-31.md`) asked whether the code
does what it says. This one asks whether its A/B supports the claims made from it.

**Method:** reading the client, scripts, parser and server; the 74 raw arms of October 2026; a queueing and
cache simulation of 8 vLLM backends, fitted to those arms; and runs of the real scripts and client against
stand-in servers. Figures marked *(sim)* come from the simulation. It matches the fitted CodeLlama-13B rows
within about 10%, and the 50-prefix 13B rows badly, so read them as estimates.

## Verdict

The arithmetic is right and the two arms are treated alike. But the published figures answer an easier
question than the README claimed: they compare prefix routing with *random* routing, on traffic made of
repeats, at a load that depends on the result.

## Found

1. **The "round-robin" baseline is random.** The server maps `round_robin` to its random mode
   (`src/config_loader.cpp`), and the server logs of all 21 October arms say `random`. Random queues collide,
   so its P99 is far above that of a real round robin. First-token P99, 13B, 20 users, fitted set *(sim)*:
   random 2,361 ms, round robin 509–1,392 ms depending on how many counters take turns, least-loaded 760 ms.
   Most of the published P99 gain (up to −57%) is load balancing. Against a real round robin the simulation
   expects −1% to −15%. P50 and KV hit rate hardly depend on this.
2. **Nearly every request is a copy.** 97% of the requests in the 50-prefix set and 93% in the 16-prefix set
   had been sent before, byte for byte: 111 different prompts in 3,300 requests. A hit then leaves nothing
   to compute, where a real question after a shared prefix always does.
3. **All prefixes are equally popular.** That is the worst case for a cache without affinity. With Zipf 1
   popularity the P50 gain over least-loaded falls from about −88% to about −17% *(sim)*.
4. **Requests/s is not capacity.** Each user waits for a reply, then thinks for 1.25 s on average. So
   requests/s = users / (latency + 1.25 s), which gives all 74 arms within 0.4%. "+6–15% throughput" restates
   the latency. It also means that the faster arm carried more load, up to 15%, which works against its P99.
5. **Three repeats with the same sign are no evidence.** Without any difference that happens one time in
   four. The tool printed CONSISTENT for identical arms. All published P99 results against random routing
   pass the stricter rule below; so do −16% (fitted, 20 users) and +23% (50 prefixes) against least-loaded.
6. **The P99 alone decided.** It is the noisiest figure: its change scatters by 7% from repeat to repeat, the
   P50's by 2%, and the whole reply's by 1.1%. The last was not reported, and nor was any mean.
7. **Lost requests left the percentiles.** Up to 1% of them was accepted, which is as wide as the tail that
   the P99 describes: dropping the slowest 1% lowers the P99 by 14% (median arm). Requests cut off at the end
   were counted by the client, but never read by the parser.
8. **Smaller ones.** P99s of buckets with 10 samples. BETTER or WORSE for changes of 1%. Two alarms that
   could not fire (an outlier limit that three values can't exceed; a route consistency of 80% that no arm
   has reached). The same seed in every repeat. A warm-up of 2 users for 1 minute, which leaves most of 50
   prefixes cold. `--cpuset off`, which doesn't turn pinning off. Nothing that compared Ranvier with no router.

**Sound:** same prompts, flags and prefixes in both arms; the KV reset and the separate routing databases;
no effect of the arm order since the reset works; the timing of the first token; and the prefix arm paying
for its own tokenization.

## Changed

| Part | Now |
|---|---|
| Baseline | `least_loaded` by default. New `direct` arm: the client takes turns over the vLLM backends, without Ranvier. `round_robin` and `random` are labelled Random |
| Prompts | About 300 tokens in every shared-prefix request that no other request has (`--question-tokens`), and optional Zipf popularity (`--prefix-skew`) |
| Load | `--rate R`: an open loop with random start times, the same requests at the same times in both arms. Waiting for a free user counts as latency, and an arm with over 1% late requests gives no reliable verdict |
| Repeats | Each has its own seed, the same in both arms |
| Warm-up | 2 minutes at the run's own load |
| Figures | Mean TTFT, TTFT of large prefixes, whole-reply mean, P50, P95 and P99. Lost requests rank as the slowest |
| Verdict | At least 3 repeats, all the same way, and a mean change larger than noise makes it in 19 of 20 cases, with the larger of October's noise and the repeats' own. The other main metrics are judged beside the P99 |
| Suites | New default `headline`. The older suites keep their old workload and baseline, to compare with 2026 |

**How good the verdict is** (simulated, P99, three repeats, October's noise of 7%): a false "reliable" falls
from 25% to 3%; a true change of 10% is found 56% of the time, 15% 88%, 20% 98%. The noise of the new
workload is not known. At 10%, false ones are 8% and a true 15% is found 70% of the time.

## Checked

- **October's raw runs through the new parser:** every published median comes out the same.
- **The client, six 20-second arms against stand-in servers:** both arms get the same 260 prompts within
  7 ms of the same start times; all 225 questions after a shared prefix differ; another seed shares none;
  `direct` splits 87/87/87; an overloaded arm reports 73 late starts.
- **The scripts, with stand-ins for Docker, vLLM and the GPUs:** three repeats of two `headline` rows and of
  an older suite, from start to combined verdict.
- **Not checked:** anything on a GPU. The rates of the `headline` suite (20 and 3 requests/s) come from the
  simulation, so run one repeat first.

## Left open

- `least_loaded` only sees a node's own requests, a third of the load with three nodes. At low rates it is
  hardly better than random. `--ranvier-nodes 1` measures it at its best.
- Capacity: the highest rate at which each arm keeps its P99 under a limit.
- A server mode that really takes turns. Counters per core would behave almost like random.
- CodeLlama-13B needs 800 KiB of KV memory per token, six times as much as Llama-3.1-8B. Newer models share
  KV heads as Llama-3.1 does, so the 13B results, where the cache is always short, don't carry over to them.
- Other prefix-aware routers.

See BACKLOG §32.
