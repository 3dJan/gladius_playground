# Formats and export

Gladius edits **implicit 3MF**. Everything else is a conversion you opt into, and each
conversion loses something. This page says what is kept and what is not.

## 3MF (native, round-trip)

Save and open 3MF with the **Volumetric** and **Implicit** extensions: functions, level sets,
build items, transforms, and volumetric colour/material/property channels. This is the only
format that preserves a Gladius model as a definition, so keep it as your working format.

- Extensions follow the 3MF Consortium specifications — see the
  [Volumetric Extension reference](../gladius/documentation/manuals/3MF%20Volumetric%20Extension.md).
- A file written by Gladius stays editable by Gladius. Downstream tools that do not implement
  the extensions will see the mesh fallback, or nothing.
- Merging a 3MF into the current project keeps its functions and resources.

## STL (mesh export)

The implicit model is extracted to a triangle mesh at export time. Gladius ships dual-contouring
extractors, including a manifold variant
([`ManifoldDualContouringStlExporter`](../gladius/src/io/ManifoldDualContouringStlExporter.h))
that keeps the result watertight — which matters, because a lattice that self-intersects at the
extraction step produces a mesh a slicer will reject.

Expect:

- **Resolution you choose** — thin lattice struts need a finer extraction than a solid block.
- **No colour, no materials** — STL carries triangles only.
- **Long jobs** on big models; the desktop exporter can run on the GPU. Very long OpenCL jobs
  can trip the Windows [TDR timeout](building-windows.md#gpu-hangs--tdr-timeout-detection-and-recovery).

## 3MF mesh export

A geometry-only 3MF: the extracted mesh inside a 3MF container, for tools that read plain 3MF
but not the implicit extensions. Use this instead of STL when you want to keep the container,
metadata or multiple objects.

## Contours and slices

Contour/layer output for cross-section inspection and 2D downstream work, from the Slice view
and the export menu.

## VDB (VDB, where enabled)

Desktop builds configured with OpenVDB can import and work with VDB volume data
([`VdbImporter`](../gladius/src/io/VdbImporter.h)). VDB support is a build option, so it is not
guaranteed in every binary — the DEB/MSI release notes list what a given build includes. The
browser build has no OpenVDB.

## Image stacks

`FunctionFromImage3D` turns a stack of images into an implicit function. Gladius can export and
normalise image stacks for that workflow ([`ImageStackExporter`](../gladius/src/io/ImageStackExporter.h)).

## Viewport image export

Desktop builds and the WebGPU backend can render the current viewport to an image file at a
chosen size — handy for documentation and for agents that need to look at a result.

## Choosing

| Goal | Use |
| --- | --- |
| Keep the model editable, parametric, multi-material | **3MF with implicit/volumetric extensions** |
| Send to a slicer or a mesh-only tool | **3MF mesh export** or **STL** |
| Inspect internals, wall thickness | **Slice / contours** |
| Exchange volumes with a volume tool | **VDB** (desktop, if enabled) |
| Screenshots and docs | **Viewport image export** |

## Loss table

| Format | Shape | Parameters | Colour/material | Editable in Gladius |
| --- | --- | --- | --- | --- |
| 3MF + implicit/volumetric | ✅ definition | ✅ | ✅ fields | ✅ |
| 3MF mesh | ✅ triangles | ❌ | ❌ | as a mesh |
| STL | ✅ triangles | ❌ | ❌ | as a mesh |
| Contours | 2D per layer | ❌ | ❌ | no |
