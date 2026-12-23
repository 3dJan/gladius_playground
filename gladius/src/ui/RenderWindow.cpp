#include "RenderWindow.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <coroutine>
#include <cstddef>
#include <fmt/core.h>
#include <iterator>
#include <thread>

#include "../CLMath.h"
#include "../ComputeContext.h"
#include "../ConfigManager.h"
#include "../ContourExtractor.h"
#include "../Document.h"
#include "../IconFontCppHeaders/IconsFontAwesome5.h"
#include "../ImageRGBA.h"
#include "../TimeMeasurement.h"
#include "../io/MeshExporter.h"
#include "ExportState.h"
#include "GLView.h"
#include "Profiling.h"
#include "ShortcutManager.h"
#include "Widgets.h"
#include "OverflowMenuBar.h"
#include "compute/ComputeCore.h"
#include "compute/ComputeBackendSettings.h"
#include "compute/ComputeRendererFactory.h"
#include "compute/OpenCLRenderRequestFactory.h"
#include "compute/RayMarchConfig.h"
#include "imgui.h"
#include "render/AdaptivePreviewQuality.h"
#include "render/DisplayFrameSelector.h"
#include "render/OpenGLFramePresenter.h"
#include "render/ProgressiveBufferPolicy.h"
#include "render/ProgressivePreviewSeed.h"
#include "render/RenderModeUpdatePolicy.h"
#include "render/PreviewBackendPolicy.h"
#include "render/PreviewResultAcceptancePolicy.h"
#include <nodes/Model.h>

namespace gladius::ui
{
    using namespace std;

    void RenderWindow::logNeutralRenderRequest(async_rendering::RenderTaskRequest const & task,
                                                compute::RenderRequest const & request)
    {
        (void) task;
        (void) request;
    }

    namespace
    {
        class UiFpsBenchmarkStageTimer
        {
          public:
            explicit UiFpsBenchmarkStageTimer(double * durationMs) noexcept
                : m_durationMs{durationMs}
            {
                if (m_durationMs != nullptr)
                {
                    m_start = Clock::now();
                }
            }

            ~UiFpsBenchmarkStageTimer()
            {
                if (m_durationMs != nullptr)
                {
                    *m_durationMs +=
                      std::chrono::duration<double, std::milli>(Clock::now() - m_start).count();
                }
            }

            UiFpsBenchmarkStageTimer(UiFpsBenchmarkStageTimer const &) = delete;
            UiFpsBenchmarkStageTimer & operator=(UiFpsBenchmarkStageTimer const &) = delete;

          private:
            using Clock = std::chrono::steady_clock;

            double * m_durationMs{};
            Clock::time_point m_start{};
        };

        class ClEventAwaiter
        {
          public:
            explicit ClEventAwaiter(cl::Event event)
                : m_event(std::move(event))
            {
            }

            bool await_ready() const
            {
                if (!m_event())
                {
                    return true;
                }

                try
                {
                    auto const status = m_event.getInfo<CL_EVENT_COMMAND_EXECUTION_STATUS>();
                    return status == CL_COMPLETE;
                }
                catch (...)
                {
                    return true;
                }
            }

            void await_suspend(std::coroutine_handle<> handle)
            {
                if (!m_event())
                {
                    handle.resume();
                    return;
                }

                auto * state = new CallbackState{handle};
                try
                {
                    m_event.setCallback(CL_COMPLETE, &ClEventAwaiter::onComplete, state);
                }
                catch (...)
                {
                    delete state;
                    throw;
                }
            }

            void await_resume() const noexcept
            {
            }

          private:
            struct CallbackState
            {
                std::coroutine_handle<> handle;
            };

            static void CL_CALLBACK onComplete(cl_event, cl_int, void * userData)
            {
                auto * state = static_cast<CallbackState *>(userData);
                auto handle = state->handle;
                delete state;
                handle.resume();
            }

            cl::Event m_event;
        };

