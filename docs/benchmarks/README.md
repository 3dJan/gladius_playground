# Benchmarks and measurements

Developer-facing measurement reports. Each describes how to run the benchmark, what it gates on,
and what was last measured. None of it is required reading to use Gladius.

| Report | What it measures |
| --- | --- |
| [Design Agent](design-agent.md) | The real native design agent run headlessly: task pass rate on deterministic geometry gates plus a separate visual judge, with token/cache/wall-time metrics |
| [WebGPU ray-march](webgpu-raymarch.md) | The headless WebGPU ray-march frame path (`src/webgpu/WebGPUComputeBackend.cpp`) |

Related measurement data lives with the feature that produced it, e.g.
[`specs/031-webgpu-raymarch-performance/`](../../specs/031-webgpu-raymarch-performance/)
(findings and results).

Agent runbooks that drive optimization work are in [`plans/`](../../plans/).
