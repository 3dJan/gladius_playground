#include "DesignSession.h"

#include "../Document.h"
#include "../design/DesignTools.h"
#include "../tools/ToolExecutor.h"
#include "../tools/ToolRegistry.h"
#include "KnowledgeStore.h"
#include "SkillLoader.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <sstream>

namespace gladius::agent
{
    namespace
    {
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
        std::vector<std::string> gaps;
        for (auto const & [nodeId, node] : graph.nodes())
        {
            if (!isLeaf(node))
            {
                continue;
            }
            // A declarative boolean Feature node (e.g. intersection/difference over two targets)
            // is composed deterministically by DesignOrchestrator and does not need its own
            // variant, interface, or leaf checklist.
            if (node.type == design::DesignNodeType::Feature && node.targets.size() >= 2)
            {
                continue;
            }
            std::vector<std::string> missing;
            if (node.variantIds.empty())
            {
                missing.push_back("a variant (create_variant)");
            }
            else if (interfacesRequired && !hasInterfaceOnAnyVariant(graph, node))
            {
                missing.push_back("an interface (define_interface)");
            }
            if (!hasScopedChecklistEntry(todos, nodeId))
            {
                missing.push_back("a checklist entry scoped to " + nodeId
                                  + " (add_todo_item whose checklist entries carry scopeNodeId)");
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
                                                    trace::AgentTraceRecorder * trace)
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
        PermissionPolicy policy;
        policy.setAutonomy(autonomy);
        tools::ToolExecutor executor(registry,
                                     [&policy](tools::ToolDefinition const & def,
                                               nlohmann::json const & args)
                                     { return policy.evaluateTool(def, args); });

        ContextBuilder contextBuilder;
        contextBuilder.setRole(role);
        contextBuilder.setGeometryToolSurface(false);

        Conversation localConversation;
        Conversation & conversation =
          m_sharedRunConversation != nullptr ? *m_sharedRunConversation : localConversation;
        conversation.appendUserText(prompt);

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
            .snapshotProvider =
              [this, autonomy]()
              {
                  DesignContextSnapshot snap;
                  snap.autonomy = autonomy;
                  snap.supportsVision = m_ctx.supportsVision;
                  snap.designPhase = design::toString(m_graph.phase());
                  for (auto const & requirement : m_graph.requirements())
                  {
                      snap.requirementsSummary += "- " + requirement.id + " ["
                                                  + requirement.category
                                                  + (requirement.mandatory ? ", mandatory" : ", optional")
                                                  + "] \"" + requirement.description + "\"\n";
                  }
                  snap.designGraphSummary = m_graph.summarize();
                  snap.todoSummary = m_todos.summarize();
                  if (m_ctx.skills)
                  {
                      snap.availableSkillsSummary = m_ctx.skills->summarizeForPrompt();
                  }
                  return snap;
              },
            .traceRecorder = trace,
            .runControl = m_runControl}));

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

    DesignSessionResult DesignSession::run(std::string const & userRequest,
                                           DesignSessionConfig const & config,
                                           io::CancellationToken const & cancellation,
                                           trace::AgentTraceRecorder * trace)
    {
        DesignSessionResult session;

        if (config.orchestrator.conversationReuse == ConversationReuse::SharedAcrossAllRuns)
        {
            // All-runs mode keeps one role-scoped timeline warm across phases and orchestrator
            // runs; the orchestrator appends through the same pointer.
            m_sharedRunConversationStorage.clear();
            m_sharedRunConversation = &m_sharedRunConversationStorage;
        }

        if (config.runRequirements)
        {
            m_graph.setPhase(design::DesignPhase::ClarifyRequirements);
            std::string prompt = userRequest;
            prompt += "\n\nPHASE: REQUIREMENTS. Turn the request into quantified requirements and an "
                      "acceptance checklist (create_todo_list), then call report_subtask.";
            auto const outcome =
              m_phaseRunner
                ? m_phaseRunner(AgentRole::Requirements, prompt, config.requirementsLimits)
                : runRolePhase(AgentRole::Requirements,
                               design::DesignToolSurface::Requirements,
                               prompt,
                               config.requirementsLimits,
                               config.autonomy,
                               cancellation,
                               trace);
            session.requirementsTurns = outcome.modelTurns;
            session.requirementsToolCalls = outcome.toolCalls;
            session.requirementsUsage = outcome.usage;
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
        }

        if (config.continuousDevelop)
        {
            m_graph.setPhase(design::DesignPhase::DevelopComponents);
            auto provider = m_providerFactory ? m_providerFactory() : nullptr;
            if (!provider)
            {
                session.error = "No provider configured for continuous develop phase";
                return session;
            }

            tools::ToolRegistry registry;
            design::registerDesignTools(registry, m_ctx, design::DesignToolSurface::ContinuousDevelop);

            PermissionPolicy policy;
            policy.setAutonomy(config.autonomy);
            tools::ToolExecutor executor(registry,
                                         [&policy](tools::ToolDefinition const & def,
                                                   nlohmann::json const & args)
                                         { return policy.evaluateTool(def, args); });

            ContextBuilder contextBuilder;
            contextBuilder.setRole(AgentRole::Default);
            contextBuilder.setGeometryToolSurface(true);
            {
                ContextPolicy devPolicy = contextBuilder.contextPolicy();
                devPolicy.maxImagesInHistory = 2;
                devPolicy.imagePruneChunk = 2;
                if (config.orchestrator.componentMaxContextTokens > 0)
                {
                    devPolicy.maxContextTokens = config.orchestrator.componentMaxContextTokens * 3;
                }
                contextBuilder.setContextPolicy(devPolicy);
            }

            Conversation localConversation;
            Conversation & conversation =
              m_sharedRunConversation != nullptr ? *m_sharedRunConversation : localConversation;
            std::ostringstream prompt;
            prompt << userRequest
                   << "\n\nPHASE: DEVELOP & VALIDATE. Requirements and the acceptance checklist "
                      "have been established (see CURRENT STATE).\n"
                      "Build and compose all parts incrementally in the live `main` assembly so "
                      "every bounds, cross-section, and viewport check evaluates the real model in "
                      "one shared coordinate frame. Call `finish_design` once the geometry and "
                      "checklist match the request.";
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

            AgentEventQueue localEvents;
            AgentEventQueue & events = m_eventQueue != nullptr ? *m_eventQueue : localEvents;
            AgentLoop loop;
            auto const devResult = coro::sync_wait(loop.run(
              conversation,
              *provider,
              registry,
              executor,
              contextBuilder,
              policy,
              events,
              config.developLimits,
              cancellation,
              AgentRunOptions{
                .isDesignComplete =
                  [this]() { return m_graph.phase() == design::DesignPhase::Complete; },
                .snapshotProvider =
                  [this, autonomy = config.autonomy]()
                  {
                      DesignContextSnapshot snap;
                      snap.autonomy = autonomy;
                      snap.supportsVision = m_ctx.supportsVision;
                      snap.designPhase = design::toString(m_graph.phase());
                      for (auto const & requirement : m_graph.requirements())
                      {
                          snap.requirementsSummary += "- " + requirement.id + " ["
                                                      + requirement.category
                                                      + (requirement.mandatory ? ", mandatory" : ", optional")
                                                      + "] \"" + requirement.description + "\"\n";
                      }
                      snap.designGraphSummary = m_graph.summarize();
                      snap.todoSummary = m_todos.summarize();
                      if (m_ctx.skills)
                      {
                          snap.availableSkillsSummary = m_ctx.skills->summarizeForPrompt();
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
                .runControl = m_runControl}));

            if (m_ctx.transactions.isActive() && m_targetDocument != nullptr
                && m_targetDocument->getAssembly() != nullptr)
            {
                auto const assemblyToken = m_targetDocument->waitForAssemblyToken();
                (void) m_ctx.transactions.commitEdit(*m_targetDocument->getAssembly());
            }

            session.developTurns = devResult.modelTurns;
            session.developToolCalls = devResult.toolCalls;
            session.developUsage = devResult.usage;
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
        }
        else
        {
            if (config.runDecomposition)
        {
            m_graph.setPhase(design::DesignPhase::DecomposeFunctions);
            std::string prompt = userRequest;
            prompt += "\n\nPHASE: DECOMPOSITION. Split the requirements into a component tree, give "
                      "every leaf a variant and a scoped checklist entry (an interface too when the "
                      "design has several components), and call report_subtask.";
            auto const outcome =
              m_phaseRunner
                ? m_phaseRunner(AgentRole::Decomposition, prompt, config.decompositionLimits)
                : runRolePhase(AgentRole::Decomposition,
                               design::DesignToolSurface::Decomposition,
                               prompt,
                               config.decompositionLimits,
                               config.autonomy,
                               cancellation,
                               trace);
            session.decompositionTurns = outcome.modelTurns;
            session.decompositionToolCalls = outcome.toolCalls;
            session.decompositionUsage = outcome.usage;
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

        if (config.runLibrarian && !session.componentTasks.empty())
        {
            // Runs before any leaf conversation exists: imported functions are in the assembly
            // when the component agent captures its baseline and reads the program state.
            m_graph.setPhase(design::DesignPhase::GenerateSolutionPrinciples);
            m_ctx.librarySelection.clear();
            m_ctx.librarySelectionReported = false;
            std::string const prompt = buildLibrarianPrompt(userRequest, session.componentTasks);
            auto const outcome =
              m_phaseRunner
                ? m_phaseRunner(AgentRole::Librarian, prompt, config.librarianLimits)
                : runRolePhase(AgentRole::Librarian,
                               design::DesignToolSurface::Librarian,
                               prompt,
                               config.librarianLimits,
                               config.autonomy,
                               cancellation,
                               trace);
            session.librarianTurns = outcome.modelTurns;
            session.librarianToolCalls = outcome.toolCalls;
            session.librarianUsage = outcome.usage;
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
            orchestrator.setSharedConversation(m_sharedRunConversation);
            // The host's viewport capture and vision judge drive the per-iteration visual review;
            // without them the owner closes iterations without ever seeing the geometry.
            orchestrator.setVisualCallbacks(
              m_ctx.captureViewport, m_ctx.visualJudge, m_ctx.supportsVision);
            OrchestratorConfig orchestratorConfig = config.orchestrator;
            // Scrum: the first pass accepts MVPs on the coarse gates, later iterations prove the
            // full acceptance checklist.
            orchestratorConfig.mvpGateRelaxed = true;
            if (config.autonomy == AutonomyLevel::WorkAutonomously)
            {
                orchestratorConfig.autonomous = true;
            }
            session.orchestration =
              orchestrator.run(session.componentTasks, orchestratorConfig, cancellation, trace);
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
                auto const finishResult = coro::sync_wait(
                  finish->execute(nlohmann::json::object(), cancellation));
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
