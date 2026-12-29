#include "DesignSession.h"

#include "../Document.h"
#include "../design/DesignTools.h"
#include "../tools/ToolExecutor.h"
#include "../tools/ToolRegistry.h"
#include "KnowledgeStore.h"
#include "SafeSnapshotWriter.h"
#include "SkillLoader.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <sstream>

namespace gladius::agent
{
    namespace
    {
        /// @brief Todo summary that hides items whose scoped entries point at nodes no longer in the graph
        /// @details A run resumed after a failed/older session can carry todos scoped to deleted nodes
        ///          (e.g. level_0/stack_assembly). Showing them makes the model invent nodes to satisfy
        ///          them, so they are collapsed into one stale-count line instead.
        std::string summarizeTodosForGraph(design::TodoStore const & todos,
                                            design::DesignGraph const & graph)
        {
            std::ostringstream out;
            std::size_t staleItems = 0;
            for (auto const & item : todos.items())
            {
                if (!item.checklist.empty())
                {
                    bool anyVisible = false;
                    for (auto const & entry : item.checklist)
                    {
                        if (entry.scopeNodeId.empty()
                            || graph.findNode(entry.scopeNodeId) != nullptr)
                        {
                            anyVisible = true;
                            break;
                        }
                    }
                    if (!anyVisible)
                    {
                        ++staleItems;
                        continue;
                    }
                }
                out << "- [" << design::toString(item.status) << "] " << item.id << ": "
                    << item.title;
                if (!item.checklist.empty())
                {
                    std::size_t doneCount = 0;
                    for (auto const & entry : item.checklist)
                    {
                        if (entry.checked)
                        {
                            ++doneCount;
                        }
                    }
                    out << " (" << doneCount << "/" << item.checklist.size() << " checks)";
                }
                out << "\n";
            }
            if (staleItems > 0)
            {
                out << "- (" << staleItems
                    << " stale todo item(s) scoped to missing nodes omitted)\n";
            }
            return out.str();
        }

