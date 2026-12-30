#pragma once

#include "../types.h"
#include "GLView.h"
#include "OrbitalCamera.h"
#include "UiFpsBenchmark.h"
#include "ViewportPickComment.h"
#include "compute/ApplicationComputeRuntime.h"
#include "compute/FieldConfig.h"
#include "compute/RenderQualityTier.h"
#include "compute/ShadowConfig.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#include "compute/OpenCLRenderRequestFactory.h"
#endif
#include "render/AsyncRenderController.h"
#include "render/NeutralRenderScheduler.h"
#include "render/ParameterInteractionPolicy.h"
#include "render/FramePresenter.h"
#include "render/RealtimeRaymarchController.h"
#include "render/WebGPUFrameAccelerationPolicy.h"
#include "RenderAmbientOcclusionControls.h"
#include "RenderFieldControls.h"
#include "RenderRayMarchControls.h"
#include "RenderShadowControls.h"
#include "RenderTranslucencyControls.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace gladius::ui
{
    class ExportState;
    class ShortcutManager;
}

namespace gladius
{
    class ConfigManager;
    class Document;
  class ComputeCore;
  class GLImageBuffer;
}

namespace gladius::ui
{
    using TimeStamp =
      std::chrono::time_point<std::chrono::system_clock,
                              std::chrono::duration<long, std::ratio<1, 1000000000>>>;
    struct RenderWindowState
    {
        TimeStamp timeLastMove = std::chrono::system_clock::now();
        float renderQuality = 1.2f;
        float renderQualityWhileMoving = 0.02f;
        bool isRendering = false;
        bool isMoving = false;
        size_t currentLine = 0;
        size_t renderingStepSize = 100; ///< Lines rendered per frame during progressive rendering

    };

    class RenderWindow
    {
      public:
        explicit RenderWindow() = default;
        [[nodiscard]] ViewportPickComment & getPickComment() { return m_pickComment; }
        void initialize(ComputeCore * core,
                        GLView * view,
                        std::shared_ptr<ShortcutManager> shortcutManager,
                        gladius::ConfigManager * configManager,
                        compute::IBackendRuntime * runtime = nullptr);

        /**
         * @brief Set the callback invoked after a user changes rendering preferences.
         * @param callback Callback used to persist the updated preferences.
         */
        void setRenderSettingsChangedCallback(std::function<void()> callback)
        {
            m_renderSettingsChangedCallback = std::move(callback);
        }

        /// @brief Set the callback invoked when the preview slice height changes.
        void setSliceHeightChangedCallback(std::function<void(float)> callback)
        {
          m_sliceHeightChangedCallback = std::move(callback);
        }

        /// @brief Update the neutral-backend slice height and request a fresh preview.
        void setNeutralSliceHeight(float sliceHeight);

        /**
         * @brief Set the render quality used for current and interactive frames.
         * @param quality Render quality multiplier.
         */
        void setRenderQuality(float quality) noexcept
        {
            m_renderWindowState.renderQuality = quality;
            m_renderWindowState.renderQualityWhileMoving = quality * 0.5f;
        }

        void setHighQualityRenderingEnabled(bool enabled) noexcept
        {
            m_enableHQRendering = enabled;
        }

        [[nodiscard]] bool isHighQualityRenderingEnabled() const noexcept
        {
            return m_enableHQRendering;
        }

        void setBackendRuntime(compute::IBackendRuntime * runtime);
        [[nodiscard]] compute::RenderSettingsSnapshot & getNeutralRenderSettings() noexcept;
        [[nodiscard]] compute::RenderSettingsSnapshot const & getNeutralRenderSettings() const noexcept;

        /**
         * @brief Ray-march budgets of the active backend.
         *
         * Works for both the OpenGL/OpenCL rendering settings object and the
         * neutral WebGPU snapshot, so persistence and MCP code can stay
         * backend-agnostic.
         */
        [[nodiscard]] compute::RayMarchConfig getRayMarchSettings() const;

        /**
         * @brief Apply ray-march budgets to the active backend.
         *
         * The caller is responsible for invalidating the view afterwards.
         */
        void setRayMarchSettings(compute::RayMarchConfig const & config);

        /// @brief Ambient-occlusion knobs of whichever render backend currently owns the view.
        [[nodiscard]] compute::AmbientOcclusionConfig readActiveAmbientOcclusion() const;
        /// @brief Push the ambient-occlusion knobs back to the owning render backend.
        /// @return true when a value actually changed
        bool applyActiveAmbientOcclusion(compute::AmbientOcclusionConfig const & config);

        /// @brief Soft-shadow knobs of whichever render backend currently owns the view.
        [[nodiscard]] compute::ShadowConfig readActiveShadow() const;
        /// @brief Push the soft-shadow knobs back to the owning render backend.
        /// @return true when a value actually changed
        bool applyActiveShadow(compute::ShadowConfig const & config);

        /// @brief Field-overlay knobs of whichever render backend currently owns the view.
        [[nodiscard]] compute::FieldConfig readActiveField() const;
        /// @brief Push the field-overlay knobs back to the owning render backend.
        /// @return true when a value actually changed
        bool applyActiveField(compute::FieldConfig const & config);

        /// @brief Translucency state of whichever render backend currently owns the view.
        [[nodiscard]] compute::TranslucencyConfig readActiveTranslucency() const;
        /// @brief Push translucency state back to the owning render backend.
        /// @return true when a value actually changed
        bool applyActiveTranslucency(compute::TranslucencyConfig const & config);

        /**
         * @brief Set the document reference for checking loading state
         * @param doc Pointer to the document (can be nullptr)
         */
        void setDocument(Document * doc);

