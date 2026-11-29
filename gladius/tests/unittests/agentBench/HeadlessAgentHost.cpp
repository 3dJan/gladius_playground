#include "HeadlessAgentHost.h"

#include "Document.h"
#include "EventLogger.h"
#include "FileSystemUtils.h"
#include "agent/DesignOrchestrator.h"
#include "agent/providers/AnthropicProvider.h"
#include "agent/providers/OpenAiProvider.h"
#include "compute/BoundingBoxContracts.h"
#include "compute/RenderContracts.h"
#include "compute/ViewportFraming.h"
#include "design/Renderability.h"
#include "io/SurfaceExtractionOptions.h"
#include "ui/OrbitalCamera.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>

namespace gladius::agent::bench
{
    namespace
    {
        /// @brief Role and tool surface a `toolSurface` name stands for
        /// @details Lets one environment variable simulate a whole role of the hierarchical
        ///          topology in a single-agent run: prompt, tool list and prompt-cadence flag move
        ///          together, exactly as the orchestrator would configure a sub-agent.
        struct SurfaceProfile
        {
            design::DesignToolSurface surface = design::DesignToolSurface::Full;
            AgentRole role = AgentRole::Default;
            /// @brief True when the prompt may describe snippet writing and must drop the finish ceremony
            bool geometryPrompt = false;
        };

        SurfaceProfile surfaceProfile(std::string const & name)
        {
            if (name == "geometry")
            {
                return {design::DesignToolSurface::GeometryOnly, AgentRole::Default, true};
            }
            if (name == "requirements")
            {
                return {design::DesignToolSurface::Requirements, AgentRole::Requirements, false};
            }
            if (name == "decomposition")
            {
                return {design::DesignToolSurface::Decomposition, AgentRole::Decomposition, false};
            }
            if (name == "component")
            {
                return {design::DesignToolSurface::Component, AgentRole::Component, true};
            }
            if (name == "review")
            {
                return {design::DesignToolSurface::Review, AgentRole::Review, false};
            }
            return {};
        }

        [[nodiscard]] std::string envOr(char const * name, std::string const & fallback)
        {
            char const * const value = std::getenv(name);
            return (value != nullptr && *value != '\0') ? std::string{value} : fallback;
        }

        [[nodiscard]] int envInt(char const * name, int fallback)
        {
            std::string const raw = envOr(name, "");
            if (raw.empty())
            {
                return fallback;
            }
            try
            {
                return std::stoi(raw);
            }
            catch (std::exception const &)
            {
                return fallback;
            }
        }

        /// @brief Splits a `;`-separated environment list into script entries
        [[nodiscard]] std::vector<std::string> envList(char const * name)
        {
            std::vector<std::string> out;
            std::string const raw = envOr(name, "");
            std::size_t start = 0;
            while (start <= raw.size())
            {
                auto const end = raw.find(';', start);
                auto const piece = raw.substr(start, end == std::string::npos ? std::string::npos : end - start);
                if (!piece.empty())
                {
                    out.push_back(piece);
                }
                if (end == std::string::npos)
                {
                    break;
                }
                start = end + 1;
            }
            return out;
        }

        /// @brief Orbital pitch/yaw angles of the named camera preset
        [[nodiscard]] std::pair<float, float> viewPitchYaw(std::string const & view)
        {
            constexpr float kQuarterPi = 0.7853981633974483f;
            if (view == "front")
            {
                return {0.06f, -1.5707963f};
            }
            if (view == "top")
            {
                // Slightly off the pole: the orbital camera derives its up vector from world Z.
                return {1.35f, -1.5707963f};
            }
            if (view == "bottom")
            {
                return {-1.35f, -1.5707963f};
            }
            if (view == "side")
            {
                return {0.06f, -3.1415927f};
            }
            return {kQuarterPi * 0.8f, -2.0f}; // isometric
        }

        /// @brief Extra camera distance so judge views do not touch the image borders
        constexpr float kJudgeViewMargin = 0.6f;

        [[nodiscard]] bool hasComponentDescendant(design::DesignGraph const & graph,
                                                  design::DesignNode const & node)
        {
            for (auto const & childId : node.children)
            {
                auto const * child = graph.findNode(childId);
                if (child == nullptr)
                {
                    continue;
                }
                if (child->type == design::DesignNodeType::Component
                    || hasComponentDescendant(graph, *child))
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] std::vector<agent::ComponentTask>
        leafComponentTasks(design::DesignGraph const & graph)
        {
            std::vector<agent::ComponentTask> tasks;
            for (auto const & [nodeId, node] : graph.nodes())
            {
                if (node.type == design::DesignNodeType::Component
                    && !hasComponentDescendant(graph, node))
                {
                    tasks.push_back(agent::ComponentTask{.nodeId = nodeId});
                }
            }
            return tasks;
        }
    } // namespace

