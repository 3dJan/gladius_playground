/**
 * @file AgentPanelText_tests.cpp
 * @brief Unit tests for the Design Agent text formatting helpers
 */

#include "ui/AgentPanelText.h"

#include <gtest/gtest.h>

#include <string>

namespace gladius::ui::tests
{
    TEST(HistoryLabel, ShortPrompt_IsUnchanged)
    {
        EXPECT_EQ(agentText::historyLabel("Build a keycap", 60u), "Build a keycap");
    }

    TEST(HistoryLabel, MultilinePrompt_CollapsesWhitespaceRuns)
    {
        std::string const prompt = "  Build a keycap.\n\n  Use a 12 mm base.\tRound the corners.  ";

        EXPECT_EQ(agentText::historyLabel(prompt, 60u),
                  "Build a keycap. Use a 12 mm base. Round the corners.");
    }

    TEST(HistoryLabel, LongPrompt_TruncatesWithEllipsis)
    {
        std::string const prompt(100u, 'x');

        std::string const label = agentText::historyLabel(prompt, 10u);

        EXPECT_EQ(label, "xxxxxxxxxx...");
    }

    TEST(HistoryLabel, MultiBytePrompt_KeepsUtf8Intact)
    {
        // Each umlaut is two bytes; truncation must cut between code points, not inside one.
        std::string const label = agentText::historyLabel("\xc3\xa4\xc3\xb6\xc3\xbc", 2u);

        EXPECT_EQ(label, "\xc3\xa4\xc3\xb6...");
    }

    TEST(HistoryLabel, EmptyPrompt_StaysEmpty)
    {
        EXPECT_EQ(agentText::historyLabel("   \n\t ", 10u), "");
    }
} // namespace gladius::ui::tests
