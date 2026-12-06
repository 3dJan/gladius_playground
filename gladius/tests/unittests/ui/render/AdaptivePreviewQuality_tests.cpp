#include "ui/render/AdaptivePreviewQuality.h"

#include <gtest/gtest.h>

namespace gladius::ui::async_rendering::tests
{
    TEST(AdaptivePreviewQuality, SlowRender_DropsOneStepInsteadOfContinuousScaling)
    {
        // sqrt(25/100) = 0.5 would already be a full step, but any slow render must drop
        // exactly one quantized step regardless of how far off target we are.
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.5f, 25.0f, 100.0f, 0.05f, 1.0f),
                        0.353553385f);
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.5f, 25.0f, 1000.0f, 0.05f, 1.0f),
                        0.353553385f);
    }

    TEST(AdaptivePreviewQuality, ExtremelySlowRender_DropsOneStepOnly)
    {
        // 0.8 snaps to the 0.707 step; one drop lands on 0.5.
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.8f, 25.0f, 1000.0f, 0.05f, 1.0f),
                        0.5f);
    }

    TEST(AdaptivePreviewQuality, FastRender_RaisesOneStepOnly)
    {
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.5f, 25.0f, 1.0f, 0.05f, 1.0f),
                        0.707106781f);
    }

    TEST(AdaptivePreviewQuality, SlowRender_RespectsMinimumQuality)
    {
        // 0.06 snaps to the 0.0625 step; one drop lands on 0.0442, below the minimum, so it
        // clamps to it.
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.06f, 25.0f, 1000.0f, 0.05f, 1.0f),
                        0.05f);
    }

    TEST(AdaptivePreviewQuality, NearTargetQuality_StaysOnCurrentStep)
    {
        // Observed 20 ms vs target 25 ms is within half a grid step of demand: no resize.
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.5f, 25.0f, 20.0f, 0.05f, 1.0f), 0.5f);
    }

    TEST(AdaptivePreviewQuality, OffGridQuality_SnapsToNearestStep)
    {
        // 0.4 sits closest to the 0.35355 grid step; a slow render drops to 0.25 and a fast
        // render from the snapped position raises to 0.5.
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.4f, 25.0f, 100.0f, 0.02f, 0.5f),
                        0.25f);
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.4f, 25.0f, 1.0f, 0.02f, 0.5f),
                        0.5f);
    }

    TEST(AdaptivePreviewQuality, FastRender_RespectsMaximumQuality)
    {
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(1.0f, 25.0f, 1.0f, 0.05f, 1.0f), 1.0f);
    }

    TEST(AdaptivePreviewQuality, InvalidInput_ClampsCurrentQuality)
    {
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(0.7f, 0.0f, 100.0f, 0.05f, 1.0f), 0.7f);
        EXPECT_FLOAT_EQ(adaptInteractivePreviewQuality(2.0f, 25.0f, 100.0f, 0.05f, 1.0f), 1.0f);
    }
} // namespace gladius::ui::async_rendering::tests