    UserLibrarySandbox::UserLibrarySandbox(std::filesystem::path directory)
        : m_directory(std::move(directory))
    {
        std::error_code ec;
        std::filesystem::create_directories(m_directory, ec);
        char const * const previous = std::getenv("GLADIUS_USER_LIBRARY_DIR");
        m_hadPrevious = previous != nullptr;
        if (m_hadPrevious)
        {
            m_previous = previous;
        }
        setenv("GLADIUS_USER_LIBRARY_DIR", m_directory.string().c_str(), 1);
    }

    UserLibrarySandbox::~UserLibrarySandbox()
    {
        if (m_hadPrevious)
        {
            setenv("GLADIUS_USER_LIBRARY_DIR", m_previous.c_str(), 1);
        }
        else
        {
            unsetenv("GLADIUS_USER_LIBRARY_DIR");
        }
    }

    BenchRunConfig BenchRunConfig::fromEnvironment()
    {
        BenchRunConfig config;
        config.endpoint = envOr("GLADIUS_AGENT_BENCH_ENDPOINT", config.endpoint);
        config.model = envOr("GLADIUS_AGENT_BENCH_MODEL", config.model);
        config.apiKey = envOr("GLADIUS_AGENT_BENCH_API_KEY", config.apiKey);
        config.api = envOr("GLADIUS_AGENT_BENCH_API", config.api);
        config.stream = envOr("GLADIUS_AGENT_BENCH_STREAM", "1") != "0";
        config.maxModelTurns = envInt("GLADIUS_AGENT_BENCH_MAX_TURNS", config.maxModelTurns);
        config.maxToolCalls = static_cast<std::size_t>(
          std::max(0, envInt("GLADIUS_AGENT_BENCH_MAX_TOOL_CALLS",
                             static_cast<int>(config.maxToolCalls))));
        int const defaultWallMinutes = static_cast<int>(
          std::chrono::duration_cast<std::chrono::minutes>(config.maxWallTime).count());
        config.maxWallTime = std::chrono::minutes(
          std::max(1, envInt("GLADIUS_AGENT_BENCH_WALL_MINUTES", defaultWallMinutes)));
        config.renderWidth = static_cast<std::uint32_t>(
          std::max(64, envInt("GLADIUS_AGENT_BENCH_RENDER_SIZE",
                              static_cast<int>(config.renderWidth))));
        config.renderHeight = config.renderWidth;
        config.providerTimeoutSeconds =
          std::max(30, envInt("GLADIUS_AGENT_BENCH_TIMEOUT_SECONDS", config.providerTimeoutSeconds));
        config.providerMaxTokens =
          std::max(256, envInt("GLADIUS_AGENT_BENCH_MAX_TOKENS", config.providerMaxTokens));
        config.providerThinkingTokens =
          std::max(0, envInt("GLADIUS_AGENT_BENCH_THINKING_TOKENS", config.providerThinkingTokens));
        config.providerReasoningEffort =
          envOr("GLADIUS_AGENT_BENCH_REASONING_EFFORT", config.providerReasoningEffort);
        config.cacheBreakpoints = envOr("GLADIUS_AGENT_BENCH_CACHE_BREAKPOINTS", config.cacheBreakpoints);
        // The benchmark measures geometry-design capability, so by default it runs the lean tool
        // surface: fewer definitions per turn, finish_design fills in the design-graph bookkeeping
        // itself, and the viewport review budget is capped. Each switch can be turned back off with
        // its own variable to A/B a change; the product host always uses the full surface.
        config.toolSurface = envOr("GLADIUS_AGENT_BENCH_TOOL_SURFACE", std::string{"geometry"});
        config.scopeNodeId = envOr("GLADIUS_AGENT_BENCH_SCOPE_NODE", std::string{});
        config.documentSeed = envOr("GLADIUS_AGENT_BENCH_DOCUMENT_SEED", std::string{"template"});
        config.autoCompleteDesignGraph =
          envOr("GLADIUS_AGENT_BENCH_AUTO_FINISH_GRAPH", "1") != "0";
        config.maxViewportReviews = std::max(0, envInt("GLADIUS_AGENT_BENCH_MAX_VIEWPORT_REVIEWS", 2));
        config.decisionScript = envList("GLADIUS_AGENT_BENCH_DECISIONS");
        // "<afterTurn>:<message>" entries, ';' separated, e.g. "2:make the wall 2mm thick"
        for (auto const & entry : envList("GLADIUS_AGENT_BENCH_STEER"))
        {
            auto const split = entry.find(':');
            if (split == std::string::npos || split == 0)
            {
                continue;
            }
            int const afterTurn = std::atoi(entry.substr(0, split).c_str());
            if (afterTurn <= 0)
            {
                continue;
            }
            config.steeringScript.emplace_back(afterTurn, entry.substr(split + 1));
        }
        config.topology = envOr("GLADIUS_AGENT_BENCH_TOPOLOGY", std::string{"single"});
        return config;
    }

