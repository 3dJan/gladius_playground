# Using the Gladius MCP server

Gladius ships a **Model Context Protocol (MCP) server**, so an AI assistant that speaks MCP
(Copilot in VS Code, Claude, Cursor, and similar) can open a document, write geometry, change
parameters, render the result and report what it measured — while you watch the viewport.

Use it when the task is *about the model* rather than about the source code.

## What it is for

| Use case | Why MCP helps |
| --- | --- |
| **Parametric exploration** | "Make the lattice 20 % stiffer" → the agent changes parameters and re-renders, you compare |
| **Scripted geometry** | Function graphs are written as snippets; typing a gyroid-with-shell in one call beats wiring 30 nodes by hand |
| **Documentation and marketing shots** | `render_with_camera` / `render_to_file` produce repeatable views at a chosen size |
| **Model hygiene** | `validate_model`, `get_model_bounding_box`, `remove_unused_resources` for a quick check-up |
| **Library building** | Save a good function as a reusable entry, with thumbnail and metadata |
| **Headless automation** | Batch or CI runs with no window: `gladius --headless` exposes the same tools |
| **UI automation and testing** | `ui_dump_windows`, `ui_dump_items`, `ui_click`, `capture_screenshot` drive the real interface (desktop UI mode only) |

Set this up once; it is a few minutes on any platform.

## 1. Get the server binary

The server is the **`gladiusmcp`** executable, built alongside the app:

- **Released installers** — check whether `gladiusmcp` is included; the primary product is the
  GUI. If it is missing, build it (below) or use the app's own `--mcp-server` flag.
- **Built from source** — it is part of the normal build. Output path:
  `gladius/out/build/<preset>/src/gladiusmcp` (`.exe` on Windows).
  Build just it with the **Build gladiusmcp** VS Code task.

The MCP server is **not available in the WebAssembly browser build**.

## 2. Pick a transport

### stdio (recommended)

The assistant launches and owns the process. No ports, no manually started server, no stale
binaries. This is what the repository's `.vscode/mcp.json` uses:

```json
{
  "servers": {
    "gladius": {
      "type": "stdio",
      "command": "${workspaceFolder}/gladius/out/build/<preset>/src/gladiusmcp",
      "args": ["--mcp-stdio", "--headless"],
      "cwd": "${workspaceFolder}"
    }
  }
}
```

Adjust the path to your preset. Drop `--headless` if you want the agent's work visible in a
window; add `--compute-backend=webgpu` on builds without OpenCL.

### HTTP

Start it yourself, then point the client at it. Useful when you want a persistent, visible
session or several clients against one server.

```bash
gladiusmcp --mcp-server 8080          # UI visible, agent works in it
gladiusmcp --mcp-server 8080 --headless
curl http://localhost:8080/health     # confirm it is up
```

```json
{ "gladius-http": { "type": "http", "url": "http://localhost:8080/" } }
```

Three things people get bitten by:

1. **Use `localhost`, not `127.0.0.1`.** The server binds the loopback by name, which resolves
   to IPv6 on some systems — a `127.0.0.1` URL then fails to connect.
2. **JSON-RPC is `POST /`**, not `POST /mcp`. Only `initialize`, `tools/list` and `tools/call`
   are supported; other methods return `-32601`.
3. **A UI-mode server exits when you close its window.**

## 3. Check that it works

Ask the assistant (or `tools/call` directly) for `get_status`. It reports the Gladius version,
whether MCP is active, and `headless: true|false`. `headless: false` means the UI-only tools
(`ui_dump_windows`, `ui_dump_items`, `ui_click`, `capture_screenshot`) are available. If a
client claims the server is missing, confirm the binary path in your MCP config first — that is
the most common cause.

After rebuilding, kill the old process so the client relaunches the new binary: `gladiusmcp`
ignores `SIGTERM`, so use a forced kill (`kill -9`) on the running process.

## 4. The tools

Current server registers 44 tools; `tools/list` is authoritative and includes each tool's
argument schema.

| Group | Tools |
| --- | --- |
| Status and document | `get_status`, `create_document`, `open_document`, `save_document`, `save_document_as`, `get_3mf_structure`, `get_changes_since` |
| Authoring | `create_function_from_snippet`, `create_function_from_expression`, `set_function_snippet`, `get_function_snippet`, `set_program_snippet`, `get_program_snippet`, `create_image3d_function` |
| Structure | `create_levelset`, `modify_levelset`, `set_build_item_object`, `set_build_item_transform`, `set_parameter`, `remove_unused_resources` |
| Volumetric data | `create_volumetric_color`, `create_volumetric_property` |
| Library | `list_library`, `get_library_entry_info`, `import_library_entry`, `export_to_library`, `create_library_entry`, `set_library_metadata`, `delete_library_entry`, `browse_bin`, `restore_bin_entry`, `delete_bin_entry`, `empty_bin`, `generate_thumbnail` |
| Inspect and verify | `validate_model`, `evaluate_function`, `get_model_bounding_box`, `get_optimal_camera_position`, `render_plane_intersection` |
| Rendering | `render_with_camera`, `render_to_file` |
| UI automation | `ui_dump_windows`, `ui_dump_items`, `ui_click`, `capture_screenshot` |

### Two limits worth knowing

- **`evaluate_function` samples up to 1000 points per call.** Good for spot checks ("is this
  point inside?"), not for a voxel grid of millions. Ask for a render or a slice instead, and
  have the agent *look* rather than re-implement your model in a script.
- **A second evaluator can disagree with Gladius.** If an agent computes volume or wall
  thickness outside Gladius, treat it as an estimate. `validate_model` and the rendered views
  are the ground truth.

## 5. A first session

```text
Open gladius/examples/template.3mf, add a function that is a sphere of radius 8 mm
intersected with a gyroid lattice, put it in the level set, then render it from a
three-quarter view to lattice.png and tell me the model bounding box.
```

That exercises the whole loop: document, snippet, level set, render, verify. Expect the agent to
iterate — reading `get_function_snippet` back, fixing an error, re-rendering. Keep the `main`
function signature intact (`(vec3 color, float shape) main(vec3 pos)`), which is what the
template and the tooling assume; see [core concepts](concepts.md).

## 6. Troubleshooting

| Symptom | Likely cause |
| --- | --- |
| Client cannot connect (HTTP) | Server not started, wrong port, or `127.0.0.1` instead of `localhost` |
| Tools listed but every call fails | Client pointed at an older binary — rebuild and force-kill the process |
| `Method not found: -32601` | Calling something other than `initialize` / `tools/list` / `tools/call` |
| UI tools unavailable | Server is running `--headless`; restart without the flag |
| Server vanished mid-session | Its window was closed |
| No `gladiusmcp` in the install | Release package may not ship it — build from source |
| Web build | MCP is unavailable in the browser target ([limitations](building-web.md#browser-limitations)) |

## Related

- [Design Agent and MCP](design-agent.md) — the in-app agent that uses these same tools
- [Developer onboarding](developer_onboarding.md#connecting-an-agent-over-http) — MCP flags and
  client wiring from the developer side
- [MCP implementation (architecture)](../gladius/MCP_IMPLEMENTATION.md) — how the server is built
- [Agent onboarding](agent_onboarding.md) — coding agents working on this repository
