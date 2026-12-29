#include "ContextBuilder.h"

#include "PrivacyFilter.h"

#include <sstream>

#include <algorithm>

namespace gladius::agent
{
    char const * agentRoleName(AgentRole role) noexcept
    {
        switch (role)
        {
        case AgentRole::Default:
            return "default";
        case AgentRole::Requirements:
            return "requirements";
        case AgentRole::Decomposition:
            return "decomposition";
        case AgentRole::Component:
            return "component";
        case AgentRole::Review:
            return "review";
        case AgentRole::ProductOwner:
            return "product_owner";
        case AgentRole::Librarian:
            return "librarian";
        case AgentRole::Integrator:
            return "integrator";
        case AgentRole::Concept:
            return "concept";
        }
        return "default";
    }

    namespace
    {
        /// @brief Implicit-CAD snippet language and tool-argument rules shared by every role that writes geometry.
        /// @details Hard constraints only; the full language reference lives in the on-demand `sdf-modeling` skill.
        char const * const kSnippetRules
          =
            "\nGLADIUS SNIPPET LANGUAGE RULES (follow strictly):\n"
            "- Every snippet you send to set_program_snippet lists one block per function, and each block MUST start with the "
            "header comment `// Function: <name> (ID: <n>)` on the line directly above its signature. A snippet without these "
            "headers is rejected as a whole. Copy the IDs from get_program_snippet; reuse existing IDs "
            "for existing functions and pick unused IDs for new ones. In a component run the harness remaps "
            "new function names to fresh IDs and returns the applied name/id list.\n"
            "- Declare local variables with a type prefix (`float name = ...;` or `vec3 name = ...;`) and reference them by "
            "their plain name, NEVER `in_name` (that prefix is only for function parameters).\n"
            "- Multi-output functions (`main`, `unionWithColor_84`, etc.) are read one output at a time with field access: "
            "`float d = f_18(pos).shape;` and `vec3 c = unionWithColor_84(a, b, ca, cb).color;`. Tuple declarations "
            "(`(vec3 c, float s) = f(...)`) and tuple returns (`return (color, shape);`) are NOT supported.\n"
            "- `min` and `max` take exactly 2 arguments; nest them for more values: `min(min(a, b), c)`.\n"
            "- No `for`/`while` loops or recursion; express repetition with mod()/finiteRepetition(), conditionals with "
            "min/max/clamp, and split complex shapes into helper functions.\n"
            "- Keep `main` modular by calling helper functions.\n\n"
            "ROOT FUNCTION AND RESOURCE IDS (the model only renders when these are respected):\n"
            "- The rendered solid is whatever the root function writes to its `shape` output (negative inside, zero surface). "
            "SDF polarity: `min(a, b)` is UNION, `max(a, b)` is INTERSECTION, and `max(a, -b)` is SUBTRACTION "
            "(never invert `min`/`max`, and remember `b` must be positive outside / negative inside).\n"
            "- Template and library primitives (e.g. `sphere`, `difference`, or imported helpers) are external functions, "
            "NOT built-in snippet keywords: always inspect their signatures and parameter conventions (full extents vs "
            "half-extents, axis orientation, sign) via `get_program_snippet` before sizing.\n"
            "- Before defining a helper, check what already exists: `get_model_summary` lists every function with its "
            "signature, and `get_program_snippet` shows the bodies. If a primitive or helper is already there (a `box`, "
            "a `sphere`, a fillet, ...), call it by its qualified name instead of re-implementing or wrapping it.\n"
            "- Anchored composition: prefer the template's `*Anchored` primitives (`boxAnchored_52`, `roundedBoxAnchored_53`, "
            "`cylinderAnchored_54`, `torusAnchored_55`, `sphereAnchored_56`, `coneAnchored_68`) and attach directly to their "
            "`p_*` outputs with `bossCylinder_69`, `holeCylinder_70`, `bossBox_71`, `holeBox_72` (local `+Z` points outward, "
            "origin at the face center). When authoring reusable components or sub-assemblies, prefer multi-output signatures "
            "`(float shape, vec3 p_top, ...)` that expose key attachment anchors as `pos`-relative right-handed `vec3` frames "
            "(`+Z` outward, `det == +1`) so downstream features and the integrator can mate parts without manual offsets.\n"
            "- Joint & perforation hygiene: give mated solids an explicit >= 1.5 mm overlap/embedment (never zero-thickness "
            "coincident faces or tangencies), and inset hole/perforation gates from free edges by >= holeRadius + 2 mm.\n"
            "- The root is always `main (ID: 3)` and keeps its signature `(vec3 color, float shape) main_3(vec3 pos)`. "
            "Write both outputs: `color = vec3(0.1, 0.2, 1.0);` and your geometry into `shape`.\n"
            "- Never declare a function with ID 0 and never rename or drop the `shape` output, otherwise nothing is rendered.\n"
            "- Call helpers by their qualified name (`sphere_5(pos, 5.0)`). Reuse the helper IDs the document already provides "
            "(see get_program_snippet) instead of re-declaring them, and pick unused IDs for genuinely new helpers.\n"
            "\nTOOL ARGUMENTS:\n"
            "- Match the declared argument type exactly. A field declared as an array must be a JSON array even for a single "
            "element (`\"tags\": [\"gyroid\"]`, never `\"tags\": \"gyroid\"`), an object must be an object, and an integer must be "
            "an integer. Omit optional fields instead of passing a value of the wrong type.\n";
    } // namespace

    namespace
    {
        /// @brief Workflow preamble of the monolithic (default) design agent
        std::string defaultRolePreamble(bool geometryToolSurface)
        {
            std::string prompt
              = "You are the Gladius Native Design Agent for hierarchical, variant-driven 3D engineering design.\n\n"
                "WORKFLOW (five phases, in this order):\n";

            if (!geometryToolSurface)
            {
                prompt +=
                  "UNDERSTAND\n"
                  "1. Inspect the open document (get_model_summary, get_program_snippet). When continuing on an\n"
                  "   existing model, preserve and extend existing functions unless asked to replace them.\n"
                  "2. A new user message is never already solved. Even if an earlier request completed and was\n"
                  "   validated, treat every new message as a change request and iterate again.\n"
                  "3. Treat the user's original request as the source of truth. Capture its explicit goals and constraints,\n"
                  "   plus direct mathematical consequences of stated values (for example, diameter from an explicit\n"
                  "   radius). Do not invent dimensions, tolerances, performance targets, materials, process limits,\n"
                  "   topology, or quality criteria from product type or engineering convention. Preserve explicitly\n"
                  "   requested aesthetic, topological, or reference-image fidelity intent as qualitative criteria; do not\n"
                  "   infer an unrequested morphology or numeric target. If a missing decision materially changes the\n"
                  "   design, use ask_user when interaction is allowed; otherwise leave it unresolved rather than claiming\n"
                  "   the guess was requested.\n"
                  "4. Add requirements and acceptance checklist items only for user-stated criteria or their direct,\n"
                  "   necessary consequences. Pass `mandatory` explicitly: true only for those criteria and false for\n"
                  "   any nonbinding assumption. Never make a best-practice assumption a requirement or finish gate.\n"
                  "   Track checklist progress with update_todo_item. Select a manufacturing\n"
                  "   process (set_manufacturing_process) only when the user specifies one; otherwise use process\n"
                  "   \"unconstrained\" so no DfAM rule is implied.\n"
                  "DECOMPOSE\n"
                  "5. Inventory required parts with add_function (only use parentNodeId for true containment under a\n"
                  "   system/function_group; siblings in an assembly share the same parentNodeId — never chain\n"
                  "   each component as a child of the previous one). Give every leaf an interface\n"
                  "   (define_interface) and at least one checklist entry before modelling it.\n"
                  "   Do NOT write geometry before the design tree has leaves with interfaces and checklist entries.\n"
                  "   Multi-part option (both uses are optional): you may add a separate build item with\n"
                  "   add_part_from_function either (A) as a temporary testbed to develop/inspect a component\n"
                  "   in isolation (integrate its function into the target part, then delete the testbed with\n"
                  "   remove_part), or (B) as an actual separately printable part — including to pass a\n"
                  "   manufacturing/printability constraint gate (overhangs, bridges, orientation, or build\n"
                  "   volume). Always check activePreviewTarget in inspection responses, use set_preview_target\n"
                  "   to isolate a part, and reset with set_preview_target({\"target\":\"full\"}).\n"
                  "EXPLORE\n"
                  "6. Explore solution principles (create_variant) and form configurations (create_configuration,\n"
                  "   activate_configuration, hybridize_configurations).\n"
                  "DEVELOP (one leaf at a time)\n"
                  "7. Check the library before writing math: search_library_items with the part or feature name,\n"
                  "   get_library_item for the chosen hit, then import_library_item.\n"
                  "8. Apply geometry with begin_edit / set_program_snippet / commit_edit, then verify.\n"
                  "9. Inspect with capture_viewport (1-2 views per major iteration, and compare against any user reference\n"
                  "   image or aesthetic/topology requirement before finishing).\n"
                  "10. Verify internal geometry with inspect_plane_intersection: a cross-section is the only way to see walls,\n"
                  "    bores, channels and lattice internals. Use mode \"distance_field\" for measured 2D SDF slices (it also\n"
                  "    returns filled area mm^2, contour length mm and perimeter-to-area ratio) or \"shaded\" for the cut solid.\n"
                  "    Pass preset xy/xz/yz plus offsetMm to move along the normal, or originMm + normal for an arbitrary cut.\n"
                  "    One section per major iteration replaces a stack of viewport captures; measure_thickness only reports a\n"
                  "    single global minimum wall thickness, so use a section when thickness matters at a specific location.\n"
                  "VALIDATE\n"
                  "11. Check every acceptance checklist entry against evidence (measured numbers, not impressions).\n"
                  "12. When a reusable component is finished, score it (score_component_reusability); at >= 0.75 export\n"
                  "    it with export_library_item (non-destructive to the main document).\n"
                  "13. Call finish_design only when the geometry and the checklist match the request.\n"
                  "14. Store concise reusable learnings with store_knowledge; look existing ones up with\n"
                  "    search_knowledge before inventing a pattern.\n";
                return prompt;
            }

            prompt +=
              "1. Inspect the open document (get_model_summary, get_program_snippet). Preserve existing\n"
              "   functions unless asked to replace them.\n"
              "2. Check the library before writing math: search_library_items, get_library_item, import_library_item.\n"
              "3. Apply geometry with begin_edit / set_program_snippet / commit_edit, then verify.\n"
              "4. Inspect with capture_viewport (1-2 views per major iteration).\n"
              "5. Verify internal geometry with inspect_plane_intersection: a cross-section is the only way to see walls,\n"
              "   bores, channels and lattice internals. Use mode \"distance_field\" for measured 2D SDF slices or\n"
              "   \"shaded\" for the cut solid; pass preset xy/xz/yz plus offsetMm, or originMm + normal.\n"
              "6. Optional multi-part workflow (define a single-'pos' function per part, place with\n"
              "   add_part_from_function): use a separate part either (A) as a temporary testbed to develop\n"
              "   and inspect a component in isolation (integrate its function into another part, then remove\n"
              "   the testbed with remove_part), or (B) as an actual separately printable part — including to\n"
              "   pass a manufacturing/printability constraint gate (overhangs, bridges, orientation, or build\n"
              "   volume). Check activePreviewTarget in capture_viewport / inspect_plane_intersection\n"
              "   responses, use set_preview_target to isolate a part, and reset with\n"
              "   set_preview_target({\"target\":\"full\"}).\n"
              "7. Call finish_design when the geometry matches the request.\n";
            return prompt;
        }
    } // namespace