        bool hasScopedChecklistEntry(design::TodoStore const & todos, std::string const & nodeId)
        {
            for (auto const & item : todos.items())
            {
                for (auto const & entry : item.checklist)
                {
                    if (entry.scopeNodeId == nodeId)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        bool hasVisualScopedChecklistEntry(design::TodoStore const & todos,
                                            std::string const & nodeId)
        {
            for (auto const & item : todos.items())
            {
                for (auto const & entry : item.checklist)
                {
                    if (entry.scopeNodeId == nodeId && entry.kind == design::ChecklistKind::Visual)
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        bool hasInterfaceOnAnyVariant(design::DesignGraph const & graph,
                                      design::DesignNode const & node)
        {
            for (auto const & variantId : node.variantIds)
            {
                if (auto const * variant = graph.findVariant(variantId);
                    variant != nullptr && !variant->interfaces.empty())
                {
                    return true;
                }
            }
            return false;
        }

        /// @brief Writes a phase, completion and plan record for the concept loop into the developer trace
        void recordConceptTrace(trace::AgentTraceRecorder * trace,
                                std::int64_t startedMark,
                                SessionPhaseOutcome const & outcome,
                                std::string const & gateError,
                                design::DesignGraph const & graph)
        {
            if (trace == nullptr)
            {
                return;
            }
            trace->recordPhase("concept", startedMark,
                               {{"completed", outcome.completed},
                                {"modelTurns", outcome.modelTurns},
                                {"toolCalls", outcome.toolCalls}});
            if (!outcome.error.empty())
            {
                trace->recordNote("concept_phase_incomplete",
                                  {{"error", outcome.error}, {"modelTurns", outcome.modelTurns}});
            }
            if (!gateError.empty())
            {
                trace->recordNote("concept_plan_gate_failed", {{"gate", gateError}});
            }
            nlohmann::json planRecord = {{"derivedByHarness", graph.plan().derivedByHarness()},
                                         {"planCreated", !graph.plan().empty()},
                                         {"conceptTurns", outcome.modelTurns},
                                         {"conceptToolCalls", outcome.toolCalls},
                                         {"plan", graph.plan().toJson()}};
            trace->recordNote("design_plan", std::move(planRecord));
        }

        bool isLeaf(design::DesignNode const & node)
        {
            return node.children.empty()
                   && (node.type == design::DesignNodeType::Function
                       || node.type == design::DesignNodeType::Component
                       || node.type == design::DesignNodeType::Feature);
        }

        /// @brief Collect solid leaves below a node, skipping features that may depend on each other
        void collectSolidLeaves(design::DesignGraph const & graph,
                                std::string const & nodeId,
                                std::vector<std::string> & out)
        {
            auto const * node = graph.findNode(nodeId);
            if (node == nullptr)
            {
                return;
            }
            if (node->children.empty())
            {
                if (node->type != design::DesignNodeType::Feature)
                {
                    out.push_back(nodeId);
                }
                return;
            }
            for (auto const & child : node->children)
            {
                collectSolidLeaves(graph, child, out);
            }
        }

        /// @brief Clips free text to a prompt-friendly length
        std::string clipText(std::string const & text, std::size_t maxChars)
        {
            if (text.size() <= maxChars)
            {
                return text;
            }
            return text.substr(0, maxChars) + "...";
        }

        /// @brief One compact catalogue line: category/name, description, tags and functions
        std::string renderLibraryEntry(design::LibraryEntry const & entry)
        {
            std::ostringstream out;
            out << "- " << entry.category << "/" << entry.name;
            if (!entry.description.empty())
            {
                out << ": " << clipText(entry.description, 160);
            }
            if (!entry.tags.empty())
            {
                out << " [tags:";
                for (std::size_t i = 0; i < std::min<std::size_t>(entry.tags.size(), 6); ++i)
                {
                    out << " " << entry.tags[i];
                }
                out << "]";
            }
            if (!entry.functionNames.empty())
            {
                out << " [functions:";
                for (std::size_t i = 0;
                     i < std::min<std::size_t>(entry.functionNames.size(), 6);
                     ++i)
                {
                    out << " " << entry.functionNames[i];
                }
                out << "]";
            }
            out << "\n";
            return out.str();
        }

        /// @brief Appends the librarian's selection to the matching component tasks
        void mergeLibrarySelection(
          std::vector<ComponentTask> & tasks,
          std::map<std::string, std::vector<design::LibraryRef>> const & selection)
        {
            for (auto & task : tasks)
            {
                auto const it = selection.find(task.nodeId);
                if (it == selection.end())
                {
                    continue;
                }
                for (auto const & ref : it->second)
                {
                    bool const duplicate = std::any_of(
                      task.libraryCandidates.begin(),
                      task.libraryCandidates.end(),
                      [&ref](design::LibraryRef const & existing)
                      {
                          return existing.category == ref.category && existing.name == ref.name
                                 && existing.functionId == ref.functionId;
                      });
                    if (!duplicate)
                    {
                        task.libraryCandidates.push_back(ref);
                    }
                }
            }
        }
    } // namespace

    std::string requirementsPhaseGate(design::DesignGraph const & graph,
                                      design::TodoStore const & todos)
    {
        if (graph.requirements().empty())
        {
            return "Requirements phase incomplete: no requirement was added. Use add_requirement "
                   "for every verifiable statement.";
        }
        bool hasChecklistEntry = false;
        for (auto const & item : todos.items())
        {
            if (!item.checklist.empty())
            {
                hasChecklistEntry = true;
                break;
            }
        }
        if (!hasChecklistEntry)
        {
            return "Requirements phase incomplete: the todo list has no acceptance checklist "
                   "entry. Create one with create_todo_list/add_todo_item, naming the concrete "
                   "measurement and threshold.";
        }
        return {};
    }

    std::string decompositionPhaseGate(design::DesignGraph const & graph,
                                       design::TodoStore const & todos)
    {
        std::size_t leafCount = 0;
        for (auto const & entry : graph.nodes())
        {
            if (isLeaf(entry.second))
            {
                ++leafCount;
            }
        }
        // A single-leaf design has nothing to mate with, so an interface would only be invented
        // ceremony; from two leaves on, mating contracts are required.
        bool const interfacesRequired = leafCount > 1;
        auto isDeclarativeFeature = [&graph](design::DesignNode const & node)
        {
            if (node.type != design::DesignNodeType::Feature || node.targets.size() < 2)
            {
                return false;
            }
            return std::all_of(node.targets.begin(),
                                node.targets.end(),
                                [&graph](std::string const & targetId)
                                {
                                    auto const * target = graph.findNode(targetId);
                                    return target != nullptr && isLeaf(*target)
                                           && target->type != design::DesignNodeType::Feature;
                                });
        };
        auto hasUsableInterface = [&graph](design::DesignNode const & node)
        {
            if (auto const active = graph.activeConfiguration(); active.has_value())
            {
                if (auto const it = active->selectedVariants.find(node.id);
                    it != active->selectedVariants.end())
                {
                    if (auto const * variant = graph.findVariant(it->second); variant != nullptr)
                    {
                        return !variant->interfaces.empty();
                    }
                }
            }
            return hasInterfaceOnAnyVariant(graph, node);
        };
        bool const hasActiveConfiguration = graph.activeConfiguration().has_value();
        std::vector<std::string> gaps;
        for (auto const & [nodeId, node] : graph.nodes())
        {
            if (!isLeaf(node))
            {
                continue;
            }
            // A declarative boolean Feature node (e.g. intersection/difference over two targets)
            // is composed deterministically by DesignOrchestrator and does not need its own
            // variant, interface, or leaf checklist. Features targeting an ancestor or another
            // Feature are real leaves and must carry their own contract.
            if (isDeclarativeFeature(node))
            {
                continue;
            }
            std::vector<std::string> missing;
            if (node.variantIds.empty())
            {
                missing.push_back("a variant (create_variant)");
            }
            else if (interfacesRequired && !hasUsableInterface(node))
            {
                missing.push_back("an interface (define_interface)");
            }
            if (interfacesRequired && !hasActiveConfiguration)
            {
                missing.push_back("an active configuration (create_configuration + "
                                   "activate_configuration)");
            }
            if (!hasScopedChecklistEntry(todos, nodeId))
            {
                missing.push_back("a checklist entry scoped to " + nodeId
                                  + " (add_todo_item whose checklist entries carry scopeNodeId)");
            }
            else if (hasVisualScopedChecklistEntry(todos, nodeId))
            {
                missing.push_back("a measurable checklist entry for " + nodeId
                                  + " (a component run has no vision judge, so a scoped visual "
                                    "entry can never be verified)");
            }
            if (!missing.empty() && gaps.size() < 6)
            {
                std::string line = "'" + node.name + "' (" + nodeId + ") misses ";
                for (std::size_t i = 0; i < missing.size(); ++i)
                {
                    if (i > 0)
                    {
                        line += ", ";
                    }
                    line += missing[i];
                }
                gaps.push_back(std::move(line));
            }
        }
        if (leafCount == 0)
        {
            return "Decomposition incomplete: there is no leaf node. Split the design with "
                   "add_function until every leaf is modellable by one snippet.";
        }
        std::vector<std::string> uncoveredRequirements;
        for (auto const & requirement : graph.requirements())
        {
            if (!requirement.mandatory)
            {
                continue;
            }
            bool const covered = std::any_of(
              graph.nodes().begin(),
              graph.nodes().end(),
              [&requirement](auto const & entry)
              {
                  auto const & addressed = entry.second.addressedRequirements;
                  return std::find(addressed.begin(), addressed.end(), requirement.id)
                         != addressed.end();
              });
            if (!covered)
            {
                uncoveredRequirements.push_back(requirement.id);
            }
        }
        if (!uncoveredRequirements.empty())
        {
            std::string ids;
            for (std::size_t i = 0; i < uncoveredRequirements.size() && i < 8; ++i)
            {
                if (i > 0)
                {
                    ids += ", ";
                }
                ids += uncoveredRequirements[i];
            }
            std::string line = "mandatory requirement(s) " + ids
                                + " are not addressed by any node (pass addressedRequirements to "
                                  "add_function)";
            if (gaps.size() < 6)
            {
                gaps.push_back(std::move(line));
            }
        }
        if (!gaps.empty())
        {
            std::string message =
              "Decomposition incomplete: ";
            for (std::size_t i = 0; i < gaps.size(); ++i)
            {
                if (i > 0)
                {
                    message += "; ";
                }
                message += gaps[i];
            }
            message += ". Add the missing items and report again.";
            return message;
        }
        return {};
    }

    namespace
    {
        std::string lowered(std::string text)
        {
            std::transform(text.begin(),
                           text.end(),
                           text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        /// @brief True when either text mentions the other, case-insensitively
        bool mentions(std::string const & haystack, std::string const & needle)
        {
            if (haystack.empty() || needle.empty())
            {
                return false;
            }
            return lowered(haystack).find(lowered(needle)) != std::string::npos
                   || lowered(needle).find(lowered(haystack)) != std::string::npos;
        }

        bool isKnownVerificationTool(std::string const & anchor)
        {
            static constexpr char const * kTools[] = {"check_printability",
                                                      "get_bounding_box",
                                                      "inspect_plane_intersection",
                                                      "measure_thickness",
                                                      "validate_program_snippet",
                                                      "capture_viewport",
                                                      "finish_design"};
            std::string const needle = lowered(anchor);
            return std::any_of(std::begin(kTools),
                               std::end(kTools),
                               [&needle](char const * tool) { return lowered(tool) == needle; });
        }

        /// @brief True when a verification anchor names a checklist entry or todo title
        bool anchorMatchesChecklist(design::TodoStore const & todos, std::string const & anchor)
        {
            for (auto const & item : todos.items())
            {
                if (mentions(item.title, anchor))
                {
                    return true;
                }
                for (auto const & entry : item.checklist)
                {
                    if (mentions(entry.label, anchor)
                        || lowered(anchor) == lowered(design::toString(entry.kind)))
                    {
                        return true;
                    }
                }
            }
            return false;
        }
    } // namespace

    std::string designPlanGate(design::DesignGraph const & graph,
                               design::TodoStore const & todos)
    {
        auto const & plan = graph.plan();
        if (plan.empty())
        {
            return "Concept phase incomplete: no design plan exists. Call create_design_plan with "
                   "the intent, 3-6 milestones (each with an observable doneWhen), at least one "
                   "invariant, and the approaches you reject.";
        }
        if (auto const structural = plan.validate(); !structural.empty())
        {
            return "Design plan invalid: " + structural;
        }
        if (plan.milestones().size() < 3)
        {
            return "Design plan incomplete: it has " + std::to_string(plan.milestones().size())
                   + " milestone(s); at least 3 ordered milestones are required (up to "
                   + std::to_string(design::DesignPlan::MAX_MILESTONES)
                   + "). Split the work and re-create the plan.";
        }
        if (plan.activeMilestone() == nullptr)
        {
            return "Design plan incomplete: no milestone is active. Call update_design_plan with "
                   "action activate_milestone and the id of the first milestone.";
        }
        if (plan.invariants().empty())
        {
            return "Design plan incomplete: at least one invariant is required (bounds, symmetry, "
                   "mating dimensions, wall thickness). Add one with update_design_plan action "
                   "add_invariant.";
        }

        std::vector<std::string> uncovered;
        for (auto const & requirement : graph.requirements())
        {
            if (!requirement.mandatory)
            {
                continue;
            }
            bool const covered = std::any_of(
              plan.milestones().begin(),
              plan.milestones().end(),
              [&requirement](design::PlanMilestone const & milestone)
              {
                  return std::find(milestone.addressesRequirements.begin(),
                                   milestone.addressesRequirements.end(),
                                   requirement.id)
                         != milestone.addressesRequirements.end();
              });
            if (!covered)
            {
                uncovered.push_back(requirement.id);
            }
        }
        if (!uncovered.empty())
        {
            std::string ids;
            for (std::size_t i = 0; i < uncovered.size() && i < 8; ++i)
            {
                if (i > 0)
                {
                    ids += ", ";
                }
                ids += uncovered[i];
            }
            return "Design plan incomplete: mandatory requirement(s) " + ids
                   + " are not addressed by any milestone. Add them to a milestone's "
                     "addressesRequirements (update the plan or re-create it).";
        }

        for (auto const & milestone : plan.milestones())
        {
            if (milestone.verification.empty())
            {
                return "Design plan incomplete: milestone '" + milestone.id + " "
                       + milestone.title
                       + "' has no verification anchor. Name a checklist entry or a deterministic "
                         "tool that can prove it.";
            }
            for (auto const & anchor : milestone.verification)
            {
                if (isKnownVerificationTool(anchor)
                    || anchorMatchesChecklist(todos, anchor))
                {
                    continue;
                }
                return "Design plan incomplete: milestone '" + milestone.id + "' verification '"
                       + anchor
                       + "' matches no checklist entry (label or kind) and no deterministic tool. "
                         "Use a checklist label or kind (geometry, manufacturing, renderability, "
                         "interface, dimensions, domain_bounds, visual) or one of: "
                         "check_printability, get_bounding_box, "
                         "inspect_plane_intersection, measure_thickness, validate_program_snippet, "
                         "capture_viewport, finish_design.";
            }
        }
        return {};
    }

    namespace
    {
        /// @brief Last-resort plan when the concept loop cannot pass the gate within its budget
        /// @details One milestone per todo, padded to the three-milestone minimum, with
        ///          requirement ids distributed over the milestones so the plan still covers the
        ///          checklist.
        void derivePlanFromRequirements(design::DesignGraph & graph,
                                        design::TodoStore const & todos)
        {
            design::DesignPlan & plan = graph.plan();
            if (!plan.empty())
            {
                return;
            }
            std::vector<design::PlanMilestone> milestones;
            for (auto const & item : todos.items())
            {
                design::PlanMilestone milestone;
                milestone.title = item.title.empty() ? "Acceptance criteria" : item.title;
                std::string labels;
                for (auto const & entry : item.checklist)
                {
                    if (!entry.label.empty())
                    {
                        labels += (labels.empty() ? "" : "; ") + entry.label;
                        milestone.verification.push_back(entry.label);
                    }
                }
                milestone.doneWhen =
                  labels.empty() ? "all checklist entries of '" + milestone.title + "' are checked"
                                 : labels;
                milestones.push_back(std::move(milestone));
            }
            if (milestones.size() < 3)
            {
                design::PlanMilestone build;
                build.title = "Build the requested geometry";
                build.doneWhen = "the measured spans and volume match the requested dimensions";
                build.verification = {"get_bounding_box"};
                milestones.push_back(std::move(build));

                design::PlanMilestone validate;
                validate.title = "Validate the composed model";
                validate.doneWhen = "the model renders and check_printability reports no blockers";
                validate.verification = {"check_printability"};
                milestones.push_back(std::move(validate));

                design::PlanMilestone finish;
                finish.title = "Close the acceptance checklist";
                finish.doneWhen = "every checklist entry is checked and finish_design succeeds";
                finish.verification = {"finish_design"};
                milestones.push_back(std::move(finish));
            }
            std::size_t next = 0;
            for (auto const & requirement : graph.requirements())
            {
                if (!requirement.mandatory)
                {
                    continue;
                }
                milestones[next % milestones.size()].addressesRequirements.push_back(requirement.id);
                ++next;
            }
            for (auto & milestone : milestones)
            {
                if (milestone.verification.empty())
                {
                    milestone.verification.push_back("check_printability");
                }
            }
            std::string reason;
            plan.create("Derived from the requirements and the acceptance checklist.",
                        {"Stay within the requirements and the active evaluation domain"},
                        {},
                        std::move(milestones),
                        {},
                        {},
                        &reason);
            if (!plan.empty())
            {
                plan.activateMilestone(plan.milestones().front().id);
                plan.markDerivedByHarness();
            }
        }
    } // namespace

    DesignSession::DesignSession(design::DesignToolContext & toolContext,
                                 design::DesignGraph & graph,
                                 design::TodoStore & todos,
                                 Document * targetDocument,
                                 compute::IBackendRuntime * runtime)
        : m_ctx(toolContext)
        , m_graph(graph)
        , m_todos(todos)
        , m_targetDocument(targetDocument)
        , m_runtime(runtime)
    {
        m_ctx.libraryIndex = &m_libraryIndex;
    }

    std::vector<ComponentTask> DesignSession::deriveComponentTasks(design::DesignGraph const & graph)
    {
        std::vector<ComponentTask> tasks;
        for (auto const & [nodeId, node] : graph.nodes())
        {
            if (!node.children.empty())
            {
                continue;
            }
            if (node.type != design::DesignNodeType::Function
                && node.type != design::DesignNodeType::Component
                && node.type != design::DesignNodeType::Feature)
            {
                continue;
            }
            ComponentTask task;
            task.nodeId = nodeId;
            if (node.type == design::DesignNodeType::Feature)
            {
                for (auto const & targetId : node.targets)
                {
                    auto const * target = graph.findNode(targetId);
                    if (target == nullptr)
                    {
                        continue;
                    }
                    if (target->children.empty())
                    {
                        task.dependsOn.push_back(targetId);
                        continue;
                    }
                    // A feature may target an ancestor (typically the assembly system). That
                    // ancestor is not a task, so depending on it would deadlock the run: wait
                    // for the solid leaves under it instead.
                    std::vector<std::string> solidLeaves;
                    collectSolidLeaves(graph, targetId, solidLeaves);
                    for (auto const & leafId : solidLeaves)
                    {
                        if (leafId != nodeId)
                        {
                            task.dependsOn.push_back(leafId);
                        }
                    }
                }
                std::sort(task.dependsOn.begin(), task.dependsOn.end());
                task.dependsOn.erase(
                  std::unique(task.dependsOn.begin(), task.dependsOn.end()),
                  task.dependsOn.end());
            }
            tasks.push_back(std::move(task));
        }

        // Stable topological order: dependencies first, input order as tie-break. The scheduler
        // only ever dispatches ready tasks, but the list itself is also shown and prompted in
        // order, so it should already read in execution order. A cycle keeps its members in
        // input order instead of dropping them.
        std::vector<ComponentTask> ordered;
        ordered.reserve(tasks.size());
        std::map<std::string, bool> placed;
        std::map<std::string, bool> isTask;
        for (auto const & task : tasks)
        {
            isTask[task.nodeId] = true;
        }
        bool progress = true;
        while (ordered.size() < tasks.size() && progress)
        {
            progress = false;
            for (auto const & task : tasks)
            {
                if (placed[task.nodeId])
                {
                    continue;
                }
                bool const ready
                  = std::all_of(task.dependsOn.begin(),
                                task.dependsOn.end(),
                                [&](std::string const & dependency)
                                {
                                    return isTask.find(dependency) == isTask.end()
                                           || placed[dependency];
                                });
                if (ready)
                {
                    ordered.push_back(task);
                    placed[task.nodeId] = true;
                    progress = true;
                }
            }
        }
        for (auto const & task : tasks)
        {
            if (!placed[task.nodeId])
            {
                ordered.push_back(task);
            }
        }
        return ordered;
    }

    bool isSimpleDesignRequest(std::string const & request)
    {
        std::string lower;
        lower.reserve(request.size());
        for (unsigned char c : request)
        {
            lower.push_back(static_cast<char>(std::tolower(c)));
        }
        if (lower.size() > 160)
        {
            return false;
        }

        static constexpr char const * kPrimitives[] = {
          "sphere", "cube", "box", "cylinder", "cone", "torus", "capsule", "ball", "disc", "disk"};
        static constexpr char const * kComplexMarkers[] = {"assembly",
                                                           " and ",
                                                           "lattice",
                                                           "gyroid",
                                                           "tpms",
                                                           "thread",
                                                           "bore",
                                                           "hole",
                                                           "fillet",
                                                           "chamfer",
                                                           "pattern",
                                                           "repetition",
                                                           "wheel",
                                                           "heatsink",
                                                           "cooler",
                                                           "brick",
                                                           "fan",
                                                           "mount",
                                                           "bracket"};

        bool const hasPrimitive = std::any_of(
          std::begin(kPrimitives),
          std::end(kPrimitives),
          [&lower](char const * word) { return lower.find(word) != std::string::npos; });
        bool const hasDigit = std::any_of(lower.begin(),
                                         lower.end(),
                                         [](unsigned char c) { return std::isdigit(c) != 0; });
        if (!hasPrimitive || !hasDigit)
        {
            return false;
        }
        bool const hasComplexMarker = std::any_of(
          std::begin(kComplexMarkers),
          std::end(kComplexMarkers),
          [&lower](char const * word) { return lower.find(word) != std::string::npos; });
        if (hasComplexMarker)
        {
            return false;
        }
        return lower.find(',') == std::string::npos && lower.find('+') == std::string::npos
               && lower.find(';') == std::string::npos;
    }

    SessionPhaseOutcome DesignSession::runRolePhase(AgentRole role,
                                                    design::DesignToolSurface surface,
                                                    std::string const & prompt,
                                                    AgentLimits const & limits,
                                                    AutonomyLevel autonomy,
                                                    io::CancellationToken const & cancellation,
                                                    trace::AgentTraceRecorder * trace,
                                                    std::span<ImageContent const> images)
    {
        SessionPhaseOutcome outcome;
        if (!m_providerFactory)
        {
            outcome.error = "No provider factory configured for DesignSession";
            return outcome;
        }
        auto provider = m_providerFactory();
        if (!provider)
        {
            outcome.error = "Provider factory returned null";
            return outcome;
        }

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, m_ctx, surface);
        PermissionPolicy policy = m_policy;
        tools::ToolExecutor executor(registry,
                                     [&policy](tools::ToolDefinition const & def,
                                               nlohmann::json const & args)
                                     { return policy.evaluateTool(def, args); });

        ContextBuilder contextBuilder;
        contextBuilder.setRole(role);
        contextBuilder.setGeometryToolSurface(false);
        if (m_contextPolicy.has_value())
        {
            contextBuilder.setContextPolicy(*m_contextPolicy);
        }
        else
        {
            ContextPolicy policy = contextBuilder.contextPolicy();
            policy.maxImagesInHistory = 2;
            policy.imagePruneChunk = 2;
            contextBuilder.setContextPolicy(policy);
        }
        if (m_ctx.skills != nullptr)
        {
            contextBuilder.setAvailableSkills(registry, *m_ctx.skills);
        }

        Conversation localConversation;
        Conversation & conversation =
          m_sharedRunConversation != nullptr ? *m_sharedRunConversation : localConversation;
        Message message{MessageRole::User, {TextContent{prompt}}};
        for (auto const & image : images)
        {
            message.parts.emplace_back(image);
        }
        conversation.append(std::move(message));

        m_ctx.subtaskReports = 0;
        m_ctx.lastSubtaskSummary.clear();
        m_ctx.subtaskGate = {};
        // RAII guard: the gate lambda captures `this` and reads the shared context; if the run
        // throws, the raw assignment below would leave a dangling gate installed on m_ctx.
        struct SubtaskGateGuard
        {
            design::DesignToolContext & ctx;
            ~SubtaskGateGuard()
            {
                ctx.subtaskGate = {};
            }
        } const gateGuard{m_ctx};
        if (role == AgentRole::Requirements)
        {
            m_ctx.subtaskGate = [this]() { return requirementsPhaseGate(m_graph, m_todos); };
        }
        else if (role == AgentRole::Decomposition)
        {
            m_ctx.subtaskGate = [this]() { return decompositionPhaseGate(m_graph, m_todos); };
        }
        AgentEventQueue localEvents;
        AgentEventQueue & events = m_eventQueue != nullptr ? *m_eventQueue : localEvents;

        AgentLoop loop;
        auto const result = coro::sync_wait(loop.run(
          conversation,
          *provider,
          registry,
          executor,
          contextBuilder,
          policy,
          events,
          limits,
          cancellation,
          AgentRunOptions{
            .isDesignComplete = [this, role]()
            {
                if (role == AgentRole::Librarian)
                {
                    return m_ctx.librarySelectionReported;
                }
                return m_ctx.subtaskReports > 0;
            },
            .confirmCallback = m_runHooks.confirmCallback,
            .snapshotProvider =
              [this, autonomy]()
              {
                  DesignContextSnapshot snap;
                  snap.autonomy = autonomy;
                  snap.supportsVision = m_ctx.supportsVision;
                  snap.designPhase = design::toString(m_graph.phase());
                  snap.goalSummary = m_ctx.userRequest;
                  for (auto const & requirement : m_graph.requirements())
                  {
                      snap.requirementsSummary += "- " + requirement.id + " ["
                                                  + requirement.category
                                                  + (requirement.mandatory ? ", mandatory" : ", optional")
                                                  + (requirement.derivedByAi ? ", AI-derived" : ", user-stated")
                                                  + "] \"" + requirement.description + "\"\n";
                  }
                  snap.designGraphSummary = m_graph.summarize();
                  snap.todoSummary = summarizeTodosForGraph(m_todos, m_graph);
                  return snap;
              },
            .traceRecorder = trace,
            .runControl = m_runControl,
            .secondaryLimitProbe = m_runHooks.secondaryLimitProbe,
            .steering = m_runHooks.steering,
            .problemSolverProvider = m_runHooks.problemSolverProvider,
            .onStallBlocked = m_runHooks.onStallBlocked,
            .stallReanchorProvider = m_runHooks.stallReanchorProvider}));

        m_ctx.subtaskGate = {};
        outcome.modelTurns = result.modelTurns;
        outcome.toolCalls = result.toolCalls;
        outcome.usage = result.usage;
        outcome.error = result.error;
        outcome.completed =
          result.completed
          && (role == AgentRole::Librarian ? m_ctx.librarySelectionReported
                                           : m_ctx.subtaskReports > 0);
        if (result.completed && !outcome.completed)
        {
            outcome.error = role == AgentRole::Librarian
                              ? "Phase ended without report_library_selection"
                              : "Phase ended without report_subtask";
        }
        return outcome;
    }

    SessionPhaseOutcome DesignSession::runConceptPhase(std::string const & userRequest,
                                                        Conversation & conversation,
                                                        AgentLimits const & limits,
                                                        AutonomyLevel autonomy,
                                                        io::CancellationToken const & cancellation,
                                                        trace::AgentTraceRecorder * trace)
    {
        SessionPhaseOutcome outcome;
        std::int64_t const startedMark = trace != nullptr ? trace->mark() : 0;

        std::ostringstream prompt;
        prompt << userRequest
               << "\n\nPHASE: CONCEPT. Before any geometry work, ground the request and write the "
                  "design plan.\n"
                  "1. Read what you need in one turn: get_design_summary, get_model_summary, "
                  "list_todos, get_bounding_box, search_library_items. Do not guess numbers you "
                  "can read.\n"
                  "2. Call create_design_plan ONCE with the intent, 3-6 ordered milestones (each "
                  "with an observable doneWhen), at least one invariant, and the approaches you "
                  "reject. Do not re-create the plan to fix a detail; use update_design_plan.\n"
                  "3. Treat the User goal as authoritative. Every milestone must list the "
                  "mandatory requirement ids it covers in addressesRequirements, and every "
                  "milestone must have a verification anchor (a checklist entry label or kind, or "
                  "a deterministic tool such as check_printability, get_bounding_box, "
                  "inspect_plane_intersection, measure_thickness or validate_program_snippet).\n"
                  "4. Activate the first milestone with update_design_plan (action "
                  "activate_milestone), then call report_subtask.\n"
                  "You cannot edit geometry in this phase. report_subtask is rejected until every "
                  "mandatory requirement is covered and every milestone has a verification anchor.";
        if (!m_graph.requirements().empty())
        {
            prompt << "\nMANDATORY REQUIREMENT IDS TO COVER:";
            for (auto const & requirement : m_graph.requirements())
            {
                if (requirement.mandatory)
                {
                    prompt << " " << requirement.id;
                }
            }
            prompt << "\n";
        }

        if (m_phaseRunner)
        {
            return m_phaseRunner(AgentRole::Concept, prompt.str(), limits);
        }

        if (!m_providerFactory)
        {
            outcome.error = "No provider factory configured for DesignSession";
            return outcome;
        }
        auto provider = m_providerFactory();
        if (!provider)
        {
            outcome.error = "Provider factory returned null";
            return outcome;
        }

        tools::ToolRegistry registry;
        design::registerDesignTools(registry, m_ctx, design::DesignToolSurface::Concept);
        PermissionPolicy policy = m_policy;
        tools::ToolExecutor executor(registry,
                                     [&policy](tools::ToolDefinition const & def,
                                               nlohmann::json const & args)
                                     { return policy.evaluateTool(def, args); });

        ContextBuilder contextBuilder;
        contextBuilder.setRole(AgentRole::Concept);
        contextBuilder.setGeometryToolSurface(false);
        if (m_contextPolicy.has_value())
        {
            contextBuilder.setContextPolicy(*m_contextPolicy);
        }
        if (m_ctx.skills != nullptr)
        {
            contextBuilder.setAvailableSkills(registry, *m_ctx.skills);
        }
        conversation.appendUserText(prompt.str());

        m_ctx.subtaskReports = 0;
        m_ctx.lastSubtaskSummary.clear();
        m_ctx.subtaskGate = [this]() { return designPlanGate(m_graph, m_todos); };
        struct SubtaskGateGuard
        {
            design::DesignToolContext & ctx;
            ~SubtaskGateGuard()
            {
                ctx.subtaskGate = {};
            }
        } const gateGuard{m_ctx};

        AgentEventQueue localEvents;
        AgentEventQueue & events = m_eventQueue != nullptr ? *m_eventQueue : localEvents;

        AgentLoop loop;
        auto const result = coro::sync_wait(loop.run(
          conversation,
          *provider,
          registry,
          executor,
          contextBuilder,
          policy,
          events,
          limits,
          cancellation,
          AgentRunOptions{
            .isDesignComplete = [this]() { return m_ctx.subtaskReports > 0; },
            .confirmCallback = m_runHooks.confirmCallback,
            .snapshotProvider =
              [this, autonomy]()
              {
                  DesignContextSnapshot snap;
                  snap.autonomy = autonomy;
                  snap.supportsVision = m_ctx.supportsVision;
                  // A distinct label, not the graph phase: the statistics group turns by this
                  // value, and the cost of planning must be visible as its own line.
                  snap.designPhase = "Concept";
                  snap.goalSummary = m_graph.goal().empty() ? m_ctx.userRequest : m_graph.goal();
                  for (auto const & requirement : m_graph.requirements())
                  {
                      snap.requirementsSummary += "- " + requirement.id + " ["
                                                  + requirement.category
                                                  + (requirement.mandatory ? ", mandatory" : ", optional")
                                                  + (requirement.derivedByAi ? ", AI-derived" : ", user-stated")
                                                  + "] \"" + requirement.description + "\"\n";
                  }
                  snap.designGraphSummary = m_graph.summarize();
                  snap.todoSummary = summarizeTodosForGraph(m_todos, m_graph);
                  snap.designPlanSummary = m_graph.plan().summarizeCard();
                  return snap;
              },
            .traceRecorder = trace,
            .runControl = m_runControl,
            .secondaryLimitProbe = m_runHooks.secondaryLimitProbe,
            .steering = m_runHooks.steering,
            .problemSolverProvider = m_runHooks.problemSolverProvider,
            .onStallBlocked = m_runHooks.onStallBlocked,
            .stallReanchorProvider = m_runHooks.stallReanchorProvider}));

        outcome.modelTurns = result.modelTurns;
        outcome.toolCalls = result.toolCalls;
        outcome.usage = result.usage;
        outcome.error = result.error;
        outcome.completed = result.completed && m_ctx.subtaskReports > 0;
        if (result.completed && !outcome.completed)
        {
            outcome.error = "Concept phase ended without report_subtask";
        }
        recordConceptTrace(trace, startedMark, outcome, designPlanGate(m_graph, m_todos), m_graph);
        return outcome;
    }

    std::string DesignSession::buildLibrarianPrompt(
      std::string const & userRequest,
      std::vector<ComponentTask> const & tasks)
    {
        std::ostringstream prompt;
        prompt << userRequest
               << "\n\nPHASE: LIBRARIAN. Prepare reusable library items for the component design "
                  "agents that run after you.\n"
                  "For every component below, decide whether an existing library entry would save "
                  "the designer work. One entry may serve several components.\n";

        prompt << "\nCOMPONENTS (" << tasks.size() << "):\n";
        for (auto const & task : tasks)
        {
            auto const * node = m_graph.findNode(task.nodeId);
            prompt << "- " << task.nodeId;
            if (node != nullptr)
            {
                prompt << " '" << node->name << "' (" << design::toString(node->type) << ")";
            }
            prompt << "\n";
            std::string const subtree = m_graph.describeSubtree(task.nodeId);
            if (!subtree.empty())
            {
                prompt << "  scope: " << clipText(subtree, 600) << "\n";
            }
            std::string const contract = m_graph.describeInheritedContract(task.nodeId);
            if (!contract.empty())
            {
                prompt << "  contract: " << clipText(contract, 400) << "\n";
            }
        }

        auto const entries = m_libraryIndex.entries();
        prompt << "\nLIBRARY CATALOG (" << entries.size() << " entries):\n";
        std::size_t budget = 12000;
        for (auto const & entry : entries)
        {
            std::string const line = renderLibraryEntry(entry);
            if (line.size() > budget)
            {
                prompt << "- ... catalogue truncated (" << entries.size()
                       << " entries total); use search_library_items for the rest ...\n";
                break;
            }
            prompt << line;
            budget -= line.size();
        }

        if (m_targetDocument != nullptr && m_targetDocument->getAssembly() != nullptr)
        {
            prompt << "\nALREADY IMPORTED FUNCTIONS (reuse these ids, do not import again):\n";
            auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
            auto const assembly = m_targetDocument->getAssembly();
            std::size_t listed = 0;
            for (auto const & [functionId, model] : assembly->getFunctions())
            {
                if (model == nullptr)
                {
                    continue;
                }
                if (listed >= 40)
                {
                    prompt << "- ... more functions omitted ...\n";
                    break;
                }
                prompt << "- " << functionId << ": " << model->getDisplayName().value_or("")
                       << "\n";
                ++listed;
            }
        }

        prompt << "\nImport useful entries with import_library_item, then call "
                  "report_library_selection mapping each served nodeId to the imported function "
                  "ids. Do not write geometry.\n";
        return prompt.str();
    }

    nlohmann::json DesignSession::attemptFinish(io::CancellationToken const & cancellation)
    {
        tools::ToolRegistry finishRegistry;
        design::registerDesignTools(finishRegistry, m_ctx, design::DesignToolSurface::Full);
        auto const finish = finishRegistry.getTool("finish_design");
        if (finish == nullptr)
        {
            return nlohmann::json{{"success", false}, {"error", "finish_design is unavailable"}};
        }
        return coro::sync_wait(finish->execute(nlohmann::json::object(), cancellation));
    }

    std::string DesignSession::finishRejectionText(nlohmann::json const & rejected)
    {
        std::ostringstream out;
        out << "The harness called finish_design and it was REJECTED.\nReason: "
            << rejected.value("error", std::string{"finish_design did not succeed"})
            << "\n";
        if (rejected.contains("hint"))
        {
            out << "Hint: " << rejected["hint"].get<std::string>() << "\n";
        }
        for (char const * key : {"visualVerdict", "abortEvidence",
                                "renderabilityBlockers", "unverifiedVisualEntries"})
        {
            if (rejected.contains(key))
            {
                out << key << ": " << rejected[key].dump() << "\n";
            }
        }
        out << "This evidence came from the independent checks, not from you. Fix the "
               "named problems and call finish_design yourself when they are solved.";
        return out.str();
    }

    DesignSessionResult DesignSession::run(std::string const & userRequest,
                                           DesignSessionConfig const & config,
                                           io::CancellationToken const & cancellation,
                                           trace::AgentTraceRecorder * trace)
    {
        DesignSessionResult session;
        if (!m_permissionPolicySet)
        {
            m_policy.setAutonomy(config.autonomy);
        }
        auto const effectiveAutonomy = m_policy.autonomy();
        m_ctx.autonomous = effectiveAutonomy == AutonomyLevel::WorkAutonomously;
        if (m_graph.goal().empty() && !userRequest.empty())
        {
            m_graph.setGoal(userRequest);
        }

        auto const sessionStart = std::chrono::steady_clock::now();
        std::size_t spentModelTurns = 0;
        std::size_t spentToolCalls = 0;
        auto budgetErrorNow = [&]() -> std::string
        {
            if (config.orchestrator.maxTotalModelTurns != 0
                && spentModelTurns >= config.orchestrator.maxTotalModelTurns)
            {
                return "Global model turn budget exceeded";
            }
            if (config.orchestrator.maxTotalToolCalls != 0
                && spentToolCalls >= config.orchestrator.maxTotalToolCalls)
            {
                return "Global tool-call budget exceeded";
            }
            if (config.orchestrator.maxTotalWallTime.count() > 0
                && std::chrono::steady_clock::now() - sessionStart
                     >= config.orchestrator.maxTotalWallTime)
            {
                return "Global wall time budget exceeded";
            }
            return {};
        };
        auto remainingLimits = [&](AgentLimits limits) -> AgentLimits
        {
            if (config.orchestrator.maxTotalModelTurns != 0)
            {
                std::size_t const remaining
                  = config.orchestrator.maxTotalModelTurns - spentModelTurns;
                if (limits.maxModelTurns <= 0
                    || static_cast<std::size_t>(limits.maxModelTurns) > remaining)
                {
                    limits.maxModelTurns = static_cast<int>(std::min<std::size_t>(
                      remaining, static_cast<std::size_t>(std::numeric_limits<int>::max())));
                }
            }
            if (config.orchestrator.maxTotalToolCalls != 0)
            {
                std::size_t const remaining
                  = config.orchestrator.maxTotalToolCalls - spentToolCalls;
                if (limits.maxToolCalls == 0 || limits.maxToolCalls > remaining)
                {
                    limits.maxToolCalls = remaining;
                }
            }
            if (config.orchestrator.maxTotalWallTime.count() > 0)
            {
                auto const elapsed = std::chrono::steady_clock::now() - sessionStart;
                auto const remaining
                  = std::chrono::duration_cast<std::chrono::milliseconds>(
                    config.orchestrator.maxTotalWallTime - elapsed);
                if (limits.maxWallTime.count() <= 0 || limits.maxWallTime > remaining)
                {
                    limits.maxWallTime = remaining;
                }
            }
            return limits;
        };
        auto recordPhaseSpend = [&](SessionPhaseOutcome const & outcome)
        {
            spentModelTurns += outcome.modelTurns;
            spentToolCalls += outcome.toolCalls;
        };

        if (config.orchestrator.conversationReuse == ConversationReuse::SharedAcrossAllRuns)
        {
            // All-runs mode keeps one role-scoped timeline warm across phases and orchestrator
            // runs; the orchestrator appends through the same pointer.
            m_sharedRunConversationStorage.clear();
            m_sharedRunConversation = &m_sharedRunConversationStorage;
        }

        if (config.runRequirements)
        {
            if (auto const budgetError = budgetErrorNow(); !budgetError.empty())
            {
                session.error = budgetError;
                return session;
            }
            m_graph.setPhase(design::DesignPhase::ClarifyRequirements);
            std::string prompt = userRequest;
            prompt += "\n\nPHASE: REQUIREMENTS. Turn the request into quantified requirements and an "
                      "acceptance checklist (create_todo_list), then call report_subtask.";
            AgentLimits const limits = remainingLimits(config.requirementsLimits);
            auto const outcome =
              m_phaseRunner
                ? m_phaseRunner(AgentRole::Requirements, prompt, limits)
                : runRolePhase(AgentRole::Requirements,
                               design::DesignToolSurface::Requirements,
                               prompt,
                               limits,
                               effectiveAutonomy,
                               cancellation,
                               trace,
                               config.requirementsImages);
            session.requirementsTurns = outcome.modelTurns;
            session.requirementsToolCalls = outcome.toolCalls;
            session.requirementsUsage = outcome.usage;
            recordPhaseSpend(outcome);
            if (!outcome.completed)
            {
                session.error = outcome.error.empty() ? "Requirements phase did not complete"
                                                      : outcome.error;
                return session;
            }
            if (auto const gateError = requirementsPhaseGate(m_graph, m_todos); !gateError.empty())
            {
                session.error = gateError;
                return session;
            }
            // The requirements role is the one that must reconcile user edits; later roles
            // must not re-read the whole (possibly stale) pending-change list.
            (void) m_graph.consumePendingRequirementChanges();
        }

        if (config.runConcept && config.designPlanMode != DesignPlanMode::Off
            && (config.continuousDevelop || config.runConceptInHierarchical))
        {
            if (auto const budgetError = budgetErrorNow(); !budgetError.empty())
            {
                session.error = budgetError;
                return session;
            }
            // Ground the request and write the plan before any geometry work. A bounded phase:
            // the develop loop below can still create a plan itself if this one produces nothing.
            Conversation conceptConversation;
            Conversation & conversation = m_sharedRunConversation != nullptr
                                             ? *m_sharedRunConversation
                                             : conceptConversation;
            auto const outcome = runConceptPhase(userRequest,
                                                 conversation,
                                                 remainingLimits(config.conceptLimits),
                                                 effectiveAutonomy,
                                                 cancellation,
                                                 trace);
            session.conceptTurns = outcome.modelTurns;
            session.conceptToolCalls = outcome.toolCalls;
            session.conceptUsage = outcome.usage;
            recordPhaseSpend(outcome);
            // A plan is a convenience, never a gate on the design: when the concept loop did not
            // produce a usable one, derive it from the requirements instead of failing.
            if (auto const gateError = designPlanGate(m_graph, m_todos); !gateError.empty())
            {
                m_graph.plan().clear();
                derivePlanFromRequirements(m_graph, m_todos);
            }
            session.planCreated = !m_graph.plan().empty();
            session.planDerivedByHarness = m_graph.plan().derivedByHarness();
        }

        if (config.continuousDevelop)
        {
            if (auto const budgetError = budgetErrorNow(); !budgetError.empty())
            {
                session.error = budgetError;
                return session;
            }
            RollingSnapshotRecorder snapshotRecorder(
              m_targetDocument != nullptr ? m_targetDocument->getSharedLogger() : events::SharedLogger{},
              kDefaultSnapshotRetention);
            struct SnapshotHookGuard
            {
                design::DesignToolContext & ctx;
                std::function<void(std::string const &)> previousSnapshotHook;
                std::function<void()> previousModifiedHook;
                ~SnapshotHookGuard()
                {
                    ctx.onSnapshotRequested = std::move(previousSnapshotHook);
                    ctx.onDocumentModified = std::move(previousModifiedHook);
                }
            } const snapshotHookGuard{m_ctx,
                                      m_ctx.onSnapshotRequested,
                                      m_ctx.onDocumentModified};
            if (m_targetDocument != nullptr)
            {
                auto * const targetDoc = m_targetDocument;
                m_ctx.onSnapshotRequested = [&snapshotRecorder, targetDoc](std::string const & label)
                {
                    (void) snapshotRecorder.captureAndWrite(*targetDoc, label);
                };
                // Capturing a save snapshot is synchronous on the agent thread while the write is
                // queued; a document modified many times per turn must not capture every time.
                auto const lastCapture =
                  std::make_shared<std::chrono::steady_clock::time_point>(std::chrono::steady_clock::now());
                auto prevModified = m_ctx.onDocumentModified;
                m_ctx.onDocumentModified =
                  [&snapshotRecorder,
                   targetDoc,
                   lastCapture,
                   prevModified = std::move(prevModified)]()
                {
                    if (prevModified)
                    {
                        prevModified();
                    }
                    auto const now = std::chrono::steady_clock::now();
                    if (now - *lastCapture < std::chrono::seconds(5))
                    {
                        return;
                    }
                    *lastCapture = now;
                    (void) snapshotRecorder.captureAndWrite(*targetDoc, "document_modified");
                };
            }

            Conversation localConversation;
            Conversation & conversation =
              m_sharedRunConversation != nullptr ? *m_sharedRunConversation : localConversation;
            bool const planEnabled = config.designPlanMode != DesignPlanMode::Off;
            struct PlanSurfaceGuard
            {
                design::DesignToolContext & ctx;
                bool previous;
                ~PlanSurfaceGuard()
                {
                    ctx.designPlanEnabled = previous;
                }
            } const planSurfaceGuard{m_ctx, m_ctx.designPlanEnabled};
            m_ctx.designPlanEnabled = planEnabled;

            m_graph.setPhase(design::DesignPhase::DevelopComponents);
            auto provider = m_providerFactory ? m_providerFactory() : nullptr;
            if (!provider)
            {
                session.error = "No provider configured for continuous develop phase";
                return session;
            }

            tools::ToolRegistry registry;
            design::registerDesignTools(registry, m_ctx, design::DesignToolSurface::ContinuousDevelop);

            PermissionPolicy policy = m_policy;
            tools::ToolExecutor executor(registry,
                                         [&policy](tools::ToolDefinition const & def,
                                                   nlohmann::json const & args)
                                         { return policy.evaluateTool(def, args); });

            ContextBuilder contextBuilder;
            contextBuilder.setRole(AgentRole::Default);
            contextBuilder.setGeometryToolSurface(true);
            if (m_ctx.skills != nullptr)
            {
                contextBuilder.setAvailableSkills(registry, *m_ctx.skills);
            }
            {
                ContextPolicy devPolicy = m_contextPolicy.has_value()
                                              ? *m_contextPolicy
                                              : contextBuilder.contextPolicy();
                devPolicy.maxImagesInHistory = 2;
                devPolicy.imagePruneChunk = 2;
                if (config.orchestrator.componentMaxContextTokens > 0)
                {
                    devPolicy.maxContextTokens = config.orchestrator.componentMaxContextTokens * 3;
                }
                contextBuilder.setContextPolicy(devPolicy);
            }

            // Put the best library matches in front of the model from turn 1. In the continuous
            // topology there is no librarian pass, and the prompt's "check the library" hint is
            // easy to skip; a short candidate list makes reuse the obvious move.
            std::string libraryCandidatesText;
            {
                auto const hits = m_libraryIndex.search(userRequest, "", 0, 3);
                for (auto const & hit : hits.items)
                {
                    libraryCandidatesText += "- " + hit.entry.category + "/" + hit.entry.name;
                    if (!hit.shortDescription.empty())
                    {
                        libraryCandidatesText += ": " + hit.shortDescription;
                    }
                    libraryCandidatesText += "\n";
                }
                if (!libraryCandidatesText.empty())
                {
                    libraryCandidatesText +=
                      "If one of these already implements part of the design, import it with "
                      "import_library_item and adapt it instead of re-deriving the math.\n";
                }
            }
            std::string initialRequirementsText;
            for (auto const & requirement : m_graph.requirements())
            {
                initialRequirementsText += "- " + requirement.id + " [" + requirement.category
                                         + (requirement.mandatory ? ", mandatory" : ", optional")
                                         + (requirement.derivedByAi ? ", AI-derived" : ", user-stated")
                                         + "] \"" + requirement.description + "\"\n";
            }
            DesignContextSnapshot staticSnapshot;
            staticSnapshot.libraryCandidatesSummary = libraryCandidatesText;
            staticSnapshot.requirementsSummary = initialRequirementsText;

            std::ostringstream prompt;
            prompt << "User goal (source of truth): " << userRequest
                   << "\n\nPHASE: DEVELOP & VALIDATE. Requirements and the acceptance checklist "
                      "are available in CURRENT STATE as working interpretations of this request. "
                      "The original request is authoritative: do not satisfy unsupported or "
                      "conflicting AI-derived requirements by changing the requested design; "
                      "revise or leave those criteria nonbinding.\n"
                      "Build and compose all parts incrementally in the live `main` assembly so "
                      "every bounds, cross-section, and viewport check evaluates the real model in "
                      "one shared coordinate frame. Call `finish_design` once the geometry and "
                      "checklist match the request.";
            if (planEnabled)
            {
                if (m_graph.plan().empty())
                {
                    prompt << "\nBefore your first geometry edit, call `create_design_plan` with "
                              "your goal and 3-6 short steps (each with title and measurable "
                              "doneWhen). Step 1 activates automatically; as you finish each step, "
                              "call `update_design_plan` (complete_milestone) with what you "
                              "observed. If an approach fails, record it with "
                              "add_rejected_approach instead of retrying it.";
                }
                else
                {
                    prompt << "\nA design plan already exists (see CURRENT STATE). Work the active "
                              "milestone and keep the plan current: call `update_design_plan` "
                              "(complete_milestone) with what you observed when a step is done, "
                              "and record failed approaches with add_rejected_approach instead of "
                              "retrying them.";
                }
            }
            if (std::string const staticContext
                = contextBuilder.renderStaticRunContext(staticSnapshot, m_policy.privacy());
                !staticContext.empty())
            {
                prompt << "\n" << staticContext;
            }
            conversation.appendUserText(prompt.str());

            struct AutoFinishGuard
            {
                design::DesignToolContext & ctx;
                bool previous;
                ~AutoFinishGuard()
                {
                    ctx.autoCompleteDesignGraphOnFinish = previous;
                }
            } const finishGuard{m_ctx, m_ctx.autoCompleteDesignGraphOnFinish};
            m_ctx.autoCompleteDesignGraphOnFinish = true;

            struct EditGateGuard
            {
                design::DesignToolContext & ctx;
                bool previous;
                ~EditGateGuard()
                {
                    ctx.requireDesignPlanBeforeEdit = previous;
                }
            } const editGateGuard{m_ctx, m_ctx.requireDesignPlanBeforeEdit};
            m_ctx.requireDesignPlanBeforeEdit = planEnabled;

            // The review budget is the host's, not the model's: 0 keeps it unlimited for
            // cost-free local models, a positive cap makes every ask a deliberate spend.
            m_ctx.maxVisualReviews = config.maxVisualReviewsPerRun;
            m_ctx.visualReviewsUsed = 0;
            m_ctx.visualReviewUsage = {};
            m_ctx.milestoneVisualReviewEnabled =
              planEnabled && m_ctx.supportsVision && static_cast<bool>(m_ctx.visualJudge)
              && static_cast<bool>(m_ctx.captureViewport);

            AgentEventQueue localEvents;
            AgentEventQueue & events = m_eventQueue != nullptr ? *m_eventQueue : localEvents;
            AgentLoop loop;
            AgentRunOptions devOptions{
                .isDesignComplete =
                  [this]() { return m_graph.phase() == design::DesignPhase::Complete; },
                .confirmCallback = m_runHooks.confirmCallback,
                .snapshotProvider =
                  [this, autonomy = effectiveAutonomy, initialRequirements = initialRequirementsText]()
                  {
                      DesignContextSnapshot snap;
                      snap.autonomy = autonomy;
                      snap.supportsVision = m_ctx.supportsVision;
                      snap.designPhase = design::toString(m_graph.phase());
                      std::string currentRequirements;
                      for (auto const & requirement : m_graph.requirements())
                      {
                          currentRequirements += "- " + requirement.id + " [" + requirement.category
                                                  + (requirement.mandatory ? ", mandatory" : ", optional")
                                                  + (requirement.derivedByAi ? ", AI-derived" : ", user-stated")
                                                  + "] \"" + requirement.description + "\"\n";
                      }
                      if (currentRequirements != initialRequirements)
                      {
                          snap.requirementsSummary = currentRequirements;
                      }
                      snap.designGraphSummary = m_graph.summarize();
                      snap.todoSummary = summarizeTodosForGraph(m_todos, m_graph);
                      snap.designPlanSummary = m_graph.plan().summarizeCard();
                      if (m_ctx.visualJudge && m_ctx.captureViewport)
                      {
                          std::ostringstream reviews;
                          reviews << m_ctx.visualReviewsUsed;
                          if (m_ctx.maxVisualReviews != 0)
                          {
                              reviews << " of " << m_ctx.maxVisualReviews;
                          }
                          else
                          {
                              reviews << " (unlimited)";
                          }
                          reviews << "; each costs 4 captures + 1 vision call ("
                                  << m_ctx.visualReviewUsage.inputTokens << " prompt/"
                                  << m_ctx.visualReviewUsage.outputTokens
                                  << " completion tokens so far). The verdict is memoised while the "
                                     "model is unchanged, so re-checking after an edit is what costs.";
                          snap.visualReviewSummary = reviews.str();
                      }
                      if (m_targetDocument != nullptr)
                      {
                          auto const facts = design::collectRenderabilityFacts(m_targetDocument);
                          if (!facts.isRenderable())
                          {
                              snap.renderabilitySummary = facts.blockersAsText();
                          }
                          snap.renderWarningSummary = facts.warningsAsText();
                      }
                      return snap;
                  },
                .traceRecorder = trace,
                .runControl = m_runControl,
                .secondaryLimitProbe = m_runHooks.secondaryLimitProbe,
                .steering = m_runHooks.steering,
                .problemSolverProvider = m_runHooks.problemSolverProvider,
                .onStallBlocked = [this, planEnabled](std::string const & reason)
                {
                    if (m_runHooks.onStallBlocked)
                    {
                        m_runHooks.onStallBlocked(reason);
                    }
                    if (planEnabled)
                    {
                        if (auto const * active = m_graph.plan().activeMilestone())
                        {
                            std::string error;
                            m_graph.plan().blockMilestone(active->id, reason, &error);
                        }
                    }
                },
                .stallReanchorProvider =
                  [this, planEnabled, planMode = config.designPlanMode]()
                {
                    std::string reanchor;
                    if (planEnabled && planMode == DesignPlanMode::Full)
                    {
                        reanchor = m_graph.plan().summarizeReanchor();
                    }
                    if (reanchor.empty() && m_runHooks.stallReanchorProvider)
                    {
                        reanchor = m_runHooks.stallReanchorProvider();
                    }
                    return reanchor;
                }};
            auto const devResult = coro::sync_wait(loop.run(
              conversation,
              *provider,
              registry,
              executor,
              contextBuilder,
              policy,
              events,
              remainingLimits(config.developLimits),
              cancellation,
              devOptions));
            spentModelTurns += devResult.modelTurns;
            spentToolCalls += devResult.toolCalls;

            if (m_ctx.transactions.isActive() && m_targetDocument != nullptr
                && m_targetDocument->getAssembly() != nullptr)
            {
                bool committed = false;
                {
                    auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                    committed = m_ctx.transactions.commitEdit(*m_targetDocument->getAssembly());
                }
                if (committed && m_ctx.onSnapshotRequested)
                {
                    m_ctx.onSnapshotRequested("final_commit");
                }
            }

            session.planCreated = !m_graph.plan().empty();
            session.planDerivedByHarness = m_graph.plan().derivedByHarness();
            session.developTurns = devResult.modelTurns;
            session.developToolCalls = devResult.toolCalls;
            session.developUsage = devResult.usage;
            session.developStallEscalations = devResult.stallEscalations;
            session.developStallBlocked = devResult.stallBlocked;
            session.orchestration.emptyTurns += devResult.emptyTurns;
            session.orchestration.truncatedTurns += devResult.truncatedTurns;
            if (!devResult.completed)
            {
                if (devResult.cancelled || cancellation.isCancelled() || !config.finishAtEnd
                    || m_targetDocument == nullptr)
                {
                    session.error =
                      devResult.error.empty() ? "Continuous develop phase did not complete"
                                              : devResult.error;
                    return session;
                }
            }
            if (m_graph.phase() == design::DesignPhase::Complete)
            {
                session.completed = true;
                return session;
            }

            // The harness's own finish attempt is the last quality gate of a continuous run. Its
            // rejection carries the judge verdict and the failing gates, so it must reach the
            // agent instead of ending the run: without a continuation the most expensive evidence
            // computed in the whole session is only ever shown to the user.
            if (config.finishAtEnd && m_targetDocument != nullptr
                && config.maxFinishContinuations != 0 && !cancellation.isCancelled())
            {
                auto finishResult = attemptFinish(cancellation);
                if (finishResult.value("success", false))
                {
                    session.completed = true;
                    return session;
                }
                conversation.appendUserText(finishRejectionText(finishResult));

                int continuations = 0;
                while ((config.maxFinishContinuations < 0
                        || static_cast<std::size_t>(continuations)
                             < static_cast<std::size_t>(config.maxFinishContinuations))
                       && !cancellation.isCancelled())
                {
                    ++continuations;
                    if (auto const budgetError = budgetErrorNow(); !budgetError.empty())
                    {
                        session.error = budgetError;
                        return session;
                    }
                    auto const contResult = coro::sync_wait(loop.run(
                      conversation,
                      *provider,
                      registry,
                      executor,
                      contextBuilder,
                      policy,
                      events,
                      remainingLimits(config.continuationLimits),
                      cancellation,
                      AgentRunOptions{
                        .isDesignComplete =
                          [this]() { return m_graph.phase() == design::DesignPhase::Complete; },
                        .confirmCallback = devOptions.confirmCallback,
                        .snapshotProvider = devOptions.snapshotProvider,
                        .traceRecorder = trace,
                        .runControl = m_runControl,
                        .secondaryLimitProbe = devOptions.secondaryLimitProbe,
                        .steering = devOptions.steering,
                        .problemSolverProvider = devOptions.problemSolverProvider,
                        .onStallBlocked = devOptions.onStallBlocked,
                        .stallReanchorProvider = devOptions.stallReanchorProvider}));
                    session.developTurns += contResult.modelTurns;
                    session.developToolCalls += contResult.toolCalls;
                    session.developUsage.accumulate(contResult.usage);
                    spentModelTurns += contResult.modelTurns;
                    spentToolCalls += contResult.toolCalls;
                    if (m_ctx.transactions.isActive() && m_targetDocument->getAssembly() != nullptr)
                    {
                        (void) m_targetDocument->waitForAssemblyToken();
                        (void) m_ctx.transactions.commitEdit(*m_targetDocument->getAssembly());
                    }
                    finishResult = attemptFinish(cancellation);
                    if (finishResult.value("success", false))
                    {
                        break;
                    }
                    if (config.maxFinishContinuations < 0
                        || static_cast<std::size_t>(continuations)
                             < static_cast<std::size_t>(config.maxFinishContinuations))
                    {
                        conversation.appendUserText(finishRejectionText(finishResult));
                    }
                }

                if (m_graph.phase() == design::DesignPhase::Complete
                    || finishResult.value("success", false))
                {
                    session.completed = true;
                    return session;
                }
                session.error =
                  finishResult.value("error", std::string{"finish_design did not succeed"});
                return session;
            }
        }
        else
        {
            if (config.runDecomposition)
        {
            if (auto const budgetError = budgetErrorNow(); !budgetError.empty())
            {
                session.error = budgetError;
                return session;
            }
            m_graph.setPhase(design::DesignPhase::DecomposeFunctions);
            std::string prompt = userRequest;
            prompt += "\n\nPHASE: DECOMPOSITION. Split the requirements into a component tree, give "
                      "every leaf a variant and a scoped checklist entry (an interface too when the "
                      "design has several components), and call report_subtask.";
            AgentLimits const limits = remainingLimits(config.decompositionLimits);
            auto const outcome =
              m_phaseRunner
                ? m_phaseRunner(AgentRole::Decomposition, prompt, limits)
                : runRolePhase(AgentRole::Decomposition,
                               design::DesignToolSurface::Decomposition,
                               prompt,
                               limits,
                               effectiveAutonomy,
                               cancellation,
                               trace);
            session.decompositionTurns = outcome.modelTurns;
            session.decompositionToolCalls = outcome.toolCalls;
            session.decompositionUsage = outcome.usage;
            recordPhaseSpend(outcome);
            // Scrum degradation: a partial tree is still workable. The product-owner review of
            // the first iteration fills missing interfaces and checklist entries, so a planning
            // phase that ran out of budget must not throw away the geometry pass.
            bool const hasLeaves = std::any_of(
              m_graph.nodes().begin(), m_graph.nodes().end(), [](auto const & entry)
              { return entry.second.children.empty()
                       && (entry.second.type == design::DesignNodeType::Component
                           || entry.second.type == design::DesignNodeType::Function
                           || entry.second.type == design::DesignNodeType::Feature); });
            if (!outcome.completed && !hasLeaves)
            {
                session.error = outcome.error.empty() ? "Decomposition phase did not complete"
                                                      : outcome.error;
                return session;
            }
            if (auto const gateError = decompositionPhaseGate(m_graph, m_todos);
                !gateError.empty() && (outcome.completed || !hasLeaves))
            {
                session.error = gateError;
                return session;
            }
        }

        session.componentTasks = deriveComponentTasks(m_graph);

        if (config.runLibrarian && !session.componentTasks.empty()
            && !m_libraryIndex.entries().empty())
        {
            if (auto const budgetError = budgetErrorNow(); !budgetError.empty())
            {
                session.error = budgetError;
                return session;
            }
            // Runs before any leaf conversation exists: imported functions are in the assembly
            // when the component agent captures its baseline and reads the program state.
            m_graph.setPhase(design::DesignPhase::GenerateSolutionPrinciples);
            m_ctx.librarySelection.clear();
            m_ctx.librarySelectionReported = false;
            std::string const prompt = buildLibrarianPrompt(userRequest, session.componentTasks);
            AgentLimits const limits = remainingLimits(config.librarianLimits);
            auto const outcome =
              m_phaseRunner
                ? m_phaseRunner(AgentRole::Librarian, prompt, limits)
                : runRolePhase(AgentRole::Librarian,
                               design::DesignToolSurface::Librarian,
                               prompt,
                               limits,
                               effectiveAutonomy,
                               cancellation,
                               trace);
            session.librarianTurns = outcome.modelTurns;
            session.librarianToolCalls = outcome.toolCalls;
            session.librarianUsage = outcome.usage;
            recordPhaseSpend(outcome);
            if (!outcome.completed)
            {
                // Advisory: components still run and the orchestrator falls back to its own
                // per-task library search.
                session.librarianError = outcome.error.empty() ? "Librarian phase did not complete"
                                                               : outcome.error;
            }
            mergeLibrarySelection(session.componentTasks, m_ctx.librarySelection);
        }

        if (config.runComponents)
        {
            if (session.componentTasks.empty())
            {
                session.error = "Decomposition produced no leaf component nodes";
                return session;
            }
            // The library research is the last Explore step: from here on the run develops
            // components. Without this the graph stays in GenerateSolutionPrinciples for every
            // leaf turn and the UI keeps showing Explore as the active phase.
            m_graph.setPhase(design::DesignPhase::DevelopComponents);
            DesignOrchestrator orchestrator(m_graph, m_todos, m_targetDocument, m_runtime);
            orchestrator.setProviderFactory(m_componentProviderFactory ? m_componentProviderFactory
                                                                       : m_providerFactory);
            if (m_orchestratorProviderFactory)
            {
                orchestrator.setOrchestratorProviderFactory(m_orchestratorProviderFactory);
            }
            orchestrator.setEventQueue(m_eventQueue);
            orchestrator.setRunControl(m_runControl);
            orchestrator.setPermissionPolicy(m_policy);
            if (m_contextPolicy.has_value())
            {
                orchestrator.setContextPolicy(*m_contextPolicy);
            }
            orchestrator.setRunHooks(m_runHooks);
            orchestrator.setUserRequest(userRequest);
            orchestrator.setSharedConversation(m_sharedRunConversation);
            // The host's viewport capture and vision judge drive the per-iteration visual review;
            // without them the owner closes iterations without ever seeing the geometry.
            orchestrator.setVisualCallbacks(
              m_ctx.captureViewport, m_ctx.visualJudge, m_ctx.supportsVision);
            OrchestratorConfig orchestratorConfig = config.orchestrator;
            if (orchestratorConfig.maxTotalModelTurns != 0)
            {
                if (spentModelTurns >= orchestratorConfig.maxTotalModelTurns)
                {
                    session.error = "Global model turn budget exceeded";
                    return session;
                }
                orchestratorConfig.maxTotalModelTurns -= spentModelTurns;
            }
            if (orchestratorConfig.maxTotalToolCalls != 0)
            {
                if (spentToolCalls >= orchestratorConfig.maxTotalToolCalls)
                {
                    session.error = "Global tool-call budget exceeded";
                    return session;
                }
                orchestratorConfig.maxTotalToolCalls -= spentToolCalls;
            }
            if (orchestratorConfig.maxTotalWallTime.count() > 0)
            {
                auto const elapsed = std::chrono::steady_clock::now() - sessionStart;
                if (elapsed >= orchestratorConfig.maxTotalWallTime)
                {
                    session.error = "Global wall time budget exceeded";
                    return session;
                }
                orchestratorConfig.maxTotalWallTime
                  -= std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
            }
            // Scrum: the first pass accepts MVPs on the coarse gates, later iterations prove the
            // full acceptance checklist.
            orchestratorConfig.mvpGateRelaxed = true;
            orchestratorConfig.autonomous =
              effectiveAutonomy == AutonomyLevel::WorkAutonomously;
            session.orchestration =
              orchestrator.run(session.componentTasks, orchestratorConfig, cancellation, trace);
            spentModelTurns += session.orchestration.totalModelTurns;
            spentToolCalls += session.orchestration.totalToolCalls;
            if (!session.orchestration.completed)
            {
                session.error = session.orchestration.error.empty()
                                  ? "Component orchestration did not complete"
                                  : session.orchestration.error;
                return session;
            }
        }
        }

        if (config.finishAtEnd)
        {
            struct AutoFinishGuard
            {
                design::DesignToolContext & ctx;
                bool previous;
                ~AutoFinishGuard()
                {
                    ctx.autoCompleteDesignGraphOnFinish = previous;
                }
            } const finishGuard{m_ctx, m_ctx.autoCompleteDesignGraphOnFinish};
            if (config.continuousDevelop)
            {
                m_ctx.autoCompleteDesignGraphOnFinish = true;
            }

            // Run `finish_design` before checking for remaining unchecked entries so unscoped
            // deterministic gates (e.g. from the Requirements phase) are evaluated against the
            // composed target document first.
            tools::ToolRegistry fullRegistry;
            design::registerDesignTools(fullRegistry, m_ctx, design::DesignToolSurface::Full);
            if (auto finish = fullRegistry.getTool("finish_design");
                finish && m_targetDocument != nullptr)
            {
                auto finishResult = coro::sync_wait(
                  finish->execute(nlohmann::json::object(), cancellation));
                // The continuous path already ran its own continuation loop above. The
                // hierarchical path gets the same chance here: a rejection carries the judge
                // verdict and the failing gates, so a bounded repair run can fix them instead of
                // ending the session with the evidence unseen.
                if (!finishResult.value("success", false) && !config.continuousDevelop
                    && config.maxFinishContinuations != 0 && m_providerFactory
                    && !cancellation.isCancelled())
                {
                    auto provider = m_providerFactory();
                    if (provider)
                    {
                        PermissionPolicy repairPolicy = m_policy;
                        tools::ToolExecutor repairExecutor(
                          fullRegistry,
                          [&repairPolicy](tools::ToolDefinition const & def,
                                          nlohmann::json const & args)
                          { return repairPolicy.evaluateTool(def, args); });
                        ContextBuilder repairBuilder;
                        repairBuilder.setRole(AgentRole::Default);
                        repairBuilder.setGeometryToolSurface(false);
                        if (m_ctx.skills != nullptr)
                        {
                            repairBuilder.setAvailableSkills(fullRegistry, *m_ctx.skills);
                        }
                        AgentEventQueue localEvents;
                        AgentEventQueue & repairEvents = m_eventQueue != nullptr
                                                           ? *m_eventQueue
                                                           : localEvents;
                        Conversation repairConversation;
                        repairConversation.appendUserText(finishRejectionText(finishResult));
                        AgentLoop repairLoop;
                        int continuations = 0;
                        while (!finishResult.value("success", false)
                               && (config.maxFinishContinuations < 0
                                   || static_cast<std::size_t>(continuations)
                                        < static_cast<std::size_t>(
                                          config.maxFinishContinuations))
                               && !cancellation.isCancelled())
                        {
                            ++continuations;
                            if (auto const budgetError = budgetErrorNow(); !budgetError.empty())
                            {
                                session.error = budgetError;
                                return session;
                            }
                            auto const repairResult = coro::sync_wait(repairLoop.run(
                              repairConversation,
                              *provider,
                              fullRegistry,
                              repairExecutor,
                              repairBuilder,
                              repairPolicy,
                              repairEvents,
                              remainingLimits(config.continuationLimits),
                              cancellation,
                              AgentRunOptions{
                                .isDesignComplete =
                                  [this]()
                                  { return m_graph.phase() == design::DesignPhase::Complete; },
                                .confirmCallback = m_runHooks.confirmCallback,
                                .traceRecorder = trace,
                                .runControl = m_runControl,
                                .secondaryLimitProbe = m_runHooks.secondaryLimitProbe,
                                .steering = m_runHooks.steering,
                                .problemSolverProvider = m_runHooks.problemSolverProvider,
                                .onStallBlocked = m_runHooks.onStallBlocked,
                                .stallReanchorProvider = m_runHooks.stallReanchorProvider}));
                            session.developTurns += repairResult.modelTurns;
                            session.developToolCalls += repairResult.toolCalls;
                            session.developUsage.accumulate(repairResult.usage);
                            spentModelTurns += repairResult.modelTurns;
                            spentToolCalls += repairResult.toolCalls;
                            if (m_ctx.transactions.isActive()
                                && m_targetDocument->getAssembly() != nullptr)
                            {
                                (void) m_targetDocument->waitForAssemblyToken();
                                (void) m_ctx.transactions.commitEdit(
                                  *m_targetDocument->getAssembly());
                            }
                            finishResult = attemptFinish(cancellation);
                            if (!finishResult.value("success", false)
                                && (config.maxFinishContinuations < 0
                                    || static_cast<std::size_t>(continuations)
                                         < static_cast<std::size_t>(
                                           config.maxFinishContinuations)))
                            {
                                repairConversation.appendUserText(
                                  finishRejectionText(finishResult));
                            }
                        }
                    }
                }
                if (!finishResult.value("success", false))
                {
                    session.error = finishResult.value(
                      "error", std::string{"finish_design did not succeed"});
                    return session;
                }
            }
            else
            {
                for (auto const & item : m_todos.items())
                {
                    for (auto const & entry : item.checklist)
                    {
                        if (!entry.checked)
                        {
                            session.error = "Unchecked checklist entry: " + entry.label;
                            return session;
                        }
                    }
                }
                m_graph.setPhase(design::DesignPhase::Complete);
            }
        }

        session.completed = true;
        return session;
    }
} // namespace gladius::agent