        /// @brief Set the export state reference. Preview rendering is suppressed while
        /// an export is in progress to avoid GPU contention.
        void setExportState(ExportState const * exportState);

        /// @brief Capture the current camera and rendering settings for an image export.
        [[nodiscard]] std::optional<compute::RenderRequest>
        createViewportExportRequest(std::uint32_t width, std::uint32_t height);

        /// @brief Snapshot of high-quality progressive render progress for status display.
        struct HqProgressiveRenderProgress
        {
            bool active = false;   ///< true while an HQ progressive render is advancing
            float fraction = 0.0f; ///< completion in [0, 1]
        };

        void renderWindow();
        void updateCamera();
        bool isRenderingInProgress() const;
        [[nodiscard]] bool hasPresentedFrame() const noexcept;
        void setUiFpsBenchmarkStageTimingEnabled(bool enabled) noexcept
        {
          m_uiFpsBenchmarkStageTimingEnabled = enabled;
        }

        /**
         * @brief Tell the preview it is drawn on a compact (phone) surface
         * @param compact True when the surface profile is compact
         * @details Only affects the realtime default: a phone GPU cannot keep up with the realtime
         *          marcher, so an unset mode means off here instead of auto. A stored mode always wins.
         */
        void setCompactSurface(bool compact);

        /**
         * @brief Select the render quality tier, or let the device decide.
         * @param compact True when the surface profile is compact
         * @details @c Auto derives the tier from the active backend's device profile plus the
         *          surface, so a phone or a small browser window renders at a fraction of the
         *          desktop resolution and step budget. Explicit tiers override that completely.
         */
        void setQualityTierSelection(compute::QualityTierSelection selection);
        [[nodiscard]] compute::QualityTierSelection qualityTierSelection() const noexcept
        {
          return m_qualityTierSelection;
        }
        /// @brief The tier actually in effect; @c Auto resolves to the derived tier.
        [[nodiscard]] compute::RenderQualityTier activeQualityTier() const noexcept
        {
          return m_activeQualityTier;
        }
        void saveQualityTierSelection(compute::QualityTierSelection selection) const;
        /// @brief Persisted user choice: render frames may sample the prebaked SDF texture.
        /// Disabled to fall back to the exact analytic march on every frame.
        void savePrecomputedSdfAccelerationEnabled(bool enabled) const;
        /**
         * @brief Render quality actually in use: the user setting scaled by the active tier.
         * @details Every viewport-size computation must use this so the frame buffer, the
         *          progressive row bands and the dispatch viewport stay in agreement.
         */
        [[nodiscard]] float effectiveRenderQuality() const noexcept
        {
          return m_renderWindowState.renderQuality * m_qualityTierSettings.renderScaleFactor;
        }
        /// @brief Largest frame area the active tier may render.
        [[nodiscard]] std::uint32_t activeMaxFramePixels() const noexcept
        {
          return m_qualityTierSettings.maxFramePixels;
        }

#ifdef __EMSCRIPTEN__
        /// @brief Applies the pan or dolly accumulated from two-finger canvas gestures
        void applyTouchCameraGesture();
#endif
        [[nodiscard]] UiFpsBenchmarkStageTimings const & uiFpsBenchmarkStageTimings() const noexcept
        {
          return m_uiFpsBenchmarkStageTimings;
        }
        [[nodiscard]] std::array<std::uint32_t, 2> previewViewportDimensions() const noexcept;
        [[nodiscard]] bool isSettledForUiBenchmark() const noexcept;

        /// @brief Return the latest authoritative bounds produced by the active neutral backend.
        [[nodiscard]] std::optional<compute::RenderBounds> getCurrentModelBounds() const;

        /// @brief Returns a snapshot of the current HQ progressive render progress.
        ///
        /// Used by the status bar to visualize progressive rendering, including when a
        /// render is aborted and restarted (the fraction jumps back toward zero).
        [[nodiscard]] HqProgressiveRenderProgress hqProgressiveRenderProgress() const;
        [[nodiscard]] std::optional<compute::RenderBounds> neutralModelBounds() const
        {
            return getNeutralModelBounds();
        }
        void invalidateView();
        void invalidateViewDuetoModelUpdate();
        void invalidateViewDueToParameterChange();
        /// @brief Invalidate frame-only settings without rebuilding the WebGPU scene or bounds.
        void invalidateViewDueToRenderSettingsChange();

        /// Suppress HQ front-buffer display until the next full invalidation.
        /// Lightweight alternative to invalidateView() that does not bump the epoch.
        void suppressHQDisplay();

        /// Start/stop the streaming preview loop for interactive parameter editing.
        /// While active, a worker coroutine pushes the latest parameter values to the
        /// GPU and renders low-res previews in a tight loop, bypassing the per-frame
        /// scheduling round-trip through the UI thread.
        void startStreamingPreview();
        void stopStreamingPreview();
        void refreshStreamingParameterInteraction();
        [[nodiscard]] bool isStreamingPreviewActive() const;
        [[nodiscard]] async_rendering::RealtimeRaymarchMode realtimeRaymarchMode() const noexcept;
        /// Returns true when the realtime learning controller has confirmed the GPU can
        /// sustain realtime frames at the current resolution (Auto mode) or when Force mode
        /// is active.  Mirrors @ref RenderUpdateCoordinator::isRealtimeSchedulingActive().
        [[nodiscard]] bool isRealtimeActive() const noexcept;
        [[nodiscard]] bool isNeutralBackendActive() const noexcept;

