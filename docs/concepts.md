# Core concepts

Gladius models are **definitions**, not meshes. Everything you build is a function that is
evaluated where it is needed — for the preview, for a slice, or when you export. This page is
the mental model; the deeper treatment (with examples) is in the
[user guide](../gladius/documentation/manuals/user-guide.md).

## Implicit geometry and SDFs

An implicit shape is a function `f(x, y, z)` over space:

| Value | Meaning |
| --- | --- |
| `f < 0` | inside the object |
| `f = 0` | on the surface |
| `f > 0` | outside the object |

A **signed distance function** is the well-behaved case: `|f|` is the actual distance to the
nearest surface. A sphere of radius `r` is then

$$f(x,y,z) = \lVert(x,y,z)\rVert - r$$

Because membership is a test rather than a surface, combining shapes is arithmetic: `min` is a
union, `max` with a negation is an intersection, and blends of `min`/`max` give fillets and
chamfers without boolean cleanup. Offsets are `+d` / `-d`. Lattices are just functions that
already are surfaces — a gyroid is `sin`/`cos` terms of `x`, `y`, `z`.

Non-SDF functions work too, they just cost more care: features smaller than the sampling step
can disappear, and distance-based operations (fillets, shells) become approximate.

## The four things in every project

```mermaid
graph TD
    BI[Build item] --> LS[Level set]
    BI --> ME[Mesh object]
    LS --> FN[Function]
    LS --> DOM[Domain mesh]
    FN --> G[Node graph / expression]
    FN --> LIB[Library function]
    ME --> VOL[Volumetric properties]
    VOL --> FN
```

1. **Function** — the shape definition. Authored as a node graph or as text, with typed
   inputs (`pos` as `vec3`, scalars, vectors) and typed outputs. In the 3MF extensions these
   are `<implicitfunction>` / `<function>` resources.
2. **Level set** — "extract the surface `f = 0`". It binds a function and a **domain mesh**
   that says where the function may be evaluated, plus meshing intent such as minimum feature
   size. A level set always needs a domain: the function is only sampled inside it.
3. **Build item** — a level set or mesh placed, rotated and scaled on the build platform.
   This is where the manufacturing layout lives.
4. **Resources** — reusable meshes, images, materials, properties and functions.

The template project (`gladius/examples/template.3mf`) already contains a root function called
`main`, a level set, a bounding-box domain mesh and a build item. Start from it instead of an
empty document: most failures people hit come from a missing level set or domain, not from the
math.

### Why `main` matters

`main` is the entry point the tooling expects: `(vec3 color, float shape) main(vec3 pos)` returns
**both** the shape SDF and the colour at that point. Keep its signature intact when editing the
graph; the preview, exporter and Design Agent all rely on it.

## Functions as graphs, and as text

Every function can be authored two ways, and they are the same object:

- **Graph tab** — nodes and wires. Good for browsing, for library calls, and for showing
  someone how a shape is built.
- **Code tab** — a snippet in a small shading-like language. Fast to type, easy to diff, and
  how the MCP tools and the Design Agent write geometry.

Autolayout arranges a graph after scripted edits. Extract Function turns a selected subgraph
into a reusable function with its own parameters.

## Parameters

Numeric values in a graph are usually **parameters**, not literals. A parameter can be exposed
on a build item or listed in the file, so a model becomes a family: change one number, and the
preview, slices and export all follow. The parameter fast path re-uploads changed values to the
GPU without recompiling the evaluator, which is why dragging a slider stays interactive even on
a graph with hundreds of nodes. See
[model update pipeline](architecture/model_update_pipeline.md).

## Volumetric properties

Because the model is a function of position, **material and colour are too**. A volumetric
property binds a property (colour, density, a custom material id) to a function that returns
the value per point. That is what the 3MF Volumetric Extension encodes, and it is why a Gladius
export can carry a graded, multi-material part that a mesh cannot.

## Resolution, features, and where things go wrong

Implicit models are sampled, so the questions you should keep in mind are:

- **Domain** — is the evaluation domain big enough? Clipping shows up as a flat cut face.
- **Feature size** — a lattice cell thinner than the extraction step is dropped or pinched.
- **Bounds cost** — computing the true bounding box of an arbitrary field is expensive; Gladius
  probes it progressively, so a large model may take a moment before the camera settles. See
  [async bounding box implementation](../gladius/ASYNC_BBOX_IMPLEMENTATION.md).
- **Graph cost** — the evaluator is generated from your graph. Deep recursion and thousands of
  repeated nodes cost GPU time; library functions and parameters usually beat copy-pasted
  subgraphs.

## Where to read next

- [Interface tour](ui-tour.md) — which panel does what
- [Library function catalog](library_function_catalog.md) — primitives, TPMS lattices, CSG, modifiers
- [User guide](../gladius/documentation/manuals/user-guide.md) — worked examples
- [3MF Volumetric Extension](../gladius/documentation/manuals/3MF%20Volumetric%20Extension.md) — the format itself
