/**
 * @file CompactHiddenPanels_tests.cpp
 * @brief Unit tests for the compact-layout hide/restore record.
 * @details The compact profile gives the main space to the Design Agent panel and hides the panels
 *          that compete for it. The record decides which of them come back when the surface
 *          profile returns to Desktop: only the ones that were visible before the hide, so panels
 *          the user had closed on their own stay closed.
 */

#include "ui/CompactHiddenPanels.h"

#include <gtest/gtest.h>

namespace gladius::ui::tests
{
    TEST(CompactHiddenPanelsTest, Capture_MarksVisiblePanelsForRestore)
    {
        CompactHiddenPanels panels;
        panels.capture(/*modelEditorVisible=*/true, /*sliceVisible=*/false, /*previewVisible=*/true);

        EXPECT_TRUE(panels.any());
        EXPECT_TRUE(panels.restoreModelEditor);
        EXPECT_FALSE(panels.restoreSlice);
        EXPECT_TRUE(panels.restorePreview);
    }

    TEST(CompactHiddenPanelsTest, Capture_PanelsTheUserAlreadyHidAreNotRestored)
    {
        CompactHiddenPanels panels;
        panels.capture(/*modelEditorVisible=*/false, /*sliceVisible=*/false, /*previewVisible=*/false);

        EXPECT_FALSE(panels.any());
        EXPECT_FALSE(panels.restoreModelEditor);
        EXPECT_FALSE(panels.restoreSlice);
        EXPECT_FALSE(panels.restorePreview);
    }

    TEST(CompactHiddenPanelsTest, Capture_OverwritesAnEarlierRecord)
    {
        CompactHiddenPanels panels;
        panels.capture(/*modelEditorVisible=*/true, /*sliceVisible=*/true, /*previewVisible=*/true);
        panels.capture(/*modelEditorVisible=*/false, /*sliceVisible=*/true, /*previewVisible=*/false);

        EXPECT_TRUE(panels.any());
        EXPECT_FALSE(panels.restoreModelEditor);
        EXPECT_TRUE(panels.restoreSlice);
        EXPECT_FALSE(panels.restorePreview);
    }

    TEST(CompactHiddenPanelsTest, Clear_DiscardsTheRecord)
    {
        CompactHiddenPanels panels;
        panels.capture(/*modelEditorVisible=*/true, /*sliceVisible=*/true, /*previewVisible=*/true);

        panels.clear();

        EXPECT_FALSE(panels.any());
        EXPECT_FALSE(panels.restoreModelEditor);
        EXPECT_FALSE(panels.restoreSlice);
        EXPECT_FALSE(panels.restorePreview);
    }
} // namespace gladius::ui::tests