        /// Cancel all in-flight async work (streaming preview, SDF, bbox, render jobs)
        /// by stopping streaming and bumping the epoch. Call before operations that
        /// invalidate GPU programs/resources (e.g. file load).
        void cancelAllAsyncWork();

        void renderScene(RenderWindowState & state);

        void hide();
        void show();

        void centerView();

        // Camera view methods
        void setTopView();
        void setFrontView();
        void setLeftView();
        void setRightView();
        void setBackView();
        void setBottomView();
        void setIsometricView();
        void togglePerspective();

        // Zoom methods
        void zoomIn();
        void zoomOut();
        void resetZoom();
        void zoomExtents();
        void zoomSelected();
        void frameAll();

        // Camera movement methods
        void panLeft();
        void panRight();
        void panUp();
        void panDown();
        void rotateLeft();
        void rotateRight();
        void rotateUp();
        void rotateDown();

        // View management
        void previousView();
        void nextView();
        void saveCurrentView();
        void restoreSavedView();

        // Camera modes
        void toggleFlyMode();
        void setOrbitMode();
        void setPanMode();
        void setZoomMode();
        void resetOrientation();

        // Permanent centering
        void togglePermanentCentering();
        void setPermanentCentering(bool enabled);
        [[nodiscard]] bool isPermanentCenteringEnabled() const;

        [[nodiscard]] bool isVisible() const;

        void handleKeyInput();

        /**
         * @brief Check if mouse is hovering over the render window
         * @return true if the render window is being hovered
         */
        bool isHovered() const;

        bool isFocused() const;

        /**
         * @brief Check if camera is currently moving (for UI status display)
         * @return true if the camera is being manipulated
         */
        [[nodiscard]] bool isCameraMoving() const;

        [[nodiscard]] bool isForceRealtimeMode() const noexcept;

      private:
        void render(RenderWindowState & state);
        void renderViewportToolbar(ImVec2 viewportPos, ImVec2 viewportSize);
        void renderViewportSettingsPopup(bool includeAdvancedOptions);
        void renderViewCube(ImVec2 viewportPos, ImVec2 viewportSize);
        [[nodiscard]] std::uint32_t getRenderingFlags() const;
        void setRenderingFlags(std::uint32_t flags);
        void renderLoadingOverlay();
        void renderBusyOverlay();
        void renderExistingFrame(std::shared_ptr<GLImageBuffer> const & displayImage);
        void showProgressSpinner(ImVec2 const & windowCenter,
               char const * label,
               ImVec4 const & indicatorColor = ImVec4(1.0f, 0.0f, 0.0f, 0.8f));
        void slider(ImVec2 const & areaMin, ImVec2 const & areaMax);
        void initializeAsyncRendering();
        void renderSync(RenderWindowState & state);
        void renderAsync(RenderWindowState & state);
        void processAsyncResults(RenderWindowState & state);
        bool scheduleAsyncRenderJob(
          RenderWindowState & state,
          async_rendering::RenderTaskRequest const * coordinatorTask = nullptr);
        bool scheduleFullFrameRenderJob(
          RenderWindowState & state,
          async_rendering::RenderTaskRequest const * coordinatorTask = nullptr,
          async_rendering::RenderJobType jobType =
            async_rendering::RenderJobType::RealtimeHighQuality);
        coro::task<async_rendering::FrameResultMeta> executeAsyncRenderJob(
          async_rendering::RenderJob const & job,
          async_rendering::AsyncRenderController::CancelCheck const & cancelCheck);
        void notifyAsyncEpochIncrement();
        void invalidateCameraView();
        void beginCameraInteraction();
        void processNeutralCameraInput(ImVec2 const & contentMin, ImVec2 const & contentMax);
        void adjustProgressFromDuration(RenderWindowState & state, uint64_t computeDurationNs);
        [[nodiscard]] async_rendering::RealtimeRaymarchConfig loadRealtimeRaymarchConfig() const;
        void saveRealtimeRaymarchMode(async_rendering::RealtimeRaymarchMode mode) const;
        void queueRenderDecision(async_rendering::RenderWorkflowDecision decision);
        [[nodiscard]] bool executeQueuedRenderCommands(RenderWindowState & state);
        [[nodiscard]] bool executeRenderCommand(async_rendering::RenderCommand const & command,
                                                RenderWindowState & state);
        [[nodiscard]] bool scheduleCoordinatorTask(async_rendering::RenderTaskRequest const & task,
                                                   RenderWindowState & state);
        [[nodiscard]] bool isRealtimeRaymarchInteractionActive() const noexcept;
        [[nodiscard]] bool scheduleAsyncSdfPrecomputation(
          async_rendering::RenderTaskRequest const * coordinatorTask = nullptr);
        void completeCoordinatorTask(async_rendering::RenderTaskRequest const & request,
                                     async_rendering::RenderTaskStatus status);
        void completeCoordinatorTask(async_rendering::FrameResultMeta const & result,
                                     bool producedDisplayFrame);
        void completeCoordinatorPreviewTask(async_rendering::PreviewResultMeta const & result);

        [[nodiscard]] bool isAsyncBackendActive() const noexcept;
        [[nodiscard]] std::optional<BoundingBox> tryFetchBoundingBox(bool requestAsyncUpdate);
        [[nodiscard]] std::optional<compute::RenderBounds> getNeutralModelBounds() const;
        /// @brief Conservative model bounds for surface picking; falls back to the interim probe.
        [[nodiscard]] std::optional<compute::RenderBounds> getPickingModelBounds() const;
        /// @brief Upper bound on the error of getNeutralModelBounds(); nullopt when unavailable.
        [[nodiscard]] std::optional<float> getNeutralBoundsErrorBound() const;
        /**
         * @brief Box usable for camera framing, falling back to the coarse interim probe.
         * @details Never use this for a clipping plane, tile culling, or a precomputed SDF: a
         *          coarse probe can miss a thin feature entirely, so its box is not conservative.
         */
        [[nodiscard]] std::optional<compute::RenderBounds> getFramingModelBounds() const;
        [[nodiscard]] bool updateCameraCentering();

