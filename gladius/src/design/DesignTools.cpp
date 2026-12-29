#include "DesignTools.h"
#include "DesignToolsInternal.h"
#include "SurfaceInspection.h"

#include <algorithm>
#include <string>
#include <vector>

namespace gladius::design
{
    namespace
    {
        /// @brief Tools a geometry-only host keeps; the rest is not registered at all
        /// @details Every definition is re-sent on every model turn, so the tool list is a fixed
        ///          per-turn cost. A host that only models geometry has no use for the planning,
        ///          knowledge, checkpoint, and variant-selection tools.
        constexpr char const * const kGeometryOnlySurface[] = {"add_part_from_function",
                                                              "begin_edit",
                                                              "capture_viewport",
                                                              "commit_edit",
                                                              "ensure_output_chain",
                                                              "export_library_item",
                                                              "finish_design",
                                                              "get_model_summary",
                                                              "get_program_snippet",
                                                              "get_program_validation",
                                                              "get_library_item",
                                                              "import_library_item",
                                                              "inspect_plane_intersection",
                                                              "inspect_surface_point",
                                                              "measure_wall_thickness",
                                                              "scan_wall_thickness",
                                                              "scan_wall_thickness",
                                                              "remove_part",
                                                              "list_skills",
                                                              "load_skill",
                                                              "request_visual_review",
                                                              "search_library_items",
                                                              "set_preview_target",
                                                              "set_program_snippet",
                                                              "set_program_snippets"};

        /// @brief Continuous live-assembly develop: geometry tools plus bounds/checklist/ask_user
        constexpr char const * const kContinuousDevelopSurface[] = {"add_part_from_function",
                                                                    "ask_user",
                                                                    "begin_edit",
                                                                    "capture_viewport",
                                                                    "commit_edit",
                                                                    "create_design_plan",
                                                                    "ensure_output_chain",
                                                                    "export_library_item",
                                                                    "finish_design",
                                                                    "get_bounding_box",
                                                                    "get_design_plan",
                                                                    "get_library_item",
                                                                    "get_model_summary",
                                                                    "get_program_snippet",
                                                                    "get_program_validation",
                                                                    "import_library_item",
                                                                    "inspect_plane_intersection",
                                                                    "inspect_surface_point",
                                                                    "list_skills",
                                                                    "list_todos",
                                                                    "load_skill",
                                                                    "measure_thickness",
                                                                    "measure_wall_thickness",
                                                                    "scan_wall_thickness",
                                                                    "remove_part",
                                                                    "request_visual_review",
                                                                    "reclassify_checklist_entry",
                                                                    "rollback_edit",
                                                                    "search_library_items",
                                                                    "set_preview_target",
                                                                    "set_program_snippet",
                                                                    "set_program_snippets",
                                                                    "update_design_plan",
                                                                    "update_todo_item",
                                                                    "validate_program_snippet"};

        /// @brief Concept loop: read the design, ground a plan, write it; no geometry changes
        constexpr char const * const kConceptSurface[] = {"ask_user",
                                                          "create_design_plan",
                                                          "get_bounding_box",
                                                          "get_children",
                                                          "get_design_plan",
                                                          "get_design_summary",
                                                          "get_library_item",
                                                          "get_model_summary",
                                                          "get_node",
                                                          "list_todos",
                                                          "report_subtask",
                                                          "search_library_items",
                                                          "update_design_plan"};

        /// @brief Requirement engineer: writes requirements and the acceptance checklist only
        constexpr char const * const kRequirementsSurface[] = {"add_requirement",
                                                               "ask_user",
                                                               "create_todo_list",
                                                               "add_todo_item",
                                                               "update_todo_item",
                                                               "list_todos",
                                                               "get_design_summary",
                                                               "get_model_summary",
                                                               "report_subtask",
                                                               "search_knowledge",
                                                               "get_knowledge",
                                                               "set_manufacturing_process"};

        /// @brief Decomposer: builds the tree and its contracts, never touches geometry
        constexpr char const * const kDecompositionSurface[] = {"add_function",
                                                                "add_requirement",
                                                                "add_todo_item",
                                                                "ask_user",
                                                                "activate_configuration",
                                                                "create_configuration",
                                                                "create_variant",
                                                                "define_interface",
                                                                "get_children",
                                                                "get_design_summary",
                                                                "get_model_summary",
                                                                "get_node",
                                                                "list_todos",
                                                                "report_subtask",
                                                                "search_knowledge",
                                                                "get_knowledge",
                                                                "update_todo_item"};

        /// @brief Component designer: models one scoped node, cannot complete the design
        constexpr char const * const kComponentSurface[] = {"ask_user",
                                                            "begin_edit",
                                                            "capture_viewport",
                                                            "commit_edit",
                                                            "get_bounding_box",
                                                            "get_children",
                                                            "get_library_item",
                                                            "get_model_summary",
                                                            "get_node",
                                                            "get_program_snippet",
                                                            "get_program_validation",
                                                            "import_library_item",
                                                            "inspect_plane_intersection",
                                                            "inspect_surface_point",
                                                            "measure_thickness",
                                                            "measure_wall_thickness",
                                                            "preview_component",
                                                            "request_visual_review",
                                                            "restore_main",
                                                            "search_knowledge",
                                                            "get_knowledge",
                                                            "search_library_items",
                                                            "set_preview_target",
                                                            "report_component",
                                                            "set_program_snippet",
                                                            "set_program_snippets",
                                                            "update_todo_item"};

        /// @brief Librarian: sees the whole catalogue and imports what the components need
        constexpr char const * const kLibrarianSurface[] = {"get_children",
                                                            "get_library_item",
                                                            "get_model_summary",
                                                            "get_node",
                                                            "get_program_snippet",
                                                            "get_program_validation",
                                                            "import_library_item",
                                                            "list_skills",
                                                            "load_skill",
                                                            "report_library_selection",
                                                            "search_library_items"};

