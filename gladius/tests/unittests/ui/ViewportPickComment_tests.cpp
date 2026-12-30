#include "ui/ViewportPickComment.h"

#include <gtest/gtest.h>

namespace gladius::ui::tests
{
    TEST(ViewportPickComment_SetEnabled, WithDefaultState_StartsDisabled)
    {
        ViewportPickComment pickComment;

        EXPECT_FALSE(pickComment.isEnabled());
    }

    TEST(ViewportPickComment_SetEnabled, WithEnableToggle_ReportsEnabledState)
    {
        ViewportPickComment pickComment;

        pickComment.setEnabled(true);
        EXPECT_TRUE(pickComment.isEnabled());

        pickComment.setEnabled(false);
        EXPECT_FALSE(pickComment.isEnabled());
    }
}