        // Async bounding box computation
        void scheduleAsyncBboxUpdate(
          async_rendering::RenderTaskRequest const * coordinatorTask = nullptr);
        coro::task<async_rendering::FrameResultMeta> executeAsyncBboxUpdate(
          async_rendering::RenderJob const & job,
          async_rendering::AsyncRenderController::CancelCheck const & cancelCheck);

        // Async SDF precomputation
        coro::task<async_rendering::FrameResultMeta> executeAsyncSdfPrecomputation(
          async_rendering::RenderJob const & job,
          async_rendering::AsyncRenderController::CancelCheck const & cancelCheck);

        // Async parameter update
        coro::task<async_rendering::FrameResultMeta> executeAsyncParameterUpdate(
          async_rendering::RenderJob const & job,
          async_rendering::AsyncRenderController::CancelCheck const & cancelCheck);

        // Async preview rendering (non-blocking low-res preview during camera movement)
        bool scheduleAsyncPreviewJob(
          async_rendering::RenderTaskRequest const * coordinatorTask = nullptr);
        coro::task<async_rendering::FrameResultMeta> executeAsyncPreviewJob(
          async_rendering::RenderJob const & job,
          async_rendering::AsyncRenderController::CancelCheck const & cancelCheck);
        void processAsyncPreviewResults();
        void recordLowResPreview(async_rendering::RenderStamp const & stamp,
                                 uint64_t epoch,
                                 uint64_t viewEpoch,
                                 uint64_t paramGeneration);

        // Streaming preview loop (tight render loop during parameter drag)
        bool scheduleStreamingPreviewJob(
          async_rendering::RenderTaskRequest const * coordinatorTask = nullptr);
        coro::task<async_rendering::FrameResultMeta> executeStreamingPreviewJob(
          async_rendering::RenderJob const & job,
          async_rendering::AsyncRenderController::CancelCheck const & cancelCheck);
        void finishParameterInteraction();

        /// @brief Drive neutral settlement even when readiness or resize defers rendering.
        void updateNeutralParameterInteraction()
        {
            if (!m_neutralBackendActive ||
                m_renderUpdateCoordinator.interactionState() !=
                  async_rendering::RenderInteractionState::ParameterInteracting)
            {
                m_neutralParameterInteractionPolicy.reset();
                return;
            }

            if (m_neutralParameterInteractionPolicy.consumeSettlement(
                  async_rendering::ParameterInteractionPolicy::Clock::now()))
            {
                finishParameterInteraction();
                if (m_view != nullptr)
                {
                    m_view->startAnimationMode();
                }
            }
            else if (m_neutralParameterInteractionPolicy.hasPendingSettlement() && m_view != nullptr)
            {
                m_view->startAnimationMode();
            }
        }

        /// Render a single full-quality realtime frame synchronously on the UI thread.
        /// Pushes the latest parameters to the GPU, submits the OpenCL render kernel,
        /// blocks until the GPU is done, then immediately promotes the result to the
        /// front buffer for display.  Returns true on success.
        ///
        /// Used when @ref RenderUpdateCoordinator::isRealtimeSchedulingActive() is true so
        /// that both Force mode and Auto mode (once performance is proven) get direct,
        /// zero-latency parameter feedback without going through the async job queue.
        /// SDF precomputation and bounding-box updates remain asynchronous.
        [[nodiscard]] bool tryRenderRealtimeFrameSync(
          async_rendering::RenderTaskRequest const & task);
        [[nodiscard]] bool tryRenderWithNeutralBackend(RenderWindowState & state);
        [[nodiscard]] bool updateNeutralModelBounds(compute::RenderBackendSession & session);
        /// @brief Drives the coarse framing-only bounds probe for the current model generation.
        void updateInterimModelBounds(compute::IBoundsService & boundsService,
                                      compute::RenderFreshnessStamp const & freshness);
        [[nodiscard]] compute::RenderBackendSession * getActiveRenderBackendSession() noexcept;
        /**
         * @brief Re-derive the active quality tier from the backend device profile and surface.
         * @return True when the effective tier changed, so callers can re-configure the viewport.
         */
        [[nodiscard]] bool refreshQualityTier(compute::RenderBackendSession * session);
        /**
         * @brief Loads the tier selection from the environment override or the persisted setting.
         * @details Defaults to @c Auto. A @c ?tier= query parameter (browser) or
         *          @c GLADIUS_QUALITY environment variable takes precedence.
         */
        [[nodiscard]] compute::QualityTierSelection loadQualityTierSelection();
        /// @brief True when the tier came from a query parameter or environment variable.
        bool m_qualityTierFromEnvironment{false};
        /// @brief Loaded once at startup; gates RF_USE_PRECOMPUTED_SDF on every frame.
        bool m_precomputedSdfAccelerationEnabled{true};
        /**
         * @brief Claims one of the few frames whose march-step counters feed calibration.
         * @details Metrics cost an extra shader variant and a CPU readback, so only a small window
         *          of frames pays for them. Low-quality previews are excluded on purpose: they are
         *          deliberately tiny, so fixed submission overhead would dominate their rate.
         */
        [[nodiscard]] bool qualityTierCalibrationRequested(
          async_rendering::RenderTaskType type) noexcept;
        /**
         * @brief Accumulates steps and device busy time of completed full-quality tasks.
         */
        void recordQualityTierSamples(
          std::vector<async_rendering::NeutralFrameSubmissionResult> const & completions);
        /// @brief Bounded throughput measurement feeding the auto tier decision.
        compute::QualityTierCalibration m_qualityTierCalibration{};
        /**
         * @brief Shrink a full-frame viewport into the active tier's pixel budget.
         * @details Only the full-frame path calls this: preview viewports come back with explicit
         *          dimensions chosen by the coordinator, which already enforces its own limits.
         */
        void applyViewportPixelBudget(std::uint32_t & ioWidth, std::uint32_t & ioHeight) const;
        /// @brief Push the active tier's canvas device-pixel-ratio ceiling to the browser shell.
        void applyCanvasDprCap() const;
        void logNeutralRenderRequest(async_rendering::RenderTaskRequest const & task,
                                     compute::RenderRequest const & request);