    HeadlessAgentHost::HeadlessAgentHost(BenchRunConfig config)
        : m_config(std::move(config))
        , m_executor(m_registry,
                      [this](tools::ToolDefinition const & def, nlohmann::json const & args) {
                          return m_policy.evaluateTool(def, args);
                      })
    {
    }

    HeadlessAgentHost::~HeadlessAgentHost() = default;

    BenchAvailability HeadlessAgentHost::initialize()
    {
        m_runtime = compute::ApplicationComputeRuntime::createWebGPU();
        if (!m_runtime || !m_runtime->isAvailable())
        {
            m_initializeError = "WebGPU runtime unavailable: "
                                + (m_runtime ? m_runtime->getErrorMessage() : std::string{"null"});
            return {false, m_initializeError};
        }

        m_logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        m_document = std::make_unique<Document>(m_logger);
        m_document->setBackendRuntime(m_runtime.get());
        seedDocument();
        if (!m_initializeError.empty())
        {
            return {false, m_initializeError};
        }

        // Hermetic user library so export counting never touches the developer's library.
        auto const userLibrary = getUserLibraryDir();
        (void)syncShippedLibrary();

        m_knowledge.setStoragePath((userLibrary.parent_path() / "agent-knowledge.json").string());

        auto const profile = surfaceProfile(m_config.toolSurface);
        m_toolSurface = profile.surface;
        m_role = profile.role;
        m_geometryOnlySurface = profile.geometryPrompt;
        m_contextBuilder.setGeometryToolSurface(m_geometryOnlySurface);
        m_contextBuilder.setRole(m_role);

        m_toolCtx = std::make_unique<design::DesignToolContext>(design::DesignToolContext{
          m_graph,
          m_catalogue,
          m_transactions,
          m_checkpoints,
          m_document.get(),
          [this](int w, int h, std::string const & preset, compute::ProjectionMode projection) {
              return captureViewport(w, h, preset, projection);
          },
          nullptr,
          []() {},
          &m_skills,
          &m_todos,
          &m_knowledge,
          m_config.autoCompleteDesignGraph,
          static_cast<std::size_t>(std::max(0, m_config.maxViewportReviews)),
          /*viewportReviewsUsed=*/0,
          /*generateImage=*/nullptr,
          agent::makeScriptedAskUserCallback(m_config.decisionScript, m_decisions),
          /*userQuestionsAsked=*/0});
        design::registerDesignTools(m_registry, *m_toolCtx, m_toolSurface);
        m_policy.setAutonomy(agent::AutonomyLevel::WorkAutonomously);
        return {true, {}};
    }

    design::ViewportCaptureResult HeadlessAgentHost::captureViewport(
      int width,
      int height,
      std::string const & preset,
      compute::ProjectionMode const projection) const
    {
        auto const clampedWidth = static_cast<std::uint32_t>(std::clamp(width, 64, 1024));
        auto const clampedHeight = static_cast<std::uint32_t>(std::clamp(height, 64, 1024));
        return renderView(preset.empty() ? "isometric" : preset,
                          clampedWidth,
                          clampedHeight,
                          projection);
    }

    design::ViewportCaptureResult HeadlessAgentHost::renderView(std::string const & view,
                                                                std::uint32_t const size) const
    {
        return renderView(view,
                          size,
                          size,
                          compute::ProjectionMode::Orthographic);
    }

    std::filesystem::path HeadlessAgentHost::templatePath() const
    {
        return getAppDir() / "examples" / "template.3mf";
    }

