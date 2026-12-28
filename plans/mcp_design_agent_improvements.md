# MCP improvements for agent-driven design tasks

> Design note, not user documentation. For how to set up and use the MCP server, see
> [Using the Gladius MCP server](../docs/mcp-server.md).

## Context

These findings come from one task: an additively manufactured AM4 CPU cooler with a lattice, a fan mount and
L-PBF constraints ([`gladius/examples/implicit/implicit_air_am4.3mf`](../gladius/examples/implicit/implicit_air_am4.3mf)). Modeling through
`set_program_snippet` worked well. Most of the extra effort went into **checking** the result.

The session used the installed MCP server (1.2.16) for modeling and a local `x64-release-debug` build for rendering.
Items marked *(source)* were confirmed by reading the current code, the others were only observed.

See also [MCP Snippet Tool Improvements](../docs/mcp_snippet_tool_improvements.md).

## Helper scripts the session wrote

The session wrote five throwaway Python helpers in its scratch directory. **They are not part of the
repository and are not meant to be:** they exist here only as evidence of which checks the agent
had to invent because MCP could not do them.

| Script | Purpose | Missing in MCP |
|--------|---------|----------------|
| `verify.py` | Re-implemented the implicit graph evaluator in numpy, sampled a voxel grid, checked connectivity, islands, overhangs, trapped voids, holes and clearances, counted flattened nodes | Geometry analysis, grid sampling, graph cost |
| `voids.py` | Located trapped powder pockets | Geometry analysis with locations |
| `slice.py` | Printed cross sections around a defect | Partly covered by `render_plane_intersection`, which the installed server did not offer |
| `thin.py` | Estimated material thinner than 0.6 mm | Wall thickness analysis |
| `mcp_call.py` | Drove a second, newer server over stdio because the installed one ignored camera and image size | Up-to-date server release |

The biggest risk was `verify.py`: a second evaluator can disagree with Gladius, so its results are only as good as
the re-implementation.

`evaluate_function` exists, but it is limited to 1000 samples per call. That suits spot checks, not a grid of
millions of points.

## Suggested new tools

### 1. `analyze_printability` (highest value)

Runs on the compute backend against the real model.

```json
{
  "build_direction": [0, 0, 1],
  "voxel_mm": 0.5,
  "max_overhang_deg": 45,
  "min_wall_mm": 0.6,
  "density_g_cm3": 2.67
}
```

Returns compact results, each defect with position and size:

- bounding box, volume, mass, surface area
- number of connected solids, loose fragments
- enclosed voids (trapped powder), with the build plate treated as closed
- islands and unsupported areas per layer
- regions below the minimum wall thickness
- optional output: an image with the defects highlighted

### 2. `check_regions`

Declarative assertions for interfaces, so an agent can re-run them after every change.

```json
{
  "checks": [
    {"name": "AM4 hole", "cylinder": {"from": [27, 45, 0], "to": [27, 45, 5.5], "radius": 2.0}, "expect": "empty"},
    {"name": "fan envelope", "box": {"min": [-12.5, -60, 41], "max": [12.5, 60, 161]}, "expect": "empty"},
    {"name": "coldplate", "box": {"min": [-19, -19, 0], "max": [19, 19, 6]}, "expect": "solid"}
  ]
}
```

### 3. `sample_field`

Writes a regular grid of any function output to a file (raw or `.npy`) and returns only the path and statistics.
It enables custom checks without a second evaluator.

### 4. `export_mesh`

STL or mesh 3MF at a given resolution. No export tool is registered in
[`MCPServer.cpp`](../gladius/src/mcp/MCPServer.cpp), although `DocumentLifecycleTool::exportDocument` can already
write STL *(source)*. Without it an agent cannot hand over a sliceable part.

### 5. Level set and build item editing

