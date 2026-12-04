#include "compute/RenderQualityTier.h"

#include "compute/BoundingBoxContracts.h"

#include <gtest/gtest.h>

namespace gladius::compute::tests
{
    namespace
    {
        [[nodiscard]] GpuDeviceProfile desktopProfile()
        {
            GpuDeviceProfile profile{};
            profile.available = true;
            profile.gpuTimestampsAvailable = true;
            profile.subgroupMaxSize = 32u;
            return profile;
        }

        [[nodiscard]] RenderQualityTier chooseAuto(GpuDeviceProfile const & profile)
        {
            return chooseQualityTier(profile, QualityTierSelection::Auto);
        }

        /// @brief Feeds the completions a calibration window ignores before it starts measuring.
        void claimWarmupSamples(QualityTierCalibration & calibration)
        {
            for (auto i = 0u; i < QualityTierCalibration::MIN_WARMUP_SAMPLES; ++i)
            {
                calibration.claimFrame();
                (void)calibration.addSample(1'000'000ull, 10.0);
            }
        }

        /// @brief Full frame area of a fitted viewport.
        [[nodiscard]] std::uint64_t areaOf(std::uint32_t const width, std::uint32_t const height)
        {
            return static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
        }
    }

    TEST(ChooseQualityTier_WithoutAnySignal_KeepsDesktopDefaults, UnknownAdapterSelectsHighTier)
    {
        GpuDeviceProfile profile{};

        EXPECT_EQ(chooseAuto(profile), RenderQualityTier::High);
    }

    TEST(ChooseQualityTier_MobileClassAdapter, SelectsLowTier)
    {
        auto profile = desktopProfile();
        profile.mobileClass = true;

        EXPECT_EQ(chooseAuto(profile), RenderQualityTier::Low);
    }

    TEST(ChooseQualityTier_UnmeasurableBrowserBuild, SelectsMediumTier)
    {
        auto profile = desktopProfile();
        profile.gpuTimestampsAvailable = false;

        EXPECT_EQ(chooseAuto(profile), RenderQualityTier::Medium);
    }

    TEST(ChooseQualityTier_NarrowSubgroups, SelectsMediumTier)
    {
        auto profile = desktopProfile();
        profile.subgroupMaxSize = 8u;

        EXPECT_EQ(chooseAuto(profile), RenderQualityTier::Medium);
    }

    TEST(ChooseQualityTier_MeasuredThroughput, OverridesStaticHeuristic)
    {
        // A driver that reports a desktop-class adapter but marches at phone throughput must be
        // treated as a phone; the measurement is the only signal that reflects real speed.
        // Thresholds are calibrated on the in-app probe convention (see RenderQualityTier.cpp):
        // 4.2 Gsteps/s is what the probe reports on an Apple AGX desktop with GPU timestamps,
        // about 0.8 Gsteps/s on the same desktop in Chrome, where a band's queue lifetime also
        // carries submission and readback.
        auto phoneThroughput = desktopProfile();
        phoneThroughput.measuredStepsPerSecond = 10.0e6;
        EXPECT_EQ(chooseAuto(phoneThroughput), RenderQualityTier::Low);

        auto igpuThroughput = desktopProfile();
        igpuThroughput.measuredStepsPerSecond = 1.2e9;
        EXPECT_EQ(chooseAuto(igpuThroughput), RenderQualityTier::Medium);

        auto desktopThroughput = desktopProfile();
        desktopThroughput.measuredStepsPerSecond = 4.214e9;
        EXPECT_EQ(chooseAuto(desktopThroughput), RenderQualityTier::High);

        // A browser build measures queue lifetime instead of the march, so the same desktop reads
        // several times slower. That basis has its own cutoffs: the 800 Msteps/s Chrome reported on
        // an Apple AGX desktop must stay clear of the phone cutoff, and a genuinely fast browser
        // still has to reach High.
        auto browserBasisDesktop = desktopProfile();
        browserBasisDesktop.gpuTimestampsAvailable = false;
        browserBasisDesktop.measuredStepsPerSecond = 800.4e6;
        EXPECT_EQ(chooseAuto(browserBasisDesktop), RenderQualityTier::Medium);

        auto browserBasisFast = desktopProfile();
        browserBasisFast.gpuTimestampsAvailable = false;
        browserBasisFast.measuredStepsPerSecond = 2.4e9;
        EXPECT_EQ(chooseAuto(browserBasisFast), RenderQualityTier::High);

        // A browser that marches at the 146 Msteps/s this build measured on a deliberately slowed
        // desktop is below the queue-basis phone cutoff and must drop to the cheapest settings.
        auto browserBasisPhone = desktopProfile();
        browserBasisPhone.gpuTimestampsAvailable = false;
        browserBasisPhone.measuredStepsPerSecond = 146.1e6;
        EXPECT_EQ(chooseAuto(browserBasisPhone), RenderQualityTier::Low);

        auto fastMobile = desktopProfile();
        fastMobile.mobileClass = true;
        fastMobile.measuredStepsPerSecond = 8.0e9;
        EXPECT_EQ(chooseAuto(fastMobile), RenderQualityTier::High);
    }