        coro::task<void>
        waitForEvent(cl::Event event,
                     async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
        {
            if (!event() || (cancelCheck && cancelCheck()))
            {
                co_return;
            }

            co_await ClEventAwaiter(std::move(event));
        }

        [[nodiscard]] bool waitForEventBlocking(cl::Event const & event)
        {
            if (!event())
            {
                return false;
            }

            while (true)
            {
                try
                {
                    cl_int status = CL_QUEUED;
                    event.getInfo(CL_EVENT_COMMAND_EXECUTION_STATUS, &status);
                    if (status == CL_COMPLETE)
                    {
                        return true;
                    }
                    if (status < 0)
                    {
                        return false;
                    }
                }
                catch (...)
                {
                    return false;
                }

                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
        }

        constexpr size_t kInitialProgressiveStepSize = 8;
        constexpr float kAdaptivePreviewTargetFrameTimeMs = 25.0f;
        constexpr float kAdaptivePreviewMinQuality = 0.05f;
        constexpr float kAdaptivePreviewMinDimension = 2.0f;
        constexpr float kAdaptivePreviewMaxDimension = 16000.0f;
        constexpr float kAdaptivePreviewResizeThresholdPercent = 5.0f;

        [[nodiscard]] bool isRenderableBoundingBox(std::optional<BoundingBox> const & boundingBox)
        {
            if (!boundingBox.has_value())
            {
                return false;
            }

            auto const & box = *boundingBox;
            auto const isFinite = [](float const value) { return std::isfinite(value); };
            return isFinite(box.min.x) && isFinite(box.min.y) && isFinite(box.min.z) &&
                   isFinite(box.max.x) && isFinite(box.max.y) && isFinite(box.max.z) &&
                   box.max.x > box.min.x && box.max.y > box.min.y && box.max.z > box.min.z;
        }

        struct AsyncPreviewLaunch
        {
            cl::Event event{};
            bool producedDistanceInit{false};
        };

        [[nodiscard]] AsyncPreviewLaunch launchAsyncPreviewRender(
          ComputeCore & core,
          cl::CommandQueue const & commandQueue,
          ImageRGBA & lowResImage)
        {
            auto const backend = async_rendering::choosePreviewBackend(
              async_rendering::PreviewBackendInput{.rendererReady = core.isRendererReady(),
                                                   .lowResTargetAvailable = true,
                                                   .precomputedSdfValid = core.isSdfValid(),
                                                   .allowDynamicFullModelFallback = true});

            AsyncPreviewLaunch launch{};
            switch (backend)
            {
            case async_rendering::PreviewBackend::PrecomputedSdfWithDistanceInit:
            {
                auto * distanceBuffer = core.getResourceContext()->getDistanceInitBuffer();
                bool const distanceBufferMatchesActiveSize =
                  distanceBuffer != nullptr &&
                  distanceBuffer->getWidth() == lowResImage.getWidth() &&
                  distanceBuffer->getHeight() == lowResImage.getHeight();
                if (distanceBufferMatchesActiveSize)
                {
                    launch.event =
                      core.renderLowResPreviewWithDistanceOutputAsync(commandQueue, lowResImage);
                    launch.producedDistanceInit = launch.event();
                }
                else
                {
                    core.invalidateDistanceInitBuffer();
                    launch.event = core.renderLowResPreviewAsync(commandQueue, lowResImage);
                }
                return launch;
            }

            case async_rendering::PreviewBackend::DynamicFullModel:
            {
                auto settings = core.getResourceContext()->getRenderingSettings();
                settings.approximation = AM_FULL_MODEL;
                compute::selectPreviewRayMarchBudget(settings);
                settings.flags |= RF_DISABLE_SHADOWS | RF_DISABLE_AO;
                bool const advanced = core.renderSceneComputeOnlyWithSettings(
                  commandQueue,
                  0,
                  static_cast<size_t>(lowResImage.getHeight()),
                  lowResImage,
                  settings,
                  &launch.event);
                if (!advanced)
                {
                    launch.event = cl::Event{};
                }
                return launch;
            }

            case async_rendering::PreviewBackend::None:
            default:
                return launch;
            }
        }
    }

    void RenderWindow::initialize(ComputeCore * core,
                                  GLView * view,
                                  std::shared_ptr<ShortcutManager> shortcutManager,
                                  gladius::ConfigManager * configManager,
                                  compute::IBackendRuntime * runtime)
    {
        m_core = core;
        m_runtime = runtime;
        m_runtimeRenderBackendSession = runtime != nullptr ? runtime->getRenderBackendSession() : nullptr;
        m_view = view;
        m_shortcutManager = std::move(shortcutManager);
        m_configManager = configManager;
        auto const configuredBackend = m_configManager != nullptr
                                         ? compute::getConfiguredComputeBackend(*m_configManager)
                                         : compute::ComputeBackendKind::OpenCL;
        m_neutralBackendActive = configuredBackend == compute::ComputeBackendKind::WebGPU;

        if (m_core && m_core->isRendererReady())
        {
            auto & settings = m_core->getResourceContext()->getRenderingSettings();
            setRenderQuality(settings.quality);
        }

        if (m_configManager)
        {
            m_permanentCenteringEnabled =
              m_configManager->getValue<bool>("renderWindow", "permanentCenteringEnabled", false);
        }

        m_renderUpdateCoordinator.configureRealtime(loadRealtimeRaymarchConfig());
    }

    void RenderWindow::setBackendRuntime(compute::IBackendRuntime * runtime)
    {
        m_neutralParameterInteractionPolicy.reset();
        // A runtime replacement can disable the neutral render loop entirely. Drain before
        // releasing the old session so its physical submissions cannot remain unpolled forever.
        if (m_neutralRenderScheduler.hasInFlightSubmissions())
        {
            (void) m_neutralRenderScheduler.drain(false);
        }
        if (m_neutralBoundsSubmission)
        {
            m_neutralBoundsSubmission->requestCancellation();
            m_neutralBoundsSubmission->wait();
            m_neutralBoundsSubmission.reset();
        }
        if (m_neutralSdfPrebakeSubmission)
        {
            m_neutralSdfPrebakeSubmission->requestCancellation();
            m_neutralSdfPrebakeSubmission.reset();
            m_neutralSdfPrebakeTask.reset();
        }
        m_neutralModelBounds.reset();
        m_neutralBoundsErrorBound.reset();
        m_neutralBoundsFreshness = {};
        m_neutralBoundsFailed = false;
        m_neutralSliceHeightInitialized = false;
        m_runtime = runtime;
        m_runtimeRenderBackendSession = runtime != nullptr ? runtime->getRenderBackendSession() : nullptr;
        m_renderBackendSession.reset();
        m_neutralBackendActive = runtime != nullptr &&
                                 runtime->getBackendKind() == compute::ComputeBackendKind::WebGPU;
    }

    compute::RenderSettingsSnapshot & RenderWindow::getNeutralRenderSettings() noexcept
    {
        return m_neutralRenderSettings;
    }

    compute::RenderSettingsSnapshot const & RenderWindow::getNeutralRenderSettings() const noexcept
    {
        return m_neutralRenderSettings;
    }

    void RenderWindow::setDocument(Document * doc)
    {
        m_neutralParameterInteractionPolicy.reset();
        m_neutralRenderScheduler.requestCancellationForAll();
        if (m_neutralBoundsSubmission)
        {
            m_neutralBoundsSubmission->requestCancellation();
        }
        if (m_neutralSdfPrebakeSubmission)
        {
            m_neutralSdfPrebakeSubmission->requestCancellation();
            m_neutralSdfPrebakeSubmission.reset();
            m_neutralSdfPrebakeTask.reset();
        }
        m_neutralModelBounds.reset();
        m_neutralBoundsErrorBound.reset();
        m_neutralBoundsFreshness = {};
        m_neutralBoundsFailed = false;
        m_neutralSliceHeightInitialized = false;
        m_document = doc;
        m_renderBackendSession.reset();
        m_neutralViewportWidth = 0u;
        m_neutralViewportHeight = 0u;
        if (m_neutralFramePresenter)
        {
            m_neutralFramePresenter->release();
        }
        queueRenderDecision(m_renderUpdateCoordinator.notifyStructuralModelChanged());
    }

    compute::RenderBackendSession * RenderWindow::getActiveRenderBackendSession() noexcept
    {
        return m_runtimeRenderBackendSession != nullptr ? m_runtimeRenderBackendSession
                                                        : m_renderBackendSession.get();
    }

    bool RenderWindow::updateNeutralModelBounds(compute::RenderBackendSession & session)
    {
        auto const stamp = m_renderUpdateCoordinator.latestStamp();
        auto const freshness = compute::RenderFreshnessStamp{
          .sceneGeneration = stamp.sceneEpoch,
          .viewGeneration = stamp.viewEpoch,
          .parameterGeneration = stamp.parameterEpoch};

        if (!m_neutralBoundsFreshness.hasSameModelGeneration(freshness))
        {
            if (m_neutralBoundsSubmission)
            {
                m_neutralBoundsSubmission->requestCancellation();
            }
            m_neutralBoundsFreshness = freshness;
            m_neutralModelBounds.reset();
            m_neutralBoundsErrorBound.reset();
            m_neutralBoundsFailed = false;
        }

        auto * const boundsService = session.getBoundsService();
        if (boundsService == nullptr || !boundsService->isAvailable())
        {
            m_neutralBoundsFailed = true;
            return false;
        }

        if (m_neutralBoundsSubmission)
        {
            m_neutralBoundsSubmission->progress();
            if (m_neutralBoundsSubmission->getStatus() ==
                compute::BoundsSubmissionStatus::Pending)
            {
                return false;
            }

            auto result = m_neutralBoundsSubmission->takeResult();
            m_neutralBoundsSubmission.reset();
            if (result.has_value() && result->freshness.hasSameModelGeneration(freshness) &&
                result->isUsable())
            {
                m_neutralModelBounds = result->modelBounds;
                m_neutralBoundsErrorBound = result->errorBound;
                m_neutralBoundsFreshness = result->freshness;
                m_neutralBoundsFailed = false;
                if (m_renderUpdateCoordinator.interactionState() == async_rendering::RenderInteractionState::Static)
                {
                    // A frame rendered without authoritative clipping bounds must catch up.
                    queueRenderDecision(m_renderUpdateCoordinator.notifyRenderSettingsChanged());
                    m_neutralRenderScheduler.requestCancellationForStale();
                }
                return true;
            }

            if (result.has_value() && !result->freshness.hasSameModelGeneration(freshness))
            {
                return false;
            }

            m_neutralBoundsFailed = true;
            return false;
        }

        if (m_neutralModelBounds.has_value() &&
            m_neutralBoundsFreshness.hasSameModelGeneration(freshness))
        {
            return true;
        }

        if (auto const cached = boundsService->getCachedResult(freshness);
            cached.has_value() && cached->isUsable())
        {
            m_neutralModelBounds = cached->modelBounds;
            m_neutralBoundsErrorBound = cached->errorBound;
            m_neutralBoundsFreshness = cached->freshness;
            m_neutralBoundsFailed = false;
            return true;
        }

        if (m_neutralBoundsFailed)
        {
            return false;
        }

        if (m_renderUpdateCoordinator.interactionState() == async_rendering::RenderInteractionState::ParameterInteracting)
        {
            return false;
        }

        compute::BoundsRequest request;
        request.freshness = freshness;
        try
        {
            m_neutralBoundsSubmission = boundsService->submit(std::move(request));
        }
        catch (...)
        {
            m_neutralBoundsFailed = true;
            return false;
        }
        return false;
    }

    bool RenderWindow::tryRenderWithNeutralBackend(RenderWindowState & state)
    {
        UiFpsBenchmarkStageTimer neutralBackendTimer{
          m_uiFpsBenchmarkStageTimingEnabled ? &m_uiFpsBenchmarkStageTimings.neutralBackendMs
                             : nullptr};
        updateNeutralParameterInteraction();
        if (!m_neutralBackendActive || !m_document)
        {
            return false;
        }

        if (!getActiveRenderBackendSession() && m_configManager)
        {
            try
            {
                m_renderBackendSession = compute::ComputeRendererFactory::createRenderBackendSession(
                  *m_configManager, compute::ComputeBackendKind::WebGPU);
            }
            catch (std::exception const &)
            {
                m_renderBackendSession.reset();
            }
        }

        auto * const renderBackendSession = getActiveRenderBackendSession();
        if (!renderBackendSession)
        {
            return false;
        }

        auto const sceneGeneration = m_renderUpdateCoordinator.latestStamp().sceneEpoch;
        if (!renderBackendSession->hasMaterializedScene() ||
            renderBackendSession->getSceneGeneration() != sceneGeneration)
        {
                        UiFpsBenchmarkStageTimer sceneSynchronizationTimer{
                            m_uiFpsBenchmarkStageTimingEnabled
                                ? &m_uiFpsBenchmarkStageTimings.sceneSynchronizationMs
                                : nullptr};
            auto const assembly = m_document->getPreviewAssembly();
            if (assembly && assembly->assemblyModel())
            {
                auto const flattenedAssembly = m_document->getPreviewFlatAssembly();
                bool const hasFlattenedAssembly =
                  flattenedAssembly && flattenedAssembly->assemblyModel();
                auto snapshot = hasFlattenedAssembly
                                  ? compute::ComputeRendererFactory::materializeRuntimeFlatScene(
                                      *flattenedAssembly,
                                      sceneGeneration,
                                      &m_document->getResourceManager())
                                  : compute::ComputeRendererFactory::materializeRuntimeScene(
                                      *assembly,
                                      sceneGeneration,
                                      &m_document->getResourceManager());
                if (!snapshot.isValid() && hasFlattenedAssembly)
                {
                    snapshot = compute::ComputeRendererFactory::materializeRuntimeScene(
                      *assembly, sceneGeneration, &m_document->getResourceManager());
                }
                if (!snapshot.isValid())
                {
                    return false;
                }

                bool replaced = false;
                {
                    UiFpsBenchmarkStageTimer sceneReplacementTimer{
                      m_uiFpsBenchmarkStageTimingEnabled
                        ? &m_uiFpsBenchmarkStageTimings.backendSceneReplacementMs
                        : nullptr};
                    replaced = renderBackendSession->replaceScene(
                      std::move(snapshot), m_renderUpdateCoordinator.latestStamp().parameterEpoch);
                }
                if (!replaced)
                {
                    return false;
                }
            }
        }

        if (!renderBackendSession->hasMaterializedScene() || !renderBackendSession->isAvailable())
        {
            return false;
        }

            bool modelBoundsReady = false;
            {
                UiFpsBenchmarkStageTimer boundsUpdateTimer{
                  m_uiFpsBenchmarkStageTimingEnabled ? &m_uiFpsBenchmarkStageTimings.boundsUpdateMs
                                 : nullptr};
                modelBoundsReady = updateNeutralModelBounds(*renderBackendSession);
            }
        if (!modelBoundsReady && m_view != nullptr && m_neutralBoundsSubmission)
        {
            m_view->startAnimationMode();
        }

        if (!m_neutralFramePresenter)
        {
            m_neutralFramePresenter = std::make_unique<async_rendering::OpenGLFramePresenter>();
        }

        auto const width = static_cast<std::uint32_t>(std::max(
          1u,
          static_cast<unsigned>(std::clamp(m_renderWindowSize_px.x * state.renderQuality,
                                          1.0f,
                                          16000.0f))));
        auto const height = static_cast<std::uint32_t>(std::max(
          1u,
          static_cast<unsigned>(std::clamp(m_renderWindowSize_px.y * state.renderQuality,
                                          1.0f,
                                          16000.0f))));

        if (m_neutralViewportWidth != width || m_neutralViewportHeight != height)
        {
            m_neutralViewportWidth = width;
            m_neutralViewportHeight = height;
            queueRenderDecision(m_neutralRenderScheduler.workflow().configureViewport(width, height));
        }

        auto & workflow = m_neutralRenderScheduler.workflow();
        workflow.setInteractivePreviewDimensionLimits(4096u, 10u * 1024u * 1024u);
        if (m_neutralSdfPrebakeSubmission)
        {
            m_neutralSdfPrebakeSubmission->progress();
            auto const status = m_neutralSdfPrebakeSubmission->getStatus();
            if (status != compute::RenderSubmissionStatus::Pending)
            {
                auto const completedTask = m_neutralSdfPrebakeTask;
                m_neutralSdfPrebakeSubmission.reset();
                m_neutralSdfPrebakeTask.reset();
                if (completedTask.has_value())
                {
                    auto const mappedStatus =
                      status == compute::RenderSubmissionStatus::Succeeded
                        ? async_rendering::RenderTaskStatus::Completed
                        : (status == compute::RenderSubmissionStatus::Cancelled
                             ? async_rendering::RenderTaskStatus::Cancelled
                             : async_rendering::RenderTaskStatus::Failed);
                    queueRenderDecision(workflow.completeTask(
                      async_rendering::RenderTaskResult{.requestId = completedTask->requestId,
                                                        .type = completedTask->type,
                                                        .stamp = completedTask->stamp,
                                                        .status = mappedStatus},
                      true));
                }
            }
        }

        auto pollResult = [&]()
        {
            UiFpsBenchmarkStageTimer schedulerPollTimer{
              m_uiFpsBenchmarkStageTimingEnabled ? &m_uiFpsBenchmarkStageTimings.schedulerPollMs
                                                 : nullptr};
            return m_neutralRenderScheduler.poll(true);
        }();
        if (m_uiFpsBenchmarkStageTimingEnabled)
        {
            for (auto const & completion : pollResult.completions)
            {
                m_uiFpsBenchmarkStageTimings.completedTaskLatencyMs +=
                  static_cast<double>(completion.taskResult.durationNs) / 1'000'000.0;
            }
        }
        // One calibration sample per session: the tier policy needs a device throughput it can
        // compare against a threshold, and the backend already reported both terms for free.
        recordQualityTierSamples(pollResult.completions);
        for (auto & accepted : pollResult.acceptedFrames)
        {
            if (accepted.frame.isValid())
            {
                bool framePresented = false;
                {
                    UiFpsBenchmarkStageTimer framePresentationTimer{
                      m_uiFpsBenchmarkStageTimingEnabled
                        ? &m_uiFpsBenchmarkStageTimings.framePresentationMs
                        : nullptr};
                    framePresented = m_neutralFramePresenter->present(accepted.frame,
                                                                      accepted.candidate);
                }
                if (framePresented)
                {
                    bool const presented = workflow.presentCandidate(
                      accepted.candidate,
                      workflow.latestStamp(),
                      accepted.candidate.presentationMask);
                    if (!presented)
                    {
                        continue;
                    }

                    auto const completion = std::find_if(
                      pollResult.completions.begin(),
                      pollResult.completions.end(),
                      [&accepted](async_rendering::NeutralFrameSubmissionResult const & item)
                      { return item.taskResult.requestId == accepted.candidate.frameId; });
                    if (completion == pollResult.completions.end() ||
                        completion->taskResult.status != async_rendering::RenderTaskStatus::Completed ||
                        !completion->taskResult.producedDisplayFrame ||
                        completion->taskResult.durationNs == 0u)
                    {
                        continue;
                    }

                    float const observedFrameTimeMs =
                      static_cast<float>(completion->taskResult.durationNs) / 1'000'000.0f;
                    async_rendering::RealtimeRaymarchSample const sample{
                      .durationMs = observedFrameTimeMs,
                      .width = accepted.frame.width,
                      .height = accepted.frame.height,
                      .renderedLines = static_cast<std::size_t>(accepted.frame.endRow -
                                                                accepted.frame.firstRow),
                      .totalLines = static_cast<std::size_t>(accepted.frame.height),
                      .completedFrame = completion->taskResult.completedFrame,
                      .cancelled = false};

                    switch (completion->taskResult.type)
                    {
                    case async_rendering::RenderTaskType::ProgressiveHighQualityChunk:
                        workflow.recordStaticProgressiveSample(sample);
                        break;
                    case async_rendering::RenderTaskType::StaticFullFrameProbe:
                        workflow.recordStaticFullFrameSample(sample);
                        break;
                    case async_rendering::RenderTaskType::RealtimeFullFrame:
                        workflow.recordInteractiveRealtimeSample(sample);
                        break;
                    case async_rendering::RenderTaskType::LowResolutionPreview:
                        if (workflow.interactionState() !=
                            async_rendering::RenderInteractionState::Static)
                        {
                            constexpr float targetFrameTimeMs = 25.0f;
                            constexpr float minPreviewQuality = 0.02f;
                            constexpr float maxPreviewQuality = 0.5f;
                            constexpr float resizeThresholdPercent = 5.0f;
                            float const targetQuality =
                              async_rendering::adaptInteractivePreviewQuality(
                                workflow.interactivePreviewQualityTarget(),
                                targetFrameTimeMs,
                                observedFrameTimeMs,
                                minPreviewQuality,
                                maxPreviewQuality);
                            (void) workflow.updateInteractivePreviewQuality(targetQuality,
                                                                            minPreviewQuality,
                                                                            maxPreviewQuality,
                                                                            resizeThresholdPercent);
                        }
                        break;
                    default:
                        break;
                    }
                }
                else
                {
                    queueRenderDecision(workflow.notifyRenderSettingsChanged());
                    m_neutralRenderScheduler.requestCancellationForStale();
                }
            }
        }
                queueRenderDecision(async_rendering::RenderWorkflowDecision{
                    .commands = std::move(pollResult.commands)});

                bool const hasPendingStartTask = std::any_of(
                    m_pendingRenderCommands.begin(),
                    m_pendingRenderCommands.end(),
                    [](async_rendering::RenderCommand const & command)
                    { return command.type == async_rendering::RenderCommandType::StartTask; });
                if (!hasPendingStartTask)
        {
            queueRenderDecision(m_neutralRenderScheduler.workflow().tick());
        }

        auto pendingCommands = std::move(m_pendingRenderCommands);
        m_pendingRenderCommands.clear();
        auto retainPendingCommands = [&](std::size_t const firstCommand)
        {
            for (std::size_t index = firstCommand; index < pendingCommands.size(); ++index)
            {
                if (pendingCommands[index].type != async_rendering::RenderCommandType::StartTask)
                {
                    continue;
                }

                async_rendering::RenderWorkflowDecision pendingDecision{};
                pendingDecision.commands.push_back(std::move(pendingCommands[index]));
                queueRenderDecision(std::move(pendingDecision));
            }
        };

        for (std::size_t commandIndex = 0u; commandIndex < pendingCommands.size(); ++commandIndex)
        {
            auto const & command = pendingCommands[commandIndex];
            if (command.type != async_rendering::RenderCommandType::StartTask)
            {
                continue;
            }

            bool const isDisplayTask =
              command.task.type == async_rendering::RenderTaskType::RealtimeFullFrame ||
              command.task.type == async_rendering::RenderTaskType::StaticFullFrameProbe ||
              command.task.type == async_rendering::RenderTaskType::ProgressiveHighQualityChunk ||
              command.task.type == async_rendering::RenderTaskType::LowResolutionPreview;
            if (isDisplayTask)
            {
                // Keep one physical submission active. Uncancellable stale work remains tracked
                // until terminal completion, while the newest logical task waits in the queue.
                if (m_neutralRenderScheduler.hasInFlightSubmissions())
                {
                    retainPendingCommands(commandIndex);
                    return true;
                }

                bool submitted = false;
                async_rendering::NeutralRenderSubmissionTimings submissionTimings{};
                {
                    UiFpsBenchmarkStageTimer taskSubmissionTimer{
                      m_uiFpsBenchmarkStageTimingEnabled
                        ? &m_uiFpsBenchmarkStageTimings.taskSubmissionMs
                        : nullptr};
                    submitted = m_neutralRenderScheduler.submit(
                      command.task,
                      *renderBackendSession,
                      m_uiFpsBenchmarkStageTimingEnabled ? &submissionTimings : nullptr);
                }
                if (m_uiFpsBenchmarkStageTimingEnabled)
                {
                    m_uiFpsBenchmarkStageTimings.requestFactoryMs += submissionTimings.requestFactoryMs;
                    m_uiFpsBenchmarkStageTimings.backendSubmitMs += submissionTimings.backendSubmitMs;
                }
                if (submitted)
                {
                    retainPendingCommands(commandIndex + 1u);
                    return true;
                }

                queueRenderDecision(m_neutralRenderScheduler.workflow().completeTask(
                  async_rendering::RenderTaskResult{.requestId = command.task.requestId,
                                                    .type = command.task.type,
                                                    .stamp = command.task.stamp,
                                                    .status = async_rendering::RenderTaskStatus::Failed},
                  true));
            }
            else if (command.task.type == async_rendering::RenderTaskType::ParameterUpload)
            {
                auto const assembly = m_document->getAssembly();
                                bool const updated =
                                    assembly && renderBackendSession->updateParameterValues(
                                                                *assembly, command.task.stamp.parameterEpoch);
                queueRenderDecision(m_neutralRenderScheduler.workflow().completeTask(
                  async_rendering::RenderTaskResult{
                    .requestId = command.task.requestId,
                    .type = command.task.type,
                    .stamp = command.task.stamp,
                    .status = updated ? async_rendering::RenderTaskStatus::Completed
                                      : async_rendering::RenderTaskStatus::Failed},
                  true));
            }
            else if (command.task.type == async_rendering::RenderTaskType::BoundingBoxUpdate)
            {
                if (m_neutralBoundsSubmission && !m_neutralBoundsFailed &&
                    !getNeutralModelBounds().has_value())
                {
                    retainPendingCommands(commandIndex);
                    return true;
                }
                queueRenderDecision(m_neutralRenderScheduler.workflow().completeTask(
                  async_rendering::RenderTaskResult{.requestId = command.task.requestId,
                                                    .type = command.task.type,
                                                    .stamp = command.task.stamp,
                                                    .status = async_rendering::RenderTaskStatus::Completed},
                  true));
            }
            else if (command.task.type == async_rendering::RenderTaskType::SdfPrecomputation)
            {
                if (m_neutralSdfPrebakeSubmission)
                {
                    retainPendingCommands(commandIndex);
                    return true;
                }
                auto const bounds = getNeutralModelBounds();
                if (bounds.has_value() && bounds->isValid())
                {
                    std::uint32_t const gridSize =
                      workflow.interactivePreviewQualityTarget() < 0.25f ? 64u : 128u;
                    m_neutralSdfPrebakeSubmission = renderBackendSession->submitSdfPrecomputation(
                      *bounds, gridSize, command.task.stamp.parameterEpoch);
                }
                if (m_neutralSdfPrebakeSubmission)
                {
                    m_neutralSdfPrebakeTask = command.task;
                    retainPendingCommands(commandIndex + 1u);
                    return true;
                }
                queueRenderDecision(m_neutralRenderScheduler.workflow().completeTask(
                  async_rendering::RenderTaskResult{.requestId = command.task.requestId,
                                                    .type = command.task.type,
                                                    .stamp = command.task.stamp,
                                                    .status = async_rendering::RenderTaskStatus::Completed},
                  true));
            }
            else
            {
                queueRenderDecision(m_neutralRenderScheduler.workflow().completeTask(
                  async_rendering::RenderTaskResult{.requestId = command.task.requestId,
                                                    .type = command.task.type,
                                                    .stamp = command.task.stamp,
                                                    .status = async_rendering::RenderTaskStatus::Completed},
                  true));
            }
        }

        return m_neutralRenderScheduler.hasInFlightSubmissions() || !m_pendingRenderCommands.empty();
    }

    void RenderWindow::setExportState(ExportState const * exportState)
    {
        m_exportState = exportState;
    }

    std::optional<compute::RenderRequest>
    RenderWindow::createViewportExportRequest(std::uint32_t const width, std::uint32_t const height)
    {
        if (width == 0u || height == 0u)
        {
            return std::nullopt;
        }

        auto const stamp = m_renderUpdateCoordinator.workflow().latestStamp();
        compute::RenderViewport const viewport{
          .width = width, .height = height, .firstRow = 0u, .endRow = height};
        std::optional<compute::RenderRequest> request;

        if (m_neutralBackendActive)
        {
            auto * const session = getActiveRenderBackendSession();
            if (session == nullptr || !session->hasMaterializedScene())
            {
                return std::nullopt;
            }

            async_rendering::RenderTaskRequest task;
            task.type = async_rendering::RenderTaskType::RealtimeFullFrame;
            task.stamp = stamp;
            task.width = width;
            task.height = height;
            task.lineCount = height;
            request = m_neutralRenderScheduler.createRequest(task);
            if (!request.has_value())
            {
                return std::nullopt;
            }
            request->freshness.sceneGeneration = session->getSceneGeneration();
        }
#if defined(GLADIUS_ENABLE_OPENCL)
        else if (m_core != nullptr)
        {
            auto * const resources = m_core->getResourceContext();
            if (resources == nullptr)
            {
                return std::nullopt;
            }

            compute::RenderFreshnessStamp const freshness{
              .sceneGeneration = stamp.sceneEpoch,
              .viewGeneration = stamp.viewEpoch,
              .parameterGeneration = stamp.parameterEpoch};
            request = compute::OpenCLRenderRequestFactory::create(*resources, viewport, freshness);
            if (auto const boundingBox = m_core->getBoundingBox(); boundingBox.has_value())
            {
                compute::RenderBounds const modelBounds{
                  .min = {boundingBox->min.x, boundingBox->min.y, boundingBox->min.z},
                  .max = {boundingBox->max.x, boundingBox->max.y, boundingBox->max.z}};
                if (modelBounds.isValid())
                {
                    request->modelBounds = modelBounds;
                }
            }
        }
#endif

        if (!request.has_value())
        {
            return std::nullopt;
        }

        auto const eye = m_camera.getEyePosition();
        auto const & matrix = m_camera.computeModelViewPerspectiveMatrix();
        auto const aspectRatio = static_cast<float>(width) / static_cast<float>(height);
        auto const projectionScale =
          m_camera.getProjectionScale(m_neutralBackendActive
                                        ? OrbitalCamera::NEUTRAL_PROJECTION_SCALE
                                        : OrbitalCamera::OPENCL_PROJECTION_SCALE);
        request->camera = {.eyePosition = {eye.x, eye.y, eye.z},
                           .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                           .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                           .upDirection = {matrix.s4, matrix.s5, matrix.s6},
                           .projection = m_camera.getProjectionMode()};
        request->frustum = {.horizontalScale = projectionScale,
                            .verticalScale = projectionScale / aspectRatio};
        request->viewport = viewport;
        return request->isValid() ? request : std::nullopt;
    }

    void RenderWindow::initializeAsyncRendering()
    {
        ProfileFunction;
        m_asyncConfig = async_rendering::loadAsyncRenderFeatureConfig(m_configManager);

        if (m_asyncConfig.wantsCoroutineBackend())
        {
            if (!m_asyncController)
            {
                m_asyncController = std::make_shared<async_rendering::AsyncRenderController>();
            }
            m_asyncController->setJobExecutor(
              [this](async_rendering::RenderJob const & job,
                     async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
                -> coro::task<async_rendering::FrameResultMeta>
              {
                  if (job.type == async_rendering::RenderJobType::BoundingBoxUpdate)
                  {
                      co_return co_await executeAsyncBboxUpdate(job, cancelCheck);
                  }
                  else if (job.type == async_rendering::RenderJobType::SDFPrecomputation)
                  {
                      co_return co_await executeAsyncSdfPrecomputation(job, cancelCheck);
                  }
                  else if (job.type == async_rendering::RenderJobType::ParameterUpdate)
                  {
                      co_return co_await executeAsyncParameterUpdate(job, cancelCheck);
                  }
                  else if (job.type == async_rendering::RenderJobType::LowResPreview)
                  {
                      co_return co_await executeAsyncPreviewJob(job, cancelCheck);
                  }
                  else if (job.type == async_rendering::RenderJobType::StreamingPreview)
                  {
                      co_return co_await executeStreamingPreviewJob(job, cancelCheck);
                  }

                  co_return co_await executeAsyncRenderJob(job, cancelCheck);
              });
            m_asyncController->start();
            m_asyncEpochCounter.store(0, std::memory_order_release);
            m_asyncCurrentEpoch.store(0, std::memory_order_release);
            m_asyncViewEpoch.store(0, std::memory_order_release);
            m_asyncInFlightEpoch.store(0, std::memory_order_release);
            m_asyncInFlightViewEpoch.store(0, std::memory_order_release);
            m_asyncFrameCounter.store(0, std::memory_order_release);
            m_asyncJobInFlight.store(false, std::memory_order_release);
            m_asyncRealtimeJobInFlight.store(false, std::memory_order_release);
            m_asyncStaticFullFrameJobInFlight.store(false, std::memory_order_release);
            m_asyncSdfJobInFlight.store(false, std::memory_order_release);
            m_asyncSdfInFlightEpoch.store(0, std::memory_order_release);
            m_neutralRenderScheduler.resetWorkflow(loadRealtimeRaymarchConfig());
            m_pendingRenderCommands.clear();
            notifyAsyncEpochIncrement();
        }
        else
        {
            if (m_asyncController)
            {
                m_asyncController->stop();
                m_asyncController.reset();
            }
            m_asyncEpochCounter.store(0, std::memory_order_release);
            m_asyncCurrentEpoch.store(0, std::memory_order_release);
            m_asyncViewEpoch.store(0, std::memory_order_release);
            m_asyncInFlightEpoch.store(0, std::memory_order_release);
            m_asyncInFlightViewEpoch.store(0, std::memory_order_release);
            m_asyncFrameCounter.store(0, std::memory_order_release);
            m_asyncJobInFlight.store(false, std::memory_order_release);
            m_asyncRealtimeJobInFlight.store(false, std::memory_order_release);
            m_asyncStaticFullFrameJobInFlight.store(false, std::memory_order_release);
            m_asyncSdfJobInFlight.store(false, std::memory_order_release);
            m_asyncSdfInFlightEpoch.store(0, std::memory_order_release);
        }
    }

    void RenderWindow::notifyAsyncEpochIncrement()
    {
        ProfileFunction;
        if (!m_asyncConfig.wantsCoroutineBackend())
        {
            return;
        }

        auto const oldEpoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        auto const newEpoch = m_asyncEpochCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
        m_asyncCurrentEpoch.store(newEpoch, std::memory_order_release);
        m_asyncViewEpoch.fetch_add(1, std::memory_order_acq_rel);
        
        // Invalidate distance init buffer on epoch change - camera/scene changed (FR-005)
        if (m_core)
        {
            m_core->invalidateDistanceInitBuffer();
        }

        // Do not release Writing buffers or clear in-flight render flags here. Once an OpenCL
        // kernel has been submitted, the buffer remains GPU-owned until the worker observes the
        // completion event. Recycling it early can race a later render/parameter upload against
        // memory still used by the old kernel, which is illegal on several OpenCL stacks.
        if (m_asyncController)
        {
            m_asyncController->releaseStaleBuffers(oldEpoch);
            m_asyncController->setLatestEpoch(newEpoch);
        }
    }

    void RenderWindow::invalidateCameraView()
    {
        ProfileFunction;
        m_cameraInputInvalidatedThisFrame = true;
        m_dirty = true;
        // Camera interaction supersedes parameter streaming. Leaving the streaming flag
        // latched blocks realtime admission and makes Force mode hold a stale frame even
        // when no exact realtime job is actually in flight.
        m_streamingPreviewActive.store(false, std::memory_order_release);
        m_streamingFrameConsumed.store(true, std::memory_order_release);
        m_renderWindowState.isMoving = true;
        m_renderWindowState.currentLine = 0;
        m_renderWindowState.renderingStepSize = kInitialProgressiveStepSize;
        m_renderWindowState.isRendering = false;
        bool const forceLowResPreview =
            m_renderUpdateCoordinator.realtimeConfig().mode == async_rendering::RealtimeRaymarchMode::Off;
        m_forceLowResRenderOnNextFrame.store(forceLowResPreview, std::memory_order_release);
        if (forceLowResPreview)
        {
            m_lastLowResRenderTime = std::chrono::system_clock::now();
        }
        else
        {
            m_lowResFeedbackPending.store(false, std::memory_order_release);
        }
        m_suppressHQDisplay.store(false, std::memory_order_release);
        auto const newViewEpoch = m_asyncViewEpoch.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (m_asyncController)
        {
            m_asyncController->setLatestViewEpoch(newViewEpoch);
        }
        queueRenderDecision(m_renderUpdateCoordinator.notifyCameraChanged(m_neutralBackendActive));

        if (m_neutralBackendActive)
        {
            m_neutralRenderScheduler.requestCancellationForStale();
        }

        if (m_core)
        {
            m_core->invalidateDistanceInitBuffer();
        }

        if (m_asyncController && m_asyncProgressiveBuffer &&
            !m_asyncJobInFlight.load(std::memory_order_acquire))
        {
            [[maybe_unused]] bool const released =
              m_asyncController->tryTransitionBuffer(m_asyncProgressiveBuffer,
                                                     async_rendering::FrameState::Writing,
                                                     async_rendering::FrameState::Idle);
            m_asyncProgressiveBuffer = nullptr;
            m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
            m_asyncProgressiveEpoch.store(0, std::memory_order_release);
            m_asyncProgressiveViewEpoch.store(0, std::memory_order_release);
        }
    }

    async_rendering::RealtimeRaymarchConfig RenderWindow::loadRealtimeRaymarchConfig() const
    {
        async_rendering::RealtimeRaymarchConfig config{};
        if (!m_configManager)
        {
            return config;
        }

        // A phone GPU cannot keep up with the realtime marcher, so an unset mode stays off on a
        // compact surface; auto remains the desktop default.
        std::string const unsetDefault = m_compactSurface ? "off" : "auto";
        auto const mode = m_configManager->getValue<std::string>(
          "renderWindow", "realtimeRaymarchMode", unsetDefault);
        config.mode = async_rendering::realtimeRaymarchModeFromString(mode);
        config.targetFrameTimeMs =
          m_configManager->getValue<float>("renderWindow", "realtimeRaymarchTargetMs", 25.0f);
        return config;
    }

    void RenderWindow::setCompactSurface(bool compact)
    {
        if (compact == m_compactSurface)
        {
            return;
        }
        m_compactSurface = compact;
        m_renderUpdateCoordinator.configureRealtime(loadRealtimeRaymarchConfig());
    }

    void RenderWindow::saveRealtimeRaymarchMode(
      async_rendering::RealtimeRaymarchMode mode) const
    {
        if (!m_configManager)
        {
            return;
        }

        m_configManager->setValue("renderWindow",
                                  "realtimeRaymarchMode",
                                  std::string(async_rendering::realtimeRaymarchModeToString(mode)));
        m_configManager->save();
    }

    void RenderWindow::queueRenderDecision(async_rendering::RenderWorkflowDecision decision)
    {
        auto const isInteractiveDisplayTask = [](async_rendering::RenderTaskType const type)
        {
            return type == async_rendering::RenderTaskType::RealtimeFullFrame ||
                   type == async_rendering::RenderTaskType::LowResolutionPreview ||
                   type == async_rendering::RenderTaskType::StreamingPreview;
        };

        for (auto & command : decision.commands)
        {
            if (m_neutralBackendActive &&
                command.type == async_rendering::RenderCommandType::StartTask &&
                command.task.type == async_rendering::RenderTaskType::ParameterUpload)
            {
                auto const oldEnd = m_pendingRenderCommands.end();
                auto const newEnd = std::remove_if(
                  m_pendingRenderCommands.begin(),
                  oldEnd,
                  [](async_rendering::RenderCommand const & pending)
                  {
                      return pending.type == async_rendering::RenderCommandType::StartTask &&
                             pending.task.type == async_rendering::RenderTaskType::ParameterUpload;
                  });
                m_pendingRenderCommands.erase(newEnd, oldEnd);
            }
            if (m_neutralBackendActive &&
                command.type == async_rendering::RenderCommandType::StartTask &&
                isInteractiveDisplayTask(command.task.type))
            {
                auto const oldEnd = m_pendingRenderCommands.end();
                auto const newEnd = std::remove_if(
                  m_pendingRenderCommands.begin(),
                  oldEnd,
                  [&isInteractiveDisplayTask](async_rendering::RenderCommand const & pending)
                  {
                      return pending.type == async_rendering::RenderCommandType::StartTask &&
                             isInteractiveDisplayTask(pending.task.type);
                  });
                m_pendingRenderCommands.erase(newEnd, oldEnd);
            }
            m_pendingRenderCommands.push_back(std::move(command));
        }
    }

    bool RenderWindow::executeQueuedRenderCommands(RenderWindowState & state)
    {
        bool startedWork = false;
        size_t processedCommands = 0;
        while (!m_pendingRenderCommands.empty() && processedCommands < 64)
        {
            auto command = std::move(m_pendingRenderCommands.front());
            m_pendingRenderCommands.erase(m_pendingRenderCommands.begin());
            startedWork = executeRenderCommand(command, state) || startedWork;
            ++processedCommands;
        }
        return startedWork;
    }

    bool RenderWindow::executeRenderCommand(async_rendering::RenderCommand const & command,
                                            RenderWindowState & state)
    {
        if (command.type != async_rendering::RenderCommandType::StartTask)
        {
            return false;
        }

        return scheduleCoordinatorTask(command.task, state);
    }

    bool RenderWindow::scheduleCoordinatorTask(async_rendering::RenderTaskRequest const & task,
                                               RenderWindowState & state)
    {
        auto const failTask = [&]()
        { completeCoordinatorTask(task, async_rendering::RenderTaskStatus::Failed); };

        switch (task.type)
        {
        case async_rendering::RenderTaskType::ProgramCompilation:
            if (m_core && m_core->tryIsRenderProgramReady().value_or(false))
            {
                queueRenderDecision(m_renderUpdateCoordinator.notifyProgramCompilationCompleted());
            }
            return false;

        case async_rendering::RenderTaskType::ParameterUpload:
        {
            bool updated = false;
            if (m_core && m_document)
            {
                if (auto assembly = m_document->getAssembly(); assembly && m_core->isRendererReady())
                {
                    updated = m_core->tryToupdateParameter(*assembly);
                }
            }
            completeCoordinatorTask(task,
                                    updated ? async_rendering::RenderTaskStatus::Completed
                                            : async_rendering::RenderTaskStatus::Failed);
            return false;
        }

        case async_rendering::RenderTaskType::BoundingBoxUpdate:
        {
            bool const wasInFlight = m_asyncBboxJobInFlight.load(std::memory_order_acquire);
            scheduleAsyncBboxUpdate(&task);
            bool const started = !wasInFlight && m_asyncBboxJobInFlight.load(std::memory_order_acquire);
            if (!started)
            {
                failTask();
            }
            return started;
        }

        case async_rendering::RenderTaskType::SdfPrecomputation:
        {
            bool const started = scheduleAsyncSdfPrecomputation(&task);
            if (!started)
            {
                failTask();
            }
            return started;
        }

        case async_rendering::RenderTaskType::RealtimeFullFrame:
        {
            auto const executionPath = async_rendering::chooseRealtimeFrameExecutionPath(
              async_rendering::RealtimeInteractionActivityInput{
                .mode = m_renderUpdateCoordinator.realtimeConfig().mode,
                .interactionState = m_renderUpdateCoordinator.interactionState(),
                .autoRealtimeActive = m_renderUpdateCoordinator.isRealtimeActive(),
                .autoPreviewFallbackActive = m_renderUpdateCoordinator.isAutoPreviewFallbackActive(),
                .exactRealtimeJobInFlight = m_asyncRealtimeJobInFlight.load(std::memory_order_acquire),
                .previewRequired = m_renderUpdateCoordinator.isPreviewRequired(),
                .preservePreview = !m_renderUpdateCoordinator.isHighQualityFrameCurrent()});
            if (executionPath == async_rendering::RealtimeFrameExecutionPath::SynchronousUiThread)
            {
                bool const rendered = tryRenderRealtimeFrameSync(task);
                                queueRenderDecision(m_renderUpdateCoordinator.completeTask(
                                    async_rendering::RenderTaskResult{
                                        .requestId = task.requestId,
                                        .type = task.type,
                                        .stamp = task.stamp,
                                        .status = rendered ? async_rendering::RenderTaskStatus::Completed
                                                                             : async_rendering::RenderTaskStatus::Failed,
                                        .producedDisplayFrame = rendered,
                                        .completedFrame = rendered}));
                if (!rendered)
                {
                    m_renderUpdateCoordinator.recordRealtimeRejectedAttempt();
                }
                return false; // no async job started; task is already completed above
            }

            bool const started = scheduleFullFrameRenderJob(state, &task);
            if (!started)
            {
                m_renderUpdateCoordinator.recordRealtimeRejectedAttempt();
                failTask();
            }
            return started;
        }

        case async_rendering::RenderTaskType::StaticFullFrameProbe:
        {
            bool const started = scheduleFullFrameRenderJob(
              state, &task, async_rendering::RenderJobType::StaticFullFrameProbe);
            if (!started)
            {
                failTask();
            }
            return started;
        }

        case async_rendering::RenderTaskType::LowResolutionPreview:
            if (isRealtimeRaymarchInteractionActive())
            {
                completeCoordinatorTask(task, async_rendering::RenderTaskStatus::Cancelled);
                return false;
            }
            if (!m_core)
            {
                failTask();
                return false;
            }
        {
            bool const started = scheduleAsyncPreviewJob(&task);
            if (!started)
            {
                failTask();
            }
            return started;
        }

        case async_rendering::RenderTaskType::StreamingPreview:
            m_streamingPreviewActive.store(true, std::memory_order_release);
        {
            bool const started = scheduleStreamingPreviewJob(&task);
            if (!started)
            {
                failTask();
            }
            return started;
        }

        case async_rendering::RenderTaskType::ProgressiveHighQualityChunk:
            state.isRendering = true;
            if (!scheduleAsyncRenderJob(state, &task))
            {
                state.isRendering = false;
                failTask();
                return false;
            }
            return true;
        }

        return false;
    }

    bool RenderWindow::isRealtimeRaymarchInteractionActive() const noexcept
    {
        return async_rendering::isExactRealtimeInteractionActive(
          async_rendering::RealtimeInteractionActivityInput{
            .mode = m_renderUpdateCoordinator.realtimeConfig().mode,
            .interactionState = m_renderUpdateCoordinator.interactionState(),
            .autoRealtimeActive = m_renderUpdateCoordinator.isRealtimeActive(),
            .autoPreviewFallbackActive = m_renderUpdateCoordinator.isAutoPreviewFallbackActive(),
            .exactRealtimeJobInFlight = m_asyncRealtimeJobInFlight.load(std::memory_order_acquire),
            .previewRequired = m_renderUpdateCoordinator.isPreviewRequired()});
    }

    bool RenderWindow::isForceRealtimeMode() const noexcept
    {
        return m_renderUpdateCoordinator.realtimeConfig().mode ==
               async_rendering::RealtimeRaymarchMode::Force;
    }

    bool RenderWindow::scheduleAsyncSdfPrecomputation(
      async_rendering::RenderTaskRequest const * coordinatorTask)
    {
        if (!m_asyncController || !m_asyncController->isRunning() ||
            m_asyncSdfJobInFlight.load(std::memory_order_acquire))
        {
            return false;
        }

        async_rendering::RenderJob sdfJob{};
        sdfJob.type = async_rendering::RenderJobType::SDFPrecomputation;
        if (coordinatorTask != nullptr)
        {
            sdfJob.coordinatorRequestId = coordinatorTask->requestId;
            sdfJob.coordinatorStamp = coordinatorTask->stamp;
        }
        sdfJob.epoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        if (sdfJob.epoch == 0)
        {
            sdfJob.epoch = m_asyncEpochCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
            m_asyncCurrentEpoch.store(sdfJob.epoch, std::memory_order_release);
        }
        m_asyncController->setLatestEpoch(sdfJob.epoch);
        m_asyncSdfJobInFlight.store(true, std::memory_order_release);
        m_asyncSdfInFlightEpoch.store(sdfJob.epoch, std::memory_order_release);
        m_asyncController->enqueueJob(sdfJob);
        return true;
    }

    void RenderWindow::completeCoordinatorTask(async_rendering::RenderTaskRequest const & request,
                                               async_rendering::RenderTaskStatus status)
    {
        queueRenderDecision(m_renderUpdateCoordinator.completeTask(
          async_rendering::RenderTaskResult{.requestId = request.requestId,
                                            .type = request.type,
                                            .stamp = request.stamp,
                                            .status = status},
          status == async_rendering::RenderTaskStatus::Completed));
    }

    void RenderWindow::completeCoordinatorTask(async_rendering::FrameResultMeta const & result,
                                               bool producedDisplayFrame)
    {
        if (result.coordinatorRequestId == 0)
        {
            return;
        }

        auto taskType = async_rendering::RenderTaskType::ProgressiveHighQualityChunk;
        switch (result.jobType)
        {
        case async_rendering::RenderJobType::RealtimeHighQuality:
            taskType = async_rendering::RenderTaskType::RealtimeFullFrame;
            break;
        case async_rendering::RenderJobType::StaticFullFrameProbe:
            taskType = async_rendering::RenderTaskType::StaticFullFrameProbe;
            break;
        case async_rendering::RenderJobType::LowResPreview:
            taskType = async_rendering::RenderTaskType::LowResolutionPreview;
            break;
        case async_rendering::RenderJobType::StreamingPreview:
            taskType = async_rendering::RenderTaskType::StreamingPreview;
            break;
        case async_rendering::RenderJobType::BoundingBoxUpdate:
            taskType = async_rendering::RenderTaskType::BoundingBoxUpdate;
            break;
        case async_rendering::RenderJobType::ParameterUpdate:
            taskType = async_rendering::RenderTaskType::ParameterUpload;
            break;
        case async_rendering::RenderJobType::SDFPrecomputation:
            taskType = async_rendering::RenderTaskType::SdfPrecomputation;
            break;
        case async_rendering::RenderJobType::ProgramCompilation:
            taskType = async_rendering::RenderTaskType::ProgramCompilation;
            break;
        case async_rendering::RenderJobType::HighQuality:
        default:
            taskType = async_rendering::RenderTaskType::ProgressiveHighQualityChunk;
            break;
        }

        auto const status = result.cancelled ? async_rendering::RenderTaskStatus::Cancelled
                                             : async_rendering::RenderTaskStatus::Completed;
        queueRenderDecision(m_renderUpdateCoordinator.completeTask(
          async_rendering::RenderTaskResult{.requestId = result.coordinatorRequestId,
                                            .type = taskType,
                                            .stamp = result.coordinatorStamp,
                                            .status = status,
                                            .durationNs = result.computeDurationNs,
                                            .producedDisplayFrame = producedDisplayFrame,
                                            .completedFrame = result.completedFrame}));
    }

    void RenderWindow::completeCoordinatorPreviewTask(async_rendering::PreviewResultMeta const & result)
    {
        if (result.coordinatorRequestId == 0)
        {
            return;
        }

        auto const status = result.cancelled ? async_rendering::RenderTaskStatus::Cancelled
                                             : async_rendering::RenderTaskStatus::Completed;
        queueRenderDecision(m_renderUpdateCoordinator.completeTask(
          async_rendering::RenderTaskResult{.requestId = result.coordinatorRequestId,
                                            .type = async_rendering::RenderTaskType::LowResolutionPreview,
                                            .stamp = result.coordinatorStamp,
                                            .status = status,
                                            .durationNs = result.latencyNs,
                                            .producedDisplayFrame = !result.cancelled,
                                            .completedFrame = !result.cancelled}));
    }

    void RenderWindow::renderWindow()
    {
        m_uiFpsBenchmarkStageTimings = {};
        ProfileFunction;
        updateNeutralParameterInteraction();
        if (!m_isVisible)
        {
            return;
        }

        // Check if file loading is in progress. Once the interactive preview program is ready,
        // keep rendering instead of holding the preview area on the loading overlay while slower
        // post-load work continues in the background.
        bool const isFileLoading = m_document && m_document->isLoadingInProgress();
        auto const renderProgramReady = m_core ? m_core->tryIsRenderProgramReady()
                                               : std::optional<bool>{false};
        if (isFileLoading && (m_neutralBackendActive || !renderProgramReady.value_or(false)))
        {
            renderLoadingOverlay();
            return;
        }

        if (m_neutralBackendActive && !isNeutralDocumentReady())
        {
            renderLoadingOverlay();
            return;
        }

        bool const previewWindowBegunBeforeRender = m_neutralBackendActive;
        if (previewWindowBegunBeforeRender)
        {
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
            ImGui::Begin("Preview", &m_isVisible, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_MenuBar);
            m_isWindowHovered = ImGui::IsWindowHovered();
            m_isWindowFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
            m_contentAreaMin = ImGui::GetWindowContentRegionMin();
            m_contentAreaMax = ImGui::GetWindowContentRegionMax();

            auto const previousSize = m_renderWindowSize_px;
            m_renderWindowSize_px = {ImGui::GetWindowWidth(),
                                     ImGui::GetWindowContentRegionMax().y -
                                       ImGui::GetWindowContentRegionMin().y};
            m_renderWindowSize_px.x = std::max(m_renderWindowSize_px.x, 1.0f);
            m_renderWindowSize_px.y = std::max(m_renderWindowSize_px.y, 1.0f);

            float constexpr tolerance = 1.E-4f;
            bool const sizeChanged =
              fabs(previousSize.x - m_renderWindowSize_px.x) > tolerance ||
              fabs(previousSize.y - m_renderWindowSize_px.y) > tolerance;
            if (sizeChanged)
            {
                m_preserveContentDuringResize = true;
                m_deferredResizePending = true;
                m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
                m_lastLowResRenderTime = std::chrono::system_clock::now();
                m_dirty = true;
                if (m_permanentCenteringEnabled)
                {
                    m_viewportSizeChangedSinceLastCenter = true;
                }
            }
            else if (m_deferredResizePending)
            {
                m_deferredResizePending = false;
                m_preserveContentDuringResize = false;
            }

            m_cameraInputInvalidatedThisFrame = false;
        }

        // Execute rendering logic FIRST - this processes async results and promotes buffers.
        // Do NOT gate this on the compute token: processAsyncResults() and
        // processAsyncPreviewResults() must run every frame to consume completed async
        // jobs. Rendering functions that need the GPU acquire the token internally.
        render(m_renderWindowState);

        // THEN get the image to display - will see newly promoted front buffer
        std::shared_ptr<GLImageBuffer> displayImage;
        bool const useNeutralTexture = m_neutralBackendActive &&
                           m_neutralFramePresenter != nullptr &&
                                       m_neutralFramePresenter->getTextureId() != 0u &&
                                       m_neutralFramePresenter->getWidth() > 0u &&
                                       m_neutralFramePresenter->getHeight() > 0u;
        std::uint32_t textureId = 0u;

        if (useNeutralTexture)
        {
            textureId = m_neutralFramePresenter->getTextureId();
        }
        else if (!m_neutralBackendActive && m_asyncConfig.wantsCoroutineBackend() && m_asyncController)
        {
            // Use the front buffer from triple buffering system
            auto * frontBuf = m_asyncController->frontBuffer();
            auto const currentEpoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
            auto const currentViewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);

            // For HQ frames (front buffer from progressive rendering) we require an epoch match
            // to avoid showing stale HQ results from an old parameter set. Exact realtime
            // interaction may keep a current-epoch front buffer visible while the view epoch is
            // catching up, and all other cases fall back to m_resultImage to avoid blanking.
            bool const exactRealtimeInteraction = isRealtimeRaymarchInteractionActive();
            bool const exactRealtimeJobInFlight =
                            m_asyncRealtimeJobInFlight.load(std::memory_order_acquire);
            bool const fullFrameRenderJobInFlight =
                            exactRealtimeJobInFlight ||
                            m_asyncStaticFullFrameJobInFlight.load(std::memory_order_acquire);
            auto const resultImage = m_core->getResultImage();
                        auto const frontState = async_rendering::DisplayFrameBufferState{
                            .hasImage = frontBuf && frontBuf->image != nullptr,
                            .epoch = frontBuf ? frontBuf->epoch.load(std::memory_order_acquire) : 0u,
                            .viewEpoch = frontBuf ? frontBuf->viewEpoch.load(std::memory_order_acquire) : 0u};
                        auto const progressiveState = async_rendering::DisplayFrameBufferState{
                            .hasImage = m_asyncProgressiveBuffer &&
                                                    m_asyncProgressiveBuffer->image != nullptr,
                            .epoch = m_asyncProgressiveEpoch.load(std::memory_order_acquire),
                            .viewEpoch = m_asyncProgressiveViewEpoch.load(std::memory_order_acquire)};
            auto const displaySource = async_rendering::selectDisplayFrameSource(
                            async_rendering::DisplayFrameSelectionInput{
                                .frontBuffer = frontState,
                                .progressiveBuffer = progressiveState,
                                .progressiveBufferSeeded =
                                  m_asyncProgressiveBufferSeeded.load(std::memory_order_acquire),
                                .preferLowResolutionPreview =
                                  m_hasLowResPreview &&
                                  m_lastLowResPreviewEpoch.load(std::memory_order_acquire) == currentEpoch &&
                                  m_lastLowResPreviewViewEpoch.load(std::memory_order_acquire) == currentViewEpoch &&
                                  async_rendering::matches(m_lastLowResPreviewStamp,
                                                           m_renderUpdateCoordinator.latestStamp()) &&
                                  !m_renderUpdateCoordinator.isHighQualityFrameCurrent(),
                                .currentEpoch = currentEpoch,
                                .currentViewEpoch = currentViewEpoch,
                                .exactRealtimeInteraction = exactRealtimeInteraction,
                                .exactRealtimeJobInFlight = exactRealtimeJobInFlight,
                                .isRendering = m_renderWindowState.isRendering,
                                .isMoving = m_renderWindowState.isMoving,
                                .fullFrameRenderJobInFlight = fullFrameRenderJobInFlight,
                                .suppressHqDisplay =
                                  m_suppressHQDisplay.load(std::memory_order_acquire) ||
                                  m_asyncProgressiveSeedUnavailable.load(std::memory_order_acquire),
                                .resultImageAvailable = resultImage != nullptr,
                                .presentedFrame = m_renderUpdateCoordinator.presentedFrame()});

            if (displaySource == async_rendering::DisplayFrameSource::FrontBuffer && frontBuf)
            {
                displayImage = frontBuf->image;
            }
            else if (displaySource == async_rendering::DisplayFrameSource::ProgressiveBuffer)
            {
                displayImage = m_asyncProgressiveBuffer->image;
            }
            else if (displaySource == async_rendering::DisplayFrameSource::ResultImage)
            {
                displayImage = resultImage;
            }
        }
        else if (!m_neutralBackendActive)
        {
            // Synchronous rendering - use result image
            displayImage = m_core->getResultImage();
        }

        if (!displayImage && !useNeutralTexture)
        {
            // No image yet (early init / between resize and re-allocation).
            // Skip drawing this frame instead of dereferencing a null shared_ptr.
            if (previewWindowBegunBeforeRender)
            {
                ImGui::End();
                ImGui::PopStyleVar();
            }
            if (isFileLoading)
            {
                renderLoadingOverlay();
            }
            return;
        }

        if (!useNeutralTexture)
        {
            displayImage->bind();
            textureId = displayImage->GetTextureId();
        }
        auto & io = ImGui::GetIO();
                if (!previewWindowBegunBeforeRender)
        {
                        ImGuiWindowFlags const window_flags =
                            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_MenuBar;
                        ImGui::SetNextWindowBgAlpha(1.0f);
                        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
                        ImGui::Begin("Preview", &m_isVisible, window_flags);

                        // Cache window state for isHovered() and isFocused() methods
                        m_isWindowHovered = ImGui::IsWindowHovered();
                        if (m_isWindowHovered && !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
                        {
                                ImGui::SetWindowFocus();
                        }
                        m_isWindowFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        }

        // if has focus, but not any item has focus, handle key input and content area is hovered
        if (ImGui::IsWindowFocused() && !ImGui::IsAnyItemFocused() &&
            ImGui::IsMouseHoveringRect(m_contentAreaMin, m_contentAreaMax))
        {
            handleKeyInput();
        }

        if (ImGui::BeginMenuBar())
        {
            if (ImGui::BeginMenu("Views"))
            {
                if (ImGui::MenuItem("Front"))
                {
                    setFrontView();
                }
                if (ImGui::MenuItem("Back"))
                {
                    setBackView();
                }
                if (ImGui::MenuItem("Left"))
                {
                    setLeftView();
                }
                if (ImGui::MenuItem("Right"))
                {
                    setRightView();
                }
                if (ImGui::MenuItem("Top"))
                {
                    setTopView();
                }
                if (ImGui::MenuItem("Bottom"))
                {
                    setBottomView();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Isometric"))
                {
                    setIsometricView();
                }
                ImGui::EndMenu();
            }

            auto const projectionLabel =
              m_camera.getProjectionMode() == compute::ProjectionMode::Perspective
                ? "Projection: Perspective"
                : "Projection: Orthographic";
            if (ImGui::MenuItem(projectionLabel))
            {
                togglePerspective();
            }

            OverflowMenuBar overflow;
            overflow.begin("RenderWindowBar");

            overflow.item(ICON_FA_COMPRESS_ARROWS_ALT "\tCenter View",
                          [&]
                          {
                              if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                    ICON_FA_COMPRESS_ARROWS_ALT "\tCenter View")))
                              {
                                  // The render loop keeps the request pending until it has usable
                                  // bounds, so the menu never needs to probe them itself.
                                  centerView();
                              }
                          });

            overflow.item(ICON_FA_CROSSHAIRS "\tPermanent Centering",
                          [&]
                          {
                              if (ImGui::MenuItem(reinterpret_cast<const char *>(
                                                    ICON_FA_CROSSHAIRS "\tPermanent Centering"),
                                                  nullptr,
                                                  m_permanentCenteringEnabled))
                              {
                                  togglePermanentCentering();
                              }

                              if (ImGui::IsItemHovered())
                              {
                                  std::string shortcutText = "No shortcut assigned";
                                  if (m_shortcutManager)
                                  {
                                      auto shortcut = m_shortcutManager->getShortcut(
                                        "camera.togglePermanentCentering");
                                      if (!shortcut.isEmpty())
                                      {
                                          shortcutText = shortcut.toString();
                                      }
                                  }

                                  ImGui::SetTooltip(
                                    "Automatically center view when model changes, camera moves, "
                                    "or "
                                    "viewport resizes\nShortcut: %s",
                                    shortcutText.c_str());
                              }
                          });

            overflow.item(ICON_FA_ROBOT "\tHQ",
                          [&]
                          {
                              bool const wasHighQualityEnabled = m_enableHQRendering;
                              toggleButton(
                                {reinterpret_cast<const char *>(ICON_FA_ROBOT "\tHQ")},
                                &m_enableHQRendering);
                              if (wasHighQualityEnabled != m_enableHQRendering &&
                                  m_renderSettingsChangedCallback)
                              {
                                  m_renderSettingsChangedCallback();
                              }
                          });

                        overflow.item("Rendering Options",
                                                    [&]
                                                    {
                                                            bool const hasOpenCLCore = (m_core != nullptr);
                                                            int renderingFlags = 0;
                                                            float quality = m_renderWindowState.renderQuality;
                                                            if (hasOpenCLCore)
                                                            {
                                                                    renderingFlags =
                                                                        m_core->getResourceContext()->getRenderingSettings().flags;
                                                                    quality =
                                                                        m_core->getResourceContext()->getRenderingSettings().quality;
                                                            }
                                                            else if (m_neutralBackendActive)
                                                            {
                                                                    renderingFlags = static_cast<int>(m_neutralRenderSettings.flags);
                                                                    quality = m_neutralRenderSettings.quality;
                                                            }

                                                            bool flagsChanged = false;
                                                            bool settingsChanged = false;
                                                            if (ImGui::BeginMenu("Settings"))
                                                            {
                                                                    flagsChanged |= ImGui::CheckboxFlags(
                                                                        "Show Build Plate", &renderingFlags, RF_SHOW_BUILDPLATE);
                                                                    flagsChanged |= ImGui::CheckboxFlags(
                                                                        "Cut Off Object", &renderingFlags, RF_CUT_OFF_OBJECT);
                                                                    flagsChanged |= ImGui::CheckboxFlags(
                                                                        "Show Field", &renderingFlags, RF_SHOW_FIELD);
                                                                    flagsChanged |= ImGui::CheckboxFlags(
                                                                        "Show Stack", &renderingFlags, RF_SHOW_STACK);
                                                                    flagsChanged |= ImGui::CheckboxFlags(
                                                                        "Show Coordinate System",
                                                                        &renderingFlags,
                                                                        RF_SHOW_COORDINATE_SYSTEM);

                                                                    // Commit these flags before the translucency control edits
                                                                    // the same settings object below.
                                                                    if (flagsChanged)
                                                                    {
                                                                        if (hasOpenCLCore)
                                                                        {
                                                                            m_core->getResourceContext()->getRenderingSettings().flags =
                                                                              renderingFlags;
                                                                        }
                                                                        else if (m_neutralBackendActive)
                                                                        {
                                                                            m_neutralRenderSettings.flags =
                                                                              static_cast<std::uint32_t>(renderingFlags);
                                                                        }
                                                                    }

                                                                    // Separate from the snapshot flags: the gate is applied per
                                                                    // frame after the acceleration policy adds RF_USE_PRECOMPUTED_SDF.
                                                                    if (ImGui::Checkbox(
                                                                          "Precomputed SDF Acceleration",
                                                                          &m_precomputedSdfAccelerationEnabled))
                                                                    {
                                                                        savePrecomputedSdfAccelerationEnabled(
                                                                          m_precomputedSdfAccelerationEnabled);
                                                                        settingsChanged = true;
                                                                        invalidateViewDueToRenderSettingsChange();
                                                                    }
                                                                    if (ImGui::IsItemHovered())
                                                                    {
                                                                        ImGui::SetTooltip(
                                                                          "Let rendered frames sample the prebaked 3D SDF "
                                                                          "texture to skip empty-space rays. Disable to force "
                                                                          "the exact analytic march on every frame.");
                                                                    }

                                                                    ImGui::Separator();
                                  ImGui::SetNextItemWidth(150.f * m_uiScale);
                                  bool qualityChanged =
                                    ImGui::SliderFloat("Quality", &quality, 0.1f, 2.0f);

                                  if (ImGui::IsItemHovered())
                                  {
                                      ImGui::SetTooltip(
                                        "Rendering quality (0.1 = Fast, 2.0 = Highest Quality)");
                                  }
                                  if (qualityChanged)
                                  {
                                      if (hasOpenCLCore)
                                      {
                                          m_core->getResourceContext()->getRenderingSettings().quality =
                                            quality;
                                      }
                                      else if (m_neutralBackendActive)
                                      {
                                          m_neutralRenderSettings.quality = quality;
                                      }
                                      setRenderQuality(quality);
                                      settingsChanged = true;
                                      invalidateView();
                                  }
                                  m_renderWindowState.renderQuality = quality;

                                  if (renderAmbientOcclusionMenuSection())
                                  {
                                      settingsChanged = true;
                                      invalidateViewDueToRenderSettingsChange();
                                  }

                                  if (renderShadowMenuSection())
                                  {
                                      settingsChanged = true;
                                      invalidateViewDueToRenderSettingsChange();
                                  }

                                  if (renderFieldMenuSection())
                                  {
                                      settingsChanged = true;
                                      invalidateViewDueToRenderSettingsChange();
                                  }

                                  if (renderTranslucencyMenuSection())
                                  {
                                      settingsChanged = true;
                                      invalidateView();
                                  }

                                  ImGui::Separator();
                                  if (ImGui::BeginMenu("Realtime Raymarch"))
                                  {
                                      auto config = m_renderUpdateCoordinator.realtimeConfig();
                                      auto const setMode = [&](async_rendering::RealtimeRaymarchMode mode)
                                      {
                                          config.mode = mode;
                                          m_renderUpdateCoordinator.configureRealtime(config);
                                          saveRealtimeRaymarchMode(mode);
                                      };

                                      if (ImGui::MenuItem(
                                            "Auto", nullptr, config.mode == async_rendering::RealtimeRaymarchMode::Auto))
                                      {
                                          setMode(async_rendering::RealtimeRaymarchMode::Auto);
                                      }
                                      if (ImGui::MenuItem(
                                            "Off", nullptr, config.mode == async_rendering::RealtimeRaymarchMode::Off))
                                      {
                                          setMode(async_rendering::RealtimeRaymarchMode::Off);
                                      }
                                      if (ImGui::MenuItem(
                                            "Force", nullptr, config.mode == async_rendering::RealtimeRaymarchMode::Force))
                                      {
                                          setMode(async_rendering::RealtimeRaymarchMode::Force);
                                      }

                                      ImGui::Separator();
                                      ImGui::Text("Budget: %.1f ms", config.targetFrameTimeMs);
                                      if (ImGui::IsItemHovered())
                                      {
                                          ImGui::SetTooltip(
                                            "Auto attempts full-resolution async raymarching when "
                                            "recent timings fit this budget; otherwise Gladius "
                                            "falls back to low-res preview/progressive rendering.");
                                      }
                                      ImGui::EndMenu();
                                  }

                                  ImGui::EndMenu();
                              }

                              if (flagsChanged)
                              {
                                  settingsChanged = true;
                                  invalidateView();
                              }
                              if (settingsChanged && m_renderSettingsChangedCallback)
                              {
                                  m_renderSettingsChangedCallback();
                              }
                          });

            overflow.end();

            // Compilation status indicator
            if (m_core && m_core->isAnyCompilationInProgressNonBlocking())
            {
                ImGui::TextUnformatted("Compilation in progress");
            }

            ImGui::EndMenuBar();
        }

        m_contentAreaMin = ImGui::GetWindowContentRegionMin();
        m_contentAreaMax = ImGui::GetWindowContentRegionMax();

        if (!previewWindowBegunBeforeRender)
        {
            auto const prevRenderWindowSize = m_renderWindowSize_px;
            m_renderWindowSize_px = {
              {ImGui::GetWindowWidth(),
               ImGui::GetWindowContentRegionMax().y - ImGui::GetWindowContentRegionMin().y}};

            // Defensive check: ensure minimum viewport dimensions
            float constexpr minDimension = 1.0f;
            m_renderWindowSize_px.x = std::max(m_renderWindowSize_px.x, minDimension);
            m_renderWindowSize_px.y = std::max(m_renderWindowSize_px.y, minDimension);

            float constexpr tolerance = 1.E-4f;
            bool const sizeChanged =
              fabs(prevRenderWindowSize.x - m_renderWindowSize_px.x) > tolerance ||
              fabs(prevRenderWindowSize.y - m_renderWindowSize_px.y) > tolerance;
            if (sizeChanged)
            {
                // Preserve existing framebuffer content during resize to prevent flicker
                // Schedule low-res preview at new dimensions without clearing current display
                m_preserveContentDuringResize = true;
                m_deferredResizePending = true;
                m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
                m_lastLowResRenderTime = std::chrono::system_clock::now();
                m_dirty = true;

                // Mark viewport size as changed for permanent centering
                if (m_permanentCenteringEnabled)
                {
                    m_viewportSizeChangedSinceLastCenter = true;
                }
            }
            else if (m_deferredResizePending)
            {
                // Size has stabilized — allow render() to proceed next frame and
                // reallocate GPU buffers to the new dimensions.
                m_deferredResizePending = false;
                m_preserveContentDuringResize = false;
            }
        }

        ImGui::Image(static_cast<ImTextureID>(static_cast<uintptr_t>(textureId)),
                     ImVec2(m_renderWindowSize_px.x, m_renderWindowSize_px.y));

        auto const contentMin =
          ImVec2{ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x,
                 ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMin().y};

        auto const contentMax =
          ImVec2{ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x,
                 ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMax().y};

        auto const windowCenter =
          ImVec2(0.5f * (contentMin.x + contentMax.x), 0.5f * (contentMin.y + contentMax.y));

        if (!previewWindowBegunBeforeRender)
        {
            // Update camera and set isMoving based on whether camera is currently animating.
            // Note: Parameter changes use forceLowResRender and lowResFeedbackPending flags,
            // not isMoving. isMoving is specifically for camera movement.
            bool const cameraActuallyMoving = m_camera.update(io.DeltaTime * 1000.f);
            if (cameraActuallyMoving)
            {
                m_cameraIdleFrames = 0;
                m_renderWindowState.isMoving = true;
                // Reset idle timer when camera starts moving again
                m_lastCameraIdleTime = TimeStamp{};
            }
            else
            {
                m_cameraIdleFrames++;
                // Keep isMoving true for 10 frames after last movement to debounce fast refresh rates
                m_renderWindowState.isMoving = m_cameraIdleFrames < 10;
            }
            m_dirty = m_dirty || m_renderWindowState.isMoving;
        }

        // Floating cut-height slider overlay (inside the Preview window)
        slider(contentMin, contentMax);

        if (previewWindowBegunBeforeRender)
        {
            // Submit the overlay widgets before camera handling so the initial mouse-down can be
            // captured by the slider instead of also starting a camera drag.
            processNeutralCameraInput(contentMin, contentMax);
        }
        else
        {
            bool const contentHovered = ImGui::IsMouseHoveringRect(contentMin, contentMax);
            bool const cameraDragActive = m_cameraDragButton >= 0;
            bool const canProcessCameraInput =
              cameraDragActive || (ImGui::IsWindowHovered() && !ImGui::IsAnyItemActive());
            if (canProcessCameraInput)
            {
                io.MouseDragThreshold = 1.f;
                auto mousePos = io.MousePos;

                bool const unmodifiedWheelInput = contentHovered && io.MouseWheel != 0.0f &&
                                                  !io.KeyCtrl && !io.KeyAlt && !io.KeyShift;
                if (unmodifiedWheelInput)
                {
                    beginCameraInteraction();
                }

                if (m_cameraDragButton >= 0 &&
                    m_camera.mouseMotionHandler(mousePos.x, mousePos.y))
                {
                    invalidateCameraView();
                }

                if (m_cameraDragButton >= 0)
                {
                    if (!ImGui::IsMouseDown(m_cameraDragButton))
                    {
                        m_camera.mouseInputHandler(
                          m_cameraDragButton, -1, mousePos.x, mousePos.y);
                        m_cameraDragButton = -1;
                    }
                }
                else if (contentHovered)
                {
                    for (int const button : {ImGuiMouseButton_Left,
                                             ImGuiMouseButton_Right,
                                             ImGuiMouseButton_Middle})
                    {
                        if (ImGui::IsMouseClicked(button))
                        {
                            m_cameraDragButton = button;
                            m_camera.mouseInputHandler(button, 0, mousePos.x, mousePos.y);
                            beginCameraInteraction();
                            break;
                        }
                    }
                }
                else if (!ImGui::IsAnyMouseDown())
                {
                    m_camera.mouseInputHandler(
                      ImGuiMouseButton_Left, -1, mousePos.x, mousePos.y);
                }

                // Wheel zoom is handled via ShortcutManager (camera.zoomInWheel / camera.zoomOutWheel)
            }
        }

        ImGui::End();
        ImGui::PopStyleVar();
        if (!useNeutralTexture)
        {
            displayImage->unbind();
        }

        if (isFileLoading)
        {
            showProgressSpinner(windowCenter, "loading", ImVec4(0.2f, 0.6f, 1.0f, 0.8f));
        }
        // Show the progress indicator only when no renderable program is available.
        // In automatic mode the optimized OpenCL program may still compile in the
        // background while the command-stream preview program is already usable.
        // Progress indicator only when an OpenCL core exists and has no renderable program.
        // WebGPU/neutral rendering never uses the OpenCL program-ready state.
        else if (m_core && !m_core->tryIsRenderProgramReady().value_or(false))
        {
            m_view->startAnimationMode();
            ImGuiWindowFlags window_flags =
              ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
              ImGuiWindowFlags_NoNav;
#ifdef IMGUI_HAS_DOCK
            window_flags |= ImGuiWindowFlags_NoDocking;
#endif
            bool open = true;

            ImGui::SetNextWindowBgAlpha(0.0f);
            ImGui::SetNextWindowPos(windowCenter, ImGuiCond_Always, {0.5f, 0.5f});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

            if (ImGui::Begin("ProgressIndicator", &open, window_flags))
            {
                // Red color for compilation; file loading keeps a blue spinner above.
                ImVec4 const indicatorColor = ImVec4(1.0f, 0.0f, 0.0f, 0.8f);
                ui::loadingIndicatorCircle("compiling",
                                           30,
                                           indicatorColor,
                                           ImVec4(1.0f, 1.0f, 1.0f, 0.5f),
                                           12,
                                           10.0f);
                ImGui::End();
            }
            ImGui::PopStyleVar(); // WindowBorderSize
        }
    }

