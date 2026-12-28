# Plans, proposals and design notes

These are **not documentation** — they are working notes: briefs handed to coding agents,
proposals, concepts and measurement plans. Some are implemented, some are stale. If a note and
[the documentation](../docs/README.md) disagree, the documentation wins.

| Note | What it is | Status |
| --- | --- | --- |
| [backlog.md](backlog.md) | UX and feature wishlist (was `todos.md` at the repo root) | open |
| [design-agent-ui-consolidation.md](design-agent-ui-consolidation.md) | Brief: consolidate the agent panels into one dockable Design Agent panel | implemented |
| [design-agent-improvements.md](design-agent-improvements.md) | Open topics: usage statistics window, cheap/expensive model routing, caching | ideas |
| [Gladius Native Design Agent concept.md](Gladius%20Native%20Design%20Agent%20concept.md) | The native design-agent architecture concept | concept, partly implemented |
| [Improved Agent Loop.md](Improved%20Agent%20Loop.md) | Multi-agent hierarchical loop; extends the concept above | concept |
| [agent-optimization-handoff.md](agent-optimization-handoff.md) | Runbook for an agent validating optimizations against the benchmark | internal runbook |
| [cpu-cooler-benchmark.md](cpu-cooler-benchmark.md) | The AM4 CPU-cooler design task prompt used to exercise the agent | reference prompt |
| [library_function_catalog.md](library_function_catalog.md) | Proposed function catalog for a fuller implicit CAD library | proposal; 51 entries ship today |
| [mcp_design_agent_improvements.md](mcp_design_agent_improvements.md) | Findings from the CPU-cooler task; proposed printability/wall/void analysis tools | proposal |
| [mcp_snippet_tool_improvements.md](mcp_snippet_tool_improvements.md) | Proposed snippet-tool changes | proposal |
| [mcp_tool_set_improvements.md](mcp_tool_set_improvements.md) | Proposed tool-set reorganisation | outdated (30+ tools then, 44 now) |
| [mcp_implementation_summary.md](mcp_implementation_summary.md) | Session write-up of one round of tool-description changes | superseded |
| [web_api_keys.md](web_api_keys.md) | Origin prompt for browser credential handling | implemented |
| [webgpu-compute-backend-parity.md](webgpu-compute-backend-parity.md) | WebGPU compute parity with the OpenCL backend | in progress |
| [webgpu-slice-view.md](webgpu-slice-view.md) | Slice view parity on the WebGPU backend | in progress |
| [translucency-raymarching.md](translucency-raymarching.md) | Translucency in the ray-march renderers | implemented (both backends) |
| [gamepad-model-editor-support.md](gamepad-model-editor-support.md) | Gamepad input for the model editor | plan |
| [Integrating haptic feedback.md](Integrating haptic feedback.md) | Haptic feedback as design input — product inspiration | inspiration |
| [plan-strictDesktopVrWorkspaceSplit.prompt.md](plan-strictDesktopVrWorkspaceSplit.prompt.md) | Separate desktop and VR composition roots | plan |

Naming: prefer kebab-case file names, one brief per file, and a `Status:` line at the top so a
reader knows whether the note still reflects reality.