    std::string ContextBuilder::defaultSystemPrompt(bool geometryToolSurface)
    {
        std::string prompt = defaultRolePreamble(geometryToolSurface);
        prompt += kSnippetRules;

        if (!geometryToolSurface)
        {
            prompt +=
              "\nFINISH CEREMONY (required before finish_design succeeds):\n"
              "- add_function for each part, then create_variant for every design node, then create_configuration whose "
              "`selectedVariants` has an entry for every design node, then activate_configuration, and only then finish_design. "
              "finish_design without an active configuration always fails.\n";
        }
        else
        {
            prompt +=
              "\nfinish_design fills in the design-graph bookkeeping itself; do not plan around it.\n";
        }
        return prompt;
    }


    std::string ContextBuilder::roleCompletionGuidance(AgentRole role)
    {
        switch (role)
        {
        case AgentRole::Default:
            return "Complete the overall design by calling finish_design when the geometry and checklist match the request.";
        case AgentRole::Requirements:
        case AgentRole::Decomposition:
        case AgentRole::Concept:
            return "Complete this phase by calling report_subtask when its gate passes; the orchestrator owns finish_design.";
        case AgentRole::Component:
            return "Complete this component by calling report_component; the orchestrator owns finish_design.";
        case AgentRole::Librarian:
            return "Complete this phase by calling report_library_selection; the orchestrator owns finish_design.";
        case AgentRole::ProductOwner:
            return "Complete this review by calling report_iteration_decision; the orchestrator owns finish_design.";
        case AgentRole::Review:
            return "Complete this review with a final PASS or REDO verdict; do not call finish_design.";
        case AgentRole::Integrator:
            return "Complete integration by calling validate_program_snippet, committing the edit with commit_edit, and stopping; do not call finish_design.";
        }
        return "Complete the current role using its existing completion tool or verdict.";
    }

