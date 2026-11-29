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
}