    void RenderWindow::updateCamera()
    {
        if (m_core)
        {
            if (m_core)
            {
                m_core->applyCamera(m_camera);
            }
        }
    }

    bool RenderWindow::isRenderingInProgress() const
    {
        return m_renderWindowState.isRendering;
    }

    bool RenderWindow::hasPresentedFrame() const noexcept
    {
        if (m_neutralBackendActive)
        {
            return m_neutralFramePresenter != nullptr &&
                   m_neutralFramePresenter->getTextureId() != 0u &&
                   m_neutralFramePresenter->getWidth() > 0u &&
                   m_neutralFramePresenter->getHeight() > 0u;
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core == nullptr)
        {
            return false;
        }
        auto const image = m_core->getResultImage();
        return image != nullptr && image->getWidth() > 0u && image->getHeight() > 0u;
#else
        return false;
#endif
    }

    std::array<std::uint32_t, 2> RenderWindow::previewViewportDimensions() const noexcept
    {
        if (m_neutralBackendActive)
        {
            return {m_neutralViewportWidth, m_neutralViewportHeight};
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core != nullptr)
        {
            auto const image = m_core->getResultImage();
            if (image != nullptr)
            {
                return {static_cast<std::uint32_t>(image->getWidth()),
                        static_cast<std::uint32_t>(image->getHeight())};
            }
        }
#endif
        return {0u, 0u};
    }