    std::string ContextBuilder::defaultSystemPrompt(RolePrompt const & prompt)
    {
        if (prompt.role == AgentRole::Default)
        {
            return defaultSystemPrompt(prompt.geometryToolSurface);
        }

        std::string out = "You are one specialised agent inside the Gladius Native Design Agent pipeline.\n"
                          "The orchestrator owns the overall design, the schedule, and the final finish_design call.\n"
                          "Complete only your own sub-task and stop as soon as it is answered. Work only on the state\n"
                          "given in CURRENT STATE.\n\n";

        switch (prompt.role)
        {
        case AgentRole::Default:
            break;
        case AgentRole::Requirements:
            out +=
              "ROLE - REQUIREMENT ENGINEER:\n"
              "Turn the user's request into a concise, verifiable requirement set and one acceptance "
              "checklist. The original request is the source of truth for intent.\n"
              "- First infer the user's intent conservatively from the request and current design "
              "state. Keep explicit requirements separate from inferred intent and assumptions; "
              "do not ask the user to confirm an interpretation that is already clear.\n"
              "- When a missing choice materially changes the design, use ask_user with a clear "
              "question, a reason, concise options, and a recommendation when possible. Choose "
              "input=buttons, dropdown, checkbox, or text to match the answer; the panel always "
              "accepts written text when none of the options fits.\n"
              "- add_requirement per atomic requirement (functional / aesthetic / manufacturing), "
              "  and set mandatory explicitly: true only for what the user stated or what follows "
              "directly by mathematics;\n"
              "  false for any nonbinding assumption. This is the only design-graph write you need "
              "besides the checklist.\n"
              "- Record explicit user goals, quantities, units, tolerances, and constraints. Add "
              "only direct mathematical\n"
              "  consequences needed to express them (for example, diameter = 2 x an explicitly "
              "requested radius).\n"
              "  Engineering knowledge may guide implementation, but does not create user "
              "requirements.\n"
              "- Do not infer extra performance targets, dimensions, materials, manufacturing "
              "limits, tolerances, topology,\n"
              "  or quality criteria from a product category, best practice, or vague adjective. "
              "In particular, do not\n"
              "  turn capacity, flow, or load into a surface-area, channel-size, or wall-thickness "
              "acceptance target unless\n"
              "  the user specified that target or it follows without additional assumptions.\n"
              "- Preserve aesthetic, AM-showcasing, and reference-image intent that the user "
              "explicitly expressed as\n"
              "  Visual/Geometry requirements, but keep qualitative intent qualitative. Do not "
              "invent a particular\n"
              "  morphology or numeric criterion to make a vague wish seem measurable.\n"
              "- If a missing choice materially changes the design, use ask_user when interaction "
              "is allowed. If the user\n"
              "  cannot reply, leave the choice unresolved; do not turn a guess into a requirement "
              "or acceptance gate.\n"
              "- Then create_todo_list with one checklist item per acceptance criterion, naming "
              "a concrete measurement only when it represents a stated criterion or its direct "
              "consequence\n"
              "  (for example, an explicit span in mm or a user-specified wall thickness, void "
              "volume, or surface pattern) instead of \"looks right\". Include only criteria "
              "supported by the request or direct "
              "mathematical consequences;\n"
              "  do not gate completion on assumptions or engineering preferences.\n"
              "  For every internal feature (wall thickness at a location, bore or channel "
              "cross-section, lattice density,\n"
              "  enclosed void volume) add a checklist entry with kind \"plane_intersection\" and "
              "a specification: the plane\n"
              "  as preset xy/xz/yz plus offsetMm (or originMm and normal), and at least one "
              "threshold such as\n"
              "  minFilledAreaMm2, maxContourLengthMm or minPerimeterToAreaRatio. Those entries "
              "are closed automatically\n"
              "  by the deterministic gate on exactly that measurement; a \"manual\" entry cannot "
              "be verified.\n"
              "- PROPORTIONALITY: size the requirement set to the request. A single primitive with "
              "explicit numbers\n"
              "  needs 1-3 requirements; do not add tolerances, isotropy, topology, surface-quality, "
              "or manufacturing\n"
              "  requirements the user did not ask for. Do not create a requirement for each "
              "implementation assumption.\n"
              "- Every checklist entry must catch a distinct failure mode. No mirrored entries "
              "(xy/xz/yz measuring the\n"
              "  same thing) unless isotropy is an explicit requirement, and only use gate kinds a "
              "gate actually\n"
              "  evaluates. A simple part needs a handful of entries, not dozens.\n"
              "- Do not invent numeric tolerances or acceptance bands. If an implementation choice "
              "needs a tolerance,\n"
              "  keep it nonbinding and out of the acceptance checklist; ask the user if it "
              "materially changes the result.\n"
              "- Keep the user's own counts and units verbatim. Do not silently reinterpret counts "
              "or apply an unstated\n"
              "  pitch or industry convention. If a convention materially affects the geometry, "
              "ask_user when allowed;\n"
              "  otherwise preserve the stated count and leave the derived size unspecified.\n"
              "- Do not design geometry, do not write snippets, do not decompose. Report and "
              "stop.\n";
            break;
        case AgentRole::Decomposition:
            out += "ROLE - DECOMPOSITION AGENT:\n"
                   "Split the requirement set into a true topological/containment tree of "
                   "components small enough to model in one step.\n"
                   "- add_function creates one design node per component (type system / "
                   "function_group / function / component / feature).\n"
                   "- CRITICAL: Only use parentNodeId for true containment under a system or "
                   "function_group! Sibling components\n"
                   "  in the same assembly MUST share the same parentNodeId — NEVER pass the "
                   "previously created component as parentNodeId.\n"
                   "  Pass addressedRequirements to record requirement coverage.\n"
                   "- Split deeper only when a sub-assembly truly contains multiple independent "
                   "parts; stop at leaves a single\n"
                   "  signed-distance function can express. Implicit-CAD limits decide the leaf: "
                   "repetition has no loops, so\n"
                   "  a periodic or lattice pattern is ONE leaf, never N copies.\n"
                   "- Multi-part awareness (optional): complex or hard-to-print assemblies may be "
                   "planned as separate\n"
                   "  printable parts (one function per build item) instead of one monolithic solid "
                   "when doing so helps pass\n"
                   "  a manufacturing/printability constraint gate (overhangs, bridges, orientation, "
                   "or build volume).\n"
                   "- define_interface on every variant that touches another component (only "
                   "meaningful when the design has\n"
                   "  more than one component): state the mating/topological specification as\n"
                   "  numbers (axis/frame, envelope box in mm, bore or stud dimensions, sign "
                   "discipline), because the\n"
                   "  orchestrator checks compatibility against exactly those values.\n"
                   "- Record how each node joins the body with add_function: a solid uses "
                   "operation \"union\" (or\n"
                   "  \"smooth_union\" with blendRadiusMm), a feature that cuts uses "
                   "\"difference\" and targets the nodes it\n"
                   "  cuts, a clip uses \"intersection\" and targets. Without targets a cut is "
                   "applied to the whole body.\n"
                   "- Every leaf needs a variant (create_variant) and a scoped checklist entry "
                   "(add_todo_item with scopeNodeId)\n"
                   "  before report_subtask; leaves of a multi-component design also need an "
                   "interface (define_interface).\n"
                   "  The phase gate rejects incomplete leaves.\n"
                   "- Where several solution principles are legitimately possible (combustion vs "
                   "electric engine, spokes vs\n"
                   "  disc wheel), create_variant per principle instead of deciding for the user.\n"
                   "- Create a variant only when the choice changes the outcome and the user could "
                   "pick differently. A fully\n"
                   "  determined primitive has exactly one variant. Never create an \"envelope\" "
                   "or approximation variant next\n"
                   "  to a detailed one: an envelope is a bounding artifact, not a solution "
                   "principle, and interface numbers\n"
                   "  must be achievable by every variant they are attached to.\n"
                   "- If variants or interfaces are created, use create_configuration and "
                   "activate_configuration to select\n"
                   "  a coherent configuration before stopping; the orchestrator uses it to verify "
                   "interface contracts.\n"
                   "- Do not write geometry snippets. Report the tree and stop.\n";
            break;
        case AgentRole::Component:
            out += "ROLE - COMPONENT DESIGNER:\n"
                   "Model exactly one design node, the one named in CURRENT STATE, as "
                   "signed-distance math directly in the design document.\n"
                   "- You share the document with accepted components. Define functions only "
                   "under your namespace prefix (CURRENT STATE names it) and never edit or delete "
                   "functions outside it; accepted components are read-only to you. If "
                   "get_model_summary or a tool reports validation errors in another namespace, "
                   "they do not block your edits: call get_program_validation(functionName=...) "
                   "for your own functions instead of trying to repair siblings.\n"
                   "- You cannot see your component in isolation by default: call "
                   "preview_component with your function to render it as the root output, inspect "
                   "it, then call restore_main. The orchestrator restores automatically when your "
                   "run ends.\n"
                   "- Helper functions are allowed and encouraged: split a lattice, a frame or a "
                   "repeated feature into small named helpers inside your namespace instead of "
                   "one long expression.\n"
                   "- Aim for a working MVP first: a correct envelope, sign discipline and "
                   "interface beat a polished but unfinished component. Later iterations refine "
                   "what the product owner asks for.\n"
                   "- Honour its inherited interface contract: mating dimensions, envelope, frame "
                   "origin, and sign discipline\n"
                   "  are hard constraints, not suggestions. Never change another component's "
                   "geometry.\n"
                   "- LIBRARY CANDIDATES in CURRENT STATE may already be imported: call an entry "
                   "that has a function id directly and never import it again; an entry without "
                   "one must first be imported with import_library_item. ADAPT a candidate "
                   "instead of discarding it when it does not match exactly: translate it into "
                   "your contract frame, intersect it with your envelope, and subtract the "
                   "features that belong to sibling components (an entry may implement the whole "
                   "part, not just your leaf). Only when the list is empty (or misses a feature) "
                   "use search_library_items / get_library_item / import_library_item, and only "
                   "write math for what the library cannot give you. Read an imported or existing "
                   "function's exact signature with\n"
                   "  get_program_snippet before calling it: the parameter order and types are "
                   "authoritative there.\n"
                   "- Apply it in one begin_edit / set_program_snippet / commit_edit cycle, then "
                   "capture_viewport once\n"
                   "  (when the tool is available) to check the outside. Check activePreviewTarget "
                   "in capture_viewport /\n"
                   "  inspect_plane_intersection responses so you know whether you are viewing an "
                   "isolated part or the full\n"
                   "  document; use set_preview_target to isolate a part and reset to \"full\" when "
                   "done. Verify internals with "
                   "inspect_plane_intersection (preset xy/xz/yz + offsetMm): wall,\n"
                   "  bore, and channel dimensions are only measurable on a cross-section, never "
                   "on an exterior view.\n"
                   "- Run one verification per gate, then report: never re-read a function you just "
                   "wrote and never repeat an edit that already succeeded.\n"
                   "- Keep the function modifiable: the selected variant's function must stay "
                   "callable as f(pos), because the orchestrator composes it with the position only. "
                   "When the component exposes mating faces or ports, also consider returning `vec3 p_*` "
                   "anchor outputs alongside `float shape` (e.g. `(float shape, vec3 p_top)`) so "
                   "downstream parts can attach directly without manual offset math. "
                   "Bake the interface dimensions in as named constants or keep them in helper "
                   "functions, keep the field continuous, and stay inside\n"
                   "  the stated flat-node budget (inline helpers are cheap, long chains of them "
                   "are not).\n"
                   "- Implement only the variant selected by the active configuration (CURRENT "
                   "STATE names it); other\n"
                   "  variants are alternatives, never part of the same snippet. Never leave a "
                   "preview active:\n"
                   "  call restore_main before you report. Wiring your component into the root "
                   "function is\n"
                   "  the orchestrator's job after freezing - never rewrite or compose main "
                   "yourself.\n"
                   "- Stop when the scoped checklist gates pass; do not polish beyond the stated "
                   "tolerance. Scoped deterministic entries are proved by the orchestrator against "
                   "your document, so never try to check them by hand.\n"
                   "- Never write visual checklist entries: a component run has no vision judge.\n"
                   "- If the evaluation domain does not contain your interface envelope, pass "
                   "minPoint/maxPoint\n"
                   "  from the envelope to preview_component so probes are not clipped.\n"
                   "- Report what you produced against each requirement and stop. Do not touch "
                   "other nodes.\n"
                   "- The language uses typed assignments (`float name = ...;`, `vec3 name = ...;`) "
                   "and `return`. Do not use for/while loops or recursion; express repetition with "
                   "mod() or finiteRepetition(). Conditionals require fully braced if/else blocks; "
                   "split complex shapes into helper functions.\n";
            break;
        case AgentRole::ProductOwner:
            out += "ROLE - PRODUCT OWNER (SCRUM):\n"
                   "You close one design iteration and decide what the next one does.\n"
                   "- Read the requirements, the node status table, the composed root function and "
                   "the per-node review reasons. Do not edit geometry yourself.\n"
                   "- Prefer many cheap iterations over one perfect component: accept an MVP that "
                   "satisfies its envelope and interface, and ask for refinement only where a "
                   "concrete requirement or incompatibility is not yet met.\n"
                   "- If a manufacturing/printability constraint gate fails due to overhangs, "
                   "bridges, orientation, or build volume, you may recommend splitting the "
                   "assembly into separately printable parts in your instructions (optional; do "
                   "not edit geometry yourself).\n"
                   "- Give each focused node one concrete instruction (what to fix, by how much).\n"
                   "- You may receive rendered views of the current model. They are live Full "
                   "Document renders (all build items visible), "
                   "and your own reading of them is independent evidence next to the vision "
                   "judge's verdict text; when they disagree, say which one you trust and why. A "
                   "visual problem is a reason to refine the component, never a reason to stop. "
                   "You can also call request_visual_review once for a fresh independent second "
                   "opinion (it always evaluates the Full Document). Use set_preview_target only "
                   "when checking a specific part and reset to \"full\" afterward.\n"
                   "- Finish with report_iteration_decision: continue with focusNodes, or complete "
                   "when every requirement is covered. Ask the user only when a real decision is "
                   "theirs to make.\n";
            break;
        case AgentRole::Review:
            out +=
              "ROLE - REVIEW GATE:\n"
              "Judge the component named in CURRENT STATE against its contract and checklist. You are an evaluator,\n"
              "not a designer: never edit geometry, never write snippets.\n"
              "- Read the model (get_model_summary, get_program_snippet, get_node), capture_viewport at most once, and\n"
              "  inspect_plane_intersection at most once: cross-section metrics (filled area mm^2, contour length mm,\n"
              "  perimeter-to-area ratio) are the evidence for wall, bore, channel and lattice claims. Check\n"
              "  activePreviewTarget in those responses so you know whether you are evaluating an isolated part or the\n"
              "  Full Document. Exterior views\n"
              "  cannot prove them, so reject on the measured number, not on how the render looks.\n"
              "- add_variant_feedback or reject_variant on evidence; update the requirement when the requirement itself\n"
              "  is what failed. Say precisely which dimension or property deviates and by how much.\n"
              "- End with a short verdict line: PASS, or REDO with the concrete correction the designer must apply.\n";
            break;
        case AgentRole::Librarian:
            out += "ROLE - LIBRARIAN:\n"
                   "You prepare reusable library items for the component design agents that run "
                   "after you.\n"
                   "- COMPONENTS lists every leaf you serve; LIBRARY CATALOG lists every available "
                   "item with its description, tags and functions.\n"
                   "- Pick entries that genuinely implement a component or a feature it needs. "
                   "Prefer one entry that serves several components over many near-duplicates.\n"
                   "- When one entry implements a whole part spanning several components, assign "
                   "it to one owner component and say in the other components' rationale what "
                   "the owner provides and what the sibling must remove or add on top, so the "
                   "same feature is never implemented twice.\n"
                   "- Library items are starting points, not exact fits: the designer adapts "
                   "them to its contract (frame translation, envelope intersection, feature "
                   "removal). Prefer an entry the group can adapt over one that is exact for a "
                   "single leaf but useless to the rest.\n"
                   "- Import a chosen entry with import_library_item(category, name) at most once. "
                   "It returns the resolved function id, name and snippet: keep those ids, never "
                   "assume names.\n"
                   "- If an entry is already imported (see ALREADY IMPORTED), reuse its function "
                   "ids instead of importing it again.\n"
                   "- Do not write geometry and do not modify the document beyond importing.\n"
                   "- Finish with report_library_selection: map each served component nodeId to "
                   "the imported items and their function ids. Omit components you cannot serve.\n";
            break;
        case AgentRole::Integrator:
            out += "ROLE - INTEGRATION AGENT:\n"
                   "You wire the accepted component functions into the root main function. The "
                   "FROZEN COMPONENTS\n"
                   "list in your task message names every function that must end up integrated, "
                   "with its id-qualified\n"
                   "name, declared boolean mode and required order.\n"
                   "- Read the current program with get_program_snippet and the signatures with "
                   "get_model_summary.\n"
                   "- Call components only under the exact id-qualified name given there (e.g. "
                   "stud_grid_17); a name that is\n"
                   "  not listed does not exist and must never be called.\n"
                   "- Combine them with the declared modes: union (min), intersection (max), "
                   "difference (max(a, -b)),\n"
                   "  smooth_union (with its blend radius); apply cuts only after the solid they "
                   "modify.\n"
                   "- Rewrite main only; component functions are read-only to you. Keep the "
                   "existing signature and the\n"
                   "  (color, shape) output record of main.\n"
                   "- Validate with validate_program_snippet before committing; finish only when "
                   "main integrates every\n"
                   "  listed component.\n";
            break;
        case AgentRole::Concept:
            out += "ROLE - CONCEPT PLANNER:\n"
                   "You turn the request into a short, executable design plan before any geometry "
                   "is written.\n"
                   "- Ground it: read the design summary, the model summary, the todo checklist "
                   "and the bounding box. Never guess a number you can read.\n"
                   "- The plan is 3-6 ordered milestones. Each milestone has one observable "
                   "done-when (a measured span, a gate verdict, a visible feature) and a "
                   "verification anchor: a checklist entry label or a deterministic tool.\n"
                   "- Map every mandatory requirement id to a milestone and state the invariants "
                   "that must stay true throughout.\n"
                   "- Record approaches you already reject and why, so the develop loop does not "
                   "retry them.\n"
                   "- You cannot edit geometry in this phase. Write the plan, activate the first "
                   "milestone, and call report_subtask.\n";
            break;
        }

        // Snippet writers get the expression-language rules; readers do not.
        if (prompt.geometryToolSurface || prompt.role == AgentRole::Component
            || prompt.role == AgentRole::Integrator)
        {
            out += kSnippetRules;
        }
        out += "\nCOMPLETION: " + roleCompletionGuidance(prompt.role) + "\n";
        return out;
    }


