# Pikachu 1.1.2 and Pi

Pikachu 1.1.2 passed five of six tasks. Both Pi and 1.1.1 passed all six. This run gives no evidence of a task-completion gain. With a single scored attempt per task and large fluctuations in request latency, it also cannot establish a regression.

| Harness | Verified | Timeouts | Median seconds, all six | Median seconds, five shared passes | Input tokens on shared passes | Output tokens on shared passes |
|---|---:|---:|---:|---:|---:|---:|
| Pikachu 1.1.1 | 6/6 | 0 | 25.24 | 23.90 | 50,234 | 3,860 |
| Pikachu 1.1.2 | 5/6 | 1 | 83.91 | 32.95 | 66,840 | 4,603 |
| Pi 1.10.0 | 6/6 | 0 | 74.38 | 71.53 | 41,745 | 3,376 |

### Seconds by task

Every entry passed verification except the marked timeout.

| Task | Pikachu 1.1.1 | Pikachu 1.1.2 | Pi 1.10.0 |
|---|---:|---:|---:|
| rate_fix | 22.20 | 18.03 | 21.16 |
| lru_ttl | 39.35 | 150.01 (timeout) | 78.96 |
| refactor_statsapp | 26.58 | 134.87 | 138.15 |
| expr_eval | 54.75 | 139.31 | 77.23 |
| formula | 22.40 | 27.36 | 15.69 |
| mdtable | 23.90 | 32.95 | 71.53 |

The LRU timeout had just one logged request with 25 output tokens. The log cannot distinguish time waiting for the next response from tool time after that request. The candidate emitted one deadline hint on expr_eval, no stall hints and no summaries in the scored attempts. The five shared passes used about 60% more input tokens in 1.1.2 than Pi and 33% more than 1.1.1. To test the changes further, prioritize repeated long-running tasks and capture in-flight request and tool timings at timeout.

## Method

Six tasks from [tasks-hard](../glm-5.3-flash/tasks-hard/) ran on macOS with GPT-6.3-Astra and medium effort requested. Pikachu used its ChatGPT provider and Pi used its signed-in OpenAI provider. Each CLI used its own request implementation and tool set. The model ID was pinned. Provider scheduling, cache hits and sampling could differ.

Each attempt started in a fresh copy of the task with its README as the prompt. The verifier stayed outside the copy and ran offline after the agent exited or hit 150 seconds. A pass means the independent verifier succeeded, including at the time limit. Only 1.1.2 received the new soft deadline option. The runner disabled MCP and session persistence for both, and Pi extension, skill and prompt-template discovery. No verifier output was given to the model.

The [attempt log](runs.jsonl) contains 29 task attempts, including 10 with no model output and one invalid verifier run. It excludes preliminary sign-in checks. Use rows without an `excluded` field to reproduce the table. The first 1.1.1 and Pi batch alternated order. The candidate batch overlapped part of that batch. Both CLIs subsequently returned zero output on several tasks. These attempts were retried serially. One expression verifier used a fixed scratch path that the write restriction blocked. It now uses a unique file in TMPDIR, with unchanged assertions. The affected baseline attempt was discarded. Timeouts with partial output remain scored. Timing includes startup and network waits, excludes verification, and is descriptive only.

Input counts include cache reads and writes. Pi counts completed assistant message events and Pikachu counts request log rows. Incomplete calls at timeout may be missing. Counts are diagnostic, not a cost comparison. The candidate was built locally on release-1.1.2. During the run, logging for warming, missing usage and mid-session effort changes was refined. These cases were not used in the live one-shot comparison.

## Reproduce

Use a saved 1.1.1 binary from commit `ffbe7c3`, a release build of this branch and Pi 1.10.0 on PATH. This command consumes signed-in provider quota. It runs trusted local fixtures under macOS sandbox-exec with restricted writes. The CLIs can access the network and read local files, so use a disposable account for untrusted tasks.

```sh
python3 benchmarks/compare_pi.py --baseline /path/to/pikachu-1.1.1 --candidate build/pikachu --pi
```

## Offline context test

The [mock provider](../../tests/e2e/completions_test.py) replayed 26 commands and a final answer in a 49,152-token window. It rejected requests whose estimated input plus requested output exceeded that window. The configured output ceiling was 40,000 tokens. The same counts held with and without usage reports.

| Build | Accepted replies | Rejections | Summaries |
|---|---:|---:|---:|
| 1.1.1 | 27 | 8 | 8 |
| 1.1.2 | 27 | 0 | 2 |

```sh
python3 tests/e2e/completions_test.py /path/to/pikachu-1.1.1 --probe
python3 tests/e2e/completions_test.py build/pikachu --probe
```