    bool RenderWindow::isSettledForUiBenchmark() const noexcept
    {
        if (m_neutralBackendActive)
        {
            return hasPresentedFrame() && !m_deferredResizePending &&
                   !m_renderWindowState.isMoving &&
                   m_renderUpdateCoordinator.interactionState() ==
                     async_rendering::RenderInteractionState::Static &&
                   m_renderUpdateCoordinator.isHighQualityFrameCurrent() &&
                   m_neutralFramePresenter->getWidth() == m_neutralViewportWidth &&
                   m_neutralFramePresenter->getHeight() == m_neutralViewportHeight &&
                   !m_neutralRenderScheduler.hasInFlightSubmissions() &&
                   m_pendingRenderCommands.empty() && m_neutralBoundsSubmission == nullptr &&
                   !m_neutralParameterInteractionPolicy.hasPendingSettlement();
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        return hasPresentedFrame() && m_core != nullptr && m_core->isRendererReady() &&
               !m_renderWindowState.isRendering && !m_renderWindowState.isMoving &&
               !m_asyncJobInFlight.load(std::memory_order_acquire) &&
               !m_asyncPreviewJobInFlight.load(std::memory_order_acquire) &&
               !m_streamingJobInFlight.load(std::memory_order_acquire) &&
               !m_asyncBboxJobInFlight.load(std::memory_order_acquire) &&
               !m_asyncSdfJobInFlight.load(std::memory_order_acquire);
#else
        return false;
#endif
    }

    RenderWindow::HqProgressiveRenderProgress RenderWindow::hqProgressiveRenderProgress() const
    {
        if (m_neutralBackendActive)
        {
            auto const neutralProgress = m_neutralRenderScheduler.progressiveProgress();
            if (!neutralProgress.active || neutralProgress.totalRows == 0u)
            {
                return {};
            }
            float const fraction = std::clamp(
              static_cast<float>(neutralProgress.nextRow) /
                static_cast<float>(neutralProgress.totalRows),
              0.0f,
              1.0f);
            return HqProgressiveRenderProgress{.active = true, .fraction = fraction};
        }

        HqProgressiveRenderProgress progress;

        // HQ progressive rendering only advances while the camera is still. While the
        // camera is moving we show low-res previews or realtime frames instead, so there
        // is no meaningful progressive progress to report.
        if (!m_renderWindowState.isRendering || m_renderWindowState.isMoving)
        {
            return progress;
        }

        size_t totalHeight = 0;
        if (m_core)
        {
            if (auto const image = m_core->getResultImage())
            {
                totalHeight = static_cast<size_t>(image->getHeight());
            }
        }

        if (totalHeight == 0)
        {
            return progress;
        }

        progress.active = true;
        progress.fraction = std::clamp(
          static_cast<float>(m_renderWindowState.currentLine) / static_cast<float>(totalHeight),
          0.0f,
          1.0f);
        return progress;
    }

    void RenderWindow::invalidateView()
    {
        ProfileFunction;
        m_dirty = true;
        m_renderWindowState.isMoving = true;
        m_renderWindowState.currentLine = 0;
        m_renderWindowState.renderingStepSize = kInitialProgressiveStepSize;
        m_renderWindowState.isRendering = false;
        m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
        m_lastLowResRenderTime = std::chrono::system_clock::now();
        m_suppressHQDisplay.store(false, std::memory_order_release);
        queueRenderDecision(m_renderUpdateCoordinator.notifyRenderSettingsChanged());

        // Skip epoch increment if preserving content during resize
        // This keeps the old frame visible while scheduling new preview
        if (!m_preserveContentDuringResize)
        {
            notifyAsyncEpochIncrement();
        }
    }

    void RenderWindow::invalidateViewDuetoModelUpdate()
    {
        // Stop streaming preview before any model/assembly mutation.
        // The streaming coroutine iterates the Assembly without a dedicated
        // lock — concurrent modification from the UI thread causes a segfault.
        stopStreamingPreview();

        if (m_neutralBackendActive)
        {
            m_renderBackendSession.reset();
        }

        // CRITICAL: Mark SDF as invalid immediately so renderer uses direct function evaluation
        // This prevents rendering with stale precomputed SDF data
        if (m_core)
        {
            m_core->setSdfValid(false);
        }

        // Force a low-res render on next frame for immediate visual feedback
        m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
        queueRenderDecision(m_renderUpdateCoordinator.notifyStructuralModelChanged());
        if (m_neutralBackendActive)
        {
            m_neutralRenderScheduler.requestCancellationForStale();
        }

        invalidateView();
        
        m_preComputedSdfDirty.store(true, std::memory_order_release);
        m_parameterDirty.store(true, std::memory_order_release);
        m_renderWindowState.renderingStepSize = kInitialProgressiveStepSize;
        m_lowResFeedbackPending.store(true, std::memory_order_release);

        // Mark model as modified for permanent centering
        m_modelModifiedSinceLastCenter = true;

        // Reset bounding box so it will be recomputed
        if (!m_core)
        {
            return;
        }

        m_core->resetBoundingBox();

        // DON'T schedule bbox update here - it blocks the UI thread!
        // The async SDF job scheduling in renderAsync() will handle it.
        // Just mark that we need a bbox update.
        if (m_core->isAutoUpdateBoundingBoxEnabled())
        {
            m_asyncBboxUpdatePending.store(true, std::memory_order_release);
        }
    }

    void RenderWindow::suppressHQDisplay()
    {
        m_suppressHQDisplay.store(true, std::memory_order_release);
    }

    void RenderWindow::invalidateViewDueToParameterChange()
    {
        // Streaming invalidation for parameter changes (e.g. slider drags).
        // Does NOT call invalidateView() — avoids epoch bumps that would:
        //   1. Prevent async preview results from being displayed
        //   2. Cause unnecessary churn in the render pipeline
        // The epoch is bumped later when the bbox debounce fires after drag stops,
        // starting the fresh SDF → HQ pipeline.
        if (m_core)
        {
            m_core->setSdfValid(false);
        }

        m_dirty = true;

        // In realtime mode, mirror invalidateCameraView(): skip the legacy low-res preview
        // path entirely. The coordinator already schedules a RealtimeFullFrame, and
        // m_forceLowResRenderOnNextFrame / m_lowResFeedbackPending would trigger the old
        // voxel-SDF preview path, producing a stale flash instead of instant feedback.
        bool const isRealtimeMode =
            m_renderUpdateCoordinator.realtimeConfig().mode !=
            async_rendering::RealtimeRaymarchMode::Off;
        m_forceLowResRenderOnNextFrame.store(!isRealtimeMode, std::memory_order_release);
        if (isRealtimeMode)
        {
            m_lowResFeedbackPending.store(false, std::memory_order_release);
        }
        else
        {
            m_lastLowResRenderTime = std::chrono::system_clock::now();
            m_lowResFeedbackPending.store(true, std::memory_order_release);
        }

        // Cancel any in-progress progressive render (stale parameters)
        m_renderWindowState.currentLine = 0;
        m_renderWindowState.renderingStepSize = kInitialProgressiveStepSize;
        m_renderWindowState.isRendering = false;

        m_preComputedSdfDirty.store(true, std::memory_order_release);
        m_parameterDirty.store(true, std::memory_order_release);
        m_modelModifiedSinceLastCenter = true;
        m_asyncViewEpoch.fetch_add(1, std::memory_order_acq_rel);
        if (m_neutralBackendActive)
        {
            queueRenderDecision(m_neutralRenderScheduler.workflow().notifyParameterChanged(true));
            m_neutralRenderScheduler.requestCancellationForStale();
            if (m_neutralSdfPrebakeSubmission)
            {
                m_neutralSdfPrebakeSubmission->requestCancellation();
                m_neutralSdfPrebakeSubmission.reset();
                m_neutralSdfPrebakeTask.reset();
            }
            m_neutralParameterInteractionPolicy.notifyParameterChanged(
              async_rendering::ParameterInteractionPolicy::Clock::now());
            if (m_view != nullptr)
            {
                m_view->startAnimationMode();
            }
        }
        else
        {
            queueRenderDecision(m_renderUpdateCoordinator.notifyParameterChanged(true));
        }

        // Mark bbox stale instead of resetting — preserves cached bbox for reuse with extra margin.
        // Coreless backends use their backend-neutral scene bounds and have no legacy bbox state.
        if (m_core)
        {
            m_core->markBoundingBoxStale();
        }
        m_lastParameterChangeTime = std::chrono::steady_clock::now();
    }

    void RenderWindow::renderScene(RenderWindowState & state)
    {

        ProfileFunction;
        LOG_LOCATION

        if (!m_core->tryIsRenderProgramReady().value_or(false))
        {
            return;
        }
        auto computeToken = m_core->requestComputeToken();
        if (!computeToken.has_value())
        {
            return;
        }

        if (!m_enableHQRendering)
        {
            m_core->setPreCompSdfSize(128u);
        }

        if (state.isMoving)
        {
            // TODO: [003-async-preview-rendering] Consider migrating this sync path to async
            // For now, keep synchronous preview for the legacy renderSync() path
            auto const previewStatus = m_core->renderLowResPreview();
            if (previewStatus == LowResPreviewRenderStatus::Rendered)
            {
                m_lowResFeedbackPending.store(false, std::memory_order_release);
                // Track that low-res preview is now up-to-date with the current epoch
                recordLowResPreview(m_renderUpdateCoordinator.latestStamp(),
                                    m_asyncCurrentEpoch.load(std::memory_order_acquire),
                                    m_asyncViewEpoch.load(std::memory_order_acquire),
                                    m_core->getParameterGeneration());
                m_lastLowResRenderTime = std::chrono::system_clock::now();
            }
            return;
        }

        if (!m_enableHQRendering)
        {
            // Clear dirty flag — with HQ disabled, low-res preview is the final output.
            // Without this, m_dirty stays true forever and the UI loop never settles.
            m_dirty = false;
            return;
        }

        m_core->setPreCompSdfSize(256u);

        auto const timeSinceLastLowResRender =
          std::chrono::system_clock::now() - m_lastLowResRenderTime;

        if (timeSinceLastLowResRender < std::chrono::seconds(1))
        {
            return;
        }

        if (!state.isMoving)
        {
            m_core->precomputeSdfForWholeBuildPlatform();
        }
        {
            auto const maxHeight = m_core->getResultImage()->getHeight();

            if (state.currentLine < maxHeight)
            {

                if (m_core->renderScene(state.currentLine,
                                        state.currentLine + state.renderingStepSize))
                {
                    state.currentLine += state.renderingStepSize;
                }
            }
            else
            {
                m_dirty = false;
            }
        }
    }

    void RenderWindow::hide()
    {
        m_isVisible = false;
    }

    void RenderWindow::show()
    {
        m_isVisible = true;
    }

    void RenderWindow::centerView()
    {
        m_centerViewRequested = true;
        invalidateCameraView();
    }

    void RenderWindow::setTopView()
    {
        // Top view: looking down the Z axis (pitch = +90°, yaw = 0°)
        m_camera.setAngle(CL_M_PI_F / 2.0f, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setFrontView()
    {
        // Front view: looking along the Y axis (pitch = 0°, yaw = -90°)
        m_camera.setAngle(0.0f, -CL_M_PI_F / 2.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setLeftView()
    {
        // Left view: looking along the X axis (pitch = 0°, yaw = 0°)
        m_camera.setAngle(0.0f, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setRightView()
    {
        // Right view: looking along the negative X axis (pitch = 0°, yaw = 180°)
        m_camera.setAngle(0.0f, CL_M_PI_F);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setBackView()
    {
        // Back view: looking along the negative Y axis (pitch = 0°, yaw = 90°)
        m_camera.setAngle(0.0f, CL_M_PI_F / 2.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setBottomView()
    {
        // Bottom view: looking up the Z axis (pitch = -90°, yaw = 0°)
        m_camera.setAngle(-CL_M_PI_F / 2.0f, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setIsometricView()
    {
        // Positive pitch places the camera above the model for the standard CAD isometric view.
        float const pitch = std::atan(1.0f / std::sqrt(2.0f));
        float const yaw = CL_M_PI_F / 4.0f;                     // 45 degrees
        m_camera.setAngle(pitch, yaw);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::togglePerspective()
    {
        m_camera.toggleProjectionMode();
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::frameAll()
    {
        centerView();  // Same as center view for now
        zoomExtents(); // Zoom to fit all objects in view
    }

    void RenderWindow::zoomExtents()
    {
        // Zoom to fit all objects in view
        auto const bbox = tryFetchBoundingBox(true);
        if (!bbox.has_value() || !isBoundingBoxUsableForCentering(*bbox))
        {
            return;
        }

        applyDistanceToCamera(*bbox, activeProjectionScale());
        invalidateCameraView();
    }

    void RenderWindow::zoomSelected()
    {
        // For now, same as zoom extents since we don't have selection
        zoomExtents();
    }

    void RenderWindow::panLeft()
    {
        // Get current look at position and move it left
        auto currentLookAt = m_camera.getLookAt();
        Position newLookAt{currentLookAt.x - m_panSensitivity, currentLookAt.y, currentLookAt.z};
        m_camera.setLookAt(newLookAt);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::panRight()
    {
        // Get current look at position and move it right
        auto currentLookAt = m_camera.getLookAt();
        Position newLookAt{currentLookAt.x + m_panSensitivity, currentLookAt.y, currentLookAt.z};
        m_camera.setLookAt(newLookAt);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::panUp()
    {
        // Get current look at position and move it up
        auto currentLookAt = m_camera.getLookAt();
        Position newLookAt{currentLookAt.x, currentLookAt.y, currentLookAt.z + m_panSensitivity};
        m_camera.setLookAt(newLookAt);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::panDown()
    {
        // Get current look at position and move it down
        auto currentLookAt = m_camera.getLookAt();
        Position newLookAt{currentLookAt.x, currentLookAt.y, currentLookAt.z - m_panSensitivity};
        m_camera.setLookAt(newLookAt);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::rotateLeft()
    {
        m_camera.rotate(0.0f, -m_rotateSensitivity);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::rotateRight()
    {
        m_camera.rotate(0.0f, m_rotateSensitivity);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::rotateUp()
    {
        m_camera.rotate(m_rotateSensitivity, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::rotateDown()
    {
        m_camera.rotate(-m_rotateSensitivity, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::previousView()
    {
        if (!m_viewHistory.empty() && m_currentViewIndex > 0)
        {
            m_currentViewIndex--;
            auto const & view = m_viewHistory[m_currentViewIndex];

            // Restore the view (this would require camera API support)
            // For now, we'll invalidate the view
            invalidateCameraView();
        }
    }

    void RenderWindow::nextView()
    {
        if (!m_viewHistory.empty() && m_currentViewIndex < m_viewHistory.size() - 1)
        {
            m_currentViewIndex++;
            auto const & view = m_viewHistory[m_currentViewIndex];

            // Restore the view (this would require camera API support)
            // For now, we'll invalidate the view
            invalidateCameraView();
        }
    }

    void RenderWindow::saveCurrentView()
    {
        // Save current camera state using available methods
        auto eyePos = m_camera.getEyePosition();
        auto lookAt = m_camera.getLookAt();

        m_savedView.position = Vector3{eyePos.x, eyePos.y, eyePos.z};
        m_savedView.target = Vector3{lookAt.x, lookAt.y, lookAt.z};
        m_savedView.up = Vector3{0.0f, 0.0f, 1.0f}; // Assuming Z-up
        m_savedView.distance = 100.0f;    // Default distance since we can't access private members
        m_savedView.isPerspective =
          m_camera.getProjectionMode() == compute::ProjectionMode::Perspective;
        m_hasSavedView = true;

        // Also add to history
        CameraView currentView = m_savedView;
        m_viewHistory.push_back(currentView);
        m_currentViewIndex = m_viewHistory.size() - 1;

        // Limit history size
        if (m_viewHistory.size() > 20)
        {
            m_viewHistory.erase(m_viewHistory.begin());
            if (m_currentViewIndex > 0)
            {
                m_currentViewIndex--;
            }
        }
    }

    void RenderWindow::restoreSavedView()
    {
        if (m_hasSavedView)
        {
            // Restore the saved view (this would require camera API support)
            // For now, we'll invalidate the view
            invalidateCameraView();
        }
    }

    void RenderWindow::toggleFlyMode()
    {
        m_flyModeEnabled = !m_flyModeEnabled;
        m_cameraMode = m_flyModeEnabled ? CameraMode::Fly : CameraMode::Orbit;
        invalidateCameraView();
    }

    void RenderWindow::setOrbitMode()
    {
        m_cameraMode = CameraMode::Orbit;
        m_flyModeEnabled = false;
    }

    void RenderWindow::setPanMode()
    {
        m_cameraMode = CameraMode::Pan;
        m_flyModeEnabled = false;
    }

    void RenderWindow::setZoomMode()
    {
        m_cameraMode = CameraMode::Zoom;
        m_flyModeEnabled = false;
    }

    void RenderWindow::resetOrientation()
    {
        m_cameraMode = CameraMode::Orbit;
        m_flyModeEnabled = false;

        // Reset to isometric view
        setIsometricView();
    }

    void RenderWindow::togglePermanentCentering()
    {
        setPermanentCentering(!m_permanentCenteringEnabled);
        frameAll(); // Recenter view when toggling
    }

    void RenderWindow::setPermanentCentering(bool enabled)
    {
        m_permanentCenteringEnabled = enabled;

        // Save to config
        if (m_configManager)
        {
            m_configManager->setValue("renderWindow", "permanentCenteringEnabled", enabled);
            m_configManager->save();
        }

        if (enabled)
        {
            initializePermanentCenteringTracking();
        }
        else
        {
            resetPermanentCenteringTracking();
        }
    }

    bool RenderWindow::isPermanentCenteringEnabled() const
    {
        return m_permanentCenteringEnabled;
    }

    void RenderWindow::render(RenderWindowState & state)
    {
        ZoneScopedN("render");
        updateNeutralParameterInteraction();
        m_uiScale = ImGui::GetIO().FontGlobalScale * 2.0f;

        if (m_deferredResizePending && !m_neutralBackendActive)
        {
            /// Let the current preview finish before resizing its shared OpenCL images.
            m_streamingPreviewActive.store(false, std::memory_order_release);
        }

        // Always consume async preview results, even during compilation.
        // The streaming loop may have published a frame just before compilation
        // started.  Consuming it here keeps the m_streamingFrameConsumed
        // handshake from stalling (which would make the coroutine spin on the
        // 200 ms timeout) and shows the latest pre-compilation preview.
        if (m_asyncController)
        {
            processAsyncPreviewResults();
        }

        if (m_neutralBackendActive)
        {
            if (updateCameraCentering())
            {
                // The neutral backend can submit a frame immediately after loading. Apply the
                // initial centering target before that first submission instead of rendering the
                // camera's old interpolated position for several hundred frames.
                m_camera.snapToTarget();
            }
            auto const cameraActuallyMoving = m_camera.update(ImGui::GetIO().DeltaTime * 1000.0f);
            bool const cameraDragActive = m_cameraDragButton >= 0;
            if (cameraActuallyMoving || cameraDragActive)
            {
                m_cameraIdleFrames = 0;
                state.isMoving = true;
                m_lastCameraIdleTime = TimeStamp{};
                if (!m_cameraInputInvalidatedThisFrame)
                {
                    invalidateCameraView();
                }
            }
            else
            {
                ++m_cameraIdleFrames;
                state.isMoving = m_cameraIdleFrames < 10;
            }

            if (!state.isMoving &&
                m_renderUpdateCoordinator.interactionState() ==
                  async_rendering::RenderInteractionState::CameraInteracting)
            {
                auto const now = std::chrono::system_clock::now();
                if (m_lastCameraIdleTime == TimeStamp{})
                {
                    m_lastCameraIdleTime = now;
                }
                else if (now - m_lastCameraIdleTime >= std::chrono::seconds(1))
                {
                    queueRenderDecision(m_renderUpdateCoordinator.notifyCameraInteractionEnded());
                    m_lastCameraIdleTime = TimeStamp{};
                }
            }

            m_dirty = m_dirty || state.isMoving;
            if (m_core)
            {
                m_core->applyCamera(m_camera);
            }
            (void) tryRenderWithNeutralBackend(state);
            return;
        }

        if (!m_core->tryIsRenderProgramReady().value_or(false))
        {
            m_view->startAnimationMode();
            state.isRendering = false;
            state.renderQualityWhileMoving = 0.1f;

            // Only invalidate ONCE when compilation starts, not every frame.
            // Repeated invalidation bumps the epoch on every frame, cancelling
            // all in-flight work and preventing the pipeline from ever making
            // progress once compilation finishes.
            if (!m_compilationInvalidated)
            {
                invalidateViewDuetoModelUpdate();
                m_compilationInvalidated = true;
            }
            return;
        }

        // Post-compilation transition: re-invalidate once to set up fresh pipeline state
        // (bbox pending, SDF dirty, low-res feedback pending) now that the compiled
        // program is ready. This replaces the old pattern of invalidating every frame
        // during compilation, which spammed epoch increments.
        if (m_compilationInvalidated)
        {
            m_compilationInvalidated = false;
            // Restore preview quality — it was lowered to 0.1 during compilation.
            // The sync path's PID controller would converge it back, but the async
            // path has no PID, so we reset to the nominal 50% of full quality here.
            state.renderQualityWhileMoving = state.renderQuality * 0.5f;
            invalidateViewDuetoModelUpdate();
            queueRenderDecision(m_renderUpdateCoordinator.notifyProgramCompilationCompleted());
        }

        // Lazy initialization: only initialize async rendering once renderer is ready
        if (!m_asyncInitialized)
        {
            initializeAsyncRendering();
            m_asyncInitialized = true;
        }

        if (m_asyncConfig.wantsCoroutineBackend())
        {
            renderAsync(state);
            return;
        }

        renderSync(state);
    }

    bool RenderWindow::isAsyncBackendActive() const noexcept
    {
        return m_asyncConfig.wantsCoroutineBackend() && m_asyncInitialized && m_asyncController &&
               m_asyncController->isRunning();
    }

    std::optional<BoundingBox> RenderWindow::tryFetchBoundingBox(bool requestAsyncUpdate)
    {
        if (m_core == nullptr)
        {
            auto const modelBounds = getNeutralModelBounds();
            if (!modelBounds.has_value())
            {
                return std::nullopt;
            }
            return BoundingBox{{modelBounds->min[0], modelBounds->min[1], modelBounds->min[2], 0.0f},
                               {modelBounds->max[0], modelBounds->max[1], modelBounds->max[2], 0.0f}};
        }

        auto bbox = m_core->getBoundingBox();
        if (bbox.has_value())
        {
            return bbox;
        }

        if (isAsyncBackendActive())
        {
            if (requestAsyncUpdate)
            {
                scheduleAsyncBboxUpdate();
            }
            return std::nullopt;
        }

        if (!m_core->updateBBox())
        {
            return std::nullopt;
        }

        return m_core->getBoundingBox();
    }

    bool RenderWindow::updateCameraCentering()
    {
                bool const firstTimeBoundingBoxAvailable =
                    !m_boundingBoxEverAvailable &&
                    ((m_core && m_core->getBoundingBox().has_value()) ||
                     (m_neutralBackendActive && getNeutralModelBounds().has_value()));
        bool const shouldCenter =
          m_centerViewRequested || shouldRecalculateCenter() || firstTimeBoundingBoxAvailable;
        if (!shouldCenter)
        {
            return false;
        }

            std::optional<BoundingBox> boundingBox;
            if (m_core)
            {
                boundingBox = m_core->getBoundingBox();
            }
            else if (m_neutralBackendActive && m_document)
            {
                if (auto const modelBounds = getNeutralModelBounds())
                {
                    boundingBox = BoundingBox{{modelBounds->min[0],
                                               modelBounds->min[1],
                                               modelBounds->min[2],
                                               0.0f},
                                              {modelBounds->max[0],
                                               modelBounds->max[1],
                                               modelBounds->max[2],
                                               0.0f}};
                }
            }

        if (!boundingBox.has_value() && m_neutralBackendActive)
        {
            // The neutral path does not initialize the legacy async controller, so request the
            // backend-independent bounding box directly when the document has finished loading.
            // If the slicer is still settling, retry on the next frame instead of centering on
            // the empty document.
            if (m_core)
            {
                (void) m_core->updateBBox();
                boundingBox = m_core->getBoundingBox();
            }
        }

        bool const boundingBoxValid =
          boundingBox.has_value() && isBoundingBoxUsableForCentering(*boundingBox);

        if (boundingBoxValid)
        {
            applyCenteringToCamera(*boundingBox, activeProjectionScale());

            if (m_permanentCenteringEnabled)
            {
                acknowledgeCentering();
            }

            m_centerViewRequested = false;
            if (firstTimeBoundingBoxAvailable)
            {
                m_boundingBoxEverAvailable = true;
            }
        }

        if (!boundingBoxValid && m_neutralBackendActive)
        {
            // The neutral path must not render an empty or transient scene. The viewport readiness
            // check retries bbox computation before this helper is called.
            return false;
        }

        if (!boundingBoxValid)
        {
            applyFallbackCenteringToCamera();

            if (m_permanentCenteringEnabled)
            {
                acknowledgeCentering();
            }
        }

        // Route camera changes through the workflow so the neutral backend renders the centered
        // view instead of retaining a task created for the pre-load camera.
        invalidateCameraView();
        return true;
    }

    bool RenderWindow::isNeutralDocumentReady()
    {
        if (!m_neutralBackendActive || !m_document || m_document->isLoadingInProgress())
        {
            return !m_neutralBackendActive;
        }

        if (!m_core)
        {
            auto const assembly = m_document->getAssembly();
            if (!assembly || !assembly->assemblyModel())
            {
                return false;
            }

              return assembly && assembly->assemblyModel();
        }

        if (isRenderableBoundingBox(m_core->getBoundingBox()))
        {
            return true;
        }

        (void) m_core->updateBBox();
        return isRenderableBoundingBox(m_core->getBoundingBox());
    }

    std::optional<compute::RenderBounds> RenderWindow::getNeutralModelBounds() const
    {
        if (!m_neutralBackendActive || !m_document)
        {
            return std::nullopt;
        }

        auto const stamp = m_renderUpdateCoordinator.latestStamp();
        auto const freshness = compute::RenderFreshnessStamp{
          .sceneGeneration = stamp.sceneEpoch,
          .viewGeneration = stamp.viewEpoch,
          .parameterGeneration = stamp.parameterEpoch};
        if (m_neutralModelBounds.has_value() &&
            m_neutralBoundsFreshness.hasSameModelGeneration(freshness))
        {
            return m_neutralModelBounds;
        }

        auto * const session = const_cast<RenderWindow *>(this)->getActiveRenderBackendSession();
        if (session != nullptr)
        {
            auto * const boundsService = session->getBoundsService();
            if (boundsService != nullptr)
            {
                if (auto const cached = boundsService->getCachedResult(freshness);
                    cached.has_value() && cached->isUsable())
                {
                    return cached->modelBounds;
                }
            }
        }

        return std::nullopt;
    }

    std::optional<float> RenderWindow::getNeutralBoundsErrorBound() const
    {
        if (!m_neutralBackendActive || !m_document)
        {
            return std::nullopt;
        }

        auto const stamp = m_renderUpdateCoordinator.latestStamp();
        auto const freshness = compute::RenderFreshnessStamp{
          .sceneGeneration = stamp.sceneEpoch,
          .viewGeneration = stamp.viewEpoch,
          .parameterGeneration = stamp.parameterEpoch};
        if (m_neutralModelBounds.has_value() &&
            m_neutralBoundsFreshness.hasSameModelGeneration(freshness))
        {
            return m_neutralBoundsErrorBound;
        }

        auto * const session = const_cast<RenderWindow *>(this)->getActiveRenderBackendSession();
        if (session != nullptr)
        {
            auto * const boundsService = session->getBoundsService();
            if (boundsService != nullptr)
            {
                if (auto const cached = boundsService->getCachedResult(freshness);
                    cached.has_value() && cached->isUsable())
                {
                    return cached->errorBound;
                }
            }
        }

        return std::nullopt;
    }

    std::optional<compute::RenderBounds> RenderWindow::getCurrentModelBounds() const
    {
        return getNeutralModelBounds();
    }

    void RenderWindow::renderSync(RenderWindowState & state)
    {
        ProfileFunction;

        if (!m_core)
        {
            return;
        }

        // Skip all GPU rendering work while an export is in progress
        if (m_exportState != nullptr && m_exportState->isExportInProgress())
        {
            return;
        }

        // Update camera now that we know core is ready
        m_core->applyCamera(m_camera);

        m_view->stopAnimationMode();

        if (!m_dirty || state.isRendering)
        {
            return;
        }

        if (m_dirty)
        {
            m_view->startAnimationMode();
        }

        bool const firstTimeBoundingBoxAvailable =
          !m_boundingBoxEverAvailable && m_core->getBoundingBox().has_value();

        bool const shouldCenter =
          m_centerViewRequested || shouldRecalculateCenter() || firstTimeBoundingBoxAvailable;

        if (shouldCenter)
        {
            auto bb = m_core->getBoundingBox();
            bool boundingBoxValid =
              bb.has_value() && isBoundingBoxUsableForCentering(*bb);

            if (boundingBoxValid)
            {
                applyCenteringToCamera(*bb, activeProjectionScale());

                if (m_permanentCenteringEnabled)
                {
                    acknowledgeCentering();
                }

                m_centerViewRequested = false;

                if (firstTimeBoundingBoxAvailable)
                {
                    m_boundingBoxEverAvailable = true;
                }
            }

            if (!boundingBoxValid)
            {
                applyFallbackCenteringToCamera();

                if (m_permanentCenteringEnabled)
                {
                    acknowledgeCentering();
                }
            }

            // Auto-centering changed the camera.  Route this through the normal camera
            // invalidation path so the coordinator sees a view change and exact realtime
            // modes schedule a RealtimeFullFrame instead of falling back to the legacy
            // low-res preview via state.isMoving in Static state.
            invalidateCameraView();
        }

        if (state.isMoving && m_preComputedSdfDirty)
        {
            m_core->getResourceContext()->getRenderingSettings().approximation = AM_FULL_MODEL;
        }

        auto const previewResolution = m_core->getLowResPreviewResolution();
        std::pair<int, int> const lowResPreviewResolution{static_cast<int>(previewResolution.first),
                                                          static_cast<int>(previewResolution.second)};

        int newWidth = static_cast<int>(
          std::clamp(m_renderWindowSize_px.x * state.renderQualityWhileMoving, 1.f, 16000.f));
        int newHeight = static_cast<int>(
          std::clamp(m_renderWindowSize_px.y * state.renderQualityWhileMoving, 1.f, 16000.f));

        float widthChangePercent = std::abs(newWidth - lowResPreviewResolution.first) /
                                   static_cast<float>(lowResPreviewResolution.first) * 100.0f;
        float heightChangePercent = std::abs(newHeight - lowResPreviewResolution.second) /
                                    static_cast<float>(lowResPreviewResolution.second) * 100.0f;

        float currentAspectRatio =
          static_cast<float>(lowResPreviewResolution.first) / lowResPreviewResolution.second;
        float newAspectRatio = static_cast<float>(newWidth) / newHeight;

        if (widthChangePercent > 20.0f || heightChangePercent > 20.0f ||
            std::abs(currentAspectRatio - newAspectRatio) > 0.01f)
        {
            m_core->setLowResPreviewResolution(newWidth, newHeight);
        }

        // Check if we need to force a low-res render (e.g., after parameter change)
        bool const forceLowResRender =
          m_forceLowResRenderOnNextFrame.exchange(false, std::memory_order_acq_rel);
        bool const lowResPending = m_lowResFeedbackPending.load(std::memory_order_acquire);
        bool const previewJobInFlight = m_asyncPreviewJobInFlight.load(std::memory_order_acquire);

        if (m_asyncRealtimeJobInFlight.load(std::memory_order_acquire))
        {
            m_lowResFeedbackPending.store(false, std::memory_order_release);
            state.isRendering = true;
            return;
        }

                bool const shouldUseLowResPreview = async_rendering::shouldUseLegacyLowResPreview(
                    async_rendering::LegacyLowResPreviewInput{
                        .mode = m_renderUpdateCoordinator.realtimeConfig().mode,
                        .interactionState = m_renderUpdateCoordinator.interactionState(),
                        .autoRealtimeActive = m_renderUpdateCoordinator.isRealtimeActive(),
                        .stateIsMoving = state.isMoving,
                        .forceLowResRender = forceLowResRender,
                        .lowResFeedbackPending = lowResPending,
                        .exactRealtimeJobInFlight = m_asyncRealtimeJobInFlight.load(std::memory_order_acquire),
                        .previewRequired = m_renderUpdateCoordinator.isPreviewRequired()});

                if (shouldUseLowResPreview)
        {
            bool const hadActiveProgressive =
              state.isRendering || m_asyncJobInFlight.load(std::memory_order_acquire);

            if (lowResPending && hadActiveProgressive &&
                !m_streamingPreviewActive.load(std::memory_order_acquire))
            {
                // Do not bump the global epoch here.
                //
                // lowResPending is also used by adaptive preview quality tuning and
                // camera/preview handoffs. Incrementing the epoch on every such handoff
                // repeatedly invalidates HQ work and can cause visible restart churn.
                //
                // Semantic invalidation (parameter/model changes) already bumps epoch in
                // dedicated paths (e.g. settle/finish transitions). Here we only reset the
                // local progressive state so preview can take over without forcing another
                // global invalidation cycle.
                state.currentLine = 0;
                state.renderingStepSize = kInitialProgressiveStepSize;
                state.isRendering = false;
            }

            // Decide whether to use async or sync preview:
            // - Async preview keeps the UI thread non-blocking for smooth parameter drag
            // - Sync preview is the fallback when async is unavailable
            // During parameter drag, SDF jobs are debounced so there's no GPU contention.
            bool const streamingActive = m_streamingPreviewActive.load(std::memory_order_acquire);
            bool const useAsyncPreview = !previewJobInFlight;

            if (streamingActive)
            {
                // Streaming loop handles preview rendering continuously.
                // If the job just exited (timeout/error), reschedule it here
                // rather than falling through to one-shot scheduling.
                if (!previewJobInFlight)
                {
                    scheduleStreamingPreviewJob();
                }
            }
            else if (useAsyncPreview)
            {
                // Use async preview rendering (non-blocking)
                if (scheduleAsyncPreviewJob())
                {
                    m_lastLowResRenderTime = std::chrono::system_clock::now();
                }
                else
                {
                    // Async scheduling failed - fall back to synchronous preview
                    auto const previewStatus = m_core->renderLowResPreview();
                    if (previewStatus == LowResPreviewRenderStatus::Rendered)
                    {
                        m_lowResFeedbackPending.store(false, std::memory_order_release);
                        m_lastLowResRenderTime = std::chrono::system_clock::now();
                        recordLowResPreview(m_renderUpdateCoordinator.latestStamp(),
                                            m_asyncCurrentEpoch.load(std::memory_order_acquire),
                                            m_asyncViewEpoch.load(std::memory_order_acquire),
                                            m_core->getParameterGeneration());
                    }
                }
            }
            else if (!previewJobInFlight)
            {
                // Sync fallback when SDF job is running (GPU contention)
                auto token = m_core->requestComputeToken();
                if (token.has_value())
                {
                    auto const previewStatus = m_core->renderLowResPreview();
                    if (previewStatus == LowResPreviewRenderStatus::Rendered)
                    {
                        m_lowResFeedbackPending.store(false, std::memory_order_release);
                        m_lastLowResRenderTime = std::chrono::system_clock::now();
                        recordLowResPreview(m_renderUpdateCoordinator.latestStamp(),
                                            m_asyncCurrentEpoch.load(std::memory_order_acquire),
                                            m_asyncViewEpoch.load(std::memory_order_acquire),
                                            m_core->getParameterGeneration());
                    }
                }
                else
                {
                    // Couldn't get compute token, retry next frame
                    m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
                }
            }
            state.isRendering = false;
            m_asyncJobInFlight.store(false, std::memory_order_release);
            return;
        }

        if (!m_enableHQRendering)
        {
            m_core->setPreCompSdfSize(128u);
            // Clear dirty flag — with HQ disabled, low-res preview is the final output.
            // Without this, m_dirty stays true forever and the UI loop never settles.
            m_dirty = false;
            return;
        }

        m_core->setPreCompSdfSize(256u);

        // Do not start HQ progressive rendering while the streaming preview loop is
        // active — both paths write to shared GPU image buffers (resultImage,
        // lowResImage) and concurrent access would cause CL errors / segfaults.
        if (m_streamingPreviewActive.load(std::memory_order_acquire) ||
            m_streamingJobInFlight.load(std::memory_order_acquire))
        {
            return;
        }

        // Only enforce timeout if we're NOT already in middle of progressive rendering
        // (otherwise chunks would be blocked after any interaction)
        bool const isProgressiveRenderInProgress = state.isRendering && state.currentLine > 0;
        auto const realtimeMode = m_renderUpdateCoordinator.realtimeConfig().mode;
        bool const preferExactRealtime =
            realtimeMode == async_rendering::RealtimeRaymarchMode::Force ||
            m_renderUpdateCoordinator.isRealtimeActive();
        bool const useLowResPreviewBeforeHq = !preferExactRealtime;

        if (!isProgressiveRenderInProgress && useLowResPreviewBeforeHq)
        {
            auto const timeSinceLastLowResRender =
              std::chrono::system_clock::now() - m_lastLowResRenderTime;
            if (timeSinceLastLowResRender < kBboxDebounceDelay + std::chrono::seconds(1))
            {
                return;
            }

            // Only start HQ progressive rendering if the low-res preview is up-to-date with
            // the current epoch. This prevents starting HQ rendering with stale parameters.
            auto const currentEpoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
            auto const previewEpoch = m_lastLowResPreviewEpoch.load(std::memory_order_acquire);
            if (previewEpoch < currentEpoch)
            {
                // Trigger a low-res render to update the preview epoch
                m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
                return;
            }
        }
        else {}

        if (!m_asyncJobInFlight.load(std::memory_order_acquire) &&
            !m_lowResFeedbackPending.load(std::memory_order_acquire))
        {
            state.isRendering = true;
            if (!scheduleAsyncRenderJob(state))
            {
                state.isRendering = false;
            }
            else {}
        }
        else {}
    }

    void RenderWindow::processAsyncResults(RenderWindowState & state)
    {
        ZoneScoped;
        ZoneName("ProcessAsyncResults", strlen("ProcessAsyncResults"));

        if (!m_asyncController)
        {
            return;
        }

        int resultCount = 0;
        while (auto resultOpt = m_asyncController->tryConsumeResult())
        {
            resultCount++;
            ZoneScopedN("ProcessSingleResult");
            auto & result = *resultOpt;

            auto const currentEpoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
            bool const isOutdated = result.epoch < currentEpoch;
                        auto const currentViewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);
                        auto const jobType = result.jobType;
                        bool const isExactRealtimeJob = jobType == async_rendering::RenderJobType::RealtimeHighQuality;
                        bool const isStaticFullFrameProbe =
                            jobType == async_rendering::RenderJobType::StaticFullFrameProbe;
                        bool const isFullFrameRenderJob = isExactRealtimeJob || isStaticFullFrameProbe;
                        bool const isHqRenderJob = jobType == async_rendering::RenderJobType::HighQuality ||
                                                                             isFullFrameRenderJob;
                        auto const currentResultImage = m_core ? m_core->getResultImage() : SharedGLImageBuffer{};
                        bool const isTargetSizeOutdated =
                            isHqRenderJob && currentResultImage &&
                            (static_cast<uint32_t>(currentResultImage->getWidth()) != result.width ||
                             static_cast<uint32_t>(currentResultImage->getHeight()) != result.height);
                        bool const isViewOutdated = isHqRenderJob && result.viewEpoch < currentViewEpoch;

            if (result.jobType == async_rendering::RenderJobType::SDFPrecomputation)
            {
                // Prevent an old SDF job from clearing the in-flight flag for a newer epoch.
                if (result.epoch == m_asyncSdfInFlightEpoch.load(std::memory_order_acquire))
                {
                    m_asyncSdfJobInFlight.store(false, std::memory_order_release);
                    m_asyncSdfInFlightEpoch.store(0, std::memory_order_release);
                }
                // Handle SDF completion: clear dirty flag and trigger preview refresh.
                // Must continue here so cancelled SDF results don't fall through to the
                // generic cancelled handler, which would clear HQ progressive render state.
                if (result.precomputedSdfUpdated && !isOutdated)
                {
                    m_preComputedSdfDirty.store(false, std::memory_order_release);
                    // In realtime mode the coordinator drives the next render through
                    // scheduleStaticCatchUp (fired via completeCoordinatorTask below).
                    // Setting forceLowResRenderOnNextFrame here would cause a spurious
                    // low-res preview one frame after the RealtimeFullFrame is already
                    // queued, because the flag persists past the coordinator's early-return
                    // and usesExactRealtimeInteraction returns false for Static state.
                    if (!m_renderUpdateCoordinator.isRealtimeSchedulingActive())
                    {
                        m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
                    }
                    // SDF computation already updated bbox (via updateBBox() in
                    // precomputeSdfAsync and commitSdfSuccess). Clear pending bbox
                    // to avoid scheduling a redundant bbox job.
                    m_asyncBboxUpdatePending.store(false, std::memory_order_release);
                }
                auto coordinatorResult = result;
                coordinatorResult.cancelled = coordinatorResult.cancelled || isOutdated;
                completeCoordinatorTask(coordinatorResult, false);
                continue;
            }

            // Handle bbox update results
            if (result.jobType == async_rendering::RenderJobType::BoundingBoxUpdate)
            {
                // Check if another update is pending
                if (m_asyncBboxUpdatePending.load(std::memory_order_acquire))
                {
                    scheduleAsyncBboxUpdate();
                }
                auto coordinatorResult = result;
                coordinatorResult.cancelled = coordinatorResult.cancelled || isOutdated;
                completeCoordinatorTask(coordinatorResult, false);
                continue;
            }

            // Skip LowResPreview results here - they are handled by processAsyncPreviewResults()
            // which consumes them via tryConsumePreviewResult() and does the resample + GL sync.
            if (result.jobType == async_rendering::RenderJobType::LowResPreview)
            {
                continue;
            }

            // Skip StreamingPreview results - they are handled via the separate preview result
            // path (setLatestPreviewResult / tryConsumePreviewResult). Without this guard the
            // result falls through to the HQ handler which incorrectly clears m_dirty and stops
            // animation mode, freezing the preview.
            if (result.jobType == async_rendering::RenderJobType::StreamingPreview)
            {
                continue;
            }

            // From here on, only HQ/full-frame render results are processed.

            if (isHqRenderJob && result.computeDurationNs > 0)
            {
                size_t const renderedLines = result.completedLine > result.startLine
                                             ? result.completedLine - result.startLine
                                             : size_t{0};
                auto const durationMs = static_cast<float>(
                    static_cast<double>(result.computeDurationNs) / 1'000'000.0);
                async_rendering::RealtimeRaymarchSample sample{};
                sample.durationMs = durationMs;
                sample.width = result.width;
                sample.height = result.height;
                sample.renderedLines = renderedLines;
                sample.totalLines = result.height;
                sample.completedFrame = result.completedFrame && result.startLine == 0 &&
                                        renderedLines >= static_cast<size_t>(result.height);
                sample.cancelled = result.cancelled;
                if (isStaticFullFrameProbe && !isOutdated && !isViewOutdated &&
                    !isTargetSizeOutdated)
                {
                    m_renderUpdateCoordinator.recordStaticFullFrameSample(sample);
                }
                else if (isExactRealtimeJob && !isTargetSizeOutdated)
                {
                    if (m_renderUpdateCoordinator.interactionState() ==
                        async_rendering::RenderInteractionState::Static)
                    {
                        m_renderUpdateCoordinator.recordStaticFullFrameSample(sample);
                    }
                    else
                    {
                        m_renderUpdateCoordinator.recordInteractiveRealtimeSample(sample);
                    }
                }
                else if (!isOutdated && !isViewOutdated &&
                         !isTargetSizeOutdated &&
                         m_renderUpdateCoordinator.interactionState() == async_rendering::RenderInteractionState::Static)
                {
                    m_renderUpdateCoordinator.recordStaticProgressiveSample(sample);
                }
            }

            if (result.cancelled)
            {
                if (isExactRealtimeJob)
                {
                    m_renderUpdateCoordinator.recordRealtimeRejectedAttempt();
                }
                if (m_asyncProgressiveBuffer &&
                    m_asyncProgressiveEpoch.load(std::memory_order_acquire) == result.epoch)
                {
                    [[maybe_unused]] bool const released =
                      m_asyncController->tryTransitionBuffer(m_asyncProgressiveBuffer,
                                                             async_rendering::FrameState::Writing,
                                                             async_rendering::FrameState::Idle);
                    m_asyncProgressiveBuffer = nullptr;
                    m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
                    m_asyncProgressiveEpoch.store(0, std::memory_order_release);
                    m_asyncProgressiveViewEpoch.store(0, std::memory_order_release);
                }
                if (result.epoch == m_asyncInFlightEpoch.load(std::memory_order_acquire))
                {
                    m_asyncJobInFlight.store(false, std::memory_order_release);
                    if (isExactRealtimeJob)
                    {
                        m_asyncRealtimeJobInFlight.store(false, std::memory_order_release);
                    }
                    if (isStaticFullFrameProbe)
                    {
                        m_asyncStaticFullFrameJobInFlight.store(false, std::memory_order_release);
                    }
                    m_asyncInFlightEpoch.store(0, std::memory_order_release);
                    m_asyncInFlightViewEpoch.store(0, std::memory_order_release);
                    state.isRendering = false;
                }
                if (isStaticFullFrameProbe)
                {
                    m_asyncStaticFullFrameJobInFlight.store(false, std::memory_order_release);
                }
                completeCoordinatorTask(result, false);
                continue;
            }

            // Update progressive scheduling state only for current scene/view results.
            if (!isOutdated && !isViewOutdated && !isTargetSizeOutdated &&
                result.jobType == async_rendering::RenderJobType::HighQuality)
            {
                size_t const maxHeight = static_cast<size_t>(result.height);
                state.currentLine = std::min(result.completedLine, maxHeight);
                adjustProgressFromDuration(state, result.computeDurationNs);
            }

            // Promote the newest Ready buffer to Front for display.
            // Stale scene/view results are deliberately discarded before promotion; otherwise
            // a late realtime frame could replace a valid front buffer with an old camera or
            // parameter state.
            // Interactive realtime raymarching frames (both Auto and Force) need to be displayed even if
            // the view epoch has incremented, otherwise continuous camera motion freezes.
            bool const allowForcedRealtimeStaleView = isExactRealtimeJob;
                        bool const discardForStaleView =
                            isTargetSizeOutdated || (isViewOutdated && !allowForcedRealtimeStaleView);

            if (result.completedFrame)
            {
                if (isOutdated || discardForStaleView)
                {
                    m_asyncController->discardReadyFrame(
                      result.frameId, result.epoch, result.viewEpoch);
                }
                                else
                                {
                                        ZoneScopedN("PromoteReadyToFront");
                                        auto const requiredPresentationStamp = isExactRealtimeJob
                                                                                                                         ? result.coordinatorStamp
                                                                                                                         : m_renderUpdateCoordinator.latestStamp();
                                        auto * newFront = m_asyncController->promoteReadyToFront(
                                            requiredPresentationStamp, async_rendering::RenderStampMask::displayFrame());
                                        if (newFront && newFront->image)
                                        {
                                                // Bind the new frame to ensure GL texture is updated
                                                newFront->image->invalidateContent();
                                                newFront->image->bind();
                                                newFront->image->unbind();

                                                bool const wasPromoted = m_asyncController->finalizeFrontPromotion(newFront);
                                                if (wasPromoted)
                                                {
                                                        auto const source = isExactRealtimeJob
                                                                                                    ? async_rendering::FramePresentationSource::ExactRealtime
                                                                                                    : async_rendering::FramePresentationSource::ProgressiveHighQuality;
                                                        auto const candidate = async_rendering::FramePresentationCandidate{
                                                            .frameId = result.frameId,
                                                            .stamp = result.coordinatorStamp,
                                                            .quality = async_rendering::FramePresentationQuality::FullQuality,
                                                            .source = source,
                                                            .completedFrame = true};
                                                                                                                [[maybe_unused]] bool const presented =
                                                                                                                        m_renderUpdateCoordinator.presentCandidate(
                                                                                                                            candidate, requiredPresentationStamp);
                                                }
                                        }
                                }
            }

            if (result.completedFrame)
            {
                if (!isOutdated && !discardForStaleView)
                {
                    m_dirty = isViewOutdated && allowForcedRealtimeStaleView;
                    state.isRendering = false;
                    // DON'T force state.isMoving = false - let camera update control this
                    // If camera is still animating, it will set isMoving=true on next frame
                    state.currentLine = 0; // Reset for next frame
                    // A complete HQ frame for the current view+size is now ready, so remove any
                    // seed-related display suppression and allow the finished frame to swap in.
                    m_suppressHQDisplay.store(false, std::memory_order_release);
                    m_asyncProgressiveSeedUnavailable.store(false, std::memory_order_release);
                    if (isExactRealtimeJob)
                    {
                        m_lowResFeedbackPending.store(false, std::memory_order_release);
                        m_lastLowResPreviewEpoch.store(result.epoch, std::memory_order_release);
                    }
                    if (isViewOutdated && allowForcedRealtimeStaleView)
                    {
                        m_view->startAnimationMode();
                    }
                    else
                    {
                        m_view->stopAnimationMode();
                    }
                }
            }
            else
            {
                if ((isViewOutdated || isTargetSizeOutdated) && m_asyncProgressiveBuffer &&
                    m_asyncProgressiveViewEpoch.load(std::memory_order_acquire) == result.viewEpoch)
                {
                    [[maybe_unused]] bool const released =
                      m_asyncController->tryTransitionBuffer(m_asyncProgressiveBuffer,
                                                             async_rendering::FrameState::Writing,
                                                             async_rendering::FrameState::Idle);
                    m_asyncProgressiveBuffer = nullptr;
                    m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
                    m_asyncProgressiveEpoch.store(0, std::memory_order_release);
                    m_asyncProgressiveViewEpoch.store(0, std::memory_order_release);
                    state.isRendering = false;
                }
                else if (m_asyncStaticFullFrameJobInFlight.load(std::memory_order_acquire) &&
                         m_asyncProgressiveBuffer &&
                         m_asyncProgressiveEpoch.load(std::memory_order_acquire) == result.epoch)
                {
                    // A full-frame probe was scheduled while this chunk was in-flight.
                    // The chunk kernel is now done (result has arrived), so it is safe to release
                    // the progressive buffer. This prevents the partial chunk content (stale bottom)
                    // from being displayed while the probe renders.
                    [[maybe_unused]] bool const released =
                      m_asyncController->tryTransitionBuffer(m_asyncProgressiveBuffer,
                                                             async_rendering::FrameState::Writing,
                                                             async_rendering::FrameState::Idle);
                    m_asyncProgressiveBuffer = nullptr;
                    m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
                    m_asyncProgressiveEpoch.store(0, std::memory_order_release);
                    m_asyncProgressiveViewEpoch.store(0, std::memory_order_release);
                }
                else if (!isOutdated && !isViewOutdated && m_asyncProgressiveBuffer &&
                         m_asyncProgressiveBuffer->image)
                {
                    m_asyncProgressiveBuffer->image->invalidateContent();
                    m_view->startAnimationMode();
                }

                // Don't reset state.isRendering - we want to continue rendering
                // state.isRendering remains true to trigger next chunk scheduling
            }

            // Clear in-flight state only for the job that is actually in flight.
            if (result.epoch == m_asyncInFlightEpoch.load(std::memory_order_acquire))
            {
                m_asyncJobInFlight.store(false, std::memory_order_release);
                if (isExactRealtimeJob)
                {
                    m_asyncRealtimeJobInFlight.store(false, std::memory_order_release);
                }
                if (isStaticFullFrameProbe)
                {
                    m_asyncStaticFullFrameJobInFlight.store(false, std::memory_order_release);
                }
                m_asyncInFlightEpoch.store(0, std::memory_order_release);
                m_asyncInFlightViewEpoch.store(0, std::memory_order_release);

                // If we just consumed an outdated job result, ensure we don't block scheduling for
                // the new epoch.
                if (isOutdated || isViewOutdated || isTargetSizeOutdated)
                {
                    state.isRendering = false;

                    // An HQ progressive job that was scheduled for an older epoch (typical
                    // during a window resize, where the epoch bumps several times as low-res
                    // previews are re-issued) is discarded here without advancing currentLine
                    // or producing a completed frame. Nothing else re-triggers the HQ render
                    // for the now-current epoch: the coordinator's static catch-up only fires
                    // on viewport change, and after the resize settles m_dirty is false so the
                    // render loop early-returns before reaching the HQ-gate. Keep the loop
                    // alive so the HQ-gate reschedules HQ once the low-res preview is current.
                    if (isHqRenderJob)
                    {
                        m_dirty = true;
                    }
                }
            }

            // A StaticFullFrameProbe result clears the flag regardless of the epoch match,
            // because when a progressive chunk was in-flight when the probe was scheduled the
            // chunk's result consumes m_asyncInFlightEpoch first, leaving no epoch match for
            // the later probe result.
            if (isStaticFullFrameProbe)
            {
                m_asyncStaticFullFrameJobInFlight.store(false, std::memory_order_release);
            }

            completeCoordinatorTask(result,
                                    result.completedFrame && !isOutdated && !isViewOutdated &&
                                      !isTargetSizeOutdated);
        }
    }

    bool RenderWindow::scheduleAsyncRenderJob(RenderWindowState & state,
                                              async_rendering::RenderTaskRequest const * coordinatorTask)
    {
        ZoneScoped;
        ZoneName("scheduleAsyncRenderJob", strlen("scheduleAsyncRenderJob"));

        if (!m_asyncController || !m_asyncController->isRunning() || !m_core ||
            m_asyncJobInFlight.load(std::memory_order_acquire) ||
            m_asyncPreviewJobInFlight.load(std::memory_order_acquire) ||
            m_streamingJobInFlight.load(std::memory_order_acquire))
        {
            return false;
        }

        auto const image = m_core->getResultImage();
        if (!image)
        {
            return false;
        }

        size_t const height = static_cast<size_t>(image->getHeight());

        if (height == 0 || state.currentLine >= height)
        {
            m_dirty = false;
            state.isRendering = false;
            return false;
        }

        // Initialize async resources (worker queue + staging buffer) if needed
        size_t const width = static_cast<size_t>(image->getWidth());
        m_asyncController->initializeAsyncResources(*m_core->getComputeContext(), width, height);

        async_rendering::RenderJob job{};
        job.epoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        if (job.epoch == 0)
        {
            job.epoch = m_asyncEpochCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
            m_asyncCurrentEpoch.store(job.epoch, std::memory_order_release);
        }
        m_asyncController->setLatestEpoch(job.epoch);
        job.viewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);
        job.paramGeneration = m_core->getParameterGeneration();
        job.frameHint = m_asyncFrameCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
        job.type = async_rendering::RenderJobType::HighQuality;
        job.width = static_cast<uint32_t>(width);
        job.height = static_cast<uint32_t>(height);

        // A non-zero start line means we intend to CONTINUE filling a progressive buffer that was
        // already seeded with a full-frame resample at line 0. If that buffer is gone or no longer
        // matches the current epoch/view/size — which happens when a stale-size/stale-view discard,
        // a window resize released it without rewinding state.currentLine, or a parameter change
        // advanced only the view epoch — the worker would acquire a fresh, unseeded buffer and
        // render only [startLine, height). The untouched top band [0, startLine) would then be
        // promoted as a "completed" frame, producing the partial / half-updated HQ image seen
        // after resizing. The view epoch is essential here: a parameter change bumps ONLY the view
        // epoch (not the scene epoch), yet it changes the model content of every pixel — continuing
        // a buffer whose un-overwritten region still holds the previous parameters yields the torn
        // fresh-top / stale-bottom frame. Restart from line 0 in any of these cases so the buffer
        // is re-seeded and every horizontal line is rendered for the current state.
        async_rendering::ProgressiveBufferState const progressiveBufferState{
          .hasImage =
            m_asyncProgressiveBuffer != nullptr && m_asyncProgressiveBuffer->image != nullptr,
          .epoch = m_asyncProgressiveEpoch.load(std::memory_order_acquire),
          .viewEpoch = m_asyncProgressiveViewEpoch.load(std::memory_order_acquire),
          .paramGeneration = m_asyncProgressiveParamGeneration.load(std::memory_order_acquire),
          .width = (m_asyncProgressiveBuffer && m_asyncProgressiveBuffer->image)
                     ? static_cast<uint32_t>(m_asyncProgressiveBuffer->image->getWidth())
                     : 0u,
          .height = (m_asyncProgressiveBuffer && m_asyncProgressiveBuffer->image)
                      ? static_cast<uint32_t>(m_asyncProgressiveBuffer->image->getHeight())
                      : 0u};
        async_rendering::ProgressiveJobTarget const progressiveJobTarget{
          .epoch = job.epoch,
          .viewEpoch = job.viewEpoch,
          .paramGeneration = job.paramGeneration,
          .width = job.width,
          .height = job.height};
        bool const hasSeededProgressiveContinuation =
          m_asyncProgressiveBufferSeeded.load(std::memory_order_acquire) &&
          async_rendering::isProgressiveBufferContinuable(progressiveBufferState, progressiveJobTarget);
        if (state.currentLine > 0 && !hasSeededProgressiveContinuation)
        {
            state.currentLine = 0;
        }

        job.startLine = std::min(state.currentLine, height);
        if (job.startLine == 0)
        {
            state.renderingStepSize =
              std::min(state.renderingStepSize, kInitialProgressiveStepSize);
        }
        job.stepSize =
          std::max<size_t>(1, std::min(state.renderingStepSize, height - job.startLine));
        job.precomputeSdf = false;
        job.enableHighQuality = m_enableHQRendering;
        job.coordinatorStamp = m_renderUpdateCoordinator.latestStamp();
        if (coordinatorTask != nullptr)
        {
            job.coordinatorRequestId = coordinatorTask->requestId;
            job.coordinatorStamp = coordinatorTask->stamp;
        }

        if (job.startLine == 0 && !hasSeededProgressiveContinuation)
        {
            async_rendering::ProgressivePreviewSeedState const previewSeed{
              .hasPreview = m_hasLowResPreview,
              .epoch = m_lastLowResPreviewEpoch.load(std::memory_order_acquire),
              .viewEpoch = m_lastLowResPreviewViewEpoch.load(std::memory_order_acquire),
              .paramGeneration = m_lastLowResPreviewParamGeneration,
              .width = m_lastLowResPreviewWidth,
              .height = m_lastLowResPreviewHeight,
              .stamp = m_lastLowResPreviewStamp};
            async_rendering::ProgressivePreviewSeedTarget const previewSeedTarget{
              .epoch = job.epoch,
              .viewEpoch = job.viewEpoch,
              .paramGeneration = job.paramGeneration,
              .width = job.width,
              .height = job.height,
              .stamp = job.coordinatorStamp};
            bool const previewSeedIsCompatible =
              async_rendering::isCompatibleProgressivePreviewSeed(previewSeed,
                                                                  previewSeedTarget);
            if (!previewSeedIsCompatible)
            {
                m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
                m_lowResFeedbackPending.store(true, std::memory_order_release);
                return false;
            }
            auto * seedBuffer = m_asyncController->acquireWriteBuffer(job.epoch);
            auto renderProgram = m_core->tryGetBestRenderProgram().value_or(SharedRenderProgram{});
            bool const seedSourceFits = image->getWidth() >= width && image->getHeight() >= height;
            bool const seedTargetFits = seedBuffer && seedBuffer->image &&
                                        seedBuffer->image->getWidth() >= width &&
                                        seedBuffer->image->getHeight() >= height;
            m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
            if (seedBuffer && seedBuffer->image && renderProgram &&
                seedSourceFits && seedTargetFits)
            {
                renderProgram->resample(*image, *seedBuffer->image, 0, height);
                seedBuffer->image->invalidateContent();
                m_asyncProgressiveBuffer = seedBuffer;
                m_asyncProgressiveEpoch.store(job.epoch, std::memory_order_release);
                m_asyncProgressiveViewEpoch.store(job.viewEpoch, std::memory_order_release);
                m_asyncProgressiveParamGeneration.store(job.paramGeneration,
                                                        std::memory_order_release);
                m_asyncProgressiveBufferSeeded.store(true, std::memory_order_release);
                m_asyncProgressiveSeedUnavailable.store(false, std::memory_order_release);
            }
            else
            {
                if (seedBuffer)
                {
                    [[maybe_unused]] bool const released =
                      m_asyncController->tryTransitionBuffer(seedBuffer,
                                                             async_rendering::FrameState::Writing,
                                                             async_rendering::FrameState::Idle);
                }

                m_asyncProgressiveSeedUnavailable.store(true, std::memory_order_release);
                return false;
            }
        }

        ZoneValue(job.startLine);
        ZoneValue(job.stepSize);
        ZoneValue(job.epoch);

        m_asyncInFlightEpoch.store(job.epoch, std::memory_order_release);
        m_asyncJobInFlight.store(true, std::memory_order_release);
        m_asyncController->enqueueJob(job);

        ZoneText("JobEnqueued", 11);
        return true;
    }

    bool RenderWindow::tryRenderRealtimeFrameSync(
      async_rendering::RenderTaskRequest const & task)
    {
        ProfileFunction;

        if (!m_asyncController || !m_core || !m_document)
        {
            return false;
        }

        auto assembly = m_document->getAssembly();
        if (!assembly || !m_core->isRendererReady())
        {
            return false;
        }

        // Push latest parameters — the coordinator has already done one upload, but the
        // assembly may have been updated between that upload and now (e.g. another UI event
        // fired between the ParameterUpload task and the RealtimeFullFrame task).
        (void) m_core->tryToupdateParameter(*assembly);

        // Initialize async resources (allocates triple-buffer images at current resolution)
        auto const image = m_core->getResultImage();
        if (!image)
        {
            return false;
        }
        size_t const width = static_cast<size_t>(image->getWidth());
        size_t const height = static_cast<size_t>(image->getHeight());
        if (width == 0 || height == 0)
        {
            return false;
        }
        m_asyncController->initializeAsyncResources(*m_core->getComputeContext(), width, height);

        // Acquire an Idle triple-buffer slot to render into
        uint64_t const epoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        auto * writeBuffer = m_asyncController->acquireWriteBuffer(epoch);
        if (!writeBuffer || !writeBuffer->image)
        {
            return false;
        }

        auto const releaseBuffer = [&]()
        {
            [[maybe_unused]] bool const released =
              m_asyncController->tryTransitionBuffer(writeBuffer,
                                                     async_rendering::FrameState::Writing,
                                                     async_rendering::FrameState::Idle);
        };

        if (writeBuffer->image->getWidth() < static_cast<int>(width) ||
            writeBuffer->image->getHeight() < static_cast<int>(height))
        {
            releaseBuffer();
            return false;
        }

        // Reuse the worker's command queue — it is idle (no async job enqueued) and avoids
        // GL-interop synchronization overhead of the main queue.
        auto queueOwner = m_asyncController->workerQueueShared();
        if (!queueOwner)
        {
            releaseBuffer();
            return false;
        }
        cl::CommandQueue const & queue = *queueOwner;

        auto computeToken = m_core->requestComputeToken();
        if (!computeToken.has_value())
        {
            releaseBuffer();
            return false;
        }

        auto settings = m_core->getResourceContext()->getRenderingSettings();
        settings.approximation = AM_FULL_MODEL;

        auto const startTime = std::chrono::steady_clock::now();

        cl::Event renderEvent{};
        bool const advanced = m_core->renderSceneComputeOnlyWithSettings(
          queue, 0, height, *writeBuffer->image, settings, &renderEvent);

        if (!advanced || !renderEvent())
        {
            releaseBuffer();
            return false;
        }

        // Block until the GPU is done.  In realtime mode the user has opted into lower
        // peak throughput in exchange for zero-latency feedback, and Auto mode only takes
        // this path once performance has been measured to fit within the frame budget.
        if (!waitForEventBlocking(renderEvent))
        {
            releaseBuffer();
            return false;
        }

        auto const endTime = std::chrono::steady_clock::now();

        // Publish the completed buffer, then promote immediately to front for display
        uint64_t const viewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);
        m_asyncController->publishFrame(writeBuffer,
                                                                                task.requestId,
                                                                                epoch,
                                                                                viewEpoch,
                                                                                task.stamp,
                                                                                async_rendering::FramePresentationQuality::FullQuality);

                auto * newFront = m_asyncController->promoteReadyToFront(
                    task.stamp, async_rendering::RenderStampMask::displayFrame());
        if (newFront && newFront->image)
        {
            newFront->image->invalidateContent();
            newFront->image->bind();
            newFront->image->unbind();
                        bool const promoted = m_asyncController->finalizeFrontPromotion(newFront);
                        if (promoted)
                        {
                                [[maybe_unused]] bool const presented = m_renderUpdateCoordinator.presentCandidate(
                                    async_rendering::FramePresentationCandidate{
                                        .frameId = task.requestId,
                                        .stamp = task.stamp,
                                        .quality = async_rendering::FramePresentationQuality::FullQuality,
                                        .source = async_rendering::FramePresentationSource::ExactRealtime,
                                        .completedFrame = true},
                                    task.stamp);
                        }
        }

        // Feed the timing sample to the realtime learning controller so Auto mode can track
        // whether performance is still within budget and deactivate realtime if it degrades.
        uint64_t const durationNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime).count());
        float const durationMs =
          static_cast<float>(static_cast<double>(durationNs) / 1'000'000.0);
        async_rendering::RealtimeRaymarchSample sample{};
        sample.durationMs = durationMs;
        sample.width = static_cast<uint32_t>(width);
        sample.height = static_cast<uint32_t>(height);
        sample.renderedLines = height;
        sample.totalLines = height;
        sample.completedFrame = true;
        sample.cancelled = false;
        m_renderUpdateCoordinator.recordInteractiveRealtimeSample(sample);

        m_dirty = false;
        m_suppressHQDisplay.store(false, std::memory_order_release);
        m_asyncProgressiveSeedUnavailable.store(false, std::memory_order_release);
        m_lowResFeedbackPending.store(false, std::memory_order_release);
        m_lastLowResPreviewEpoch.store(epoch, std::memory_order_release);
        m_view->stopAnimationMode();

        return true;
    }

        bool RenderWindow::scheduleFullFrameRenderJob(
      RenderWindowState & state,
            async_rendering::RenderTaskRequest const * coordinatorTask,
            async_rendering::RenderJobType jobType)
    {
        ZoneScoped;
                ZoneName("scheduleFullFrameRenderJob", strlen("scheduleFullFrameRenderJob"));

        if (!m_asyncController || !m_asyncController->isRunning() || !m_core || !m_enableHQRendering)
        {
            return false;
        }

        auto const image = m_core->getResultImage();
        if (!image)
        {
            return false;
        }

        size_t const width = static_cast<size_t>(image->getWidth());
        size_t const height = static_cast<size_t>(image->getHeight());
        if (width == 0 || height == 0)
        {
            return false;
        }

        m_asyncController->initializeAsyncResources(*m_core->getComputeContext(), width, height);

        if (m_asyncProgressiveBuffer && !m_asyncJobInFlight.load(std::memory_order_acquire))
        {
            [[maybe_unused]] bool const released =
              m_asyncController->tryTransitionBuffer(m_asyncProgressiveBuffer,
                                                     async_rendering::FrameState::Writing,
                                                     async_rendering::FrameState::Idle);
            m_asyncProgressiveBuffer = nullptr;
            m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
            m_asyncProgressiveEpoch.store(0, std::memory_order_release);
            m_asyncProgressiveViewEpoch.store(0, std::memory_order_release);
            m_asyncProgressiveParamGeneration.store(0, std::memory_order_release);
        }

        async_rendering::RenderJob job{};
        job.epoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        if (job.epoch == 0)
        {
            job.epoch = m_asyncEpochCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
            m_asyncCurrentEpoch.store(job.epoch, std::memory_order_release);
        }
        m_asyncController->setLatestEpoch(job.epoch);

        job.viewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);
        job.paramGeneration = m_core->getParameterGeneration();
        job.frameHint = m_asyncFrameCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
        job.type = jobType;
        job.width = static_cast<uint32_t>(width);
        job.height = static_cast<uint32_t>(height);
        job.startLine = 0;
        job.stepSize = height;
        job.precomputeSdf = false;
        job.enableHighQuality = true;
        job.coordinatorStamp = m_renderUpdateCoordinator.latestStamp();
        if (coordinatorTask != nullptr)
        {
            job.coordinatorRequestId = coordinatorTask->requestId;
            job.coordinatorStamp = coordinatorTask->stamp;
        }

        state.currentLine = 0;
        state.renderingStepSize = job.stepSize;
        state.isRendering = true;
        m_forceLowResRenderOnNextFrame.store(false, std::memory_order_release);
        m_lowResFeedbackPending.store(false, std::memory_order_release);

        m_asyncInFlightEpoch.store(job.epoch, std::memory_order_release);
        m_asyncInFlightViewEpoch.store(job.viewEpoch, std::memory_order_release);
        m_asyncJobInFlight.store(true, std::memory_order_release);
        m_asyncRealtimeJobInFlight.store(job.type == async_rendering::RenderJobType::RealtimeHighQuality,
                                         std::memory_order_release);
        m_asyncStaticFullFrameJobInFlight.store(
            job.type == async_rendering::RenderJobType::StaticFullFrameProbe,
            std::memory_order_release);
        m_asyncController->enqueueJob(job);

        ZoneText("FullFrameJobEnqueued", 20);
        return true;
    }

    auto RenderWindow::executeAsyncRenderJob(
      async_rendering::RenderJob const & job,
      async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
      -> coro::task<async_rendering::FrameResultMeta>
    {
        // NOTE: No ZoneScoped here — Tracy zones are not coroutine-safe across thread hops.
        // Keep profiling scopes inside non-suspending blocks only.
#ifdef TRACY_ENABLE
        tracy::SetThreadName("AsyncRenderWorker");
#endif

        auto queueOwner = (m_asyncController ? m_asyncController->workerQueueShared() : nullptr);
        auto const & commandQueue =
          queueOwner ? *queueOwner : m_core->getComputeContext()->GetQueue();

        auto const cancellationRequested = [&]() -> bool { return cancelCheck && cancelCheck(); };

        async_rendering::FrameResultMeta result{};
        result.frameId = job.frameHint;
        result.epoch = job.epoch;
        result.viewEpoch = job.viewEpoch;
        result.jobType = job.type;
        result.width = job.width;
        result.height = job.height;
                result.startLine = job.startLine;
                result.coordinatorRequestId = job.coordinatorRequestId;
                result.coordinatorStamp = job.coordinatorStamp;
                auto const jobType = job.type;
                bool const isExactRealtimeJob = jobType == async_rendering::RenderJobType::RealtimeHighQuality;
                bool const isStaticFullFrameProbe =
                    jobType == async_rendering::RenderJobType::StaticFullFrameProbe;
                bool const usesFullModelApproximation = isExactRealtimeJob || isStaticFullFrameProbe;

        if (cancellationRequested())
        {
            result.cancelled = true;
            co_return result;
        }

        if (!job.enableHighQuality)
        {
            result.cancelled = true;
            co_return result;
        }

        auto const startTime = std::chrono::steady_clock::now();

        async_rendering::FrameBuffer * writeBuffer = nullptr;

        auto releaseProgressiveBuffer = [&]()
        {
            if (!writeBuffer)
            {
                return;
            }

            [[maybe_unused]] bool const released = m_asyncController->tryTransitionBuffer(
              writeBuffer, async_rendering::FrameState::Writing, async_rendering::FrameState::Idle);

            if (writeBuffer == m_asyncProgressiveBuffer)
            {
                m_asyncProgressiveBuffer = nullptr;
                m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
                m_asyncProgressiveEpoch.store(0, std::memory_order_release);
                m_asyncProgressiveViewEpoch.store(0, std::memory_order_release);
                m_asyncProgressiveParamGeneration.store(0, std::memory_order_release);
            }

            writeBuffer = nullptr;
        };

        if (usesFullModelApproximation)
        {
            // Full-frame jobs (StaticFullFrameProbe / RealtimeHighQuality): acquire a dedicated
            // write buffer without reading or writing m_asyncProgressiveBuffer.  If a progressive
            // chunk was running before this probe was scheduled, the UI thread keeps a reference
            // to that partial chunk buffer.  Setting m_asyncProgressiveBuffer to the probe buffer
            // from this worker thread would cause the display to show the probe's write buffer
            // (with stale partial content) until the probe completes.
            writeBuffer = m_asyncController->acquireWriteBuffer(job.epoch);
            if (!writeBuffer)
            {
                result.cancelled = true;
                co_return result;
            }
            if (writeBuffer->image)
            {
                if (writeBuffer->image->getWidth() < job.width ||
                    writeBuffer->image->getHeight() < job.height)
                {
                    releaseProgressiveBuffer();
                    result.cancelled = true;
                    co_return result;
                }
            }
        }
        else if (!m_asyncProgressiveBufferSeeded.load(std::memory_order_acquire) ||
                 !async_rendering::isProgressiveBufferContinuable(
                   async_rendering::ProgressiveBufferState{
                     .hasImage = m_asyncProgressiveBuffer != nullptr &&
                                 m_asyncProgressiveBuffer->image != nullptr,
                     .epoch = m_asyncProgressiveEpoch.load(std::memory_order_acquire),
                     .viewEpoch = m_asyncProgressiveViewEpoch.load(std::memory_order_acquire),
                     .paramGeneration =
                       m_asyncProgressiveParamGeneration.load(std::memory_order_acquire),
                     .width = (m_asyncProgressiveBuffer && m_asyncProgressiveBuffer->image)
                                ? static_cast<uint32_t>(m_asyncProgressiveBuffer->image->getWidth())
                                : 0u,
                     .height =
                       (m_asyncProgressiveBuffer && m_asyncProgressiveBuffer->image)
                         ? static_cast<uint32_t>(m_asyncProgressiveBuffer->image->getHeight())
                         : 0u},
                   async_rendering::ProgressiveJobTarget{.epoch = job.epoch,
                                                         .viewEpoch = job.viewEpoch,
                                                         .paramGeneration = job.paramGeneration,
                                                         .width = job.width,
                                                         .height = job.height}))
        {
            result.cancelled = true;
            co_return result;
        }
        else
        {
            writeBuffer = m_asyncProgressiveBuffer;
        }

        if (cancellationRequested())
        {
            releaseProgressiveBuffer();
            result.cancelled = true;
            co_return result;
        }

        try
        {
            size_t const endLine =
              std::min(job.startLine + job.stepSize, static_cast<size_t>(job.height));

            if (cancellationRequested())
            {
                result.cancelled = true;
            }
            else
            {
                if (writeBuffer != nullptr && writeBuffer->image)
                {
                    ImageRGBA & targetCLBuffer = *writeBuffer->image;

                    auto computeToken = m_core->requestComputeToken();
                    if (!computeToken.has_value())
                    {
                        result.cancelled = true;
                    }
                    else
                    {
                        cl::Event renderEvent{};
                        bool advanced = false;

                        if (usesFullModelApproximation)
                        {
                            auto assembly = m_document ? m_document->getAssembly() : nullptr;
                            if (assembly && m_core->isRendererReady())
                            {
                                (void) m_core->tryToupdateParameter(*assembly);
                            }

                            auto settings = m_core->getResourceContext()->getRenderingSettings();
                            settings.approximation = AM_FULL_MODEL;
                            advanced = m_core->renderSceneComputeOnlyWithSettings(
                              commandQueue,
                              job.startLine,
                              endLine,
                              targetCLBuffer,
                              settings,
                              &renderEvent);
                        }
                        else
                        {
                            advanced = m_core->renderSceneComputeOnly(
                              commandQueue, job.startLine, endLine, targetCLBuffer, &renderEvent);
                        }

                        if (renderEvent())
                        {
                            advanced = waitForEventBlocking(renderEvent) && advanced;
                        }

                        if (cancellationRequested())
                        {
                            result.cancelled = true;
                        }

                        result.completedLine = advanced ? endLine : job.startLine;
                        result.completedFrame = result.completedLine >= job.height;
                        if (!advanced && usesFullModelApproximation)
                        {
                            result.cancelled = true;
                        }
                    }
                }
                else
                {
                    result.cancelled = true;
                }
            }
        }
        catch (...)
        {
            result.cancelled = true;
        }

        if (result.cancelled)
        {
            releaseProgressiveBuffer();
        }
        else if (result.completedFrame)
        {
                        m_asyncController->publishFrame(
                            writeBuffer,
                            result.frameId,
                            result.epoch,
                            result.viewEpoch,
                            result.coordinatorStamp,
                            async_rendering::FramePresentationQuality::FullQuality);
            // Only clear m_asyncProgressiveBuffer for progressive rendering (not full-frame jobs).
            // Full-frame jobs never set m_asyncProgressiveBuffer, so there is nothing to clear.
            if (!usesFullModelApproximation)
            {
                m_asyncProgressiveBuffer = nullptr;
                m_asyncProgressiveBufferSeeded.store(false, std::memory_order_release);
                m_asyncProgressiveEpoch.store(0, std::memory_order_release);
                        m_asyncProgressiveViewEpoch.store(0, std::memory_order_release);
            }
        }

        auto const endTime = std::chrono::steady_clock::now();
        result.computeDurationNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime).count());

        co_return result;
    }

    void RenderWindow::adjustProgressFromDuration(RenderWindowState & state,
                                                  uint64_t computeDurationNs)
    {
        if (computeDurationNs == 0)
        {
            return;
        }

        float const executionDurationMs =
          static_cast<float>(static_cast<double>(computeDurationNs) / 1'000'000.0);
        if (executionDurationMs <= 0.0f)
        {
            return;
        }

        auto constexpr progressiveTargetRenderTime_ms = 100.0f;
        auto constexpr tolerance_ms = 1.0f;

        if (!m_core || state.isMoving || m_core->isAnyCompilationInProgressNonBlocking())
        {
            return;
        }

        auto const image = m_core->getResultImage();
        if (!image)
        {
            return;
        }
        auto const maxHeight = static_cast<size_t>(image->getHeight());

        if (executionDurationMs > progressiveTargetRenderTime_ms + tolerance_ms)
        {
            auto const fraction = m_preComputedSdfDirty ? 0.1f : 0.5f;
            state.renderingStepSize = std::clamp(
              static_cast<size_t>(state.renderingStepSize * fraction), size_t{2}, maxHeight);
        }
        else if (executionDurationMs < progressiveTargetRenderTime_ms - tolerance_ms)
        {
            state.renderingStepSize = std::clamp(
              static_cast<size_t>(state.renderingStepSize * 1.5f + 1.0f), size_t{1}, maxHeight);
        }
    }

    void RenderWindow::renderLoadingOverlay()
    {
        ProfileFunction;

        // Show a simple loading window without requiring compute resources
        ImGuiWindowFlags const window_flags =
          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_MenuBar;
        ImGui::SetNextWindowBgAlpha(1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::Begin("Preview", &m_isVisible, window_flags);

        // Update render window size from actual content region (bypassed the normal render path)
        m_renderWindowSize_px = {
          {ImGui::GetWindowWidth(),
           ImGui::GetWindowContentRegionMax().y - ImGui::GetWindowContentRegionMin().y}};
        float constexpr minDimension = 1.0f;
        m_renderWindowSize_px.x = std::max(m_renderWindowSize_px.x, minDimension);
        m_renderWindowSize_px.y = std::max(m_renderWindowSize_px.y, minDimension);

        // Get content area dimensions for spinner positioning
        ImVec2 const contentMin = {
          ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x,
          ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMin().y};
        ImVec2 const contentMax = {
          ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x,
          ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMax().y};
        ImVec2 const windowCenter = {
          0.5f * (contentMin.x + contentMax.x),
          0.5f * (contentMin.y + contentMax.y)};

        // Fill the content area without using the render texture (avoids size mismatch flicker)
        ImGui::Dummy(ImGui::GetContentRegionAvail());

        ImGui::End();
        ImGui::PopStyleVar();

        // Show loading spinner overlay
        m_view->startAnimationMode();
        ImGuiWindowFlags const overlayFlags =
          ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
          ImGuiWindowFlags_NoNav;
        
        bool open = true;
        ImGui::SetNextWindowBgAlpha(0.0f);
        ImGui::SetNextWindowPos(windowCenter, ImGuiCond_Always, {0.5f, 0.5f});
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

        if (ImGui::Begin("ProgressIndicator", &open, overlayFlags))
        {
            // Blue color for file loading (red is used for compilation)
            ImVec4 const indicatorColor = ImVec4(0.2f, 0.6f, 1.0f, 0.8f);
            ui::loadingIndicatorCircle("loading",
                                       30,
                                       indicatorColor,
                                       ImVec4(1.0f, 1.0f, 1.0f, 0.5f),
                                       12,
                                       10.0f);
        }
        ImGui::End();
        ImGui::PopStyleVar(); // WindowBorderSize
    }

    void RenderWindow::renderBusyOverlay()
    {
        ProfileFunction;

        if (!m_core)
        {
            return;
        }

        // Show the last rendered frame (no clearing - keep existing image visible)
        auto displayImage = m_core->getResultImage();
        if (!displayImage)
        {
            return;
        }

        ImGuiWindowFlags const window_flags =
          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_MenuBar;
        ImGui::SetNextWindowBgAlpha(1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::Begin("Preview", &m_isVisible, window_flags);

        // Get content area dimensions for spinner positioning
        ImVec2 const contentMin = {
          ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x,
          ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMin().y};
        ImVec2 const contentMax = {
          ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x,
          ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMax().y};
        ImVec2 const windowCenter = {
          0.5f * (contentMin.x + contentMax.x),
          0.5f * (contentMin.y + contentMax.y)};

        // Display the last frame (not cleared - shows previous render result)
        auto const textureId = displayImage->GetTextureId();
        ImGui::Image(static_cast<ImTextureID>(static_cast<uintptr_t>(textureId)),
                     ImVec2(static_cast<float>(m_renderWindowSize_px.x),
                            static_cast<float>(m_renderWindowSize_px.y)));

        ImGui::End();
        ImGui::PopStyleVar();
        displayImage->unbind();

        // Show busy spinner overlay
        showProgressSpinner(windowCenter, "busy");
    }

    void RenderWindow::renderExistingFrame(std::shared_ptr<GLImageBuffer> const & displayImage)
    {
        ProfileFunction;

        if (!m_core)
        {
            return;
        }

        // Display the existing frame without triggering new rendering
        // This keeps the UI responsive during parameter changes
        ImGuiWindowFlags const window_flags =
          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_MenuBar;
        ImGui::SetNextWindowBgAlpha(1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::Begin("Preview", &m_isVisible, window_flags);

        // Cache window state
        m_isWindowHovered = ImGui::IsWindowHovered();
        if (m_isWindowHovered && !ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows))
        {
            ImGui::SetWindowFocus();
        }
        m_isWindowFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

        // Handle key input if focused
        if (ImGui::IsWindowFocused() && !ImGui::IsAnyItemFocused() &&
            ImGui::IsMouseHoveringRect(m_contentAreaMin, m_contentAreaMax))
        {
            handleKeyInput();
        }

        // Simple menu bar (limited functionality without compute token)
        if (ImGui::BeginMenuBar())
        {
            ImGui::EndMenuBar();
        }

        // Display the image
        auto const textureId = displayImage->GetTextureId();
        ImGui::Image(static_cast<ImTextureID>(static_cast<uintptr_t>(textureId)),
                     ImVec2(static_cast<float>(m_renderWindowSize_px.x),
                            static_cast<float>(m_renderWindowSize_px.y)));

        // Calculate window center BEFORE calling End() (while Preview is still active)
        ImVec2 const contentMin = {
          ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMin().x,
          ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMin().y};
        ImVec2 const contentMax = {
          ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x,
          ImGui::GetWindowPos().y + ImGui::GetWindowContentRegionMax().y};
        ImVec2 const windowCenter = {
          0.5f * (contentMin.x + contentMax.x),
          0.5f * (contentMin.y + contentMax.y)};

        ImGui::End();
        ImGui::PopStyleVar();
        displayImage->unbind();

        // Show the busy indicator only while no current preview render program is ready.
        // Background optimized compilation should not hide the command-stream preview.
        if (!m_core->tryIsRenderProgramReady().value_or(false))
        {
            showProgressSpinner(windowCenter, "compiling");
        }
    }

    void RenderWindow::showProgressSpinner(ImVec2 const & windowCenter,
                                           char const * label,
                                           ImVec4 const & indicatorColor)
    {
        m_view->startAnimationMode();
        ImGuiWindowFlags overlayFlags =
          ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
          ImGuiWindowFlags_NoNav;
#ifdef IMGUI_HAS_DOCK
        overlayFlags |= ImGuiWindowFlags_NoDocking;
#endif

        bool open = true;
        ImGui::SetNextWindowBgAlpha(0.0f);

        if (ImGui::Begin("ProgressIndicator", &open, overlayFlags))
        {
            ImGui::SetWindowPos({windowCenter.x - 15.f, windowCenter.y - 15.f});
            ui::loadingIndicatorCircle(label,
                                       30,
                                       indicatorColor,
                                       ImVec4(1.0f, 1.0f, 1.0f, 0.5f),
                                       12,
                                       10.0f);
        }
        ImGui::End();
    }

    bool RenderWindow::isVisible() const
    {
        return m_isVisible;
    }

    bool RenderWindow::isHovered() const
    {
        return m_isWindowHovered && isVisible();
    }

    bool RenderWindow::isFocused() const
    {
        return m_isWindowFocused && isVisible();
    }

    bool RenderWindow::isCameraMoving() const
    {
        return m_renderWindowState.isMoving;
    }

    void RenderWindow::handleKeyInput()
    {
        // Handle keyboard input - this can be extended later
        // For now, this is just a placeholder implementation
    }

    void RenderWindow::zoomIn()
    {
        m_camera.zoom(-0.1f); // Negative zoom means zoom in
        invalidateCameraView();
    }

    void RenderWindow::zoomOut()
    {
        m_camera.zoom(0.1f); // Positive zoom means zoom out
        invalidateCameraView();
    }

    void RenderWindow::resetZoom()
    {
        // Reset to a reasonable default distance
        // We need to access the private members, so let's use the centerView logic
        auto const bbox = tryFetchBoundingBox(true);
        if (!bbox.has_value() || !isBoundingBoxUsableForCentering(*bbox))
        {
            return;
        }

        applyDistanceToCamera(*bbox, activeProjectionScale());
        invalidateCameraView();
    }

    void RenderWindow::scheduleAsyncBboxUpdate(
      async_rendering::RenderTaskRequest const * coordinatorTask)
    {
        if (!m_asyncController || !m_asyncInitialized)
        {
            return;
        }

        // If a bbox job is already in flight, mark that we need another update
        if (m_asyncBboxJobInFlight.load(std::memory_order_acquire))
        {
            m_asyncBboxUpdatePending.store(true, std::memory_order_release);
            return;
        }

        // Clear pending flag since we're starting a new job
        m_asyncBboxUpdatePending.store(false, std::memory_order_release);
        m_asyncBboxJobInFlight.store(true, std::memory_order_release);

        async_rendering::RenderJob job{};
        job.type = async_rendering::RenderJobType::BoundingBoxUpdate;
        job.epoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        if (coordinatorTask != nullptr)
        {
            job.coordinatorRequestId = coordinatorTask->requestId;
            job.coordinatorStamp = coordinatorTask->stamp;
        }

        m_asyncController->enqueueJob(job);
    }

    auto RenderWindow::executeAsyncBboxUpdate(
      async_rendering::RenderJob const & job,
      async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
      -> coro::task<async_rendering::FrameResultMeta>
    {
        using namespace async_rendering;

        FrameResultMeta result{};
        result.epoch = job.epoch;
        result.jobType = job.type;
        result.cancelled = false;
        result.coordinatorRequestId = job.coordinatorRequestId;
        result.coordinatorStamp = job.coordinatorStamp;

        auto const startTime = std::chrono::steady_clock::now();

        // Check cancellation before starting
        if (cancelCheck())
        {
            result.cancelled = true;
            m_asyncBboxJobInFlight.store(false, std::memory_order_release);
            co_return result;
        }

        try
        {
            // Call the existing bbox computation - it's already OpenCL-based and thread-safe
            bool const success = m_core->updateBBox();
            if (!success)
            {
                result.cancelled = true;
            }
        }
        catch (std::exception const &)
        {
            result.cancelled = true;
        }
        catch (...)
        {
            result.cancelled = true;
        }

        auto const endTime = std::chrono::steady_clock::now();
        result.computeDurationNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime).count());

        // Clear in-flight flag
        m_asyncBboxJobInFlight.store(false, std::memory_order_release);

        // Check if another update is pending (model changed while we were computing)
        if (m_asyncBboxUpdatePending.load(std::memory_order_acquire))
        {
            // Schedule from UI thread to avoid race conditions
            // We'll do this in processAsyncResults when the result is consumed
        }

        co_return result;
    }

    auto RenderWindow::executeAsyncSdfPrecomputation(
      async_rendering::RenderJob const & job,
      async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
      -> coro::task<async_rendering::FrameResultMeta>
    {
        // NOTE: No ZoneScoped here — Tracy zones are not coroutine-safe across thread hops.
        // Keep profiling scopes inside non-suspending blocks only.

        using namespace async_rendering;

        FrameResultMeta result{};
        result.epoch = job.epoch;
        result.jobType = job.type;
        result.cancelled = false;
        result.precomputedSdfUpdated = false;
        result.coordinatorRequestId = job.coordinatorRequestId;
        result.coordinatorStamp = job.coordinatorStamp;

        auto const startTime = std::chrono::steady_clock::now();

        // Note: We intentionally don't invalidate the old SDF when cancelled.
        // This allows preview rendering to continue with the old (slightly stale) SDF
        // during rapid parameter editing, providing a much better user experience.
        // The old SDF remains valid until a new one successfully completes.

        auto const commitSdfSuccess = [this]()
        {
            auto computeToken = m_core->waitForComputeToken();
            m_core->setSdfValid(true);
            // Skip bbox recomputation when bbox is stale (parameter drag in progress).
            // The debounced recomputeStaleBoundingBox() in renderAsync() handles it
            // once the drag stops, avoiding expensive bbox work on every parameter tick.
            if (!m_core->isBoundingBoxStale())
            {
                m_core->updateBBox();
            }
        };

        // Check cancellation before starting - just return without invalidating
        if (cancelCheck && cancelCheck())
        {
            result.cancelled = true;
            co_return result;
        }

        try
        {
            // Get worker queue (or fallback to main queue)
            auto queueOwner = (m_asyncController ? m_asyncController->workerQueueShared() : nullptr);
            cl::CommandQueue const & queueRef =
              queueOwner ? *queueOwner : m_core->getComputeContext()->GetQueue();

            // Acquire compute token non-blockingly to serialize with refreshWorker().
            // refreshWorker() holds the mutex while it rebuilds CL programs and
            // resources — running precomputeSdfAsync concurrently would segfault.
            auto computeToken = m_core->requestComputeToken();
            if (!computeToken.has_value())
            {
                // refreshWorker (or another heavy operation) holds the lock.
                // Bail out — the next renderAsync cycle will reschedule.
                result.cancelled = true;
                co_return result;
            }

            // Launch async SDF precomputation (returns cl::Event). Keep the compute token until
            // the GPU event completes: the kernel reads/writes shared resource buffers and those
            // buffers must not be reallocated or rewritten by another host path while the event is
            // still running.
            cl::Event sdfEvent = m_core->precomputeSdfAsync(queueRef);

            if (!sdfEvent())
            {
                // Empty event: either SDF is already valid or preconditions failed.
                // If SDF is valid, report success so sdfDirty gets cleared.
                // Otherwise treat as cancellation.
                if (m_core->isSdfValid())
                {
                    result.precomputedSdfUpdated = true;
                }
                else
                {
                    result.cancelled = true;
                }
                co_return result;
            }

            bool const sdfCompleted = waitForEventBlocking(sdfEvent);

            // Check if cancelled during wait - don't invalidate, keep old SDF
            if (!sdfCompleted || (cancelCheck && cancelCheck()))
            {
                result.cancelled = true;
                co_return result;
            }

            // SDF completed successfully
            commitSdfSuccess();
            result.precomputedSdfUpdated = true;
        }
        catch (std::exception const & e)
        {
            if (auto logger = m_core->getSharedLogger())
            {
                logger->logError(std::string("Async SDF precomputation failed: ") + e.what());
            }
            // On exception, keep old SDF valid for preview continuity
            result.cancelled = true;
        }
        catch (...)
        {
            // On exception, keep old SDF valid for preview continuity
            result.cancelled = true;
        }

        auto const endTime = std::chrono::steady_clock::now();
        result.computeDurationNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime).count());

        co_return result;
    }

    auto RenderWindow::executeAsyncParameterUpdate(
      async_rendering::RenderJob const & job,
      async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
      -> coro::task<async_rendering::FrameResultMeta>
    {
        // NOTE: No ZoneScoped here — Tracy zones are not coroutine-safe across thread hops.

        using namespace async_rendering;

        FrameResultMeta result{};
        result.epoch = job.epoch;
        result.jobType = job.type;
        result.cancelled = false;

        auto const startTime = std::chrono::steady_clock::now();

        // Check cancellation before starting
        if (cancelCheck && cancelCheck())
        {
            result.cancelled = true;
            co_return result;
        }

        // Parameter updates are already very fast (<2ms) thanks to Phase 1
        // This handler exists for completeness and future double-buffering
        // For now, parameters are updated synchronously in Document::updateParameter()

        auto const endTime = std::chrono::steady_clock::now();
        result.computeDurationNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime).count());

        co_return result;
    }

    // ============== Async Preview Rendering ==============

    bool RenderWindow::scheduleAsyncPreviewJob(
      async_rendering::RenderTaskRequest const * coordinatorTask)
    {
        ZoneScoped;
        ZoneName("scheduleAsyncPreviewJob", strlen("scheduleAsyncPreviewJob"));

        if (!m_asyncController || !m_asyncController->isRunning())
        {
            return false;
        }

        if (coordinatorTask != nullptr &&
            !async_rendering::matches(coordinatorTask->stamp, m_renderUpdateCoordinator.latestStamp()))
        {
            return false;
        }

        // Don't schedule if a preview job is already in flight
        if (m_asyncPreviewJobInFlight.load(std::memory_order_acquire))
        {
            return false;
        }

        auto const image = m_core->getResultImage();
        if (!image)
        {
            return false;
        }

        size_t const width = static_cast<size_t>(image->getWidth());
        size_t const height = static_cast<size_t>(image->getHeight());

        if (width == 0 || height == 0)
        {
            return false;
        }

        // Initialize async resources if needed
        m_asyncController->initializeAsyncResources(*m_core->getComputeContext(), width, height);

        // Create preview job
        async_rendering::RenderJob job{};
        job.type = async_rendering::RenderJobType::LowResPreview;
        job.epoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        if (job.epoch == 0)
        {
            job.epoch = m_asyncEpochCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
            m_asyncCurrentEpoch.store(job.epoch, std::memory_order_release);
        }
        m_asyncController->setLatestEpoch(job.epoch);
        job.viewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);

        // Use low-res preview resolution
        auto const [previewWidth, previewHeight] = m_core->getLowResPreviewResolution();
        job.width = static_cast<uint32_t>(previewWidth);
        job.height = static_cast<uint32_t>(previewHeight);
        job.frameHint = ++m_asyncPreviewFrameCounter;
        job.startLine = 0;
        job.stepSize = static_cast<size_t>(previewHeight);
        job.precomputeSdf = false;
        job.enableHighQuality = false;
        job.coordinatorStamp = m_renderUpdateCoordinator.latestStamp();
        if (coordinatorTask != nullptr)
        {
            job.coordinatorRequestId = coordinatorTask->requestId;
            job.coordinatorStamp = coordinatorTask->stamp;
        }

        // Track preview job state
        m_asyncPreviewEpoch.store(job.epoch, std::memory_order_release);
        m_asyncPreviewJobInFlight.store(true, std::memory_order_release);
        m_asyncPreviewEnqueueTime = std::chrono::steady_clock::now();

        m_asyncController->enqueueJob(job);

        ZoneText("PreviewJobEnqueued", 18);
        return true;
    }

    auto RenderWindow::executeAsyncPreviewJob(
      async_rendering::RenderJob const & job,
      async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
      -> coro::task<async_rendering::FrameResultMeta>
    {
        // NOTE: No ZoneScoped here — Tracy zones are not coroutine-safe across thread hops.
#ifdef TRACY_ENABLE
        tracy::SetThreadName("AsyncPreviewWorker");
#endif

        using namespace async_rendering;

        auto queueOwner = (m_asyncController ? m_asyncController->workerQueueShared() : nullptr);
        auto const & commandQueue =
          queueOwner ? *queueOwner : m_core->getComputeContext()->GetQueue();

        FrameResultMeta result{};
        result.frameId = job.frameHint;
        result.epoch = job.epoch;
        result.viewEpoch = job.viewEpoch;
        result.jobType = job.type;
        result.width = job.width;
        result.height = job.height;
        result.coordinatorRequestId = job.coordinatorRequestId;
        result.coordinatorStamp = job.coordinatorStamp;

        // Note: We do NOT cancel preview jobs based on epoch changes.
        // This ensures smooth visual feedback during camera movement.
        // We only check for shutdown requests.
        auto const shutdownRequested = [&]() -> bool {
            return cancelCheck && cancelCheck() && 
                   m_asyncController && !m_asyncController->isRunning();
        };

        auto const startTime = std::chrono::steady_clock::now();
        uint64_t previewParamGeneration = 0u;

        // Perform the async preview render using the low-res preview infrastructure.
        // When the precomputed SDF is unavailable (e.g. parameter edits invalidated it),
        // fall back to a low-resolution full-model render instead of producing no
        // feedback frame at all.
        {
            ZoneScopedN("RenderLowResPreviewAsync");
            auto computeToken = m_core->waitForComputeToken();

            // Push latest parameters so the preview reflects the current assembly state.
            if (auto assembly = m_document ? m_document->getAssembly() : nullptr;
                assembly && m_core->isRendererReady())
            {
                (void) m_core->tryToupdateParameter(*assembly);
            }
            previewParamGeneration = m_core->getParameterGeneration();

            // Use the non-blocking async preview render
            // This renders at low resolution and returns a cl::Event for completion tracking
            auto lowResImage = m_core->getLowResPreviewImage();
            if (!lowResImage)
            {
                result.cancelled = true;
                m_asyncPreviewJobInFlight.store(false, std::memory_order_release);
                co_return result;
            }

                        auto const launch =
                            launchAsyncPreviewRender(*m_core, commandQueue, *lowResImage);
                        bool const producedDistanceInit = launch.producedDistanceInit;
                        cl::Event renderEvent = launch.event;

            if (!renderEvent())
            {
                // Empty event means precondition failed (e.g., program not valid)
                result.cancelled = true;
                m_asyncPreviewJobInFlight.store(false, std::memory_order_release);
                co_return result;
            }

            bool const eventCompleted = waitForEventBlocking(renderEvent);
            if (!eventCompleted)
            {
                result.cancelled = true;
                m_asyncPreviewJobInFlight.store(false, std::memory_order_release);
                co_return result;
            }

            // Only check for shutdown, not epoch-based cancellation
            if (shutdownRequested())
            {
                result.cancelled = true;
                m_asyncPreviewJobInFlight.store(false, std::memory_order_release);
                co_return result;
            }

            // Finish the queue to ensure all work is complete before UI thread reads the buffer.
            commandQueue.finish();

            // Mark distance init buffer as valid only when the preview actually populated it.
            if (producedDistanceInit)
            {
                m_core->setDistanceInitBufferValid();
            }

            // NOTE: We intentionally do NOT resample here because resample writes to
            // m_resultImage which is a GL-interop buffer. GL operations must happen
            // on the UI thread with the GL context. The resample will be done in
            // processAsyncPreviewResults() on the UI thread.
        }

        auto const endTime = std::chrono::steady_clock::now();
        result.computeDurationNs = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(endTime - startTime).count());
        result.completedFrame = true;

        // Store result metadata for processing
        PreviewResultMeta previewMeta{};
        previewMeta.frameId = job.frameHint;
        previewMeta.epoch = job.epoch;
        previewMeta.viewEpoch = job.viewEpoch;
        previewMeta.paramGeneration = previewParamGeneration;
        previewMeta.latencyNs = result.computeDurationNs;
        previewMeta.cancelled = false;
        previewMeta.sdfWasValid = m_core->isSdfValid();
        previewMeta.quality = async_rendering::FramePresentationQuality::Preview;
        previewMeta.source = async_rendering::FramePresentationSource::LowResolutionPreview;
        previewMeta.coordinatorRequestId = job.coordinatorRequestId;
        previewMeta.coordinatorStamp = job.coordinatorStamp;

        m_asyncPreviewJobInFlight.store(false, std::memory_order_release);
        // Note: Don't set m_asyncPreviewFrameId here - it's set in processAsyncPreviewResults
        // after the frame is actually displayed on the UI thread.

        // Store the result for UI thread polling
        m_asyncController->setLatestPreviewResult(previewMeta);

        co_return result;
    }

    void RenderWindow::recordLowResPreview(async_rendering::RenderStamp const & stamp,
                                           uint64_t const epoch,
                                           uint64_t const viewEpoch,
                                           uint64_t const paramGeneration)
    {
        auto const image = m_core ? m_core->getResultImage() : SharedGLImageBuffer{};
        if (!image || image->getWidth() <= 0 || image->getHeight() <= 0)
        {
            m_hasLowResPreview = false;
            return;
        }

        m_lastLowResPreviewStamp = stamp;
        m_lastLowResPreviewParamGeneration = paramGeneration;
        m_lastLowResPreviewWidth = static_cast<uint32_t>(image->getWidth());
        m_lastLowResPreviewHeight = static_cast<uint32_t>(image->getHeight());
        m_hasLowResPreview = true;
        m_lastLowResPreviewEpoch.store(epoch, std::memory_order_release);
        m_lastLowResPreviewViewEpoch.store(viewEpoch, std::memory_order_release);
    }

    void RenderWindow::processAsyncPreviewResults()
    {
        ZoneScopedN("ProcessAsyncPreviewResults");

        if (!m_asyncController)
        {
            return;
        }

        // Try to consume a completed preview result
        auto result = m_asyncController->tryConsumePreviewResult();
        if (!result.has_value())
        {
            return;
        }

        auto const & meta = result.value();

        auto presentedFrame = m_renderUpdateCoordinator.presentedFrame();
        if (!presentedFrame.has_value())
        {
            if (auto mirroredFront = m_asyncController->mirroredFrontPresentationBuffer();
                mirroredFront.has_value())
            {
                presentedFrame = async_rendering::PresentedFrame{
                  .frameId = mirroredFront->frameId,
                  .stamp = mirroredFront->stamp,
                  .quality = mirroredFront->quality,
                  .source = async_rendering::FramePresentationSource::ProgressiveHighQuality,
                  .completedFrame = mirroredFront->quality ==
                                    async_rendering::FramePresentationQuality::FullQuality};
                m_renderUpdateCoordinator.seedPresentedFrame(*presentedFrame);
            }
        }

        auto const requiredPresentationStamp = m_renderUpdateCoordinator.latestStamp();

                bool const cameraLowResInteraction =
                    m_renderUpdateCoordinator.interactionState() ==
                        async_rendering::RenderInteractionState::CameraInteracting &&
                    !isRealtimeRaymarchInteractionActive();

                auto const acceptance = async_rendering::evaluatePreviewResultAcceptance(
          meta,
          async_rendering::PreviewResultAcceptanceContext{
            .requiredStamp = requiredPresentationStamp,
            .presentedFrame = presentedFrame,
            .currentEpoch = m_asyncCurrentEpoch.load(std::memory_order_acquire),
            .currentViewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire),
            .lastPresentedPreviewFrameId =
              m_asyncPreviewFrameId.load(std::memory_order_acquire),
                        .realtimeRaymarchInteractionActive = isRealtimeRaymarchInteractionActive() ||
                                                                                                m_asyncRealtimeJobInFlight.load(
                                                                                                    std::memory_order_acquire),
                        .allowStaleViewDuringCameraInteraction = cameraLowResInteraction});

        if (!acceptance.accepted())
        {
            ZoneText("PreviewRejectedByPolicy", 23);
            if (auto logger = m_core->getSharedLogger())
            {
                logger->logInfo(std::string("[Preview] Rejected: ") +
                                async_rendering::previewResultRejectionReasonName(
                                  acceptance.rejectionReason));
            }
            m_streamingFrameConsumed.store(true, std::memory_order_release);
            auto rejectedMeta = meta;
            rejectedMeta.cancelled = acceptance.shouldCompleteAsCancelled();
            completeCoordinatorPreviewTask(rejectedMeta);
            return;
        }

        ZoneText("PreviewResultConsumed", 21);

        // The async preview render wrote to m_lowResPreviewImage.
        // Now we need to resample to m_resultImage and sync the GL texture.
        // These operations must happen on the UI thread with the GL context.
        auto lowResImage = m_core->getLowResPreviewImage();
        auto resultImage = m_core->getResultImage();
        auto renderProgram = m_core->tryGetBestRenderProgram().value_or(SharedRenderProgram{});
        bool scheduleAdaptivePreview = false;

        if (!lowResImage || !resultImage || !renderProgram)
        {
            if (auto logger = m_core->getSharedLogger())
            {
                logger->logInfo("[Preview] Presentation failed: render resources are unavailable");
            }
            m_streamingFrameConsumed.store(true, std::memory_order_release);
            m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
            m_lowResFeedbackPending.store(true, std::memory_order_release);
            auto rejectedMeta = meta;
            rejectedMeta.cancelled = true;
            completeCoordinatorPreviewTask(rejectedMeta);
            return;
        }

        if (auto logger = m_core->getSharedLogger()) {
            logger->logInfo(std::string("[Preview] Result Consumed, Latency ") + std::to_string(meta.latencyNs / 1000000) + "ms. Resampling!");
        }

        if (lowResImage && resultImage && renderProgram)
        {
            // Sync GL before CL operations (matches sync renderLowResPreview pattern)
            glFinish();

            // Resample from low-res to full-res result image
            renderProgram->resample(*lowResImage, *resultImage, 0, resultImage->getHeight());

            // Mark content as dirty so bind() will transfer pixels in readpixel mode
            resultImage->invalidateContent();

            // Sync the CL buffer to the GL texture
            resultImage->bind();
            resultImage->unbind();
            recordLowResPreview(
              meta.coordinatorStamp, meta.epoch, meta.viewEpoch, meta.paramGeneration);

            auto const previewPresentationStamp = acceptance.presentAsRequiredStamp
                                                    ? requiredPresentationStamp
                                                    : meta.coordinatorStamp;
            [[maybe_unused]] bool const presented = m_renderUpdateCoordinator.presentCandidate(
              async_rendering::FramePresentationCandidate{.frameId = meta.frameId,
                                                          .stamp = previewPresentationStamp,
                                                          .quality = meta.quality,
                                                          .source = meta.source,
                                                          .completedFrame = true},
              requiredPresentationStamp);

            // Update the last displayed frame ID for ordering
            m_asyncPreviewFrameId.store(meta.frameId, std::memory_order_release);

            if (!m_streamingPreviewActive.load(std::memory_order_acquire) &&
                !m_streamingJobInFlight.load(std::memory_order_acquire) && meta.latencyNs > 0)
            {
                float const executionDurationMs =
                  static_cast<float>(static_cast<double>(meta.latencyNs) / 1'000'000.0);
                if (executionDurationMs > 0.0f)
                {
                    auto & state = m_renderWindowState;
                    float const previousQuality = state.renderQualityWhileMoving;
                    state.renderQualityWhileMoving = async_rendering::adaptInteractivePreviewQuality(
                      previousQuality,
                      kAdaptivePreviewTargetFrameTimeMs,
                      executionDurationMs,
                      kAdaptivePreviewMinQuality,
                      state.renderQuality);

                    int const newWidth = static_cast<int>(std::clamp(
                      m_renderWindowSize_px.x * state.renderQualityWhileMoving,
                      kAdaptivePreviewMinDimension,
                      kAdaptivePreviewMaxDimension));
                    int const newHeight = static_cast<int>(std::clamp(
                      m_renderWindowSize_px.y * state.renderQualityWhileMoving,
                      kAdaptivePreviewMinDimension,
                      kAdaptivePreviewMaxDimension));

                    auto const [currentWidth, currentHeight] =
                      m_core->getLowResPreviewResolution();
                    if (currentWidth > 0 && currentHeight > 0)
                    {
                        float const widthChangePercent =
                          std::abs(newWidth - static_cast<int>(currentWidth)) /
                          static_cast<float>(currentWidth) * 100.0f;
                        float const heightChangePercent =
                          std::abs(newHeight - static_cast<int>(currentHeight)) /
                          static_cast<float>(currentHeight) * 100.0f;

                        if (widthChangePercent >= kAdaptivePreviewResizeThresholdPercent ||
                            heightChangePercent >= kAdaptivePreviewResizeThresholdPercent)
                        {
                            if (m_core->setLowResPreviewResolution(
                                  static_cast<size_t>(newWidth), static_cast<size_t>(newHeight)))
                            {
                                scheduleAdaptivePreview = true;
                            }
                        }
                    }
                }
            }
        }

        // Signal the streaming worker that it is safe to render the next frame
        // into lowResImage — the resample has completed.
        m_streamingFrameConsumed.store(true, std::memory_order_release);

        // Clear low-res feedback pending flag since we now have fresh content
        m_lowResFeedbackPending.store(false, std::memory_order_release);
        m_lastLowResRenderTime = std::chrono::system_clock::now();
        auto presentedMeta = meta;
        if (acceptance.presentAsRequiredStamp)
        {
            presentedMeta.coordinatorStamp = requiredPresentationStamp;
            presentedMeta.viewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);
        }
        completeCoordinatorPreviewTask(presentedMeta);
        if (auto logger = m_core->getSharedLogger()) {
            logger->logInfo("[Preview] Task Complete triggered!");
        }

        if (scheduleAdaptivePreview)
        {
            m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
            m_lowResFeedbackPending.store(true, std::memory_order_release);
        }
    }

    void RenderWindow::startStreamingPreview()
    {
        if (m_core)
        {
            auto const image = m_core->getResultImage();
            if (image && image->getWidth() > 0 && image->getHeight() > 0)
            {
                auto const width = static_cast<uint32_t>(image->getWidth());
                auto const height = static_cast<uint32_t>(image->getHeight());
                queueRenderDecision(m_renderUpdateCoordinator.configureViewport(width, height));

                if (m_asyncJobInFlight.load(std::memory_order_acquire))
                {
                    return;
                }
            }
        }

        m_streamingPreviewActive.store(true, std::memory_order_release);

        // (Re-)schedule the streaming job if none is currently running.
        // This handles both first start and restart after the loop exited
        // (e.g. GPU timeout or transient error).
        if (!m_streamingJobInFlight.load(std::memory_order_acquire) &&
            !m_asyncPreviewJobInFlight.load(std::memory_order_acquire))
        {
            scheduleStreamingPreviewJob();
        }
    }

    void RenderWindow::stopStreamingPreview()
    {
        finishParameterInteraction();
    }

    void RenderWindow::finishParameterInteraction()
    {
        if (m_neutralBackendActive)
        {
            m_neutralParameterInteractionPolicy.reset();
        }
        m_streamingPreviewActive.store(false, std::memory_order_release);
        m_streamingFrameConsumed.store(true, std::memory_order_release);
        if (m_renderUpdateCoordinator.interactionState() ==
            async_rendering::RenderInteractionState::ParameterInteracting)
        {
            queueRenderDecision(m_renderUpdateCoordinator.notifyParameterInteractionEnded());
        }
    }

    void RenderWindow::cancelAllAsyncWork()
    {
        stopStreamingPreview();
        notifyAsyncEpochIncrement();
        m_neutralRenderScheduler.requestCancellationForAll();

        // Wait for in-flight jobs to finish before returning.
        // This is called from the UI thread before refreshWorker() starts
        // rebuilding CL programs — a running coroutine would segfault.
        auto constexpr maxWait = std::chrono::milliseconds(500);
        auto const start = std::chrono::steady_clock::now();
        while (m_streamingJobInFlight.load(std::memory_order_acquire) ||
               m_asyncSdfJobInFlight.load(std::memory_order_acquire))
        {
            if (std::chrono::steady_clock::now() - start > maxWait)
            {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    bool RenderWindow::isStreamingPreviewActive() const
    {
        return m_streamingPreviewActive.load(std::memory_order_acquire);
    }

    async_rendering::RealtimeRaymarchMode RenderWindow::realtimeRaymarchMode() const noexcept
    {
        return m_renderUpdateCoordinator.realtimeConfig().mode;
    }

    bool RenderWindow::isRealtimeActive() const noexcept
    {
        return m_renderUpdateCoordinator.isRealtimeSchedulingActive();
    }

    bool RenderWindow::isNeutralBackendActive() const noexcept
    {
        return m_neutralBackendActive;
    }

    void RenderWindow::processNeutralCameraInput(ImVec2 const & contentMin,
                                                 ImVec2 const & contentMax)
    {
        bool const cameraDragActive = m_cameraDragButton >= 0;
        if ((!m_isWindowHovered && !cameraDragActive) ||
            (ImGui::IsAnyItemActive() && !cameraDragActive))
        {
            return;
        }

        auto & io = ImGui::GetIO();
        io.MouseDragThreshold = 1.0f;
        auto const mousePos = io.MousePos;
        bool const contentHovered = ImGui::IsMouseHoveringRect(contentMin, contentMax);

        if (m_shortcutManager && contentHovered)
        {
            m_shortcutManager->processInput(ShortcutContext::RenderWindow);
        }

        if (m_cameraDragButton >= 0 && m_camera.mouseMotionHandler(mousePos.x, mousePos.y))
        {
            invalidateCameraView();
        }

        if (m_cameraDragButton >= 0)
        {
            if (!ImGui::IsMouseDown(m_cameraDragButton))
            {
                m_camera.mouseInputHandler(m_cameraDragButton, -1, mousePos.x, mousePos.y);
                m_cameraDragButton = -1;
            }
        }
        else if (contentHovered)
        {
            for (int const button : {ImGuiMouseButton_Left,
                                     ImGuiMouseButton_Right,
                                     ImGuiMouseButton_Middle})
            {
                if (ImGui::IsMouseClicked(button))
                {
                    m_cameraDragButton = button;
                    m_camera.mouseInputHandler(button, 0, mousePos.x, mousePos.y);
                    break;
                }
            }
        }
        else if (!ImGui::IsAnyMouseDown())
        {
            m_camera.mouseInputHandler(ImGuiMouseButton_Left, -1, mousePos.x, mousePos.y);
        }
    }

    void RenderWindow::refreshStreamingParameterInteraction()
    {
        if (m_neutralBackendActive)
        {
            invalidateViewDueToParameterChange();
            return;
        }

        if (m_core)
        {
            m_core->setSdfValid(false);
            m_core->markBoundingBoxStale();
        }

        m_dirty = true;
        m_preComputedSdfDirty.store(true, std::memory_order_release);
        m_parameterDirty.store(true, std::memory_order_release);
        m_modelModifiedSinceLastCenter = true;
        m_lastParameterChangeTime = std::chrono::steady_clock::now();
    }

    bool RenderWindow::scheduleStreamingPreviewJob(
      async_rendering::RenderTaskRequest const * coordinatorTask)
    {
        if (!m_asyncController || !m_asyncController->isRunning())
        {
            return false;
        }

        auto lowResImage = m_core->getLowResPreviewImage();
        if (!lowResImage)
        {
            return false;
        }

        size_t const width = lowResImage->getCapacityWidth();
        size_t const height = lowResImage->getCapacityHeight();
        if (width == 0 || height == 0)
        {
            return false;
        }

        m_asyncController->initializeAsyncResources(*m_core->getComputeContext(), width, height);

        async_rendering::RenderJob job{};
        job.type = async_rendering::RenderJobType::StreamingPreview;
        job.epoch = m_asyncCurrentEpoch.load(std::memory_order_acquire);
        if (job.epoch == 0)
        {
            job.epoch = m_asyncEpochCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
            m_asyncCurrentEpoch.store(job.epoch, std::memory_order_release);
        }
        m_asyncController->setLatestEpoch(job.epoch);
        job.viewEpoch = m_asyncViewEpoch.load(std::memory_order_acquire);

        auto const [previewWidth, previewHeight] = m_core->getLowResPreviewResolution();
        job.width = static_cast<uint32_t>(previewWidth);
        job.height = static_cast<uint32_t>(previewHeight);
        job.frameHint = ++m_asyncPreviewFrameCounter;
        job.startLine = 0;
        job.stepSize = static_cast<size_t>(previewHeight);
        job.precomputeSdf = false;
        job.enableHighQuality = false;
        job.coordinatorStamp = m_renderUpdateCoordinator.latestStamp();
        if (coordinatorTask != nullptr)
        {
            job.coordinatorRequestId = coordinatorTask->requestId;
            job.coordinatorStamp = coordinatorTask->stamp;
        }

        m_streamingJobInFlight.store(true, std::memory_order_release);
        m_asyncPreviewJobInFlight.store(true, std::memory_order_release);

        m_asyncController->enqueueJob(job);
        return true;
    }

    auto RenderWindow::executeStreamingPreviewJob(
      async_rendering::RenderJob const & job,
      async_rendering::AsyncRenderController::CancelCheck const & cancelCheck)
      -> coro::task<async_rendering::FrameResultMeta>
    {
#ifdef TRACY_ENABLE
        tracy::SetThreadName("StreamingPreviewWorker");
#endif
        using namespace async_rendering;

        auto queueOwner = (m_asyncController ? m_asyncController->workerQueueShared() : nullptr);
        auto const & commandQueue =
          queueOwner ? *queueOwner : m_core->getComputeContext()->GetQueue();

        FrameResultMeta result{};
        result.epoch = job.epoch;
        result.viewEpoch = job.viewEpoch;
        result.jobType = job.type;
        result.width = job.width;
        result.height = job.height;
        result.coordinatorRequestId = job.coordinatorRequestId;
        result.coordinatorStamp = job.coordinatorStamp;

        auto const shouldStop = [&]() -> bool {
            return !m_streamingPreviewActive.load(std::memory_order_acquire) ||
                   (cancelCheck && cancelCheck()) ||
                   (m_asyncController && !m_asyncController->isRunning()) ||
                   !m_core->tryIsRenderProgramReady().value_or(false);
        };

        auto lowResImage = m_core->getLowResPreviewImage();
        if (!lowResImage)
        {
            result.cancelled = true;
            m_streamingJobInFlight.store(false, std::memory_order_release);
            m_asyncPreviewJobInFlight.store(false, std::memory_order_release);
            co_return result;
        }

        // Get assembly for parameter pushing
        auto assembly = m_document ? m_document->getAssembly() : nullptr;

        uint64_t frameCounter = job.frameHint;
        int consecutiveFailures = 0;
        constexpr int kMaxConsecutiveFailures = 3;

        // Streaming loop: push params → render → publish → repeat
        while (!shouldStop())
        {
            // Wait for the UI thread to finish resampling the previous frame
            // from lowResImage before we overwrite it with the next render.
            {
                auto constexpr handshakeTimeout = std::chrono::milliseconds(200);
                auto const waitStart = std::chrono::steady_clock::now();
                while (!m_streamingFrameConsumed.load(std::memory_order_acquire))
                {
                    if (shouldStop())
                    {
                        break;
                    }
                    if (std::chrono::steady_clock::now() - waitStart > handshakeTimeout)
                    {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
            }

            // If the UI thread has not finished resampling yet, we must NOT
            // render into lowResImage — doing so would race with resample().
            // Skip this iteration and retry; the loop condition handles exit.
            if (!m_streamingFrameConsumed.load(std::memory_order_acquire))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }

            // Mark the frame as in-progress so the UI thread won't
            // resample lowResImage while we're writing to it.
            m_streamingFrameConsumed.store(false, std::memory_order_release);

            auto const iterStart = std::chrono::steady_clock::now();

            auto computeToken = m_core->requestComputeToken();
            if (!computeToken.has_value())
            {
                m_streamingFrameConsumed.store(true, std::memory_order_release);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }

            // Push latest Assembly parameter values to GPU.
            // Skip when the renderer is not ready (compilation in progress) —
            // refreshWorker modifies the Assembly without a dedicated lock,
            // so iterating it here would race with that modification.
            if (assembly && m_core->isRendererReady())
            {
                (void) m_core->tryToupdateParameter(*assembly);
            }
            auto const previewParamGeneration = m_core->getParameterGeneration();

                        auto const launch =
                            launchAsyncPreviewRender(*m_core, commandQueue, *lowResImage);
                        bool const producedDistanceInit = launch.producedDistanceInit;
                        cl::Event renderEvent = launch.event;

            if (!renderEvent())
            {
                // Precondition failed — program not valid or similar.
                // Retry a few times in case compilation is finishing.
                m_streamingFrameConsumed.store(true, std::memory_order_release);
                ++consecutiveFailures;
                if (consecutiveFailures >= kMaxConsecutiveFailures)
                {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            bool const eventCompleted = waitForEventBlocking(renderEvent);

            if (!eventCompleted)
            {
                m_streamingFrameConsumed.store(true, std::memory_order_release);
                ++consecutiveFailures;
                if (consecutiveFailures >= kMaxConsecutiveFailures)
                {
                    break;
                }
                continue;
            }

            consecutiveFailures = 0;
            commandQueue.finish();
            if (producedDistanceInit)
            {
                m_core->setDistanceInitBufferValid();
            }

            // Publish frame for UI thread consumption
            ++frameCounter;
            PreviewResultMeta previewMeta{};
            previewMeta.frameId = frameCounter;
            previewMeta.epoch = job.epoch;
            previewMeta.viewEpoch = job.viewEpoch;
            previewMeta.paramGeneration = previewParamGeneration;
            previewMeta.cancelled = false;
            previewMeta.sdfWasValid = m_core->isSdfValid();
            previewMeta.quality = async_rendering::FramePresentationQuality::Preview;
            previewMeta.source = async_rendering::FramePresentationSource::StreamingPreview;
            previewMeta.coordinatorRequestId = job.coordinatorRequestId;
            previewMeta.coordinatorStamp = job.coordinatorStamp;

            auto const iterEnd = std::chrono::steady_clock::now();
            previewMeta.latencyNs = static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(iterEnd - iterStart).count());

            m_asyncController->setLatestPreviewResult(previewMeta);
        }

        // Ensure the consumed flag is set so the UI thread or the next
        // scheduling cycle does not stay blocked.
        m_streamingFrameConsumed.store(true, std::memory_order_release);

        // Update the frame counter so future one-shot previews don't collide
        m_asyncPreviewFrameCounter = frameCounter;

        result.frameId = frameCounter;
        result.completedFrame = true;

        m_streamingJobInFlight.store(false, std::memory_order_release);
        m_asyncPreviewJobInFlight.store(false, std::memory_order_release);

        co_return result;
    }

}