    void HeadlessAgentHost::seedDocument()
    {
        // The template is what a user gets from File > New: root function (ID 3), primitive helpers,
        // domain object, level set, volumetric data and build item. Seeding it keeps the benchmark
        // measuring design capability instead of scaffold construction.
        if (m_config.documentSeed == "blank")
        {
            m_document->newModel();
            return;
        }

        auto const path = templatePath();
        if (!std::filesystem::exists(path))
        {
            // Silently falling back to a blank document made every downstream metric meaningless.
            m_initializeError = "Benchmark template document not found at " + path.string();
            return;
        }
        m_document->load(path);
    }

    namespace
    {
        CacheBreakpointPlacement parseCacheBreakpoints(std::string const & raw)
        {
            if (raw == "none")
            {
                return CacheBreakpointPlacement::None;
            }
            if (raw == "all")
            {
                return CacheBreakpointPlacement::CacheAll;
            }
            if (raw == "conversation")
            {
                return CacheBreakpointPlacement::ConversationEnd;
            }
            return CacheBreakpointPlacement::Tools;
        }
    }

    std::unique_ptr<IAiProvider> HeadlessAgentHost::makeDefaultProvider() const
    {
        ProviderConfig providerCfg;
        providerCfg.endpoint = m_config.endpoint;
        providerCfg.apiKey = m_config.apiKey;
        providerCfg.model = m_config.model;
        providerCfg.stream = m_config.stream;
        providerCfg.timeoutSeconds = m_config.providerTimeoutSeconds;
        providerCfg.maxTokens = m_config.providerMaxTokens;
        providerCfg.thinkingBudgetTokens = m_config.providerThinkingTokens;
        providerCfg.reasoningEffort = reasoningEffortFromString(m_config.providerReasoningEffort);
        providerCfg.cacheBreakpoints = parseCacheBreakpoints(m_config.cacheBreakpoints);

        if (m_config.api == "openai")
        {
            return std::make_unique<OpenAiProvider>(providerCfg);
        }
        return std::make_unique<AnthropicProvider>(providerCfg);
    }

    void HeadlessAgentHost::setTraceDirectory(std::filesystem::path directory)
    {
        m_traceDir = std::move(directory);
    }

