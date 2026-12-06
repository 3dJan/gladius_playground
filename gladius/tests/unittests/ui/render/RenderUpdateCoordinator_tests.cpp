#include "ui/render/RenderUpdateCoordinator.h"

#include <gtest/gtest.h>

#include <optional>

namespace gladius::ui::async_rendering::tests
{
    namespace
    {
        [[nodiscard]] std::optional<RenderTaskRequest> findStartedTask(RenderUpdateDecision const & decision,
                                                                       RenderTaskType type)
        {
            for (auto const & command : decision.commands)
            {
                if (command.type == RenderCommandType::StartTask && command.task.type == type)
                {
                    return command.task;
                }
            }
            return std::nullopt;
        }

        [[nodiscard]] bool hasCommand(RenderUpdateDecision const & decision, RenderCommandType type)
        {
            for (auto const & command : decision.commands)
            {
                if (command.type == type)
                {
                    return true;
                }
            }
            return false;
        }

        [[nodiscard]] bool hasStartedTask(RenderUpdateDecision const & decision, RenderTaskType type)
        {
            return findStartedTask(decision, type).has_value();
        }

        [[nodiscard]] RenderTaskResult completed(RenderTaskRequest const & request,
                                                 bool producedDisplayFrame = false,
                                                 bool completedFrame = false)
        {
            return RenderTaskResult{.requestId = request.requestId,
                                    .type = request.type,
                                    .stamp = request.stamp,
                                    .status = RenderTaskStatus::Completed,
                                    .durationNs = 200'000'000,
                                    .producedDisplayFrame = producedDisplayFrame,
                                    .completedFrame = completedFrame};
        }

        [[nodiscard]] RenderTaskResult failed(RenderTaskRequest const & request)
        {
            auto result = completed(request);
            result.status = RenderTaskStatus::Failed;
            return result;
        }

        [[nodiscard]] RenderTaskResult cancelled(RenderTaskRequest const & request)
        {
            auto result = completed(request);
            result.status = RenderTaskStatus::Cancelled;
            return result;
        }

        void completePreview(RenderUpdateCoordinator & coordinator, RenderUpdateDecision & decision)
        {
            auto const preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
            ASSERT_TRUE(preview.has_value());
            decision = coordinator.completeTask(completed(*preview, true, true));
        }

