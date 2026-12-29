# Design Agent and MCP

Gladius can be driven by a language model in two ways: the **Design Agent** inside the app, and
an **MCP server** that exposes Gladius as tools to an external agent (VS Code Copilot, Claude,
and friends). Both talk to the same document, so a human can watch an agent work in the
viewport.

## Design Agent (in-app)

Open it with **AI** in the top bar. It runs a five-phase workflow and shows what it produced at
each phase, in one dockable panel:

| Phase | Output you can check |
| --- | --- |
| **Understand** | Requirements, each marked required or optional |
| **Decompose** | The design structure the agent intends to build |
| **Explore** | Alternatives and system configurations, with real previews |
| **Develop** | Planning tasks and the geometry it wrote into the graph |
| **Validate** | Measured evaluator results — kept separate from unverified agent claims |

Practical notes:

- **A provider is required.** With nothing configured, the panel shows *No provider configured
  yet* and a **Setup Provider Wizard** button. Point it at any OpenAI-compatible endpoint,
  including a local one. Browser builds keep credentials in the browser session; see
  [web API credentials](web-api-credentials.md).
- **Prompt** — the composer takes long prompts and grows to ten lines; `Ctrl/Cmd+Enter` sends,
  plain `Enter` inserts a newline, and the maximize button opens a resizable prompt editor. On
  desktop you can drop a `.txt`/`.md` file onto the window to append it as instructions.
- **Images** — attach or paste an image as reference when the selected model reports vision
  support. If a provider's model listing omits modalities, Gladius asks the alternate listing
  protocol; you can also override vision per model.
- **Pause and resume** between agent steps, so you can inspect the graph before it continues.
- **Activity log / Developer diagnostics** are collapsed by default; open them when a run
  misbehaves. A run that ends without a result now says why instead of going quiet. The
  **Developer trace** copy contains the complete conversation on both sides (everything sent to
  the model and everything it answered) and the token cost split into new and cached input.

## MCP server

`gladiusmcp` serves Gladius as MCP tools: author functions and snippets, create level sets,
set build-item transforms, evaluate a function at points, render with a camera, validate the
model, manage the library, and export. The tool list is authoritative in
[MCP implementation](../gladius/MCP_IMPLEMENTATION.md).

```bash
gladiusmcp --mcp-server 8080      # HTTP transport, visible UI
gladiusmcp --mcp-stdio            # stdio transport, launched by the client
```

The repository's `.mcp.json` declares both. For HTTP, start the server yourself and verify it:

```bash
curl http://localhost:8080/health
```

Use `localhost`, not `127.0.0.1` — the server binds the IPv6 loopback. JSON-RPC is served on
`POST /` and supports `initialize`, `tools/list` and `tools/call`. A UI-mode server exits when
its window is closed; the stdio binary ignores `SIGTERM`, so force-kill it after a rebuild so
the client relaunches the new build.

Running Gladius headless (`gladius --headless`) is how the benchmark and CI drive the same
tools with no window.

## What an agent is good at here, and where it struggles

Modeling through snippets works well: an agent can write a gyroid-with-shell function in one
call and iterate on parameters quickly. The weak point is **verification** — checking that the
result is actually printable is still mostly manual, which is why the
[design notes](../plans/mcp_design_agent_improvements.md) propose dedicated analysis tools
(printability, wall thickness, trapped voids) rather than asking agents to re-implement the
evaluator in a script.

Honesty about capability: the agent produces plausible geometry fast, and it confidently claims
results it never measured. That is exactly why the panel separates measured evaluator output
from agent claims.

## Benchmarking the agent

The design-agent benchmark runs the real agent headlessly against a local model, then gates the
output on measured geometry (volume, spans, triangle count, fill fraction) plus a separate
visual judge. Tasks, verdict rule and how to run it: [Design Agent benchmark](benchmarks/design-agent.md).

## Further reading

- [Using the Gladius MCP server](mcp-server.md) — setup, transports, the 44 tools
- [Agent onboarding](agent_onboarding.md) — how coding agents work in this repository
- Design notes, not documentation: [MCP design agent improvements](../plans/mcp_design_agent_improvements.md),
  [MCP snippet tool improvements](../plans/mcp_snippet_tool_improvements.md)