| Need | Today | Suggestion |
|------|-------|------------|
| Tight domain box | The template's ±400 mm box stays; `modify_levelset` changes only function and channel *(source)* | `modify_levelset` accepts `min_point`, `max_point` or `fit: true` |
| Part name | The result is still called "box template" | `set_build_item_metadata` |
| Extra build items | `create_levelset` adds one, and no tool removes it | `remove_build_item` |
| Clean start | `create_document` always loads the template | `create_document(template: "empty")` |

## Bugs and pitfalls to fix

| Priority | Problem | Effect | Suggestion |
|----------|---------|--------|------------|
| P1 | New functions get an ID assigned by lib3mf, not the ID in the snippet header. `Writer3mf::createMissingFunctions` calls `AddImplicitFunction()` *(source)* | `set_program_snippet` returned success, then validation failed with "Could not find resource with id 214". A fresh document and guessed IDs were needed | Remap callers to the assigned IDs and return the mapping, or keep the header IDs |
| P1 | The `set_program_snippet` response does not include the result of the 3MF sync *(source)* | Success is reported for a document that does not compile | Report sync errors in `failed` |
| P1 | A local named `e` or `pi` is read as the constant, because constants are resolved before variables *(source)* | Wrong geometry without any error | Let locals shadow constants, or reject the declaration |
| P1 | `field_of_view` and `background_color` are in the `render_with_camera` schema, but the renderer does not read them *(source)* | Framing by trial and error | Implement them or remove them from the schema |
| P2 | `get_model_bounding_box` returned 0 to 400 mm for a part of about 112 x 120 x 168 mm | No automatic framing or size check | Add a regression test with a translated level set |
| P2 | The first frames after `open_document` were black with the local build | Extra warm-up renders | Block until the pipeline is ready |
| P2 | `get_status` reports version 1.0.0 | An agent cannot tell which features exist | Report the real version and backend |

## Reducing tokens and round trips

- `set_program_snippet` echoes the whole program on every call. For this model that is many thousands of tokens per
  edit. Add `response: "summary" | "changed" | "full"`, with `summary` as default.
- Render tools inline base64 data and also write the file (about 170 KB per response). Add `inline_image: false`.
- `get_3mf_structure` exceeded the output limit (34 KB). Add filters such as `kind`, `ids` and `verbose: false`.
- Add `get_program_snippet(function_ids: [...])`.
- Add `render_views`: front, side, top and isometric in one contact sheet, auto-framed.
- Report the **flattened** node count of `main` in `set_program_snippet` and `validate_model`. The current
  `main_graph_nodes` statistic counts only the nodes in `main` itself *(source)*. The final model had 796 nodes,
  just under the point where preview performance degrades according to the modeling guide.

## Library additions

These were written by hand and are likely to be needed again:

| Function | Use |
|----------|-----|
| `tapered_capsule` | Organic branches and struts with a radius per end |
| `teardrop_hole`, `diamond_hole` | Self-supporting horizontal holes |
| `screw_boss_with_access` | Boss, clearance hole and screwdriver channel |
| `fan_mount_pattern` | 80, 92, 120 and 140 mm hole patterns |
| `am4_mount` | 90 x 54 mm hole pattern and bar |
| `text_sdf` | Lettering, instead of building "EOS" from rectangles |
| `self_supporting_lattice` | Graded wall lattice with a guaranteed wall angle |

A short "design for L-PBF" section in the modeling guide would also help: drain holes, supporting channels that cut
through lattices, and checking islands after every boolean cut.

## Already in the source, release needed

The current code solves some of the friction seen with the installed server:

- `set_program_snippet` applies all or nothing and returns `failed` and `skipped` lists.
- Comments inside snippets are stripped.
- `render_plane_intersection` provides cross sections and distance field views.

Shipping a new MCP release, and updating the authoring skill that still forbids comments in function bodies, is the
cheapest improvement.

## Recommended order

1. Fix the four P1 bugs and publish a release.
2. Add `analyze_printability` and `export_mesh`.
3. Add compact responses and `render_views`.
4. Add level set and build item editing.
5. Add `check_regions`, `sample_field` and the library functions.
