<p align="center">
  <img src="docs/img/hero.jpg" alt="Gladius running in a WebGPU browser: a gyroid lattice sphere preview next to the Design Agent panel" width="1200">
</p>

<h1 align="center">Gladius</h1>

<p align="center">
  <strong>Design with functions, not polygons.</strong><br>
  An open-source authoring environment for the <strong>3MF Volumetric and Implicit extensions</strong> —<br>
  signed distance fields, lattices and volumetric colour, edited as a visible function graph and rendered on the GPU.
</p>

<p align="center">
  <a href="https://github.com/3MFConsortium/gladius/releases/latest">Download</a> ·
  <a href="docs/getting-started.md">Getting started</a> ·
  <a href="docs/README.md">Documentation</a> ·
  <a href="docs/building-linux.md">Build</a> ·
  <a href="release_notes.md">Release notes</a>
</p>

---

Most CAD tools store a shape as a mesh. Gladius keeps the **definition** of the shape: a
function that returns geometry (and colour) at any point in space. Nothing becomes triangles
until you export it. That makes hollow lattices, graded porosity, smooth blends and
field-driven colour ordinary edits instead of cleanup jobs — and it is exactly the data the
3MF Volumetric and Implicit extensions describe, so the file you save stays a model rather
than a mesh dump.

**What Gladius is:** a desktop application and a C++ library for authoring, previewing and
exporting implicit 3MF models — node graph, expression editor, GPU raymarched preview, and an
MCP server a coding agent can drive.

**What Gladius is not (yet):** a general mesh modeller, a slicer, or a finished commercial
product. It is under active development, provided as-is, and rough at the edges.

## Start here

