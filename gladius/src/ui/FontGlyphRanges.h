#pragma once

#include "imgui.h"

namespace gladius::ui
{
    inline void buildCommonUiGlyphRanges(ImFontAtlas & fontAtlas, ImVector<ImWchar> & glyphRanges)
    {
        ImFontGlyphRangesBuilder builder;
        builder.AddRanges(fontAtlas.GetGlyphRangesDefault());
        builder.AddRanges(fontAtlas.GetGlyphRangesGreek());
        builder.AddRanges(fontAtlas.GetGlyphRangesCyrillic());
        builder.AddRanges(fontAtlas.GetGlyphRangesVietnamese());

        constexpr ImWchar COMMON_SYMBOL_RANGES[] = {0x2000,
                                                    0x206F, // General Punctuation
                                                    0x2070,
                                                    0x209F, // Superscripts and Subscripts
                                                    0x20A0,
                                                    0x20CF, // Currency Symbols
                                                    0x2100,
                                                    0x214F, // Letterlike Symbols
                                                    0x2150,
                                                    0x218F, // Number Forms
                                                    0x2200,
                                                    0x22FF, // Mathematical Operators
                                                    0x25A0,
                                                    0x25FF, // Geometric Shapes
                                                    0};
        builder.AddRanges(COMMON_SYMBOL_RANGES);
        builder.BuildRanges(&glyphRanges);
    }
}