        GLView * m_view{};

        ComputeCore * m_core{nullptr};
        compute::IBackendRuntime * m_runtime{nullptr};
        Document * m_document{nullptr};
        ExportState const * m_exportState{nullptr};
        std::shared_ptr<ShortcutManager> m_shortcutManager;
        gladius::ConfigManager * m_configManager{nullptr};
        std::function<void()> m_renderSettingsChangedCallback;
        std::function<void(float)> m_sliceHeightChangedCallback;

        std::atomic<bool> m_dirty{true};
        std::atomic<bool> m_parameterDirty{false};
        std::atomic<bool> m_suppressHQDisplay{false};
        std::atomic<bool> m_preComputedSdfDirty{true};
        std::atomic<bool> m_forceLowResRenderOnNextFrame{false};

        ui::OrbitalCamera m_camera;
        int m_cameraDragButton{-1};
        bool m_viewCubeDragging{false};
        float m_viewCubePressX{0.f};
        float m_viewCubePressY{0.f};
        float m_viewCubeDragPrevX{0.f};
        float m_viewCubeDragPrevY{0.f};
        ViewportPickComment m_pickComment;

        float2 m_renderWindowSize_px{128, 128};

        bool m_isVisible{true};

        // Cached ImGui window state (updated during rendering)
        mutable bool m_isWindowHovered{false};
        mutable bool m_isWindowFocused{false};

        RenderWindowState m_renderWindowState{};

        bool m_centerViewRequested = false;
        int m_cameraIdleFrames{0};
        bool m_enableHQRendering = true;

        ImVec2 m_contentAreaMin;
        ImVec2 m_contentAreaMax;

        TimeStamp m_lastLowResRenderTime;
        TimeStamp m_lastCameraIdleTime; ///< When camera last became idle (for interaction end debounce)

        float m_uiScale = 1.0f;

        // View management
        struct CameraView
        {
            Vector3 position;
            Vector3 target;
            Vector3 up;
            float distance;
            bool isPerspective;
        };

        std::vector<CameraView> m_viewHistory;
        size_t m_currentViewIndex = 0;
        CameraView m_savedView;
        bool m_hasSavedView = false;

        // Camera modes
        enum class CameraMode
        {
            Orbit,
            Pan,
            Zoom,
            Fly
        };

        CameraMode m_cameraMode = CameraMode::Orbit;
        bool m_flyModeEnabled = false;

        // Camera movement parameters
        float m_panSensitivity = 0.1f;
        float m_rotateSensitivity = 0.02f;
        float m_zoomSensitivity = 0.1f;

        // Permanent centering state
        bool m_permanentCenteringEnabled = false;
        /// @brief True while the UI runs on a compact (phone) surface
        bool m_compactSurface{false};
        /// @brief User tier choice; @c Auto derives it from the backend device profile.
        compute::QualityTierSelection m_qualityTierSelection{compute::QualityTierSelection::Auto};
        /// @brief Tier currently in effect, resolved from the selection.
        compute::RenderQualityTier m_activeQualityTier{compute::RenderQualityTier::High};
        /// @brief True once the device profile behind @c m_activeQualityTier was informative.
        bool m_qualityTierProfileUsable{false};
        /// @brief Selection @c m_activeQualityTier was last resolved from.
        compute::QualityTierSelection m_qualityTierSelectionRequested{
          compute::QualityTierSelection::Auto};
        /// @brief Budgets of @c m_activeQualityTier, cached for the request factory.
        compute::QualityTierSettings m_qualityTierSettings{};
        bool m_lastCameraStateValid = false;

        // First-time centering for new models
        bool m_boundingBoxEverAvailable = false;

        // Camera state tracking for permanent centering
        struct CameraState
        {
            Position lookAt;
            float pitch;
            float yaw;
            float distance;

            bool operator==(CameraState const & other) const
            {
                return lookAt.isApprox(other.lookAt, 1e-6f) &&
                       std::abs(pitch - other.pitch) < 1e-6f && std::abs(yaw - other.yaw) < 1e-6f &&
                       std::abs(distance - other.distance) < 1e-6f;
            }

            bool operator!=(CameraState const & other) const
            {
                return !(*this == other);
            }
        };

        CameraState m_lastCameraState;
        bool m_modelModifiedSinceLastCenter = false;
        float2 m_lastViewportSize{0, 0};
        bool m_viewportSizeChangedSinceLastCenter = false;

