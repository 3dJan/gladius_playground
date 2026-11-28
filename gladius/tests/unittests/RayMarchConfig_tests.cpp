/// @file RayMarchConfig_tests.cpp
/// @brief Tests for the backend-neutral ray-march budget shared by UI and MCP.

#include "compute/RayMarchConfig.h"
#include "compute/RenderContracts.h"
#include "kernel/types.h"

#include <gtest/gtest.h>

namespace gladius::compute::tests
{
    namespace
    {
        /// @brief Configuration with every knob off its default, so round-trips are detectable.
        RayMarchConfig createDistinctConfig()
        {
            return {
              .maxRaySteps = 3072u, .previewMaxRaySteps = 1024u, .maxTravelDistanceMm = 250.0f};
        }
    }

    TEST(RayMarchConfig, Defaults_MatchSnapshotDefaults)
    {
        auto const fromSnapshot = readRayMarch(RenderSettingsSnapshot{});
        auto const fromKernel = readRayMarch(RenderingSettings{});
        auto const defaults = RayMarchConfig{};

        EXPECT_EQ(fromSnapshot.maxRaySteps, DEFAULT_RAY_STEPS);
        EXPECT_EQ(fromSnapshot.previewMaxRaySteps, DEFAULT_PREVIEW_RAY_STEPS);
        EXPECT_EQ(fromSnapshot.maxTravelDistanceMm, DEFAULT_TRAVEL_DISTANCE_MM);
        EXPECT_EQ(defaults.maxRaySteps, DEFAULT_RAY_STEPS);
        EXPECT_EQ(fromKernel.maxRaySteps, DEFAULT_RAY_STEPS);
        EXPECT_EQ(fromKernel.maxTravelDistanceMm, DEFAULT_TRAVEL_DISTANCE_MM);
    }

    TEST(RayMarchConfig, OutOfRangeValues_AreClampedIntoShaderRange)
    {
        auto const clamped = clampRayMarch(
          {.maxRaySteps = 1u, .previewMaxRaySteps = 0u, .maxTravelDistanceMm = -5.0f});

        EXPECT_EQ(clamped.maxRaySteps, MIN_RAY_STEPS);
        EXPECT_EQ(clamped.previewMaxRaySteps, MIN_PREVIEW_RAY_STEPS);
        EXPECT_EQ(clamped.maxTravelDistanceMm, DEFAULT_TRAVEL_DISTANCE_MM);

        auto const aboveCeiling = clampRayMarch(
          {.maxRaySteps = MAX_RAY_STEPS + 1u, .previewMaxRaySteps = MAX_RAY_STEPS + 1u});
        EXPECT_EQ(aboveCeiling.maxRaySteps, MAX_RAY_STEPS);
        EXPECT_EQ(aboveCeiling.previewMaxRaySteps, MAX_RAY_STEPS);
    }

    TEST(RayMarchConfig, PreviewBudget_NeverExceedsHighQualityBudget)
    {
        auto const clamped = clampRayMarch({.maxRaySteps = 64u, .previewMaxRaySteps = 800u});
        EXPECT_EQ(clamped.previewMaxRaySteps, 64u);
    }

    TEST(RayMarchConfig, UnsetPreviewBudget_DerivesFromHighQualityBudget)
    {
        auto const snapshot =
          readRayMarch(RenderSettingsSnapshot{.maxRaySteps = 1000u, .previewMaxRaySteps = 0u});
        EXPECT_EQ(snapshot.previewMaxRaySteps, 350u);

        EXPECT_EQ(readRayMarch(RenderingSettings{.rayMarchMaxSteps = 1000.0f}).previewMaxRaySteps,
                  350u);

        // A tiny high-quality budget still keeps the preview minimum usable.
        EXPECT_EQ(readRayMarch(
                    RenderSettingsSnapshot{.maxRaySteps = MIN_RAY_STEPS, .previewMaxRaySteps = 0u})
                    .previewMaxRaySteps,
                  MIN_PREVIEW_RAY_STEPS);
    }

