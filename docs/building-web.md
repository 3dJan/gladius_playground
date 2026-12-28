# Building the WebGPU browser target

> New here? [Getting started](getting-started.md) covers running a released build; the browser target is built from source.

The browser target is an additional Emscripten build. The native desktop and
native `linux-webgpu-releaseWithDebug` targets are unchanged.

## Quick build

Install and activate Emscripten, then run the following from the repository root:

```bash
source ~/emsdk/emsdk_env.sh
cd gladius
cmake --preset web-release
cmake --build --preset web-release
```

Open `out/build/web-release/web/gladius.html` in a WebGPU-capable browser. The output is a self-contained development page; serving it over HTTP is recommended for deployment. The first vcpkg build can take several minutes. See the sections below for dependency details and browser limitations.

## Prerequisites

Install the Emscripten SDK and activate it in every shell that configures or
builds the target:

```sh
source ~/emsdk/emsdk_env.sh
```

Sourcing the SDK script is required, not optional: it puts `emcc`/`em++` on
`PATH` and exports `EMSDK`, which the vcpkg toolchain uses to locate the
compiler. Prepending the SDK's `emscripten` directory to `PATH` alone is not
enough — `emcc` fails its own runtime assertions without `EMSDK`. Python 3 is
also required at configure time to extract preview PNGs from the bundled 3MF
files.

## Configure and build

The CMake presets live in `gladius/`, so run both commands from that directory:

```sh
cd gladius
cmake --preset web-release
cmake --build --preset web-release
```

This is the full Gladius application source graph, not a standalone WebGPU demo.
The output is written to `out/build/web-release/web/` and includes a
self-contained `gladius.html` with the packaged runtime data.

The first configure installs every dependency for the `wasm32-emscripten`
triplet through vcpkg, which takes several minutes.

## Dependency setup for wasm32

Everything below keeps the vendored `vcpkg` submodule untouched: fixes live in
an overlay triplet and in the repo-local overlay ports.

- **`gladius/vcpkg-triplets/wasm32-emscripten.cmake`** — an *overlay triplet*
  (passed as `VCPKG_OVERLAY_TRIPLETS`) that overrides vcpkg's community
  `wasm32-emscripten` triplet. Emscripten 7 ships a leaner libc++, so two ports
  fail to compile without forcing extra includes into every C++ translation
  unit: Clipper2 2.0.1 calls `std::back_inserter()` from `clipper.core.h`
  without `<iterator>`, and `imgui-node-editor`'s `crude_json.cpp` calls
  `std::terminate()` without `<exception>`. The same triplet adds `-fPIC`,
  because lib3mf links as `lib3mf.so` while its C dependencies (libzip, zlib,
  bzip2) build static archives that `wasm-ld` otherwise rejects inside the
  shared object with `recompile with -fPIC`.
- **One patch to the existing `lib3mf` overlay port** — the already-vendored
  port gains `fix-missing-time-include.patch`, which supplies a `<time.h>`
  include that its `NMR_Time.cpp` relies on transitively.
- **One new overlay port: `dawn`** — this is the only fix that cannot be made
  with triplet flags. `dawn::webgpu_dawn` compiles `share/dawn/src/webgpu.cpp`
  through Emscripten's own ports system (`--use-port=.../emdawnwebgpu.port.py`)
  at link time, so `VCPKG_C(XX)_FLAGS` never reach that translation unit.
  Emscripten 7's libc++ no longer pulls `<string>`, `<optional>` and
  `<algorithm>` in transitively, and `webgpu.cpp` uses `std::string`,
  `std::optional` and `std::find` without declaring them, so the link fails with
  `implicit instantiation of undefined template 'std::basic_string<char>'`.
  `gladius/vcpkg-overlay-ports/dawn/` is a copy of the upstream port plus
  `001-fix-missing-standard-includes.patch`, which adds those three includes.

The `web-release` preset also points `VCPKG_CHAINLOAD_TOOLCHAIN_FILE` at
vcpkg's own `scripts/toolchains/emscripten.cmake`. That wrapper includes
Emscripten's toolchain *and* forwards `VCPKG_C(XX)_FLAGS`, so the top-level
configure and the port builds share one flag set. Chainloading
`Emscripten.cmake` directly instead would leave the top-level project on the
host compiler, where vcpkg's 32-bit version guards reject every wasm package.

The generated page embeds the Wasm and virtual filesystem so it can be opened
directly from `file://` during development. Serving it over HTTP is still
recommended for deployment. WebGPU also requires a browser with WebGPU enabled
and a compatible adapter.

## Browser limitations