| You want to… | Go to |
| --- | --- |
| **Run Gladius** — install a release, make a first model | [Getting started](docs/getting-started.md) |
| **Understand the model** — functions, level sets, build items | [Core concepts](docs/concepts.md) |
| **Learn the interface** — panels, preview, graph, slices | [Interface tour](docs/ui-tour.md) |
| **Skip the math** — 51 shipped primitives, lattices and mechanical parts | [Library catalog](docs/library-catalog.md) |
| **Get geometry out** — 3MF, STL, contours | [Formats and export](docs/formats-and-export.md) |
| **Build from source** — Linux, Windows, browser | [Build guides](docs/README.md#build-from-source) |
| **Contribute code** — layout, tasks, tests | [Developer onboarding](docs/developer_onboarding.md) |

## What you can do with it

<p align="center">
  <img src="docs/img/graph.jpg" alt="The Gladius model editor: the function graph of a gyroid sphere with its inputs, function calls and outputs" width="620">
  <img src="docs/img/preview.jpg" alt="A gyroid lattice sphere rendered by Gladius in a maximised preview" width="620">
</p>

| Area | What is there today |
| --- | --- |
| **Modeling** | Node graph and text expression editor for functions, primitives, CSG blending, transforms, and 51 reusable library entries — [catalog](docs/library-catalog.md) |
| **Lattices and fields** | Gyroid and other triply-periodic surfaces, repetition patterns, graded wall thickness, signed-distance and level-set workflows |
| **Volumetric data** | Colour and material properties defined as fields, not per-vertex attributes — see the [3MF Volumetric Extension reference](gladius/documentation/manuals/3MF%20Volumetric%20Extension.md) |
| **Preview** | GPU raymarched 3D preview with progressive refinement, slice and contour inspection, perspective and orthographic views |
| **Export** | 3MF round-trip with implicit and volumetric data, STL meshing (manifold dual contouring), contour exports; OpenVDB where enabled |
| **Automation** | C++ library core, headless mode, and an MCP server that lets an agent build and evaluate models — [Design Agent](docs/design-agent.md) and [MCP server setup](docs/mcp-server.md) |
| **Devices** | Desktop app for Windows and Linux, plus a WebGPU/WASM build that runs in the browser, phones included (see [compact / mobile layout](docs/building-web.md#compact--mobile-layout)) |

<p align="center">
  <img src="docs/img/compact.jpg" alt="Gladius in the compact layout on a small screen, the Design Agent workflow panel filling the main space" width="480">
</p>

## Install and run

### Windows 10/11, x64

Download the `.msi` from the [latest release](https://github.com/3MFConsortium/gladius/releases/latest),
run it, then start **Gladius** from the Start menu and choose **New Project**.

### Linux (Ubuntu / Debian, x64)

```bash
sudo apt install ./gladius-<version>-linux-x64.deb
gladius
```

Packages are on the [latest release](https://github.com/3MFConsortium/gladius/releases/latest)
page. A desktop build needs an **OpenCL 1.2** runtime: your GPU driver, or a CPU runtime such
as POCL for testing. The [Linux guide](docs/building-linux.md#2-choose-and-install-an-opencl-runtime)
lists the options and how to check them with `clinfo`.

### Browser (experimental)

There is no hosted demo to click yet — the browser build is built from source:

```bash
git clone --recurse-submodules https://github.com/3MFConsortium/gladius.git
cd gladius
source ~/emsdk/emsdk_env.sh
cmake --preset web-release
cmake --build --preset web-release
# open out/build/web-release/web/gladius.html in a WebGPU-capable browser
```

See [Building the WebGPU browser target](docs/building-web.md) for the limitations that come
with running in a browser.

### Platform support, honestly

| Platform | Status | Notes |
| --- | --- | --- |
| Windows 10/11 x64 | **Released** `.msi` | OpenCL + OpenGL desktop build |
| Ubuntu / Debian x64 | **Released** `.deb` | OpenCL + OpenGL desktop build |
| WebGPU browsers | **Experimental**, built from source | Reduced feature set, session-local files |
| Linux ARM64 | Cross-build preset only | Needs a matching target sysroot |
| macOS | **Not a release platform** | A native WebGPU build is used for development; no supported package |

## Build from source

Clone with submodules, pick the preset for your platform, and let vcpkg fetch dependencies:

```bash
git clone --recurse-submodules https://github.com/3MFConsortium/gladius.git
cd gladius
cmake --preset linux-releaseWithDebug        # or: web-release, x64-release-debug on Windows
cmake --build --preset linux-releaseWithDebug
```

| Platform | Toolchain | Guide |
| --- | --- | --- |
| Linux | Clang + Ninja + vcpkg, OpenCL runtime | [Building on Linux](docs/building-linux.md) |
| Windows | Visual Studio 2022 (MSVC v143) + Ninja + vcpkg | [Building on Windows](docs/building-windows.md) |
| Browser | Emscripten SDK + vcpkg | [Building for the web](docs/building-web.md) |
| Linux ARM64 | Cross-toolchain + target sysroot | [Linux ARM64 notes](docs/building-linux-arm64.md) |

In VS Code, **Build ALL (active preset)** and **Run Gladius Tests** do all of this with one
keystroke. The first vcpkg dependency pass is slow; the guides cover binary caching, IDE setup
and the usual failures.

## Known limitations

Gladius is provided as-is and will bite occasionally.

- Complex desktop compute jobs can trip the Windows display-driver (TDR) timeout — see
  [troubleshooting](docs/building-windows.md#gpu-hangs--tdr-timeout-detection-and-recovery).
- On multi-GPU systems Gladius may pick the first OpenCL device it finds rather than the
  discrete GPU.
- The browser build has no native file dialogs, no persistent filesystem, no MCP, and no
  OpenCL or OpenVDB — see [browser limitations](docs/building-web.md#browser-limitations).
- The UI is functional rather than pretty. Expect rough edges and frequent change.

## Contributing

Read the [code of conduct](CODE_OF_CONDUCT.md), then the
[developer onboarding](docs/developer_onboarding.md) guide. Pull requests that arrive with a
test that fails before the fix and passes after it are especially welcome.

## License

Gladius is available under the [BSD 2-Clause License](LICENSE).
