#include "ui/FontGlyphRanges.h"

#include <gtest/gtest.h>

namespace gladius::ui::tests
{
    namespace
    {
        bool containsCodepoint(ImVector<ImWchar> const & glyphRanges, ImWchar codepoint)
        {
            for (int index = 0; index + 1 < glyphRanges.Size && glyphRanges[index] != 0; index += 2)
            {
                if (glyphRanges[index] <= codepoint && codepoint <= glyphRanges[index + 1])
                {
                    return true;
                }
            }

            return false;
        }
    }

    TEST(UiFontGlyphRanges, CommonScriptsAndSymbols_AreIncluded)
    {
        ImFontAtlas fontAtlas;
        ImVector<ImWchar> glyphRanges;

        buildCommonUiGlyphRanges(fontAtlas, glyphRanges);

        EXPECT_TRUE(containsCodepoint(glyphRanges, 0x1EA1));
        EXPECT_TRUE(containsCodepoint(glyphRanges, 0x03A9));
        EXPECT_TRUE(containsCodepoint(glyphRanges, 0x0416));
        EXPECT_TRUE(containsCodepoint(glyphRanges, 0x2014));
        EXPECT_TRUE(containsCodepoint(glyphRanges, 0x20AC));
        EXPECT_TRUE(containsCodepoint(glyphRanges, 0x221E));
    }
}