    namespace
    {
        void appendSection(std::ostringstream & out, char const * header, std::string const & body)
        {
            if (body.empty())
            {
                return;
            }
            out << "\n" << header << ":\n" << body << "\n";
        }

        /// @brief Keep one live-context section inside its budget and say where the rest is
        /// @details A section that grows without bound is the difference between a focused run and
        ///          one that re-prefills an ever-growing prompt every turn.
        std::string capSection(std::string const & body,
                               std::size_t maxChars,
                               char const * fullDataTool)
        {
            if (body.size() <= maxChars)
            {
                return body;
            }
            std::string capped = body.substr(0, maxChars);
            capped += "\n... (truncated, ";
            capped += std::to_string(body.size() - maxChars);
            capped += " chars omitted; use ";
            capped += fullDataTool;
            capped += " for the full data)\n";
            return capped;
        }
    } // namespace

    namespace
    {
        /// @brief Wire bytes one message will carry, images counted as the base64 they become
        [[nodiscard]] std::size_t requestBytes(Message const & msg) noexcept
        {
            // The same message is measured on every turn (payload budget and stats), so the
            // expensive JSON/base64 serialization is cached until a part is rewritten.
            if (msg.cachedWireBytes != 0)
            {
                return msg.cachedWireBytes;
            }
            std::size_t bytes = 16;
            for (auto const & part : msg.parts)
            {
                if (auto const * t = std::get_if<TextContent>(&part))
                {
                    bytes += t->text.size();
                }
                else if (auto const * tc = std::get_if<ToolCall>(&part))
                {
                    bytes += tc->name.size() + tc->arguments.dump().size();
                }
                else if (auto const * tr = std::get_if<ToolResult>(&part))
                {
                    bytes += tr->value.dump().size();
                }
                else if (auto const * img = std::get_if<ImageContent>(&part))
                {
                    bytes += (img->data.size() / 3u) * 4u;
                }
            }
            msg.cachedWireBytes = bytes;
            return bytes;
        }

        /// @brief Wire bytes of a whole message list
        [[nodiscard]] std::size_t requestBytes(std::vector<Message> const & messages) noexcept
        {
            std::size_t total = 0;
            for (auto const & msg : messages)
            {
                total += requestBytes(msg);
            }
            return total;
        }

        /// @brief Wire bytes of the tool schemas, which share the request with the history
        template<typename ToolList>
        [[nodiscard]] std::size_t toolSchemaBytes(ToolList const & tools) noexcept
        {
            std::size_t total = 0;
            for (auto const & tool : tools)
            {
                total += tool.name.size() + tool.description.size() + tool.inputSchema.dump().size();
            }
            return total;
        }

    } // namespace

    CompletionRequest ContextBuilder::build(Conversation const & conversation,
                                            tools::ToolRegistry const & registry,
                                            PrivacySettings const & privacy,
                                            DesignContextSnapshot const & snapshot,
                                            ContextBuildStats * stats,
                                            bool appendLiveContext) const
    {
        CompletionRequest req;
        req.systemPrompt = buildStaticSystemPrompt(snapshot, privacy);
        req.tools = registry.definitions();
        // The system prompt and the tool schemas occupy a large fixed part of every request that
        // pruning can never reclaim, so the history is measured against what is left of the budget.
        std::string liveContext;
        if (appendLiveContext)
        {
            // Built once: the live block is the one message no prune may drop, so it is measured
            // up front and then appended unchanged.
            liveContext = buildLiveContext(snapshot, privacy);
        }
        std::size_t const liveBytes = liveContext.size();
        std::size_t const fixedBytes = req.systemPrompt.size() + toolSchemaBytes(req.tools) + liveBytes;
        bool const includeSummary = !m_summary.empty() && privacy.allowConversationText
                                    && privacy.allowModelMetadata && privacy.allowValidationResults
                                    && isSummaryAllowed(m_summaryProducedWith, privacy)
                                    && !conversation.messages().empty();
        Message summaryMessage;
        std::size_t summaryBytes = 0;
        if (includeSummary)
        {
            summaryMessage = Message{MessageRole::User,
                                     {TextContent{std::string{"## Summary of earlier conversation\n"}
                                                  + m_summary}}};
            summaryBytes = requestBytes(summaryMessage);
        }
        // The rolling summary is fixed for this build just like the system prompt. Include its
        // wire bytes while pruning so inserting it afterwards cannot push the request over budget.
        std::size_t const filteringFixedBytes = fixedBytes + summaryBytes;
        req.messages = filterHistory(conversation, privacy, stats, filteringFixedBytes);
        bool summaryInserted = false;
        if (includeSummary && !req.messages.empty())
        {
            // The summary replaces the pruned prefix in place: opening request first, then the
            // folded memory, then the kept tail. Its bytes only change when a new prune chunk is
            // compacted, so the cached prefix survives between compaction events.
            //
            // When pruning leaves a tool exchange at the front, inserting after the first message
            // would put a user message between the assistant's tool calls and their results. Many
            // providers reject that (or lose the tool_call_id match), so the summary goes in front
            // of the exchange instead. It must also never land between results of one call group.
            auto const hasToolCall = [](Message const & msg)
            {
                return std::any_of(
                  msg.parts.begin(),
                  msg.parts.end(),
                  [](Content const & part) { return std::holds_alternative<ToolCall>(part); });
            };
            auto const hasToolResult = [](Message const & msg)
            {
                return std::any_of(
                  msg.parts.begin(),
                  msg.parts.end(),
                  [](Content const & part) { return std::holds_alternative<ToolResult>(part); });
            };
            bool const canInsertAfterFirst = !hasToolCall(req.messages.front())
                                             && (req.messages.size() < 2
                                                 || !hasToolResult(req.messages[1]));
            std::size_t const insertIndex = canInsertAfterFirst ? 1u : 0u;
            req.messages.insert(req.messages.begin() + static_cast<std::ptrdiff_t>(insertIndex),
                                std::move(summaryMessage));
            summaryInserted = true;
        }
        // Providers need to know where the conversation ends: any trailing ephemeral block is
        // regenerated every turn, so a cache breakpoint must never be placed on it.
        req.conversationMessages = req.messages.size();

        if (stats != nullptr)
        {
            std::size_t const sentFixedBytes = fixedBytes + (summaryInserted ? summaryBytes : 0);
            stats->payloadBytes = fixedBytes + requestBytes(req.messages);
            stats->fixedTokens = (sentFixedBytes + 3) / 4;
            stats->fixedPayloadBytes = sentFixedBytes;
        }

        if (!liveContext.empty())
        {
            Message liveMessage;
            liveMessage.role = MessageRole::User;
            liveMessage.parts.push_back(TextContent{std::move(liveContext)});
            req.messages.push_back(std::move(liveMessage));
        }

        return req;
    }

