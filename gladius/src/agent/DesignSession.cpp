#include "DesignSession.h"

#include "../Document.h"
#include "../design/DesignTools.h"
#include "../tools/ToolExecutor.h"
#include "../tools/ToolRegistry.h"
#include "KnowledgeStore.h"
#include "SkillLoader.h"

#include <sstream>

namespace gladius::agent
{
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
            tasks.push_back(std::move(task));
        }
        return tasks;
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

        Conversation conversation;
        conversation.appendUserText(prompt);

        m_ctx.subtaskReports = 0;
        m_ctx.lastSubtaskSummary.clear();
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
            .snapshotProvider =
              [this, autonomy]()
              {
                  DesignContextSnapshot snap;
                  snap.autonomy = autonomy;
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
            .traceRecorder = trace}));

        outcome.modelTurns = result.modelTurns;
        outcome.toolCalls = result.toolCalls;
        outcome.usage = result.usage;
        outcome.error = result.error;
        outcome.completed = result.completed && m_ctx.subtaskReports > 0;
        if (result.completed && m_ctx.subtaskReports == 0)
        {
            outcome.error = "Phase ended without report_subtask";
        }
        return outcome;
    }

    DesignSessionResult DesignSession::run(std::string const & userRequest,
                                           DesignSessionConfig const & config,
                                           io::CancellationToken const & cancellation,
                                           trace::AgentTraceRecorder * trace)
    {
        DesignSessionResult session;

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
            if (!outcome.completed)
            {
                session.error = outcome.error.empty() ? "Requirements phase did not complete"
                                                      : outcome.error;
                return session;
            }
            if (m_graph.requirements().empty())
            {
                session.error = "Requirements phase produced no requirements";
                return session;
            }
        }

        if (config.runDecomposition)
        {
            m_graph.setPhase(design::DesignPhase::DecomposeFunctions);
            std::string prompt = userRequest;
            prompt += "\n\nPHASE: DECOMPOSITION. Split the requirements into a component tree, give "
                      "every leaf an interface and a checklist entry, and call report_subtask.";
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
            if (!outcome.completed)
            {
                session.error = outcome.error.empty() ? "Decomposition phase did not complete"
                                                      : outcome.error;
                return session;
            }
        }

        session.componentTasks = deriveComponentTasks(m_graph);

        if (config.runComponents)
        {
            if (session.componentTasks.empty())
            {
                session.error = "Decomposition produced no leaf component nodes";
                return session;
            }
            DesignOrchestrator orchestrator(m_graph, m_todos, m_targetDocument, m_runtime);
            orchestrator.setProviderFactory(m_providerFactory);
            orchestrator.setEventQueue(m_eventQueue);
            session.orchestration =
              orchestrator.run(session.componentTasks, config.orchestrator, cancellation, trace);
            if (!session.orchestration.completed)
            {
                session.error = session.orchestration.error.empty()
                                  ? "Component orchestration did not complete"
                                  : session.orchestration.error;
                return session;
            }
        }

        if (config.finishAtEnd)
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
            // The final ceremony is the same tool a single-agent run uses: it checks
            // renderability, the active configuration and the remaining document gates.
            tools::ToolRegistry fullRegistry;
            design::registerDesignTools(fullRegistry, m_ctx, design::DesignToolSurface::Full);
            if (auto finish = fullRegistry.getTool("finish_design"))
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
                m_graph.setPhase(design::DesignPhase::Complete);
            }
        }

        session.completed = true;
        return session;
    }
} // namespace gladius::agent
