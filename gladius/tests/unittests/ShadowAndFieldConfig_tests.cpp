/// @file ShadowAndFieldConfig_tests.cpp
/// @brief Tests for the backend-neutral soft-shadow and field-overlay knobs.

#include "compute/FieldConfig.h"
#include "compute/RenderContracts.h"
#include "compute/ShadowConfig.h"
#include "kernel/types.h"

#include <gtest/gtest.h>

namespace gladius::compute::tests
{
    namespace
    {
        /// @brief Configuration with every knob off its default, so round-trips are detectable.
        ShadowConfig createDistinctShadow()
        {
            return {
              .tapCount = 48u,
              .fastTapCount = 8u,
              .softnessMm = 2.5f,
              .fastSoftnessMm = 7.5f,
              .exitThreshold = 0.02f,
              .fastExitThreshold = 0.05f};
        }

        /// @brief Configuration with every knob off its default, so round-trips are detectable.
        FieldConfig createDistinctField()
        {
            return {
              .sliceThicknessMm = 3.5f,
              .stackHeightMm = 7.25f,
              .stackThicknessMm = 1.75f};
        }
    }

    TEST(ShadowConfig, Defaults_ReproducePreviouslyHardcodedValues)
    {
        auto const defaults = ShadowConfig{};

        EXPECT_EQ(defaults.tapCount, 32u);
        EXPECT_EQ(defaults.fastTapCount, 10u);
        EXPECT_FLOAT_EQ(defaults.softnessMm, DEFAULT_SHADOW_SOFTNESS_MM);
        EXPECT_FLOAT_EQ(defaults.fastSoftnessMm, DEFAULT_SHADOW_FAST_SOFTNESS_MM);
        EXPECT_FLOAT_EQ(defaults.exitThreshold, 0.005f);
        EXPECT_FLOAT_EQ(defaults.fastExitThreshold, 0.02f);
    }

    TEST(ShadowConfig, SnapshotDefaults_AreValid)
    {
        EXPECT_TRUE((RenderSettingsSnapshot{}).isValid());
    }

    TEST(ShadowConfig, Clamp_RejectsNonFiniteAndOutOfRangeValues)
    {
        auto const clamped = clampShadow(ShadowConfig{
          .tapCount = 0u,
          .fastTapCount = 9999u,
          .softnessMm = -5.0f,
          .fastSoftnessMm = std::numeric_limits<float>::quiet_NaN(),
          .exitThreshold = std::numeric_limits<float>::infinity(),
          .fastExitThreshold = -1.0f});

        EXPECT_EQ(clamped.tapCount, MIN_SHADOW_TAPS);
        EXPECT_EQ(clamped.fastTapCount, MAX_SHADOW_TAPS);
        EXPECT_FLOAT_EQ(clamped.softnessMm, MIN_SHADOW_SOFTNESS_MM);
        EXPECT_FLOAT_EQ(clamped.fastSoftnessMm, MIN_SHADOW_SOFTNESS_MM);
        EXPECT_FLOAT_EQ(clamped.exitThreshold, MIN_SHADOW_EXIT_THRESHOLD);
        EXPECT_FLOAT_EQ(clamped.fastExitThreshold, MIN_SHADOW_EXIT_THRESHOLD);
    }

    TEST(ShadowConfig, KernelSettingsRoundTrip_PreservesEveryKnob)
    {
        auto settings = RenderingSettings{};
        ASSERT_TRUE(applyShadow(settings, createDistinctShadow()));
        // A second apply with the same values must report no change, otherwise every slider tick
        // would invalidate the view twice.
        EXPECT_FALSE(applyShadow(settings, createDistinctShadow()));

        auto const readBack = readShadow(settings);
        EXPECT_EQ(readBack.tapCount, 48u);
        EXPECT_FLOAT_EQ(readBack.softnessMm, 2.5f);
        EXPECT_FLOAT_EQ(readBack.exitThreshold, 0.02f);
    }