The browser build uses the real GLFW/ImGui application and WebGPU backend.
WebGPU adapter and device acquisition is asynchronous in the browser, and the
application defers compute-dependent UI setup until the device is ready.
The welcome screen lists the shipped example projects and offers a New Project
action that loads the embedded template. Shipped 3MF examples and the template
are packaged through CMRC and copied into the browser's virtual filesystem for
the existing path-based document loader. Their embedded preview PNGs are
packaged separately and decoded incrementally for the welcome-screen gallery,
without parsing full 3MF files on the browser thread. The web welcome screen
omits recent files and backups.

Use **Open Existing** or **File → Open** to choose a local `.3mf` with the
browser file picker. Dragging a local `.3mf` onto the Gladius canvas and opening
a shared URL (described below) remain available. Imported files are staged in
the session-local virtual filesystem. `Download 3MF` downloads the edited
Gladius project, including its graph and resources, as a new `.3mf` file.
Imported files keep their original filename when possible; new documents use
`gladius-model.3mf`.

Native file dialogs, desktop persistence, MCP, OpenCL, OpenVDB/NanoVDB, and
desktop packaging remain excluded. The virtual filesystem is not persistent
across page reloads, and browser Save As does not provide a custom filename
picker yet.

Design Agent API keys are deliberately not persisted by the browser build. A
provider is configured through a real HTML credential form so the browser or its
password manager can save and refill the key, and the key then lives only in Wasm
memory for that page load. See [Web API credentials](web-api-credentials.md) for the
credential model, the security boundary and the manual password-manager test plan.
Password managers only save and fill on secure contexts, so test this over
`http://localhost` or `https://`, not from `file://`.

## Compact / mobile layout

Gladius classifies the surface it is drawn on once per frame. A viewport area of
700 x 420 CSS pixels or smaller, or a shell that reports a coarse pointer
(`matchMedia('(pointer: coarse)')`), selects the **compact** profile; everything
else keeps the desktop layout. In compact mode the Design Agent panel owns the
whole main dock space, the preview, graph and slice views start hidden, and the
top bar carries one icon toggle per window - tapping a toggle swaps the window
that owns the main space instead of adding another docked pane. Frame padding,
item spacing, the scrollbar and the Design Agent controls grow to a 44 CSS pixel
touch floor, keyboard-only chrome such as the Shortcuts button is hidden, and the
panel keeps a small margin to the physical screen edge.

Input on a phone: one finger orbits the camera, two fingers pan, and pinching
dollies in and out. The page itself does not scroll or pinch-zoom over the canvas,
and rotating the device is debounced so the swapchain is recreated once instead of
per resize event.

Phone-class GPUs cannot keep the realtime raymarcher fed, so on a compact surface
an *unset* realtime mode resolves to **off** rather than *auto*; the preview still
renders progressively. Enabling realtime in the preview's *Realtime Raymarch*
menu stores a mode explicitly, and a stored mode always wins over the surface
default.

The layout can be forced: **Settings ▸ Appearance ▸ Layout mode** (Auto / Desktop /
Compact) is stored with the other settings, which on the web build means for the
rest of the session because the virtual filesystem is not persistent across
reloads. For a durable choice on the web use the `layout` query parameter -
`gladius.html?layout=compact` or `?layout=desktop` - which is also how the compact
layout is reviewed in a desktop browser at a small window size. A query parameter
or `GLADIUS_LAYOUT` environment value outranks the stored setting.
Switching profiles clears the stored dock layout, because a saved split belongs to
a surface that no longer exists.

## Opening a shared 3MF URL

The browser build can open a 3MF file during startup when the page URL contains
the `url` query parameter. For example:

`https://example.org/gladius.html?url=https%3A%2F%2Fmodels.example.org%2Fsample.3mf`

Encode the complete target URL as one query-parameter value. This is important
when the target URL contains its own query string or fragment, because characters
such as `&` and `#` otherwise become part of the Gladius page URL instead of the
download URL.

The target must be an HTTP(S) URL. Same-origin files work without additional
configuration. A file hosted on another origin must allow browser reads with an
appropriate `Access-Control-Allow-Origin` response header; this also applies to
the final response after redirects. Downloads are made without credentials, so
authenticated URLs and server-side proxying are not supported by this feature.

The URL pathname is used for the imported filename when possible, but it does not
need to end in `.3mf`; the downloaded bytes are validated when Gladius opens the
file. Download, HTTP, and CORS errors are shown in the browser, while invalid
3MF files use Gladius's normal loading/error UI. Dragging a local `.3mf` onto the
canvas remains available as a fallback.