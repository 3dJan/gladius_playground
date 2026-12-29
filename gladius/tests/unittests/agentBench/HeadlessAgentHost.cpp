#include "HeadlessAgentHost.h"

#include "EnvConfig.h"
#include "../EnvironmentVariableOverrides.h"
#include "Document.h"
#include "EventLogger.h"
#include "FileSystemUtils.h"
#include "agent/DesignOrchestrator.h"
#include "agent/DesignSession.h"
#include "agent/providers/AnthropicProvider.h"
#include "agent/providers/OpenAiProvider.h"
#include "compute/BoundingBoxContracts.h"
#include "compute/RenderContracts.h"
#include "compute/ViewportFraming.h"
#include "design/Renderability.h"
#include "io/ImageNormalizer.h"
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
        /// @brief Non-owning provider adapter so the session phases share one scripted provider
        class SharedProvider final : public IAiProvider
        {
          public:
            explicit SharedProvider(IAiProvider & inner)
                : m_inner(inner)
            {
            }

            [[nodiscard]] std::string name() const override
            {
                return m_inner.name();
            }

            [[nodiscard]] coro::task<CompletionResponse>
            complete(CompletionRequest const & request,
                     TextDeltaCallback onDelta,
                     io::CancellationToken const & cancellation) override
            {
                co_return co_await m_inner.complete(request, onDelta, cancellation);
            }

          private:
            IAiProvider & m_inner;
        };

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
            if (name == "integrator")
            {
                return {design::DesignToolSurface::Integrator, AgentRole::Integrator, true};
            }
            return {};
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
        gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", m_directory.string());
    }

    UserLibrarySandbox::~UserLibrarySandbox()
    {
        if (m_hadPrevious)
        {
            gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", m_previous);
        }
        else
        {
            gladius::tests::unsetEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR");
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
        config.componentThinkingTokens = std::max(
          0, envInt("GLADIUS_AGENT_BENCH_COMPONENT_THINKING_TOKENS", config.componentThinkingTokens));
        config.componentReasoningEffort =
          envOr("GLADIUS_AGENT_BENCH_COMPONENT_REASONING_EFFORT", config.componentReasoningEffort);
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
        config.leafContextTokens = static_cast<std::size_t>(
          std::max(0, envInt("GLADIUS_AGENT_BENCH_LEAF_CONTEXT_TOKENS", 0)));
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
        config.designPlan = envOr("GLADIUS_AGENT_BENCH_DESIGN_PLAN", std::string{"full"});
        // The concept phase is part of the productive design-plan arm unless turned off.
        config.runConcept =
          envOr("GLADIUS_AGENT_BENCH_CONCEPT", config.designPlan == "off" ? "0" : "1") != "0";
        config.promptDump = envOr("GLADIUS_AGENT_BENCH_PROMPT_DUMP", std::string{"1"}) != "0";
        config.taskFilter = envIdList("GLADIUS_AGENT_BENCH_TASKS");
        config.conversationReuse =
          envOr("GLADIUS_AGENT_BENCH_CONVERSATION_REUSE", config.conversationReuse);
        return config;
    }

    bool BenchRunConfig::selectsTask(std::string const & taskId) const
    {
        if (taskFilter.empty())
        {
            return true;
        }
        return std::find(taskFilter.begin(), taskFilter.end(), taskId) != taskFilter.end();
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
        {
            // Mirror the app's context policy. Without it the benchmark sends every screenshot
            // ever captured and a request body larger than the product would ever send, so its
            // prompt metrics describe a configuration nobody runs.
            ContextPolicy policy = m_contextBuilder.contextPolicy();
            policy.maxImagesInHistory = 2;
            policy.imagePruneChunk = 2;
            policy.maxPayloadBytes = io::ImageSizeBudget::kMaxAggregateImageBytes
                                     + io::ImageSizeBudget::kMaxAggregateImageBytes / 2;
            m_contextBuilder.setContextPolicy(policy);
        }

        m_toolCtx = std::make_unique<design::DesignToolContext>(design::DesignToolContext{
          m_graph,
          m_catalogue,
          m_transactions,
          m_checkpoints,
          m_document.get(),
          /*manufacturingRules=*/nullptr,
          /*manufacturingRulesUserFile=*/{},
          [this](int w,
                 int h,
                 std::string const & preset,
                 compute::ProjectionMode projection) -> coro::task<design::ViewportCaptureResult> {
              co_return captureViewport(w, h, preset, projection);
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
        m_toolCtx->libraryIndex = &m_libraryIndex;
        m_toolCtx->supportsVision = false;
        design::registerDesignTools(m_registry, *m_toolCtx, m_toolSurface);
        m_contextBuilder.setAvailableSkills(m_registry, m_skills);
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
        CacheBreakpointPlacement parseCacheBreakpoints(std::string const & raw,
                                                       std::string const & api)
        {
            // Same resolution as the UI panel, so a benchmark request has the shape the productive
            // agent sends.
            return cacheBreakpointPlacementForMode(raw, apiTypeFromString(api));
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
        providerCfg.cacheBreakpoints = parseCacheBreakpoints(m_config.cacheBreakpoints, m_config.api);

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
        m_trace->setPromptDumpEnabled(m_config.promptDump);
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
                                {"promptDump", m_config.promptDump},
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
        bool const routeFastPath =
          m_config.scopeNodeId.empty()
          && (m_config.topology == "fastpath"
              || (m_config.topology == "auto" && isSimpleDesignRequest(task.prompt)));

        if (m_config.topology == "single" || routeFastPath)
        {
            result = runAgentLoop(m_conversation,
                                  *provider,
                                  m_registry,
                                  m_executor,
                                  m_contextBuilder,
                                  limits,
                                  m_config.scopeNodeId,
                                  [this]() { return m_graph.phase() == design::DesignPhase::Complete; },
                                  true);
        }
        else if (m_config.topology == "hierarchical" || m_config.topology == "auto"
                 || m_config.topology == "continuous")
        {
            if (!m_config.scopeNodeId.empty())
            {
                result.effectiveTopology = "not_executed";
                result.error = "A scoped benchmark run cannot use hierarchical or continuous topology";
            }
            else
            {
                result = runHierarchicalTask(task,
                                             std::move(provider),
                                             std::move(componentProviderFactory),
                                             limits,
                                             m_config.topology == "continuous");
            }
        }
        else
        {
            result.effectiveTopology = "not_executed";
            result.error =
              "Unsupported benchmark topology '" + m_config.topology
              + "'; expected 'auto', 'fastpath', 'single', 'continuous' or 'hierarchical'";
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
                                 {"redesigns", result.redesigns},
                                 {"integrationSteps", result.integrationSteps},
                                 {"integrationRetries", result.integrationRetries},
                                 {"integrationGateFailures", result.integrationGateFailures}});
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
          agent::AgentRunOptions{
            .isDesignComplete = std::move(completionPredicate),
            .snapshotProvider =
              [this, scopeNodeId, allowSteering]() {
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
              snap.goalSummary = m_graph.goal();
              if (m_document != nullptr)
              {
                  auto const facts = design::collectRenderabilityFacts(m_document.get());
                  if (!facts.isRenderable())
                  {
                      snap.renderabilitySummary = facts.blockersAsText();
                  }
                  if (auto const failure = m_document->getBoundsFailure(); failure.has_value())
                  {
                      snap.renderWarningSummary = failure->toText();
                  }
              }
              snap.designGraphSummary = m_graph.summarize();
              snap.todoSummary = m_todos.summarize();
              snap.scopeNodeId = scopeNodeId;
              if (!snap.scopeNodeId.empty())
              {
                  snap.subtreeSummary = m_graph.describeSubtree(snap.scopeNodeId);
                  snap.inheritedContract = m_graph.describeInheritedContract(snap.scopeNodeId);
              }
              for (auto const & req : m_graph.requirements())
              {
                  snap.requirementsSummary += "- " + req.id + " [" + req.category
                                              + (req.mandatory ? ", mandatory" : ", optional")
                                              + (req.derivedByAi ? ", AI-derived" : ", user-stated")
                                              + "] \"" + req.description + "\"\n";
              }
              return snap;
            },
            .traceRecorder = m_trace.get(),
            .steering = allowSteering ? &m_steering : nullptr}));
    }

    AgentRunResult HeadlessAgentHost::runHierarchicalTask(
      AgentBenchTask const & task,
      std::unique_ptr<IAiProvider> roleProvider,
      ProviderFactory componentProviderFactory,
      AgentLimits const & limits,
      bool continuousDevelop)
    {
        AgentRunResult result;
        result.effectiveTopology = continuousDevelop ? "continuous" : "hierarchical";

        if (!m_toolCtx)
        {
            result.effectiveTopology = "not_executed";
            result.error = "Design tools are not initialized";
            return result;
        }

        if (!roleProvider)
        {
            roleProvider = makeDefaultProvider();
        }
        if (!componentProviderFactory)
        {
            if (m_config.componentThinkingTokens > 0 || !m_config.componentReasoningEffort.empty())
            {
                componentProviderFactory = [this]() -> std::unique_ptr<IAiProvider> {
                    ProviderConfig cfg;
                    cfg.endpoint = m_config.endpoint;
                    cfg.apiKey = m_config.apiKey;
                    cfg.model = m_config.model;
                    cfg.stream = m_config.stream;
                    cfg.timeoutSeconds = m_config.providerTimeoutSeconds;
                    cfg.maxTokens = m_config.providerMaxTokens;
                    cfg.thinkingBudgetTokens = m_config.componentThinkingTokens > 0
                                                 ? m_config.componentThinkingTokens
                                                 : m_config.providerThinkingTokens;
                    cfg.reasoningEffort = reasoningEffortFromString(
                      !m_config.componentReasoningEffort.empty() ? m_config.componentReasoningEffort
                                                                 : m_config.providerReasoningEffort);
                    cfg.cacheBreakpoints =
                      parseCacheBreakpoints(m_config.cacheBreakpoints, m_config.api);
                    if (m_config.api == "openai")
                    {
                        return std::make_unique<OpenAiProvider>(cfg);
                    }
                    return std::make_unique<AnthropicProvider>(cfg);
                };
            }
            else
            {
                componentProviderFactory = [this]() { return makeDefaultProvider(); };
            }
        }

        // Same path as the application: requirements, decomposition, then the component
        // orchestrator. Benchmark numbers only describe the productive pipeline if the phases,
        // gates and tool surfaces are the ones the UI runs.
        agent::DesignSession session(*m_toolCtx, m_graph, m_todos, m_document.get(), m_runtime.get());
        auto * const roleProviderPtr = roleProvider.get();
        session.setProviderFactory(
          [roleProviderPtr]() -> std::unique_ptr<agent::IAiProvider>
          { return std::make_unique<SharedProvider>(*roleProviderPtr); });
        session.setComponentProviderFactory(std::move(componentProviderFactory));
        session.setEventQueue(&m_events);
        session.setContextPolicy(m_contextBuilder.contextPolicy());

        agent::DesignSessionConfig config;
        config.autonomy = AutonomyLevel::WorkAutonomously;
        config.continuousDevelop = continuousDevelop;
        if (m_config.designPlan == "off")
        {
            config.designPlanMode = agent::DesignPlanMode::Off;
        }
        else if (m_config.designPlan == "card")
        {
            config.designPlanMode = agent::DesignPlanMode::Recall;
        }
        else
        {
            config.designPlanMode = agent::DesignPlanMode::Full;
        }
        config.requirementsLimits = limits;
        config.decompositionLimits = limits;
        config.developLimits = limits;
        if (limits.maxModelTurns > 0)
        {
            config.requirementsLimits.maxModelTurns = std::max(6, limits.maxModelTurns / 4);
            config.decompositionLimits.maxModelTurns = std::max(8, limits.maxModelTurns / 3);
        }
        config.orchestrator.componentLimits = limits;
        config.orchestrator.componentLimits.maxViewportReviews =
          static_cast<std::size_t>(std::max(0, m_config.maxViewportReviews));
        config.orchestrator.componentMaxContextTokens = m_config.leafContextTokens;
        config.orchestrator.conversationReuse = agent::conversationReuseFromString(m_config.conversationReuse);
        config.runConcept = m_config.runConcept;
        config.orchestrator.maxTotalModelTurns =
          limits.maxModelTurns > 0 ? static_cast<std::size_t>(limits.maxModelTurns) : 0;
        config.orchestrator.maxTotalToolCalls = limits.maxToolCalls;
        config.orchestrator.maxTotalWallTime = limits.maxWallTime;

        auto const sessionResult = session.run(task.prompt, config, m_cancellation, m_trace.get());

        result.completed = sessionResult.completed;
        result.cancelled = m_cancellation.isCancelled();
        result.error = sessionResult.error;
        result.modelTurns = sessionResult.requirementsTurns + sessionResult.decompositionTurns
                            + sessionResult.conceptTurns + sessionResult.librarianTurns
                            + sessionResult.developTurns
                            + sessionResult.orchestration.totalModelTurns;
        result.toolCalls = sessionResult.requirementsToolCalls
                           + sessionResult.decompositionToolCalls
                           + sessionResult.conceptToolCalls
                           + sessionResult.librarianToolCalls
                           + sessionResult.developToolCalls
                           + sessionResult.orchestration.totalToolCalls;
        result.usage = sessionResult.orchestration.totalUsage;
        result.usage.accumulate(sessionResult.requirementsUsage);
        result.usage.accumulate(sessionResult.decompositionUsage);
        result.usage.accumulate(sessionResult.conceptUsage);
        result.usage.accumulate(sessionResult.librarianUsage);
        result.usage.accumulate(sessionResult.developUsage);
        result.emptyTurns = sessionResult.orchestration.emptyTurns;
        result.truncatedTurns = sessionResult.orchestration.truncatedTurns;
        result.stallEscalations = sessionResult.developStallEscalations;
        result.stallBlocked = sessionResult.developStallBlocked;
        result.subAgentRuns = sessionResult.orchestration.subAgentRuns;
        result.redesigns = sessionResult.orchestration.redesigns;
        result.integrationSteps = sessionResult.orchestration.integrationSteps;
        result.integrationRetries = sessionResult.orchestration.integrationRetries;
        result.integrationGateFailures = sessionResult.orchestration.integrationGateFailures;
        if (sessionResult.requirementsTurns > 0)
        {
            result.perRoleTurns["requirements"] = sessionResult.requirementsTurns;
            result.perRoleUsage["requirements"].accumulate(sessionResult.requirementsUsage);
        }
        if (sessionResult.decompositionTurns > 0)
        {
            result.perRoleTurns["decomposition"] = sessionResult.decompositionTurns;
            result.perRoleUsage["decomposition"].accumulate(sessionResult.decompositionUsage);
        }
        if (sessionResult.conceptTurns > 0)
        {
            result.perRoleTurns["concept"] = sessionResult.conceptTurns;
            result.perRoleUsage["concept"].accumulate(sessionResult.conceptUsage);
        }
        if (sessionResult.librarianTurns > 0)
        {
            result.perRoleTurns["librarian"] = sessionResult.librarianTurns;
            result.perRoleUsage["librarian"].accumulate(sessionResult.librarianUsage);
        }
        for (auto const & [role, turns] : sessionResult.orchestration.perRoleTurns)
        {
            result.perRoleTurns[role] += turns;
        }
        for (auto const & [role, usage] : sessionResult.orchestration.perRoleUsage)
        {
            result.perRoleUsage[role].accumulate(usage);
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
                                  {"orthographicHeightMm", frame.heightMm}};
            }
            else
            {
                result.framing = {{"projection", "perspective"},
                                  {"width", width},
                                  {"height", height},
                                  {"scale", "depth-dependent"}};
            }
            result.framing.update(viewportBounds.toJson());
            renderSettings.flags = compute::RENDER_FLAG_DISABLE_AO |
                                   compute::RENDER_FLAG_DISABLE_SHADOWS |
                                   compute::RENDER_FLAG_ENABLE_TRANSLUCENCY;
            auto const image = m_document->createThumbnailPng(width, height, cam, renderSettings);
            if (auto const captureFailure = m_document->getCaptureBoundsFailure();
                captureFailure.has_value())
            {
                result.framing.update(captureFailure->toJson());
            }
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