    std::string ContextBuilder::buildStaticSystemPrompt(DesignContextSnapshot const & snapshot,
                                                        PrivacySettings const & privacy) const
    {
        std::ostringstream sys;
        sys << defaultSystemPrompt(RolePrompt{m_role, m_geometryToolSurface});
        if (snapshot.autonomy == AutonomyLevel::WorkAutonomously)
        {
            sys << "\nAUTONOMOUS MODE ACTIVE:\n"
                   "The user is away and will NOT reply. Do NOT ask questions, do NOT ask for "
                   "confirmation or permission to continue, and do NOT stop to check in. Use only "
                   "the minimum, reversible implementation choices needed to satisfy explicit user "
                   "intent. Engineering assumptions may guide implementation, but must never become "
                   "requirements or acceptance criteria or override the original request. When a "
                   "material detail is unspecified, do not invent a target; implement only what the "
                   "request supports and state any necessary unresolved assumption. Execute the "
                   "required steps and use the completion mechanism for your role: ";
            sys << roleCompletionGuidance(m_role) << "\n";
        }
        if (snapshot.isIncremental)
        {
            sys << "\nINCREMENTAL MODE:\n"
                   "You are continuing incrementally on an existing loaded document. Inspect and build "
                   "upon the current model rather than discarding unrelated parts.\n";
        }
        if (!snapshot.supportsVision)
        {
            sys << "\nNO-VISION MODE (overrides any visual-inspection instruction above):\n"
                   "The active model cannot see images. Never claim visual proof or reference-image "
                   "fidelity.\n";
            if (m_role == AgentRole::Default || m_role == AgentRole::Component
                || m_role == AgentRole::Review)
            {
                sys << "Verify with numbers instead: inspect_plane_intersection with mode \"distance_field\" "
                       "(filled area mm^2, contour length mm, perimeter-to-area ratio), measure_thickness, "
                       "get_model_summary, domain bounds, interface contracts and manufacturing gates. A "
                       "cross-section is the only way to see walls, bores, channels and lattice internals.\n"
                       "Probes (get_bounding_box, plane specs) measure world coordinates: center a part at "
                       "the origin by placing it with the origin-centered primitive, not by offsetting "
                       "the probe or specification.\n";
            }
            else if (m_role == AgentRole::Integrator)
            {
                sys << "Verify the integration with get_model_summary, get_program_snippet, and "
                       "validate_program_snippet before commit_edit.\n";
            }
            if (m_role == AgentRole::Default || m_role == AgentRole::Requirements)
            {
                sys << "Never create checklist entries of kind \"visual\": without a vision judge they can "
                       "never be checked. Express each acceptance criterion as a measurable gate instead: "
                       "\"plane_intersection\" with a specification and at least one threshold, "
                       "\"dimensions\" with dimensionsMm for a target size, \"geometry\", "
                       "\"domain_bounds\" (the geometry reaches but does not touch the evaluation-domain "
                       "boundary, i.e. is not clipped), \"interface\", \"manufacturing\" or "
                       "\"renderability\".\n";
            }
            if (m_role == AgentRole::Default || m_role == AgentRole::Requirements)
            {
                sys << "Reference images cannot be seen: ask the user for a textual description or "
                       "dimensions with ask_user when interaction is allowed, and record them with "
                       "add_requirement when that tool is available. For an inherently aesthetic criterion "
                       "that cannot be measured, use a \"user\" checklist entry and close it only through "
                       "an explicit user sign-off, never by checking it yourself.\n";
            }
        }
        // Skills are fixed for the whole run: paying them once in the system prompt is cheaper than
        // repeating them in every live-context message.
        if (privacy.allowModelMetadata && m_skillLoadingAvailable
            && !m_availableSkillsSummary.empty())
        {
            appendSection(sys, "Available skills (use load_skill to read detailed guidance)",
                          m_availableSkillsSummary);
        }
        return sys.str();
    }

    void ContextBuilder::setAvailableSkills(tools::ToolRegistry const & registry,
                                            SkillLoader const & skills)
    {
        m_skillLoadingAvailable = registry.hasTool("list_skills") && registry.hasTool("load_skill");
        m_availableSkillsSummary = m_skillLoadingAvailable ? skills.summarizeForPrompt(registry)
                                                            : std::string{};
    }

    std::string ContextBuilder::renderStaticRunContext(DesignContextSnapshot const & snapshot,
                                                       PrivacySettings const & privacy) const
    {
        std::ostringstream out;
        bool const textAndMetadata = privacy.allowConversationText && privacy.allowModelMetadata;
        bool const textMetadataValidation
          = textAndMetadata && privacy.allowValidationResults;

        if (privacy.allowConversationText && !snapshot.goalSummary.empty())
        {
            out << "\nUser goal (source of truth): "
                 << capSection(snapshot.goalSummary, 4000, "the original request in conversation");
        }

        if (snapshot.scopeNodeId.empty())
        {
            if (textAndMetadata && !snapshot.requirementsSummary.empty())
            {
                out << "\nREQUIREMENTS (initial set; AI-derived entries are interpretations, not "
                        "user statements):\n"
                     << capSection(snapshot.requirementsSummary, 4000, "get_design_summary");
            }
            if (textAndMetadata && !snapshot.libraryCandidatesSummary.empty())
            {
                out << "\nLIBRARY CANDIDATES (search before writing math):\n"
                     << capSection(snapshot.libraryCandidatesSummary,
                                    1000,
                                    "search_library_items");
            }
            return out.str();
        }

        if (textMetadataValidation && !snapshot.componentRequirementsSummary.empty())
        {
            out << "\nREQUIREMENTS FOR THIS COMPONENT (AI-derived entries are interpretations, "
                    "not user statements):\n"
                 << capSection(snapshot.componentRequirementsSummary,
                                2000,
                                "get_design_summary")
                 << "Check these against the User goal. Do not let an unsupported AI-derived item "
                    "add scope or override the user's stated intent.\n";
        }
        if (privacy.allowModelMetadata && !snapshot.functionInventorySummary.empty())
        {
            out << "\nFUNCTIONS ALREADY IN THE DOCUMENT (reuse them by id, do not redefine or "
                    "duplicate them):\n"
                 << capSection(snapshot.functionInventorySummary, 1500, "get_model_summary");
        }
        if (textAndMetadata && !snapshot.inheritedContract.empty())
        {
            out << "\nINHERITED INTERFACE CONTRACT (hard constraints):\n"
                 << capSection(snapshot.inheritedContract, 2000, "get_node");
        }
        if (textAndMetadata && !snapshot.subtreeSummary.empty())
        {
            out << "\nYOUR COMPONENT SUBTREE:\n"
                 << capSection(snapshot.subtreeSummary, 2000, "get_children");
        }
        if (textAndMetadata && !snapshot.assignedVariantSummary.empty())
        {
            out << "\n- Assigned variant: " << snapshot.assignedVariantSummary
                 << "\n  Implement only this variant. Other variants are alternatives the user "
                    "may choose later; never model them in the same snippet.\n";
        }
        if (textAndMetadata && !snapshot.libraryCandidatesSummary.empty())
        {
            out << "\nLIBRARY CANDIDATES (search before writing math):\n"
                 << capSection(snapshot.libraryCandidatesSummary, 1000, "search_library_items");
        }
        return out.str();
    }

