#include "RenderWindow.h"

#include "../ConfigManager.h"
#include "../Document.h"
#include "ShortcutManager.h"
#include "render/WebGPUFramePresenter.h"
#include "render/AdaptivePreviewQuality.h"
#include "compute/ComputeRendererFactory.h"
#include "imgui.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#if defined(__EMSCRIPTEN__)
#include <iomanip>
#include <iostream>
#endif
#include <numbers>
#include <string>
#include <utility>

namespace gladius::ui
{
    namespace
    {
        constexpr std::uint32_t MAX_BOUNDS_STALE_RETRIES = 8u;
        constexpr std::size_t kInitialProgressiveStepSize = 8u;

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

        [[nodiscard]] bool isRenderableBoundingBox(std::optional<BoundingBox> const & boundingBox)
        {
            if (!boundingBox.has_value())
            {
                return false;
            }

            auto const & box = *boundingBox;
            return std::isfinite(box.min.x) && std::isfinite(box.min.y) &&
                   std::isfinite(box.min.z) && std::isfinite(box.max.x) &&
                   std::isfinite(box.max.y) && std::isfinite(box.max.z) &&
                   box.max.x > box.min.x && box.max.y > box.min.y && box.max.z > box.min.z;
        }

#if defined(__EMSCRIPTEN__)
        [[nodiscard]] std::uint64_t hashText(std::string const & text) noexcept
        {
            std::uint64_t hash = 1469598103934665603ull;
            for (auto const character : text)
            {
                hash ^= static_cast<unsigned char>(character);
                hash *= 1099511628211ull;
            }
            return hash;
        }

        [[nodiscard]] std::string compactShaderSnippet(std::string const & shader,
                                                        bool const suffix)
        {
            constexpr std::size_t snippetLength = 120u;
            auto const start = suffix && shader.size() > snippetLength ? shader.size() - snippetLength : 0u;
            auto snippet = shader.substr(start, snippetLength);
            for (auto & character : snippet)
            {
                if (character == '\n' || character == '\r')
                {
                    character = ' ';
                }
            }
            return snippet;
        }

        void logNeutralSceneDiagnostics(compute::RenderSceneSnapshot const & snapshot,
                                        std::string const & materializationError)
        {
            std::cerr << "[WebGPU] scene materialization generation=" << snapshot.sceneGeneration
                      << " valid=" << (snapshot.isValid() ? "true" : "false")
                      << " evaluatorBytes=" << snapshot.analyticEvaluatorWgsl.size()
                      << " evaluatorHash=0x" << std::hex
                      << hashText(snapshot.analyticEvaluatorWgsl) << std::dec << '\n';
            if (!materializationError.empty())
            {
                std::cerr << "[WebGPU] scene materialization error: " << materializationError << '\n';
            }
            if (!snapshot.analyticEvaluatorWgsl.empty())
            {
                std::cerr << "[WebGPU] evaluator prefix=\""
                          << compactShaderSnippet(snapshot.analyticEvaluatorWgsl, false)
                          << "\" suffix=\""
                          << compactShaderSnippet(snapshot.analyticEvaluatorWgsl, true) << "\"\n";
            }

            std::cerr << "[WebGPU] parameters(" << snapshot.parameterValues.size() << ")=";
            for (std::size_t index = 0u; index < snapshot.parameterValues.size(); ++index)
            {
                std::cerr << ' ' << index << ':' << std::setprecision(9)
                          << snapshot.parameterValues[index];
            }
            std::cerr << '\n';

            auto const logPayloadTable = [](char const * const name, auto const & table)
            {
                std::cerr << "[WebGPU] " << name << " slots=" << table.size() << " payloads=";
                for (std::size_t index = 0u; index < table.size(); ++index)
                {
                    if (!table[index].data.empty())
                    {
                        std::cerr << ' ' << index << ':' << table[index].data.size();
                    }
                }
                std::cerr << '\n';
            };
            logPayloadTable("mesh", snapshot.meshResources);
            logPayloadTable("beam", snapshot.beamLatticeResources);
            logPayloadTable("image", snapshot.imageResources);
        }
#else
        void logNeutralSceneDiagnostics(compute::RenderSceneSnapshot const &,
                                        std::string const &)
        {
        }
#endif
    }

