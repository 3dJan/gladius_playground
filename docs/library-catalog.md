# Library catalog

The **51 entries** below ship with Gladius and appear in the **3MF Library** panel, grouped by
category, each with a thumbnail. Import one instead of writing the math yourself, or start from
it and change the parameters.

Names below are the shipped file names — mixed case, e.g. `metric_nut` and `rotationX`.
That is what you see in the panel and what the library tools take as an entry name.

| Category | Entries | What is in it |
| --- | --- | --- |
| [primitives](#primitives) | 13 | Solid shapes: sphere, box, cylinder, cone and friends |
| [lattices](#lattices) | 6 | Triply-periodic and strut-based infill |
| [operations](#operations) | 8 | Reusable graph operations: transforms, symmetry, repetition, twist |
| [csg](#csg) | 5 | Boolean and blending operations |
| [mechanical](#mechanical) | 19 | Real parts and interfaces: threads, gears, hinges, brick-system elements |

## primitives

| Entry | Description |
| --- | --- |
| `sphere` | Sphere from a radius |
| `box` | Axis-aligned box |
| `rounded_box` | Box with filleted edges |
| `cylinder` | Cylinder along an axis |
| `cone` | Cone |
| `truncated_cone` | Cone with the tip cut off |
| `capsule` | Capsule / pill |
| `torus` | Torus |
| `capped_torus` | Torus with a filled cross-section |
| `ellipsoid` | Ellipsoid with three semi-axes |
| `hexagon` | Hexagonal prism |
| `triangular_prism` | Triangular prism |
| `diamond` | Octahedral diamond form |

## lattices

| Entry | Description |
| --- | --- |
| `gyroid` | Single-sheet gyroid TPMS |
| `double_walled_gyroid` | Gyroid with two walls, for stiffer shells |
| `honeycomb` | Honeycomb cell structure |
| `bcc_strut_lattice` | Body-centred cubic strut lattice |
| `simple_cubic_strut_lattice` | Simple cubic strut lattice |
| `octet_truss_lattice` | Octet truss |

## operations

| Entry | Description |
| --- | --- |
| `rotationX`, `rotationY`, `rotationZ` | Rotate the input field about one axis |
| `symmetryX`, `symmetryY`, `symmetryZ` | Mirror symmetry across one plane |
| `polar_repetition` | Repeat the input around a center |
| `twist` | Twist the input along an axis |

## csg

| Entry | Description |
| --- | --- |
| `union` | Boolean union (sharp) |
| `subtraction` | Boolean subtraction |
| `smooth_union` | Blended union |
| `smooth_union_quadratic` | Quadratic smooth blend |
| `union_with_color` | Union that also merges the colour field |

## mechanical

| Entry | Description |
| --- | --- |
| `iso_external_thread` | ISO metric external thread |
| `metric_nut` | Hex nut sized for metric thread |
| `socket_cap_screw` | Socket head cap screw |
| `involute_gear` | Involute spur gear |
| `hinge` | Two-leaf hinge |
| `hingemount_X` | Hinge mount |
| `helix_spring` | Compression spring |
| `tube` | Hollow tube |
| `brick_nm`, `brick_8mm_pitch_nm`, `brick_16mm_pitch_nm` | Brick elements in 8 mm and 16 mm stud pitches |
| `brick_stud`, `brick_socket_cutter` | Stud and its mating socket cutter |
| `plate_8mm_pitch_nm`, `plate_16mm_pitch_nm` | Plates in the two pitches |
| `tile_8mm_pitch_nm`, `tile_16mm_pitch_nm` | Tiles in the two pitches |
| `building_brick_fit_coupon` | Fit-test coupon for the brick system |
| `car_coupler_16mm_pitch` | Coupler compatible with the 16 mm brick system |

## Using an entry

- **In the app:** open the 3MF Library window (the **Graph** window set), pick a category, and
  drag the entry into the model editor or import it into the document.
- **Through MCP:** `list_library` to browse, `get_library_entry_info` for one entry,
  `import_library_entry` to place it, `generate_thumbnail` for previews.
- **Save your own:** `export_to_library` (or the panel action) turns a function into a reusable
  entry; `set_library_metadata` gives it a name, description and tags.

## Where entries live

- **Shipped library:** `<application directory>/library` — read-only. On the browser build the
  shipped entries are materialised into the user library at startup.
- **Your library:** `~/.local/share/gladius/library` (browser build: `/gladius/user-library`).
  Shipped entries are copied here on first use, which is what lets you edit or delete them.
- **Deleting is soft:** removed entries go to `<user library>/.bin`. Restore them with
  `browse_bin` / `restore_bin_entry`, or permanently with `delete_bin_entry` / `empty_bin`.

Descriptions here follow the shipped entry names and thumbnails; open an entry in the panel to
see its actual inputs and parameters.

## Not in this list

The catalog above is what ships. Planned functions — additional TPMS variants, chamfer and
stair-step booleans, more fasteners, array operations — are listed as a design note in
[plans/library_function_catalog.md](../plans/library_function_catalog.md), not as features you
can use today.

## See also

- [Core concepts](concepts.md) — functions, level sets, build items
- [Interface tour](ui-tour.md) — the 3MF Library panel
- [Formats and export](formats-and-export.md) — what a saved 3MF keeps
