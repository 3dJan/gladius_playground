# Interface tour

The UI is dockable and resizable, so your layout will not look exactly like these screenshots.
The top bar toggles the window sets; the status bar always reports errors, warnings, the model
size in mm and the current frame rate.

<p align="center">
  <img src="img/hero.jpg" alt="Gladius default layout: preview on the left, Design Agent panel on the right" width="900">
</p>

## Top bar

| Control | What it does |
| --- | --- |
| ☰ | Application menu: new project, open, save, export, settings, quit |
| **Graph** | Outline + 3MF library + model editor set — the authoring view |
| **Preview** | The 3D viewport set |
| **AI** | The [Design Agent](design-agent.md) panel |
| **Slice** | Cross-section / slice inspection |
| ⛶ | Fullscreen |
| ⌨ | Shortcut overview |

The path shown at the top right is the document's location in the current session; on the
browser build it is a virtual path inside the browser's temporary filesystem.

## Outline

The tree of the project: parts and assemblies, functions, level sets, meshes, resources and
build items. This is where you add things — **Add Part**, **Add function**, level sets and
build items all start here. Visibility toggles per object. A level set that shows no geometry
is almost always missing its domain mesh or its function reference (see
[core concepts](concepts.md)).

## 3MF library

Reusable library entries: primitives, lattices, mechanical parts and your own saved functions,
each with a thumbnail. Drag an entry into the graph, or import it into the document. Library
contents are described in the [function catalog](library_function_catalog.md).

## Model editor — Graph and Code

The function you are editing, in two tabs over the same object.

<p align="center">
  <img src="img/graph.jpg" alt="Model editor showing the graph of a gyroid sphere: inputs, two function calls, outputs" width="900">
</p>

- **Graph** — nodes and typed wires. The red block is the input list, the green block the
  outputs (`color` as a vector, `shape` as a scalar), purple blocks are calls into other
  functions.
- **Code** — the text form of the same function.
- **Extract Function** — promote a selected subgraph to a reusable function.
- **Autolayout** — tidy a graph that was written programmatically.

## Preview

GPU raymarched preview, refined in progressively higher bands, which is why a complex model
appears blurry first and sharpens as it settles. The toolbar offers the preview target
(**Preview: Full Document** or a single object), projection, centering and settings;
the two floating buttons toggle centering and the world grid. The vertical strip at the right
edge is the slice/height marker.

<p align="center">
  <img src="img/preview.jpg" alt="A gyroid lattice sphere rendered large in the preview" width="900">
</p>

Camera: drag to orbit, wheel or pinch to dolly, two-finger pan on touch. The status bar shows
the measured model size; a second value is the frame rate.

**Realtime raymarch preview** is a per-preview setting. It is a good trade on a desktop GPU and
a bad one on a phone, so it defaults to off on a compact surface.

## Slice

Cross-section inspection of the model at a chosen height, with contour output. Useful for
checking wall thickness and internal channels that the preview hides.

## Design Agent

A five-phase workflow panel — Understand, Decompose, Explore, Develop, Validate — that shows
what the agent actually produced at each step, with measured evaluator results kept separate
from unverified agent claims. Runs can be paused and resumed between steps. Details in
[Design Agent and MCP](design-agent.md).

## Status bar

Errors and warnings, the model bounding size, frame rate and renderer information. Read the
warning text before hunting for a bug: an empty preview with a warning is usually a missing
level set, domain, or an OpenCL/WebGPU device problem.

## Layout: desktop and compact

Gladius detects a phone-sized or coarse-pointer surface and switches to a **compact** layout:
one window owns the main space, touch targets grow, keyboard-only chrome disappears, and the
Design Agent takes the main space. Force it with **Settings ▸ Appearance ▸ Layout mode**
(Auto / Desktop / Compact), or per run with `?layout=compact|desktop` (web) and
`GLADIUS_LAYOUT` (desktop).

<p align="center">
  <img src="img/compact.jpg" alt="Compact layout on a small screen" width="520">
</p>

A saved dock layout belongs to a surface, so switching profiles clears it.