    void RenderWindow::initialize(ComputeCore * core,
                                  GLView * view,
                                  std::shared_ptr<ShortcutManager> shortcutManager,
                                  gladius::ConfigManager * configManager,
                                  compute::IBackendRuntime * runtime)
    {
        m_core = core;
        m_view = view;
        m_shortcutManager = std::move(shortcutManager);
        m_configManager = configManager;
        setBackendRuntime(runtime);
        m_neutralBackendActive = runtime != nullptr &&
                                 runtime->getBackendKind() == compute::ComputeBackendKind::WebGPU;
        if (m_configManager != nullptr)
        {
            m_permanentCenteringEnabled =
              m_configManager->getValue<bool>("renderWindow", "permanentCenteringEnabled", false);
            m_precomputedSdfAccelerationEnabled = m_configManager->getValue<bool>(
              "renderWindow", "precomputedSdfAccelerationEnabled", true);
        }
        setRenderQuality(m_neutralRenderSettings.quality);
        m_renderUpdateCoordinator.configureRealtime(loadRealtimeRaymarchConfig());
        m_qualityTierSelection = loadQualityTierSelection();
        // The layout pass may already have resolved a tier from an empty selection, so re-derive
        // once the stored or query override is known.
        (void) refreshQualityTier(getActiveRenderBackendSession());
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
        if (m_neutralInterimBoundsSubmission)
        {
            m_neutralInterimBoundsSubmission->requestCancellation();
            m_neutralInterimBoundsSubmission->wait();
            m_neutralInterimBoundsSubmission.reset();
        }
        m_neutralModelBounds.reset();
        m_neutralBoundsErrorBound.reset();
        m_neutralBoundsFreshness = {};
        m_neutralBoundsFailed = false;
        m_neutralBoundsStaleRetries = 0u;
        m_neutralInterimModelBounds.reset();
        m_neutralInterimBoundsFreshness = {};
        m_neutralInterimBoundsErrorBound = 0.f;
        m_neutralInterimBoundsFailed = false;
        m_neutralSliceHeightInitialized = false;
        m_lastNeutralDiagnosticSceneGeneration = 0u;
        m_runtime = runtime;
        m_runtimeRenderBackendSession = runtime != nullptr ? runtime->getRenderBackendSession() : nullptr;
        m_renderBackendSession.reset();
        m_neutralFramePresenter.reset();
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
        if (m_neutralInterimBoundsSubmission)
        {
            m_neutralInterimBoundsSubmission->requestCancellation();
            m_neutralInterimBoundsSubmission.reset();
        }
        m_neutralModelBounds.reset();
        m_neutralBoundsErrorBound.reset();
        m_neutralBoundsFreshness = {};
        m_neutralBoundsFailed = false;
        m_neutralBoundsStaleRetries = 0u;
        m_neutralInterimModelBounds.reset();
        m_neutralInterimBoundsFreshness = {};
        m_neutralInterimBoundsErrorBound = 0.f;
        m_neutralInterimBoundsFailed = false;
        m_neutralSliceHeightInitialized = false;
        m_lastNeutralDiagnosticSceneGeneration = 0u;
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

    void RenderWindow::setExportState(ExportState const * exportState)
    {
        m_exportState = exportState;
    }

    compute::RenderBackendSession * RenderWindow::getActiveRenderBackendSession() noexcept
    {
        return m_runtimeRenderBackendSession != nullptr ? m_runtimeRenderBackendSession
                                                        : m_renderBackendSession.get();
    }

    /**
     * @brief Runs one cheap coarse probe per model generation so camera framing is not blocked.
     *
     * The authoritative probe over the full build volume is what decides clipping and the prebaked
     * SDF, and on a phone it can take seconds. Until it lands there is no box at all, so the view
     * stays uncentered and the preview stays unframed. A 64^3 probe costs ~1/64th of the samples
     * and ~1/4096th of the post-pass cells, which is enough to place the camera without pretending
     * the answer is authoritative.
     */
    void RenderWindow::updateInterimModelBounds(compute::IBoundsService & boundsService,
                                                compute::RenderFreshnessStamp const & freshness)
    {
        if (m_neutralInterimModelBounds.has_value() &&
            m_neutralInterimBoundsFreshness.hasSameModelGeneration(freshness))
        {
            return;
        }
        if (m_neutralInterimBoundsFailed || m_neutralModelBounds.has_value())
        {
            // The authoritative box supersedes the approximation: drop the cheap probe so it cannot
            // keep competing with it for queue time.
            if (m_neutralInterimBoundsSubmission)
            {
                m_neutralInterimBoundsSubmission->requestCancellation();
                m_neutralInterimBoundsSubmission.reset();
            }
            return;
        }

        if (m_neutralInterimBoundsSubmission)
        {
            m_neutralInterimBoundsSubmission->progress();
            if (m_neutralInterimBoundsSubmission->getStatus() ==
                compute::BoundsSubmissionStatus::Pending)
            {
                return;
            }

            auto result = m_neutralInterimBoundsSubmission->takeResult();
            m_neutralInterimBoundsSubmission.reset();
            if (result.has_value() && result->isUsableApproximation() &&
                result->freshness.hasSameModelGeneration(freshness))
            {
                m_neutralInterimModelBounds = result->modelBounds;
                m_neutralInterimBoundsFreshness = result->freshness;
                m_neutralInterimBoundsErrorBound =
                  std::isfinite(result->errorBound) ? result->errorBound : 0.f;
#ifdef __EMSCRIPTEN__
                // The coarse box is the first extent the UI ever sees, so log it: it is what tells an
                // agent whether framing was driven by the approximation or by the authoritative probe.
                if (result->modelBounds.has_value())
                {
                    std::cerr << "[Bounds] interim applied"
                              << " min=(" << result->modelBounds->min[0] << ','
                              << result->modelBounds->min[1] << ',' << result->modelBounds->min[2]
                              << ") max=(" << result->modelBounds->max[0] << ','
                              << result->modelBounds->max[1] << ',' << result->modelBounds->max[2]
                              << ") errorBound=" << result->errorBound << '\n';
                }
#endif
                // Framing the camera is a view change, so the pending preview must be replaced.
                if (updateCameraCentering())
                {
                    m_neutralRenderScheduler.requestCancellationForStale();
                }
            }
            else
            {
                m_neutralInterimBoundsFailed = true;
            }
            return;
        }

        compute::BoundsRequest request;
        request.freshness = freshness;
        request.density = compute::BoundsProbeDensity::InterimCoarse;
        request.interimResolution = m_qualityTierSettings.boundsProbeResolution != 0u
                                      ? std::min(m_qualityTierSettings.boundsProbeResolution,
                                                 compute::DEFAULT_INTERIM_BOUNDS_RESOLUTION)
                                      : compute::DEFAULT_INTERIM_BOUNDS_RESOLUTION;
        request.batchPoints = m_qualityTierSettings.boundsBatchPoints;
        request.analysisSlabsPerStep = m_qualityTierSettings.boundsAnalysisSlabsPerStep;
        request.pumpBudgetMs = m_qualityTierSettings.boundsPumpBudgetMs;
        try
        {
            m_neutralInterimBoundsSubmission = boundsService.submit(std::move(request));
        }
        catch (...)
        {
            m_neutralInterimBoundsFailed = true;
        }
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
            if (m_neutralInterimBoundsSubmission)
            {
                m_neutralInterimBoundsSubmission->requestCancellation();
                m_neutralInterimBoundsSubmission.reset();
            }
            m_neutralInterimModelBounds.reset();
            m_neutralInterimBoundsFreshness = {};
            m_neutralInterimBoundsErrorBound = 0.f;
            m_neutralInterimBoundsFailed = false;
            m_neutralBoundsFreshness = freshness;
            m_neutralModelBounds.reset();
            m_neutralBoundsErrorBound.reset();
            m_neutralBoundsFailed = false;
            m_neutralBoundsStaleRetries = 0u;
        }

        auto * const boundsService = session.getBoundsService();
        if (boundsService == nullptr || !boundsService->isAvailable())
        {
            m_neutralBoundsFailed = true;
            return false;
        }

        updateInterimModelBounds(*boundsService, freshness);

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

            // A stale snapshot is usually a parameter upload that has not been processed yet;
            // retry on a following frame instead of latching the bounds as permanently failed.
            if (result.has_value() && result->errorCode == compute::BoundsErrorCode::Stale &&
                m_neutralBoundsStaleRetries < MAX_BOUNDS_STALE_RETRIES)
            {
                ++m_neutralBoundsStaleRetries;
                return false;
            }

#ifdef __EMSCRIPTEN__
            if (result.has_value())
            {
                std::cerr << "[Bounds] authoritative failed status="
                          << compute::toString(result->status)
                          << " error=" << compute::toString(result->errorCode)
                          << " message=" << result->diagnostics.message << '\n';
            }
#endif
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
        // Chunk-size knobs change how often the probe yields, never what it computes.
        request.batchPoints = m_qualityTierSettings.boundsBatchPoints;
        request.analysisSlabsPerStep = m_qualityTierSettings.boundsAnalysisSlabsPerStep;
        request.pumpBudgetMs = m_qualityTierSettings.boundsPumpBudgetMs;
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

    void RenderWindow::logNeutralRenderRequest(async_rendering::RenderTaskRequest const & task,
                                                compute::RenderRequest const & request)
    {
#if defined(__EMSCRIPTEN__)
        if (task.stamp.sceneEpoch == m_lastNeutralDiagnosticSceneGeneration)
        {
            return;
        }

        std::cerr << "[WebGPU] request task=" << static_cast<unsigned>(task.type)
                  << " scene=" << task.stamp.sceneEpoch
                  << " view=" << task.stamp.viewEpoch
                  << " parameter=" << task.stamp.parameterEpoch
                  << " viewport=" << request.viewport.width << 'x' << request.viewport.height
                  << " rows=[" << request.viewport.firstRow << ',' << request.viewport.endRow << ')'
                  << " flags=0x" << std::hex << request.settings.flags << std::dec
                  << " sliceHeight=" << std::setprecision(9) << request.settings.sliceHeight
                  << " bounds=" << (request.modelBounds.has_value() ? "present" : "absent") << '\n';
        std::cerr << "[WebGPU] camera eye=(" << request.camera.eyePosition[0] << ','
                  << request.camera.eyePosition[1] << ',' << request.camera.eyePosition[2]
                  << ") forward=(" << request.camera.forwardDirection[0] << ','
                  << request.camera.forwardDirection[1] << ',' << request.camera.forwardDirection[2]
                  << ") right=(" << request.camera.rightDirection[0] << ','
                  << request.camera.rightDirection[1] << ',' << request.camera.rightDirection[2]
                  << ") up=(" << request.camera.upDirection[0] << ','
                  << request.camera.upDirection[1] << ',' << request.camera.upDirection[2] << ")\n";
        if (request.modelBounds.has_value())
        {
            std::cerr << "[WebGPU] bounds min=(" << request.modelBounds->min[0] << ','
                      << request.modelBounds->min[1] << ',' << request.modelBounds->min[2]
                      << ") max=(" << request.modelBounds->max[0] << ','
                      << request.modelBounds->max[1] << ',' << request.modelBounds->max[2] << ")\n";
        }
        m_lastNeutralDiagnosticSceneGeneration = task.stamp.sceneEpoch;
#else
        (void) task;
        (void) request;
#endif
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

        if (!getActiveRenderBackendSession() && m_runtime == nullptr)
        {
            try
            {
                if (m_configManager == nullptr)
                {
                    return false;
                }
                m_renderBackendSession = compute::ComputeRendererFactory::createRenderBackendSession(
                  *m_configManager, compute::ComputeBackendKind::WebGPU);
            }
            catch (...)
            {
                m_renderBackendSession.reset();
            }
        }

        auto * const session = getActiveRenderBackendSession();
        if (!session)
        {
            return false;
        }

        // The tier depends on the adapter, which only exists once a session is available, and in a
        // browser the device answers asynchronously. Refresh before the scene gates so the decision
        // is re-derived even when no frame is pending.
        (void) refreshQualityTier(session);

        auto const sceneGeneration = m_renderUpdateCoordinator.latestStamp().sceneEpoch;
        if (!session->hasMaterializedScene() || session->getSceneGeneration() != sceneGeneration)
        {
            UiFpsBenchmarkStageTimer sceneSynchronizationTimer{
              m_uiFpsBenchmarkStageTimingEnabled
                ? &m_uiFpsBenchmarkStageTimings.sceneSynchronizationMs
                : nullptr};
            auto const assembly = m_document->getPreviewAssembly();
            if (!assembly || !assembly->assemblyModel())
            {
                return false;
            }

            std::string materializationError;
            auto const flattenedAssembly = m_document->getPreviewFlatAssembly();
            auto snapshot = flattenedAssembly && flattenedAssembly->assemblyModel()
                              ? compute::ComputeRendererFactory::materializeRuntimeFlatScene(
                                  *flattenedAssembly,
                                  sceneGeneration,
                                  &m_document->getResourceManager(),
                                  &materializationError)
                              : compute::ComputeRendererFactory::materializeRuntimeScene(
                                  *assembly,
                                  sceneGeneration,
                                  &m_document->getResourceManager(),
                                  &materializationError);
            if (!snapshot.isValid() && flattenedAssembly)
            {
                snapshot = compute::ComputeRendererFactory::materializeRuntimeScene(
                  *assembly,
                  sceneGeneration,
                  &m_document->getResourceManager(),
                  &materializationError);
            }
            logNeutralSceneDiagnostics(snapshot, materializationError);
            if (!snapshot.isValid())
            {
                return false;
            }
                        if (!session->replaceScene(
                                    snapshot, m_renderUpdateCoordinator.latestStamp().parameterEpoch))
            {
#if defined(__EMSCRIPTEN__)
                std::cerr << "[WebGPU] scene replacement failed: " << session->getErrorMessage()
                          << '\n';
#endif
                return false;
            }
        }

        if (!session->isAvailable() || !session->hasMaterializedScene())
        {
            return false;
        }

        bool modelBoundsReady = false;
        {
            UiFpsBenchmarkStageTimer boundsUpdateTimer{
              m_uiFpsBenchmarkStageTimingEnabled ? &m_uiFpsBenchmarkStageTimings.boundsUpdateMs
                                                 : nullptr};
            modelBoundsReady = updateNeutralModelBounds(*session);
        }
        if (!modelBoundsReady && m_view != nullptr && m_neutralBoundsSubmission)
        {
            m_view->startAnimationMode();
        }

        if (!m_neutralFramePresenter)
        {
                        m_neutralFramePresenter = std::make_unique<async_rendering::WebGPUFramePresenter>(
                            m_runtime != nullptr ? m_runtime->getWebGPUContext() : nullptr);
        }

                // The tier depends on the adapter, which only exists once a session is available.
                (void) refreshQualityTier(session);

                auto const framebufferScale = ImGui::GetIO().DisplayFramebufferScale;
                auto width = static_cast<std::uint32_t>(std::clamp(
                    m_renderWindowSize_px.x * framebufferScale.x * effectiveRenderQuality(),
                    1.0f,
                    16000.0f));
                auto height = static_cast<std::uint32_t>(std::clamp(
                    m_renderWindowSize_px.y * framebufferScale.y * effectiveRenderQuality(),
                    1.0f,
                    16000.0f));
        applyViewportPixelBudget(width, height);
        if (width == 0u || height == 0u)
        {
            return false;
        }

        auto & workflow = m_neutralRenderScheduler.workflow();
        workflow.setInteractivePreviewDimensionLimits(4096u, m_qualityTierSettings.maxPreviewPixels);
        if (m_neutralViewportWidth != width || m_neutralViewportHeight != height)
        {
            m_neutralViewportWidth = width;
            m_neutralViewportHeight = height;
            queueRenderDecision(workflow.configureViewport(width, height));
        }

        if (m_neutralSdfPrebakeSubmission)
        {
            m_neutralSdfPrebakeSubmission->progress();
            auto const status = m_neutralSdfPrebakeSubmission->getStatus();
            if (status != compute::RenderSubmissionStatus::Pending)
            {
                auto const completedTask = m_neutralSdfPrebakeTask;
                m_neutralSdfPrebakeSubmission.reset();
                m_neutralSdfPrebakeTask.reset();
                if (status == compute::RenderSubmissionStatus::Succeeded)
                {
                    // Mirror the OpenCL path: the UI-side dirty flag is only cleared once a
                    // bake actually committed.  Cancelled/failed bakes leave it set.
                    m_preComputedSdfDirty.store(false, std::memory_order_release);
                }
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
        // One bounded throughput measurement per session: the auto tier decision needs a device
        // rate, and the backend already reported both terms for the claimed frames.
        recordQualityTierSamples(pollResult.completions);
#if defined(__EMSCRIPTEN__)
        for (auto const & completion : pollResult.completions)
        {
            if (completion.taskResult.status == async_rendering::RenderTaskStatus::Failed)
            {
                std::cerr << "[WebGPU] submission failed request="
                          << completion.taskResult.requestId << " error="
                          << (completion.errorMessage.empty() ? "unknown" : completion.errorMessage)
                          << '\n';
            }
        }
#endif
        for (auto & accepted : pollResult.acceptedFrames)
        {
            if (!accepted.frame.isValid())
            {
                continue;
            }
            bool framePresented = false;
            {
                UiFpsBenchmarkStageTimer framePresentationTimer{
                  m_uiFpsBenchmarkStageTimingEnabled
                    ? &m_uiFpsBenchmarkStageTimings.framePresentationMs
                    : nullptr};
                framePresented = m_neutralFramePresenter->present(accepted.frame,
                                                                  accepted.candidate);
            }
            if (!framePresented)
            {
                queueRenderDecision(workflow.notifyRenderSettingsChanged());
                m_neutralRenderScheduler.requestCancellationForStale();
                continue;
            }

            bool const presented = workflow.presentCandidate(
              accepted.candidate, workflow.latestStamp(), accepted.candidate.presentationMask);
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
                !completion->taskResult.producedDisplayFrame || completion->taskResult.durationNs == 0u)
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
                if (workflow.interactionState() != async_rendering::RenderInteractionState::Static)
                {
                    constexpr float targetFrameTimeMs = 25.0f;
                    constexpr float minPreviewQuality = 0.02f;
                    constexpr float maxPreviewQuality = 0.5f;
                    constexpr float resizeThresholdPercent = 5.0f;
                    // The tier caps how large an interactive preview may get even when the adaptive
                    // controller would happily allow the full preview scale.
                    auto const previewQualityCeiling =
                      maxPreviewQuality * m_qualityTierSettings.previewScaleFactor;
                    float const targetQuality = async_rendering::adaptInteractivePreviewQuality(
                      workflow.interactivePreviewQualityTarget(),
                      targetFrameTimeMs,
                      observedFrameTimeMs,
                      minPreviewQuality,
                      previewQualityCeiling);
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

        std::vector<async_rendering::RenderCommand> pendingCommands;
        pendingCommands.swap(m_pendingRenderCommands);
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
                // Dawn submissions remain physically owned by the backend until their terminal
                // callback. Keep at most one such submission and one newest pending command.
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
                                        submitted = m_neutralRenderScheduler.submit(command.task,
                                                                                                                                *session,
                                                                                                                                m_uiFpsBenchmarkStageTimingEnabled
                                                                                                                                    ? &submissionTimings
                                                                                                                                    : nullptr);
                                }
                                if (m_uiFpsBenchmarkStageTimingEnabled)
                                {
                                        m_uiFpsBenchmarkStageTimings.requestFactoryMs +=
                                            submissionTimings.requestFactoryMs;
                                        m_uiFpsBenchmarkStageTimings.backendSubmitMs +=
                                            submissionTimings.backendSubmitMs;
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
                                    assembly && session->updateParameterValues(
                                                                *assembly, command.task.stamp.parameterEpoch);
                queueRenderDecision(workflow.completeTask(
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
                      m_qualityTierSettings.prebakeGridSize != 0u
                        ? m_qualityTierSettings.prebakeGridSize
                        : (workflow.interactivePreviewQualityTarget() < 0.25f ? 64u : 128u);
                    m_neutralSdfPrebakeSubmission = session->submitSdfPrecomputation(
                      *bounds, gridSize, command.task.stamp.parameterEpoch,
                      m_qualityTierSettings.prebakeVoxelsPerSlab);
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

    void RenderWindow::renderWindow()
    {
        if (m_neutralFramePresenter)
        {
            m_neutralFramePresenter->beginFrame();
        }
        m_uiFpsBenchmarkStageTimings = {};
        updateNeutralParameterInteraction();
        if (!m_isVisible || m_view == nullptr)
        {
            return;
        }

        if (m_neutralBackendActive && !isNeutralDocumentReady())
        {
            return;
        }

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::Begin("Preview", &m_isVisible, ImGuiWindowFlags_NoScrollbar);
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

        auto const contentMin =
          ImVec2{ImGui::GetWindowPos().x + m_contentAreaMin.x,
                 ImGui::GetWindowPos().y + m_contentAreaMin.y};
        auto const contentMax =
          ImVec2{ImGui::GetWindowPos().x + m_contentAreaMax.x,
                 ImGui::GetWindowPos().y + m_contentAreaMax.y};

        float constexpr tolerance = 1.E-4f;
        bool const sizeChanged =
          std::abs(previousSize.x - m_renderWindowSize_px.x) > tolerance ||
          std::abs(previousSize.y - m_renderWindowSize_px.y) > tolerance;
        if (sizeChanged)
        {
            m_deferredResizePending = true;
            m_forceLowResRenderOnNextFrame.store(true, std::memory_order_release);
            m_lastLowResRenderTime = std::chrono::system_clock::now();
            m_dirty = true;
            markViewportResizedForCentering();
        }
        else if (m_deferredResizePending)
        {
            m_deferredResizePending = false;
        }

        m_cameraInputInvalidatedThisFrame = false;
        // Present any completed frame before recording ImGui::Image(). The presenter may
        // replace its texture when the viewport changes; recording the image first would
        // leave ImGui holding a view that is released before the WebGPU draw pass.
        (void) tryRenderWithNeutralBackend(m_renderWindowState);

        auto const textureId = m_neutralFramePresenter ? m_neutralFramePresenter->getTextureId() : 0u;
        auto imageMin = contentMin;
        auto imageMax = contentMax;
        if (textureId != 0u)
        {
            auto const uvMax = m_neutralFramePresenter->getTextureUvMax();
            ImGui::Image(static_cast<ImTextureID>(static_cast<uintptr_t>(textureId)),
                         {m_renderWindowSize_px.x, m_renderWindowSize_px.y},
                         {0.0f, 0.0f},
                         {uvMax[0], uvMax[1]});
            imageMin = ImGui::GetItemRectMin();
            imageMax = ImGui::GetItemRectMax();
        }

        slider(contentMin, contentMax);
        renderViewportToolbar(contentMin, contentMax);
        renderViewCube(contentMin, contentMax);

        if (m_pickComment.isEnabled())
        {
            auto const eye = m_camera.getEyePosition();
            auto const matrix = m_camera.computeModelViewPerspectiveMatrix();
            auto flags = m_neutralRenderSettings.flags;
#if defined(GLADIUS_ENABLE_OPENCL)
            if (!m_neutralBackendActive && m_core != nullptr)
            {
                flags = m_core->getResourceContext()->getRenderingSettings().flags;
            }
#endif
            bool const canPick = m_document != nullptr && !m_document->hasStructuralEditPending() &&
                                 isSettledForUiBenchmark() && m_cameraDragButton < 0 &&
                                 (flags & RF_CUT_OFF_OBJECT) == 0u;
            auto pickBounds = canPick ? getPickingModelBounds() : std::nullopt;
#if defined(GLADIUS_ENABLE_OPENCL)
            if (canPick && !m_neutralBackendActive && m_core != nullptr)
            {
                if (auto const bounds = m_core->getBoundingBox(); isRenderableBoundingBox(bounds))
                {
                    pickBounds = compute::RenderBounds{
                      {bounds->min.x, bounds->min.y, bounds->min.z},
                      {bounds->max.x, bounds->max.y, bounds->max.z}};
                }
            }
#endif
            m_pickComment.render(imageMin,
                                 imageMax,
                                 canPick,
                                 m_renderUpdateCoordinator.latestStamp().viewEpoch,
                                 {.eyePosition = {eye.x, eye.y, eye.z},
                                  .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                                  .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                                  .upDirection = {matrix.s4, matrix.s5, matrix.s6},
                                  .projection = m_camera.getProjectionMode()},
                                 m_camera.getProjectionScale(OrbitalCamera::NEUTRAL_PROJECTION_SCALE),
                                 pickBounds);
        }

        if (!ImGui::IsAnyItemActive() || m_cameraDragButton >= 0)
        {
            processNeutralCameraInput(contentMin, contentMax);
        }
        render(m_renderWindowState);

        ImGui::End();
        ImGui::PopStyleVar();
    }

    void RenderWindow::render(RenderWindowState & state)
    {
        updateNeutralParameterInteraction();
        if (m_neutralBackendActive)
        {
            (void) updateCameraCentering();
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

            if (m_view != nullptr)
            {
                if (state.isMoving ||
                    m_neutralParameterInteractionPolicy.hasPendingSettlement() ||
                    !m_pendingRenderCommands.empty() ||
                    m_neutralRenderScheduler.hasInFlightSubmissions() ||
                    m_neutralBoundsSubmission != nullptr ||
                    m_neutralInterimBoundsSubmission != nullptr ||
                    m_neutralSdfPrebakeSubmission != nullptr ||
                    m_renderUpdateCoordinator.interactionState() ==
                      async_rendering::RenderInteractionState::CameraInteracting)
                {
                    m_view->startAnimationMode();
                }
                else
                {
                    m_view->stopAnimationMode();
                }
            }
        }
    }

    void RenderWindow::updateCamera()
    {
        (void) m_camera.update(ImGui::GetIO().DeltaTime * 1000.0f);
    }

    bool RenderWindow::isRenderingInProgress() const
    {
        return m_neutralRenderScheduler.hasInFlightSubmissions();
    }

    bool RenderWindow::hasPresentedFrame() const noexcept
    {
        return m_neutralFramePresenter != nullptr &&
               m_neutralFramePresenter->getTextureId() != 0u &&
               m_neutralFramePresenter->getWidth() > 0u &&
               m_neutralFramePresenter->getHeight() > 0u;
    }

    std::array<std::uint32_t, 2> RenderWindow::previewViewportDimensions() const noexcept
    {
        return {m_neutralViewportWidth, m_neutralViewportHeight};
    }

    bool RenderWindow::isSettledForUiBenchmark() const noexcept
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
               m_neutralInterimBoundsSubmission == nullptr &&
               !m_neutralParameterInteractionPolicy.hasPendingSettlement();
    }

    RenderWindow::HqProgressiveRenderProgress RenderWindow::hqProgressiveRenderProgress() const
    {
        auto const progress = m_neutralRenderScheduler.progressiveProgress();
        if (!progress.active || progress.totalRows == 0u)
        {
            return {};
        }
        float const fraction = std::clamp(
          static_cast<float>(progress.nextRow) / static_cast<float>(progress.totalRows),
          0.0f,
          1.0f);
        return HqProgressiveRenderProgress{.active = true, .fraction = fraction};
    }

    void RenderWindow::invalidateView()
    {
        m_cameraInputInvalidatedThisFrame = true;
        m_dirty = true;
        notifyAsyncEpochIncrement();
        queueRenderDecision(m_renderUpdateCoordinator.notifyCameraChanged(true));
        if (m_view != nullptr)
        {
            m_view->startAnimationMode();
        }
    }

    void RenderWindow::invalidateViewDuetoModelUpdate()
    {
        m_renderBackendSession.reset();
        m_dirty = true;
        markModelModifiedForCentering();
        m_preComputedSdfDirty.store(true, std::memory_order_release);
        if (m_neutralSdfPrebakeSubmission)
        {
            m_neutralSdfPrebakeSubmission->requestCancellation();
            m_neutralSdfPrebakeSubmission.reset();
            m_neutralSdfPrebakeTask.reset();
        }
        if (m_neutralFramePresenter)
        {
            m_neutralFramePresenter->release();
        }
        queueRenderDecision(m_renderUpdateCoordinator.notifyStructuralModelChanged());
        m_neutralRenderScheduler.requestCancellationForStale();
    }

    void RenderWindow::invalidateViewDueToParameterChange()
    {
        m_dirty = true;
        markModelModifiedForCentering();
        m_preComputedSdfDirty.store(true, std::memory_order_release);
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

    void RenderWindow::suppressHQDisplay()
    {
    }

    void RenderWindow::startStreamingPreview()
    {
    }

    void RenderWindow::stopStreamingPreview()
    {
        finishParameterInteraction();
    }

    void RenderWindow::refreshStreamingParameterInteraction()
    {
        invalidateViewDueToParameterChange();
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
        return m_renderUpdateCoordinator.isRealtimeActive();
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
        if (contentHovered && !cameraDragActive &&
            ImGui::IsMouseHoveringRect({contentMax.x - 106.0f, contentMin.y + 12.0f},
                                       {contentMax.x - 10.0f, contentMin.y + 108.0f}))
        {
            return;
        }
        bool const unmodifiedWheelInput = contentHovered && io.MouseWheel != 0.0f &&
                                          !io.KeyCtrl && !io.KeyAlt && !io.KeyShift;
        if (unmodifiedWheelInput)
        {
            beginCameraInteraction();
        }

        if (m_shortcutManager && contentHovered)
        {
            m_shortcutManager->processInput(ShortcutContext::RenderWindow);
        }

#ifdef __EMSCRIPTEN__
        // Two fingers drive pan and dolly; while they are down the first-finger orbit that GLFW
        // synthesises from a touch must stay out of the way.
        bool const twoFingerGesture = m_view != nullptr &&
                                      m_view->getSurfaceProfile() == ui::SurfaceProfile::Compact &&
                                      m_view->touchGestures().isMultiTouchActive();
        if (twoFingerGesture && m_cameraDragButton < 0)
        {
            return;
        }
        if (twoFingerGesture && m_cameraDragButton >= 0)
        {
            m_camera.mouseInputHandler(m_cameraDragButton, -1, mousePos.x, mousePos.y);
            m_cameraDragButton = -1;
        }
#endif

        bool cameraMotionApplied = false;
        if (m_cameraDragButton >= 0)
        {
            cameraMotionApplied = m_camera.mouseMotionHandler(mousePos.x, mousePos.y);
            if (cameraMotionApplied)
            {
                invalidateCameraView();
            }
        }

        bool const clickedLeft = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        bool const clickedRight = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
        bool const clickedMiddle = ImGui::IsMouseClicked(ImGuiMouseButton_Middle);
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
                bool const clicked = (button == ImGuiMouseButton_Left && clickedLeft) ||
                                     (button == ImGuiMouseButton_Right && clickedRight) ||
                                     (button == ImGuiMouseButton_Middle && clickedMiddle);
                if (clicked && !(button == ImGuiMouseButton_Left && m_pickComment.isEnabled()))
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
            m_camera.mouseInputHandler(ImGuiMouseButton_Left, -1, mousePos.x, mousePos.y);
        }

#ifdef __EMSCRIPTEN__
        applyTouchCameraGesture();
#endif
    }

#ifdef __EMSCRIPTEN__
    void RenderWindow::applyTouchCameraGesture()
    {
        if (m_view == nullptr || m_view->getSurfaceProfile() != ui::SurfaceProfile::Compact)
        {
            return;
        }

        auto gesture = m_view->touchGestures().consumeGesture();
        if (gesture.kind == ui::async_rendering::TouchCameraGestureKind::None)
        {
            return;
        }

        if (gesture.kind == ui::async_rendering::TouchCameraGestureKind::Pan)
        {
            m_camera.panBy(gesture.deltaX, gesture.deltaY);
        }
        else
        {
            // A wider pinch pulls the camera in, same sign convention as the mouse wheel.
            m_camera.zoom(-gesture.pinchDelta);
        }
        invalidateCameraView();
    }
#endif

    bool RenderWindow::isForceRealtimeMode() const noexcept
    {
        return realtimeRaymarchMode() == async_rendering::RealtimeRaymarchMode::Force;
    }

    void RenderWindow::cancelAllAsyncWork()
    {
        stopStreamingPreview();
        m_neutralRenderScheduler.requestCancellationForAll();
        notifyAsyncEpochIncrement();
    }

    void RenderWindow::renderScene(RenderWindowState & state)
    {
        render(state);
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
        m_centerViewBoundsRetries = 0u;
        // Camera-only invalidation: the request stays pending until the render loop has usable
        // bounds, and the scene does not have to be rebuilt for a camera change.
        invalidateCameraView();
    }

    void RenderWindow::setTopView()
    {
        m_camera.setAngle(std::numbers::pi_v<float> / 2.0f, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setFrontView()
    {
        m_camera.setAngle(0.0f, -std::numbers::pi_v<float> / 2.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setLeftView()
    {
        m_camera.setAngle(0.0f, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setRightView()
    {
        m_camera.setAngle(0.0f, std::numbers::pi_v<float>);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setBackView()
    {
        m_camera.setAngle(0.0f, std::numbers::pi_v<float> / 2.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setBottomView()
    {
        m_camera.setAngle(-std::numbers::pi_v<float> / 2.0f, 0.0f);
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::setIsometricView()
    {
        float const pitch = std::atan(1.0f / std::sqrt(2.0f));
        float const yaw = std::numbers::pi_v<float> / 4.0f;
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

    void RenderWindow::zoomIn()
    {
        m_camera.zoom(-0.1f);
        invalidateCameraView();
    }

    void RenderWindow::zoomOut()
    {
        m_camera.zoom(0.1f);
        invalidateCameraView();
    }

    void RenderWindow::resetZoom()
    {
        auto const boundingBox = tryFetchBoundingBox(true);
        if (!boundingBox.has_value() || !isBoundingBoxUsableForCentering(*boundingBox))
        {
            return;
        }

        applyDistanceToCamera(*boundingBox, OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        invalidateCameraView();
    }

    void RenderWindow::zoomExtents()
    {
        resetZoom();
    }

    void RenderWindow::zoomSelected()
    {
        zoomExtents();
    }

    void RenderWindow::frameAll()
    {
        centerView();
        zoomExtents();
    }

    void RenderWindow::panLeft()
    {
        auto const currentLookAt = m_camera.getLookAt();
        m_camera.setLookAt(
          Position{currentLookAt.x - m_panSensitivity, currentLookAt.y, currentLookAt.z});
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::panRight()
    {
        auto const currentLookAt = m_camera.getLookAt();
        m_camera.setLookAt(
          Position{currentLookAt.x + m_panSensitivity, currentLookAt.y, currentLookAt.z});
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::panUp()
    {
        auto const currentLookAt = m_camera.getLookAt();
        m_camera.setLookAt(
          Position{currentLookAt.x, currentLookAt.y, currentLookAt.z + m_panSensitivity});
        onCameraManuallyMoved();
        invalidateCameraView();
    }

    void RenderWindow::panDown()
    {
        auto const currentLookAt = m_camera.getLookAt();
        m_camera.setLookAt(
          Position{currentLookAt.x, currentLookAt.y, currentLookAt.z - m_panSensitivity});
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

    void RenderWindow::previousView() { }
    void RenderWindow::nextView() { }
    void RenderWindow::saveCurrentView() { }
    void RenderWindow::restoreSavedView() { }
    void RenderWindow::toggleFlyMode() { m_flyModeEnabled = !m_flyModeEnabled; }
    void RenderWindow::setOrbitMode() { m_cameraMode = CameraMode::Orbit; }
    void RenderWindow::setPanMode() { m_cameraMode = CameraMode::Pan; }
    void RenderWindow::setZoomMode() { m_cameraMode = CameraMode::Zoom; }
    void RenderWindow::resetOrientation() { setIsometricView(); }
    void RenderWindow::togglePermanentCentering()
    {
        setPermanentCentering(!m_permanentCenteringEnabled);
        frameAll();
    }

    void RenderWindow::setPermanentCentering(bool enabled)
    {
        m_permanentCenteringEnabled = enabled;
        if (m_configManager != nullptr)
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
    bool RenderWindow::isPermanentCenteringEnabled() const { return m_permanentCenteringEnabled; }
    bool RenderWindow::isVisible() const { return m_isVisible; }
    void RenderWindow::handleKeyInput() { }
    bool RenderWindow::isHovered() const { return m_isWindowHovered; }
    bool RenderWindow::isFocused() const { return m_isWindowFocused; }
    bool RenderWindow::isCameraMoving() const { return m_renderWindowState.isMoving; }

    void RenderWindow::renderLoadingOverlay() { }
    void RenderWindow::renderBusyOverlay() { }
    void RenderWindow::renderExistingFrame(std::shared_ptr<GLImageBuffer> const &) { }
    void RenderWindow::showProgressSpinner(ImVec2 const &, char const *, ImVec4 const &) { }
    void RenderWindow::initializeAsyncRendering() { m_asyncInitialized = true; }
    void RenderWindow::renderSync(RenderWindowState &) { }
    void RenderWindow::renderAsync(RenderWindowState &) { }
    void RenderWindow::processAsyncResults(RenderWindowState &) { }
    bool RenderWindow::scheduleAsyncRenderJob(RenderWindowState &, async_rendering::RenderTaskRequest const *) { return false; }
    bool RenderWindow::scheduleFullFrameRenderJob(RenderWindowState &, async_rendering::RenderTaskRequest const *, async_rendering::RenderJobType) { return false; }

    coro::task<async_rendering::FrameResultMeta> RenderWindow::executeAsyncRenderJob(
      async_rendering::RenderJob const &,
      async_rendering::AsyncRenderController::CancelCheck const &)
    {
        co_return async_rendering::FrameResultMeta{};
    }

    void RenderWindow::notifyAsyncEpochIncrement()
    {
        auto const epoch = m_asyncEpochCounter.fetch_add(1, std::memory_order_acq_rel) + 1u;
        m_asyncCurrentEpoch.store(epoch, std::memory_order_release);
        m_neutralRenderScheduler.requestCancellationForStale();
    }

    void RenderWindow::invalidateCameraView()
    {
        m_cameraInputInvalidatedThisFrame = true;
        m_renderWindowState.isMoving = true;
        m_renderWindowState.currentLine = 0u;
        m_dirty = true;
        queueRenderDecision(m_renderUpdateCoordinator.notifyCameraChanged(true));
        m_neutralRenderScheduler.requestCancellationForStale();
        if (m_view != nullptr)
        {
            m_view->startAnimationMode();
        }
    }

    void RenderWindow::adjustProgressFromDuration(RenderWindowState &, std::uint64_t) { }

    async_rendering::RealtimeRaymarchConfig RenderWindow::loadRealtimeRaymarchConfig() const
    {
        async_rendering::RealtimeRaymarchConfig config{};
        if (m_configManager != nullptr)
        {
            // A phone GPU cannot keep up with the realtime marcher, so an unset mode stays off on
            // a compact surface; auto remains the desktop default.
            char const * const unsetDefault =
              m_compactSurface ? "off" : "auto";
            config.mode = async_rendering::realtimeRaymarchModeFromString(
              m_configManager->getValue<std::string>(
                "renderWindow", "realtimeRaymarchMode", unsetDefault));
            config.targetFrameTimeMs =
              m_configManager->getValue<float>("renderWindow", "realtimeRaymarchTargetMs", 25.0f);
        }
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
        // The surface profile is what separates an iPhone from an M-series Mac, so an auto tier
        // has to be re-derived whenever it changes.
        (void) refreshQualityTier(getActiveRenderBackendSession());
    }

    void RenderWindow::saveRealtimeRaymarchMode(async_rendering::RealtimeRaymarchMode mode) const
    {
        if (m_configManager != nullptr)
        {
            m_configManager->setValue("renderWindow", "realtimeRaymarchMode",
                                      async_rendering::realtimeRaymarchModeToString(mode));
            m_configManager->save();
        }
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
            if (command.type == async_rendering::RenderCommandType::StartTask)
            {
                if (isInteractiveDisplayTask(command.task.type))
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
    }

    bool RenderWindow::executeQueuedRenderCommands(RenderWindowState &) { return false; }
    bool RenderWindow::executeRenderCommand(async_rendering::RenderCommand const &, RenderWindowState &) { return false; }
    bool RenderWindow::scheduleCoordinatorTask(async_rendering::RenderTaskRequest const &, RenderWindowState &) { return false; }
    bool RenderWindow::isRealtimeRaymarchInteractionActive() const noexcept { return false; }
    bool RenderWindow::scheduleAsyncSdfPrecomputation(async_rendering::RenderTaskRequest const *) { return false; }
    void RenderWindow::completeCoordinatorTask(async_rendering::RenderTaskRequest const &, async_rendering::RenderTaskStatus) { }
    void RenderWindow::completeCoordinatorTask(async_rendering::FrameResultMeta const &, bool) { }
    void RenderWindow::completeCoordinatorPreviewTask(async_rendering::PreviewResultMeta const &) { }

    bool RenderWindow::tryRenderRealtimeFrameSync(async_rendering::RenderTaskRequest const &) { return false; }

    std::optional<BoundingBox> RenderWindow::tryFetchBoundingBox(bool)
    {
        // Framing, zoom and the slice slider only need an approximate box, so the coarse probe is
        // allowed here. Clipping, tile culling and the prebaked SDF use getNeutralModelBounds().
        auto const modelBounds = getFramingModelBounds();
        if (!modelBounds.has_value())
        {
            return std::nullopt;
        }
        return BoundingBox{{modelBounds->min[0], modelBounds->min[1], modelBounds->min[2], 0.0f},
                           {modelBounds->max[0], modelBounds->max[1], modelBounds->max[2], 0.0f}};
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

    std::optional<compute::RenderBounds> RenderWindow::getPickingModelBounds() const
    {
        if (auto const authoritative = getNeutralModelBounds(); authoritative.has_value())
        {
            return authoritative;
        }

        auto const stamp = m_renderUpdateCoordinator.latestStamp();
        compute::RenderFreshnessStamp const freshness{
          .sceneGeneration = stamp.sceneEpoch,
          .viewGeneration = stamp.viewEpoch,
          .parameterGeneration = stamp.parameterEpoch};
        if (!m_neutralInterimModelBounds.has_value() ||
            !m_neutralInterimBoundsFreshness.hasSameModelGeneration(freshness))
        {
            return std::nullopt;
        }

        auto bounds = *m_neutralInterimModelBounds;
        for (std::size_t axis = 0u; axis < 3u; ++axis)
        {
            bounds.min[axis] -= m_neutralInterimBoundsErrorBound;
            bounds.max[axis] += m_neutralInterimBoundsErrorBound;
        }
        return bounds;
    }

    std::optional<compute::RenderBounds> RenderWindow::getFramingModelBounds() const
    {
        if (auto const authoritative = getNeutralModelBounds(); authoritative.has_value())
        {
            return authoritative;
        }

        if (m_neutralInterimModelBounds.has_value() &&
            m_neutralInterimBoundsFreshness.hasSameModelGeneration(
              compute::RenderFreshnessStamp{
                .sceneGeneration = m_renderUpdateCoordinator.latestStamp().sceneEpoch,
                .viewGeneration = m_renderUpdateCoordinator.latestStamp().viewEpoch,
                .parameterGeneration = m_renderUpdateCoordinator.latestStamp().parameterEpoch}))
        {
            return m_neutralInterimModelBounds;
        }

        return std::nullopt;
    }

    std::optional<compute::RenderBounds> RenderWindow::getCurrentModelBounds() const
    {
        return getNeutralModelBounds();
    }

    bool RenderWindow::updateCameraCentering()
    {
        if (!m_neutralBackendActive || !m_document)
        {
            return false;
        }

        auto const bounds = tryFetchBoundingBox(false);
        bool const firstTimeBoundingBoxAvailable = !m_boundingBoxEverAvailable && bounds.has_value();
        bool const shouldCenter =
          m_centerViewRequested || shouldRecalculateCenter() || firstTimeBoundingBoxAvailable;
        if (!shouldCenter)
        {
            return false;
        }

        bool const boundingBoxValid =
          bounds.has_value() && isBoundingBoxUsableForCentering(*bounds);
        if (!boundingBoxValid)
        {
            // Bounds for the current scene generation are not available yet. Keep the request
            // pending and clear the failure latch of the bounds service a bounded number of times
            // so the next frame probes again instead of staying latched for the whole generation.
            auto constexpr maxCenterViewBoundsRetries = 8u;
            if (m_centerViewRequested && m_neutralBoundsSubmission == nullptr &&
                m_neutralBoundsFailed &&
                m_centerViewBoundsRetries < maxCenterViewBoundsRetries)
            {
                ++m_centerViewBoundsRetries;
                m_neutralBoundsFailed = false;
            }
            return false;
        }

        applyCenteringToCamera(*bounds, OrbitalCamera::NEUTRAL_PROJECTION_SCALE);
        m_camera.snapToTarget();

        if (m_permanentCenteringEnabled)
        {
            acknowledgeCentering();
        }

        m_centerViewRequested = false;
        m_centerViewBoundsRetries = 0u;
        m_boundingBoxEverAvailable = true;

        // Camera changes must go through the workflow so the neutral backend renders the centered
        // view instead of keeping the task that was created for the previous camera.
        invalidateCameraView();
        return true;
    }

    bool RenderWindow::isNeutralDocumentReady()
    {
        if (!m_neutralBackendActive || !m_document || m_document->isLoadingInProgress())
        {
            return !m_neutralBackendActive;
        }

        auto const assembly = m_document->getAssembly();
        return assembly && assembly->assemblyModel();
    }

    void RenderWindow::scheduleAsyncBboxUpdate(async_rendering::RenderTaskRequest const *) { }
    coro::task<async_rendering::FrameResultMeta> RenderWindow::executeAsyncBboxUpdate(
      async_rendering::RenderJob const &,
      async_rendering::AsyncRenderController::CancelCheck const &)
    {
        co_return async_rendering::FrameResultMeta{};
    }
    coro::task<async_rendering::FrameResultMeta> RenderWindow::executeAsyncSdfPrecomputation(
      async_rendering::RenderJob const &,
      async_rendering::AsyncRenderController::CancelCheck const &)
    {
        co_return async_rendering::FrameResultMeta{};
    }
    coro::task<async_rendering::FrameResultMeta> RenderWindow::executeAsyncParameterUpdate(
      async_rendering::RenderJob const &,
      async_rendering::AsyncRenderController::CancelCheck const &)
    {
        co_return async_rendering::FrameResultMeta{};
    }
    bool RenderWindow::scheduleAsyncPreviewJob(async_rendering::RenderTaskRequest const *) { return false; }
    coro::task<async_rendering::FrameResultMeta> RenderWindow::executeAsyncPreviewJob(
      async_rendering::RenderJob const &,
      async_rendering::AsyncRenderController::CancelCheck const &)
    {
        co_return async_rendering::FrameResultMeta{};
    }
    void RenderWindow::processAsyncPreviewResults() { }
    bool RenderWindow::scheduleStreamingPreviewJob(async_rendering::RenderTaskRequest const *) { return false; }
    coro::task<async_rendering::FrameResultMeta> RenderWindow::executeStreamingPreviewJob(
      async_rendering::RenderJob const &,
      async_rendering::AsyncRenderController::CancelCheck const &)
    {
        co_return async_rendering::FrameResultMeta{};
    }
    void RenderWindow::finishParameterInteraction()
    {
        m_neutralParameterInteractionPolicy.reset();
        m_streamingPreviewActive.store(false, std::memory_order_release);
        m_streamingFrameConsumed.store(true, std::memory_order_release);
        if (m_renderUpdateCoordinator.interactionState() ==
            async_rendering::RenderInteractionState::ParameterInteracting)
        {
            queueRenderDecision(m_renderUpdateCoordinator.notifyParameterInteractionEnded());
        }
    }

}