        /// @brief Product owner: reviews the iteration and decides what happens next
        constexpr char const * const kProductOwnerSurface[] = {"ask_user",
                                                               "get_children",
                                                               "get_design_summary",
                                                               "get_model_summary",
                                                               "get_node",
                                                               "get_program_snippet",
                                                               "get_program_validation",
                                                               "report_iteration_decision",
                                                               "request_visual_review",
                                                               "search_library_items",
                                                               "set_preview_target",
                                                               "update_todo_item"};

        /// @brief Review gate: reads, one capture and verdicts; geometry stays untouched
        constexpr char const * const kReviewSurface[] = {"add_requirement",
                                                         "add_variant_feedback",
                                                         "ask_user",
                                                         "capture_viewport",
                                                         "check_printability",
                                                         "get_manufacturing_rules",
                                                         "list_manufacturing_rule_sets",
                                                         "get_children",
                                                         "get_bounding_box",
                                                         "get_design_summary",
                                                         "get_model_summary",
                                                         "get_node",
                                                         "get_program_snippet",
                                                         "get_program_validation",
                                                         "inspect_plane_intersection",
                                                         "inspect_surface_point",
                                                         "measure_thickness",
                                                         "measure_wall_thickness",
                                                         "reject_variant",
                                                         "set_component_evaluation",
                                                         "set_preview_target",
                                                         "update_todo_item"};

        /// @brief Integrator: rewrites the root main function around the frozen components only
        /// @details Read tools plus snippet edit/validate; no viewport, planning, library or
        ///          finish tools, so the run stays a small bounded editing conversation.
        constexpr char const * const kIntegratorSurface[] = {"begin_edit",
                                                             "commit_edit",
                                                             "ensure_output_chain",
                                                             "get_children",
                                                             "get_model_summary",
                                                             "get_node",
                                                             "get_program_snippet",
                                                             "get_program_validation",
                                                             "list_skills",
                                                             "load_skill",
                                                             "set_program_snippet",
                                                             "set_program_snippets",
                                                             "validate_program_snippet"};
    } // namespace

    std::span<char const * const> toolSurfaceAllowlist(DesignToolSurface surface)
    {
        switch (surface)
        {
        case DesignToolSurface::Full:
            return {};
        case DesignToolSurface::GeometryOnly:
            return kGeometryOnlySurface;
        case DesignToolSurface::ContinuousDevelop:
            return kContinuousDevelopSurface;
        case DesignToolSurface::Concept:
            return kConceptSurface;
        case DesignToolSurface::Requirements:
            return kRequirementsSurface;
        case DesignToolSurface::Decomposition:
            return kDecompositionSurface;
        case DesignToolSurface::Component:
            return kComponentSurface;
        case DesignToolSurface::Review:
            return kReviewSurface;
        case DesignToolSurface::ProductOwner:
            return kProductOwnerSurface;
        case DesignToolSurface::Librarian:
            return kLibrarianSurface;
        case DesignToolSurface::Integrator:
            return kIntegratorSurface;
        }
        return {};
    }

    void registerDesignTools(tools::ToolRegistry & registry,
                             DesignToolContext & ctx,
                             DesignToolSurface surface)
    {
        std::span<char const * const> const allowlist = toolSurfaceAllowlist(surface);

        detail::registerDesignGraphTools(registry, ctx);
        detail::registerDesignModelTools(registry, ctx);
        detail::registerDesignLibraryTools(registry, ctx);
        detail::registerDesignPlanningTools(registry, ctx);
        detail::registerDesignValidationTools(registry, ctx);
        if (ctx.document)
        {
            registerSurfaceInspectionTools(registry, *ctx.document);
        }

        // A tool the host cannot serve is worse than no tool: the agent spends turns on calls
        // that always fail. Viewport capture needs a callback attached to this context.
        if (!ctx.captureViewport)
        {
            (void) registry.unregisterTool("capture_viewport");
        }
        if (!ctx.captureViewport || !ctx.visualJudge)
        {
            (void) registry.unregisterTool("request_visual_review");
        }

        if (!allowlist.empty())
        {
            std::vector<std::string> dropped;
            for (auto const & def : registry.definitions())
            {
                bool const keep = std::any_of(allowlist.begin(),
                                              allowlist.end(),
                                              [&def](char const * const name)
                                              { return def.name == name; });
                if (!keep)
                {
                    dropped.push_back(def.name);
                }
            }
            for (auto const & name : dropped)
            {
                (void)registry.unregisterTool(name);
            }
        }

        auto const allowlistHasTool = [&allowlist](char const * const name)
        {
            return allowlist.empty()
                   || std::any_of(allowlist.begin(), allowlist.end(), [name](char const * const candidate)
                                  { return std::string{candidate} == name; });
        };
        bool const allowsSkillDiscovery = ctx.skills != nullptr
                                          && allowlistHasTool("list_skills")
                                          && allowlistHasTool("load_skill");
        if (!allowsSkillDiscovery)
        {
            (void) registry.unregisterTool("list_skills");
            (void) registry.unregisterTool("load_skill");
            return;
        }

        // Filter against the final role surface before registering discovery. Adding discovery
        // tools cannot change skill availability because none of the skills require them.
        auto availableSkills = ctx.skills->availableSkills(registry);
        if (availableSkills.empty())
        {
            (void) registry.unregisterTool("list_skills");
            (void) registry.unregisterTool("load_skill");
            return;
        }
        detail::registerDesignSkillTools(registry, std::move(availableSkills));
    }
} // namespace gladius::design
