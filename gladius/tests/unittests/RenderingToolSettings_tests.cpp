#include "mcp/tools/RenderingToolSettings.h"

#include <gtest/gtest.h>

namespace gladius::mcp::tools::tests
{
    TEST(InspectionRenderSettings, Parse_DefaultsDisableAmbientOcclusionAndShadows)
    {
        auto const settings = detail::parseInspectionRenderSettings(nlohmann::json::object());

        ASSERT_TRUE(settings.has_value());
        EXPECT_NE(settings->flags & compute::RENDER_FLAG_DISABLE_AO, 0u);
        EXPECT_NE(settings->flags & compute::RENDER_FLAG_DISABLE_SHADOWS, 0u);
    }

    TEST(InspectionRenderSettings, Parse_ExplicitEnableOptsInToPresentationEffects)
    {
        auto const settings = detail::parseInspectionRenderSettings(
          {{"enable_ao", true}, {"enable_shadows", true}});

        ASSERT_TRUE(settings.has_value());
        EXPECT_EQ(settings->flags & compute::RENDER_FLAG_DISABLE_AO, 0u);
        EXPECT_EQ(settings->flags & compute::RENDER_FLAG_DISABLE_SHADOWS, 0u);
    }

    TEST(InspectionRenderSettings, Parse_ExplicitDisableTakesPrecedenceOverEnable)
    {
        auto const settings = detail::parseInspectionRenderSettings({{"enable_ao", true},
                                                                     {"disable_ao", true},
                                                                     {"enable_shadows", true},
                                                                     {"disable_shadows", true}});

        ASSERT_TRUE(settings.has_value());
        EXPECT_NE(settings->flags & compute::RENDER_FLAG_DISABLE_AO, 0u);
        EXPECT_NE(settings->flags & compute::RENDER_FLAG_DISABLE_SHADOWS, 0u);
    }

    TEST(InspectionRenderSettings, Parse_ShadowKnobsReachTheSnapshot)
    {
        auto const settings = detail::parseInspectionRenderSettings(
          {{"shadow_taps", 48}, {"shadow_softness_mm", 6.5}});

        ASSERT_TRUE(settings.has_value());
        EXPECT_EQ(settings->shadowTapCount, 48u);
        EXPECT_FLOAT_EQ(settings->shadowSoftnessMm, 6.5f);
    }

    TEST(InspectionRenderSettings, Parse_ShadowTapsOutsideTheLadderKeepsTheDefault)
    {
        // A tap count the marchers cannot run must not silently rewrite the budget; it keeps the
        // default the caller started from, exactly like the UI clamps a mistyped slider value.
        auto const settings =
          detail::parseInspectionRenderSettings({{"shadow_taps", 9999}});

        ASSERT_TRUE(settings.has_value());
        EXPECT_EQ(settings->shadowTapCount, compute::DEFAULT_SHADOW_TAPS);
    }

    TEST(InspectionRenderSettings, Parse_FieldKnobsAndOverlayTogglesReachTheSnapshot)
    {
        auto const settings = detail::parseInspectionRenderSettings(
          {{"field_slice_thickness_mm", 3.5},
           {"field_stack_height_mm", 7.25},
           {"field_stack_thickness_mm", 1.75},
           {"show_field", true},
           {"show_stack", true}});

        ASSERT_TRUE(settings.has_value());
        EXPECT_FLOAT_EQ(settings->fieldSliceThicknessMm, 3.5f);
        EXPECT_FLOAT_EQ(settings->fieldStackHeightMm, 7.25f);
        EXPECT_FLOAT_EQ(settings->fieldStackThicknessMm, 1.75f);
        EXPECT_NE(settings->flags & compute::RENDER_FLAG_SHOW_FIELD, 0u);
        EXPECT_NE(settings->flags & compute::RENDER_FLAG_SHOW_STACK, 0u);
        EXPECT_TRUE(settings->isValid());
    }
}