        void completeInteractivePreview(RenderUpdateCoordinator & coordinator,
                                        RenderUpdateDecision & decision)
        {
            completePreview(coordinator, decision);
            EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));
            decision = coordinator.tick();
        }

        [[nodiscard]] RealtimeRaymarchConfig forcedRealtimeConfig()
        {
            RealtimeRaymarchConfig config{};
            config.mode = RealtimeRaymarchMode::Force;
            return config;
        }

        [[nodiscard]] RealtimeRaymarchSample fullFrameSample(float durationMs)
        {
            return RealtimeRaymarchSample{.durationMs = durationMs,
                                          .width = 640,
                                          .height = 480,
                                          .renderedLines = 480,
                                          .totalLines = 480,
                                          .completedFrame = true,
                                          .cancelled = false};
        }

        [[nodiscard]] RealtimeRaymarchSample progressiveChunkSample(float durationMs)
        {
            return RealtimeRaymarchSample{.durationMs = durationMs,
                                          .width = 640,
                                          .height = 480,
                                          .renderedLines = 48,
                                          .totalLines = 480,
                                          .completedFrame = false,
                                          .cancelled = false};
        }

        /// Drives the coordinator through the static pipeline until a fast progressive estimate
        /// admits an async static full-frame probe, and the completed probe unlocks Auto exact interaction.
        /// Call immediately after configureViewport(), passing its returned decision.
        void primeAutoRealtimeAdmission(RenderUpdateCoordinator & coordinator,
                                        RenderUpdateDecision const & viewportDecision)
        {
            auto decision = viewportDecision;
            completePreview(coordinator, decision);
            auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
            ASSERT_TRUE(bbox.has_value());
            decision = coordinator.completeTask(completed(*bbox));
            auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
            ASSERT_TRUE(sdf.has_value());
            decision = coordinator.completeTask(completed(*sdf));
            auto hq = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
            ASSERT_TRUE(hq.has_value());
            coordinator.recordStaticProgressiveSample(progressiveChunkSample(5.0f));
            decision = coordinator.completeTask(completed(*hq));
            auto staticFullFrame = findStartedTask(decision, RenderTaskType::StaticFullFrameProbe);
            ASSERT_TRUE(staticFullFrame.has_value());
            coordinator.recordStaticFullFrameSample(fullFrameSample(50.0f));
            [[maybe_unused]] auto const finalDecision =
                coordinator.completeTask(completed(*staticFullFrame, true, true));
        }
    }

    TEST(RenderUpdateCoordinator, PreviewQualityChange_UpdatesDimensionsWithoutChangingFreshness)
    {
        RenderUpdateCoordinator coordinator;
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto decision = coordinator.notifyCameraChanged();
        auto preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());
        EXPECT_EQ(preview->width, 320u);
        EXPECT_EQ(preview->height, 240u);

        auto const before = coordinator.latestStamp();
        EXPECT_FALSE(coordinator.updateInteractivePreviewQuality(0.48f, 0.02f, 0.5f, 5.0f));
        EXPECT_FLOAT_EQ(coordinator.interactivePreviewQualityTarget(), 0.48f);
        EXPECT_TRUE(coordinator.updateInteractivePreviewQuality(0.46f, 0.02f, 0.5f, 5.0f));
        auto const after = coordinator.latestStamp();
        EXPECT_EQ(after.sceneEpoch, before.sceneEpoch);
        EXPECT_EQ(after.parameterEpoch, before.parameterEpoch);
        EXPECT_EQ(after.viewEpoch, before.viewEpoch);
        EXPECT_EQ(after.viewportEpoch, before.viewportEpoch);
        EXPECT_EQ(after.qualityEpoch, before.qualityEpoch);

        decision = coordinator.notifyCameraChanged(true);
        preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());
        EXPECT_EQ(preview->width, 294u);
        EXPECT_EQ(preview->height, 221u);

        decision = coordinator.startDisplayTask(RenderTaskType::ProgressiveHighQualityChunk);
        auto const highQuality = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(highQuality.has_value());
        EXPECT_EQ(highQuality->width, 640u);
        EXPECT_EQ(highQuality->height, 480u);
    }

    TEST(RenderUpdateCoordinator, StaticCatchUp_WithoutPreview_RendersLowResolutionBeforeGeometryAndHighQuality)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640u, 480u);
        auto const preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);

        ASSERT_TRUE(preview.has_value());
        EXPECT_LT(preview->width, 640u);
        EXPECT_LT(preview->height, 480u);
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::StaticFullFrameProbe));

        decision = coordinator.tick();
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));

        decision = coordinator.completeTask(completed(*preview, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
    }

    TEST(RenderUpdateCoordinator, StaticCatchUp_WithFailedOrStalePreview_DoesNotStartHighQuality)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640u, 480u);
        auto preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());

        (void) coordinator.completeTask(failed(*preview));
        decision = coordinator.tick();
        preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));

        decision = coordinator.configureViewport(800u, 600u);
        auto const resizedPreview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(resizedPreview.has_value());
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));

        decision = coordinator.completeTask(completed(*preview, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));

        decision = coordinator.completeTask(completed(*resizedPreview, true, true));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
    }

    TEST(RenderUpdateCoordinator, PreviewDimensions_RespectWebGpuLimits)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.setInteractivePreviewDimensionLimits(4096u, 10u * 1024u * 1024u);
        ASSERT_FALSE(coordinator.configureViewport(16000u, 16000u).commands.empty());

        auto const decision = coordinator.notifyCameraChanged();
        auto const preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);

        ASSERT_TRUE(preview.has_value());
        EXPECT_LE(preview->width, 4096u);
        EXPECT_LE(preview->height, 4096u);
        EXPECT_LE(static_cast<std::uint64_t>(preview->width) * preview->height,
                  10u * 1024u * 1024u);
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithAutoLearning_StartsLowResolutionPreview)
    {
        RenderUpdateCoordinator coordinator;
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());
        auto const before = coordinator.latestStamp();

        auto const decision = coordinator.notifyCameraChanged();
        auto const after = coordinator.latestStamp();

        EXPECT_EQ(after.sceneEpoch, before.sceneEpoch);
        EXPECT_EQ(after.parameterEpoch, before.parameterEpoch);
        EXPECT_EQ(after.viewportEpoch, before.viewportEpoch);
        EXPECT_EQ(after.viewEpoch, before.viewEpoch + 1u);
        EXPECT_EQ(coordinator.interactionState(), RenderInteractionState::CameraInteracting);
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
    }

    TEST(RenderUpdateCoordinator, CameraInteractionStarted_FromStatic_ResumesInteractiveScheduling)
    {
        RenderUpdateCoordinator coordinator;
        auto initialDecision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, initialDecision);
        auto const before = coordinator.latestStamp();

        auto const decision = coordinator.notifyCameraInteractionStarted();

        EXPECT_EQ(coordinator.latestStamp().viewEpoch, before.viewEpoch);
        EXPECT_EQ(coordinator.interactionState(), RenderInteractionState::CameraInteracting);
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithAutoPreviewInFlight_KeepsCurrentFrame)
    {
        RenderUpdateCoordinator coordinator;
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto decision = coordinator.notifyCameraChanged();
        ASSERT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));

        decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithReplacementEnabled_StartsLatestInteractiveFrame)
    {
        RenderUpdateCoordinator coordinator;
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto firstDecision = coordinator.notifyCameraChanged();
        auto firstFrame = findStartedTask(firstDecision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(firstFrame.has_value());

        auto secondDecision = coordinator.notifyCameraChanged(true);
        auto secondFrame = findStartedTask(secondDecision, RenderTaskType::LowResolutionPreview);

        ASSERT_TRUE(secondFrame.has_value());
        EXPECT_NE(secondFrame->requestId, firstFrame->requestId);
        EXPECT_TRUE(matches(secondFrame->stamp,
                            coordinator.latestStamp(),
                            RenderStampMask::displayFrame()));
    }

    TEST(RenderUpdateCoordinator, RenderSettingsChanged_PreservesModelStateAndStartsFreshFrame)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.tick();
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        auto frame = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(frame.has_value());
        decision = coordinator.completeTask(completed(*frame, true, true));
        ASSERT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));
        ASSERT_TRUE(coordinator.isHeavyGeometryCurrent());
        auto const before = coordinator.latestStamp();

        decision = coordinator.notifyRenderSettingsChanged();
        auto const after = coordinator.latestStamp();

        EXPECT_EQ(after.sceneEpoch, before.sceneEpoch);
        EXPECT_EQ(after.parameterEpoch, before.parameterEpoch);
        EXPECT_EQ(after.viewEpoch, before.viewEpoch);
        EXPECT_EQ(after.viewportEpoch, before.viewportEpoch);
        EXPECT_EQ(after.qualityEpoch, before.qualityEpoch + 1u);
        EXPECT_TRUE(coordinator.isHeavyGeometryCurrent());
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));

        completePreview(coordinator, decision);
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
    }

    TEST(RenderUpdateCoordinator, StaticCatchUp_AfterFastProgressiveEstimate_StartsStaticFullFrameProbe)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        auto progressive = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(progressive.has_value());

        coordinator.recordStaticProgressiveSample(progressiveChunkSample(5.0f));

        decision = coordinator.completeTask(completed(*progressive));

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::StaticFullFrameProbe));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
    }

    TEST(RenderUpdateCoordinator, StaticCatchUp_WithResizePending_DoesNotStartStaticFullFrameProbe)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        auto progressive = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(progressive.has_value());

        coordinator.recordStaticProgressiveSample(progressiveChunkSample(5.0f));
        async_rendering::RealtimeRaymarchGuards guards{};
        guards.resizePending = true;
        coordinator.setRealtimeGuards(guards);

        decision = coordinator.completeTask(completed(*progressive));

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::StaticFullFrameProbe));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
    }

    TEST(RenderUpdateCoordinator, StaticCatchUp_AfterSlowProgressiveEstimate_ContinuesProgressive)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        auto progressive = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(progressive.has_value());

        coordinator.recordStaticProgressiveSample(progressiveChunkSample(12.0f));

        decision = coordinator.completeTask(completed(*progressive));

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::StaticFullFrameProbe));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_AfterFastProgressiveEstimateBeforeStaticProbe_ComesFromPreview)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        auto progressive = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(progressive.has_value());

        coordinator.recordStaticProgressiveSample(progressiveChunkSample(5.0f));
        decision = coordinator.completeTask(completed(*progressive));
        ASSERT_TRUE(hasStartedTask(decision, RenderTaskType::StaticFullFrameProbe));
        EXPECT_FALSE(coordinator.isRealtimeActive());

        decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::StaticFullFrameProbe));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithForcedRealtime_RendersPreviewBeforeRealtime)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto decision = coordinator.notifyCameraChanged();

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(coordinator.isPreviewRequired());

        completeInteractivePreview(coordinator, decision);

        EXPECT_FALSE(coordinator.isPreviewRequired());
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithForcedRealtimeInFlight_KeepsCurrentFrameWithoutPreview)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto decision = coordinator.notifyCameraChanged();
        completeInteractivePreview(coordinator, decision);
        ASSERT_TRUE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));

        decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithAutoRealtimeAfterFastSamples_RendersPreviewBeforeRealtime)
    {
        RenderUpdateCoordinator coordinator;
        auto const viewportDecision = coordinator.configureViewport(640, 480);
        ASSERT_FALSE(viewportDecision.commands.empty());
        primeAutoRealtimeAdmission(coordinator, viewportDecision);

        auto decision = coordinator.notifyCameraChanged();

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(coordinator.isAutoPreviewFallbackActive());

        completeInteractivePreview(coordinator, decision);

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithAutoRealtimeInFlight_KeepsCurrentFrameWithoutPreview)
    {
        RenderUpdateCoordinator coordinator;
        auto const viewportDecision = coordinator.configureViewport(640, 480);
        ASSERT_FALSE(viewportDecision.commands.empty());
        primeAutoRealtimeAdmission(coordinator, viewportDecision);

        auto decision = coordinator.notifyCameraChanged();
        completeInteractivePreview(coordinator, decision);
        ASSERT_TRUE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));

        decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithAutoRealtimeGuardBlocker_FallsBackToPreview)
    {
        RenderUpdateCoordinator coordinator;
        auto const viewportDecision = coordinator.configureViewport(640, 480);
        ASSERT_FALSE(viewportDecision.commands.empty());
        primeAutoRealtimeAdmission(coordinator, viewportDecision);
        async_rendering::RealtimeRaymarchGuards guards{};
        guards.hardBlocker = true;
        coordinator.setRealtimeGuards(guards);

        auto const decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
        EXPECT_TRUE(coordinator.isAutoPreviewFallbackActive());
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithAutoPreviewFallbackLatch_StaysPreviewUntilGestureEnds)
    {
        RenderUpdateCoordinator coordinator;
        auto const viewportDecision = coordinator.configureViewport(640, 480);
        ASSERT_FALSE(viewportDecision.commands.empty());
        primeAutoRealtimeAdmission(coordinator, viewportDecision);
        async_rendering::RealtimeRaymarchGuards guards{};
        guards.hardBlocker = true;
        coordinator.setRealtimeGuards(guards);

        auto decision = coordinator.notifyCameraChanged();
        auto preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());
        EXPECT_TRUE(coordinator.isAutoPreviewFallbackActive());

        coordinator.setRealtimeGuards(async_rendering::RealtimeRaymarchGuards{});
        decision = coordinator.completeTask(completed(*preview, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));

        decision = coordinator.notifyCameraChanged();
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(coordinator.isAutoPreviewFallbackActive());

        (void) coordinator.notifyCameraInteractionEnded();
        EXPECT_FALSE(coordinator.isAutoPreviewFallbackActive());
    }

    TEST(RenderUpdateCoordinator, CameraInteractionEnded_WithAutoRealtimeCurrentHq_KeepsCurrentFrame)
    {
        RenderUpdateCoordinator coordinator;
        auto const viewportDecision = coordinator.configureViewport(640, 480);
        ASSERT_FALSE(viewportDecision.commands.empty());
        primeAutoRealtimeAdmission(coordinator, viewportDecision);

        auto decision = coordinator.notifyCameraChanged();
        completeInteractivePreview(coordinator, decision);
        auto realtime = findStartedTask(decision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(realtime.has_value());

        decision = coordinator.completeTask(completed(*realtime, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));

        decision = coordinator.notifyCameraInteractionEnded();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, CameraInteractionEnded_WithStaleAutoRealtime_PresentsOldViewAndStartsPreview)
    {
        RenderUpdateCoordinator coordinator;
        auto const viewportDecision = coordinator.configureViewport(640, 480);
        ASSERT_FALSE(viewportDecision.commands.empty());
        primeAutoRealtimeAdmission(coordinator, viewportDecision);

        auto decision = coordinator.notifyCameraChanged();
        completeInteractivePreview(coordinator, decision);
        auto realtime = findStartedTask(decision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(realtime.has_value());

        decision = coordinator.notifyCameraChanged();
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));

        decision = coordinator.completeTask(completed(*realtime, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));
        EXPECT_FALSE(hasCommand(decision, RenderCommandType::DiscardTaskResult));

        decision = coordinator.notifyCameraInteractionEnded();

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithForcedRealtimeAndCurrentHq_EndsInteractionWithoutExtraHq)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        auto initialDecision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, initialDecision);

        auto decision = coordinator.notifyCameraChanged();
        completeInteractivePreview(coordinator, decision);
        auto realtime = findStartedTask(decision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(realtime.has_value());

        decision = coordinator.completeTask(completed(*realtime, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));

        decision = coordinator.notifyCameraInteractionEnded();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithForcedRealtimeGuardBlocker_StartsPreview)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        async_rendering::RealtimeRaymarchGuards guards{};
        guards.hardBlocker = true;
        coordinator.setRealtimeGuards(guards);
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto const decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, CameraChanged_WithResizePendingEvenForcedRealtime_KeepsCurrentFrame)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        async_rendering::RealtimeRaymarchGuards guards{};
        guards.resizePending = true;
        coordinator.setRealtimeGuards(guards);
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto const decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, FailedForcedRealtime_DoesNotFallbackToPreviewWhileGuarded)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto decision = coordinator.notifyCameraChanged();
        completeInteractivePreview(coordinator, decision);
        auto realtime = findStartedTask(decision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(realtime.has_value());

        decision = coordinator.completeTask(failed(*realtime));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));

        async_rendering::RealtimeRaymarchGuards guards{};
        guards.hardBlocker = true;
        coordinator.setRealtimeGuards(guards);
        decision = coordinator.tick();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, ParameterDrag_WithForcedRealtime_RendersPreviewBeforeRealtime)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto decision = coordinator.notifyParameterChanged(true);

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ParameterUpload));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));

        completeInteractivePreview(coordinator, decision);

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
    }

    TEST(RenderUpdateCoordinator, EmbeddedParameterChange_DoesNotCreateUploadTask)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto const before = coordinator.latestStamp();
        auto frameDecision = coordinator.startDisplayTask(RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(hasStartedTask(frameDecision, RenderTaskType::RealtimeFullFrame));

        auto const decision = coordinator.notifyEmbeddedParameterChanged(true);
        auto const after = coordinator.latestStamp();

        EXPECT_EQ(after.sceneEpoch, before.sceneEpoch + 1u);
        EXPECT_EQ(after.parameterEpoch, before.parameterEpoch + 1u);

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ParameterUpload));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));

        frameDecision = coordinator.startDisplayTask(RenderTaskType::RealtimeFullFrame);
        EXPECT_TRUE(hasStartedTask(frameDecision, RenderTaskType::RealtimeFullFrame));
    }

    TEST(RenderUpdateCoordinator, RepeatedEmbeddedParameterChanges_AllowLatestInteractiveFrame)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto firstDecision = coordinator.startDisplayTask(RenderTaskType::RealtimeFullFrame);
        auto firstFrame = findStartedTask(firstDecision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(firstFrame.has_value());

        (void) coordinator.notifyEmbeddedParameterChanged(true);
        auto secondDecision = coordinator.startDisplayTask(RenderTaskType::RealtimeFullFrame);
        auto secondFrame = findStartedTask(secondDecision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(secondFrame.has_value());
        EXPECT_NE(secondFrame->requestId, firstFrame->requestId);

        (void) coordinator.notifyEmbeddedParameterChanged(true);
        auto thirdDecision = coordinator.startDisplayTask(RenderTaskType::RealtimeFullFrame);
        auto thirdFrame = findStartedTask(thirdDecision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(thirdFrame.has_value());
        EXPECT_NE(thirdFrame->requestId, secondFrame->requestId);
        EXPECT_TRUE(matches(thirdFrame->stamp,
                            coordinator.latestStamp(),
                            RenderStampMask::displayFrame()));
    }

    TEST(RenderUpdateCoordinator, ParameterDrag_WithForcedRealtimeGuardBlocker_StartsPreview)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());
        async_rendering::RealtimeRaymarchGuards guards{};
        guards.hardBlocker = true;
        coordinator.setRealtimeGuards(guards);

        auto const decision = coordinator.notifyParameterChanged(true);

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ParameterUpload));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, ContinuousParameterDrag_WithForcedRealtimeInFlight_RendersLatestPreviewBeforeRefinement)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.configureRealtime(forcedRealtimeConfig());
        ASSERT_FALSE(coordinator.configureViewport(640, 480).commands.empty());

        auto decision = coordinator.notifyParameterChanged(true);
        auto firstUpload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(firstUpload.has_value());
        completeInteractivePreview(coordinator, decision);
        auto firstRealtime = findStartedTask(decision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(firstRealtime.has_value());

        decision = coordinator.notifyParameterChanged(true);
        auto const latestStamp = coordinator.latestStamp();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));

        decision = coordinator.completeTask(completed(*firstUpload));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));

        decision = coordinator.tick();
        auto latestUpload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(latestUpload.has_value());
        EXPECT_TRUE(matches(latestUpload->stamp, latestStamp, RenderStampMask::heavyGeometryTask()));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));

        decision = coordinator.completeTask(completed(*firstRealtime, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));

        decision = coordinator.completeTask(completed(*latestUpload));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));

        decision = coordinator.tick();
        auto latestPreview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(latestPreview.has_value());
        EXPECT_TRUE(matches(latestPreview->stamp, latestStamp, RenderStampMask::displayFrame()));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));

        completeInteractivePreview(coordinator, decision);

        auto latestRealtime = findStartedTask(decision, RenderTaskType::RealtimeFullFrame);
        ASSERT_TRUE(latestRealtime.has_value());
        EXPECT_TRUE(matches(latestRealtime->stamp, latestStamp, RenderStampMask::displayFrame()));
    }

    TEST(RenderUpdateCoordinator, ParameterDrag_StartsUploadAndPreviewButDefersHeavyTasks)
    {
        RenderUpdateCoordinator coordinator;
        auto const before = coordinator.latestStamp();

        auto const decision = coordinator.notifyParameterChanged(true);
        auto const after = coordinator.latestStamp();

        EXPECT_EQ(after.sceneEpoch, before.sceneEpoch);
        EXPECT_EQ(after.parameterEpoch, before.parameterEpoch + 1u);
        EXPECT_EQ(coordinator.interactionState(), RenderInteractionState::ParameterInteracting);
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ParameterUpload));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
    }

    TEST(RenderUpdateCoordinator, ParameterDrag_WithUploadInFlight_CoalescesToLatestUpload)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.notifyParameterChanged(true);
        auto firstUpload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(firstUpload.has_value());

        decision = coordinator.notifyParameterChanged(true);
        auto const latest = coordinator.latestStamp();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ParameterUpload));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));

        decision = coordinator.completeTask(completed(*firstUpload));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));

        decision = coordinator.tick();
        auto latestUpload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(latestUpload.has_value());
        EXPECT_TRUE(matches(latestUpload->stamp, latest, RenderStampMask::heavyGeometryTask()));
    }

    TEST(RenderUpdateCoordinator, ContinuousParameterDrag_WithStaleAutoPreview_CompletesLatestPreview)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.notifyParameterChanged(true);
        auto firstUpload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(firstUpload.has_value());
        auto firstPreview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(firstPreview.has_value());

        decision = coordinator.notifyParameterChanged(true);
        auto const latestStamp = coordinator.latestStamp();
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));

        decision = coordinator.completeTask(completed(*firstUpload));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));

        decision = coordinator.completeTask(completed(*firstPreview, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));

        decision = coordinator.tick();
        auto latestUpload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(latestUpload.has_value());
        EXPECT_TRUE(matches(latestUpload->stamp, latestStamp, RenderStampMask::heavyGeometryTask()));
        auto latestPreview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(latestPreview.has_value());
        EXPECT_TRUE(matches(latestPreview->stamp, latestStamp, RenderStampMask::displayFrame()));

        decision = coordinator.completeTask(completed(*latestUpload));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
    }

    TEST(RenderUpdateCoordinator, ParameterChanged_AfterRealtimeLearning_ResetsToProgressiveStaticLearning)
    {
        RenderUpdateCoordinator coordinator;
        coordinator.recordStaticFullFrameSample(fullFrameSample(15.0f));
        coordinator.recordStaticFullFrameSample(fullFrameSample(16.0f));
        coordinator.recordStaticFullFrameSample(fullFrameSample(17.0f));
        ASSERT_TRUE(coordinator.isRealtimeActive());

        auto decision = coordinator.notifyParameterChanged(false);
        auto upload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(upload.has_value());
        EXPECT_FALSE(coordinator.isRealtimeActive());

        decision = coordinator.completeTask(completed(*upload));
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
    }

    TEST(RenderUpdateCoordinator, ActiveParameterChanged_AfterFastAutoSample_ResetsInteractionAdmission)
    {
        RenderUpdateCoordinator coordinator;
        auto const viewportDecision = coordinator.configureViewport(640, 480);
        ASSERT_FALSE(viewportDecision.commands.empty());
        primeAutoRealtimeAdmission(coordinator, viewportDecision);

        auto decision = coordinator.notifyParameterChanged(true);
        auto upload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(upload.has_value());
        auto preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());

        [[maybe_unused]] auto const uploadDecision = coordinator.completeTask(completed(*upload));
        [[maybe_unused]] auto const previewDecision = coordinator.completeTask(completed(*preview, true, true));

        decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::RealtimeFullFrame));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
    }

    TEST(RenderUpdateCoordinator, StaticCatchUp_AfterParameterEdit_SequencesUploadBboxSdfThenHq)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.notifyParameterChanged(true);
        auto upload = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(upload.has_value());
        auto const preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());

        decision = coordinator.completeTask(completed(*upload));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        decision = coordinator.completeTask(completed(*preview, true, true));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));

        decision = coordinator.notifyParameterInteractionEnded();
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());
        EXPECT_TRUE(coordinator.isBoundingBoxCurrent());
        EXPECT_FALSE(coordinator.isHeavyGeometryCurrent());

        decision = coordinator.completeTask(completed(*sdf));
        auto hq = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(hq.has_value());
        EXPECT_TRUE(coordinator.isHeavyGeometryCurrent());
        EXPECT_TRUE(matches(hq->stamp, coordinator.latestStamp(), RenderStampMask::displayFrame()));
    }

    TEST(RenderUpdateCoordinator, CameraBackpressure_PresentsOldViewAndSchedulesLatestPreview)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.notifyCameraChanged();
        auto preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());

        decision = coordinator.notifyCameraChanged();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::LowResolutionPreview));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));

        decision = coordinator.completeTask(completed(*preview, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));
        EXPECT_FALSE(hasCommand(decision, RenderCommandType::DiscardTaskResult));
        for (auto const & command : decision.commands)
        {
            if (command.type == RenderCommandType::PresentFrame)
            {
                EXPECT_FALSE(command.presentationMask.view);
                EXPECT_TRUE(command.presentationMask.scene);
                EXPECT_TRUE(command.presentationMask.parameters);
                EXPECT_TRUE(command.presentationMask.viewport);
                EXPECT_TRUE(command.presentationMask.quality);
            }
        }

        decision = coordinator.tick();
        auto latestPreview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(latestPreview.has_value());
        EXPECT_TRUE(matches(latestPreview->stamp, coordinator.latestStamp(), RenderStampMask::displayFrame()));
    }

    TEST(RenderUpdateCoordinator, CameraInteractionEnded_WithCurrentHeavyGeometry_StartsHqForLatestView)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.tick();
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        auto initialHq = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(initialHq.has_value());
        ASSERT_TRUE(coordinator.isHeavyGeometryCurrent());
        decision = coordinator.completeTask(completed(*initialHq, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));

        decision = coordinator.notifyCameraChanged();
        auto preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));

        decision = coordinator.completeTask(completed(*preview, true, true));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::PresentFrame));

        decision = coordinator.notifyCameraInteractionEnded();
        auto hq = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(hq.has_value());
        EXPECT_TRUE(coordinator.isHeavyGeometryCurrent());
        EXPECT_TRUE(matches(hq->stamp, coordinator.latestStamp(), RenderStampMask::displayFrame()));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
    }

    TEST(RenderUpdateCoordinator, StructuralModelChanged_StaleDisplayResultIsDiscarded)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.notifyCameraChanged();
        auto preview = findStartedTask(decision, RenderTaskType::LowResolutionPreview);
        ASSERT_TRUE(preview.has_value());

        decision = coordinator.notifyStructuralModelChanged();
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ProgramCompilation));

        decision = coordinator.completeTask(completed(*preview, true, true));

        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));
        EXPECT_FALSE(hasCommand(decision, RenderCommandType::PresentFrame));
    }

    TEST(RenderUpdateCoordinator, ProgramCompilationCompleted_AfterStructuralChange_StartsParameterUpload)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.notifyStructuralModelChanged();

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ProgramCompilation));

        decision = coordinator.notifyProgramCompilationCompleted();

        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ParameterUpload));
    }

    TEST(RenderUpdateCoordinator, StaticTick_WithFreshHeavyTasks_DoesNotStartDuplicateHqWhileInFlight)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.tick();
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        auto hq = findStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk);
        ASSERT_TRUE(hq.has_value());

        decision = coordinator.tick();

        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));
    }

    TEST(RenderUpdateCoordinator, FailedBoundingBox_DoesNotAdvanceToSdfAndCanRetry)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.tick();
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        decision = coordinator.completeTask(failed(*bbox));

        EXPECT_TRUE(hasCommand(decision, RenderCommandType::DiscardTaskResult));
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));

        decision = coordinator.tick();
        auto retry = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(retry.has_value());
        EXPECT_NE(retry->requestId, bbox->requestId);
    }

    TEST(RenderUpdateCoordinator, Tick_WithOrphanedStaleTask_ReclaimsAndReschedules)
    {
        RenderUpdateCoordinator coordinator;

        // Start a parameter upload and "leak" it: the translation layer never drives it back to a
        // terminal completeTask()/failTask(). This models a missed completion on one of
        // RenderWindow's many early-return paths.
        auto decision = coordinator.notifyParameterChanged(false);
        auto orphan = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(orphan.has_value());

        // A second parameter change makes the orphan stale and resets the upload requirement, but
        // the stamp-agnostic hasAnyInFlight() guard lets the orphan block a fresh upload.
        decision = coordinator.notifyParameterChanged(false);
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::ParameterUpload));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));

        // tick() reconciles the stale orphan and reschedules the upload for the latest stamp,
        // instead of staying wedged until some unrelated event clears the orphan.
        decision = coordinator.tick();
        auto rescheduled = findStartedTask(decision, RenderTaskType::ParameterUpload);
        ASSERT_TRUE(rescheduled.has_value());
        EXPECT_NE(rescheduled->requestId, orphan->requestId);
        EXPECT_TRUE(
          matches(rescheduled->stamp, coordinator.latestStamp(), RenderStampMask::heavyGeometryTask()));
    }

    TEST(RenderUpdateCoordinator, Tick_WithCurrentInFlightHeavyTask_DoesNotReclaimOrDuplicate)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.tick();
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());

        // The bbox is current and still legitimately running; reconciliation must leave it alone
        // and must not start a duplicate.
        decision = coordinator.tick();
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::BoundingBoxUpdate));
        EXPECT_TRUE(hasCommand(decision, RenderCommandType::KeepCurrentFrame));

        // Completing it still advances the pipeline, proving the entry was never reclaimed.
        decision = coordinator.completeTask(completed(*bbox));
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
    }

    TEST(RenderUpdateCoordinator, CompleteTask_CancelledSdfPrecomputation_DoesNotMarkSdfCurrentAndReschedules)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());
        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        // A cancelled bake leaves the backend texture invalidated, so the coordinator must not
        // treat it as current; the static catch-up reschedules the bake on the next tick.
        decision = coordinator.completeTask(cancelled(*sdf));
        EXPECT_FALSE(coordinator.isSdfCurrent());

        decision = coordinator.tick();
        auto rescheduled = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(rescheduled.has_value());
        EXPECT_NE(rescheduled->requestId, sdf->requestId);

        decision = coordinator.completeTask(completed(*rescheduled));
        EXPECT_TRUE(coordinator.isSdfCurrent());
        EXPECT_TRUE(hasStartedTask(decision, RenderTaskType::ProgressiveHighQualityChunk));
    }

    TEST(RenderUpdateCoordinator, CompleteTask_FailedSdfPrecomputation_DoesNotMarkSdfCurrentAndReschedules)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());
        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(failed(*sdf));
        EXPECT_FALSE(coordinator.isSdfCurrent());

        decision = coordinator.tick();
        auto rescheduled = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(rescheduled.has_value());
        EXPECT_NE(rescheduled->requestId, sdf->requestId);

        decision = coordinator.completeTask(completed(*rescheduled));
        EXPECT_TRUE(coordinator.isSdfCurrent());
    }

    TEST(RenderUpdateCoordinator, CompleteTask_CompletedSdfPrecomputation_MarksSdfCurrent)
    {
        RenderUpdateCoordinator coordinator;
        auto decision = coordinator.configureViewport(640, 480);
        completePreview(coordinator, decision);
        auto bbox = findStartedTask(decision, RenderTaskType::BoundingBoxUpdate);
        ASSERT_TRUE(bbox.has_value());
        decision = coordinator.completeTask(completed(*bbox));
        auto sdf = findStartedTask(decision, RenderTaskType::SdfPrecomputation);
        ASSERT_TRUE(sdf.has_value());

        decision = coordinator.completeTask(completed(*sdf));
        EXPECT_TRUE(coordinator.isSdfCurrent());
        EXPECT_FALSE(hasStartedTask(decision, RenderTaskType::SdfPrecomputation));
    }
}