        // Helper methods for permanent centering
        void updateCameraStateTracking();
        bool shouldRecalculateCenter();
        CameraState getCurrentCameraState();
        void onCameraManuallyMoved();
        /// @brief Clears the camera reference used by permanent centering.
        void resetPermanentCenteringTracking();
        /// @brief Marks the model as changed so permanent centering recenters on the next frame.
        void markModelModifiedForCentering();
        /// @brief Marks the viewport as resized so permanent centering recenters on the next frame.
        void markViewportResizedForCentering();
        /// @brief Enables centering and forces the initial recenter.
        void initializePermanentCenteringTracking();
        /// @brief Records that the view was just centered, clearing all dirty tracking flags.
        void acknowledgeCentering();
        /// @brief True when the box has a non-degenerate extent in all three axes.
        [[nodiscard]] static bool isBoundingBoxUsableForCentering(BoundingBox const & boundingBox);
        /// @brief Points the camera at @p boundingBox and fits it into the current viewport.
        /// @param projectionScale Frustum convention of the active render backend.
        void applyCenteringToCamera(BoundingBox const & boundingBox, float projectionScale);
        /// @brief Fits @p boundingBox into the current viewport without moving the pivot.
        void applyDistanceToCamera(BoundingBox const & boundingBox, float projectionScale);
        /// @brief Centers on the default pivot used when no bounds are available.
        void applyFallbackCenteringToCamera();
        /// @brief Frustum convention of the render backend that currently owns the view.
        [[nodiscard]] float activeProjectionScale() const noexcept;
        [[nodiscard]] bool isNeutralDocumentReady();

        /**
         * @brief Draw the translucency section of the rendering menu.
         * @return true when the user changed a value, i.e. the view has to be invalidated
         */
        bool renderTranslucencyMenuSection();

        /// @brief Ray-march budgets of whichever render backend currently owns the view.
        [[nodiscard]] compute::RayMarchConfig readActiveRayMarch() const;
        /// @brief Push the ray-march budgets back to the owning render backend.
        /// @return true when a value actually changed
        bool applyActiveRayMarch(compute::RayMarchConfig const & config);
        /**
         * @brief Draw the ray-march budget section of the rendering menu.
         * @return true when the user changed a value, i.e. the view has to be invalidated
         */
        bool renderRayMarchMenuSection();
        /**
         * @brief Draw the ambient-occlusion toggle and sliders in the rendering menu.
         * @return true when the user changed a value, i.e. the view has to be invalidated
         */
        bool renderAmbientOcclusionMenuSection();
        /**
         * @brief Draw the soft-shadow toggle and sliders in the rendering menu.
         * @return true when the user changed a value, i.e. the view has to be invalidated
         */
        bool renderShadowMenuSection();
        /**
         * @brief Draw the field-overlay toggles and sliders in the rendering menu.
         * @return true when the user changed a value, i.e. the view has to be invalidated
         */
        bool renderFieldMenuSection();
        /**
         * @brief Draw the device-quality tier selector of the rendering menu.
         * @return true when the user changed the tier, i.e. the view has to be invalidated
         */
        bool renderQualityTierMenuSection();