    TEST(ShadowConfig, SnapshotRoundTrip_PreservesEveryKnob)
    {
        auto settings = RenderSettingsSnapshot{};
        ASSERT_TRUE(applyShadow(settings, createDistinctShadow()));
        EXPECT_FALSE(applyShadow(settings, createDistinctShadow()));

        auto const readBack = readShadow(settings);
        EXPECT_EQ(readBack.tapCount, 48u);
        EXPECT_EQ(readBack.fastTapCount, 8u);
        EXPECT_FLOAT_EQ(readBack.softnessMm, 2.5f);
        EXPECT_FLOAT_EQ(readBack.fastSoftnessMm, 7.5f);
        EXPECT_FLOAT_EQ(readBack.exitThreshold, 0.02f);
        EXPECT_FLOAT_EQ(readBack.fastExitThreshold, 0.05f);
    }

    TEST(ShadowConfig, Pack_FullTier_ResolvesSoftnessThresholdAndTaps)
    {
        auto const packed = packShadow(createDistinctShadow(), false);
        auto const expected = clampShadow(createDistinctShadow());

        EXPECT_FLOAT_EQ(packed[0], expected.softnessMm);
        EXPECT_FLOAT_EQ(packed[1], expected.exitThreshold);
        EXPECT_FLOAT_EQ(packed[2], static_cast<float>(expected.tapCount));
    }

    TEST(ShadowConfig, Pack_FastTier_ResolvesSoftnessThresholdAndTaps)
    {
        auto const packed = packShadow(createDistinctShadow(), true);
        auto const expected = clampShadow(createDistinctShadow());

        EXPECT_FLOAT_EQ(packed[0], expected.fastSoftnessMm);
        EXPECT_FLOAT_EQ(packed[1], expected.fastExitThreshold);
        EXPECT_FLOAT_EQ(packed[2], static_cast<float>(expected.fastTapCount));
    }

    TEST(ShadowConfig, DisableFlag_TogglesCachedEnabledState)
    {
        auto settings = RenderSettingsSnapshot{};
        ASSERT_TRUE(isShadowEnabled(settings));

        setShadowEnabled(settings, false);
        EXPECT_FALSE(isShadowEnabled(settings));
        EXPECT_FALSE(settings.shadowsEnabled);
        EXPECT_NE(settings.flags & RENDER_FLAG_DISABLE_SHADOWS, 0u);

        setShadowEnabled(settings, true);
        EXPECT_TRUE(isShadowEnabled(settings));
        EXPECT_TRUE(settings.shadowsEnabled);
        EXPECT_EQ(settings.flags & RENDER_FLAG_DISABLE_SHADOWS, 0u);
    }

    TEST(ShadowConfig, ReadTaps_RejectsOutOfRangeButKeepsFallback)
    {
        EXPECT_EQ(readShadowTaps(24, MIN_SHADOW_TAPS, 32u), 24u);
        EXPECT_EQ(readShadowTaps(0, MIN_SHADOW_TAPS, 32u), 32u);
        EXPECT_EQ(readShadowTaps(3, MIN_SHADOW_TAPS, 32u), 32u);
        EXPECT_EQ(readShadowTaps(9999, MIN_SHADOW_TAPS, 32u), 32u);
    }

    TEST(FieldConfig, Defaults_ReproducePreviouslyHardcodedValues)
    {
        auto const defaults = FieldConfig{};

        EXPECT_FLOAT_EQ(defaults.sliceThicknessMm, 1.0f);
        EXPECT_FLOAT_EQ(defaults.stackHeightMm, 2.5f);
        EXPECT_FLOAT_EQ(defaults.stackThicknessMm, 0.5f);
    }

    TEST(FieldConfig, Clamp_RejectsNonFiniteAndOutOfRangeValues)
    {
        auto const clamped = clampField(FieldConfig{
          .sliceThicknessMm = 0.0f,
          .stackHeightMm = std::numeric_limits<float>::quiet_NaN(),
          .stackThicknessMm = 1000.0f});

        EXPECT_FLOAT_EQ(clamped.sliceThicknessMm, MIN_FIELD_SLICE_THICKNESS_MM);
        EXPECT_FLOAT_EQ(clamped.stackHeightMm, MIN_FIELD_STACK_HEIGHT_MM);
        EXPECT_FLOAT_EQ(clamped.stackThicknessMm, MAX_FIELD_STACK_THICKNESS_MM);
    }

