#include "design/AgentToolOutput.h"

#include <gtest/gtest.h>
#include <string>

namespace gladius::design::tests
{
    namespace
    {
        constexpr char const * kProgram =
          "// Function: main (ID: 3) [root]\n"
          "(float shape) main_3(vec3 pos) {\n"
          "  shape = helper_sphere_9(pos);\n"
          "}\n"
          "// Function: helper_sphere (ID: 9)\n"
          "float helper_sphere_9(vec3 pos) {\n"
          "  return sqrt(pos.x * pos.x) - 5.0;\n"
          "}\n";
    } // namespace

    TEST(compactDesignGraph, WithVariantPreview_PreviewAndCountersRemoved)
    {
        // Arrange
        nlohmann::json graph = {
            {"phase", "DesignModel"},
            {"requirements", nlohmann::json::array({{{"id", "req_1"}, {"description", "fits"}}})},
            {"nodes", nlohmann::json::array({{{"id", "n1"}, {"name", "root"}}})},
            {"variants",
             nlohmann::json::array(
               {{{"id", "var_1"},
                 {"name", "gyroid"},
                 {"previewPngBase64", std::string(4000, 'A')},
                 {"userFeedback", ""},
                 {"parameters", nlohmann::json::object()},
                 {"evaluation", {{"deterministicPassed", true},
                                 {"deterministicWarnings", nlohmann::json::array()},
                                 {"heuristicNotes", nlohmann::json::array()},
                                 {"subjectiveNotes", nlohmann::json::array()},
                                 {"pruningScore", 0.0}}}}})},
            {"nextReqId", 4},
            {"nextNodeId", 7},
            {"nextVariantId", 2},
            {"nextConfigId", 1},
            {"success", true}};

        // Act
        auto const compacted = gladius::design::agent_tool_output::compactDesignGraph(graph);

        // Assert
        auto const & variant = compacted["variants"][0];
        EXPECT_FALSE(variant.contains("previewPngBase64"));
        EXPECT_FALSE(variant.contains("evaluation"));
        EXPECT_FALSE(variant.contains("userFeedback"));
        EXPECT_FALSE(variant.contains("parameters"));
        EXPECT_EQ(compacted["success"], true);
        EXPECT_EQ(compacted["phase"], "DesignModel");
        for (auto key : {"nextReqId", "nextNodeId", "nextVariantId", "nextConfigId"})
        {
            EXPECT_FALSE(compacted.contains(key));
        }
    }

    TEST(compactDesignGraph, WithReferenceImage_PngBase64IsRemovedButMetadataStays)
    {
        nlohmann::json graph = {
            {"referenceImages",
             nlohmann::json::array(
               {{{"id", "ref_1"},
                 {"caption", "design_A.jpeg"},
                 {"linkedNodeId", "body"},
                 {"linkedVariantId", ""},
                 {"mimeType", "image/png"},
                 {"pngBase64", std::string(4000, 'A')}}})}};

        auto const compacted = gladius::design::agent_tool_output::compactDesignGraph(graph);

        ASSERT_EQ(compacted["referenceImages"].size(), 1u);
        auto const & ref = compacted["referenceImages"][0];
        EXPECT_FALSE(ref.contains("pngBase64"));
        EXPECT_FALSE(ref.contains("linkedVariantId"));
        EXPECT_EQ(ref["id"], "ref_1");
        EXPECT_EQ(ref["caption"], "design_A.jpeg");
        EXPECT_EQ(ref["linkedNodeId"], "body");
        EXPECT_EQ(ref["mimeType"], "image/png");
    }

    TEST(compactDesignGraph, WithWarnings_EvaluationIsKept)
    {
        // Arrange
        nlohmann::json graph = {
            {"variants",
             nlohmann::json::array(
               {{{"id", "var_1"},
                 {"evaluation", {{"deterministicWarnings", nlohmann::json::array({"too thin"})},
                                 {"pruningScore", 0.0}}}}})}};

        // Act
        auto const compacted = gladius::design::agent_tool_output::compactDesignGraph(graph);

        // Assert: the model has to be able to see and fix the problem
        EXPECT_EQ(compacted["variants"][0]["evaluation"]["deterministicWarnings"].size(), 1u);
    }

    TEST(compactDesignGraph, OversizedCollections_AreCappedAndMarked)
    {
        // Arrange
        nlohmann::json nodes = nlohmann::json::array();
        for (int i = 0; i < 200; ++i)
        {
            nodes.push_back({{"id", "node_" + std::to_string(i)},
                             {"name", std::string(40, 'n') + std::to_string(i)}});
        }
        nlohmann::json graph = {{"nodes", nodes}};

        // Act
        auto const compacted = gladius::design::agent_tool_output::compactDesignGraph(graph);

        // Assert: valid JSON, strictly fewer entries, and the model is told about the cut
        ASSERT_TRUE(compacted["nodes"].is_array());
        EXPECT_LT(compacted["nodes"].size(), nodes.size());
        EXPECT_TRUE(compacted["nodes"].back().contains("trimmed"));
        EXPECT_LT(compacted["nodes"].dump().size(), 5000u);
    }