    TEST(MarchStepsPerSecond_QueueLifetimeSample, MatchesHarnessStepsPerSecond)
    {
        // SphereInACage at 512^2: 14873448 steps in 31.7 ms of queue lifetime.
        auto const rate = marchStepsPerSecond(14873448ull, 31.7);
        ASSERT_TRUE(rate.has_value());
        EXPECT_NEAR(4.69e8, *rate, 1.0e6);
    }

    TEST(MarchStepsPerSecond_WithoutUsableInputs, GivesNoSample)
    {
        // A metrics frame that marched nothing, and a submission that never reported a duration,
        // must both be rejected rather than reported as an infinitely fast device.
        EXPECT_FALSE(marchStepsPerSecond(0ull, 12.0).has_value());
        EXPECT_FALSE(marchStepsPerSecond(1000ull, 0.0).has_value());
        EXPECT_FALSE(marchStepsPerSecond(1000ull, -4.0).has_value());
    }

    TEST(QualityTierCalibration_BelowMinimumDeviceTime, KeepsAccumulating)
    {
        QualityTierCalibration calibration{};
        EXPECT_TRUE(calibration.wantsSample());

        // One sub-millisecond frame is dominated by submission overhead, so it is ignored
        // entirely rather than averaged in.
        EXPECT_FALSE(calibration.addSample(50'000ull, 0.6).has_value());
        EXPECT_FALSE(calibration.isSampled());
        EXPECT_EQ(calibration.sampledSteps(), 0ull);

        // A frame that reports seconds of queue time contains an idle gap, not device work.
        EXPECT_FALSE(calibration.addSample(20'000'000ull, 6'000.0).has_value());
        EXPECT_EQ(calibration.sampledBusyMs(), 0.0);
    }

    TEST(QualityTierCalibration_AcrossFrames, RatesTheFastestBand)
    {
        // Submission, the readback fence and the browser's deferred completion callback can only make
        // a band look slower than the device is, so the estimate is the best band of the window.
        QualityTierCalibration calibration{};
        claimWarmupSamples(calibration);

        calibration.claimFrame();
        EXPECT_FALSE(calibration.addSample(12'000'000ull, 12.0).has_value());
        calibration.claimFrame();
        EXPECT_FALSE(calibration.addSample(1'000'000ull, 12.0).has_value());
        calibration.claimFrame();
        auto const rate = calibration.addSample(12'000'000ull, 12.0);

        ASSERT_TRUE(rate.has_value());
        // Summing the window instead would report 25M steps in 36 ms, 30% below the real rate.
        EXPECT_EQ(calibration.bestBandSteps(), 12'000'000ull);
        EXPECT_NEAR(12.0, calibration.bestBandBusyMs(), 0.001);
        EXPECT_NEAR(1.0e9, *rate, 1.0);
        EXPECT_TRUE(calibration.isSampled());
        EXPECT_NEAR(*rate, calibration.measuredStepsPerSecond(), 1.0);
        // A complete window stops claiming the expensive metrics frames.
        EXPECT_FALSE(calibration.wantsSample());
        EXPECT_FALSE(calibration.addSample(9'000'000ull, 5.0).has_value());
        EXPECT_NEAR(1.0e9, calibration.measuredStepsPerSecond(), 1.0);
    }

    TEST(QualityTierCalibration_Warmup, IgnoresFramesBehindTheStartupBacklog)
    {
        // The first frames of a session wait behind pipeline compilation and the precomputed-SDF
        // prebake, so counting them would measure the device as slower than it is.
        QualityTierCalibration calibration{};
        for (auto i = 0u; i < QualityTierCalibration::MIN_WARMUP_SAMPLES; ++i)
        {
            calibration.claimFrame();
            EXPECT_FALSE(calibration.addSample(100'000'000ull, 40.0).has_value());
        }
        EXPECT_NEAR(0.0, calibration.sampledBusyMs(), 0.001);
        EXPECT_NEAR(0.0, calibration.sampledSteps(), 0.001);
        EXPECT_TRUE(calibration.wantsSample());
        // A frame rejected for its duration does not spend the warmup budget either.
        calibration.claimFrame();
        EXPECT_FALSE(calibration.addSample(100'000'000ull, 0.5).has_value());
        calibration.claimFrame();
        EXPECT_FALSE(calibration.addSample(100'000'000ull, 10.0).has_value());
        EXPECT_NEAR(10.0, calibration.sampledBusyMs(), 0.001);
    }

    TEST(QualityTierCalibration_SmallBands, CannotLowerTheEstimate)
    {
        // The tail of a progressive sequence is a few rows: real queue time, but almost all of it is
        // submission overhead. It may be counted, but it must not drag the estimate down.
        QualityTierCalibration calibration{};
        claimWarmupSamples(calibration);
        for (auto const steps : {20'000'000ull, 1'000ull, 1'000ull, 1'000ull})
        {
            calibration.claimFrame();
            (void)calibration.addSample(steps, steps == 20'000'000ull ? 12.0 : 6.0);
        }
        EXPECT_NEAR(20.0e6 / 0.012, calibration.measuredStepsPerSecond(), 1.0);
    }

    TEST(QualityTierCalibration_ClaimWindow, StopsAfterMaxFrames)
    {
        QualityTierCalibration calibration{};
        EXPECT_TRUE(calibration.wantsSample(2u));
        calibration.claimFrame();
        EXPECT_TRUE(calibration.wantsSample(2u));
        calibration.claimFrame();
        EXPECT_FALSE(calibration.wantsSample(2u));
    }

    TEST(QualityTierCalibration_ClaimWindow, StaysOpenUntilEnoughDeviceTimeIsMeasured)
    {
        // Browser chunks are a few milliseconds each, so a frame-count ceiling would close the
        // window before it held enough device time to describe a rate.
        QualityTierCalibration calibration{};
        claimWarmupSamples(calibration);
        for (auto i = 0u; i < QualityTierCalibration::MIN_SAMPLES + 2u; ++i)
        {
            calibration.claimFrame();
            ASSERT_FALSE(calibration.addSample(1'000'000ull, 5.0).has_value());
            EXPECT_TRUE(calibration.wantsSample());
        }
        // 5 ms browser bands only add up to device time slowly, so the window stays open.
        calibration.claimFrame();
        ASSERT_TRUE(calibration.addSample(1'000'000ull, 5.0).has_value());
        EXPECT_NEAR(QualityTierCalibration::MIN_BUSY_MS, calibration.sampledBusyMs(), 0.001);
        EXPECT_FALSE(calibration.wantsSample());
    }

    TEST(ChooseQualityTier_ExplicitSelection, IgnoresDeviceProfile)
    {
        GpuDeviceProfile profile{};
        profile.measuredStepsPerSecond = 50.0e9;

        EXPECT_EQ(chooseQualityTier(profile, QualityTierSelection::Low), RenderQualityTier::Low);
        EXPECT_EQ(chooseQualityTier(profile, QualityTierSelection::Medium), RenderQualityTier::Medium);
        EXPECT_EQ(chooseQualityTier(profile, QualityTierSelection::High), RenderQualityTier::High);
    }

    TEST(SettingsForQualityTier_HighTier, IsANoOpForEveryUserSetting)
    {
        auto const settings = settingsForQualityTier(RenderQualityTier::High);

        // Scales are relative to the user's own setting and step budgets/flags use 0 for
        // "keep", so the high tier must never change what a desktop user already configured.
        EXPECT_FLOAT_EQ(settings.renderScaleFactor, 1.0f);
        EXPECT_FLOAT_EQ(settings.previewScaleFactor, 1.0f);
        EXPECT_EQ(settings.maxRaySteps, 0u);
        EXPECT_EQ(settings.previewMaxRaySteps, 0u);
        EXPECT_EQ(settings.shadingFlags, 0u);
        EXPECT_EQ(settings.prebakeGridSize, 0u);
        // 0 keeps the shipped whole-frame browser dispatch.
        EXPECT_EQ(settings.browserDispatchPixels, 0u);
        EXPECT_EQ(settings.maxFramePixels, 16u * 1024u * 1024u);
    }

    TEST(SettingsForQualityTier_LowerTiers, NeverExceedHigherTierBudgets)
    {
        // The high tier signals "keep the caller's value" with zeroes, so monotonicity has to be
        // checked on the budgets that actually reach the marcher, not on the raw tables.
        auto const resolve = [](RenderQualityTier const tier)
        {
            RenderSettingsSnapshot settings{};
            applyQualityTierSettings(settings, settingsForQualityTier(tier));
            return settings;
        };
        auto const high = resolve(RenderQualityTier::High);
        auto const medium = resolve(RenderQualityTier::Medium);
        auto const low = resolve(RenderQualityTier::Low);

        auto const highSettings = settingsForQualityTier(RenderQualityTier::High);
        auto const mediumSettings = settingsForQualityTier(RenderQualityTier::Medium);
        auto const lowSettings = settingsForQualityTier(RenderQualityTier::Low);

        EXPECT_LE(lowSettings.renderScaleFactor, mediumSettings.renderScaleFactor);
        EXPECT_LE(mediumSettings.renderScaleFactor, highSettings.renderScaleFactor);
        EXPECT_LE(lowSettings.previewScaleFactor, mediumSettings.previewScaleFactor);
        EXPECT_LE(mediumSettings.previewScaleFactor, highSettings.previewScaleFactor);

        EXPECT_LE(low.maxRaySteps, medium.maxRaySteps);
        EXPECT_LE(medium.maxRaySteps, high.maxRaySteps);
        EXPECT_LE(low.previewMaxRaySteps, medium.previewMaxRaySteps);
        EXPECT_LE(lowSettings.maxFramePixels, mediumSettings.maxFramePixels);
        EXPECT_LE(mediumSettings.maxFramePixels, highSettings.maxFramePixels);
        EXPECT_LE(lowSettings.maxPreviewPixels, mediumSettings.maxPreviewPixels);
        EXPECT_LE(mediumSettings.maxPreviewPixels, highSettings.maxPreviewPixels);
        for (auto const * settings : {&mediumSettings, &lowSettings})
        {
            EXPECT_GT(settings->browserDispatchPixels, 0u);
            EXPECT_GT(settings->browserCanvasDprCap, 0.0f);
            EXPECT_LT(settings->browserCanvasDprCap, 3.0f);
        }
        EXPECT_FLOAT_EQ(highSettings.browserCanvasDprCap, 0.0f);
    }

    TEST(SettingsForQualityTier_BoundsKnobs, OnlyLowerTiersChunkTheComputeTasks)
    {
        auto const high = settingsForQualityTier(RenderQualityTier::High);
        EXPECT_EQ(high.boundsProbeResolution, 0u);
        EXPECT_EQ(high.boundsBatchPoints, 0u);
        EXPECT_EQ(high.boundsAnalysisSlabsPerStep, 0u);
        EXPECT_EQ(high.prebakeVoxelsPerSlab, 0u);
        EXPECT_FLOAT_EQ(high.boundsPumpBudgetMs, 0.0f);

        auto const medium = settingsForQualityTier(RenderQualityTier::Medium);
        auto const low = settingsForQualityTier(RenderQualityTier::Low);
        for (auto const * settings : {&medium, &low})
        {
            EXPECT_GE(settings->boundsProbeResolution, compute::MIN_INTERIM_BOUNDS_RESOLUTION);
            EXPECT_LE(settings->boundsProbeResolution, compute::DEFAULT_INTERIM_BOUNDS_RESOLUTION);
            EXPECT_GT(settings->boundsBatchPoints, 0u);
            EXPECT_GT(settings->boundsAnalysisSlabsPerStep, 0u);
            EXPECT_GT(settings->boundsPumpBudgetMs, 0.0f);
            // A voxel target below one grid plane would prebake a single z layer at a time.
            EXPECT_GE(settings->prebakeVoxelsPerSlab, 64u * 64u);
        }
        // Cheaper tiers must never ask for more compute than the tier above them.
        EXPECT_LE(low.boundsProbeResolution, medium.boundsProbeResolution);
        EXPECT_LE(low.boundsBatchPoints, medium.boundsBatchPoints);
        EXPECT_LE(low.boundsAnalysisSlabsPerStep, medium.boundsAnalysisSlabsPerStep);
        EXPECT_LE(low.boundsPumpBudgetMs, medium.boundsPumpBudgetMs);
        EXPECT_LE(low.prebakeVoxelsPerSlab, medium.prebakeVoxelsPerSlab);
    }

    TEST(ApplyQualityTierSettings_HighTier, LeavesUserSettingsUnchanged)
    {
        RenderSettingsSnapshot settings{};
        settings.quality = 1.5f;
        settings.maxRaySteps = 4096u;
        settings.previewMaxRaySteps = 2048u;
        settings.flags = RENDER_FLAG_FAST_AO;

        applyQualityTierSettings(settings, settingsForQualityTier(RenderQualityTier::High));

        EXPECT_FLOAT_EQ(settings.quality, 1.5f);
        EXPECT_EQ(settings.maxRaySteps, 4096u);
        EXPECT_EQ(settings.previewMaxRaySteps, 2048u);
        EXPECT_EQ(settings.flags, RENDER_FLAG_FAST_AO);
    }

    TEST(ApplyQualityTierSettings_LowerTier, CapsStepsAndStacksShadingFlags)
    {
        RenderSettingsSnapshot settings{};
        settings.maxRaySteps = 6000u;
        settings.previewMaxRaySteps = 1000u;

        auto const lowSettings = settingsForQualityTier(RenderQualityTier::Low);
        applyQualityTierSettings(settings, lowSettings);

        EXPECT_EQ(settings.maxRaySteps, lowSettings.maxRaySteps);
        EXPECT_EQ(settings.previewMaxRaySteps, lowSettings.previewMaxRaySteps);
        EXPECT_NE(settings.flags & RENDER_FLAG_FAST_SHADOW, 0u);
        EXPECT_NE(settings.flags & RENDER_FLAG_FAST_AO, 0u);
    }

    TEST(ApplyQualityTierSettings_StackingWithZeroStepBudgets, KeepsPreviewInsideFullBudget)
    {
        RenderSettingsSnapshot settings{};
        settings.maxRaySteps = MIN_RAY_STEPS;
        settings.previewMaxRaySteps = MIN_PREVIEW_RAY_STEPS;
        auto const flagsBefore = settings.flags;

        applyQualityTierSettings(settings, settingsForQualityTier(RenderQualityTier::Medium));

        // Zero-sentinel budgets keep the user's values, and they stay clamped to the contract.
        EXPECT_EQ(settings.maxRaySteps, MIN_RAY_STEPS);
        EXPECT_LE(settings.previewMaxRaySteps, settings.maxRaySteps);
        EXPECT_GE(settings.previewMaxRaySteps, MIN_PREVIEW_RAY_STEPS);
        EXPECT_EQ(settings.flags & ~RENDER_FLAG_FAST_SHADOW & ~RENDER_FLAG_FAST_AO, flagsBefore);
    }

    TEST(FitViewportToPixelBudget_WithinBudget, KeepsViewportUnchanged)
    {
        std::uint32_t width = 0u;
        std::uint32_t height = 0u;
        auto const ok = fitViewportToPixelBudget(1920u, 1080u, 4u * 1024u * 1024u, width, height);

        EXPECT_TRUE(ok);
        EXPECT_EQ(width, 1920u);
        EXPECT_EQ(height, 1080u);
    }

    TEST(FitViewportToPixelBudget_OverBudget, ScalesDownAndPreservesAspect)
    {
        std::uint32_t width = 0u;
        std::uint32_t height = 0u;
        auto const ok = fitViewportToPixelBudget(2048u, 1024u, 1024u * 1024u, width, height);

        EXPECT_TRUE(ok);
        EXPECT_LE(areaOf(width, height), 1024u * 1024u);
        EXPECT_DOUBLE_EQ(static_cast<double>(width) / static_cast<double>(height), 2.0);
    }

    TEST(FitViewportToPixelBudget_SmallBudgetRoundsUpOnBothEdges, StillRespectsBudget)
    {
        std::uint32_t width = 0u;
        std::uint32_t height = 0u;
        // Rounding both edges up would land one pixel above the budget.
        auto const ok = fitViewportToPixelBudget(3u, 3u, 8u, width, height);

        EXPECT_TRUE(ok);
        EXPECT_LE(areaOf(width, height), 8u);
        EXPECT_GE(width, 1u);
        EXPECT_GE(height, 1u);
    }

    TEST(FitViewportToPixelBudget_ExtremeAspect, DegeneratesToSinglePixelEdge)
    {
        std::uint32_t width = 0u;
        std::uint32_t height = 0u;
        auto const ok = fitViewportToPixelBudget(4096u, 4u, 512u, width, height);

        EXPECT_TRUE(ok);
        EXPECT_LE(areaOf(width, height), 512u);
        EXPECT_GE(height, 1u);
    }

    TEST(FitViewportToPixelBudget_DegenerateInput, ReportsFailure)
    {
        std::uint32_t width = 0u;
        std::uint32_t height = 0u;

        EXPECT_FALSE(fitViewportToPixelBudget(0u, 100u, 1024u, width, height));
        EXPECT_FALSE(fitViewportToPixelBudget(100u, 0u, 1024u, width, height));
        EXPECT_FALSE(fitViewportToPixelBudget(100u, 100u, 0u, width, height));
    }

    TEST(QualityTierSelectionFromString_UnknownValue, FallsBackToAuto)
    {
        EXPECT_EQ(qualityTierSelectionFromString("low"), QualityTierSelection::Low);
        EXPECT_EQ(qualityTierSelectionFromString("medium"), QualityTierSelection::Medium);
        EXPECT_EQ(qualityTierSelectionFromString("high"), QualityTierSelection::High);
        EXPECT_EQ(qualityTierSelectionFromString("auto"), QualityTierSelection::Auto);
        EXPECT_EQ(qualityTierSelectionFromString("bogus"), QualityTierSelection::Auto);
        EXPECT_EQ(qualityTierSelectionFromString(""), QualityTierSelection::Auto);
    }

    TEST(QualityTierSelectionToString, RoundTripsEverySelection)
    {
        for (auto const selection : {QualityTierSelection::Auto, QualityTierSelection::Low,
                                     QualityTierSelection::Medium, QualityTierSelection::High})
        {
            EXPECT_EQ(qualityTierSelectionFromString(qualityTierSelectionToString(selection)), selection);
        }
    }
}
