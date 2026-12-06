/// @file AmbientOcclusionConfig_tests.cpp
/// @brief Tests for the backend-neutral ambient-occlusion knobs shared by UI and backends.

#include "compute/AmbientOcclusionConfig.h"
#include "compute/RenderContracts.h"
#include "kernel/types.h"

#include <gtest/gtest.h>

namespace gladius::compute::tests
{
    namespace
    {
        /// @brief Configuration with every knob off its default, so round-trips are detectable.
        AmbientOcclusionConfig createDistinctConfig()
        {
            return {
              .tapCount = 12u,
              .fastTapCount = 5u,
              .startDistanceMm = 0.25f,
              .tapSpacingMm = 0.125f,
              .fastTapSpacingMm = 0.2f,
              .intensity = 6.5f};
        }
    }

    TEST(AmbientOcclusionConfig, Defaults_ReproducePreviouslyHardcodedValues)
    {
        auto const defaults = AmbientOcclusionConfig{};

        EXPECT_EQ(defaults.tapCount, 8u);
        EXPECT_EQ(defaults.fastTapCount, 4u);
        EXPECT_FLOAT_EQ(defaults.startDistanceMm, 0.01f);
        EXPECT_FLOAT_EQ(defaults.tapSpacingMm, 0.03f);
        EXPECT_FLOAT_EQ(defaults.fastTapSpacingMm, 0.06f);
        EXPECT_FLOAT_EQ(defaults.intensity, 3.0f);
    }

    TEST(AmbientOcclusionConfig, SnapshotDefaults_AreValid)
    {
        EXPECT_TRUE(RenderSettingsSnapshot{}.isValid());
    }

    TEST(AmbientOcclusionConfig, OutOfRangeValues_AreClampedIntoShaderRange)
    {
        auto const clamped = clampAmbientOcclusion(
          {.tapCount = 0u,
           .fastTapCount = 9999u,
           .startDistanceMm = -1.0f,
           .tapSpacingMm = 0.0f,
           .fastTapSpacingMm = 100.0f,
           .intensity = -3.0f});

        EXPECT_EQ(clamped.tapCount, MIN_AO_TAPS);
        EXPECT_EQ(clamped.fastTapCount, MAX_AO_TAPS);
        EXPECT_FLOAT_EQ(clamped.startDistanceMm, MIN_AO_START_DISTANCE_MM);
        EXPECT_FLOAT_EQ(clamped.tapSpacingMm, MIN_AO_TAP_SPACING_MM);
        EXPECT_FLOAT_EQ(clamped.fastTapSpacingMm, MAX_AO_TAP_SPACING_MM);
        EXPECT_FLOAT_EQ(clamped.intensity, MIN_AO_INTENSITY);
    }

    TEST(AmbientOcclusionConfig, SnapshotRoundTrip_PreservesEveryKnob)
    {
        auto settings = RenderSettingsSnapshot{};
        ASSERT_TRUE(applyAmbientOcclusion(settings, createDistinctConfig()));

        auto const readBack = readAmbientOcclusion(settings);
        auto const expected = clampAmbientOcclusion(createDistinctConfig());

        EXPECT_EQ(readBack.tapCount, expected.tapCount);
        EXPECT_EQ(readBack.fastTapCount, expected.fastTapCount);
        EXPECT_FLOAT_EQ(readBack.startDistanceMm, expected.startDistanceMm);
        EXPECT_FLOAT_EQ(readBack.tapSpacingMm, expected.tapSpacingMm);
        EXPECT_FLOAT_EQ(readBack.fastTapSpacingMm, expected.fastTapSpacingMm);
        EXPECT_FLOAT_EQ(readBack.intensity, expected.intensity);
        EXPECT_TRUE(settings.isValid());
    }

    TEST(AmbientOcclusionConfig, SnapshotRoundTrip_ReapplyingSameConfigReportsNoChange)
    {
        auto settings = RenderSettingsSnapshot{};
        auto const config = createDistinctConfig();
        ASSERT_TRUE(applyAmbientOcclusion(settings, config));

        EXPECT_FALSE(applyAmbientOcclusion(settings, config));
    }

    TEST(AmbientOcclusionConfig, KernelSettingsRoundTrip_PreservesEveryKnob)
    {
        auto settings = RenderingSettings{};
        ASSERT_TRUE(applyAmbientOcclusion(settings, createDistinctConfig()));

        auto const readBack = readAmbientOcclusion(settings);

        EXPECT_EQ(readBack.tapCount, MAX_AO_TAPS - 4u);
        EXPECT_FLOAT_EQ(readBack.startDistanceMm, 0.25f);
        EXPECT_FLOAT_EQ(readBack.tapSpacingMm, 0.125f);
        EXPECT_FLOAT_EQ(readBack.intensity, 6.5f);
    }

    TEST(AmbientOcclusionConfig, Pack_WritesStartSpacingIntensityAndTaps)
    {
        auto const packed = packAmbientOcclusion(createDistinctConfig(), false);
        auto const expected = clampAmbientOcclusion(createDistinctConfig());

        EXPECT_FLOAT_EQ(packed[0], expected.startDistanceMm);
        EXPECT_FLOAT_EQ(packed[1], expected.tapSpacingMm);
        EXPECT_FLOAT_EQ(packed[2], expected.intensity);
        EXPECT_FLOAT_EQ(packed[3], static_cast<float>(expected.tapCount));
    }

    TEST(AmbientOcclusionConfig, Pack_FastTier_ResolvesTapsAndSpacingOnTheHost)
    {
        auto const packed = packAmbientOcclusion(createDistinctConfig(), true);
        auto const expected = clampAmbientOcclusion(createDistinctConfig());

        EXPECT_FLOAT_EQ(packed[0], expected.startDistanceMm);
        EXPECT_FLOAT_EQ(packed[1], expected.fastTapSpacingMm);
        EXPECT_FLOAT_EQ(packed[2], expected.intensity);
        EXPECT_FLOAT_EQ(packed[3], static_cast<float>(expected.fastTapCount));
    }

    TEST(AmbientOcclusionConfig, DisableFlag_TogglesCachedEnabledState)
    {
        auto settings = RenderSettingsSnapshot{};
        ASSERT_TRUE(isAmbientOcclusionEnabled(settings));

        setAmbientOcclusionEnabled(settings, false);
        EXPECT_FALSE(isAmbientOcclusionEnabled(settings));
        EXPECT_FALSE(settings.ambientOcclusionEnabled);
        EXPECT_NE(settings.flags & RENDER_FLAG_DISABLE_AO, 0u);

        setAmbientOcclusionEnabled(settings, true);
        EXPECT_TRUE(isAmbientOcclusionEnabled(settings));
        EXPECT_TRUE(settings.ambientOcclusionEnabled);
        EXPECT_EQ(settings.flags & RENDER_FLAG_DISABLE_AO, 0u);
    }

    TEST(AmbientOcclusionConfig, ReadTaps_RejectsOutOfRangeButKeepsFallback)
    {
        EXPECT_EQ(readAmbientOcclusionTaps(4, 8u), 4u);
        EXPECT_EQ(readAmbientOcclusionTaps(0, 8u), 8u);
        EXPECT_EQ(readAmbientOcclusionTaps(999, 8u), 8u);
    }
} // namespace gladius::compute::tests