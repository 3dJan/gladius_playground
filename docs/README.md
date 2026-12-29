# Gladius documentation

Pick the lane that matches what you came here to do. The
[README](../README.md) is the short pitch; this hub is the table of contents.

## Use Gladius

Start at [Getting started](getting-started.md) — install, launch, first model.

| Topic | Page |
| --- | --- |
| How a Gladius model is put together (functions, level sets, build items, SDFs) | [Core concepts](concepts.md) |
| Which panel does what, camera and preview controls, layouts | [Interface tour](ui-tour.md) |
| The parts that ship: 51 primitives, lattices, operations, CSG and mechanical entries | [Library catalog](library-catalog.md) |
| Which file to save, what an export loses | [Formats and export](formats-and-export.md) |
| AI-assisted design inside the app | [Design Agent](design-agent.md) |
| Driving Gladius from an AI assistant over MCP — setup, transports, tools | [Using the MCP server](mcp-server.md) |
| Whether your provider API key is stored | [Are my API keys stored?](web-api-credentials.md) |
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
| Linux ARM64 (cross-compile, Steam Frame) | `linux-arm64-webgpu-releaseWithDebug` | [Cross-compiling for Steam Frame](building-linux-arm64.md) |

Every guide has a **Quick build** section at the top; the rest is prerequisites, verification,
IDE setup and troubleshooting. vcpkg is a vendored submodule and fetches the C++ dependencies
automatically — the first pass is slow.

## Develop

- [Developer onboarding](developer_onboarding.md) — source layout, build tasks, running, CLI and
  MCP flags, testing, common change sites
- [Testing](testing.md) — test categories, presets, GPU gating
- [Using the MCP server](mcp-server.md) — connect an assistant to a running Gladius
- [Agent onboarding](agent_onboarding.md) — working on this repository with a coding agent
- [Web API credentials model](architecture/web-api-credentials-model.md) — the browser credential
  boundary, persistence checks and the password-manager test plan

### Architecture

- [Rendering pipeline](architecture/rendering_pipeline.md)
- [Graph to OpenCL compilation](architecture/graph_to_opencl.md)
- [Model update pipeline](architecture/model_update_pipeline.md)
- [GPU access coordination](architecture/gpu_access_coordination.md)
- [Design Agent surface inspection](design_agent_surface_inspection.md) — evaluator signatures and
  the CPU/GPU comparison contract behind the thickness and probe tools
- [Rendering workflow](../gladius/docs/architecture/rendering_workflow.md)
- Implementation notes that live beside the code:
  [async bounding box](../gladius/ASYNC_BBOX_IMPLEMENTATION.md),
  [MCP server](../gladius/MCP_IMPLEMENTATION.md)

### Benchmarks

- [Design Agent](benchmarks/design-agent.md) — headless agent runs gated on measured geometry
- [WebGPU ray-march](benchmarks/webgpu-raymarch.md) — the ray-march frame path
- [Benchmarks index](benchmarks/README.md)

## Not documentation

[`plans/`](../plans/) holds briefs handed to coding agents, proposals, concepts and old session
write-ups. It is deliberately not part of the docs lanes: those files describe intentions and
history, not what the current build does. The [`specs/`](../specs/) folders are dated feature
artifacts kept as they were written.