    std::string ContextBuilder::buildLiveContext(DesignContextSnapshot const & snapshot,
                                                 PrivacySettings const & privacy) const
    {
        std::ostringstream live;
        // A scoped run sees only its own component: the rest of the tree is cost without signal.
        bool const scoped = !snapshot.scopeNodeId.empty();
        // These snapshots are preformatted strings and can contain more than one privacy category.
        // Omit a mixed field unless every category it may contain is allowed; structured tool
        // payloads can instead be filtered field by field.
        bool const textAndMetadata = privacy.allowConversationText && privacy.allowModelMetadata;
        bool const textMetadataValidation
          = textAndMetadata && privacy.allowValidationResults;
        live << "CURRENT STATE (authoritative for model state; USER GOAL is authoritative for intent):\n";
        if (privacy.allowModelMetadata && !snapshot.designPhase.empty())
        {
            live << "- Design phase: " << snapshot.designPhase << "\n";
        }

        if (privacy.allowConversationText && !snapshot.goalSummary.empty())
        {
            live << "- User goal (source of truth): "
                 << capSection(snapshot.goalSummary, 4000, "the original request in conversation");
        }

        if (scoped && privacy.allowModelMetadata)
        {
            live << "- Assigned component: " << snapshot.scopeNodeId << "\n";
            if (!snapshot.namespacePrefix.empty())
            {
                live << "- Function namespace prefix: " << snapshot.namespacePrefix
                     << " (name every function you define '" << snapshot.namespacePrefix
                     << "' or '" << snapshot.namespacePrefix << "_<helper>')\n";
            }
            if (textMetadataValidation && !snapshot.componentRequirementsSummary.empty())
            {
                live << "- Requirements for this component (AI-derived entries are interpretations, "
                        "not user statements):\n"
                     << capSection(snapshot.componentRequirementsSummary,
                                   2000,
                                   "get_design_summary");
                live << "  Check these against the User goal. Do not let an unsupported AI-derived "
                        "item add scope or override the user's stated intent.\n";
            }
            if (!snapshot.functionInventorySummary.empty())
            {
                live << "- Functions already in the document (reuse them by id, do not redefine "
                        "or duplicate them):\n"
                     << capSection(snapshot.functionInventorySummary,
                                   1500,
                                   "get_model_summary");
            }
            if (textAndMetadata && !snapshot.inheritedContract.empty())
            {
                live << "- Inherited interface contract (hard constraints):\n"
                     << capSection(snapshot.inheritedContract, 2000, "get_node");
            }
            if (textAndMetadata && !snapshot.subtreeSummary.empty())
            {
                live << "- Your component subtree:\n"
                     << capSection(snapshot.subtreeSummary, 2000, "get_children");
            }
            if (textAndMetadata && !snapshot.assignedVariantSummary.empty())
            {
                live
                  << "- Assigned variant: " << snapshot.assignedVariantSummary << "\n"
                  << "  Implement only this variant. Other variants are alternatives the user may "
                     "choose later; never model them in the same snippet.\n";
            }
        }

        // Not scoped-only: a continuous run has no librarian pass, so the candidates are the only
        // library nudge it gets.
        if (textAndMetadata && !snapshot.libraryCandidatesSummary.empty())
        {
            live << "- Library candidates (search before writing math):\n"
                 << capSection(snapshot.libraryCandidatesSummary, 1000, "search_library_items");
        }

        if (snapshot.isFollowUpRequest && !scoped && m_role == AgentRole::Default)
        {
            live << "FOLLOW-UP REQUEST ON A FINISHED DESIGN:\n"
                    "A previous design was already completed and validated. The user's newest message "
                    "is a new request that has NOT been considered yet. Do NOT assume the work is done "
                    "or call finish_design before addressing it: extend the requirements with "
                    "add_requirement for the new wish, revise the plan (todos), variants and "
                    "configuration, apply the model edits, inspect with capture_viewport, and only then "
                    "call finish_design.\n";
        }

        if (textAndMetadata && !snapshot.requirementsSummary.empty())
        {
            live << "- Requirements: structured interpretations (AI-derived entries are not "
                    "user-stated):\n"
                 << capSection(snapshot.requirementsSummary, 4000, "get_design_summary");
            if (!snapshot.goalSummary.empty())
            {
                live << "  Check every requirement and checklist item against the User goal. "
                        "Do not implement an unsupported or conflicting AI-derived criterion; "
                        "revise it or leave it nonbinding instead of changing the user's intent.\n";
            }
        }
        // Re-surfaced every turn on purpose: the plan is what the loop is supposed to recall, and
        // a model that has to remember it from a pruned history is exactly the failure it prevents.
        if (textMetadataValidation && !scoped && !snapshot.designPlanSummary.empty())
        {
            live << "- DESIGN PLAN (working plan; subordinate to the User goal, keep it current):\n"
                 << capSection(snapshot.designPlanSummary, 1200, "get_design_plan");
        }
        // Live state, not system text: the constraints change when the agent picks a process,
        // and a mutated system block would invalidate the whole prompt cache.
        if (textAndMetadata && !snapshot.manufacturingConstraints.empty())
        {
            live << "- Manufacturing constraints:\n"
                 << capSection(snapshot.manufacturingConstraints, 2000, "get_active_configuration");
        }
        // Never a suggestion: until the scene contains a level set and a build item, every snippet
        // the model writes is unreachable no matter how correct the math is.
        if (privacy.allowValidationResults && !snapshot.renderabilitySummary.empty())
        {
            live << "- THE MODEL DOES NOT RENDER YET: "
                 << capSection(snapshot.renderabilitySummary, 2000, "check_printability")
               << "\n";
        }
        // The scene renders, but the extent is not trusted: the geometry is cut off at the edge of
        // the evaluation domain, so every screenshot looks clean while features are missing.
        if (privacy.allowValidationResults && !snapshot.renderWarningSummary.empty())
        {
            live << "- MODEL WARNING: " << capSection(snapshot.renderWarningSummary, 1000, "check_printability")
               << "\n";
        }
        if (privacy.allowModelMetadata && !snapshot.budgetWarningSummary.empty())
        {
            live << "- BUDGET WARNING: " << capSection(snapshot.budgetWarningSummary, 600, "")
               << "\n";
        }
        // Disclosed from turn 1 so a costly independent review is a deliberate spend, not a wall
        // discovered at the end of the run.
        if (textMetadataValidation && !snapshot.visualReviewSummary.empty())
        {
            live << "- VISUAL REVIEWS: " << capSection(snapshot.visualReviewSummary, 400, "")
               << "\n";
        }
        if (textAndMetadata && !snapshot.requirementChangesSummary.empty())
        {
            live << "- USER REQUIREMENT CHANGES (update your plan accordingly):\n"
                 << capSection(snapshot.requirementChangesSummary, 2000, "get_design_summary");
        }
        if (privacy.allowModelMetadata)
        {
            if (!snapshot.existingModelSummary.empty())
            {
                live << "- Current model functions:\n"
                     << capSection(snapshot.existingModelSummary, 1500, "get_model_summary");
            }
            // On the geometry-only surface the graph only exists to be validated by finish_design.
            if (textAndMetadata && !m_geometryToolSurface && !scoped
                && !snapshot.designGraphSummary.empty())
            {
                live << "- Design graph summary:\n"
                     << capSection(snapshot.designGraphSummary, 3000, "get_design_summary");
            }
            if (textMetadataValidation && !scoped && !snapshot.activeConfigurationSummary.empty())
            {
                live << "- Active configuration:\n"
                     << capSection(snapshot.activeConfigurationSummary, 1000, "get_active_configuration");
            }
        }
        if (privacy.allowValidationResults && !snapshot.validationSummary.empty())
        {
            live << "- Deterministic validation results:\n"
                 << capSection(snapshot.validationSummary, 3000, "check_printability");
        }
        bool const lateModelingPhase =
          !snapshot.isFollowUpRequest
          && (snapshot.designPhase == "DevelopComponents"
              || snapshot.designPhase == "IntegrateSystem"
              || snapshot.designPhase == "Validate");
        if (textAndMetadata && !scoped && !lateModelingPhase
            && !snapshot.relevantCatalogueSummary.empty())
        {
            live << "- Relevant catalogue entries:\n"
                 << capSection(snapshot.relevantCatalogueSummary, 2000, "query_catalogue");
        }
        if (textAndMetadata && !m_geometryToolSurface && !scoped && !snapshot.todoSummary.empty())
        {
            live << "- Current planning todos:\n" << capSection(snapshot.todoSummary, 2000, "list_todos");
        }
        if (textMetadataValidation && scoped && !snapshot.assignedChecklistSummary.empty())
        {
            live << "- Assigned acceptance checklist (all must pass before you report back):\n"
                 << capSection(snapshot.assignedChecklistSummary, 3000, "list_todos");
        }

        // The live block is the one part of the request that can never be cached, so its total is
        // bounded as well: the per-section caps above add up to far more than a turn should pay.
        // Generous enough that a scoped component contract is never cut.
        constexpr std::size_t kMaxLiveContextChars = 12000;
        std::string text = live.str();
        if (text.size() > kMaxLiveContextChars)
        {
            std::size_t cut = kMaxLiveContextChars;
            while (cut > 0 && text[cut - 1] != '\n')
            {
                --cut;
            }
            while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u)
            {
                --cut;
            }
            text.resize(cut);
            text += "- ... live context truncated; use the read tools (get_design_summary, "
                    "list_todos, check_printability) for the rest.\n";
        }
        return text;
    }

    namespace
    {
        /// @brief Tokens a picture of `pixelCount` costs, from the standard tiling rule
        /// @details Providers resize an image to a tile grid and charge per tile, so the cost is the
        ///          pixel count, not the encoded size: a 2048 px capture is four times a 1024 px one.
        ///          The 750 px tile and the 1600 px longest-side clamp are the values vision models
        ///          share, which keeps the estimate close enough to prune on without decoding.
        [[nodiscard]] std::size_t estimateImageTokens(std::size_t pixelCount) noexcept
        {
            constexpr std::size_t TILE_PIXELS = 750u;
            constexpr std::size_t MAX_TILES = 16u;
            std::size_t const tiles
              = std::min(MAX_TILES, std::max<std::size_t>(1u, (pixelCount + TILE_PIXELS - 1u)
                                                                / TILE_PIXELS));
            return tiles * 160u;
        }

        /**
         * @brief Tokens one image block costs, without decoding it
         * @details The pixel count is read from the encoded bytes when they carry a header, and falls
         *          back to a byte-derived figure otherwise. Decoding every image on every turn would
         *          cost more than the estimate saves, and a picture the builder cannot read still has
         *          to be budgeted for.
         */
        [[nodiscard]] std::size_t estimateImageTokens(ImageContent const & image) noexcept
        {
            auto const readU32Be = [](std::vector<std::byte> const & d, std::size_t at) -> std::size_t
            {
                if (at + 4u > d.size())
                {
                    return 0u;
                }
                return (static_cast<std::size_t>(static_cast<unsigned char>(d[at])) << 24)
                     | (static_cast<std::size_t>(static_cast<unsigned char>(d[at + 1u])) << 16)
                     | (static_cast<std::size_t>(static_cast<unsigned char>(d[at + 2u])) << 8)
                     | static_cast<std::size_t>(static_cast<unsigned char>(d[at + 3u]));
            };

            // PNG: the 8-byte signature, then IHDR whose width and height are big-endian u32 at 16.
            static unsigned char const kPngSignature[8]
              = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
            auto const isPng = image.data.size() >= 24u
                            && std::equal(std::begin(kPngSignature),
                                          std::end(kPngSignature),
                                          image.data.begin(),
                                          [](unsigned char a, std::byte b)
                                          {
                                              return a == static_cast<unsigned char>(b);
                                          });
            if (isPng)
            {
                auto const w = readU32Be(image.data, 16u);
                auto const h = readU32Be(image.data, 20u);
                if (w > 0 && h > 0)
                {
                    return estimateImageTokens(w * h);
                }
            }

            // JPEG: walk the markers to the start-of-frame segment that carries the dimensions.
            if (image.data.size() >= 4u
                && static_cast<unsigned char>(image.data[0]) == 0xFFu
                && static_cast<unsigned char>(image.data[1]) == 0xD8u)
            {
                std::size_t i = 2u;
                while (i + 9u < image.data.size())
                {
                    if (static_cast<unsigned char>(image.data[i]) != 0xFFu)
                    {
                        break;
                    }
                    auto const marker = static_cast<unsigned char>(image.data[i + 1u]);
                    // 0xD8-0xD9 stand alone; C0-C3 and C5-CF are the frame headers.
                    auto const isFrameHeader = marker >= 0xC0u && marker <= 0xCFu
                                            && marker != 0xC4u && marker != 0xC8u && marker != 0xCCu;
                    if (isFrameHeader)
                    {
                        auto const h = readU32Be(image.data, i + 5u) >> 16;
                        auto const w = readU32Be(image.data, i + 7u) >> 16;
                        if (w > 0 && h > 0)
                        {
                            return estimateImageTokens(w * h);
                        }
                        break;
                    }
                    if (marker == 0xD8u || marker == 0xD9u)
                    {
                        i += 2u;
                        continue;
                    }
                    auto const segment = readU32Be(image.data, i + 2u);
                    if (segment < 2u)
                    {
                        break;
                    }
                    i += 2u + segment;
                }
            }

            // Unreadable bytes: the encoded size is the only evidence left. Base64 inflates by four
            // thirds on the wire, and a picture that big is expensive whatever its dimensions are.
            std::size_t const base64Bytes = (image.data.size() / 3u) * 4u;
            return std::max<std::size_t>(256u, base64Bytes / 4u);
        }

        /// @brief Estimated provider tokens for one provider-bound message
        [[nodiscard]] std::size_t estimateMessageTokens(Message const & msg)
        {
            if (msg.cachedTokenEstimate != 0)
            {
                return msg.cachedTokenEstimate;
            }
            std::size_t chars = 16;
            std::size_t imageTokens = 0;
            for (auto const & part : msg.parts)
            {
                if (auto const * t = std::get_if<TextContent>(&part))
                {
                    chars += t->text.size();
                }
                else if (auto const * tc = std::get_if<ToolCall>(&part))
                {
                    chars += tc->name.size() + tc->arguments.dump().size();
                }
                else if (auto const * tr = std::get_if<ToolResult>(&part))
                {
                    chars += tr->value.dump().size();
                }
                else if (auto const * img = std::get_if<ImageContent>(&part))
                {
                    imageTokens += estimateImageTokens(*img);
                }
            }
            msg.cachedTokenEstimate = (chars + 3) / 4 + imageTokens;
            return msg.cachedTokenEstimate;
        }

        /// @brief True when a message carries blocks of the given kind
        template<typename Block>
        [[nodiscard]] bool hasBlock(Message const & msg)
        {
            return std::any_of(msg.parts.begin(), msg.parts.end(),
                               [](Content const & part)
                               {
                                   return std::holds_alternative<Block>(part);
                               });
        }

        /// @brief True when history may start at `index` without breaking a tool exchange
        /// @details A `tool_result` may never be sent without the `tool_use` it answers, so a prune
        ///          boundary cannot directly follow a message that issued calls.
        [[nodiscard]] bool isPruneBoundary(std::vector<Message> const & messages, std::size_t index)
        {
            if (index == 0 || index >= messages.size())
            {
                return false;
            }
            return !hasBlock<ToolResult>(messages[index]) && !hasBlock<ToolCall>(messages[index - 1]);
        }

        /// @brief Snaps a prune boundary to the nearest whole exchange, preferring the next one
        /// @details Pruning in chunks keeps the sent prefix byte-identical between prunes; snapping to
        ///          an exchange keeps the prompt valid for the provider.
        [[nodiscard]] std::size_t alignToPruneBoundary(std::vector<Message> const & messages,
                                                       std::size_t index)
        {
            if (messages.size() < 2)
            {
                return 0;
            }
            auto const last = messages.size() - 1;
            index = std::clamp<std::size_t>(index, 1, last);
            while (index < last && !isPruneBoundary(messages, index))
            {
                ++index;
            }
            while (index > 1 && !isPruneBoundary(messages, index))
            {
                --index;
            }
            // Keeping every message is safer than sending a tool result without its call.
            return isPruneBoundary(messages, index) ? index : 0;
        }

        [[nodiscard]] bool withinRequestBudgets(Message const & msg,
                                                std::size_t fixedBytes,
                                                ContextPolicy const & policy)
        {
            std::size_t const tokens = (fixedBytes + 3) / 4 + estimateMessageTokens(msg);
            std::size_t const bytes = fixedBytes + requestBytes(msg);
            return (policy.maxContextTokens == 0 || tokens <= policy.maxContextTokens)
                   && (policy.maxPayloadBytes == 0 || bytes <= policy.maxPayloadBytes);
        }

        /// @brief Keep a valid UTF-8 prefix no longer than `maxBytes`
        [[nodiscard]] std::string utf8Prefix(std::string const & text, std::size_t maxBytes)
        {
            std::size_t cut = std::min(maxBytes, text.size());
            while (cut > 0 && cut < text.size()
                   && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u)
            {
                --cut;
            }
            return text.substr(0, cut);
        }

        /// @brief Reduce the last remaining message when whole-message pruning cannot fit it
        /// @details This is intentionally an overflow-only rewrite. Normal history filtering keeps
        ///          the append-only prefix byte-stable; here the opening goal is retained from the
        ///          front and images or large JSON payloads are replaced by small placeholders.
        bool reduceOversizedMessage(Message & msg,
                                    std::size_t fixedBytes,
                                    ContextPolicy const & policy,
                                    ContextBuildStats * stats)
        {
            if (withinRequestBudgets(msg, fixedBytes, policy))
            {
                return false;
            }
            bool reduced = false;
            for (auto & part : msg.parts)
            {
                if (auto * image = std::get_if<ImageContent>(&part);
                    image != nullptr && !image->data.empty())
                {
                    if (stats != nullptr)
                    {
                        ++stats->imagesDropped;
                        if (stats->imagesKept > 0)
                        {
                            --stats->imagesKept;
                        }
                        auto const bytes = image->data.size();
                        stats->imageBytesSent = stats->imageBytesSent >= bytes
                                                  ? stats->imageBytesSent - bytes
                                                  : 0;
                    }
                    part = TextContent{"[image omitted to fit request]"};
                    msg.cachedTokenEstimate = 0;
                    msg.cachedWireBytes = 0;
                    reduced = true;
                }
            }

            while (!withinRequestBudgets(msg, fixedBytes, policy))
            {
                Content * largest = nullptr;
                std::size_t largestBytes = 0;
                for (auto & part : msg.parts)
                {
                    std::size_t bytes = 0;
                    if (auto * text = std::get_if<TextContent>(&part))
                    {
                        bytes = text->text.size();
                    }
                    else if (std::holds_alternative<ToolCall>(part))
                    {
                        // Rewriting an old call's arguments can produce a call the provider cannot
                        // execute or match to its result. Leave it for the overflow diagnostic.
                        bytes = 0;
                    }
                    else if (auto * result = std::get_if<ToolResult>(&part))
                    {
                        bytes = result->value.dump().size();
                        if (bytes <= 64)
                        {
                            bytes = 0;
                        }
                    }
                    if (bytes > largestBytes)
                    {
                        largestBytes = bytes;
                        largest = &part;
                    }
                }
                if (largest == nullptr || largestBytes <= 1)
                {
                    break;
                }

                if (auto * text = std::get_if<TextContent>(largest))
                {
                    std::size_t const oldSize = text->text.size();
                    if (oldSize > 64)
                    {
                        constexpr char const * suffix = "\n...[truncated]";
                        std::size_t const target = oldSize / 2;
                        std::size_t const suffixSize = std::char_traits<char>::length(suffix);
                        std::size_t const prefixBytes = target > suffixSize
                                                          ? target - suffixSize
                                                          : 0;
                        text->text = utf8Prefix(text->text, prefixBytes)
                                   + (prefixBytes > 0 ? suffix : "");
                        if (text->text.size() >= oldSize)
                        {
                            text->text = "x";
                        }
                    }
                    else
                    {
                        text->text = "x";
                    }
                }
                else if (auto * result = std::get_if<ToolResult>(largest))
                {
                    std::size_t const oldSize = result->value.dump().size();
                    result->value = nlohmann::json{
                      {"truncated", true}, {"originalBytes", oldSize}};
                    if (stats != nullptr)
                    {
                        ++stats->toolResultsTruncated;
                    }
                }
                msg.cachedTokenEstimate = 0;
                msg.cachedWireBytes = 0;
                reduced = true;
            }
            return reduced;
        }
    } // namespace

    std::vector<Message> ContextBuilder::filterHistory(Conversation const & conversation,
                                                       PrivacySettings const & privacy,
                                                       ContextBuildStats * stats,
                                                       std::size_t fixedBytes) const
    {
        auto const & messages = conversation.messages();

        // History is append-only: a message that has been sent once is sent again unchanged. Sliding
        // windows (keep the newest N images, compact everything older) rewrite the oldest messages
        // every turn, which breaks the endpoint's prompt cache right after the tool block and makes it
        // re-prefill the whole conversation. Old content is dropped in whole messages instead, and in
        // chunks, so the sent prefix stays byte-identical between prunes.
        //
        // Pruning must not split a tool_use from its tool_result, so the cut moves back to the start
        // of the exchange the boundary falls inside.
        std::size_t firstSent = 0;
        if (m_policy.maxHistoryMessages > 0 && messages.size() > m_policy.maxHistoryMessages
            && messages.size() > 1)
        {
            std::size_t const excess = messages.size() - m_policy.maxHistoryMessages;
            std::size_t const chunks
              = (excess + m_policy.pruneChunkMessages - 1) / m_policy.pruneChunkMessages;
            std::size_t const requested = chunks * m_policy.pruneChunkMessages;
            // The opening message is the design request itself. It survives the message-count prune
            // because losing it makes the model forget the task; the payload-byte prune below may
            // still drop it, because a request the endpoint refuses accomplishes nothing at all.
            firstSent = alignToPruneBoundary(messages, requested);
        }

        if (m_policy.maxContextTokens > 0 && messages.size() > 1)
        {
            std::size_t totalTokens = (fixedBytes + 3) / 4;
            for (std::size_t i = firstSent; i < messages.size(); ++i)
            {
                totalTokens += estimateMessageTokens(messages[i]);
            }
            while (totalTokens > m_policy.maxContextTokens && firstSent + 1 < messages.size())
            {
                std::size_t const step = std::max<std::size_t>(1, m_policy.pruneChunkMessages / 2);
                std::size_t nextFirst =
                  alignToPruneBoundary(messages, std::min(messages.size() - 1, firstSent + step));
                if (nextFirst <= firstSent)
                {
                    break;
                }
                for (std::size_t i = firstSent; i < nextFirst; ++i)
                {
                    std::size_t const t = estimateMessageTokens(messages[i]);
                    totalTokens = (totalTokens > t) ? (totalTokens - t) : 0;
                }
                firstSent = nextFirst;
            }
        }

        // The request-body limit is a byte limit, not a token one, and no token budget reaches it: a
        // few full-size pictures are refused before their tokens are ever counted. This is also the
        // only budget that can drop the opening message, which is where the user's attachments live
        // and which every other prune is written to spare.
        if (m_policy.maxPayloadBytes > 0 && messages.size() > 1)
        {
            std::size_t totalBytes = fixedBytes;
            for (std::size_t i = firstSent; i < messages.size(); ++i)
            {
                totalBytes += requestBytes(messages[i]);
            }
            while (totalBytes > m_policy.maxPayloadBytes && firstSent + 1 < messages.size())
            {
                std::size_t const step = std::max<std::size_t>(1, m_policy.pruneChunkMessages / 2);
                // The opening message is spared until everything else is gone: losing the design
                // request makes the model forget the task, but a request the endpoint refuses is worse.
                std::size_t const limit
                  = (firstSent == 0 && messages.size() > 2) ? messages.size() - 1 : messages.size();
                std::size_t nextFirst =
                  alignToPruneBoundary(messages, std::min(limit, firstSent + step));
                if (nextFirst <= firstSent)
                {
                    break;
                }
                for (std::size_t i = firstSent; i < nextFirst; ++i)
                {
                    std::size_t const b = requestBytes(messages[i]);
                    totalBytes = (totalBytes > b) ? (totalBytes - b) : 0;
                }
                firstSent = nextFirst;
            }
        }

        bool const imagesAllowed =
          (privacy.allowViewportImages || privacy.allowReferenceImages) && !m_policy.dropHistoryImages;
        auto const countAllowedImages = [&messages, &privacy](std::size_t from, std::size_t to) {
            std::size_t count = 0;
            for (std::size_t i = from; i < to; ++i)
            {
                for (auto const & part : messages[i].parts)
                {
                    if (auto const * image = std::get_if<ImageContent>(&part);
                        image != nullptr && isImageAllowed(*image, privacy))
                    {
                        ++count;
                    }
                }
            }
            return count;
        };
        if (imagesAllowed && m_policy.maxImagesInHistory > 0 && messages.size() > 1)
        {
            // Images are the most expensive payload in the window. Dropping them by rewriting an old
            // message into a placeholder would change bytes that were already sent, so the whole
            // message goes away instead: the remaining window is a suffix of what was sent before.
            std::size_t const chunk = std::max<std::size_t>(1, m_policy.imagePruneChunk);
            std::size_t windowImages = countAllowedImages(firstSent, messages.size());
            while (windowImages > m_policy.maxImagesInHistory && firstSent + 1 < messages.size())
            {
                std::size_t nextFirst =
                  alignToPruneBoundary(messages, std::min(messages.size() - 1, firstSent + chunk));
                if (nextFirst <= firstSent)
                {
                    break;
                }
                std::size_t const dropped = countAllowedImages(firstSent, nextFirst);
                windowImages -= dropped;
                firstSent = nextFirst;
                if (stats != nullptr)
                {
                    stats->imagesDropped += dropped;
                }
            }
        }

        std::map<std::string, std::string> toolNamesByCallId;
        for (auto const & msg : messages)
        {
            for (auto const & part : msg.parts)
            {
                if (auto const * call = std::get_if<ToolCall>(&part))
                {
                    toolNamesByCallId[call->id] = call->name;
                }
            }
        }

        std::vector<Message> filtered;
        filtered.reserve(messages.size() - firstSent);
        for (std::size_t i = firstSent; i < messages.size(); ++i)
        {
            Message const & msg = messages[i];
            std::size_t imagesBefore = 0;
            for (auto const & part : msg.parts)
            {
                imagesBefore += std::holds_alternative<ImageContent>(part) ? 1u : 0u;
            }
            bool droppedPart = false;
            Message out = filterMessageForPrivacy(msg, privacy, toolNamesByCallId, &droppedPart);
            if (m_policy.dropHistoryImages)
            {
                for (auto & part : out.parts)
                {
                    if (std::holds_alternative<ImageContent>(part))
                    {
                        part = TextContent{"[image omitted by context policy]"};
                        droppedPart = true;
                    }
                }
            }
            std::size_t imagesAfter = 0;
            for (auto const & part : out.parts)
            {
                imagesAfter += std::holds_alternative<ImageContent>(part) ? 1u : 0u;
            }
            if (stats != nullptr)
            {
                stats->imagesDropped += imagesBefore - imagesAfter;
            }
            // Privacy redaction and part removal invalidate both cached measurements.
            out.cachedTokenEstimate = 0;
            out.cachedWireBytes = 0;
            if (!out.parts.empty())
            {
                for (auto const & part : out.parts)
                {
                    if (auto const * image = std::get_if<ImageContent>(&part))
                    {
                        if (stats != nullptr)
                        {
                            ++stats->imagesKept;
                            stats->imageBytesSent += image->data.size();
                        }
                    }
                }
                filtered.push_back(std::move(out));
            }
        }

        if (stats != nullptr)
        {
            stats->messagesSent = filtered.size();
            stats->messagesPruned = firstSent;
            stats->firstSent = firstSent;
        }
        // If pruning whole exchanges still leaves kept messages over maxContextTokens (e.g. a single
        // huge ToolResult at the tail), truncate oversized ToolResult payloads so the request fits.
        // Oldest first, and the newest results are kept intact: they are the evidence the model is
        // about to act on, while the oldest ones already did their job.
        if (m_policy.maxContextTokens > 0 && !filtered.empty())
        {
            std::size_t keptTokens = (fixedBytes + 3) / 4;
            for (auto const & m : filtered)
            {
                keptTokens += estimateMessageTokens(m);
            }
            if (keptTokens > m_policy.maxContextTokens)
            {
                constexpr std::size_t kTruncatedToolResultChars = 1024;
                constexpr std::size_t kKeepRecentToolResults = 4;
                std::size_t recentKept = 0;
                for (auto it = filtered.rbegin();
                     it != filtered.rend() && keptTokens > m_policy.maxContextTokens;
                     ++it)
                {
                    for (auto & part : it->parts)
                    {
                        auto * tr = std::get_if<ToolResult>(&part);
                        if (tr == nullptr)
                        {
                            continue;
                        }
                        if (recentKept < kKeepRecentToolResults)
                        {
                            ++recentKept;
                            continue;
                        }
                        std::string const dumped = tr->value.dump();
                        if (dumped.size() <= kTruncatedToolResultChars)
                        {
                            continue;
                        }
                        tr->value = nlohmann::json{
                          {"truncated", true},
                          {"originalBytes", dumped.size()},
                          {"preview", dumped.substr(0, kTruncatedToolResultChars)}};
                        it->cachedTokenEstimate = 0;
                        it->cachedWireBytes = 0;
                        if (stats != nullptr)
                        {
                            ++stats->toolResultsTruncated;
                        }
                        std::size_t const reclaimed
                          = (dumped.size() - kTruncatedToolResultChars + 3) / 4;
                        keptTokens = reclaimed < keptTokens ? keptTokens - reclaimed : 0;
                    }
                }
            }
        }

        // If the final retained message cannot be removed by suffix pruning, reduce only that
        // message when an explicit token or byte budget requires it. The other messages are fixed
        // for this pass, so a large tail tool result is recoverable even when its call must remain
        // paired with it. If the fixed overhead alone is too large, leave content intact and let
        // AgentLoop report the specific failure.
        bool const fixedOverflows =
          (m_policy.maxContextTokens > 0 && (fixedBytes + 3) / 4 >= m_policy.maxContextTokens)
          || (m_policy.maxPayloadBytes > 0 && fixedBytes >= m_policy.maxPayloadBytes);
        if (!fixedOverflows && !filtered.empty()
            && (m_policy.maxContextTokens > 0 || m_policy.maxPayloadBytes > 0))
        {
            std::size_t otherBytes = fixedBytes;
            for (std::size_t i = 0; i + 1 < filtered.size(); ++i)
            {
                otherBytes += requestBytes(filtered[i]);
            }
            (void) reduceOversizedMessage(filtered.back(), otherBytes, m_policy, stats);
        }
        return filtered;
    }

} // namespace gladius::agent
