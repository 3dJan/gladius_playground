# Getting started

From installation to your first model. If you are evaluating Gladius, the
[README](../README.md) explains what the tool is for; if you want to understand the model
format, read [core concepts](concepts.md).

## Choose your platform

| Platform | What to use | Status |
| --- | --- | --- |
| Windows 10/11 x64 | Release MSI | Supported desktop release (OpenCL + OpenGL) |
| Ubuntu/Debian x64 | Release DEB | Supported desktop package (OpenCL + OpenGL) |
| WebGPU browser | Source-built `web-release` target | Experimental, reduced feature set |
| Linux ARM64 | Cross-build preset | Advanced setup, needs a target sysroot |
| macOS | Not supported | No release, no supported desktop path |

Desktop packages are on the [latest release](https://github.com/3MFConsortium/gladius/releases/latest).
There is no prebuilt browser package there, and no hosted browser demo to click.

## Released desktop applications

### Windows

1. Download the **Windows x64 MSI** from the release page.
2. Run the installer, then start **Gladius** from the Start menu.
3. Choose **New Project**, or open a `.3mf` file.

The GPU driver must provide **OpenCL 1.2 or later**. If a complex compute job makes the app
hang, see [Windows GPU hangs / TDR](building-windows.md#gpu-hangs--tdr-timeout-detection-and-recovery).

### Ubuntu / Debian (x64)

1. Download the **Linux x64 DEB** from the release page.
2. In the directory containing it:

```bash
sudo apt install ./gladius-<version>-linux-x64.deb
```

3. Launch it:

```bash
gladius
```

Install the OpenCL runtime from your GPU driver, or a CPU runtime such as POCL for testing.
The [Linux guide](building-linux.md#2-choose-and-install-an-opencl-runtime) lists the options
and how to confirm them with `clinfo`.

## Build and run from source

```bash
git clone --recurse-submodules https://github.com/3MFConsortium/gladius.git
cd gladius
cmake --preset linux-releaseWithDebug
cmake --build --preset linux-releaseWithDebug
./out/build/linux-releaseWithDebug/src/gladius
```

On Windows use `x64-release-debug` from a Developer Command Prompt (or VS Code); on the browser
target `web-release` with Emscripten activated. Each platform guide starts with the same short
**Quick build** block:

- [Linux](building-linux.md) — Clang + Ninja + vcpkg, OpenCL runtime choices
- [Windows](building-windows.md) — Visual Studio 2022 / MSVC v143 + Ninja + vcpkg
- [WebGPU browser](building-web.md) — Emscripten and the WebAssembly target
- [Linux ARM64](building-linux-arm64.md) — cross-compile notes

In VS Code, pick the CMake preset and use **Build ALL (active preset)**; the binary lands in
`gladius/out/build/<preset>/src/`.

### Browser target

```bash
source ~/emsdk/emsdk_env.sh
cd gladius
cmake --preset web-release
cmake --build --preset web-release
```

Open `out/build/web-release/web/gladius.html` in a WebGPU-capable browser. Serving the output
over HTTP is recommended (secure-context APIs, credential autofill). A browser build keeps files
in a session-local virtual filesystem: no native file dialogs, no persistence, no MCP, no
OpenCL or OpenVDB. Full list in [browser limitations](building-web.md#browser-limitations).

To open a model directly, pass it as a URL parameter:
`gladius.html?url=https%3A%2F%2Fexample.org%2Fmodel.3mf` — see
[opening a shared 3MF URL](building-web.md#opening-a-shared-3mf-url).

## Your first model

1. Choose **New Project**. The template loads a root function called `main`, a level set, a
   bounding-box domain mesh and a build item — the scaffold most examples assume.
2. In the Outline panel, add or edit a function (**Add function**). Define its shape in the
   **Code** tab or the **Graph** tab; they are two views of the same function.
3. Make sure a **level set** references that function, and that a **build item** references the
   level set. No level set, no visible geometry.
4. Orbit the **Preview**, then adjust the function or the level-set parameters. Numeric values
   should be parameters, so sliders stay live.
5. Save as 3MF, and export STL or 3MF mesh output when you need triangles — see
   [formats and export](formats-and-export.md).

A level set needs a domain mesh to know where to evaluate the function; the template's bounding
box is usually enough. Worked gyroid and lattice examples are in the
[user guide](../gladius/documentation/manuals/user-guide.md#practical-examples).

## Next steps

- [Interface tour](ui-tour.md) — what every panel and toolbar does
- [Core concepts](concepts.md) — why a model is a function, not a mesh
- [Library function catalog](library-catalog.md) — what you can call instead of writing math
- [Design Agent and MCP](design-agent.md) — AI-assisted modeling
- [Developer onboarding](developer_onboarding.md) — building and changing the code

## Troubleshooting

- **No OpenCL device:** [Linux](building-linux.md#opencl-device-not-found-at-runtime) or
  [Windows](building-windows.md#opencl-not-found-at-configure-time).
- **Missing third-party packages:** initialise and bootstrap the vcpkg submodule
  (`git submodule update --init --recursive`, then `vcpkg/bootstrap-vcpkg`).
- **`redefinition of 'ImVec2'` while building:** a stale precompiled header, not a code error —
  see [stale precompiled headers](developer_onboarding.md#stale-precompiled-headers).
- **Empty preview, no error:** check for a level set that references the function and a domain
  mesh ([core concepts](concepts.md)).
- **Browser startup or WebGPU errors:** read the on-page status message and the
  [WebGPU guide](building-web.md).
- **Something else:** search the [release notes](../release_notes.md) and open an issue
  upstream.
