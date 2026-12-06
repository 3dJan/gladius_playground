#include "SkillLoader.h"

#include <sstream>

namespace gladius::agent
{
    SkillLoader::SkillLoader()
    {
        registerSkill(
          {"sdf-modeling",
           "Complete reference for the Gladius snippet language: types, operators, built-in functions, statements, locals, control flow, and SDF modeling rules.",
           "# Gladius Snippet Language Reference\n"
           "\n"
           "## Function Structure\n"
           "- Every function block starts with `// Function: name (ID: n)` on the line above its signature.\n"
           "- Signatures: `float name_ID(vec3 pos, float r) { ... }` or multi-output `(float shape, vec3 color) name_ID(vec3 pos) { ... }`.\n"
           "- The root function is `main (ID: 3)` with signature `(vec3 color, float shape) main_3(vec3 pos)`.\n"
           "- Call helpers by qualified name: `sphere_5(pos, 5.0)`.\n"
           "\n"
           "## Types and Operators\n"
           "- Types: `float`, `vec3`. No `vec2`, `vec4`, `int`, `bool`, or matrices.\n"
           "- Operators: `+ - * /` (element-wise for vec3). No `^` (use `pow`). No bitwise ops.\n"
           "- Component access: `pos.x`, `pos.y`, `pos.z`.\n"
           "- Constructors: `vec3(x, y, z)`.\n"
           "\n"
           "## Built-in Functions\n"
           "- Trig: `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`.\n"
           "- Math: `sqrt`, `abs`, `exp`, `log`, `pow`, `mod`, `fmod`, `min`, `max`, `clamp`, `sign`, `round`, `floor`, `ceil`, `fract`.\n"
           "- Vector: `dot`, `cross`, `length`.\n"
           "- No `step()` (use `clamp(-sdf * 100.0, 0.0, 1.0)` for membership masks).\n"
           "\n"
           "## Statements and Control Flow\n"
           "- Typed assignments: `float name = expr;` or `vec3 name = expr;`. Reference locals by plain name, NEVER `in_name`.\n"
           "- `return expr;` at the end of the body.\n"
           "- `if` requires fully braced form: `if (a < b) { v = x; } else { v = y; }` (converts to select nodes). The shorthand `if (cond) a else b` is NOT parsed.\n"
           "- No `for`, `while`, or recursion. Express repetition with `mod()` or `finiteRepetition()`, conditionals with `min`/`max`/`clamp`, and split complex shapes into helper functions.\n"
           "\n"
           "## SDF Modeling Rules\n"
           "- `shape < 0` is inside the solid, `shape > 0` is outside.\n"
           "- `min(a, b)` is UNION, `max(a, b)` is INTERSECTION, `max(a, -b)` is DIFFERENCE (never invert min/max; `b` must be positive outside / negative inside).\n"
           "- Give mated solids >= 1.5 mm overlap (never zero-thickness coincident faces). Inset hole/perforation gates from free edges by >= holeRadius + 2 mm.\n"
           "- Keep displacement low-frequency and small-amplitude: for `A * sin(w * x)`, keep `A * w < 0.3` to preserve the Lipschitz bound the ray-marcher assumes.\n"
           "- Prefer library primitives and CSG (`sphere_5`, `box_4`, `csg/smooth_union`) over hand-rolled math; inspect signatures with `get_program_snippet` before sizing.\n"
           "\n"
           "## Anti-patterns\n"
           "- Flat scene union in `main` with 20+ branches: group by space, gate with a cheap bounding SDF (`length(p - center) - radius`).\n"
           "- Copy-paste variants: one parameterized function called with different args, not three near-identical functions.\n"
           "- Hand-placed duplicates: use `operations/polar_repetition` or `operations/symmetryX|Y|Z` for radial/mirrored arrays.\n"
           "- Deep min/max chains: import `csg/smooth_union` instead of writing polynomial blends inline.\n"
           "- Volumetric noise in the shape channel: use it for color or a custom property, not `shape`.\n"});

        registerSkill(
          {"library-reuse",
           "How to inventory required parts/functions, search the Gladius library, and import reusable items.",
           "# Library Reuse Workflow\n"
           "1. Call `add_function` to list every required part/feature before writing geometry.\n"
           "2. For each item, call `search_library_items` with one keyword at a time (the part or feature name). It returns ranked, compact, paged hits.\n"
           "3. Call `get_library_item(category, name)` only for a hit you are considering; it returns the full description, tags and function names.\n"
           "4. Decide explicitly: REUSE from library (`import_library_item`) or CREATE new.\n"
           "5. Call `import_library_item(category, name)` to merge reusable functions into the active document, then inspect the returned function signature and call it from `main` in `set_program_snippet`.\n"
           "6. Never page through the whole library: search, inspect one candidate, import or move on.\n"});

        registerSkill(
          {"morphological-design",
           "Systematic functional decomposition, morphological box variants, compatibility, and multi-fidelity refinement.",
           "# Morphological & Variant-Driven Design\n"
           "1. Capture requirements with `add_requirement`.\n"
           "2. Decompose into functions/components with `add_function`.\n"
           "3. Propose 2-3 solution principles per key function with `create_variant` at `envelope` fidelity first.\n"
           "4. Combine compatible variants into configurations (`create_configuration`, `activate_configuration`).\n"
           "5. Freeze finalized components (`freeze_component`), refine geometry with `set_program_snippet`, verify with `capture_viewport`, and call `finish_design`.\n"});
    }

    void SkillLoader::registerSkill(SkillInfo skill)
    {
        for (auto & existing : m_skills)
        {
            if (existing.name == skill.name)
            {
                existing = std::move(skill);
                return;
            }
        }
        m_skills.push_back(std::move(skill));
    }

    std::optional<SkillInfo> SkillLoader::findSkill(std::string const & name) const
    {
        for (auto const & s : m_skills)
        {
            if (s.name == name)
            {
                return s;
            }
        }
        return std::nullopt;
    }

    std::string SkillLoader::summarizeForPrompt() const
    {
        if (m_skills.empty())
        {
            return {};
        }
        std::ostringstream out;
        for (auto const & s : m_skills)
        {
            out << "- " << s.name;
            if (!s.description.empty())
            {
                out << ": " << s.description;
            }
            out << "\n";
        }
        return out.str();
    }
} // namespace gladius::agent