    void HeadlessAgentHost::beginTaskTrace(AgentBenchTask const & task)
    {
        m_trace.reset();
        if (m_traceDir.empty())
        {
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(m_traceDir, ec);
        m_trace = std::make_unique<agent::trace::AgentTraceRecorder>(m_traceDir / "trace.jsonl");
        m_trace->setRunId(task.id);
        m_trace->recordRunMeta({{"taskId", task.id},
                                {"title", task.title},
                                {"endpoint", m_config.endpoint},
                                {"model", m_config.model},
                                {"api", m_config.api},
                                {"streaming", m_config.stream},
                                {"maxModelTurns", m_config.maxModelTurns},
                                {"maxToolCalls", m_config.maxToolCalls},
                                {"renderSize", m_config.renderWidth},
                                {"toolSurface", m_config.toolSurface},
                                {"requestedTopology", m_config.topology},
                                {"role", agentRoleName(m_role)},
                                {"scopeNodeId", m_config.scopeNodeId},
                                {"autoCompleteDesignGraph", m_config.autoCompleteDesignGraph},
                                {"maxViewportReviews", m_config.maxViewportReviews}});
    }

    std::int64_t HeadlessAgentHost::traceMark() const
    {
        return m_trace ? m_trace->mark() : 0;
    }

    void HeadlessAgentHost::tracePhase(std::string const & name,
                                       std::int64_t startedMark,
                                       nlohmann::json fields)
    {
        if (m_trace)
        {
            m_trace->recordPhase(name, startedMark, std::move(fields));
        }
    }

    std::filesystem::path HeadlessAgentHost::writeTaskTimeline() const
    {
        if (!m_trace)
        {
            return {};
        }
        std::string error;
        auto const path = m_traceDir / "timeline.json";
        if (!m_trace->writeTimeline(path, error))
        {
            return {};
        }
        return path;
    }

    AgentRunResult HeadlessAgentHost::runTask(AgentBenchTask const & task,
                                              std::unique_ptr<IAiProvider> provider,
                                              ProviderFactory componentProviderFactory)
    {
        if (!provider)
        {
            provider = makeDefaultProvider();
        }

        // Every task starts from an untouched document and design state so nothing measured for
        // one task leaks into the next one.
        beginTaskTrace(task);
        {
            agent::trace::ScopedTracePhase seeding(m_trace.get(), "seed_document");
            seedDocument();
            m_graph.clear();
            m_todos.clear();
            m_checkpoints.clear();
            m_knowledge.clear();
            m_graph.setPhase(design::DesignPhase::ClarifyRequirements);
            m_conversation.clear();
            m_conversation.appendUserText(task.prompt);
            if (m_toolCtx)
            {
                m_toolCtx->viewportReviewsUsed = 0;
                m_toolCtx->userQuestionsAsked = 0;
            }
            m_decisions.clear();
            m_steering.reset();
            m_snapshotTurns = 0;
        }

        AgentLimits limits;
        limits.maxModelTurns = m_config.maxModelTurns;
        limits.maxToolCalls = m_config.maxToolCalls;
        limits.maxWallTime = m_config.maxWallTime;

        AgentRunResult result;
        if (m_config.topology == "single")
        {
            result = runAgentLoop(m_conversation,
                                  *provider,
                                  m_registry,
                                  m_executor,
                                  m_contextBuilder,
                                  limits,
                                  task.prompt,
                                  m_config.scopeNodeId,
                                  [this]() { return m_graph.phase() == design::DesignPhase::Complete; },
                                  true);
        }
        else if (m_config.topology == "hierarchical")
        {
            if (!m_config.scopeNodeId.empty())
            {
                result.effectiveTopology = "not_executed";
                result.error = "A scoped benchmark run cannot use hierarchical topology";
            }
            else
            {
                result = runHierarchicalTask(
                  task, std::move(provider), std::move(componentProviderFactory), limits);
            }
        }
        else
        {
            result.effectiveTopology = "not_executed";
            result.error = "Unsupported benchmark topology '" + m_config.topology
                           + "'; expected 'single' or 'hierarchical'";
        }

        if (m_trace != nullptr)
        {
            m_trace->recordNote("steering_script",
                                {{"configured", m_config.steeringScript.size()},
                                 {"applied", result.steersApplied},
                                 {"leftover", result.leftoverSteers.size()}});
            m_trace->recordNote("topology_execution",
                                {{"requested", m_config.topology},
                                 {"effective", result.effectiveTopology},
                                 {"subAgentRuns", result.subAgentRuns},
                                 {"redesigns", result.redesigns}});
        }

        // Decisions are part of the measured behaviour: recording them makes a run replayable and
        // lets the comparison script see whether a change made the agent ask more or fewer questions.
        for (auto const & decision : m_decisions)
        {
            if (m_trace != nullptr)
            {
                m_trace->recordNote("user_decision",
                                    {{"questionId", decision.questionId},
                                     {"question", decision.question},
                                     {"script", decision.script},
                                     {"choice", decision.choice},
                                     {"assumed", decision.assumed},
                                     {"refused", decision.refused}});
            }
        }
        return result;
    }

    AgentRunResult HeadlessAgentHost::runAgentLoop(
      Conversation & conversation,
      IAiProvider & provider,
      tools::ToolRegistry const & registry,
      tools::ToolExecutor const & executor,
      ContextBuilder const & contextBuilder,
      AgentLimits const & limits,
      std::string const & userPrompt,
      std::string const & scopeNodeId,
      AgentLoop::CompletionPredicate completionPredicate,
      bool allowSteering)
    {
        agent::AgentLoop loop;
        return coro::sync_wait(loop.run(
          conversation,
          provider,
          registry,
          executor,
          contextBuilder,
          m_policy,
          m_events,
          limits,
          m_cancellation,
          std::move(completionPredicate),
          nullptr,
          [this, userPrompt, scopeNodeId, allowSteering]() {
              // Scripted steering: queued while this turn's context is built, so the loop drains it
              // at the start of the next turn, exactly where a live user submit would arrive.
              ++m_snapshotTurns;
              if (allowSteering)
              {
                  for (auto const & [afterTurn, text] : m_config.steeringScript)
                  {
                      if (static_cast<std::size_t>(afterTurn) == m_snapshotTurns)
                      {
                          (void) m_steering.push(SteeringMessage{text, {}, {}});
                      }
                  }
              }
              agent::DesignContextSnapshot snap;
              snap.autonomy = m_policy.autonomy();
              snap.designPhase = design::toString(m_graph.phase());
              if (m_document != nullptr)
              {
                  auto const facts = design::collectRenderabilityFacts(m_document.get());
                  if (!facts.isRenderable())
                  {
                      snap.renderabilitySummary = facts.blockersAsText();
                  }
              }
              snap.designGraphSummary = m_graph.summarize();
              snap.availableSkillsSummary = m_skills.summarizeForPrompt();
              snap.todoSummary = m_todos.summarize();
              snap.knowledgeSummary = m_knowledge.summarizeForPrompt(userPrompt, 5);
              snap.scopeNodeId = scopeNodeId;
              if (!snap.scopeNodeId.empty())
              {
                  snap.subtreeSummary = m_graph.describeSubtree(snap.scopeNodeId);
                  snap.inheritedContract = m_graph.describeInheritedContract(snap.scopeNodeId);
              }
              for (auto const & req : m_graph.requirements())
              {
                  snap.requirementsSummary += "- " + req.id + " [" + req.category
                                              + (req.mandatory ? ", mandatory" : ", optional") + "] \""
                                              + req.description + "\"\n";
              }
              return snap;
          },
          m_trace.get(),
          nullptr,
          nullptr,
          allowSteering ? &m_steering : nullptr));
    }

    AgentRunResult HeadlessAgentHost::runHierarchicalTask(
      AgentBenchTask const & task,
      std::unique_ptr<IAiProvider> decompositionProvider,
      ProviderFactory componentProviderFactory,
      AgentLimits const & limits)
    {
        AgentRunResult result;
        result.effectiveTopology = "hierarchical";

        if (!m_toolCtx)
        {
            result.effectiveTopology = "not_executed";
            result.error = "Design tools are not initialized";
            return result;
        }

        if (!componentProviderFactory)
        {
            componentProviderFactory = [this]() { return makeDefaultProvider(); };
        }

        m_graph.setPhase(design::DesignPhase::DecomposeFunctions);
        tools::ToolRegistry decompositionRegistry;
        design::registerDesignTools(
          decompositionRegistry, *m_toolCtx, design::DesignToolSurface::Decomposition);
        tools::ToolExecutor decompositionExecutor(
          decompositionRegistry,
          [this](tools::ToolDefinition const & def, nlohmann::json const & args)
          { return m_policy.evaluateTool(def, args); });

        ContextBuilder decompositionContext = m_contextBuilder;
        decompositionContext.setGeometryToolSurface(false);
        decompositionContext.setRole(AgentRole::Decomposition);

        AgentLimits decompositionLimits = limits;
        decompositionLimits.maxModelTurns =
          limits.maxModelTurns > 0 ? std::max(1, limits.maxModelTurns / 4) : 12;
        decompositionLimits.maxToolCalls =
          limits.maxToolCalls > 0 ? std::max<std::size_t>(1, limits.maxToolCalls / 4) : 48;
        decompositionLimits.maxWallTime =
          limits.maxWallTime.count() > 0
            ? std::max(std::chrono::milliseconds{1}, limits.maxWallTime / 4)
            : std::chrono::minutes{5};

        Conversation decompositionConversation;
        decompositionConversation.appendUserText(task.prompt);
        m_snapshotTurns = 0;
        AgentRunResult decompositionResult =
          runAgentLoop(decompositionConversation,
                       *decompositionProvider,
                       decompositionRegistry,
                       decompositionExecutor,
                       decompositionContext,
                       decompositionLimits,
                       task.prompt,
                       {},
                       nullptr,
                       true);

        result = decompositionResult;
        result.effectiveTopology = "hierarchical";
        if (!decompositionResult.completed || !decompositionResult.error.empty())
        {
            if (result.error.empty())
            {
                result.error = "Hierarchical decomposition did not complete";
            }
            return result;
        }

        std::vector<agent::ComponentTask> const componentTasks = leafComponentTasks(m_graph);
        if (componentTasks.empty())
        {
            result.completed = false;
            result.error = "Hierarchical decomposition produced no leaf component nodes";
            return result;
        }

        agent::OrchestratorConfig orchestratorConfig;
        orchestratorConfig.componentLimits = limits;
        orchestratorConfig.componentLimits.maxModelTurns =
          limits.maxModelTurns > 0 ? limits.maxModelTurns : 16;
        orchestratorConfig.componentLimits.maxToolCalls =
          limits.maxToolCalls > 0 ? limits.maxToolCalls : 80;
        orchestratorConfig.componentLimits.maxWallTime =
          limits.maxWallTime.count() > 0 ? limits.maxWallTime : std::chrono::minutes{10};
        orchestratorConfig.componentLimits.maxViewportReviews =
          static_cast<std::size_t>(std::max(0, m_config.maxViewportReviews));
        orchestratorConfig.maxTotalModelTurns =
          limits.maxModelTurns > 0
            && decompositionResult.modelTurns < static_cast<std::size_t>(limits.maxModelTurns)
            ? static_cast<std::size_t>(limits.maxModelTurns) - decompositionResult.modelTurns
            : 0;
        orchestratorConfig.maxTotalToolCalls =
          limits.maxToolCalls > 0
            ? limits.maxToolCalls - std::min(limits.maxToolCalls, decompositionResult.toolCalls)
            : 0;
        orchestratorConfig.maxTotalWallTime =
          limits.maxWallTime.count() > 0
            ? limits.maxWallTime - decompositionLimits.maxWallTime
            : std::chrono::minutes{25};
        orchestratorConfig.composeIntoTargetDocument = true;

        if (orchestratorConfig.maxTotalModelTurns == 0 && limits.maxModelTurns > 0)
        {
            result.completed = false;
            result.error = "Global model-turn budget exhausted during decomposition";
            return result;
        }
        if (orchestratorConfig.maxTotalToolCalls == 0 && limits.maxToolCalls > 0)
        {
            result.completed = false;
            result.error = "Global tool-call budget exhausted during decomposition";
            return result;
        }
        if (orchestratorConfig.maxTotalWallTime.count() <= 0)
        {
            result.completed = false;
            result.error = "Global wall-time budget exhausted during decomposition";
            return result;
        }
        if (limits.maxToolCalls > 0)
        {
            orchestratorConfig.componentLimits.maxToolCalls =
              std::min(orchestratorConfig.componentLimits.maxToolCalls,
                       orchestratorConfig.maxTotalToolCalls);
        }

        agent::DesignOrchestrator orchestrator(
          m_graph, m_todos, m_document.get(), m_runtime.get());
        orchestrator.setProviderFactory(std::move(componentProviderFactory));
        orchestrator.setEventQueue(&m_events);
        agent::OrchestratorResult const orchestratorResult =
          orchestrator.run(componentTasks, orchestratorConfig, m_cancellation, m_trace.get());

        result.completed = orchestratorResult.completed;
        result.cancelled = m_cancellation.isCancelled();
        result.modelTurns += orchestratorResult.totalModelTurns;
        result.toolCalls += orchestratorResult.totalToolCalls;
        result.usage.accumulate(orchestratorResult.totalUsage);
        result.truncatedTurns += orchestratorResult.truncatedTurns;
        result.emptyTurns += orchestratorResult.emptyTurns;
        result.subAgentRuns = orchestratorResult.subAgentRuns;
        result.redesigns = orchestratorResult.redesigns;
        result.perRoleTurns["decomposition"] = decompositionResult.modelTurns;
        result.perRoleUsage["decomposition"] = decompositionResult.usage;
        for (auto const & [role, turns] : orchestratorResult.perRoleTurns)
        {
            result.perRoleTurns[role] += turns;
        }
        for (auto const & [role, usage] : orchestratorResult.perRoleUsage)
        {
            result.perRoleUsage[role].accumulate(usage);
        }
        if (!orchestratorResult.error.empty())
        {
            result.error = orchestratorResult.error;
        }
        return result;
    }

    std::vector<agent::ScriptedDecision> HeadlessAgentHost::decisions() const
    {
        return m_decisions;
    }

    std::size_t HeadlessAgentHost::userQuestionsAsked() const
    {
        return m_toolCtx ? m_toolCtx->userQuestionsAsked : 0;
    }

    std::vector<AgentEvent> HeadlessAgentHost::drainEvents()
    {
        return m_events.drain();
    }

    compute::RenderCamera HeadlessAgentHost::frameCamera(std::string const & view,
                                                         std::uint32_t width,
                                                         std::uint32_t height,
                                                         BoundingBox const & bounds)
    {
        ui::OrbitalCamera camera;
        auto const [pitch, yaw] = viewPitchYaw(view);
        camera.setLookAt({(bounds.min.x + bounds.max.x) * 0.5f,
                          (bounds.min.y + bounds.max.y) * 0.5f,
                          (bounds.min.z + bounds.max.z) * 0.5f});
        camera.setAngle(pitch, yaw);
        camera.snapToTarget();
        // Fit to the rendered dimensions using the neutral backend's projection scale.
        camera.adjustDistanceToTarget(bounds,
                                      static_cast<float>(width),
                                      static_cast<float>(height),
                                      ui::OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        // Keep some empty space around judge-view silhouettes.
        camera.zoom(kJudgeViewMargin);
        camera.snapToTarget();

        auto const eye = camera.getEyePosition();
        auto const matrix = camera.computeModelViewPerspectiveMatrix();
        return compute::RenderCamera{
          .eyePosition = {eye.x, eye.y, eye.z},
          .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
          .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
          .upDirection = {matrix.s4, matrix.s5, matrix.s6}};
    }

    design::ViewportCaptureResult HeadlessAgentHost::renderView(
      std::string const & view,
      std::uint32_t width,
      std::uint32_t height,
      compute::ProjectionMode const projection) const
    {
        design::ViewportCaptureResult result;
        if (!m_document)
        {
            result.error = "Viewport capture requires an active document";
            return result;
        }

        try
        {
            auto const viewportBounds = compute::resolveViewportBounds(*m_document);
            auto const & b = viewportBounds.bounds;
            BoundingBox const bounds{float4{b.min[0], b.min[1], b.min[2], 0.0f},
                                     float4{b.max[0], b.max[1], b.max[2], 0.0f}};
            auto cam = frameCamera(view, width, height, bounds);
            cam.projection = projection;
            compute::RenderSettingsSnapshot renderSettings{};
            if (projection == compute::ProjectionMode::Orthographic)
            {
                auto const frame =
                  compute::fitOrthographicFrame(cam, viewportBounds.bounds, width, height);
                cam = frame.camera;
                renderSettings = frame.settings;
                result.framing = {{"projection", "orthographic"},
                                  {"width", width},
                                  {"height", height},
                                  {"mmPerPixel", frame.mmPerPixel},
                                  {"orthographicWidthMm", frame.widthMm},
                                  {"orthographicHeightMm", frame.heightMm},
                                  {"boundsSource", viewportBounds.source}};
            }
            else
            {
                result.framing = {{"projection", "perspective"},
                                  {"width", width},
                                  {"height", height},
                                  {"scale", "depth-dependent"},
                                  {"boundsSource", viewportBounds.source}};
            }
            if (!viewportBounds.warning.empty())
            {
                result.framing["warning"] = viewportBounds.warning;
            }
            renderSettings.flags = compute::RENDER_FLAG_DISABLE_AO |
                                   compute::RENDER_FLAG_DISABLE_SHADOWS |
                                   compute::RENDER_FLAG_ENABLE_TRANSLUCENCY;
            auto const image = m_document->createThumbnailPng(width, height, cam, renderSettings);
            if (image.data.empty())
            {
                result.error = "Viewport renderer returned an empty PNG image";
                return result;
            }
            result.png.resize(image.data.size());
            std::transform(image.data.begin(), image.data.end(), result.png.begin(), [](unsigned char b) {
                return static_cast<std::byte>(b);
            });
        }
        catch (std::exception const & exception)
        {
            result.error = std::string("Viewport capture failed: ") + exception.what();
        }
        return result;
    }

    std::vector<std::string> HeadlessAgentHost::modelErrors() const
    {
        std::vector<std::string> errors;
        if (!m_document)
        {
            return errors;
        }
        for (auto const & issue : m_document->getIssueList().getAll())
        {
            errors.push_back(issue.model + ": " + issue.message);
        }
        auto const logger = m_document->getSharedLogger();
        if (!logger)
        {
            return errors;
        }
        for (auto it = logger->cbegin(); it != logger->cend(); ++it)
        {
            if (it->getSeverity() == events::Severity::Error)
            {
                errors.push_back(it->getMessage());
            }
        }
        return errors;
    }

    bool HeadlessAgentHost::exportStl(std::filesystem::path const & path, std::string & error) const
    {
        if (!m_document)
        {
            error = "No document";
            return false;
        }
        try
        {
            m_document->exportAsStl(path, io::StlExportOptions{});
            return std::filesystem::exists(path);
        }
        catch (std::exception const & e)
        {
            error = e.what();
            // A failed export is almost always a symptom (dangling function call, unflattenable
            // graph), so report what the document itself complained about.
            auto const issues = modelErrors();
            for (std::size_t i = issues.size() > 3u ? issues.size() - 3u : 0u; i < issues.size(); ++i)
            {
                error += " | " + issues[i];
            }
            return false;
        }
    }

    bool HeadlessAgentHost::saveDocument(std::filesystem::path const & path, std::string & error) const
    {
        if (!m_document)
        {
            error = "No document";
            return false;
        }
        try
        {
            m_document->saveAs(path, false);
            return std::filesystem::exists(path);
        }
        catch (std::exception const & e)
        {
            error = e.what();
            return false;
        }
    }

    std::size_t HeadlessAgentHost::toolCount() const
    {
        return m_registry.size();
    }
} // namespace gladius::agent::bench
