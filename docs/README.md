# Gladius documentation

Pick the lane that matches what you came here to do. The
[README](../README.md) is the short pitch; this hub is the table of contents.

## Use Gladius

Start at [Getting started](getting-started.md) — install, launch, first model.

| Topic | Page |
| --- | --- |
| How a Gladius model is put together (functions, level sets, build items, SDFs) | [Core concepts](concepts.md) |
| Which panel does what, camera and preview controls, layouts | [Interface tour](ui-tour.md) |
| Which file to save, what an export loses | [Formats and export](formats-and-export.md) |
| Ready-made primitives, TPMS lattices, CSG, modifiers | [Library function catalog](library_function_catalog.md) |
| AI-assisted design in-app | [Design Agent and MCP](design-agent.md) |
| Driving Gladius from an AI assistant over MCP — setup, transports, tools | [Using the MCP server](mcp-server.md) |
| The long-form modeling workflow with worked examples | [User guide](../gladius/documentation/manuals/user-guide.md) |
| The file format itself | [3MF Volumetric Extension reference](../gladius/documentation/manuals/3MF%20Volumetric%20Extension.md) |

## Install and run

Desktop releases are a **Windows x64 MSI** and a **Linux x64 DEB** on the
[latest release](https://github.com/3MFConsortium/gladius/releases/latest). The browser target
is built from source and experimental. macOS is not a release platform.

Step-by-step install and first-run instructions, including OpenCL runtime requirements, are in
[Getting started](getting-started.md#released-desktop-applications).

## Build from source

| Platform | Preset | Guide |
| --- | --- | --- |
| Linux (Debian 12, Ubuntu 22.04/24.04) | `linux-releaseWithDebug` | [Building on Linux](building-linux.md) |
| Windows 10/11 (MSVC v143) | `x64-release-debug` | [Building on Windows](building-windows.md) |
| WebGPU / Emscripten browser | `web-release` | [Building the WebGPU browser target](building-web.md) |
| Linux ARM64 (cross-compile) | `linux-arm64-webgpu-releaseWithDebug` | [Linux ARM64 notes](building-linux-arm64.md) |

Every guide has a **Quick build** section at the top; the rest is prerequisites, verification,
IDE setup and troubleshooting. vcpkg is a vendored submodule and fetches the C++ dependencies
automatically — the first pass is slow.

## Develop

- [Developer onboarding](developer_onboarding.md) — source layout, build tasks, running, CLI and
  MCP flags, testing, common change sites
- [Testing](testing.md) — test categories, presets, GPU gating
- [Using the MCP server](mcp-server.md) — connect an AI assistant to a running Gladius
- [Agent onboarding](agent_onboarding.md) — working on this repository with a coding agent
- [Web API credentials](web-api-credentials.md) — provider keys in the browser build

## Architecture

- [Rendering pipeline](architecture/rendering_pipeline.md)
- [Graph to OpenCL compilation](architecture/graph_to_opencl.md)
- [Model update pipeline](architecture/model_update_pipeline.md)
- [GPU access coordination](architecture/gpu_access_coordination.md)
- [Rendering workflow](../gladius/docs/architecture/rendering_workflow.md)
- [Async bounding box implementation](../gladius/ASYNC_BBOX_IMPLEMENTATION.md)

## Measurements and design notes

Not required reading to use Gladius, but they document what was measured and why decisions were
made:

- [Design Agent benchmark](design-agent-benchmark.md)
- [WebGPU raymarch benchmark](webgpu-raymarch-benchmark.md)
- [MCP snippet tool improvements](mcp_snippet_tool_improvements.md)
- [Agent optimization handoff](agent-optimization-handoff.md)
- [Gamepad model editor support](../plans/gamepad-model-editor-support.md)
