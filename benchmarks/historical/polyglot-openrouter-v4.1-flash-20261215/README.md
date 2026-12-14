# Benchmark: Capstan vs OpenCode — DeepSeek V4.1 Flash (OpenRouter)

**Date:** 2026-12-15
**Model:** `deepseek/deepseek-v4.1-flash` (medium reasoning, via OpenRouter)
**Comparison ID:** `deepseek-v4.1-flash-openrouter`
**Corpus:** [Aider-AI/polyglot-benchmark](https://github.com/Aider-AI/polyglot-benchmark) @ `7e0611e`
**Suite:** `mini-v2` (12 tasks, 6 languages)
**Timeout:** 240s agent
**Repetitions:** 3 (interleaved: Capstan r1 → OpenCode r1 → OpenCode r2 → Capstan r2 → Capstan r3 → OpenCode r3)
**OpenCode version:** 1.18.33

## Score

| Run | Capstan | OpenCode |
|-----|---------|----------|
| **r1** | **12/12** | **12/12** |
| **r2** | **12/12** | **12/12** |
| **r3** | **12/12** | **12/12** |
| **Total** | **36/36 (100%)** | **36/36 (100%)** |

Both agents solved every task in every repetition. No timeouts or agent errors.

## Aggregate metrics (3 runs × 12 tasks)

| Metric | Capstan | OpenCode |
|---|---:|---:|
| Score | **36/36** | 36/36 |
| Total task wall time | **665.5s** | 845.8s |
| Median task wall time | **15.6s** | 16.8s |
| Total local CPU time | **129.1s** | 430.6s |
| Peak main-process RSS | **52.2 MiB** | 3215.3 MiB |

Capstan used ~3.3× less aggregate local CPU and ~62× less peak main-process
RSS, with ~21% lower aggregate wall time. OpenCode's r1 total is inflated by a
cold-start outlier on `cpp/clock` (101.2s vs its usual ~15s); excluding it,
wall-time parity is even closer.

## Per-task wall time (seconds)

| Task | Cap r1 | OC r1 | Cap r2 | OC r2 | Cap r3 | OC r3 |
|------|-------:|------:|-------:|------:|-------:|------:|
| cpp/clock | 14.7 | 101.2 | 15.6 | 17.6 | 15.1 | 13.7 |
| cpp/grade-school | 12.2 | 14.7 | 16.5 | 18.7 | 14.0 | 18.3 |
| go/protein-translation | 12.0 | 11.9 | 10.4 | 10.9 | 10.8 | 10.3 |
| go/transpose | 9.2 | 22.0 | 20.5 | 9.7 | 18.0 | 32.4 |
| java/phone-number | 18.0 | 15.9 | 18.9 | 15.8 | 18.7 | 13.7 |
| java/series | 14.2 | 15.4 | 15.9 | 15.1 | 15.7 | 16.7 |
| javascript/promises | 56.6 | 67.3 | 31.2 | 33.0 | 62.7 | 55.1 |
| javascript/triangle | 17.0 | 16.8 | 23.6 | 48.2 | 27.5 | 45.8 |
| python/pov | 10.0 | 38.2 | 12.1 | 18.5 | 12.0 | 10.8 |
| python/forth | 17.5 | 25.2 | 23.8 | 17.4 | 24.1 | 14.4 |
| rust/acronym | 18.8 | 14.4 | 15.2 | 17.4 | 12.6 | 17.4 |
| rust/word-count | 10.3 | 11.3 | 8.8 | 10.9 | 11.4 | 9.6 |

## Capstan trace telemetry

`analyze_traces.py` over all six directories: 36/36 complete traces, full
metrics coverage, 0 partial/corrupt/inconsistent traces. Model time dominates
(e.g. `python/forth`: 19.5s model of 21.6s total); tool time is 0.2–26.0s per
task. ~5–12 model requests and 4–11 tool calls per task. Overlap metrics: N/A
(runtime totals not emitted in this build).

## Notes

- The first OpenCode r1 attempt was killed by a shell wrapper timeout during
  its first task; that partial run was discarded and the full suite rerun in a
  fresh directory (harness rules forbid reusing partial output).
- The harness samples only the primary agent PID every 50 ms, excluding child
  compilers, test runners, and tool processes.
- Results are workload-, provider-, model-, and machine-specific.