        async_rendering::AsyncRenderFeatureConfig m_asyncConfig{};
        /// The frame workgroup shape stays at the 16x16 default: interleaved A/B runs
        /// (specs/031-webgpu-raymarch-performance) show wider shapes are a net slowdown
        /// on the low-quality path and within the noise band on the high-quality path.
        compute::RenderSettingsSnapshot m_neutralRenderSettings{
          .flags = RF_SHOW_BUILDPLATE | RF_SHOW_COORDINATE_SYSTEM | RF_SHOW_FINE_GRID |
                   RF_ENABLE_TRANSLUCENCY,
          .normalOffset = 0.0001f,
          .maxRaySteps = compute::DEFAULT_RAY_STEPS,
          .previewMaxRaySteps = compute::DEFAULT_PREVIEW_RAY_STEPS,
          .maxTravelDistance = compute::DEFAULT_TRAVEL_DISTANCE_MM};
        bool m_neutralSliceHeightInitialized{false};
        async_rendering::NeutralRenderScheduler m_neutralRenderScheduler{
          [this](async_rendering::RenderTaskRequest const & task)
            -> std::optional<compute::RenderRequest> {
              auto * const renderBackendSession = getActiveRenderBackendSession();
              if (!renderBackendSession)
              {
                  return std::nullopt;
              }

              auto const fullFrameQuality = effectiveRenderQuality();
              auto width = task.width > 0u ? task.width : static_cast<std::uint32_t>(std::max(
                1.0f,
                std::clamp(m_renderWindowSize_px.x * fullFrameQuality,
                           1.0f,
                           16000.0f)));
              auto height = task.height > 0u ? task.height : static_cast<std::uint32_t>(std::max(
                1.0f,
                std::clamp(m_renderWindowSize_px.y * fullFrameQuality,
                           1.0f,
                           16000.0f)));
              if (task.width == 0u)
              {
                  applyViewportPixelBudget(width, height);
              }

              auto const firstRow = static_cast<std::uint32_t>(std::min(task.startLine,
                                                                          static_cast<std::size_t>(height)));
              auto const requestedLineCount = task.lineCount > 0u ? task.lineCount : height;
              auto const endRow = static_cast<std::uint32_t>(std::min(
                firstRow + requestedLineCount,
                static_cast<std::size_t>(height)));
              auto const viewport = compute::RenderViewport{.width = width,
                                                            .height = height,
                                                            .firstRow = firstRow,
                                                            .endRow = endRow};
              if (!viewport.isValid())
              {
                  return std::nullopt;
              }

              if (!m_core)
              {
                  auto const eye = m_camera.getEyePosition();
                  auto const & matrix = m_camera.computeModelViewPerspectiveMatrix();
                  auto const aspectRatio = static_cast<float>(width) / static_cast<float>(height);
                  auto const projectionScale = m_camera.getProjectionScale(0.5f);
                  auto const modelBounds = getNeutralModelBounds();
                  // The tier budgets go onto a copy of the user settings rather than into the base
                  // snapshot, so a user configured step count and the tier choice stay independent.
                  // Applying them before the acceleration policy keeps the preview path on the
                  // tier's preview step budget, which that policy selects from the snapshot.
                  auto tieredSettings = m_neutralRenderSettings;
                  compute::applyQualityTierSettings(tieredSettings, m_qualityTierSettings);
                  auto settings = async_rendering::applyFrameAccelerationSettings(
                    tieredSettings,
                    task.type);
                  // The user can opt out of the prebaked-SDF fast path (e.g. to work around a
                  // corrupt bake on one platform); the shader then marches the exact graph.
                  if (!m_precomputedSdfAccelerationEnabled)
                  {
                      settings.flags &= ~RF_USE_PRECOMPUTED_SDF;
                  }
                  // A missing model bound is not the build-volume bound. The fallback cutoff
                  // plane would otherwise clip every object above z=0, including a freshly
                  // imported model, until the backend can provide authoritative bounds.
                  if (!modelBounds.has_value())
                  {
                      settings.flags &= ~RF_CUT_OFF_OBJECT;
                  }
                  auto const calibrationFrame = qualityTierCalibrationRequested(task.type);
                  compute::RenderRequest request{
                    .camera = {.eyePosition = {eye.x, eye.y, eye.z},
                               .forwardDirection = {matrix.s8, matrix.s9, matrix.sa},
                               .rightDirection = {matrix.s0, matrix.s1, matrix.s2},
                               .upDirection = {matrix.s4, matrix.s5, matrix.s6},
                               .projection = m_camera.getProjectionMode()},
                    .frustum = {.horizontalScale = projectionScale,
                                .verticalScale = projectionScale / aspectRatio},
                    .settings = settings,
                    .modelBounds = modelBounds,
                    .boundsErrorBound = getNeutralBoundsErrorBound(),
                    .viewport = viewport,
                    .freshness = {.sceneGeneration = task.stamp.sceneEpoch,
                                  .viewGeneration = task.stamp.viewEpoch,
                                  .parameterGeneration = task.stamp.parameterEpoch},
                    // The adaptive progressive controller needs device time, not submit-to-readback
                    // wall time, to keep chunks inside the per-frame budget.
                    // The calibration rate needs both terms of the same frame: the step count and
                    // a device duration. Duration comes from timestamps where available and from
                    // the queue lifetime otherwise, and only collectGpuTiming asks for that.
                    .collectGpuTiming =
                      task.type == async_rendering::RenderTaskType::ProgressiveHighQualityChunk ||
                      calibrationFrame,
                    .collectMetrics = calibrationFrame,
                    .skipCpuReadback =
                      (m_neutralFramePresenter != nullptr &&
                       m_neutralFramePresenter->supportsGpuDirectPresentation()),
                    .maxPixelsPerDispatch = m_qualityTierSettings.browserDispatchPixels};
                  if (request.isValid())
                  {
                      logNeutralRenderRequest(task, request);
                  }
                  return request.isValid() ? std::optional<compute::RenderRequest>{request}
                                           : std::nullopt;
              }

#if defined(GLADIUS_ENABLE_OPENCL)
              auto const resources = m_core->getResourceContext();
                if (!resources)
                {
                  return std::nullopt;
                }

              auto const freshness = compute::RenderFreshnessStamp{
                .sceneGeneration = task.stamp.sceneEpoch,
                .viewGeneration = task.stamp.viewEpoch,
                .parameterGeneration = task.stamp.parameterEpoch};

              try
              {
                  auto request = compute::OpenCLRenderRequestFactory::create(*resources,
                                                                              viewport,
                                                                              freshness);
                  if (auto const boundingBox = m_core->getBoundingBox(); boundingBox.has_value())
                  {
                      compute::RenderBounds const modelBounds{
                        .min = {boundingBox->min.x, boundingBox->min.y, boundingBox->min.z},
                        .max = {boundingBox->max.x, boundingBox->max.y, boundingBox->max.z}};
                      if (modelBounds.isValid())
                      {
                          request.modelBounds = modelBounds;
                      }
                  }
                  return request;
              }
              catch (...)
              {
                  return std::nullopt;
              }
        #else
                (void) task;
                return std::nullopt;
        #endif
          }};
        async_rendering::RenderWorkflowController & m_renderUpdateCoordinator{
          m_neutralRenderScheduler.workflow()};
        std::unique_ptr<compute::RenderBackendSession> m_renderBackendSession;
        compute::RenderBackendSession * m_runtimeRenderBackendSession{nullptr};
        std::unique_ptr<async_rendering::FramePresenter> m_neutralFramePresenter;
        bool m_uiFpsBenchmarkStageTimingEnabled{false};
        UiFpsBenchmarkStageTimings m_uiFpsBenchmarkStageTimings{};
        std::unique_ptr<compute::IBoundsSubmission> m_neutralBoundsSubmission;
        std::unique_ptr<compute::IRenderSubmission> m_neutralSdfPrebakeSubmission;
        std::optional<async_rendering::RenderTaskRequest> m_neutralSdfPrebakeTask;
        std::optional<compute::RenderBounds> m_neutralModelBounds;
        std::optional<float> m_neutralBoundsErrorBound{};
        compute::RenderFreshnessStamp m_neutralBoundsFreshness{};
        bool m_neutralBoundsFailed{false};
        std::uint32_t m_neutralBoundsStaleRetries{0u};
        /**
         * @brief Coarse probe that runs alongside the authoritative one to unblock camera framing.
         * @details Never feeds clipping, tile culling, or the precomputed SDF.
         */
        std::unique_ptr<compute::IBoundsSubmission> m_neutralInterimBoundsSubmission;
        std::optional<compute::RenderBounds> m_neutralInterimModelBounds{};
        compute::RenderFreshnessStamp m_neutralInterimBoundsFreshness{};
        float m_neutralInterimBoundsErrorBound{0.f};
        bool m_neutralInterimBoundsFailed{false};
        /// @brief Bounds probes already retried for the pending center view request.
        std::uint32_t m_centerViewBoundsRetries{0u};
        bool m_neutralBackendActive{false};
        async_rendering::ParameterInteractionPolicy m_neutralParameterInteractionPolicy;
        std::uint32_t m_neutralViewportWidth{0u};
        std::uint32_t m_neutralViewportHeight{0u};
        std::uint64_t m_lastNeutralDiagnosticSceneGeneration{0u};
        std::vector<async_rendering::RenderCommand> m_pendingRenderCommands;
        std::shared_ptr<async_rendering::AsyncRenderController> m_asyncController;
        std::atomic<uint64_t> m_asyncEpochCounter{0};
        std::atomic<uint64_t> m_asyncCurrentEpoch{0};
          std::atomic<uint64_t> m_asyncViewEpoch{0};
        std::atomic<uint64_t> m_asyncInFlightEpoch{0};
          std::atomic<uint64_t> m_asyncInFlightViewEpoch{0};
        std::atomic<uint64_t> m_asyncFrameCounter{0};
        std::atomic<bool> m_asyncJobInFlight{false};
        std::atomic<bool> m_asyncRealtimeJobInFlight{false};
        /// Set when a StaticFullFrameProbe job is in-flight; used to suppress the progressive
        /// buffer from display so the partial chunk content is not shown while the probe renders.
        std::atomic<bool> m_asyncStaticFullFrameJobInFlight{false};
        std::atomic<bool> m_asyncBboxJobInFlight{false};
        std::atomic<bool> m_asyncBboxUpdatePending{
          false}; // Tracks if bbox needs update after current job
        std::atomic<bool> m_asyncSdfJobInFlight{false};

