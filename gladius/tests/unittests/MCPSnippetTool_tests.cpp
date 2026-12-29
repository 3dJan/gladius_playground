/**
 * @file MCPSnippetTool_tests.cpp
 * @brief Unit tests for the MCP snippet tool logic (get/set function snippet).
 *
 * These tests exercise the converter-level logic that the MCP tools rely on,
 * without requiring a full Application instance.
 */

#include <gtest/gtest.h>

#include "ExpressionParser.h"
#include "ExpressionToGraphConverter.h"
#include "FunctionArgument.h"
#include "nodes/Assembly.h"
#include "nodes/DerivedNodes.h"
#include "nodes/GraphFlattener.h"
#include "nodes/Model.h"
#include "ProgramSnippetApplier.h"

namespace gladius::tests
{
    class MCPSnippetToolTest : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            m_model = std::make_unique<nodes::Model>();
            m_parser = std::make_unique<ExpressionParser>();
        }

        /// Simulate get_function_snippet: convert graph to snippet
        std::string getFunctionSnippet()
        {
            auto snippet = ExpressionToGraphConverter::convertGraphToSnippet(
              *m_model, m_args, m_output);
            return snippet.empty() ? "return 0;" : snippet;
        }

        /// Simulate set_function_snippet: parse, validate, replace, normalize
        std::pair<bool, std::string> setFunctionSnippet(std::string const & snippet)
        {
            // Reject unsupported comments
            if (snippet.find(ExpressionToGraphConverter::UNSUPPORTED_NODE_MARKER) != std::string::npos)
            {
                return {false, "Snippet contains unsupported node placeholders"};
            }

            // Validate by parsing into temp model
            nodes::Model tempModel;
            tempModel.createBeginEndWithDefaultInAndOuts();
            nodes::NodeId nodeId = 0;
            try
            {
                nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
                  snippet, tempModel, *m_parser, m_args, m_output);
            }
            catch (std::exception const & e)
            {
                return {false, e.what()};
            }
            if (nodeId == 0)
            {
                return {false, "Failed to parse snippet"};
            }

            // Apply to real model
            m_model->clear();
            m_model->createBeginEndWithDefaultInAndOuts();
            ExpressionToGraphConverter::convertSnippetToGraph(
              snippet, *m_model, *m_parser, m_args, m_output);
            m_model->updateGraphAndOrderIfNeeded();

            // Return normalized
            auto normalized = ExpressionToGraphConverter::convertGraphToSnippet(
              *m_model, m_args, m_output);
            return {true, normalized.empty() ? snippet : normalized};
        }

        std::unique_ptr<nodes::Model> m_model;
        std::unique_ptr<ExpressionParser> m_parser;
        std::vector<FunctionArgument> m_args = {{"pos", ArgumentType::Vector}};
        FunctionOutput m_output = FunctionOutput::defaultOutput();
    };

    // T049: get_function_snippet returns valid snippet for existing function

    TEST_F(MCPSnippetToolTest, GetSnippet_ExistingFunction_ReturnsValidSnippet)
    {
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x + pos.y;", *m_model, *m_parser, m_args, m_output);
        m_model->updateGraphAndOrderIfNeeded();

        auto snippet = getFunctionSnippet();
        EXPECT_FALSE(snippet.empty());
        EXPECT_NE(snippet.find("return"), std::string::npos);
    }

    // T050: get_function_snippet returns fallback for empty graph

    TEST_F(MCPSnippetToolTest, GetSnippet_EmptyGraph_ReturnsFallback)
    {
        // No graph setup — model has no nodes
        auto snippet = getFunctionSnippet();
        EXPECT_EQ(snippet, "return 0;");
    }

    // T051: set_function_snippet replaces graph and returns normalized snippet

    TEST_F(MCPSnippetToolTest, SetSnippet_ValidCode_ReplacesGraphAndNormalizes)
    {
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *m_model, *m_parser, m_args, m_output);
        m_model->updateGraphAndOrderIfNeeded();

        auto [success, normalized] = setFunctionSnippet("return pos.x + pos.y * 2;");
        EXPECT_TRUE(success);
        EXPECT_FALSE(normalized.empty());
        EXPECT_NE(normalized.find("return"), std::string::npos);

        // Verify idempotency: set again with normalized output should produce same
        auto [success2, normalized2] = setFunctionSnippet(normalized);
        EXPECT_TRUE(success2);
        EXPECT_EQ(normalized, normalized2);
    }

    // T052: set_function_snippet with parse error returns error and preserves graph

    TEST_F(MCPSnippetToolTest, SetSnippet_ParseError_PreservesGraphAndReturnsError)
    {
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *m_model, *m_parser, m_args, m_output);
        m_model->updateGraphAndOrderIfNeeded();
        auto originalSnippet = getFunctionSnippet();

        auto [success, errorMsg] = setFunctionSnippet("return +++invalid garbage;");
        EXPECT_FALSE(success);
        EXPECT_FALSE(errorMsg.empty());

        // Graph should be unchanged
        auto currentSnippet = getFunctionSnippet();
        EXPECT_EQ(originalSnippet, currentSnippet);
    }

    TEST_F(MCPSnippetToolTest, SetSnippet_UnsupportedComment_Rejected)
    {
        m_model->createBeginEndWithDefaultInAndOuts();
        auto [success, msg] =
          setFunctionSnippet("return /* unsupported: SomeNode */ + pos.x;");
        EXPECT_FALSE(success);
        EXPECT_NE(msg.find("unsupported"), std::string::npos);
    }

    // =====================================================================================
    // T061: get_program_snippet returns all functions in order
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, GetProgramSnippet_MultipleFunctions_ReturnsAllInOrder)
    {
        nodes::Assembly assembly;
        assembly.addModelIfNotExisting(10);
        assembly.addModelIfNotExisting(20);

        auto model10 = assembly.findModel(10);
        model10->setDisplayName("base");
        model10->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *model10, *m_parser, m_args, m_output);
        model10->updateGraphAndOrderIfNeeded();

        auto model20 = assembly.findModel(20);
        model20->setDisplayName("derived");
        model20->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.y;", *model20, *m_parser, m_args, m_output);
        model20->updateGraphAndOrderIfNeeded();

        auto result = ExpressionToGraphConverter::convertProgramToSnippet(assembly);
        EXPECT_FALSE(result.empty());
        EXPECT_NE(result.find("base_10"), std::string::npos);
        EXPECT_NE(result.find("derived_20"), std::string::npos);
        EXPECT_NE(result.find("return"), std::string::npos);
    }

    // =====================================================================================
    // T066: set_program_snippet creates all functions with correct cross-references
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_MultipleFunctions_CreatesAll)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        std::string program =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n"
          "\n"
          "// Function: combo (ID: 20)\n"
          "float combo_20(vec3 pos) {\n"
          "  return pos.y;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser);

        auto model10 = assembly.findModel(10);
        ASSERT_NE(model10, nullptr) << "Function ID 10 should exist";
        EXPECT_EQ(model10->getDisplayName().value_or(""), "sphere");

        auto model20 = assembly.findModel(20);
        ASSERT_NE(model20, nullptr) << "Function ID 20 should exist";
        EXPECT_EQ(model20->getDisplayName().value_or(""), "combo");

        // Both functions should produce valid snippets
        auto snippet10 = ExpressionToGraphConverter::convertGraphToSnippet(
          *model10, m_args, m_output, &assembly);
        EXPECT_NE(snippet10.find("return"), std::string::npos);

        auto snippet20 = ExpressionToGraphConverter::convertGraphToSnippet(
          *model20, m_args, m_output, &assembly);
        EXPECT_NE(snippet20.find("return"), std::string::npos);
    }

    // =====================================================================================
    // T067: removing a function that still has callers is rejected
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_MissingCalledFunction_Throws)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // combo calls sphere_10 but sphere is not defined
        std::string program =
          "// Function: combo (ID: 20)\n"
          "float combo_20(vec3 pos) {\n"
          "  return sphere_10(pos);\n"
          "}\n";

        EXPECT_THROW(
          ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser),
          std::runtime_error);
    }

    TEST_F(MCPSnippetToolTest, ProgramSnippetApplier_ReapplyingIdenticalFunction_IsUnchanged)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;
        std::string const program =
          "// Function: outer_block (ID: 10)\n"
          "float outer_block_10(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n";
        auto const first = ProgramSnippetApplier::apply(program, assembly, parser);
        ASSERT_TRUE(first.failed.empty());
        ASSERT_EQ(first.parsed.size(), 1u);

        // Same name and body under a different id: no second function must appear.
        std::string const again =
          "// Function: outer_block (ID: 11)\n"
          "float outer_block_11(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n";
        auto const second = ProgramSnippetApplier::apply(again, assembly, parser);

        EXPECT_TRUE(second.failed.empty());
        EXPECT_TRUE(second.parsed.empty());
        ASSERT_EQ(second.unchanged.size(), 1u);
        EXPECT_EQ(second.unchanged.front().resourceId, 10u);
        EXPECT_EQ(assembly.findModel(11), nullptr);
    }

    TEST_F(MCPSnippetToolTest, ProgramSnippetApplier_IdenticalBodyUnderNewName_AppliesWithHint)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;
        ASSERT_TRUE(ProgramSnippetApplier::apply(
                      "// Function: box (ID: 10)\n"
                      "float box_10(vec3 pos) {\n"
                      "  return pos.x;\n"
                      "}\n",
                      assembly,
                      parser)
                      .failed.empty());

        auto const second = ProgramSnippetApplier::apply(
          "// Function: cube (ID: 11)\n"
          "float cube_11(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n",
          assembly,
          parser);

        ASSERT_TRUE(second.failed.empty());
        ASSERT_EQ(second.parsed.size(), 1u);
        ASSERT_FALSE(second.hints.empty());
        EXPECT_NE(second.hints.front().find("box"), std::string::npos);
    }

    TEST_F(MCPSnippetToolTest, ProgramSnippetApplier_SameNameDifferentBody_IsRejected)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;
        ASSERT_TRUE(ProgramSnippetApplier::apply(
                      "// Function: outer_block (ID: 10)\n"
                      "float outer_block_10(vec3 pos) {\n"
                      "  return pos.x;\n"
                      "}\n",
                      assembly,
                      parser)
                      .failed.empty());

        auto const second = ProgramSnippetApplier::apply(
          "// Function: outer_block (ID: 11)\n"
          "float outer_block_11(vec3 pos) {\n"
          "  return pos.y;\n"
          "}\n",
          assembly,
          parser);

        ASSERT_FALSE(second.failed.empty());
        EXPECT_NE(second.failed.front().message.find("already exists"), std::string::npos);
        EXPECT_EQ(assembly.findModel(11), nullptr);
    }

    TEST_F(MCPSnippetToolTest, ProgramSnippetApplier_RejectForeignIdsFlag_RejectsInsteadOfOverwrite)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;
        ASSERT_TRUE(ProgramSnippetApplier::apply(
                      "// Function: outer_block (ID: 10)\n"
                      "float outer_block_10(vec3 pos) {\n"
                      "  return pos.x;\n"
                      "}\n",
                      assembly,
                      parser)
                      .failed.empty());

        auto const second = ProgramSnippetApplier::apply(
          "// Function: other_block (ID: 10)\n"
          "float other_block_10(vec3 pos) {\n"
          "  return pos.y;\n"
          "}\n",
          assembly,
          parser,
          /*rejectForeignIds=*/true);

        ASSERT_FALSE(second.failed.empty());
        EXPECT_NE(second.failed.front().message.find("already owned by"), std::string::npos)
          << second.failed.front().message;
        auto const model = assembly.findModel(10);
        ASSERT_NE(model, nullptr);
        EXPECT_EQ(model->getDisplayName().value_or(""), "outer_block");
    }

    // =====================================================================================
    // T003: isReservedKeyword accepts valid names and rejects reserved keywords
    // =====================================================================================

    TEST(ArgumentUtilsTest, IsReservedKeyword_ReservedTypes_ReturnsTrue)
    {
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("float"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("vec3"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("int"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("void"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("bool"));
    }

    TEST(ArgumentUtilsTest, IsReservedKeyword_ControlFlow_ReturnsTrue)
    {
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("return"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("if"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("else"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("for"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("while"));
    }

    TEST(ArgumentUtilsTest, IsReservedKeyword_BuiltinFunctions_ReturnsTrue)
    {
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("sin"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("length"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("normalize"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("smoothstep"));
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("clamp"));
    }

    TEST(ArgumentUtilsTest, IsReservedKeyword_ValidNames_ReturnsFalse)
    {
        EXPECT_FALSE(ArgumentUtils::isReservedKeyword("pos"));
        EXPECT_FALSE(ArgumentUtils::isReservedKeyword("radius"));
        EXPECT_FALSE(ArgumentUtils::isReservedKeyword("height"));
        EXPECT_FALSE(ArgumentUtils::isReservedKeyword("myVar"));
        EXPECT_FALSE(ArgumentUtils::isReservedKeyword("scale_factor"));
    }

    // =====================================================================================
    // T004: get_function_snippet returns arguments for multi-argument function
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, GetSnippet_MultiArgFunction_ReturnsArguments)
    {
        m_args = {{"pos", ArgumentType::Vector}, {"radius", ArgumentType::Scalar}};
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return length(pos) - radius;", *m_model, *m_parser, m_args, m_output);
        m_model->updateGraphAndOrderIfNeeded();

        auto snippet = ExpressionToGraphConverter::convertGraphToSnippet(
          *m_model, m_args, m_output);
        EXPECT_FALSE(snippet.empty());

        // Verify Begin node has both argument ports
        auto * beginNode = m_model->getBeginNode();
        ASSERT_NE(beginNode, nullptr);
        auto const & outputs = beginNode->getOutputs();
        EXPECT_EQ(outputs.size(), 2u);
        EXPECT_NE(outputs.find("pos"), outputs.end());
        EXPECT_NE(outputs.find("radius"), outputs.end());
    }

    // =====================================================================================
    // T005: get_function_snippet returns correct output_type
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, GetSnippet_ScalarOutput_ReturnsFloat)
    {
        m_output = FunctionOutput("result", ArgumentType::Scalar);
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *m_model, *m_parser, m_args, m_output);
        m_model->updateGraphAndOrderIfNeeded();

        // End node should have scalar connection
        auto * endNode = m_model->getEndNode();
        ASSERT_NE(endNode, nullptr);
        auto const & params = endNode->constParameter();
        auto shapeIt = params.find(nodes::FieldNames::Shape);
        EXPECT_NE(shapeIt, params.end());
    }

    // =====================================================================================
    // T006: get_function_snippet returns empty arguments for no-argument function
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, GetSnippet_NoArgs_NoExtraArguments)
    {
        // With no explicit args, convertSnippetToGraph creates no extra Begin outputs
        // beyond those the model defaults to. A "return 5.0;" body needs no inputs.
        std::vector<FunctionArgument> noArgs;
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return 5.0;", *m_model, *m_parser, noArgs, m_output);
        m_model->updateGraphAndOrderIfNeeded();

        // The snippet "return 5.0" should produce a valid snippet without requiring args
        auto snippet = ExpressionToGraphConverter::convertGraphToSnippet(
          *m_model, noArgs, m_output);
        EXPECT_NE(snippet.find("return"), std::string::npos);
    }

    // =====================================================================================
    // T007: Signature round-trip fidelity
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SignatureRoundTrip_GetSetGet_IdenticalArguments)
    {
        m_args = {{"pos", ArgumentType::Vector}, {"radius", ArgumentType::Scalar}};
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return length(pos) - radius;", *m_model, *m_parser, m_args, m_output);
        m_model->updateGraphAndOrderIfNeeded();

        // Get first snippet
        auto snippet1 = ExpressionToGraphConverter::convertGraphToSnippet(
          *m_model, m_args, m_output);
        EXPECT_FALSE(snippet1.empty());

        // Set it back
        nodes::Model tempModel;
        tempModel.createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          snippet1, tempModel, *m_parser, m_args, m_output);
        tempModel.updateGraphAndOrderIfNeeded();

        // Get second snippet
        auto snippet2 = ExpressionToGraphConverter::convertGraphToSnippet(
          tempModel, m_args, m_output);
        EXPECT_EQ(snippet1, snippet2);

        // Both models should have same Begin node outputs
        auto * begin1 = m_model->getBeginNode();
        auto * begin2 = tempModel.getBeginNode();
        ASSERT_NE(begin1, nullptr);
        ASSERT_NE(begin2, nullptr);
        EXPECT_EQ(begin1->getOutputs().size(), begin2->getOutputs().size());
    }

    // =====================================================================================
    // T008: set_function_snippet creates correct argument ports on Begin node
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetSnippet_MultiArgs_CreatesBeginNodePorts)
    {
        m_args = {{"pos", ArgumentType::Vector}, {"radius", ArgumentType::Scalar}};
        m_model->createBeginEndWithDefaultInAndOuts();
        auto nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
          "return length(pos) - radius;", *m_model, *m_parser, m_args, m_output);
        EXPECT_NE(nodeId, 0u);
        m_model->updateGraphAndOrderIfNeeded();

        auto * beginNode = m_model->getBeginNode();
        ASSERT_NE(beginNode, nullptr);
        auto const & outputs = beginNode->getOutputs();
        EXPECT_EQ(outputs.size(), 2u);

        auto posIt = outputs.find("pos");
        ASSERT_NE(posIt, outputs.end());
        EXPECT_EQ(posIt->second.getTypeIndex(), nodes::ParameterTypeIndex::Float3);

        auto radiusIt = outputs.find("radius");
        ASSERT_NE(radiusIt, outputs.end());
        EXPECT_EQ(radiusIt->second.getTypeIndex(), nodes::ParameterTypeIndex::Float);
    }

    // =====================================================================================
    // T009: set_function_snippet updates arguments on existing function (add new argument)
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetSnippet_AddArgument_UpdatesBeginNode)
    {
        // Initial setup with one argument
        m_args = {{"pos", ArgumentType::Vector}};
        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *m_model, *m_parser, m_args, m_output);
        m_model->updateGraphAndOrderIfNeeded();

        // Now set with two arguments
        std::vector<FunctionArgument> newArgs = {
          {"pos", ArgumentType::Vector}, {"scale", ArgumentType::Scalar}};

        nodes::Model updatedModel;
        updatedModel.createBeginEndWithDefaultInAndOuts();
        auto nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x * scale;", updatedModel, *m_parser, newArgs, m_output);
        EXPECT_NE(nodeId, 0u);
        updatedModel.updateGraphAndOrderIfNeeded();

        auto * beginNode = updatedModel.getBeginNode();
        ASSERT_NE(beginNode, nullptr);
        auto const & outputs = beginNode->getOutputs();
        EXPECT_EQ(outputs.size(), 2u);
        EXPECT_NE(outputs.find("scale"), outputs.end());
    }

    // =====================================================================================
    // T010: create_function_from_snippet with arguments creates correct Begin node ports
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, CreateFromSnippet_WithArgs_CreatesBeginNodePorts)
    {
        std::vector<FunctionArgument> args = {
          {"pos", ArgumentType::Vector}, {"height", ArgumentType::Scalar}};
        FunctionOutput output("result", ArgumentType::Scalar);

        nodes::Model model;
        model.createBeginEndWithDefaultInAndOuts();
        auto nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.y - height;", model, *m_parser, args, output);
        EXPECT_NE(nodeId, 0u);
        model.updateGraphAndOrderIfNeeded();

        auto * beginNode = model.getBeginNode();
        ASSERT_NE(beginNode, nullptr);
        auto const & outputs = beginNode->getOutputs();
        EXPECT_EQ(outputs.size(), 2u);
        EXPECT_NE(outputs.find("pos"), outputs.end());
        EXPECT_NE(outputs.find("height"), outputs.end());
    }

    // =====================================================================================
    // T013: Reserved keyword rejection for set_function_snippet
    // =====================================================================================

    TEST(ArgumentUtilsTest, IsReservedKeyword_FloatAsArgName_Rejected)
    {
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("float"));
    }

    // =====================================================================================
    // T014: Reserved keyword rejection for create_function_from_snippet
    // =====================================================================================

    TEST(ArgumentUtilsTest, IsReservedKeyword_LengthAsArgName_Rejected)
    {
        EXPECT_TRUE(ArgumentUtils::isReservedKeyword("length"));
    }

    // =====================================================================================
    // T020: get_program_snippet returns functions in topological order with full signatures
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, GetProgramSnippet_MultipleWithSignatures_TopologicalOrder)
    {
        nodes::Assembly assembly;
        assembly.addModelIfNotExisting(10);
        assembly.addModelIfNotExisting(20);

        auto model10 = assembly.findModel(10);
        model10->setDisplayName("sphere");
        model10->createBeginEndWithDefaultInAndOuts();
        std::vector<FunctionArgument> sphereArgs = {
          {"pos", ArgumentType::Vector}, {"radius", ArgumentType::Scalar}};
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return length(pos) - radius;", *model10, *m_parser, sphereArgs, m_output);
        model10->updateGraphAndOrderIfNeeded();

        auto model20 = assembly.findModel(20);
        model20->setDisplayName("shell");
        model20->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *model20, *m_parser, m_args, m_output);
        model20->updateGraphAndOrderIfNeeded();

        auto result = ExpressionToGraphConverter::convertProgramToSnippet(assembly);
        EXPECT_FALSE(result.empty());

        // Should contain both function signatures
        EXPECT_NE(result.find("sphere_10"), std::string::npos);
        EXPECT_NE(result.find("shell_20"), std::string::npos);

        // sphere_10 should have multi-arg signature
        EXPECT_NE(result.find("vec3 pos"), std::string::npos);
        EXPECT_NE(result.find("float radius"), std::string::npos);
    }

    // =====================================================================================
    // T021: set_program_snippet with modified function arguments updates graph
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_ModifiedArguments_UpdatesGraph)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // First create with one argument
        std::string program1 =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program1, assembly, parser);

        // Now update with two arguments
        std::string program2 =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos, float radius) {\n"
          "  float v0 = length(pos);\n"
          "  float v1 = v0 - radius;\n"
          "  return v1;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program2, assembly, parser);

        auto model10 = assembly.findModel(10);
        ASSERT_NE(model10, nullptr);

        auto * beginNode = model10->getBeginNode();
        ASSERT_NE(beginNode, nullptr);
        auto const & outputs = beginNode->getOutputs();
        EXPECT_EQ(outputs.size(), 2u);
        EXPECT_NE(outputs.find("pos"), outputs.end());
        EXPECT_NE(outputs.find("radius"), outputs.end());
    }

    // =====================================================================================
    // T022: set_program_snippet with new function creates new function resource
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_NewFunction_CreatesResource)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // Create initial function
        std::string program1 =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program1, assembly, parser);
        EXPECT_NE(assembly.findModel(10), nullptr);

        // Add a new function
        std::string program2 =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n"
          "\n"
          "// Function: box (ID: 30)\n"
          "float box_30(vec3 pos) {\n"
          "  return pos.y;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program2, assembly, parser);
        EXPECT_NE(assembly.findModel(10), nullptr);
        EXPECT_NE(assembly.findModel(30), nullptr);
    }

    // =====================================================================================
    // T023: set_program_snippet preserves functions not in snippet
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_PreservesExistingFunctions)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // Create two functions
        std::string program1 =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n"
          "\n"
          "// Function: box (ID: 20)\n"
          "float box_20(vec3 pos) {\n"
          "  return pos.y;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program1, assembly, parser);
        EXPECT_NE(assembly.findModel(10), nullptr);
        EXPECT_NE(assembly.findModel(20), nullptr);

        // Update only sphere — box should still exist
        std::string program2 =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return pos.z;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program2, assembly, parser);
        EXPECT_NE(assembly.findModel(10), nullptr);
        EXPECT_NE(assembly.findModel(20), nullptr);
    }

    // =====================================================================================
    // T024: Program round-trip: get → set → get produces equivalent output
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, ProgramRoundTrip_GetSetGet_Equivalent)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        assembly.addModelIfNotExisting(10);
        auto model10 = assembly.findModel(10);
        model10->setDisplayName("sphere");
        model10->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *model10, *m_parser, m_args, m_output);
        model10->updateGraphAndOrderIfNeeded();

        // Get program
        auto snippet1 = ExpressionToGraphConverter::convertProgramToSnippet(assembly);
        EXPECT_FALSE(snippet1.empty());

        // Set it back
        nodes::Assembly assembly2;
        ExpressionToGraphConverter::setProgramSnippet(snippet1, assembly2, parser);

        // Get again
        auto snippet2 = ExpressionToGraphConverter::convertProgramToSnippet(assembly2);
        EXPECT_FALSE(snippet2.empty());

        // Both should contain the same function
        EXPECT_NE(snippet1.find("sphere_10"), std::string::npos);
        EXPECT_NE(snippet2.find("sphere_10"), std::string::npos);
    }

    // =====================================================================================
    // T017: get_program_snippet response contains root_functions array with correct resource IDs
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, AnnotateRootFunctions_WithRootIds_AddsRootAnnotation)
    {
        nodes::Assembly assembly;
        assembly.addModelIfNotExisting(10);
        assembly.addModelIfNotExisting(20);

        auto model10 = assembly.findModel(10);
        model10->setDisplayName("sphere");
        model10->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return length(pos) - 5.0;", *model10, *m_parser, m_args, m_output);
        model10->updateGraphAndOrderIfNeeded();

        auto model20 = assembly.findModel(20);
        model20->setDisplayName("shell");
        model20->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *model20, *m_parser, m_args, m_output);
        model20->updateGraphAndOrderIfNeeded();

        auto snippet = ExpressionToGraphConverter::convertProgramToSnippet(assembly);

        // Mark function 20 as root
        std::set<nodes::ResourceId> rootIds = {20};
        auto annotated = ExpressionToGraphConverter::annotateRootFunctions(snippet, rootIds);

        // Function 20 should have [root] annotation
        EXPECT_NE(annotated.find("(ID: 20) [root]"), std::string::npos);
        // Function 10 should NOT have [root] annotation
        EXPECT_EQ(annotated.find("(ID: 10) [root]"), std::string::npos);
    }

    // =====================================================================================
    // T020: set_program_snippet preserves functions not included in the snippet
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_OmittedFunction_IsPreserved)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // Create three functions: A, B, C
        std::string fullProgram =
          "// Function: funcA (ID: 10)\n"
          "float funcA_10(vec3 pos) {\n"
          "  return pos.x;\n"
          "}\n"
          "\n"
          "// Function: funcB (ID: 20)\n"
          "float funcB_20(vec3 pos) {\n"
          "  return pos.y;\n"
          "}\n"
          "\n"
          "// Function: funcC (ID: 30)\n"
          "float funcC_30(vec3 pos) {\n"
          "  return pos.z;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(fullProgram, assembly, parser);

        // Now set only A and C, omitting B
        std::string partialProgram =
          "// Function: funcA (ID: 10)\n"
          "float funcA_10(vec3 pos) {\n"
          "  return pos.x * 2;\n"
          "}\n"
          "\n"
          "// Function: funcC (ID: 30)\n"
          "float funcC_30(vec3 pos) {\n"
          "  return pos.z * 2;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(partialProgram, assembly, parser);

        // B should still exist and be unchanged
        auto modelB = assembly.findModel(20);
        ASSERT_NE(modelB, nullptr) << "Function B (ID:20) should still exist";

        auto snippetB = ExpressionToGraphConverter::convertGraphToSnippet(
          *modelB, m_args, m_output);
        EXPECT_NE(snippetB.find("return"), std::string::npos)
          << "Function B should still have a meaningful body, got: " << snippetB;
        EXPECT_EQ(snippetB.find("return 0;"), std::string::npos)
          << "Function B should NOT be zeroed out, got: " << snippetB;
    }

    // =====================================================================================
    // T018: get_program_snippet snippet text includes [root] annotation on function headers
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, AnnotateRootFunctions_MultipleRoots_AnnotatesAll)
    {
        nodes::Assembly assembly;
        assembly.addModelIfNotExisting(10);
        assembly.addModelIfNotExisting(20);

        auto model10 = assembly.findModel(10);
        model10->setDisplayName("sphere");
        model10->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *model10, *m_parser, m_args, m_output);
        model10->updateGraphAndOrderIfNeeded();

        auto model20 = assembly.findModel(20);
        model20->setDisplayName("shell");
        model20->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.y;", *model20, *m_parser, m_args, m_output);
        model20->updateGraphAndOrderIfNeeded();

        auto snippet = ExpressionToGraphConverter::convertProgramToSnippet(assembly);

        // Both functions are roots
        std::set<nodes::ResourceId> rootIds = {10, 20};
        auto annotated = ExpressionToGraphConverter::annotateRootFunctions(snippet, rootIds);

        EXPECT_NE(annotated.find("(ID: 10) [root]"), std::string::npos);
        EXPECT_NE(annotated.find("(ID: 20) [root]"), std::string::npos);
    }

    // =====================================================================================
    // T019: get_program_snippet includes non-root functions without [root] annotation
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, AnnotateRootFunctions_EmptyRootSet_NoAnnotations)
    {
        nodes::Assembly assembly;
        assembly.addModelIfNotExisting(10);

        auto model10 = assembly.findModel(10);
        model10->setDisplayName("sphere");
        model10->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *model10, *m_parser, m_args, m_output);
        model10->updateGraphAndOrderIfNeeded();

        auto snippet = ExpressionToGraphConverter::convertProgramToSnippet(assembly);

        // No root functions
        std::set<nodes::ResourceId> rootIds;
        auto annotated = ExpressionToGraphConverter::annotateRootFunctions(snippet, rootIds);

        // Should be unchanged
        EXPECT_EQ(annotated, snippet);
        EXPECT_EQ(annotated.find("[root]"), std::string::npos);
    }

    // =====================================================================================
    // setFunctionSnippet preserves arbitrary output names (e.g. "shape")
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetFunctionSnippet_PreservesOutputName_Shape)
    {
        // Setup: create a model using "shape" output (as created by createFunctionFromSnippet)
        FunctionOutput shapeOutput("shape", ArgumentType::Scalar);

        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *m_model, *m_parser, m_args, shapeOutput);
        m_model->updateGraphAndOrderIfNeeded();

        // Verify initial state: End node has "shape" connected
        auto * endNode = m_model->getEndNode();
        ASSERT_NE(endNode, nullptr);
        auto const & params = endNode->constParameter();
        auto shapeIt = params.find("shape");
        ASSERT_NE(shapeIt, params.end());
        EXPECT_TRUE(shapeIt->second.getConstSource().has_value());

        // Now simulate setFunctionSnippet by extracting connected outputs from existing model
        std::vector<FunctionOutput> outputs;
        for (auto const & [name, param] : endNode->constParameter())
        {
            if (param.getConstSource().has_value())
            {
                auto typeIdx = param.getConstSource()->type;
                if (typeIdx == nodes::ParameterTypeIndex::Float3)
                {
                    outputs.emplace_back(name, ArgumentType::Vector);
                }
                else
                {
                    outputs.emplace_back(name, ArgumentType::Scalar);
                }
            }
        }
        ASSERT_FALSE(outputs.empty());

        // Parse new snippet into temp model, then apply
        nodes::Model tempModel;
        tempModel.createBeginEnd();
        auto nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.y * 2;", tempModel, *m_parser, m_args, outputs, nullptr);
        ASSERT_NE(nodeId, 0u);

        *m_model = std::move(tempModel);
        m_model->updateGraphAndOrderIfNeeded();

        // Verify: End node still has "shape" connected (not "result")
        endNode = m_model->getEndNode();
        ASSERT_NE(endNode, nullptr);
        auto const & newParams = endNode->constParameter();

        auto newShapeIt = newParams.find("shape");
        EXPECT_NE(newShapeIt, newParams.end());
        if (newShapeIt != newParams.end())
        {
            EXPECT_TRUE(newShapeIt->second.getConstSource().has_value())
              << "Output 'shape' should be connected after set_function_snippet";
        }

        // "result" should NOT be present or at least not connected
        auto resultIt = newParams.find("result");
        if (resultIt != newParams.end())
        {
            EXPECT_FALSE(resultIt->second.getConstSource().has_value())
              << "Output 'result' should not be connected (we should use 'shape')";
        }
    }

    TEST_F(MCPSnippetToolTest, SetFunctionSnippet_PreservesArguments_WhenNotExplicit)
    {
        // Setup: create model with custom arguments
        std::vector<FunctionArgument> customArgs = {
          {"pos", ArgumentType::Vector},
          {"radius", ArgumentType::Scalar}
        };
        FunctionOutput shapeOutput("shape", ArgumentType::Scalar);

        m_model->createBeginEndWithDefaultInAndOuts();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return sqrt(pos.x * pos.x + pos.y * pos.y) - radius;",
          *m_model, *m_parser, customArgs, shapeOutput);
        m_model->updateGraphAndOrderIfNeeded();

        // Extract args from Begin node (simulating what setFunctionSnippet should do)
        std::vector<FunctionArgument> extractedArgs;
        auto * beginNode = m_model->getBeginNode();
        ASSERT_NE(beginNode, nullptr);
        for (auto const & [portName, port] : beginNode->getOutputs())
        {
            if (port.getTypeIndex() == nodes::ParameterTypeIndex::Float3)
            {
                extractedArgs.emplace_back(portName, ArgumentType::Vector);
            }
            else if (port.getTypeIndex() == nodes::ParameterTypeIndex::Float)
            {
                extractedArgs.emplace_back(portName, ArgumentType::Scalar);
            }
        }

        // Should have found pos(vec3) and radius(float)
        ASSERT_EQ(extractedArgs.size(), 2u);
        bool hasPos = false;
        bool hasRadius = false;
        for (auto const & arg : extractedArgs)
        {
            if (arg.name == "pos") hasPos = true;
            if (arg.name == "radius") hasRadius = true;
        }
        EXPECT_TRUE(hasPos);
        EXPECT_TRUE(hasRadius);
    }

    TEST_F(MCPSnippetToolTest, GetFunctionSnippet_ExtractsArbitraryOutputName)
    {
        // Create a model with a non-standard output name "distance"
        FunctionOutput distanceOutput("distance", ArgumentType::Scalar);

        m_model->createBeginEnd();
        auto nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *m_model, *m_parser, m_args, distanceOutput);
        ASSERT_NE(nodeId, 0u);
        m_model->updateGraphAndOrderIfNeeded();

        // Extract connected outputs from End node (simulating getFunctionSnippet)
        std::vector<FunctionOutput> outputs;
        auto * endNode = m_model->getEndNode();
        ASSERT_NE(endNode, nullptr);
        for (auto const & [name, param] : endNode->constParameter())
        {
            if (param.getConstSource().has_value())
            {
                auto typeIdx = param.getConstSource()->type;
                if (typeIdx == nodes::ParameterTypeIndex::Float3)
                {
                    outputs.emplace_back(name, ArgumentType::Vector);
                }
                else
                {
                    outputs.emplace_back(name, ArgumentType::Scalar);
                }
            }
        }

        // Should find "distance", not "shape" or "result"
        ASSERT_EQ(outputs.size(), 1u);
        EXPECT_EQ(outputs.front().name, "distance");
        EXPECT_EQ(outputs.front().type, ArgumentType::Scalar);

        // Convert to snippet using extracted outputs instead of defaultOutput()
        auto snippet = ExpressionToGraphConverter::convertGraphToSnippet(
          *m_model, m_args, outputs, nullptr);
        EXPECT_FALSE(snippet.empty());
        EXPECT_NE(snippet.find("return"), std::string::npos);
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_PreservesExistingOutputNames)
    {
        // Create an assembly with a function that has "shape" as its output
        nodes::Assembly assembly;
        assembly.addModelIfNotExisting(42);
        auto model = assembly.findModel(42);
        ASSERT_NE(model, nullptr);
        model->setDisplayName("MyFunc");

        FunctionOutput shapeOutput("shape", ArgumentType::Scalar);
        model->createBeginEnd();
        ExpressionToGraphConverter::convertSnippetToGraph(
          "return pos.x;", *model, *m_parser, m_args, shapeOutput);
        model->updateGraphAndOrderIfNeeded();

        // Verify initial state
        auto * endNode = model->getEndNode();
        ASSERT_NE(endNode, nullptr);
        {
            auto shapeIt = endNode->constParameter().find("shape");
            ASSERT_NE(shapeIt, endNode->constParameter().end());
            EXPECT_TRUE(shapeIt->second.getConstSource().has_value());
        }

        // Now run setProgramSnippet with a program that uses plain "float" return
        // (which would normally default to "result")
        std::string program =
          "// Function: MyFunc (ID: 42)\n"
          "float MyFunc_42(vec3 pos) {\n"
          "  return pos.y;\n"
          "}\n";

        ExpressionParser parser;
        ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser);

        // After setProgramSnippet, the output should still be "shape" (not "result")
        auto updatedModel = assembly.findModel(42);
        ASSERT_NE(updatedModel, nullptr);

        auto * updatedEnd = updatedModel->getEndNode();
        ASSERT_NE(updatedEnd, nullptr);

        auto const & params = updatedEnd->constParameter();
        auto shapeIt = params.find("shape");
        EXPECT_NE(shapeIt, params.end())
          << "Output 'shape' should be preserved after setProgramSnippet roundtrip";
        if (shapeIt != params.end())
        {
            EXPECT_TRUE(shapeIt->second.getConstSource().has_value())
              << "Output 'shape' should still be connected";
        }
    }

    // =====================================================================================
    // Vec3-returning cross-function call used as argument to another function call
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_Vec3CrossFunctionCallAsArgument_ConnectsCorrectly)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // twist_1 returns vec3, box_4 takes vec3 pos, main calls box_4(size, twist_1(pos, 0.1))
        std::string program =
          "// Function: twist (ID: 1)\n"
          "vec3 twist_1(vec3 pos, float twist_rate) {\n"
          "  float angle = pos.z * twist_rate;\n"
          "  float c = cos(angle);\n"
          "  float s = sin(angle);\n"
          "  return vec3(c * pos.x - s * pos.y, s * pos.x + c * pos.y, pos.z);\n"
          "}\n"
          "\n"
          "// Function: box (ID: 4)\n"
          "float box_4(vec3 b, vec3 pos) {\n"
          "  float v0 = abs(pos) - vec3(0.5, 0.5, 0.5) * b;\n"
          "  return length(max(v0, vec3(0, 0, 0))) + min(0, max(v0.x, max(v0.y, v0.z)));\n"
          "}\n"
          "\n"
          "// Function: main (ID: 3) [root]\n"
          "float main_3(vec3 pos) {\n"
          "  return box_4(vec3(30, 30, 60), twist_1(pos, 0.1));\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser);

        auto mainModel = assembly.findModel(3);
        ASSERT_NE(mainModel, nullptr) << "main function (ID 3) should exist";

        // The main function's snippet should contain the twist call, not just "0"
        auto snippet = ExpressionToGraphConverter::convertGraphToSnippet(
          *mainModel, m_args, m_output, &assembly);
        EXPECT_NE(snippet.find("twist_1"), std::string::npos)
          << "main should reference twist_1, got: " << snippet;
        EXPECT_EQ(snippet.find("return 0"), std::string::npos)
          << "main should NOT be 'return 0', got: " << snippet;
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_Vec3CrossCall_WithPreExistingFunctions)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // Pre-populate assembly with functions at IDs 1,3,4,5 (simulating existing document)
        assembly.addModelIfNotExisting(1);
        auto preModel1 = assembly.findModel(1);
        preModel1->setDisplayName("honeycomb");
        preModel1->createBeginEnd();
        // Add a scalar output named "shape" to mimic existing honeycomb
        {
            std::vector<FunctionArgument> preArgs = {{"pos", ArgumentType::Vector}};
            FunctionOutput preOut{"shape", ArgumentType::Scalar};
            ExpressionToGraphConverter::convertSnippetToGraph(
              "return 1.0;", *preModel1, parser, preArgs, preOut);
        }

        assembly.addModelIfNotExisting(3);
        auto preModel3 = assembly.findModel(3);
        preModel3->setDisplayName("main");
        preModel3->createBeginEnd();

        assembly.addModelIfNotExisting(4);
        auto preModel4 = assembly.findModel(4);
        preModel4->setDisplayName("box");
        preModel4->createBeginEnd();

        assembly.addModelIfNotExisting(5);
        auto preModel5 = assembly.findModel(5);
        preModel5->setDisplayName("sphere");
        preModel5->createBeginEnd();

        // Now apply the program snippet with twist at ID 1 (replacing honeycomb)
        std::string program =
          "// Function: twist (ID: 1)\n"
          "vec3 twist_1(vec3 pos, float twist_rate) {\n"
          "  float angle = pos.z * twist_rate;\n"
          "  float c = cos(angle);\n"
          "  float s = sin(angle);\n"
          "  return vec3(c * pos.x - s * pos.y, s * pos.x + c * pos.y, pos.z);\n"
          "}\n"
          "\n"
          "// Function: box (ID: 4)\n"
          "float box_4(vec3 b, vec3 pos) {\n"
          "  float v0 = abs(pos) - vec3(0.5, 0.5, 0.5) * b;\n"
          "  return length(max(v0, vec3(0, 0, 0))) + min(0, max(v0.x, max(v0.y, v0.z)));\n"
          "}\n"
          "\n"
          "// Function: main (ID: 3) [root]\n"
          "float main_3(vec3 pos) {\n"
          "  return box_4(vec3(30, 30, 60), twist_1(pos, 0.1));\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser);

        auto mainModel = assembly.findModel(3);
        ASSERT_NE(mainModel, nullptr);

        auto snippet = ExpressionToGraphConverter::convertGraphToSnippet(
          *mainModel, m_args, m_output, &assembly);
        EXPECT_NE(snippet.find("twist_1"), std::string::npos)
          << "main should reference twist_1 (with pre-existing functions), got: " << snippet;
        EXPECT_EQ(snippet.find("return 0"), std::string::npos)
          << "main should NOT be 'return 0' (with pre-existing functions), got: " << snippet;
    }

    // =====================================================================================
    // setProgramSnippet: replacing scalar function with vec3 function at same ID
    // must not preserve the old scalar output type
    // =====================================================================================
    TEST_F(MCPSnippetToolTest, SetProgramSnippet_Vec3ReplacesScalar_OutputTypePreserved)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // Pre-populate: model at ID 1 is "honeycomb" with scalar output "shape"
        assembly.addModelIfNotExisting(1);
        auto preModel = assembly.findModel(1);
        preModel->setDisplayName("honeycomb");
        preModel->createBeginEnd();
        {
            std::vector<FunctionArgument> preArgs = {{"pos", ArgumentType::Vector}};
            FunctionOutput preOut{"shape", ArgumentType::Scalar};
            ExpressionToGraphConverter::convertSnippetToGraph(
              "return 1.0;", *preModel, parser, preArgs, preOut);
            preModel->updateGraphAndOrderIfNeeded();
        }

        // Pre-populate: model at ID 3 is "main" (empty)
        assembly.addModelIfNotExisting(3);
        auto preMain = assembly.findModel(3);
        preMain->setDisplayName("main");
        preMain->createBeginEnd();

        // Apply snippet: twist at ID 1 now returns vec3, main calls it
        std::string program =
          "// Function: twist (ID: 1)\n"
          "vec3 twist_1(vec3 pos, float twist_rate) {\n"
          "  float angle = pos.z * twist_rate;\n"
          "  float c = cos(angle);\n"
          "  float s = sin(angle);\n"
          "  return vec3(c * pos.x - s * pos.y, s * pos.x + c * pos.y, pos.z);\n"
          "}\n"
          "\n"
          "// Function: main (ID: 3) [root]\n"
          "float main_3(vec3 pos) {\n"
          "  return length(twist_1(pos, 0.1)) - 10.0;\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser);

        // Verify twist (ID 1) has vec3 output, not scalar
        auto twistModel = assembly.findModel(1);
        ASSERT_NE(twistModel, nullptr);
        auto * endNode = twistModel->getEndNode();
        ASSERT_NE(endNode, nullptr);

        bool hasVec3Output = false;
        for (auto const & [name, param] : endNode->constParameter())
        {
            if (param.getConstSource().has_value())
            {
                hasVec3Output =
                  param.getConstSource()->type == nodes::ParameterTypeIndex::Float3;
            }
        }
        EXPECT_TRUE(hasVec3Output)
          << "twist (ID 1) should have a vec3 output after replacing scalar honeycomb";

        // Verify main (ID 3) correctly references twist_1
        auto mainModel = assembly.findModel(3);
        ASSERT_NE(mainModel, nullptr);
        auto mainSnippet = ExpressionToGraphConverter::convertGraphToSnippet(
          *mainModel, m_args, m_output, &assembly);
        EXPECT_NE(mainSnippet.find("twist_1"), std::string::npos)
          << "main should reference twist_1, got: " << mainSnippet;
        EXPECT_EQ(mainSnippet.find("return 0"), std::string::npos)
          << "main should NOT be 'return 0', got: " << mainSnippet;
    }

    // =====================================================================================
    // Multi-output functions in set_program_snippet should parse arguments correctly
    // (regression: the first (...) was the output list, not the argument list)
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_MultiOutputFunction_ParsesArgumentsCorrectly)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        std::string program =
          "// Function: helper (ID: 10)\n"
          "float helper_10(vec3 pos, float size) {\n"
          "  return length(pos) - size;\n"
          "}\n"
          "\n"
          "// Function: myFunc (ID: 20)\n"
          "(float shape, vec3 color) myFunc_20(float factor, vec3 pos) {\n"
          "  shape = helper_10(pos, factor);\n"
          "  color = vec3(factor, 0, 0);\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser);

        auto model20 = assembly.findModel(20);
        ASSERT_NE(model20, nullptr) << "Function ID 20 should exist";
        EXPECT_EQ(model20->getDisplayName().value_or(""), "myFunc");

        // Verify the function has correct arguments (factor, pos) — not the outputs
        auto * beginNode = model20->getBeginNode();
        ASSERT_NE(beginNode, nullptr);

        bool hasFactorInput = false;
        bool hasPosInput = false;
        bool hasShapeInput = false;
        for (auto const & [portName, port] : beginNode->getOutputs())
        {
            if (portName == "factor")
                hasFactorInput = true;
            if (portName == "pos")
                hasPosInput = true;
            if (portName == "shape")
                hasShapeInput = true;
        }
        EXPECT_TRUE(hasFactorInput) << "Should have 'factor' as input argument";
        EXPECT_TRUE(hasPosInput) << "Should have 'pos' as input argument";
        EXPECT_FALSE(hasShapeInput) << "Output 'shape' should NOT appear as input argument";

        // Verify the function body parsed correctly (not 'return 0')
        std::vector<FunctionArgument> args = {{"factor", ArgumentType::Scalar},
                                              {"pos", ArgumentType::Vector}};
        std::vector<FunctionOutput> outputs = {{"shape", ArgumentType::Scalar},
                                               {"color", ArgumentType::Vector}};
        auto snippet =
          ExpressionToGraphConverter::convertGraphToSnippet(*model20, args, outputs, &assembly);
        EXPECT_EQ(snippet.find("return 0"), std::string::npos)
          << "Multi-output function body should NOT be 'return 0', got: " << snippet;
        EXPECT_NE(snippet.find("helper_10"), std::string::npos)
          << "Function body should reference helper_10, got: " << snippet;
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_CrossFunctionCallByResourceId_Works)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        std::string program =
          "// Function: box (ID: 2)\n"
          "float box_2(vec3 b, vec3 pos) {\n"
          "  float v0 = abs(in_pos) - vec3(0.5, 0.5, 0.5) * in_b;\n"
          "  return length(max(v0, vec3(0, 0, 0))) + min(0, max(v0.x, max(v0.y, v0.z)));\n"
          "}\n"
          "\n"
          "// Function: main (ID: 1)\n"
          "float main_1(vec3 pos) {\n"
          "  return box_2(vec3(10, 10, 10), in_pos);\n"
          "}\n";

        EXPECT_NO_THROW(
          ExpressionToGraphConverter::setProgramSnippet(program, assembly, parser))
          << "setProgramSnippet should parse cross-function calls by resource ID";

        assembly.updateInputsAndOutputs();

        // Verify main (ID 1) references box (ID 2)
        auto mainModel = assembly.findModel(1);
        ASSERT_NE(mainModel, nullptr) << "main model should exist";
        auto boxModel = assembly.findModel(2);
        ASSERT_NE(boxModel, nullptr) << "box model should exist";

        // Verify flattening works
        nodes::GraphFlattener flattener(assembly);
        EXPECT_NO_THROW(flattener.flatten())
          << "Assembly with cross-function call should flatten";
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_SimpleBoxAndMain_CanBeFlattenedWithoutCrash)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // First: set up an assembly with box, sphere, and main (3 functions)
        std::string initialProgram =
          "// Function: sphere (ID: 5)\n"
          "float sphere_5(vec3 pos, float radius) {\n"
          "  return length(in_pos) - in_radius;\n"
          "}\n"
          "\n"
          "// Function: box (ID: 4)\n"
          "float box_4(vec3 b, vec3 pos) {\n"
          "  float v0 = abs(in_pos) - vec3(0.5, 0.5, 0.5) * in_b;\n"
          "  return length(max(v0, vec3(0, 0, 0))) + min(0, max(v0.x, max(v0.y, v0.z)));\n"
          "}\n"
          "\n"
          "// Function: main (ID: 3)\n"
          "float main_3(vec3 pos) {\n"
          "  return box_4(vec3(10, 10, 10), in_pos - vec3(5, 5, 5));\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(initialProgram, assembly, parser);
        assembly.updateInputsAndOutputs();

        // Verify initial assembly can flatten
        {
            nodes::GraphFlattener flattener(assembly);
            EXPECT_NO_THROW(flattener.flatten())
              << "Initial assembly should flatten without issues";
        }

        // Now: overwrite ONLY box and main, leaving sphere untouched
        std::string partialProgram =
          "// Function: box (ID: 4)\n"
          "float box_4(vec3 b, vec3 pos) {\n"
          "  float v0 = abs(in_pos) - vec3(0.5, 0.5, 0.5) * in_b;\n"
          "  return length(max(v0, vec3(0, 0, 0))) + min(0, max(v0.x, max(v0.y, v0.z)));\n"
          "}\n"
          "\n"
          "// Function: main (ID: 3)\n"
          "float main_3(vec3 pos) {\n"
          "  return box_4(vec3(10, 10, 10), in_pos - vec3(5, 5, 5));\n"
          "}\n";

        ExpressionToGraphConverter::setProgramSnippet(partialProgram, assembly, parser);
        assembly.updateInputsAndOutputs();

        // Flatten should not throw even with partial update
        nodes::GraphFlattener flattener(assembly);
        EXPECT_NO_THROW(flattener.flatten())
          << "Assembly should flatten after partial setProgramSnippet update";
    }

    // =====================================================================================
    // Auto-detected in_-prefixed arguments: pos should always come first
    // =====================================================================================

    TEST_F(MCPSnippetToolTest, AutoDetect_InPosPrefix_PosIsFirstArgument)
    {
        // When all arguments use the in_ prefix (no bare "pos"),
        // the auto-detection should still place pos first.
        std::vector<FunctionArgument> noArgs; // empty: triggers auto-detection
        m_model->createBeginEnd();            // no default pos argument

        auto nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
          "float v = in_radius * 2;\nreturn length(in_pos) - v;",
          *m_model, *m_parser, noArgs, m_output);
        EXPECT_NE(nodeId, 0u);

        auto * beginNode = m_model->getBeginNode();
        ASSERT_NE(beginNode, nullptr);

        auto argList = beginNode->getArguments();
        ASSERT_GE(argList.size(), 2u);
        EXPECT_EQ(argList[0].first, "pos")
          << "pos must be the first argument even when only in_pos appears in snippet";
        EXPECT_EQ(argList[0].second->getTypeIndex(), nodes::ParameterTypeIndex::Float3)
          << "pos should be inferred as vec3";
        EXPECT_EQ(argList[1].first, "radius");
    }

    TEST_F(MCPSnippetToolTest, AutoDetect_InPosComponent_PosIsVec3)
    {
        // in_pos.z component access should cause pos to be detected as vec3
        std::vector<FunctionArgument> noArgs;
        m_model->createBeginEnd();

        auto nodeId = ExpressionToGraphConverter::convertSnippetToGraph(
          "return abs(in_pos.z) - in_height;",
          *m_model, *m_parser, noArgs, m_output);
        EXPECT_NE(nodeId, 0u);

        auto * beginNode = m_model->getBeginNode();
        ASSERT_NE(beginNode, nullptr);

        auto argList = beginNode->getArguments();
        ASSERT_GE(argList.size(), 2u);
        EXPECT_EQ(argList[0].first, "pos");
        EXPECT_EQ(argList[0].second->getTypeIndex(), nodes::ParameterTypeIndex::Float3);
        EXPECT_EQ(argList[1].first, "height");
    }

    // =====================================================================================
    // Atomicity: a function that fails to convert must keep its previous graph
    // =====================================================================================

    static const char * const kValidProgram =
      "// Function: sphere (ID: 10)\n"
      "float sphere_10(vec3 pos) {\n"
      "  return length(in_pos) - 5.0;\n"
      "}\n"
      "\n"
      "// Function: combo (ID: 20)\n"
      "float combo_20(vec3 pos) {\n"
      "  return sphere_10(in_pos);\n"
      "}\n";

    static size_t countFunctionCalls(nodes::Model & model)
    {
        size_t count = 0;
        for (auto & [nodeId, node] : model)
        {
            if (dynamic_cast<nodes::FunctionCall *>(node.get()) != nullptr)
            {
                ++count;
            }
        }
        return count;
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_OneFunctionWithBadBody_KeepsPreviousGraph)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;
        ExpressionToGraphConverter::setProgramSnippet(kValidProgram, assembly, parser);

        auto combo = assembly.findModel(20);
        ASSERT_NE(combo, nullptr);
        auto const callsBefore = countFunctionCalls(*combo);
        ASSERT_GT(callsBefore, 0u) << "combo should call sphere_10 before the failing update";

        // combo's body is unparseable, sphere stays valid
        std::string const brokenProgram =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return length(in_pos) - 7.0;\n"
          "}\n"
          "\n"
          "// Function: combo (ID: 20)\n"
          "float combo_20(vec3 pos) {\n"
          "  return sphere_10(pos.y +;\n"
          "}\n";

        auto const sphere = assembly.findModel(10);
        ASSERT_NE(sphere, nullptr);

        auto const report = ProgramSnippetApplier::apply(brokenProgram, assembly, parser);

        EXPECT_TRUE(report.parsed.empty()) << "Nothing may be committed on partial failure";
        ASSERT_EQ(report.failed.size(), 1u);
        EXPECT_EQ(report.failed[0].resourceId, 20u);
        EXPECT_EQ(report.failed[0].displayName, "combo");
        EXPECT_FALSE(report.failed[0].message.empty());

        // The failing function must not be left as a hollow begin/end shell.
        auto const callsAfter = countFunctionCalls(*combo);
        EXPECT_EQ(callsAfter, callsBefore)
          << "combo must keep its previous graph when conversion fails";

        // The function that did parse is rolled back as well (all or nothing).
        EXPECT_EQ(sphere->getDisplayName(), "sphere");
        EXPECT_NE(sphere->getEndNode(), nullptr);
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_UnqualifiedCrossFunctionCall_ReportsQualifiedForm)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // sphere is defined in the same listing, but the call is not qualified with its ID
        std::string const program =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos) {\n"
          "  return length(in_pos) - 5.0;\n"
          "}\n"
          "\n"
          "// Function: combo (ID: 20)\n"
          "float combo_20(vec3 pos) {\n"
          "  return sphere(in_pos);\n"
          "}\n";

        auto const report = ProgramSnippetApplier::apply(program, assembly, parser);

        ASSERT_EQ(report.failed.size(), 1u);
        EXPECT_EQ(report.failed[0].resourceId, 20u);
        EXPECT_NE(report.failed[0].message.find("sphere_10"), std::string::npos)
          << "Error must name the qualified call form, got: " << report.failed[0].message;
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_UnsupportedNodeMarker_ReportsSkippedFunction)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;
        ExpressionToGraphConverter::setProgramSnippet(kValidProgram, assembly, parser);

        std::string const programWithMarker =
          "// Function: combo (ID: 20)\n"
          "float combo_20(vec3 pos) {\n"
          "  /* unsupported: Bevel */\n"
          "  return sphere_10(in_pos);\n"
          "}\n";

        auto const report = ProgramSnippetApplier::apply(programWithMarker, assembly, parser);

        ASSERT_EQ(report.skipped.size(), 1u);
        EXPECT_EQ(report.skipped[0].resourceId, 20u);
        EXPECT_FALSE(report.skipped[0].message.empty());
        EXPECT_GT(countFunctionCalls(*assembly.findModel(20)), 0u)
          << "Skipped function must keep its previous graph";
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_AllFunctionsValid_ReportsNoFailures)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        auto const report = ProgramSnippetApplier::apply(kValidProgram, assembly, parser);

        EXPECT_TRUE(report.isComplete());
        EXPECT_TRUE(report.failed.empty());
        EXPECT_TRUE(report.skipped.empty());
        EXPECT_EQ(report.parsed.size(), 2u);
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_NothingApplicable_Throws)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        std::string const program =
          "// Function: combo (ID: 20)\n"
          "float combo_20(vec3 pos) {\n"
          "  return sphere_10(pos.y +;\n"
          "}\n";

        EXPECT_THROW(ProgramSnippetApplier::applyOrThrow(program, assembly, parser),
                     std::runtime_error);
        // The listing only described one never-applied function, so the assembly must
        // look exactly like it did before the call.
        EXPECT_EQ(assembly.findModel(20), nullptr) << "Failed function must not be created";
    }

    TEST_F(MCPSnippetToolTest, ProgramSnippetApplier_ShrinkingCalleeOutputs_PrunesCallerPortAndFlattens)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // First apply: main (ID 3) exposes (float shape, vec3 color) and is called by root (ID 100)
        std::string const initialProgram =
          "// Function: main (ID: 3)\n"
          "(float shape, vec3 color) main_3(vec3 pos) {\n"
          "  shape = length(in_pos) - 5.0;\n"
          "  color = vec3(1.0, 0.0, 0.0);\n"
          "}\n";
        auto const report1 = ProgramSnippetApplier::apply(initialProgram, assembly, parser);
        ASSERT_TRUE(report1.isComplete());

        // Wire the assembly root model (ID 1) to call main_3 and consume both shape and color
        auto rootModel = assembly.assemblyModel();
        ASSERT_NE(rootModel, nullptr);
        rootModel->createBeginEndWithDefaultInAndOuts();
        auto * resourceNode = rootModel->create<nodes::Resource>();
        ASSERT_NE(resourceNode, nullptr);
        resourceNode->parameter().at(nodes::FieldNames::ResourceId).setValue(ResourceId{3u});
        auto * callNode = rootModel->create<nodes::FunctionCall>();
        ASSERT_NE(callNode, nullptr);
        auto mainModel = assembly.findModel(3);
        ASSERT_NE(mainModel, nullptr);
        ASSERT_TRUE(rootModel->addLink(resourceNode->getOutputs().at(nodes::FieldNames::Value).getId(),
                                       callNode->parameter().at(nodes::FieldNames::FunctionId).getId()));
        callNode->resolveFunctionId();
        callNode->updateInputsAndOutputs(*mainModel);
        rootModel->registerInputs(*callNode);
        rootModel->registerOutputs(*callNode);
        auto * endNode = rootModel->getEndNode();
        ASSERT_NE(endNode, nullptr);
        ASSERT_TRUE(rootModel->addLink(callNode->getOutputs().at("shape").getId(),
                                       endNode->parameter().at(nodes::FieldNames::Shape).getId()));
        ASSERT_TRUE(rootModel->addLink(callNode->getOutputs().at("color").getId(),
                                       endNode->parameter().at(nodes::FieldNames::Color).getId()));
        rootModel->updateGraphAndOrderIfNeeded();

        // Second apply: main_3 drops the color output
        std::string const shrunkProgram =
          "// Function: main (ID: 3)\n"
          "(float shape) main_3(vec3 pos) {\n"
          "  shape = length(in_pos) - 5.0;\n"
          "}\n";
        auto const report2 = ProgramSnippetApplier::apply(shrunkProgram, assembly, parser);
        ASSERT_TRUE(report2.isComplete());

        // The stale 'color' output must be pruned from the root FunctionCall node
        EXPECT_EQ(callNode->getOutputs().find("color"), callNode->getOutputs().end());
        EXPECT_FALSE(endNode->parameter().at(nodes::FieldNames::Color).getSource().has_value());

        // Flattening must succeed without throwing "Output color not found in end node"
        nodes::GraphFlattener flattener(assembly);
        EXPECT_NO_THROW({
            auto flattened = flattener.flatten();
            EXPECT_NE(flattened.assemblyModel(), nullptr);
        });
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_InPrefixedLocals_DoNotBecomeParameters)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        // A body that (mis)uses the in_ prefix for values it assigned itself. Those names are
        // locals, not arguments: auto declaring them would change the root signature and leave
        // the assembly's call node with inputs that can never be sourced.
        std::string const program =
          "// Function: sphere (ID: 10)\n"
          "float sphere_10(vec3 pos, float r) {\n"
          "  return length(in_pos) - in_r;\n"
          "}\n"
          "\n"
          "// Function: main (ID: 3)\n"
          "(float shape) main_3(vec3 pos) {\n"
          "  float sph = sphere_10(in_pos, 5.0);\n"
          "  float gy = sin(in_pos.x) - 0.5;\n"
          "  shape = max(in_sph, in_gy);\n"
          "}\n";

        auto const report = ProgramSnippetApplier::apply(program, assembly, parser);
        ASSERT_TRUE(report.isComplete()) << report.failed.front().message;

        auto main = assembly.findModel(3);
        ASSERT_NE(main, nullptr);
        auto const & inputs = main->getInputs();
        EXPECT_EQ(inputs.count("sph"), 0u) << "assigned local must not become a parameter";
        EXPECT_EQ(inputs.count("gy"), 0u) << "assigned local must not become a parameter";
        EXPECT_NE(inputs.count("pos"), 0u);

        nodes::GraphFlattener flattener(assembly);
        EXPECT_NO_THROW({ flattener.flatten(); });
    }

    TEST_F(MCPSnippetToolTest, ProgramSnippetApplier_CalleeDropsInput_PrunesCallerPortAndFlattens)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        std::string const withRadius =
          "// Function: main (ID: 3)\n"
          "(float shape) main_3(vec3 pos, float radius) {\n"
          "  shape = length(in_pos) - in_radius;\n"
          "}\n";
        ASSERT_TRUE(ProgramSnippetApplier::apply(withRadius, assembly, parser).isComplete());

        // Root model calls main_3 and supplies only 'pos'; 'radius' stays unconnected.
        auto rootModel = assembly.assemblyModel();
        ASSERT_NE(rootModel, nullptr);
        rootModel->createBeginEndWithDefaultInAndOuts();
        auto * resourceNode = rootModel->create<nodes::Resource>();
        ASSERT_NE(resourceNode, nullptr);
        resourceNode->parameter().at(nodes::FieldNames::ResourceId).setValue(ResourceId{3u});
        auto * callNode = rootModel->create<nodes::FunctionCall>();
        ASSERT_NE(callNode, nullptr);
        auto mainModel = assembly.findModel(3);
        ASSERT_NE(mainModel, nullptr);
        ASSERT_TRUE(rootModel->addLink(
          resourceNode->getOutputs().at(nodes::FieldNames::Value).getId(),
          callNode->parameter().at(nodes::FieldNames::FunctionId).getId()));
        callNode->resolveFunctionId();
        callNode->updateInputsAndOutputs(*mainModel);
        rootModel->registerInputs(*callNode);
        rootModel->registerOutputs(*callNode);
        auto * endNode = rootModel->getEndNode();
        ASSERT_NE(endNode, nullptr);
        ASSERT_TRUE(rootModel->addLink(callNode->getOutputs().at("shape").getId(),
                                       endNode->parameter().at(nodes::FieldNames::Shape).getId()));
        rootModel->updateGraphAndOrderIfNeeded();

        // Re-applying without 'radius' must drop the now obsolete, unconnected call input,
        // otherwise the document stays unflattenable no matter how often it is rewritten.
        std::string const withoutRadius =
          "// Function: main (ID: 3)\n"
          "(float shape) main_3(vec3 pos) {\n"
          "  shape = length(in_pos) - 5.0;\n"
          "}\n";
        ASSERT_TRUE(ProgramSnippetApplier::apply(withoutRadius, assembly, parser).isComplete());

        EXPECT_EQ(callNode->parameter().count("radius"), 0u);

        nodes::GraphFlattener flattener(assembly);
        EXPECT_NO_THROW({ flattener.flatten(); });
    }

    TEST_F(MCPSnippetToolTest, SetProgramSnippet_NamedMultiOutputPorts_ParsesAndRoundTrips)
    {
        nodes::Assembly assembly;
        ExpressionParser parser;

        std::string const program =
          "// Function: dual (ID: 10)\n"
          "(float shape, float cut) dual_10(vec3 pos) {\n"
          "  shape = length(in_pos) - 10.0;\n"
          "  cut = length(in_pos) - 4.0;\n"
          "}\n"
          "\n"
          "// Function: combo (ID: 20)\n"
          "float combo_20(vec3 pos) {\n"
          "  return max(dual_10(in_pos).shape, -dual_10(in_pos).cut);\n"
          "}\n";

        auto const report = ProgramSnippetApplier::apply(program, assembly, parser);
        ASSERT_TRUE(report.isComplete());

        auto combo = assembly.findModel(20);
        ASSERT_NE(combo, nullptr);
        auto const roundTrip = ExpressionToGraphConverter::convertProgramToSnippet(assembly);
        EXPECT_NE(roundTrip.find("dual_10(in_pos).shape"), std::string::npos);
        EXPECT_NE(roundTrip.find("dual_10(in_pos).cut"), std::string::npos);
    }


} // namespace gladius::tests