    TEST(capProgramListing, ListingFits_ReturnedUnchanged)
    {
        EXPECT_EQ(gladius::design::agent_tool_output::capProgramListing(kProgram, 4096), kProgram);
    }

    TEST(capProgramListing, OversizedListing_CutOnFunctionBoundary)
    {
        // Act: budget only fits one of the two functions
        auto const capped = gladius::design::agent_tool_output::capProgramListing(kProgram, 90);

        // Assert
        EXPECT_NE(capped.find("main_3"), std::string::npos);
        EXPECT_EQ(capped.find("helper_sphere_9"), std::string::npos);
        EXPECT_NE(capped.find("trimmed"), std::string::npos);
        EXPECT_LE(capped.size(), std::string_view(kProgram).size());
    }

    TEST(filterProgramListing, NamedFunction_OnlyThatBlockReturned)
    {
        // Act
        auto const filtered =
          gladius::design::agent_tool_output::filterProgramListing(kProgram, {"helper_sphere"});

        // Assert
        EXPECT_NE(filtered.find("helper_sphere_9"), std::string::npos);
        EXPECT_EQ(filtered.find("main_3"), std::string::npos);
    }

    TEST(filterProgramListing, NoMatch_EmptyResult)
    {
        EXPECT_TRUE(gladius::design::agent_tool_output::filterProgramListing(kProgram, {"nope"})
                      .empty());
    }

    TEST(programFunctionNames, ListingWithTwoFunctions_NamesInOrder)
    {
        // Act
        auto const names = gladius::design::agent_tool_output::programFunctionNames(kProgram);

        // Assert
        EXPECT_EQ(names, (std::vector<std::string>{"main", "helper_sphere"}));
    }

    TEST(programFunctionNames, EmptyListing_NoNames)
    {
        EXPECT_TRUE(gladius::design::agent_tool_output::programFunctionNames("").empty());
    }

    TEST(filterProgramListing, QualifiedName_OnlyThatBlockReturned)
    {
        // Act: the agent addresses one of several same-named functions by name_ID
        auto const filtered =
          gladius::design::agent_tool_output::filterProgramListing(kProgram, {"helper_sphere_9"});

        // Assert
        EXPECT_NE(filtered.find("helper_sphere_9"), std::string::npos);
        EXPECT_EQ(filtered.find("main_3"), std::string::npos);
    }

    TEST(programFunctionEntries, DuplicateNames_ListedOncePerId)
    {
        // Arrange: two functions share a display name
        std::string const listing =
          "// Function: body (ID: 7)\nfloat body_7(vec3 pos) { return 1; }\n"
          "// Function: body (ID: 8)\nfloat body_8(vec3 pos) { return 1; }\n"
          "// Function: body (ID: 7)\nfloat body_7(vec3 pos) { return 1; }\n";

        // Act
        auto const entries = gladius::design::agent_tool_output::programFunctionEntries(listing);

        // Assert: ids disambiguate the duplicates and exact repeats collapse
        EXPECT_EQ(entries, (std::vector<std::string>{"body (ID 7)", "body (ID 8)"}));
    }

    TEST(compactDesignGraph, WithManyPendingRequirementChanges_KeptTailIsCapped)
    {
        nlohmann::json graph = {
            {"pendingRequirementChanges",
             nlohmann::json::array(
               {"Removed requirement req_1: old one",
                "Removed requirement req_2: old two",
                "Removed requirement req_3: old three",
                "Removed requirement req_4: recent one",
                "Removed requirement req_5: recent two"})}};

        auto const compacted =
          gladius::design::agent_tool_output::compactDesignGraph(graph);

        auto const & changes = compacted["pendingRequirementChanges"];
        ASSERT_TRUE(changes.is_array());
        EXPECT_EQ(changes.size(), 4u);
        EXPECT_EQ(changes.front(), "Removed requirement req_3: old three");
        EXPECT_EQ(changes.back()["trimmed"], "pendingRequirementChanges");
        EXPECT_EQ(changes.back()["omitted"], 2);
    }

    TEST(ambiguousProgramFunctions, DuplicateBareName_ReportsEveryId)
    {
        std::string const listing =
          "// Function: part (ID: 1)\n"
          "float part_1(vec3 pos) { return length(pos) - 1.0; }\n"
          "// Function: part (ID: 2)\n"
          "float part_2(vec3 pos) { return length(pos) - 2.0; }\n";

        auto const ambiguous =
          gladius::design::agent_tool_output::ambiguousProgramFunctions(listing, {"part"});

        ASSERT_EQ(ambiguous.size(), 1u);
        EXPECT_EQ(ambiguous[0]["name"], "part");
        ASSERT_EQ(ambiguous[0]["ids"].size(), 2u);
        EXPECT_EQ(ambiguous[0]["ids"][0], 1);
        EXPECT_EQ(ambiguous[0]["ids"][1], 2);
    }
} // namespace gladius::design::tests