        /// Debounce delay before recomputing a stale bounding box
        static constexpr auto kBboxDebounceDelay = std::chrono::milliseconds(1000);
        std::chrono::steady_clock::time_point m_lastParameterChangeTime{};
        std::atomic<uint64_t> m_asyncSdfInFlightEpoch{0};
        std::atomic<bool> m_lowResFeedbackPending{false};
        std::atomic<uint64_t> m_lastLowResPreviewEpoch{0};
        /// View epoch of the content currently held by the result image (the low-res preview
        /// that seeds the progressive HQ buffer). Used to avoid seeding an HQ frame from a
        /// stale-view preview, which would produce torn (mixed-view) progressive frames during
        /// rapid window resizing.
        std::atomic<uint64_t> m_lastLowResPreviewViewEpoch{0};
        async_rendering::RenderStamp m_lastLowResPreviewStamp{};
        uint64_t m_lastLowResPreviewParamGeneration{0};
        uint32_t m_lastLowResPreviewWidth{0};
        uint32_t m_lastLowResPreviewHeight{0};
        bool m_hasLowResPreview{false};
        bool m_asyncInitialized{false};
        bool m_compilationInvalidated{false};
        bool m_cameraInputInvalidatedThisFrame{false};

        // Progressive rendering: reuse same buffer for all chunks in a frame
        async_rendering::FrameBuffer * m_asyncProgressiveBuffer{nullptr};
        std::atomic<bool> m_asyncProgressiveBufferSeeded{false};
        /// Preserve the result image when a progressive buffer has no compatible preview seed.
        std::atomic<bool> m_asyncProgressiveSeedUnavailable{false};
        std::atomic<uint64_t> m_asyncProgressiveEpoch{0};
        std::atomic<uint64_t> m_asyncProgressiveViewEpoch{0};
        /// GPU parameter-buffer generation the progressive buffer's HQ lines were rendered with.
        /// A mismatch against the live generation means a parameter upload landed mid-fill, so the
        /// buffer must be re-seeded to avoid a torn (old-params top / new-params bottom) frame.
        std::atomic<uint64_t> m_asyncProgressiveParamGeneration{0};

        // Async preview rendering state (separate from HQ progressive rendering)
        std::atomic<uint64_t> m_asyncPreviewEpoch{0};       ///< Current preview epoch for cancellation
        std::atomic<bool> m_asyncPreviewJobInFlight{false}; ///< True if preview job is executing
        std::atomic<uint64_t> m_asyncPreviewFrameId{0};     ///< Latest completed preview frame ID
        uint64_t m_asyncPreviewFrameCounter{0};             ///< Counter for generating unique frame IDs
        std::chrono::steady_clock::time_point m_asyncPreviewEnqueueTime{}; ///< For latency tracking

        // Streaming preview state (tight render loop during parameter drag)
        std::atomic<bool> m_streamingPreviewActive{false}; ///< True while streaming loop should run
        std::atomic<bool> m_streamingJobInFlight{false};   ///< True while streaming coroutine is executing
        std::atomic<bool> m_streamingFrameConsumed{true};  ///< Handshake: UI thread sets true after resample

        // Framebuffer preservation during resize (prevents flicker)
        bool m_preserveContentDuringResize{false}; ///< Keep displaying old texture during resize
        bool m_deferredResizePending{false}; ///< Buffer reallocation deferred until render completes
    };
}
