# Building the WebGPU browser target

The browser target is an additional Emscripten build. The native desktop and
native `linux-webgpu-releaseWithDebug` targets are unchanged.

## Prerequisites

Install and activate the Emscripten SDK, then ensure `EMSDK` points to the SDK
root. The preset uses the SDK's CMake toolchain directly. Python 3 is also
required at configure time to extract preview PNGs from the bundled 3MF files.

## Configure and build

From `gladius/`, configure the `web-release` preset and build the `gladius`
target. This is the full Gladius application source graph, not a standalone
WebGPU demo. The output is written to `out/build/web-release/web/` and includes
a self-contained `gladius.html` with the packaged runtime data.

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