    TEST(RayMarchConfig, ApplyThenRead_SnapshotRoundTrip)
    {
        RenderSettingsSnapshot snapshot{};
        auto const config = createDistinctConfig();

        EXPECT_TRUE(applyRayMarch(snapshot, config));
        EXPECT_EQ(snapshot.maxRaySteps, config.maxRaySteps);
        EXPECT_EQ(snapshot.previewMaxRaySteps, config.previewMaxRaySteps);
        EXPECT_EQ(snapshot.maxTravelDistance, config.maxTravelDistanceMm);
        EXPECT_TRUE(snapshot.isValid());

        auto const readBack = readRayMarch(snapshot);
        EXPECT_EQ(readBack.maxRaySteps, config.maxRaySteps);
        EXPECT_EQ(readBack.previewMaxRaySteps, config.previewMaxRaySteps);
        EXPECT_EQ(readBack.maxTravelDistanceMm, config.maxTravelDistanceMm);

        // Second application is a no-op, so the view is not invalidated again.
        EXPECT_FALSE(applyRayMarch(snapshot, config));
    }

    TEST(RayMarchConfig, ApplyThenRead_KernelSettingsRoundTrip)
    {
        RenderingSettings settings{};
        auto const config = createDistinctConfig();

        EXPECT_TRUE(applyRayMarch(settings, config));
        EXPECT_EQ(readRayMarch(settings).maxRaySteps, config.maxRaySteps);
        EXPECT_EQ(readRayMarch(settings).previewMaxRaySteps, config.previewMaxRaySteps);
        EXPECT_EQ(readRayMarch(settings).maxTravelDistanceMm, config.maxTravelDistanceMm);
        EXPECT_FALSE(applyRayMarch(settings, config));
    }

    TEST(RayMarchConfig, SelectPreviewBudget_SwapIsIdempotent)
    {
        auto snapshot = RenderSettingsSnapshot{};
        applyRayMarch(snapshot, createDistinctConfig());

        selectPreviewRayMarchBudget(snapshot);
        EXPECT_EQ(snapshot.maxRaySteps, createDistinctConfig().previewMaxRaySteps);
        EXPECT_TRUE(snapshot.isValid());

        // Applying the preview budget to an already-preview snapshot must not shrink it further.
        selectPreviewRayMarchBudget(snapshot);
        EXPECT_EQ(snapshot.maxRaySteps, createDistinctConfig().previewMaxRaySteps);

        RenderingSettings settings{};
        applyRayMarch(settings, createDistinctConfig());
        selectPreviewRayMarchBudget(settings);
        EXPECT_EQ(settings.rayMarchMaxSteps,
                  static_cast<float>(createDistinctConfig().previewMaxRaySteps));
        selectPreviewRayMarchBudget(settings);
        EXPECT_EQ(settings.rayMarchMaxSteps,
                  static_cast<float>(createDistinctConfig().previewMaxRaySteps));
    }

    TEST(RayMarchConfig, ReadRayMarchSteps_OutOfRangeValuesKeepFallback)
    {
        EXPECT_EQ(readRayMarchSteps(512, MIN_RAY_STEPS, DEFAULT_RAY_STEPS), 512u);
        EXPECT_EQ(readRayMarchSteps(MIN_RAY_STEPS - 1, MIN_RAY_STEPS, DEFAULT_RAY_STEPS),
                  DEFAULT_RAY_STEPS);
        EXPECT_EQ(readRayMarchSteps(MAX_RAY_STEPS + 1, MIN_RAY_STEPS, DEFAULT_RAY_STEPS),
                  DEFAULT_RAY_STEPS);
        EXPECT_EQ(readRayMarchSteps(-1, MIN_PREVIEW_RAY_STEPS, DEFAULT_PREVIEW_RAY_STEPS),
                  DEFAULT_PREVIEW_RAY_STEPS);
        EXPECT_EQ(readRayMarchSteps(MAX_RAY_STEPS, MIN_RAY_STEPS, DEFAULT_RAY_STEPS),
                  MAX_RAY_STEPS);
    }
}