    TEST(FieldConfig, SnapshotRoundTrip_PreservesEveryKnob)
    {
        auto settings = RenderSettingsSnapshot{};
        ASSERT_TRUE(applyField(settings, createDistinctField()));
        EXPECT_FALSE(applyField(settings, createDistinctField()));

        auto const readBack = readField(settings);
        EXPECT_FLOAT_EQ(readBack.sliceThicknessMm, 3.5f);
        EXPECT_FLOAT_EQ(readBack.stackHeightMm, 7.25f);
        EXPECT_FLOAT_EQ(readBack.stackThicknessMm, 1.75f);
    }

    TEST(FieldConfig, KernelSettingsRoundTrip_PreservesEveryKnob)
    {
        auto settings = RenderingSettings{};
        ASSERT_TRUE(applyField(settings, createDistinctField()));
        EXPECT_FALSE(applyField(settings, createDistinctField()));

        auto const readBack = readField(settings);
        EXPECT_FLOAT_EQ(readBack.sliceThicknessMm, 3.5f);
        EXPECT_FLOAT_EQ(readBack.stackHeightMm, 7.25f);
        EXPECT_FLOAT_EQ(readBack.stackThicknessMm, 1.75f);
    }

    TEST(FieldConfig, Pack_WritesThicknessHeightAndThickness)
    {
        auto const packed = packField(createDistinctField());
        auto const expected = clampField(createDistinctField());

        EXPECT_FLOAT_EQ(packed[0], expected.sliceThicknessMm);
        EXPECT_FLOAT_EQ(packed[1], expected.stackHeightMm);
        EXPECT_FLOAT_EQ(packed[2], expected.stackThicknessMm);
    }

    TEST(FieldConfig, OverlayFlags_ToggleBothCachedStates)
    {
        auto settings = RenderSettingsSnapshot{};
        // Neither overlay is part of the default flag set, so both caches start cleared; the
        // cache and the flag have to agree or the first checkbox draw shows the wrong state.
        ASSERT_FALSE(isFieldOverlayEnabled(settings));
        ASSERT_FALSE(isStackOverlayEnabled(settings));
        ASSERT_FALSE(settings.fieldOverlayEnabled);
        ASSERT_FALSE(settings.stackOverlayEnabled);

        setFieldOverlayEnabled(settings, true);
        setStackOverlayEnabled(settings, true);
        EXPECT_TRUE(isFieldOverlayEnabled(settings));
        EXPECT_TRUE(isStackOverlayEnabled(settings));
        EXPECT_TRUE(settings.fieldOverlayEnabled);
        EXPECT_TRUE(settings.stackOverlayEnabled);
        EXPECT_NE(settings.flags & RENDER_FLAG_SHOW_FIELD, 0u);
        EXPECT_NE(settings.flags & RENDER_FLAG_SHOW_STACK, 0u);

        // The two overlays are independent; clearing one must leave the other alone.
        setFieldOverlayEnabled(settings, false);
        EXPECT_FALSE(isFieldOverlayEnabled(settings));
        EXPECT_FALSE(settings.fieldOverlayEnabled);
        EXPECT_EQ(settings.flags & RENDER_FLAG_SHOW_FIELD, 0u);
        EXPECT_TRUE(isStackOverlayEnabled(settings));
        EXPECT_NE(settings.flags & RENDER_FLAG_SHOW_STACK, 0u);

        setStackOverlayEnabled(settings, false);
        EXPECT_FALSE(isStackOverlayEnabled(settings));
        EXPECT_FALSE(settings.stackOverlayEnabled);
        EXPECT_EQ(settings.flags & RENDER_FLAG_SHOW_STACK, 0u);
    }
} // namespace gladius::compute::tests