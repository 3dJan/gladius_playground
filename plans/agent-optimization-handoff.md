# Agent Optimization Handoff
> **Internal runbook, not documentation.** Instructions for an agent validating design-agent
> optimizations on the benchmark machine. See
> [Design Agent benchmark](../docs/benchmarks/design-agent.md) for the benchmark itself.


Runbook for the agent that validates the enabled optimizations on the benchmark machine.

## Goal

Enable the remaining optimizations one at a time and keep only those that do not lower the
design-agent success rate. The primary gate is the number of passing benchmark tasks. Token,
cache and wall-time metrics are secondary evidence and must not be trusted from a single run.

## Before starting

- Get the branch or commit that contains the current optimizations. They are uncommitted in the
  authoring workspace on `designagent`; commit them or share the patch first.
- Keep the endpoint, model, limits and tool surface identical for every baseline/candidate pair:
  `qwen4-35b-a3b-ud-iq4_xs` at `http://127.0.0.1:47831/v1`, OpenAI wire format.
- Do not compare against the committed `baseline.json`: it was captured with a different model.
  Capture a fresh baseline on the benchmark machine.

## Benchmark protocol

Run from the build's `tests/unittests` directory:

```bash
GLADIUS_RUN_AGENT_BENCH=1 \
GLADIUS_AGENT_BENCH_ENDPOINT=http://127.0.0.1:47831/v1 \
GLADIUS_AGENT_BENCH_MODEL=qwen4-35b-a3b-ud-iq4_xs \
GLADIUS_AGENT_BENCH_API=openai \
GLADIUS_AGENT_BENCH_STREAM=1 \
GLADIUS_AGENT_BENCH_THINKING_TOKENS=1024 \
GLADIUS_AGENT_BENCH_MAX_TURNS=40 \
GLADIUS_AGENT_BENCH_OUTPUT=$RUN_DIR \
GLADIUS_USER_LIBRARY_DIR=$RUN_DIR/user-library \
./gladius_test --gtest_filter='DesignAgentBench*'
```

Then compare and profile:

```bash
python3 scripts/agent_bench_compare.py baseline/results.json candidate/results.json
python3 scripts/agent_bench_profile.py baseline candidate
```

One run per task is not enough. The local model is nondeterministic: in the last A/B the same
task flipped between pass and fail. Recommended sampling:

- 3 repeats per task for triage, using the fastest 3-task subset.
- 3 repeats on the full task set for the final candidate.
- Keep a candidate only if the pass rate does not drop on any task the baseline passes, and no
  task goes from consistently passing to consistently failing.
- Treat prompt-token and cache-hit differences as evidence only when they repeat; a single run
  can swing by 2x.

## Per-optimization loop

Enable exactly one optimization at a time, then:

1. Run the affected unit suites.
2. Run baseline and candidate repeats with the same environment.
3. Compare pass count first, then `totalPromptTokens`, `promptCacheHitRate`, `contextTax`,
   `cacheMissTurns`, `cacheRewindTurns`, `historyPrunes`, `failedToolCalls`, `truncatedTurns`,
   `emptyTurns`.
4. Keep only if the pass gate holds and the target metric improves. Otherwise revert or leave
   the flag off.

## Suggested order and checks

1. **Ephemeral live context** (`AgentLoop.cpp`, `ContextBuilder.cpp`).
   Pass the live block as the request tail (`appendLiveContext = true`) instead of appending it
   to `m_providerConversation`.
   Check: prompt tokens, `contextTax`, `cacheMissTurns`, `cacheRewindTurns`.
   This is the biggest expected win.

2. **Leaf context budget and payload cap** (`DesignOrchestrator.cpp`).
   Give leaf runs a default `maxContextTokens` derived from the model context.
   Check: `historyPrunes`, `prunedMessages`, pass count.

3. **Tool-result cap and duplicate-result stubs** (`AgentLoopTools.cpp`, `ContextBuilder.cpp`).
   Start with a high threshold and keep full data reachable through existing tools.
   Check: `largestToolResultBytes`, prompt tokens, failed tool calls.

4. **Snapshot revision cache** (`DesignOrchestrator.cpp`).
   Cache subtree, contract, renderability facts and function inventory until the document
   revision changes.
   Check: `contextBuildMs`, and that stale state does not surface as tool errors.

5. **HistoryCompactor summary placement/scheduling** (`HistoryCompactor.cpp`,
   `AgentLoop.cpp`).
   Check: `compactions`, `compactionFailures`, `cacheRewindTurns`, prompt tokens, pass count.

6. **HTTP connection reuse** (`HttpClient.cpp`).
   Expect a wall-time improvement only; no pass change.

7. **Visual-review gating and snapshot opt-in** (`DesignOrchestrator.cpp`).
   Check judge milliseconds and pass count.

## Tests to add or extend

- `HistoryCompactor_tests.cpp`: total input budget, image handling policy, failed compaction
  never fails the run, usage is accumulated, summary placement keeps the cached prefix stable.
- `AgentContextBuilder_tests.cpp`: ephemeral live context is excluded from
  `conversationMessages`, and the cache breakpoint stays on the append-only history.
- `AgentLoop_tests.cpp`: live-context blocks do not accumulate across turns; compaction is not
  on the critical path if it is made asynchronous.
- Stall-detector characterization: long reasoning text, huge JSON results with a shared prefix,
  no-progress churn, paraphrase cycle. Verdicts and reasons must match current behavior.

## Known pre-existing failures

Do not chase these; compare against the baseline failure list:

- `ContextBuilder.MaxPayloadBytes_*` (the test budget is below the static system prompt alone)
- `ContextBuilder.NoSummary_DropsPrunedMessagesWithoutReplacement`
- `AgentLoop.Run_ContinueUnlimited_LiftsRemainingLimits` (69 turns vs expected 70)

## Deliverables

- Repeated benchmark reports per enabled optimization.
- A final `agent_bench_compare.py` result with no pass-count drop.
- The list of flags that did not survive, left off.
