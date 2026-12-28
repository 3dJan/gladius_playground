#include "ExpressionToGraphConverter.h"
#include "ExpressionParser.h"
#include "ProgramSnippetApplier.h"
#include "FunctionArgument.h"
#include "nodes/DerivedNodes.h"
#include "nodes/GraphOptimizer.h"
#include "nodes/Model.h"
#include "nodes/NodeBase.h"
#include "nodes/Assembly.h"
#include "nodes/nodesfwd.h"
#include "nodes/types.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <regex>
#include <set>
#include <stack>
#include <stdexcept>
#include <typeindex>

#include <fast_float/fast_float.h>

namespace gladius
{
    /// Try to parse the entire string as a double without throwing exceptions.
    /// Returns true and sets `value` if the full string is a valid number.
    static bool tryParseDouble(std::string const & str, double & value)
    {
        if (str.empty())
        {
            return false;
        }
        auto const * first = str.data();
        auto const * last = first + str.size();
        auto [ptr, ec] = fast_float::from_chars(first, last, value);
        return ec == std::errc{} && ptr == last;
    }

    /// Format a float value as a string without scientific notation.
    /// Recognizes well-known constants (pi, e) and uses their names instead.
    static std::string formatFloat(float value)
    {
        // Recognize well-known mathematical constants using a small epsilon to
        // tolerate the 1-ULP difference that can arise from float storage round-trips.
        constexpr float PI_F = 3.141592653589793238462643383279502884F;
        constexpr float E_F = 2.718281828459045235360287471352662498F;
        constexpr float CONSTANT_EPSILON = 1e-6f;
        if (std::abs(value - PI_F) < CONSTANT_EPSILON)
        {
            return "pi";
        }
        if (std::abs(value - E_F) < CONSTANT_EPSILON)
        {
            return "e";
        }

        // Use std::to_chars for locale-independent, allocation-free formatting.
        // 9 significant digits are enough to round-trip a 32-bit float.
        std::array<char, 64> buf{};
        auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), value);
        if (ec != std::errc{})
        {
            return "0";
        }
        std::string result(buf.data(), ptr);

        // std::to_chars may produce scientific notation; convert to fixed if so.
        if (result.find('e') != std::string::npos || result.find('E') != std::string::npos)
        {
            std::array<char, 64> fixBuf{};
            auto [fPtr, fEc] =
              std::to_chars(fixBuf.data(), fixBuf.data() + fixBuf.size(), value, std::chars_format::fixed);
            if (fEc == std::errc{})
            {
                result.assign(fixBuf.data(), fPtr);
                // Remove trailing zeros; the decimal point itself is retained (e.g. "3.").
                if (result.find('.') != std::string::npos)
                {
                    auto lastNonZero = result.find_last_not_of('0');
                    if (lastNonZero != std::string::npos)
                    {
                        result.erase(lastNonZero + 1);
                    }
                }
            }
        }
        return result;
    }
    /// Extract the ResourceId from a node parameter that is linked to a resource-holding node.
    /// Returns 0 if the parameter isn't found, has no source, or the source doesn't carry a
    /// ResourceId.
    static nodes::ResourceId extractLinkedResourceId(
      nodes::NodeBase const & node,
      std::string const & fieldName,
      nodes::Model const & model)
    {
        auto const & params = node.constParameter();
        auto it = params.find(fieldName);
        if (it == params.end())
        {
            return 0;
        }
        auto const & src = it->second.getConstSource();
        if (!src.has_value())
        {
            return 0;
        }
        auto srcNode = model.getNode(src->nodeId);
        if (!srcNode.has_value())
        {
            return 0;
        }
        auto resParam = (*srcNode)->parameter().find(nodes::FieldNames::ResourceId);
        if (resParam == (*srcNode)->parameter().end())
        {
            return 0;
        }
        auto val = resParam->second.getValue();
        if (auto const * rid = std::get_if<nodes::ResourceId>(&val))
        {
            return *rid;
        }
        return 0;
    }

    // Static member definitions
    std::map<nodes::NodeId, std::string> ExpressionToGraphConverter::s_componentMap;
    std::map<std::string, nodes::NodeId> ExpressionToGraphConverter::s_vectorDecomposeNodes;
    std::map<std::string, ArgumentType> ExpressionToGraphConverter::s_beginNodeArguments;
    thread_local std::map<std::string, std::string> ExpressionToGraphConverter::s_argSnippetToPortName;

    // Track the current variable context for Begin node port resolution
    thread_local std::vector<std::string> ExpressionToGraphConverter::s_variableContextStack;

    // Assembly context for resolving cross-function calls during snippet→graph conversion
    thread_local nodes::Assembly * ExpressionToGraphConverter::s_assemblyContext = nullptr;

    /// Build the error message for a call that could not be resolved to a function.
    /// Returns an empty string when the name does not look like a function call at all.
    static std::string describeUnresolvedCall(std::string const & functionName,
                                              nodes::Assembly & assembly)
    {
        std::string matches;
        for (auto const & [resourceId, model] : assembly.getFunctions())
        {
            if (model && model->getDisplayName().value_or("") == functionName)
            {
                if (!matches.empty())
                {
                    matches += ", ";
                }
                matches += "'" + functionName + "_" + std::to_string(resourceId) + "' (ID "
                           + std::to_string(resourceId) + ")";
            }
        }
        if (matches.empty())
        {
            return "";
        }
        // Several functions can share a display name (e.g. an older copy), so list every
        // qualified candidate instead of only the first one found.
        return "Call to '" + functionName + "' must be qualified: use " + matches + ".";
    }

    nodes::NodeId ExpressionToGraphConverter::createTwoInputNode(
      std::string const & nodeTypeName,
      std::vector<std::string> const & args,
      nodes::Model & model,
      std::map<std::string, nodes::NodeId> const & variableNodes,
      std::string const & inputA,
      std::string const & inputB)
    {
        if (args.size() != 2)
        {
            return 0;
        }
        nodes::NodeId nodeId = createMathOperationNode(nodeTypeName, model);
        if (nodeId == 0)
        {
            return 0;
        }
        nodes::NodeId aId = parseAndBuildGraph(args[0], model, variableNodes);
        std::string aPort = (aId != 0) ? getOutputPortName(model, aId) : "";
        nodes::NodeId bId = parseAndBuildGraph(args[1], model, variableNodes);
        if (aId == 0 || bId == 0)
        {
            return 0;
        }
        std::string bPort = getOutputPortName(model, bId);
        connectNodes(model, aId, aPort, nodeId, inputA);
        connectNodes(model, bId, bPort, nodeId, inputB);
        return nodeId;
    }

    nodes::NodeId ExpressionToGraphConverter::convertSnippetToGraph(
      std::string const & snippet,
      nodes::Model & model,
      ExpressionParser & parser,
      std::vector<FunctionArgument> const & arguments,
      FunctionOutput const & output,
      nodes::Assembly * assembly)
    {
        return convertSnippetToGraph(
          snippet, model, parser, arguments, std::vector<FunctionOutput>{output}, assembly);
    }

    nodes::NodeId ExpressionToGraphConverter::convertSnippetToGraph(
      std::string const & snippet,
      nodes::Model & model,
      ExpressionParser & parser,
      std::vector<FunctionArgument> const & arguments,
      std::vector<FunctionOutput> const & outputs,
      nodes::Assembly * assembly,
      std::size_t const programStartLine)
    {
        // @note if-else preprocessing only handles single-line bodies of the form:
        //   if (A op B) { var = C; } else { var = D; }
        // where op is one of <, <=, >, >=, ==, !=.  Multi-line blocks and complex
        // conditions (e.g. logical &&/||) are not matched and will cause the
        // containing statement to fall through to the assignment parser unchanged.
        //
        // Similarly, statement splitting is done on ';' without string/comment
        // awareness; snippets must not contain semicolons inside string literals.
        if (snippet.empty())
        {
            throw std::runtime_error("Function body is empty");
        }

        // Clear any previous static state (matching convertExpressionToGraph)
        s_componentMap.clear();
        s_vectorDecomposeNodes.clear();
        s_beginNodeArguments.clear();
        s_argSnippetToPortName.clear();
        s_variableContextStack.clear();
        s_assemblyContext = assembly;

        // RAII guard: reset thread-local assembly context on scope exit (normal or exception)
        struct AssemblyContextGuard
        {
            ~AssemblyContextGuard()
            {
                s_assemblyContext = nullptr;
            }
        } assemblyGuard;

        // Preprocess if blocks into select function calls
        std::regex if_regex(R"(if\s*\(\s*(.+?)\s*(<|>|<=|>=|==|!=)\s*(.+?)\s*\)\s*\{\s*(?:(?:float|vec2|vec3|vec4|int|bool)\s+)?([a-zA-Z_][a-zA-Z0-9_]*)\s*=\s*(.+?)\s*;\s*\}\s*else\s*\{\s*(?:(?:float|vec2|vec3|vec4|int|bool)\s+)?\4\s*=\s*(.+?)\s*;\s*\})");
        
        std::vector<std::size_t> offsets;
        std::string processedSnippet = stripComments(snippet, &offsets);
        std::smatch match;
        while (std::regex_search(processedSnippet, match, if_regex))
        {
            std::string A = match[1];
            std::string op = match[2];
            std::string B = match[3];
            std::string var = match[4];
            std::string C = match[5];
            std::string D = match[6];
            
            std::string replacement;
            if (op == "<" || op == "<=")
            {
                replacement = var + " = select(" + A + ", " + B + ", " + C + ", " + D + ");";
            }
            else if (op == ">" || op == ">=")
            {
                replacement = var + " = select(" + B + ", " + A + ", " + C + ", " + D + ");";
            }
            else if (op == "==")
            {
                replacement = var + " = select(abs(" + A + " - " + B + "), 1e-6, " + C + ", " + D + ");";
            }
            else if (op == "!=")
            {
                replacement = var + " = select(abs(" + A + " - " + B + "), 1e-6, " + D + ", " + C + ");";
            }
            
            auto const start = static_cast<std::size_t>(match.position());
            auto const length = static_cast<std::size_t>(match.length());
            auto const originalStart = offsets.at(start);
            auto const originalEnd = offsets.at(start + length - 1);
            offsets.erase(offsets.begin() + start, offsets.begin() + start + length);
            offsets.insert(offsets.begin() + start, replacement.size(), originalStart);
            if (!replacement.empty())
            {
                offsets[start + replacement.size() - 1] = originalEnd;
            }
            processedSnippet.replace(start, length, replacement);
        }

        // Names that the body declares or assigns to are locals, never implicit arguments.
        // Without this check a snippet that (mis)uses "in_gy" for a local value would gain a
        // "gy" parameter, which changes the root signature and leaves the assembly's call node
        // with an input that can never be sourced - a document that then fails to flatten on
        // every later edit.
        std::set<std::string> localNames;
        {
            static std::regex const declaredRegex(
              R"(\b(?:float|vec2|vec3|vec4|int|bool)\s+([a-zA-Z_][a-zA-Z0-9_]*)\b)");
            static std::regex const assignedRegex(R"(\b([a-zA-Z_][a-zA-Z0-9_]*)\s*=(?!=))");
            for (auto const * pattern : {&declaredRegex, &assignedRegex})
            {
                for (auto it = std::sregex_iterator(processedSnippet.begin(),
                                                    processedSnippet.end(),
                                                    *pattern);
                     it != std::sregex_iterator();
                     ++it)
                {
                    std::string const name = (*it)[1].str();
                    localNames.insert(name);
                    // An assignment to the in_ prefixed form names the same local.
                    if (name.rfind("in_", 0) == 0)
                    {
                        localNames.insert(name.substr(3));
                    }
                }
            }
        }

        // Only inject implicit "pos" if the snippet references it and it wasn't already declared.
        // Match both bare "pos" and the in_-prefixed form "in_pos" (note: \bpos\b alone
        // doesn't match "in_pos" because '_' is a word character).
        std::vector<FunctionArgument> effectiveArguments = arguments;
        bool const hasPosArg = std::any_of(arguments.begin(), arguments.end(),
          [](auto const & arg) { return arg.name == "pos"; });
        if (!hasPosArg && localNames.count("pos") == 0)
        {
            static std::regex const posWordRegex(R"(\b(?:in_)?pos\b)");
            if (std::regex_search(processedSnippet, posWordRegex))
            {
                effectiveArguments.insert(
                  effectiveArguments.begin(), FunctionArgument{"pos", ArgumentType::Vector});
            }
        }

        // Auto-detect undeclared in_-prefixed arguments from the snippet.
        // Any "in_<name>" identifier that doesn't match an already-declared
        // argument is added automatically. Type is inferred as vec3 if
        // component access (.x/.y/.z) is found, otherwise float.
        {
            std::set<std::string> declaredArgs;
            for (auto const & arg : effectiveArguments)
            {
                declaredArgs.insert(arg.name);
                declaredArgs.insert("in_" + arg.name);
            }

            std::regex const inArgRegex(R"(\bin_([a-zA-Z_][a-zA-Z0-9_]*)\b)");
            auto begin = std::sregex_iterator(processedSnippet.begin(),
                                              processedSnippet.end(),
                                              inArgRegex);
            auto end_iter = std::sregex_iterator();

            std::set<std::string> discovered;
            for (auto it = begin; it != end_iter; ++it)
            {
                std::string argName = (*it)[1].str();
                std::string fullName = "in_" + argName;
                if (declaredArgs.count(argName) == 0 && declaredArgs.count(fullName) == 0
                    && discovered.count(argName) == 0 && localNames.count(argName) == 0)
                {
                    discovered.insert(argName);
                    // Infer type: vec3 if component access is used, float otherwise
                    std::regex componentRegex(
                      R"(\bin_)" + argName + R"(\.([xyzXYZ])\b)");
                    ArgumentType type = std::regex_search(processedSnippet, componentRegex)
                                          ? ArgumentType::Vector
                                          : ArgumentType::Scalar;
                    effectiveArguments.emplace_back(argName, type);
                }
            }
        }

        std::map<std::string, nodes::NodeId> variableNodes =
          createArgumentNodes(effectiveArguments, model);
        if (variableNodes.empty() && !effectiveArguments.empty())
        {
            throw std::runtime_error("Failed to create argument nodes for function inputs");
        }

        // Split snippet by semicolons
        std::vector<std::pair<std::size_t, std::size_t>> statements;
        size_t start = 0;
        size_t end = processedSnippet.find(';');
        while (end != std::string::npos)
        {
            statements.emplace_back(start, end);
            start = end + 1;
            end = processedSnippet.find(';', start);
        }
        if (start < processedSnippet.length())
        {
            std::string lastStmt = processedSnippet.substr(start);
            if (!removeWhitespace(lastStmt).empty())
            {
                statements.emplace_back(start, processedSnippet.size());
            }
        }

        // `[\s\S]` instead of `.`: statements are split on ';' only, so a perfectly legal
        // assignment or return may span several lines (`float d = min(\n  a,\n  b)`).
        std::regex assign_regex(R"(^\s*(?:(?:float|vec2|vec3|vec4|int|bool)\s+)?([a-zA-Z_][a-zA-Z0-9_]*)\s*=\s*([\s\S]+?)\s*$)");
        std::regex return_regex(R"(^\s*return\s+([\s\S]+?)\s*$)");

        // Build output name lookup for multi-output detection
        std::map<std::string, FunctionOutput const *> outputNameMap;
        for (auto const & out : outputs)
        {
            outputNameMap[out.name] = &out;
        }

        nodes::NodeId lastResult = 0;
        nodes::SnippetProvenance provenance;
        provenance.isProgramBody = programStartLine != 0;
        std::vector<std::size_t> lineStarts{0};
        for (std::size_t pos = snippet.find('\n'); pos != std::string::npos;
             pos = snippet.find('\n', pos + 1))
        {
            lineStarts.push_back(pos + 1);
        }
        auto const sourceLine = [&](std::size_t const offset)
        {
            return static_cast<std::size_t>(
                     std::ranges::upper_bound(lineStarts, offset) - lineStarts.begin()) +
                   (programStartLine == 0 ? 0 : programStartLine - 1);
        };
        auto storeProvenance = [&]
        {
            GeneratedSnippetMap generated;
            auto canonicalOutputs = outputs;
            std::ranges::sort(canonicalOutputs, {}, &FunctionOutput::name);
            provenance.canonicalSnippet =
              convertGraphToSnippet(model, {}, canonicalOutputs, assembly, &generated);
            std::erase_if(provenance.spans,
                          [&](auto const & item) { return !generated.contains(item.first); });
            for (auto & [nodeId, span] : provenance.spans)
            {
                span.generatedLine = generated.at(nodeId).line;
            }
            model.setSnippetProvenance(std::move(provenance));
        };

        for (auto const & [statementStart, statementEnd] : statements)
        {
            constexpr auto whitespace = " \t\r\n";
            auto const stmt = std::string_view(processedSnippet).substr(
              statementStart, statementEnd - statementStart);
            auto const first = stmt.find_first_not_of(whitespace);
            if (first == std::string_view::npos)
            {
                continue;
            }
            auto const last = stmt.find_last_not_of(whitespace);
            std::string cleanStmt(stmt.substr(first, last - first + 1));
            auto const originalStart = offsets.at(statementStart + first);
            auto const originalEnd = offsets.at(statementEnd < processedSnippet.size()
                                                  ? statementEnd
                                                  : statementStart + last);
            auto const firstCreatedId = model.getNextNodeId();
            auto const recordStatement = [&](std::string const & symbol)
            {
                if (firstCreatedId == model.getNextNodeId())
                {
                    return;
                }
                nodes::AuthoredSnippetSpan const span{
                  sourceLine(originalStart),
                  sourceLine(originalEnd),
                  0,
                  symbol,
                  snippet.substr(originalStart,
                                 std::min<std::size_t>(originalEnd - originalStart + 1, 512)),
                  originalStart};
                for (auto id = firstCreatedId; id < model.getNextNodeId(); ++id)
                {
                    if (model.getNode(id))
                    {
                        provenance.spans.emplace(id, span);
                    }
                }
            };
            // Fold interior newlines: statements split on ';' may legally span lines, but the
            // expression sub-parsers are line-oriented, so parse a single-line copy.
            std::replace(cleanStmt.begin(), cleanStmt.end(), '\r', ' ');
            std::replace(cleanStmt.begin(), cleanStmt.end(), '\n', ' ');

            std::smatch stmtMatch;
            if (std::regex_match(cleanStmt, stmtMatch, assign_regex))
            {
                std::string varName = stmtMatch[1];
                std::string expr = stmtMatch[2];

                nodes::NodeId exprNodeId = parseAndBuildGraph(expr, model, variableNodes);
                if (exprNodeId == 0)
                {
                                        throw std::runtime_error(
                                            "Failed to parse expression '" + expr +
                                            "' in statement '" + cleanStmt + "'");
                }

                // Check if this assignment targets an output
                auto outputIt = outputNameMap.find(varName);
                if (outputIt != outputNameMap.end())
                {
                    auto const & matchedOutput = *outputIt->second;
                    auto const cleanExpr = removeWhitespace(expr);
                    if (!validateOutputType(model, exprNodeId, matchedOutput.type))
                    {
                                                throw std::runtime_error(
                                                    "Output type mismatch for '" + varName +
                                                    "' in statement '" + cleanStmt +
                                                    "'. Check the called function's signature and return type with "
                                                    "get_function_snippet (e.g. a multi-output function cannot be "
                                                    "assigned directly to scalar 'shape').");
                    }

                    // validateOutputType() resolves the result port via getOutputPortName(),
                    // which consumes the Begin-node variable context. Restore it before
                    // connectToEndNode() so direct output assignments like
                    // `center = in_pos;` connect the real Begin output (`pos`) instead of
                    // falling back to the generic `value` port.
                    auto exprNode = model.getNode(exprNodeId).value_or(nullptr);
                    auto const variableIt = variableNodes.find(cleanExpr);
                    if (dynamic_cast<nodes::Begin *>(exprNode) != nullptr &&
                        variableIt != variableNodes.end() && variableIt->second == exprNodeId)
                    {
                        s_variableContextStack.push_back(cleanExpr);
                    }

                    if (!connectToEndNode(model, exprNodeId, matchedOutput))
                    {
                                                throw std::runtime_error(
                                                    "Failed to connect output '" + varName +
                                                    "' to end node in statement '" + cleanStmt + "'");
                    }
                }

                else
                {
                    variableNodes[varName] = exprNodeId;
                    std::string outPortName = getOutputPortName(model, exprNodeId);

                    if (dynamic_cast<nodes::Begin *>(model.getNode(exprNodeId).value_or(nullptr)))
                    {
                        s_argSnippetToPortName[varName] = outPortName;
                    }
                }

                lastResult = exprNodeId;
                recordStatement(varName);
            }
            else if (std::regex_match(cleanStmt, stmtMatch, return_regex))
            {
                // 'return' is only valid for single-output snippets
                if (outputs.empty())
                {
                    return 0;
                }
                auto const & singleOutput = outputs.front();
                std::string expr = stmtMatch[1];

                nodes::NodeId exprNodeId = parseAndBuildGraph(expr, model, variableNodes);
                if (exprNodeId == 0)
                {
                    throw std::runtime_error(
                      "Failed to parse return expression '" + expr + "'");
                }

                // Validate output type and connect to End node
                if (!validateOutputType(model, exprNodeId, singleOutput.type))
                {
                    throw std::runtime_error(
                      "Output type mismatch in return statement '" + cleanStmt + "'");
                }

                // For Begin nodes: validateOutputType consumed the variable context,
                // push it back so connectToEndNode can resolve the correct port name
                if (dynamic_cast<nodes::Begin *>(model.getNode(exprNodeId).value_or(nullptr)))
                {
                    auto varIt = std::find_if(variableNodes.begin(), variableNodes.end(),
                      [exprNodeId](auto const & kv) { return kv.second == exprNodeId; });
                    if (varIt != variableNodes.end())
                    {
                        s_variableContextStack.push_back(varIt->first);
                    }
                }

                if (!connectToEndNode(model, exprNodeId, singleOutput))
                {
                    throw std::runtime_error(
                      "Failed to connect return value to end node in '" + cleanStmt + "'");
                }

                recordStatement(singleOutput.name);
                (void) nodes::GraphOptimizer::optimize(model);
                storeProvenance();
                if (!model.getNode(exprNodeId).has_value())
                {
                    if (auto * endNode = model.getEndNode(); endNode != nullptr)
                    {
                        auto const & endParams = endNode->constParameter();
                        if (auto const it = endParams.find(singleOutput.name);
                            it != endParams.end() && it->second.getConstSource().has_value())
                        {
                            return it->second.getConstSource()->nodeId;
                        }
                    }
                }
                return exprNodeId;
            }
            else
            {
                // Try to parse as a single expression if it's the only statement
                if (statements.size() == 1 && !outputs.empty())
                {
                    auto result = convertExpressionToGraph(
                      cleanStmt, model, parser, arguments, outputs.front());
                    if (result == 0)
                    {
                        auto parserError = parser.getLastError();
                        throw std::runtime_error(
                          "Failed to parse single expression '" + cleanStmt + "'" +
                          (parserError.empty() ? "" : ": " + parserError));
                    }
                    recordStatement(outputs.front().name);
                    storeProvenance();
                    return result;
                }
                std::string hint;
                if (cleanStmt.find("if") != std::string::npos
                    || cleanStmt.find("for") != std::string::npos
                    || cleanStmt.find("while") != std::string::npos
                    || cleanStmt.find('{') != std::string::npos)
                {
                    hint =
                      ". The snippet language has no statements or control flow: write pure SDF "
                      "expressions, put repeated work in helper functions, and use min/max/clamp "
                      "instead of if, mod()/finiteRepetition() instead of loops";
                }
                throw std::runtime_error(
                  "Unrecognized statement (not an assignment, return, or single expression): '" +
                  cleanStmt + "'" + hint);
            }
        }

        if (lastResult != 0)
        {
            (void) nodes::GraphOptimizer::optimize(model);
            storeProvenance();
            if (!model.getNode(lastResult).has_value())
            {
                if (auto * endNode = model.getEndNode(); endNode != nullptr)
                {
                    for (auto const & [paramName, param] : endNode->constParameter())
                    {
                        (void) paramName;
                        if (param.getConstSource().has_value())
                        {
                            return param.getConstSource()->nodeId;
                        }
                    }
                }
            }
        }
        return lastResult;
    }

    nodes::NodeId ExpressionToGraphConverter::convertExpressionToGraph(
      std::string const & expression,
      nodes::Model & model,
      ExpressionParser & parser,
      std::vector<FunctionArgument> const & arguments,
      FunctionOutput const & output)
    {
        // Clear any previous component mappings
        s_componentMap.clear();
        s_vectorDecomposeNodes.clear();
        s_beginNodeArguments.clear();
        s_argSnippetToPortName.clear();
        s_variableContextStack.clear();

        // Check for function call with component access BEFORE parser validation
        // because muParser doesn't understand this syntax
        if (isFunctionCallWithComponentAccess(expression) ||
            containsFunctionCallWithComponentAccess(expression))
        {
            // We need to create variableNodes first to use the existing parsing function
            std::map<std::string, nodes::NodeId> variableNodes;
            if (!arguments.empty())
            {
                variableNodes = createArgumentNodes(arguments, model);
            }
            else
            {
                // Get variables from the expression
                std::vector<std::string> variables = parser.getVariables();
                variableNodes = createVariableNodes(variables, model, arguments);
            }

            if (variableNodes.empty())
            {
                return 0;
            }

            // For nested cases, we need different handling
            nodes::NodeId result = 0;
            if (isFunctionCallWithComponentAccess(expression))
            {
                result = parseFunctionCallWithComponentAccess(expression, model, variableNodes);
            }
            else if (containsFunctionCallWithComponentAccess(expression))
            {
                // For nested expressions, we need to parse them step by step
                result =
                  parseNestedFunctionCallWithComponentAccess(expression, model, variableNodes);
            }

            if (result != 0)
            {
                // Validate output type and connect to End node
                if (!validateOutputType(model, result, output.type))
                {
                    return 0; // Type validation failed
                }

                if (!connectToEndNode(model, result, output))
                {
                    return 0; // Failed to connect to End node
                }

                return result;
            }
            else
            {
                return 0;
            }
        }

        // Validate expression with the parser before building graph nodes
        bool parseResult = parser.parseExpression(expression);
        bool hasValid = parser.hasValidExpression();

        if (!parseResult)
        {
            return 0; // Invalid expression
        }

        if (!hasValid)
        {
            return 0; // Invalid expression
        }

        // Get variables from the expression (these are in original form like "pos.x")
        std::vector<std::string> variables = parser.getVariables();

        // Create input nodes based on arguments or variables
        std::map<std::string, nodes::NodeId> variableNodes;

        if (!arguments.empty())
        {
            // Use function arguments to create properly typed input nodes
            variableNodes = createArgumentNodes(arguments, model);

            // Ensure argument nodes were created successfully
            if (variableNodes.empty())
            {
                return 0;
            }

            // Note: Component access will be handled later in parseAndBuildGraph
            // when it encounters expressions like "pos.x"
        }
        else
        {
            // Legacy mode: create variable nodes without type information
            variableNodes = createVariableNodes(variables, model, arguments);
        }

        // Parse the expression and build the graph
        nodes::NodeId result = parseAndBuildGraph(expression, model, variableNodes);

        // Ensure parseAndBuildGraph produced a valid node
        if (result == 0)
        {
            // parseAndBuildGraph failed
            return 0;
        }

        // Validate output type and connect to End node
        if (!validateOutputType(model, result, output.type))
        {
            return 0; // Type validation failed
        }

        if (!connectToEndNode(model, result, output))
        {
            return 0; // Failed to connect to End node
        }

        return result;
    }

    bool ExpressionToGraphConverter::canConvertToGraph(std::string const & expression,
                                                       ExpressionParser & parser)
    {
        if (expression.empty())
        {
            return false;
        }

        // Check if it's a function call with component access first
        // This doesn't require parser validation since we handle it specially
        if (isFunctionCallWithComponentAccess(expression))
        {
            return true;
        }

        // Check if the expression contains function calls with component access
        // These expressions need special handling even though muParser can't parse them
        if (containsFunctionCallWithComponentAccess(expression))
        {
            return true;
        }

        // Otherwise, use standard parser validation
        return parser.parseExpression(expression) && parser.hasValidExpression();
    }

    std::string ExpressionToGraphConverter::generateUniqueFunctionName(
      std::string const & displayName,
      nodes::ResourceId resourceId)
    {
        // Replace non-alphanumeric characters with '_'
        std::string sanitized;
        sanitized.reserve(displayName.size());
        for (char c : displayName)
        {
            sanitized += (std::isalnum(static_cast<unsigned char>(c))) ? c : '_';
        }

        // Collapse consecutive underscores
        std::string collapsed;
        collapsed.reserve(sanitized.size());
        bool lastWasUnderscore = false;
        for (char c : sanitized)
        {
            if (c == '_')
            {
                if (!lastWasUnderscore)
                {
                    collapsed += c;
                }
                lastWasUnderscore = true;
            }
            else
            {
                collapsed += c;
                lastWasUnderscore = false;
            }
        }

        // Trim trailing underscore
        if (!collapsed.empty() && collapsed.back() == '_')
        {
            collapsed.pop_back();
        }

        // Prepend 'f_' if result starts with a digit
        if (!collapsed.empty() && std::isdigit(static_cast<unsigned char>(collapsed.front())))
        {
            collapsed = "f_" + collapsed;
        }

        // Handle empty name
        if (collapsed.empty())
        {
            collapsed = "func";
        }

        return collapsed + "_" + std::to_string(resourceId);
    }

    std::map<std::string, nodes::NodeId>
    ExpressionToGraphConverter::createVariableNodes(std::vector<std::string> const & variables,
                                                    nodes::Model & model,
                                                    std::vector<FunctionArgument> const & arguments)
    {
        std::map<std::string, nodes::NodeId> variableNodes;

        for (std::string const & varName : variables)
        {
            // Create a parameter input node for each variable
            // We'll use ConstantScalar nodes that can be used as inputs
            nodes::NodeBase * node = nodes::createNodeFromName("ConstantScalar", model);
            if (node)
            {
                variableNodes[varName] = node->getId();

                // Set the display name to the variable name
                node->setDisplayName(varName);

                // TODO: Set the default value if needed
                // This would require access to the node's parameters
            }
        }

        return variableNodes;
    }

    nodes::NodeId ExpressionToGraphConverter::createMathOperationNode(std::string const & operation,
                                                                      nodes::Model & model)
    {
        nodes::NodeBase * node = nodes::createNodeFromName(operation, model);
        return node ? node->getId() : 0;
    }

    nodes::NodeId ExpressionToGraphConverter::createConstantNode(double value, nodes::Model & model)
    {
        nodes::NodeBase * node = nodes::createNodeFromName("ConstantScalar", model);
        if (node)
        {
            // Set the constant's numeric value on its parameter rather than abusing the display
            // name
            if (auto * param = node->getParameter(nodes::FieldNames::Value))
            {
                // ConstantScalar expects a float value
                param->setValue(static_cast<float>(value));
            }
            // Keep the default display name (e.g., unique node name) for clarity
            return node->getId();
        }
        return 0;
    }

    nodes::NodeId
    ExpressionToGraphConverter::createConstantVectorNode(double x,
                                                        double y,
                                                        double z,
                                                        nodes::Model & model)
    {
        nodes::NodeBase * node = nodes::createNodeFromName("ConstantVector", model);
        if (node)
        {
            if (auto * px = node->getParameter(nodes::FieldNames::X))
            {
                px->setValue(static_cast<float>(x));
            }
            if (auto * py = node->getParameter(nodes::FieldNames::Y))
            {
                py->setValue(static_cast<float>(y));
            }
            if (auto * pz = node->getParameter(nodes::FieldNames::Z))
            {
                pz->setValue(static_cast<float>(z));
            }
            return node->getId();
        }
        return 0;
    }

    nodes::NodeId ExpressionToGraphConverter::createConstantMatrixNode(
      std::array<double, 16> const & values, nodes::Model & model)
    {
        nodes::NodeBase * node = nodes::createNodeFromName("ConstantMatrix", model);
        if (node)
        {
            for (int i = 0; i < 4; ++i)
            {
                for (int j = 0; j < 4; ++j)
                {
                    std::string const fieldName =
                      std::string("m") + std::to_string(i) + std::to_string(j);
                    if (auto * p = node->getParameter(fieldName))
                    {
                        p->setValue(static_cast<float>(values[i * 4 + j]));
                    }
                }
            }
            return node->getId();
        }
        return 0;
    }

    bool ExpressionToGraphConverter::connectNodes(nodes::Model & model,
                                                  nodes::NodeId fromNodeId,
                                                  std::string const & fromPortName,
                                                  nodes::NodeId toNodeId,
                                                  std::string const & toPortName)
    {
        // Find the source node and get its output port
        auto fromNodeOpt = model.getNode(fromNodeId);
        if (!fromNodeOpt.has_value())
        {
            return false;
        }
        nodes::NodeBase * fromNode = fromNodeOpt.value();

        nodes::Port * outputPort = fromNode->findOutputPort(fromPortName);
        if (!outputPort)
        {
            return false;
        }

        // Find the target node and get its input parameter
        auto toNodeOpt = model.getNode(toNodeId);
        if (!toNodeOpt.has_value())
        {
            return false;
        }
        nodes::NodeBase * toNode = toNodeOpt.value();

        nodes::VariantParameter * inputParam = toNode->getParameter(toPortName);
        if (!inputParam)
        {
            return false;
        }

        // Create the link using the model's addLink method
        return model.addLink(outputPort->getId(), inputParam->getId());
    }

    nodes::NodeId ExpressionToGraphConverter::parseAndBuildGraph(
      std::string const & expression,
      nodes::Model & model,
      std::map<std::string, nodes::NodeId> const & variableNodes)
    {
        std::string cleanExpr = removeWhitespace(expression);

        if (cleanExpr.empty())
        {
            return 0;
        }

        // Handle parentheses - find outermost expression
        if (cleanExpr.front() == '(' && cleanExpr.back() == ')')
        {
            // Check if these parentheses wrap the entire expression
            int depth = 0;
            bool wrapsEntire = true;
            for (size_t i = 0; i < cleanExpr.length() - 1; ++i)
            {
                if (cleanExpr[i] == '(')
                    depth++;
                else if (cleanExpr[i] == ')')
                    depth--;

                if (depth == 0)
                {
                    wrapsEntire = false;
                    break;
                }
            }

            if (wrapsEntire)
            {
                return parseAndBuildGraph(
                  cleanExpr.substr(1, cleanExpr.length() - 2), model, variableNodes);
            }
        }

        // If the entire expression is a number (including a leading negative sign),
        // create a constant node directly. This must happen BEFORE generic unary minus handling
        // so that "-3" becomes a single ConstantScalar with value -3 rather than (-1 * 3).
        {
            double value = 0.0;
            if (tryParseDouble(cleanExpr, value))
            {
                return createConstantNode(value, model);
            }
        }

        // Try to find a binary operator first (so "-1*sin(x)" splits at '*' rather than treating
        // the leading '-' as unary minus of "1*sin(x)").
        auto [operatorPos, operatorChar] = findMainOperator(cleanExpr);

        // Handle unary minus operator as a fallback (e.g., "-x", "-(x+y)")
        // Only if no binary operator was found at the top level.
        if (operatorPos == std::string::npos && cleanExpr.length() > 1 && cleanExpr[0] == '-')
        {
            // Only treat as unary minus if it is not immediately followed by an operator
            // (numeric literals like "-3" were already handled above).
            std::string innerExpr = cleanExpr.substr(1);
            nodes::NodeId innerNode = parseAndBuildGraph(innerExpr, model, variableNodes);
            if (innerNode == 0)
            {
                return 0;
            }

            // Capture the output port name immediately after parsing, before other
            // getOutputPortName calls can consume from s_variableContextStack.
            // This matches the pattern used for binary operators (see leftPortName below).
            std::string innerOutput = getOutputPortName(model, innerNode);

            // Create a multiplication by -1 to represent unary minus
            nodes::NodeId negativeOne = createConstantNode(-1.0, model);
            if (negativeOne == 0)
            {
                return 0;
            }

            nodes::NodeId multiplyNode = createMathOperationNode("Multiplication", model);
            if (multiplyNode == 0)
            {
                return 0;
            }

            std::string negativeOneOutput = getOutputPortName(model, negativeOne);

            if (!connectNodes(
                  model, negativeOne, negativeOneOutput, multiplyNode, nodes::FieldNames::A) ||
                !connectNodes(model, innerNode, innerOutput, multiplyNode, nodes::FieldNames::B))
            {
                return 0;
            }

            return multiplyNode;
        }

        // Check if it's a component access (e.g., "A.x", "pos.y")
        if (isComponentAccess(cleanExpr))
        {
            return parseComponentAccess(cleanExpr, variableNodes, model);
        }

        // Check if it's a function call with component access (e.g., "sin(pos).x")
        if (isFunctionCallWithComponentAccess(cleanExpr))
        {
            return parseFunctionCallWithComponentAccess(cleanExpr, model, variableNodes);
        }

        if (cleanExpr == "pi")
        {
            return createConstantNode(3.14159265358979323846, model);
        }
        if (cleanExpr == "e")
        {
            return createConstantNode(2.71828182845904523536, model);
        }

        // Check if it's a variable — must happen before isPreprocessedComponentAccess
        // because in_x / in_y / in_z are valid variable names that would otherwise be
        // falsely matched by the preprocessed-component regex (e.g. "in_x" → "in.x").
        auto varIt = variableNodes.find(cleanExpr);
        if (varIt == variableNodes.end() && cleanExpr.rfind("in_", 0) == 0)
        {
            // Snippets address arguments as "in_<name>". Authors sometimes use the same prefix
            // for a value the body assigned itself. Resolving it to that local keeps the root
            // signature intact - auto declaring it as a parameter instead would leave the
            // assembly's call node with an input that can never be sourced.
            varIt = variableNodes.find(cleanExpr.substr(3));
        }
        if (varIt != variableNodes.end())
        {
            // Set the current variable context for Begin node port resolution
            s_variableContextStack.push_back(cleanExpr);
            return varIt->second;
        }

        // Check if it's a preprocessed component access (e.g., "pos_x" -> "pos.x")
        if (isPreprocessedComponentAccess(cleanExpr))
        {
            std::string originalForm = convertPreprocessedToOriginal(cleanExpr);
            return parseComponentAccess(originalForm, variableNodes, model);
        }

        // Note: numeric literal case already handled earlier

        if (operatorPos == std::string::npos)
        {
            // No operator found, could be a function call
            return parseFunctionCall(cleanExpr, model, variableNodes);
        }

        // Split the expression at the operator
        std::string leftExpr = cleanExpr.substr(0, operatorPos);
        std::string rightExpr = cleanExpr.substr(operatorPos + 1);

        // Recursively build left and right nodes
        nodes::NodeId leftNodeId = parseAndBuildGraph(leftExpr, model, variableNodes);
        // Capture the output port name immediately, before the right sub-expression
        // can overwrite s_componentMap for the same DecomposeVector node
        std::string leftPortName = (leftNodeId != 0) ? getOutputPortName(model, leftNodeId) : "";
        nodes::NodeId rightNodeId = parseAndBuildGraph(rightExpr, model, variableNodes);

        if (leftNodeId == 0 || rightNodeId == 0)
        {
            return 0; // Failed to build sub-expressions
        }

        // Create the operation node
        std::string operationName;
        switch (operatorChar)
        {
        case '+':
            operationName = "Addition";
            break;
        case '-':
            operationName = "Subtraction";
            break;
        case '*':
            operationName = "Multiplication";
            break;
        case '/':
            operationName = "Division";
            break;
        default:
            return 0; // Unsupported operator
        }

        nodes::NodeId operationNodeId = createMathOperationNode(operationName, model);
        if (operationNodeId == 0)
        {
            return 0;
        }

        // Connect the input nodes to the operation node
        std::string rightPortName = getOutputPortName(model, rightNodeId);

        bool leftConnected =
          connectNodes(model, leftNodeId, leftPortName, operationNodeId, nodes::FieldNames::A);
        bool rightConnected =
          connectNodes(model, rightNodeId, rightPortName, operationNodeId, nodes::FieldNames::B);

        if (!leftConnected || !rightConnected)
        {
            // If connection failed, we should still return the operation node
            // as it was created successfully, even if not properly connected
        }

        return operationNodeId;
    }

    nodes::NodeId ExpressionToGraphConverter::parseFunctionCall(
      std::string const & expression,
      nodes::Model & model,
      std::map<std::string, nodes::NodeId> const & variableNodes)
    {
        // Look for function call pattern: functionName(arguments)
        size_t openParen = expression.find('(');
        if (openParen == std::string::npos)
        {
            return 0; // No opening parenthesis found
        }

        if (expression.back() != ')')
        {
            return 0; // No closing parenthesis at the end
        }

        std::string functionName = expression.substr(0, openParen);
        std::string argumentsStr =
          expression.substr(openParen + 1, expression.length() - openParen - 2);

        // Map function names to node types
        std::string nodeTypeName;
        if (functionName == "sin")
            nodeTypeName = "Sine";
        else if (functionName == "cos")
            nodeTypeName = "Cosine";
        else if (functionName == "tan")
            nodeTypeName = "Tangent";
        else if (functionName == "asin")
            nodeTypeName = "ArcSin";
        else if (functionName == "acos")
            nodeTypeName = "ArcCos";
        else if (functionName == "atan")
            nodeTypeName = "ArcTan";
        else if (functionName == "sinh")
            nodeTypeName = "SinH";
        else if (functionName == "cosh")
            nodeTypeName = "CosH";
        else if (functionName == "tanh")
            nodeTypeName = "TanH";
        else if (functionName == "exp")
            nodeTypeName = "Exp";
        else if (functionName == "log")
            nodeTypeName = "Log";
        else if (functionName == "log2")
            nodeTypeName = "Log2";
        else if (functionName == "log10")
            nodeTypeName = "Log10";
        else if (functionName == "sqrt")
            nodeTypeName = "Sqrt";
        else if (functionName == "abs")
            nodeTypeName = "Abs";
        else if (functionName == "sign")
            nodeTypeName = "Sign";
        else if (functionName == "floor")
            nodeTypeName = "Floor";
        else if (functionName == "ceil")
            nodeTypeName = "Ceil";
        else if (functionName == "round")
            nodeTypeName = "Round";
        else if (functionName == "fract")
            nodeTypeName = "Fract";
        else if (functionName == "length")
            nodeTypeName = "Length";
        else if (functionName == "clamp")
            nodeTypeName = "Clamp";
        else if (functionName == "select")
            nodeTypeName = "Select";
        else
        {
            // Handle binary functions
            if (functionName == "pow")
                nodeTypeName = "Pow";
            else if (functionName == "atan2")
                nodeTypeName = "ArcTan2";
            else if (functionName == "fmod")
                nodeTypeName = "Fmod";
            else if (functionName == "mod")
                nodeTypeName = "Mod";
            else if (functionName == "min")
                nodeTypeName = "Min";
            else if (functionName == "max")
                nodeTypeName = "Max";
            else
            {
                // Handle new vector/matrix/special functions
                std::vector<std::string> arguments = parseArgumentList(argumentsStr);

                // vec3: ComposeVector(x,y,z) or VectorFromScalar(s)
                if (functionName == "vec3")
                {
                    if (arguments.size() == 3)
                    {
                        // If all three arguments are numeric literals, use a single
                        // ConstantVector node instead of ComposeVector + 3 ConstantScalar.
                        double xv = 0.0, yv = 0.0, zv = 0.0;
                        if (tryParseDouble(arguments[0], xv) &&
                            tryParseDouble(arguments[1], yv) &&
                            tryParseDouble(arguments[2], zv))
                        {
                            return createConstantVectorNode(xv, yv, zv, model);
                        }

                        nodes::NodeId nodeId =
                          createMathOperationNode("ComposeVector", model);
                        if (nodeId == 0)
                        {
                            return 0;
                        }
                        nodes::NodeId xId =
                          parseAndBuildGraph(arguments[0], model, variableNodes);
                        std::string xPort =
                          (xId != 0) ? getOutputPortName(model, xId) : "";
                        nodes::NodeId yId =
                          parseAndBuildGraph(arguments[1], model, variableNodes);
                        std::string yPort =
                          (yId != 0) ? getOutputPortName(model, yId) : "";
                        nodes::NodeId zId =
                          parseAndBuildGraph(arguments[2], model, variableNodes);
                        if (xId == 0 || yId == 0 || zId == 0)
                        {
                            return 0;
                        }
                        std::string zPort = getOutputPortName(model, zId);
                        connectNodes(model, xId, xPort, nodeId, nodes::FieldNames::X);
                        connectNodes(model, yId, yPort, nodeId, nodes::FieldNames::Y);
                        connectNodes(model, zId, zPort, nodeId, nodes::FieldNames::Z);
                        return nodeId;
                    }
                    else if (arguments.size() == 1)
                    {
                        // If the single arg is a numeric literal, use ConstantVector
                        double sv = 0.0;
                        if (tryParseDouble(arguments[0], sv))
                        {
                            return createConstantVectorNode(sv, sv, sv, model);
                        }

                        nodes::NodeId nodeId =
                          createMathOperationNode("VectorFromScalar", model);
                        if (nodeId == 0)
                        {
                            return 0;
                        }
                        nodes::NodeId argId =
                          parseAndBuildGraph(arguments[0], model, variableNodes);
                        if (argId == 0)
                        {
                            return 0;
                        }
                        std::string argPort = getOutputPortName(model, argId);
                        connectNodes(
                          model, argId, argPort, nodeId, nodes::FieldNames::A);
                        return nodeId;
                    }
                    return 0;
                }

                // mat4(m00, m01, ..., m33) → ConstantMatrix with 16 literal floats
                if (functionName == "mat4")
                {
                    if (arguments.size() == 16)
                    {
                        std::array<double, 16> vals{};
                        bool allLiteral = true;
                        for (int i = 0; i < 16; ++i)
                        {
                            if (!tryParseDouble(arguments[i], vals[i]))
                            {
                                allLiteral = false;
                                break;
                            }
                        }
                        if (allLiteral)
                        {
                            return createConstantMatrixNode(vals, model);
                        }
                    }
                    return 0;
                }

                // dot(a, b) → DotProduct
                if (functionName == "dot")
                {
                    return createTwoInputNode("DotProduct", arguments, model, variableNodes);
                }

                // cross(a, b) → CrossProduct
                if (functionName == "cross")
                {
                    return createTwoInputNode("CrossProduct", arguments, model, variableNodes);
                }

                // transpose(m) → Transpose
                if (functionName == "transpose")
                {
                    if (arguments.size() != 1)
                    {
                        return 0;
                    }
                    nodes::NodeId nodeId =
                      createMathOperationNode("Transpose", model);
                    if (nodeId == 0)
                    {
                        return 0;
                    }
                    nodes::NodeId argId =
                      parseAndBuildGraph(arguments[0], model, variableNodes);
                    if (argId == 0)
                    {
                        return 0;
                    }
                    std::string argPort = getOutputPortName(model, argId);
                    connectNodes(
                      model, argId, argPort, nodeId, nodes::FieldNames::A);
                    return nodeId;
                }

                // inverse(m) → Inverse
                if (functionName == "inverse")
                {
                    if (arguments.size() != 1)
                    {
                        return 0;
                    }
                    nodes::NodeId nodeId =
                      createMathOperationNode("Inverse", model);
                    if (nodeId == 0)
                    {
                        return 0;
                    }
                    nodes::NodeId argId =
                      parseAndBuildGraph(arguments[0], model, variableNodes);
                    if (argId == 0)
                    {
                        return 0;
                    }
                    std::string argPort = getOutputPortName(model, argId);
                    connectNodes(
                      model, argId, argPort, nodeId, nodes::FieldNames::A);
                    return nodeId;
                }

                // matmul(m, v) → MatrixVectorMultiplication
                if (functionName == "matmul")
                {
                    return createTwoInputNode(
                      "MatrixVectorMultiplication", arguments, model, variableNodes);
                }

                // transform(pos, mat) → Transformation
                if (functionName == "transform")
                {
                    return createTwoInputNode("Transformation", arguments, model, variableNodes,
                      nodes::FieldNames::Pos, nodes::FieldNames::Transformation);
                }

                // gradient_name_N(pos) → FunctionGradient referencing model N
                if (s_assemblyContext != nullptr &&
                    functionName.substr(0, 9) == "gradient_")
                {
                    std::string innerName = functionName.substr(9);
                    auto lastUnderscore = innerName.rfind('_');
                    if (lastUnderscore != std::string::npos &&
                        lastUnderscore + 1 < innerName.size())
                    {
                        auto suffix = innerName.substr(lastUnderscore + 1);
                        bool allDigits = !suffix.empty() &&
                          std::all_of(suffix.begin(), suffix.end(),
                            [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });
                        if (allDigits)
                        {
                            auto resourceId = static_cast<nodes::ResourceId>(std::stoul(suffix));
                            auto referencedModel = s_assemblyContext->findModel(resourceId);
                            if (referencedModel)
                            {
                                auto * fgNode = nodes::createNodeFromName(
                                  "FunctionGradient", model);
                                if (fgNode == nullptr)
                                {
                                    return 0;
                                }
                                auto * fg = dynamic_cast<nodes::FunctionGradient *>(fgNode);
                                if (fg == nullptr)
                                {
                                    return 0;
                                }

                                // Create Resource node for the function ID
                                auto * resourceNode = nodes::createNodeFromName("Resource", model);
                                if (resourceNode == nullptr)
                                {
                                    return 0;
                                }
                                if (auto * param = resourceNode->getParameter(
                                      nodes::FieldNames::ResourceId))
                                {
                                    param->setValue(resourceId);
                                }

                                // Connect Resource → FunctionGradient.FunctionId
                                connectNodes(model,
                                             resourceNode->getId(),
                                             nodes::FieldNames::Value,
                                             fg->getId(),
                                             nodes::FieldNames::FunctionId);

                                fg->setFunctionId(resourceId);
                                fg->updateInputsAndOutputs(*referencedModel);

                                model.registerOutputs(*fgNode);
                                model.registerInputs(*fgNode);

                                // Connect the pos argument if provided
                                if (!arguments.empty())
                                {
                                    auto posNodeId = parseAndBuildGraph(
                                      arguments[0], model, variableNodes);
                                    if (posNodeId != 0)
                                    {
                                        auto posPort = getOutputPortName(model, posNodeId);
                                        // Connect to the vector input (typically "pos")
                                        auto vecInput = fg->getSelectedVectorInput();
                                        if (vecInput.empty())
                                        {
                                            vecInput = nodes::FieldNames::Pos;
                                        }
                                        connectNodes(model,
                                                     posNodeId, posPort,
                                                     fg->getId(), vecInput);
                                    }
                                }

                                return fg->getId();
                            }
                        }
                    }
                }

                // Try cross-function call pattern: name_N(args...)
                // where N is a ResourceId referencing another function in the assembly
                if (s_assemblyContext != nullptr)
                {
                    auto lastUnderscore = functionName.rfind('_');
                    if (lastUnderscore != std::string::npos && lastUnderscore + 1 < functionName.size())
                    {
                        auto suffix = functionName.substr(lastUnderscore + 1);
                        bool allDigits = !suffix.empty() &&
                          std::all_of(suffix.begin(), suffix.end(),
                            [](char c) { return std::isdigit(static_cast<unsigned char>(c)); });

                        if (allDigits)
                        {
                            auto resourceId = static_cast<nodes::ResourceId>(std::stoul(suffix));
                            auto referencedModel = s_assemblyContext->findModel(resourceId);
                            if (referencedModel)
                            {
                                // Create Resource node to hold the ResourceId
                                auto * resourceNode = nodes::createNodeFromName("Resource", model);
                                if (resourceNode == nullptr)
                                {
                                    return 0;
                                }
                                if (auto * param = resourceNode->getParameter(nodes::FieldNames::ResourceId))
                                {
                                    param->setValue(resourceId);
                                }

                                // Create FunctionCall node
                                auto * fcNode = nodes::createNodeFromName("FunctionCall", model);
                                if (fcNode == nullptr)
                                {
                                    return 0;
                                }
                                auto * fc = dynamic_cast<nodes::FunctionCall *>(fcNode);
                                if (fc == nullptr)
                                {
                                    return 0;
                                }

                                // Connect Resource.Value → FunctionCall.FunctionId
                                connectNodes(model,
                                             resourceNode->getId(),
                                             nodes::FieldNames::Value,
                                             fc->getId(),
                                             nodes::FieldNames::FunctionId);

                                // Sync argument ports from the referenced model
                                fc->updateInputsAndOutputs(*referencedModel);

                                // Set display name from the referenced function
                                if (referencedModel->getDisplayName().has_value())
                                {
                                    fc->setDisplayName(referencedModel->getDisplayName().value());
                                }

                                // Re-register ports/params that were dynamically added
                                model.registerOutputs(*fcNode);
                                model.registerInputs(*fcNode);

                                // Parse and connect arguments
                                auto fcArgs = fc->getArguments();
                                if (arguments.size() < fcArgs.size())
                                {
                                    throw std::runtime_error(
                                      "Function '" + functionName + "' expects "
                                      + std::to_string(fcArgs.size()) + " argument(s), got "
                                      + std::to_string(arguments.size()));
                                }
                                size_t const argCount = std::min(arguments.size(), fcArgs.size());
                                for (size_t i = 0; i < argCount; ++i)
                                {
                                    auto argNodeId = parseAndBuildGraph(
                                      arguments[i], model, variableNodes);
                                    if (argNodeId == 0)
                                    {
                                        throw std::runtime_error(
                                          "Failed to parse argument " + std::to_string(i + 1)
                                          + " ('" + fcArgs[i].first + "' = '" + arguments[i]
                                          + "') in call to '" + functionName + "'");
                                    }
                                    auto argPort = getOutputPortName(model, argNodeId);
                                    if (!connectNodes(model,
                                                      argNodeId,
                                                      argPort,
                                                      fc->getId(),
                                                      fcArgs[i].first))
                                    {
                                        throw std::runtime_error(
                                          "Failed to connect argument " + std::to_string(i + 1)
                                          + " ('" + fcArgs[i].first + "') in call to '"
                                          + functionName + "'");
                                    }
                                }

                                return fc->getId();
                            }
                        }
                    }
                }

                // Cross-function calls must carry the called function's resource ID.
                // Explain that instead of reporting an opaque unsupported call.
                if (s_assemblyContext != nullptr)
                {
                    auto const hint = describeUnresolvedCall(functionName, *s_assemblyContext);
                    if (!hint.empty())
                    {
                        throw std::runtime_error(hint);
                    }
                }

                throw std::runtime_error("Unsupported function '" + functionName + "'");
            }
        }

        // Create the function node
        nodes::NodeId functionNodeId = createMathOperationNode(nodeTypeName, model);
        if (functionNodeId == 0)
        {
            throw std::runtime_error("Unsupported function '" + functionName + "'");
        }

        // Parse arguments
        std::vector<std::string> arguments = parseArgumentList(argumentsStr);

        // Connect arguments based on function type
        if (isSingleArgumentFunction(functionName))
        {
            if (arguments.size() != 1)
            {
                throw std::runtime_error(
                  "Function '" + functionName + "' expects 1 argument, got "
                  + std::to_string(arguments.size()));
            }

            nodes::NodeId argNodeId = parseAndBuildGraph(arguments[0], model, variableNodes);
            if (argNodeId == 0)
            {
                throw std::runtime_error(
                  "Failed to parse argument '" + arguments[0] + "' in call to '" + functionName
                  + "'");
            }

            std::string argPortName = getOutputPortName(model, argNodeId);
            connectNodes(model, argNodeId, argPortName, functionNodeId, nodes::FieldNames::A);
        }
        else if (isBinaryFunction(functionName))
        {
            if (arguments.size() != 2)
            {
                throw std::runtime_error(
                  "Function '" + functionName + "' expects 2 arguments, got "
                  + std::to_string(arguments.size()));
            }

            nodes::NodeId arg1NodeId = parseAndBuildGraph(arguments[0], model, variableNodes);
            // Capture port name before parsing the next argument: parseAndBuildGraph may
            // overwrite s_componentMap entries, making a deferred getOutputPortName call
            // return the wrong component for a DecomposeVector node.
            std::string arg1PortName = (arg1NodeId != 0) ? getOutputPortName(model, arg1NodeId) : "";
            nodes::NodeId arg2NodeId = parseAndBuildGraph(arguments[1], model, variableNodes);

            if (arg1NodeId == 0 || arg2NodeId == 0)
            {
                // Name the argument that failed: the snippet caller self-corrects from the
                // message, and a bare "failed to parse argument" gives it nothing to act on.
                throw std::runtime_error(
                  std::string("Failed to parse argument ")
                  + (arg1NodeId == 0 ? "1 ('" + arguments[0] + "')" : "2 ('" + arguments[1] + "')")
                  + " in call to '" + functionName + "'");
            }

            std::string arg2PortName = getOutputPortName(model, arg2NodeId);

            auto const & firstInput = functionName == "pow" ? nodes::FieldNames::Base : nodes::FieldNames::A;
            auto const & secondInput = functionName == "pow" ? nodes::FieldNames::Exponent : nodes::FieldNames::B;
            connectNodes(model, arg1NodeId, arg1PortName, functionNodeId, firstInput);
            connectNodes(model, arg2NodeId, arg2PortName, functionNodeId, secondInput);
        }
        else if (isTernaryFunction(functionName))
        {
            if (arguments.size() != 3)
            {
                throw std::runtime_error(
                  "Function '" + functionName + "' expects 3 arguments, got "
                  + std::to_string(arguments.size()));
            }

            nodes::NodeId arg1NodeId = parseAndBuildGraph(arguments[0], model, variableNodes);
            // Same ordering constraint as the binary case: capture each port name
            // immediately after parsing its argument, before the next parseAndBuildGraph
            // call can mutate s_componentMap.
            std::string arg1PortName = (arg1NodeId != 0) ? getOutputPortName(model, arg1NodeId) : "";
            nodes::NodeId arg2NodeId = parseAndBuildGraph(arguments[1], model, variableNodes);
            std::string arg2PortName = (arg2NodeId != 0) ? getOutputPortName(model, arg2NodeId) : "";
            nodes::NodeId arg3NodeId = parseAndBuildGraph(arguments[2], model, variableNodes);

            if (arg1NodeId == 0 || arg2NodeId == 0 || arg3NodeId == 0)
            {
                std::string detail = "1 ('" + arguments[0] + "')";
                if (arg1NodeId != 0 && arg2NodeId == 0)
                {
                    detail = "2 ('" + arguments[1] + "')";
                }
                else if (arg1NodeId != 0 && arg2NodeId != 0 && arg3NodeId == 0)
                {
                    detail = "3 ('" + arguments[2] + "')";
                }
                throw std::runtime_error(
                  std::string("Failed to parse argument ") + detail + " in call to '"
                  + functionName + "'");
            }

            std::string arg3PortName = getOutputPortName(model, arg3NodeId);

            // For clamp: clamp(value, min, max) -> A=value, Min=min, Max=max
            connectNodes(model, arg1NodeId, arg1PortName, functionNodeId, nodes::FieldNames::A);
            connectNodes(model, arg2NodeId, arg2PortName, functionNodeId, nodes::FieldNames::Min);
            connectNodes(model, arg3NodeId, arg3PortName, functionNodeId, nodes::FieldNames::Max);
        }
        else if (functionName == "select")
        {
            if (arguments.size() != 4)
            {
                throw std::runtime_error(
                  "Function 'select' expects 4 arguments, got "
                  + std::to_string(arguments.size()));
            }

            nodes::NodeId arg1NodeId = parseAndBuildGraph(arguments[0], model, variableNodes);
            // Same ordering constraint: capture each port name before the next argument
            // is parsed so s_componentMap is not yet overwritten.
            std::string arg1PortName = (arg1NodeId != 0) ? getOutputPortName(model, arg1NodeId) : "";
            nodes::NodeId arg2NodeId = parseAndBuildGraph(arguments[1], model, variableNodes);
            std::string arg2PortName = (arg2NodeId != 0) ? getOutputPortName(model, arg2NodeId) : "";
            nodes::NodeId arg3NodeId = parseAndBuildGraph(arguments[2], model, variableNodes);
            std::string arg3PortName = (arg3NodeId != 0) ? getOutputPortName(model, arg3NodeId) : "";
            nodes::NodeId arg4NodeId = parseAndBuildGraph(arguments[3], model, variableNodes);

            if (arg1NodeId == 0 || arg2NodeId == 0 || arg3NodeId == 0 || arg4NodeId == 0)
            {
                return 0;
            }

            std::string arg4PortName = getOutputPortName(model, arg4NodeId);

            connectNodes(model, arg1NodeId, arg1PortName, functionNodeId, nodes::FieldNames::A);
            connectNodes(model, arg2NodeId, arg2PortName, functionNodeId, nodes::FieldNames::B);
            connectNodes(model, arg3NodeId, arg3PortName, functionNodeId, nodes::FieldNames::C);
            connectNodes(model, arg4NodeId, arg4PortName, functionNodeId, nodes::FieldNames::D);
        }
        else
        {
            return 0; // Unsupported function type
        }

        return functionNodeId;
    }

    std::vector<std::string>
    ExpressionToGraphConverter::parseArgumentList(std::string const & argumentsStr)
    {
        std::vector<std::string> arguments;

        if (argumentsStr.empty())
        {
            return arguments;
        }

        std::string cleanArgs = removeWhitespace(argumentsStr);
        std::string currentArg;
        int depth = 0;

        for (char c : cleanArgs)
        {
            if (c == ',' && depth == 0)
            {
                if (!currentArg.empty())
                {
                    arguments.push_back(currentArg);
                    currentArg.clear();
                }
            }
            else
            {
                currentArg += c;
                if (c == '(')
                    depth++;
                else if (c == ')')
                    depth--;
            }
        }

        if (!currentArg.empty())
        {
            arguments.push_back(currentArg);
        }

        return arguments;
    }

    bool ExpressionToGraphConverter::isSingleArgumentFunction(std::string const & functionName)
    {
        static const std::set<std::string> singleArgFunctions = {
          "sin",  "cos",  "tan",   "asin", "acos",   "atan", "sinh",  "cosh",  "tanh",   "exp",
          "log",  "log2", "log10", "sqrt", "abs",    "sign", "floor", "ceil",  "round",  "fract",
          "length"};

        return singleArgFunctions.find(functionName) != singleArgFunctions.end();
    }

    bool ExpressionToGraphConverter::isBinaryFunction(std::string const & functionName)
    {
        static const std::set<std::string> binaryFunctions = {
          "pow", "atan2", "fmod", "mod", "min", "max"};

        return binaryFunctions.find(functionName) != binaryFunctions.end();
    }

    bool ExpressionToGraphConverter::isTernaryFunction(std::string const & functionName)
    {
        static const std::set<std::string> ternaryFunctions = {"clamp"};

        return ternaryFunctions.find(functionName) != ternaryFunctions.end();
    }

    std::string ExpressionToGraphConverter::stripComments(
      std::string const & text, std::vector<std::size_t> * const originalOffsets)
    {
        // Statements are split on ';' without any lexical awareness, so a comment that spans a
        // semicolon (or a "//" line comment swallowed into the next statement) would otherwise
        // surface as an "Unrecognized statement" error. Comments are meaningless to the graph, so
        // remove them before splitting. Quoted string literals are copied verbatim.
        std::string out;
        out.reserve(text.size());
        if (originalOffsets)
        {
            originalOffsets->clear();
            originalOffsets->reserve(text.size());
        }
        auto const append = [&](std::size_t const index)
        {
            out.push_back(text[index]);
            if (originalOffsets)
            {
                originalOffsets->push_back(index);
            }
        };
        std::size_t i = 0;
        while (i < text.size())
        {
            auto const c = text[i];
            if (c == '"' || c == '\'')
            {
                append(i);
                ++i;
                auto const quote = c;
                while (i < text.size() && text[i] != quote)
                {
                    if (text[i] == '\\' && i + 1 < text.size())
                    {
                        append(i++);
                    }
                    append(i++);
                }
                if (i < text.size())
                {
                    append(i++);
                }
                continue;
            }
            if (c == '/' && i + 1 < text.size() && text[i + 1] == '/')
            {
                while (i < text.size() && text[i] != '\n')
                {
                    ++i;
                }
                continue;
            }
            if (c == '/' && i + 1 < text.size() && text[i + 1] == '*')
            {
                auto const end = text.find("*/", i + 2);
                if (end == std::string::npos)
                {
                    break;
                }
                i = end + 2;
                continue;
            }
            append(i);
            ++i;
        }
        return out;
    }

    std::string ExpressionToGraphConverter::removeWhitespace(std::string const & expr)
    {
        std::string result;
        result.reserve(expr.length());

        for (char c : expr)
        {
            if (!std::isspace(c))
            {
                result += c;
            }
        }

        return result;
    }

    std::pair<size_t, char> ExpressionToGraphConverter::findMainOperator(std::string const & expr)
    {
        int depth = 0;
        int minPrecedence = INT_MAX;
        size_t operatorPos = std::string::npos;
        char operatorChar = 0;

        // Scan from right to left; use strict '<' so the rightmost same-precedence
        // operator is chosen, producing left-associative parse trees.
        for (int i = static_cast<int>(expr.length()) - 1; i >= 0; --i)
        {
            char c = expr[i];

            if (c == ')')
                depth++;
            else if (c == '(')
                depth--;
            else if (depth == 0 && isOperator(c))
            {
                // Skip +/- that are part of scientific notation (e.g. 1e+06, 2.5e-3)
                if ((c == '+' || c == '-') && i > 0 &&
                    (expr[i - 1] == 'e' || expr[i - 1] == 'E'))
                {
                    // Verify there's a digit before the 'e'/'E'
                    if (i >= 2 && std::isdigit(static_cast<unsigned char>(expr[i - 2])))
                    {
                        continue;
                    }
                }

                // Skip unary minus occurrences (e.g., at the beginning or after another
                // operator/paren)
                if (c == '-')
                {
                    if (i == 0)
                    {
                        continue; // leading '-' is unary
                    }
                    char prev = expr[i - 1];
                    if (prev == '(' || isOperator(prev))
                    {
                        continue; // unary minus; not a binary operator to split on
                    }
                }
                int precedence = getOperatorPrecedence(c);
                if (precedence < minPrecedence)
                {
                    minPrecedence = precedence;
                    operatorPos = i;
                    operatorChar = c;
                }
            }
        }

        return {operatorPos, operatorChar};
    }

    std::string ExpressionToGraphConverter::getOutputPortName(nodes::Model & model,
                                                              nodes::NodeId nodeId)
    {
        auto nodeOpt = model.getNode(nodeId);
        if (!nodeOpt.has_value())
        {
            if (!s_variableContextStack.empty()) s_variableContextStack.pop_back();
            return nodes::FieldNames::Value; // Default fallback
        }
        nodes::NodeBase * node = nodeOpt.value();

        // Always pop one context if it was set for this node evaluation to prevent leaks
        std::string context;
        if (!s_variableContextStack.empty())
        {
            context = s_variableContextStack.back();
            s_variableContextStack.pop_back();
        }

        // Check if this is a Begin node - if so, use the current variable context
        if (dynamic_cast<nodes::Begin *>(node) != nullptr)
        {
            if (!context.empty())
            {
                // Translate snippet identifier (e.g. "in_pos") back to the real
                // Begin node port name (e.g. "pos") via the lookup table.
                auto const portIt = s_argSnippetToPortName.find(context);
                if (portIt != s_argSnippetToPortName.end())
                {
                    return portIt->second;
                }
                return context; // Already a plain argument name — return as-is
            }
            return nodes::FieldNames::Value; // Fallback
        }

        // Check if this is a DecomposeVector or FunctionCall node with component/port information
        auto componentIt = s_componentMap.find(nodeId);
        if (componentIt != s_componentMap.end())
        {
            std::string const & component = componentIt->second;
            if (component == "x")
                return nodes::FieldNames::X;
            else if (component == "y")
                return nodes::FieldNames::Y;
            else if (component == "z")
                return nodes::FieldNames::Z;
            else if (node->findOutputPort(component) != nullptr)
                return component;
        }

        // Check if the node has a "Result" output port (math operations)
        if (node->findOutputPort(nodes::FieldNames::Result))
        {
            return nodes::FieldNames::Result;
        }

        // Check if the node has a "Vector" output port (ConstantVector nodes)
        if (node->findOutputPort(nodes::FieldNames::Vector))
        {
            return nodes::FieldNames::Vector;
        }

        // Check if the node has a "Matrix" output port (ConstantMatrix nodes)
        if (node->findOutputPort(nodes::FieldNames::Matrix))
        {
            return nodes::FieldNames::Matrix;
        }

        // Check if the node has a "Shape" output port (FunctionCall nodes)
        if (node->findOutputPort(nodes::FieldNames::Shape))
        {
            return nodes::FieldNames::Shape;
        }

        // Otherwise, assume it has a "Value" output port (constants, variables)
        return nodes::FieldNames::Value;
    }

    bool ExpressionToGraphConverter::isOperator(char c)
    {
        return c == '+' || c == '-' || c == '*' || c == '/';
    }

    int ExpressionToGraphConverter::getOperatorPrecedence(char op)
    {
        switch (op)
        {
        case '+':
        case '-':
            return 1;
        case '*':
        case '/':
            return 2;
        default:
            return 0;
        }
    }

    std::map<std::string, nodes::NodeId>
    ExpressionToGraphConverter::createArgumentNodes(std::vector<FunctionArgument> const & arguments,
                                                    nodes::Model & model)
    {
        std::map<std::string, nodes::NodeId> argumentNodes;

        // Ensure Begin/End nodes exist for function arguments
        if (!model.getBeginNode())
        {
            model.createBeginEnd();
        }

        nodes::Begin * beginNode = model.getBeginNode();

        // Ambiguity check: argument "X" and argument "in_X" both map to the snippet
        // identifier "in_X", making them indistinguishable in the code representation.
        for (auto const & argA : arguments)
        {
            for (auto const & argB : arguments)
            {
                if (&argA != &argB && "in_" + argA.name == argB.name)
                {
                    throw std::runtime_error(
                      "Ambiguous argument names: '" + argA.name + "' and '" + argB.name +
                      "' both map to the snippet identifier 'in_" + argA.name +
                      "'. Rename one argument to avoid the conflict.");
                }
            }
        }

        for (auto const & arg : arguments)
        {
            if (arg.type == ArgumentType::Scalar)
            {
                // Add scalar argument to Begin node
                nodes::VariantParameter parameter(float{0.0f});
                model.addArgument(arg.name, parameter);
            }
            else if (arg.type == ArgumentType::Vector)
            {
                // Add vector argument to Begin node
                nodes::VariantParameter parameter(nodes::float3{0.0f, 0.0f, 0.0f});
                model.addArgument(arg.name, parameter);
            }
            else if (arg.type == ArgumentType::Matrix)
            {
                // Add matrix argument to Begin node (identity matrix)
                nodes::Matrix4x4 identity{};
                for (int i = 0; i < 4; ++i)
                {
                    identity[i][i] = 1.0f;
                }
                nodes::VariantParameter parameter(identity);
                model.addArgument(arg.name, parameter);
            }

            // Store the Begin node ID as the source for this argument
            // and track the argument type for port resolution
            argumentNodes[arg.name] = beginNode->getId();
            s_beginNodeArguments[arg.name] = arg.type;

            // Register the in_-prefixed alias used by the snippet representation.
            // Snippets emit "in_argName" for each function argument so that argument
            // names and output names can never collide syntactically.
            std::string const snippetName = "in_" + arg.name;
            argumentNodes[snippetName] = beginNode->getId();
            s_beginNodeArguments[snippetName] = arg.type;
            s_argSnippetToPortName[snippetName] = arg.name; // resolve back to real port name
        }

        // Register outputs and update node IDs after adding all arguments
        if (!arguments.empty())
        {
            model.registerOutputs(*beginNode);
            beginNode->updateNodeIds();
        }

        return argumentNodes;
    }

    nodes::NodeId ExpressionToGraphConverter::parseComponentAccess(
      std::string const & expression,
      std::map<std::string, nodes::NodeId> const & argumentNodes,
      nodes::Model & model)
    {
        auto [argName, component] = parseComponentExpression(expression);

        if (argName.empty() || component.empty())
        {
            return 0; // Invalid component access
        }

        // Find the argument node
        auto it = argumentNodes.find(argName);
        if (it == argumentNodes.end() && argName.rfind("in_", 0) == 0)
        {
            // Same fallback as in parseAndBuildGraph: "in_<name>" may address a local of the body.
            it = argumentNodes.find(argName.substr(3));
        }
        if (it == argumentNodes.end())
        {
            return 0; // Argument not found
        }

        // Validate that the argument node is a vector type (not scalar)
        auto nodeOpt = model.getNode(it->second);
        if (!nodeOpt.has_value())
        {
            return 0; // Node not found
        }

        nodes::NodeBase * argNode = nodeOpt.value();
        std::string nodeTypeName = argNode->name();

        // Allow component access on any node with a float3 output
        bool isBeginNode =
          (nodeTypeName == "Input" || dynamic_cast<nodes::Begin *>(argNode) != nullptr);
        bool hasVectorOutput = false;

        if (!isBeginNode)
        {
            std::string outPortName = getOutputPortName(model, it->second);
            auto * outPort = argNode->findOutputPort(outPortName);
            if (outPort != nullptr &&
                outPort->getTypeIndex() == std::type_index(typeid(nodes::float3)))
            {
                hasVectorOutput = true;
            }
        }

        if (!hasVectorOutput && !isBeginNode)
        {
            return 0; // Component access not allowed on non-vector types
        }

        // For Begin nodes, we need to verify the argument is actually a vector type
        if (isBeginNode)
        {
            // An alias assigned from an argument (`vec3 p = pos;`) is registered in the
            // snippet-to-port map, so resolve the real Begin port before typing the access.
            std::string portName = argName;
            if (auto const portIt = s_argSnippetToPortName.find(argName);
                portIt != s_argSnippetToPortName.end())
            {
                portName = portIt->second;
            }
            auto const * port = argNode->findOutputPort(portName);
            if (port == nullptr ||
                port->getTypeIndex() != std::type_index(typeid(nodes::float3)))
            {
                return 0; // Argument is not a vector type, component access not allowed
            }
        }

        // Check if we already have a DecomposeVector node for this vector
        auto decomposeIt = s_vectorDecomposeNodes.find(argName);
        nodes::NodeBase * decomposeNode = nullptr;

        if (decomposeIt != s_vectorDecomposeNodes.end())
        {
            // Reuse existing DecomposeVector node
            auto nodeOpt = model.getNode(decomposeIt->second);
            if (nodeOpt.has_value())
            {
                decomposeNode = nodeOpt.value();
            }
        }

        if (!decomposeNode)
        {
            // Create a new DecomposeVector node
            decomposeNode = nodes::createNodeFromName("DecomposeVector", model);
            if (!decomposeNode)
            {
                return 0; // Failed to create decompose node
            }

            // Connect the vector argument to the decompose node
            // For Begin nodes, set the context so getOutputPortName knows which argument to use
            if (isBeginNode)
            {
                s_variableContextStack.push_back(argName);
            }

            if (!connectNodes(model,
                              it->second,
                              getOutputPortName(model, it->second),
                              decomposeNode->getId(),
                              nodes::FieldNames::A))
            {
                return 0; // Failed to connect
            }

            // Store the DecomposeVector node for reuse
            s_vectorDecomposeNodes[argName] = decomposeNode->getId();
        }

        // Create a unique identifier for this component access
        std::string componentAccessKey = expression; // Use the full expression like "pos.x"

        // Map this DecomposeVector node to the specific component
        // This will be used later when connecting nodes
        s_componentMap[decomposeNode->getId()] = component;

        // Return the DecomposeVector node directly
        return decomposeNode->getId();
    }

    bool ExpressionToGraphConverter::isComponentAccess(std::string const & expression)
    {
        // Check if it contains a dot, but is not at start or end
        size_t dotPos = expression.find('.');
        if (dotPos == std::string::npos || dotPos == 0 || dotPos == expression.length() - 1)
        {
            return false;
        }

        // Check if the expression is ONLY a component access (variable.component)
        // This means no operators should be present
        std::string operatorChars = "+-*/()";
        for (char op : operatorChars)
        {
            if (expression.find(op) != std::string::npos)
            {
                return false; // Contains operators, so it's not a simple component access
            }
        }

        // Check if there's exactly one dot
        if (expression.find('.', dotPos + 1) != std::string::npos)
        {
            return false; // Multiple dots
        }

        // Check if the part before the dot is a valid identifier
        std::string varName = expression.substr(0, dotPos);
        if (varName.empty() || !std::isalpha(varName[0]))
        {
            return false;
        }

        // Check if the part after the dot is a valid component (x, y, or z)
        std::string component = expression.substr(dotPos + 1);
        return component == "x" || component == "y" || component == "z";
    }

    std::pair<std::string, std::string>
    ExpressionToGraphConverter::parseComponentExpression(std::string const & expression)
    {
        size_t dotPos = expression.find('.');
        if (dotPos == std::string::npos || dotPos == 0 || dotPos == expression.length() - 1)
        {
            return {"", ""}; // Invalid format
        }

        std::string argName = expression.substr(0, dotPos);
        std::string component = expression.substr(dotPos + 1);

        // Validate component name
        if (component != "x" && component != "y" && component != "z")
        {
            return {"", ""}; // Invalid component
        }

        return {argName, component};
    }

    bool ExpressionToGraphConverter::isPreprocessedComponentAccess(std::string const & expression)
    {
        // Check if it matches pattern: identifier_[xyz]
        std::regex preprocessedRegex(R"([a-zA-Z][a-zA-Z0-9_]*_[xyz])");
        return std::regex_match(expression, preprocessedRegex);
    }

    std::string
    ExpressionToGraphConverter::convertPreprocessedToOriginal(std::string const & expression)
    {
        // Convert pos_x -> pos.x
        size_t underscorePos = expression.rfind('_');
        if (underscorePos != std::string::npos && underscorePos > 0 &&
            underscorePos < expression.length() - 1)
        {
            char component = expression[underscorePos + 1];
            if (component == 'x' || component == 'y' || component == 'z')
            {
                std::string argName = expression.substr(0, underscorePos);
                return argName + "." + component;
            }
        }
        return expression; // Return unchanged if not valid preprocessed form
    }

    nodes::NodeBase *
    ExpressionToGraphConverter::createComponentExtractorNode(std::string const & component,
                                                             nodes::Model & model)
    {
        // Create a simple pass-through node using multiplication by 1.0
        // This effectively creates a node that takes one input and outputs the same value
        nodes::NodeBase * multiplyNode = nodes::createNodeFromName("Multiplication", model);
        if (!multiplyNode)
        {
            return nullptr;
        }

        // Create a constant node with value 1.0 for the second input
        nodes::NodeId constantNodeId = createConstantNode(1.0, model);
        if (constantNodeId == 0)
        {
            return nullptr;
        }

        // Connect the constant 1.0 to the second input of the multiplication node
        if (!connectNodes(model,
                          constantNodeId,
                          nodes::FieldNames::Value,
                          multiplyNode->getId(),
                          nodes::FieldNames::B))
        {
            return nullptr;
        }

        return multiplyNode;
    }

    bool ExpressionToGraphConverter::validateOutputType(nodes::Model & model,
                                                        nodes::NodeId resultNodeId,
                                                        ArgumentType expectedType)
        {
            auto nodeOpt = model.getNode(resultNodeId);
            if (!nodeOpt.has_value())
            {
                return false; // Node not found
            }

            nodes::NodeBase * node = nodeOpt.value();
            std::string const outputPortName = getOutputPortName(model, resultNodeId);
            nodes::Port * outputPort = node->findOutputPort(outputPortName);
            if (outputPort == nullptr)
            {
                return false; // Unable to determine output port
            }

            std::type_index const portType = outputPort->getTypeIndex();
            ArgumentType actualType = ArgumentType::Scalar;
            if (portType == std::type_index(typeid(nodes::float3)))
            {
                actualType = ArgumentType::Vector;
            }
            else if (portType == nodes::ParameterTypeIndex::Matrix4)
            {
                actualType = ArgumentType::Matrix;
            }

            // If the caller explicitly expects a vector but the expression produces a scalar,
            // check all output ports for a matching vector port (e.g. FunctionCall nodes
            // may have both "shape" (scalar) and "color" (vector) outputs).
            if (expectedType == ArgumentType::Vector && actualType != ArgumentType::Vector)
            {
                auto & outputs = node->getOutputs();
                for (auto & [name, port] : outputs)
                {
                    if (port.getTypeIndex() == std::type_index(typeid(nodes::float3)))
                    {
                        return true; // Found a vector output port
                    }
                }
                return false;
            }

            return true;
        }

    bool ExpressionToGraphConverter::connectToEndNode(nodes::Model & model,
                                                      nodes::NodeId resultNodeId,
                                                      FunctionOutput const & output)
    {
        // Ensure End node exists
        nodes::End * endNode = model.getEndNode();
        if (!endNode)
        {
            // Create Begin/End nodes if they don't exist
            model.createBeginEnd();
            endNode = model.getEndNode();
            if (!endNode)
            {
                return false; // Failed to create End node
            }
        }

        // Inspect the result node output type to determine the correct End node parameter
        auto resultNodeOpt = model.getNode(resultNodeId);
        if (!resultNodeOpt.has_value())
        {
            return false;
        }

        nodes::NodeBase * resultNode = resultNodeOpt.value();
        std::string resultPortName = getOutputPortName(model, resultNodeId);
        nodes::Port * resultPort = resultNode->findOutputPort(resultPortName);
        if (resultPort == nullptr)
        {
            return false;
        }

        // If the expected output is Vector but the default port is Scalar,
        // search for a Vector output port (e.g. FunctionCall "color" port).
        if (output.type == ArgumentType::Vector &&
            resultPort->getTypeIndex() != std::type_index(typeid(nodes::float3)))
        {
            auto & outputs = resultNode->getOutputs();
            for (auto & [name, port] : outputs)
            {
                if (port.getTypeIndex() == std::type_index(typeid(nodes::float3)))
                {
                    resultPortName = name;
                    resultPort = resultNode->findOutputPort(name);
                    break;
                }
            }
        }

        // If the expected output is Matrix but the default port is not Matrix,
        // search for a Matrix output port.
        if (output.type == ArgumentType::Matrix &&
            resultPort->getTypeIndex() != nodes::ParameterTypeIndex::Matrix4)
        {
            auto & outputs = resultNode->getOutputs();
            for (auto & [name, port] : outputs)
            {
                if (port.getTypeIndex() == nodes::ParameterTypeIndex::Matrix4)
                {
                    resultPortName = name;
                    resultPort = resultNode->findOutputPort(name);
                    break;
                }
            }
        }

        ArgumentType actualType = ArgumentType::Scalar;
        std::type_index const resultType = resultPort->getTypeIndex();
        if (resultType == std::type_index(typeid(nodes::float3)))
        {
            actualType = ArgumentType::Vector;
        }
        else if (resultType == nodes::ParameterTypeIndex::Matrix4)
        {
            actualType = ArgumentType::Matrix;
        }

        ArgumentType parameterType = output.type;
        if (parameterType != actualType)
        {
            parameterType = actualType;
        }

        if (parameterType == ArgumentType::Vector)
        {
            nodes::VariantParameter parameter(nodes::float3{0.0f, 0.0f, 0.0f});
            model.addFunctionOutput(output.name, parameter);
        }
        else if (parameterType == ArgumentType::Matrix)
        {
            nodes::Matrix4x4 identity{};
            for (int i = 0; i < 4; ++i)
            {
                identity[i][i] = 1.0f;
            }
            nodes::VariantParameter parameter(identity);
            model.addFunctionOutput(output.name, parameter);
        }
        else
        {
            nodes::VariantParameter parameter(float{0.0f});
            model.addFunctionOutput(output.name, parameter);
        }

        // Connect the result node to the End node's input parameter.
        // Use skipCheck=true because during multi-output graph construction,
        // other End parameters may not be connected yet, causing updateTypes()
        // to fail even though the individual link is valid.
        nodes::Port * outPort = resultNode->findOutputPort(resultPortName);
        nodes::VariantParameter * inParam = endNode->getParameter(output.name);
        if (!outPort || !inParam)
        {
            return false;
        }
        return model.addLink(outPort->getId(), inParam->getId(), /*skipCheck=*/true);
    }

    namespace
    {
        /// True for the names generated by generateUniqueFunctionName (e.g. "dual_10").
        /// Only those callees may be followed by a named output port, which keeps
        /// expressions like "sin(pos).w" out of the component-access fast path.
        bool isGeneratedFunctionName(std::string const & name)
        {
            size_t const lastUnderscore = name.rfind('_');
            if (lastUnderscore == std::string::npos || lastUnderscore + 1 >= name.size())
            {
                return false;
            }
            return std::all_of(name.begin() + static_cast<long>(lastUnderscore + 1),
                               name.end(),
                               [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; });
        }

        /// Returns the identifier preceding the '(' that matches `closeParen` (empty if none).
        std::string calleeNameBefore(std::string const & expression, size_t closeParen)
        {
            int parenCount = 1;
            size_t openParen = closeParen;
            while (openParen > 0 && parenCount > 0)
            {
                openParen--;
                if (expression[openParen] == ')')
                {
                    parenCount++;
                }
                else if (expression[openParen] == '(')
                {
                    parenCount--;
                }
            }
            if (parenCount != 0)
            {
                return {};
            }

            size_t nameEnd = openParen;
            size_t nameStart = nameEnd;
            while (nameStart > 0 &&
                   (std::isalnum(static_cast<unsigned char>(expression[nameStart - 1])) ||
                    expression[nameStart - 1] == '_'))
            {
                nameStart--;
            }
            return expression.substr(nameStart, nameEnd - nameStart);
        }

        /// True if `portName` can be selected from the callee `functionName`.
        bool isSelectablePort(std::string const & portName, std::string const & functionName)
        {
            if (portName == "x" || portName == "y" || portName == "z")
            {
                return true; // vector swizzle
            }
            return isGeneratedFunctionName(functionName); // named output port
        }

        /// True if `name` is a valid identifier.
        bool isValidIdentifier(std::string const & name)
        {
            if (name.empty() ||
                !(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_'))
            {
                return false;
            }
            return std::all_of(name.begin(), name.end(), [](char c)
                               {
                                   return std::isalnum(static_cast<unsigned char>(c)) != 0 ||
                                          c == '_';
                               });
        }
    } // namespace

    bool
    ExpressionToGraphConverter::isFunctionCallWithComponentAccess(std::string const & expression)
    {
        // Look for pattern: functionName(...).component or functionName(...).outputPort
        // e.g., "sin(pos).x", "cos(velocity).y", "window_20(pos).shape"

        // Find the last dot in the expression
        size_t lastDot = expression.rfind('.');
        if (lastDot == std::string::npos)
        {
            return false; // No dot found
        }

        // Check if what follows the dot is a selectable port (component x/y/z or named output port)
        std::string const portName = expression.substr(lastDot + 1); // Skip the dot itself
        if (!isValidIdentifier(portName))
        {
            return false;
        }

        // Check if what precedes the dot looks like a function call
        std::string functionPart = expression.substr(0, lastDot);

        // Simple check: contains parentheses and ends with ')'
        if (functionPart.find('(') == std::string::npos || functionPart.back() != ')')
        {
            return false;
        }

        return isSelectablePort(portName, calleeNameBefore(expression, lastDot - 1));
    }

    bool ExpressionToGraphConverter::containsFunctionCallWithComponentAccess(
      std::string const & expression)
    {
        // Look for patterns like function(...).x or function(...).outputPort anywhere in the expression
        size_t pos = 0;

        while ((pos = expression.find(").", pos)) != std::string::npos)
        {
            size_t identStart = pos + 2;
            size_t identEnd = identStart;
            while (identEnd < expression.length() &&
                   (std::isalnum(static_cast<unsigned char>(expression[identEnd])) ||
                    expression[identEnd] == '_'))
            {
                identEnd++;
            }

            std::string const portName = expression.substr(identStart, identEnd - identStart);
            if (!portName.empty())
            {
                // Found ').ident', now walk backwards from ')' to verify matching '(' and function name
                size_t closeParen = pos;
                int parenCount = 1;
                size_t openParen = closeParen;

                while (openParen > 0 && parenCount > 0)
                {
                    openParen--;
                    if (expression[openParen] == ')')
                    {
                        parenCount++;
                    }
                    else if (expression[openParen] == '(')
                    {
                        parenCount--;
                    }
                }

                if (parenCount == 0 && openParen > 0 &&
                    isSelectablePort(portName, calleeNameBefore(expression, closeParen)))
                {
                    return true;
                }
            }

            pos += 2;
        }

        return false;
    }

    nodes::NodeId ExpressionToGraphConverter::parseFunctionCallWithComponentAccess(
      std::string const & expression,
      nodes::Model & model,
      std::map<std::string, nodes::NodeId> const & variableNodes)
    {
        // Split the expression into function call and component
        size_t lastDot = expression.rfind('.');
        if (lastDot == std::string::npos)
        {
            return 0; // Should not happen if isFunctionCallWithComponentAccess returned true
        }

        std::string functionPart = expression.substr(0, lastDot);
        std::string component = expression.substr(lastDot + 1); // Skip the dot

        // Try parsing the preceding part as a function call first,
        // then fall back to general expression parsing for patterns like (expr).x
        nodes::NodeId functionResult = parseFunctionCall(functionPart, model, variableNodes);
        if (functionResult == 0)
        {
            functionResult = parseAndBuildGraph(functionPart, model, variableNodes);
        }
        if (functionResult == 0)
        {
            return 0;
        }

        // If the function call node directly exposes an output port with this name (multi-output
        // function call such as f_20(pos).shape or f_20(pos).cut), select that port directly
        // instead of inserting a DecomposeVector node.
        if (auto nodeOpt = model.getNode(functionResult);
            nodeOpt.has_value() && *nodeOpt != nullptr &&
            (*nodeOpt)->findOutputPort(component) != nullptr)
        {
            s_componentMap[functionResult] = component;
            return functionResult;
        }

        if (component != "x" && component != "y" && component != "z")
        {
            return 0; // Named port does not exist on the node and is not a vector swizzle
        }

        // Create a DecomposeVector node to extract the component
        nodes::NodeBase * decomposeNode = nodes::createNodeFromName("DecomposeVector", model);
        if (!decomposeNode)
        {
            return 0; // Failed to create DecomposeVector node
        }

        // Connect the function result to the DecomposeVector node's input
        std::string functionOutputPort = getOutputPortName(model, functionResult);
        if (!connectNodes(model,
                          functionResult,
                          functionOutputPort,
                          decomposeNode->getId(),
                          nodes::FieldNames::A))
        {
            return 0; // Failed to connect
        }

        // Return the appropriate output port of the DecomposeVector node
        // The DecomposeVector node should have outputs named "x", "y", "z"
        nodes::NodeId decomposeId = decomposeNode->getId();

        // For now, we'll return the DecomposeVector node ID and assume the system
        // will use the correct output port based on the component name
        // Store the component mapping for later use
        s_componentMap[decomposeId] = component;

        return decomposeId;
    }

    nodes::NodeId ExpressionToGraphConverter::parseNestedFunctionCallWithComponentAccess(
      std::string const & expression,
      nodes::Model & model,
      std::map<std::string, nodes::NodeId> const & variableNodes)
    {
        // For nested expressions, we need to recursively parse the sub-expressions
        // that contain function calls with component access

        // We'll use a different strategy: manually parse the expression and build the graph
        return parseComplexExpression(expression, model, variableNodes);
    }

    std::string
    ExpressionToGraphConverter::preprocessComponentAccess(std::string const & expression)
    {
        // This method is no longer needed with the new approach
        return expression;
    }

    nodes::NodeId ExpressionToGraphConverter::parseComplexExpression(
      std::string const & expression,
      nodes::Model & model,
      std::map<std::string, nodes::NodeId> const & variableNodes)
    {
        // Handle complex expressions that contain function calls with component access
        // Strategy: Find function calls with component access and recursively build the graph

        // First, check if this is a simple function call with component access
        if (isFunctionCallWithComponentAccess(expression))
        {
            return parseFunctionCallWithComponentAccess(expression, model, variableNodes);
        }

        // Find function calls with component access using proper parentheses matching
        std::vector<std::tuple<std::string, size_t, size_t>> functionMatches;

        // Look for pattern: identifier(...)\.component
        std::regex pattern(R"([a-zA-Z_][a-zA-Z0-9_]*\s*\()");
        std::sregex_iterator iter(expression.begin(), expression.end(), pattern);
        std::sregex_iterator end;

        for (; iter != end; ++iter)
        {
            const std::smatch & match = *iter;
            size_t start = match.position();
            size_t openParen = start + match.length() - 1;

            // Find the matching closing parenthesis
            int depth = 1;
            size_t closeParen = openParen + 1;
            while (closeParen < expression.length() && depth > 0)
            {
                if (expression[closeParen] == '(')
                {
                    depth++;
                }
                else if (expression[closeParen] == ')')
                {
                    depth--;
                }
                closeParen++;
            }

            if (depth == 0)
            {
                closeParen--; // Point to the actual closing parenthesis

                // Check if followed by .identifier (component x/y/z or named output port)
                if (closeParen + 2 < expression.length() && expression[closeParen + 1] == '.' &&
                    (std::isalpha(static_cast<unsigned char>(expression[closeParen + 2])) ||
                     expression[closeParen + 2] == '_'))
                {
                    size_t compEnd = closeParen + 3;
                    while (compEnd < expression.length() &&
                           (std::isalnum(static_cast<unsigned char>(expression[compEnd])) ||
                            expression[compEnd] == '_'))
                    {
                        ++compEnd;
                    }
                    std::string fullMatch = expression.substr(start, compEnd - start);
                    functionMatches.emplace_back(fullMatch, start, compEnd);
                }
            }
        }

        if (functionMatches.empty())
        {
            // No function calls with component access found, use regular parsing
            return parseAndBuildGraph(expression, model, variableNodes);
        }

        // Drop inner matches that lie completely inside an outer match;
        // parseFunctionCallWithComponentAccess recurses into its arguments.
        std::vector<std::tuple<std::string, size_t, size_t>> topLevelMatches;
        for (size_t i = 0; i < functionMatches.size(); ++i)
        {
            auto const s1 = std::get<1>(functionMatches[i]);
            auto const e1 = std::get<2>(functionMatches[i]);
            bool contained = false;
            for (size_t j = 0; j < functionMatches.size(); ++j)
            {
                if (i == j)
                {
                    continue;
                }
                auto const s2 = std::get<1>(functionMatches[j]);
                auto const e2 = std::get<2>(functionMatches[j]);
                if (s2 <= s1 && e1 <= e2 && (s2 < s1 || e1 < e2))
                {
                    contained = true;
                    break;
                }
            }
            if (!contained)
            {
                topLevelMatches.push_back(functionMatches[i]);
            }
        }

        // Process top-level matches from right to left so string offsets stay valid
        std::string workingExpression = expression;
        std::map<std::string, nodes::NodeId> substitutions;
        int substitutionCounter = 0;

        std::sort(topLevelMatches.begin(),
                  topLevelMatches.end(),
                  [](const auto & a, const auto & b) { return std::get<1>(a) > std::get<1>(b); });

        for (auto & [fullMatch, start, endPos] : topLevelMatches)
        {
            nodes::NodeId compNode =
              parseFunctionCallWithComponentAccess(fullMatch, model, variableNodes);
            if (compNode == 0)
            {
                return 0;
            }

            // Create a unique placeholder
            std::string placeholder = "SUB" + std::to_string(substitutionCounter++);

            // Store the substitution
            substitutions[placeholder] = compNode;

            // Replace the function call with the placeholder in the working expression
            workingExpression.replace(start, endPos - start, placeholder);
        }

        // Now parse the remaining expression with the substitutions
        std::map<std::string, nodes::NodeId> extendedVariableNodes = variableNodes;
        for (auto const & sub : substitutions)
        {
            extendedVariableNodes[sub.first] = sub.second;
        }
        return parseAndBuildGraph(workingExpression, model, extendedVariableNodes);
    }

    namespace
    {
        /// Count how many times each node is referenced as a source by other nodes' parameters.
        std::map<nodes::NodeId, int>
        countFanOut(nodes::Model & model)
        {
            std::map<nodes::NodeId, int> fanOut;
            for (auto it = model.begin(); it != model.end(); ++it)
            {
                for (auto const & [paramName, param] : it->second->parameter())
                {
                    auto const & src = param.getConstSource();
                    if (src.has_value())
                    {
                        fanOut[src->nodeId]++;
                    }
                }
            }
            return fanOut;
        }

        /// Map node type name to the snippet function/operator representation.
        /// Returns empty string for types that need special handling (Begin, End, Constant, etc.).
        struct BinaryOp
        {
            char op;
        };
        struct UnaryFunc
        {
            std::string name;
        };
        struct BinaryFunc
        {
            std::string name;
        };
        struct TernaryFunc
        {
            std::string name;
        };

        std::string nodeTypeToFunctionName(std::string const & nodeType)
        {
            // Unary functions
            if (nodeType == "Sine") return "sin";
            if (nodeType == "Cosine") return "cos";
            if (nodeType == "Tangent") return "tan";
            if (nodeType == "ArcSin") return "asin";
            if (nodeType == "ArcCos") return "acos";
            if (nodeType == "ArcTan") return "atan";
            if (nodeType == "SinH") return "sinh";
            if (nodeType == "CosH") return "cosh";
            if (nodeType == "TanH") return "tanh";
            if (nodeType == "Exp") return "exp";
            if (nodeType == "Log") return "log";
            if (nodeType == "Log2") return "log2";
            if (nodeType == "Log10") return "log10";
            if (nodeType == "Sqrt") return "sqrt";
            if (nodeType == "Abs") return "abs";
            if (nodeType == "Sign") return "sign";
            if (nodeType == "Floor") return "floor";
            if (nodeType == "Ceil") return "ceil";
            if (nodeType == "Round") return "round";
            if (nodeType == "Fract") return "fract";
            if (nodeType == "Length") return "length";
            // Binary functions
            if (nodeType == "Pow") return "pow";
            if (nodeType == "ArcTan2") return "atan2";
            if (nodeType == "Fmod" || nodeType == "Mod") return "mod";
            if (nodeType == "Min") return "min";
            if (nodeType == "Max") return "max";
            // Ternary
            if (nodeType == "Clamp") return "clamp";
            // Quaternary
            if (nodeType == "Select") return "select";
            return {};
        }

        bool isUnaryNodeType(std::string const & nodeType)
        {
            static std::set<std::string> const types = {
              "Sine", "Cosine", "Tangent", "ArcSin", "ArcCos", "ArcTan",
              "SinH", "CosH", "TanH", "Exp", "Log", "Log2", "Log10",
              "Sqrt", "Abs", "Sign", "Floor", "Ceil", "Round", "Fract", "Length"};
            return types.count(nodeType) > 0;
        }

        bool isBinaryOperatorNodeType(std::string const & nodeType)
        {
            return nodeType == "Addition" || nodeType == "Subtraction" ||
                   nodeType == "Multiplication" || nodeType == "Division";
        }

        char binaryOperatorChar(std::string const & nodeType)
        {
            if (nodeType == "Addition") return '+';
            if (nodeType == "Subtraction") return '-';
            if (nodeType == "Multiplication") return '*';
            if (nodeType == "Division") return '/';
            return '?';
        }

        int operatorPrecedence(std::string const & nodeType)
        {
            if (nodeType == "Addition" || nodeType == "Subtraction") return 1;
            if (nodeType == "Multiplication" || nodeType == "Division") return 2;
            return 0;
        }

        /// Get the expression string for the node at the given source,
        /// looking up nodeId and port name from a Source struct.
        /// Returns the variable name if the node was already assigned one,
        /// or recurses to build the inline expression.
        ///
        /// Forward-declared because nodeToExpression and sourceExpression are
        /// mutually recursive: nodeToExpression generates the expression for a
        /// node; sourceExpression follows the input link from a parameter to
        /// reach the source node.
        struct SnippetStatement
        {
            std::string text;
            std::string symbol;
            nodes::NodeId root{};
        };

        std::string nodeToExpression(
          nodes::Model & model,
          nodes::NodeId nodeId,
          std::string const & portName,
          std::map<nodes::NodeId, int> const & fanOut,
          std::map<std::string, std::string> & assignedVars,
          std::vector<SnippetStatement> & statements,
          int & varCounter,
          int parentPrecedence,
          nodes::Assembly * assembly = nullptr);

        /// Get the source expression for a parameter by following its link.
        std::string sourceExpression(
          nodes::Model & model,
          nodes::VariantParameter const & param,
          std::map<nodes::NodeId, int> const & fanOut,
          std::map<std::string, std::string> & assignedVars,
          std::vector<SnippetStatement> & statements,
          int & varCounter,
          int parentPrecedence,
          nodes::Assembly * assembly = nullptr)
        {
            auto const & src = param.getConstSource();
            if (!src.has_value())
            {
                // No link: use the parameter's literal value
                auto val = param.getValue();
                if (auto const * f = std::get_if<float>(&val))
                {
                    return formatFloat(*f);
                }
                return "0";
            }
            return nodeToExpression(
              model, src->nodeId, src->shortName, fanOut, assignedVars, statements,
              varCounter, parentPrecedence, assembly);
        }

        std::string nodeToExpression(
          nodes::Model & model,
          nodes::NodeId nodeId,
          std::string const & portName,
          std::map<nodes::NodeId, int> const & fanOut,
          std::map<std::string, std::string> & assignedVars,
          std::vector<SnippetStatement> & statements,
          int & varCounter,
          int parentPrecedence,
          nodes::Assembly * assembly)
        {
            // Check if we already assigned a variable for this node+port
            // For DecomposeVector, the port name matters (x/y/z produce different values)
            auto nodeOpt = model.getNode(nodeId);
            if (!nodeOpt.has_value())
            {
                return "0";
            }
            nodes::NodeBase * node = nodeOpt.value();
            std::string const nodeType = node->name();

            // For DecomposeVector nodes, include port name in the key
            std::string cacheKey = std::to_string(nodeId);
            if (nodeType == "DecomposeVector" || nodeType == "FunctionCall")
            {
                cacheKey += "." + portName;
            }

            auto assignedIt = assignedVars.find(cacheKey);
            if (assignedIt != assignedVars.end())
            {
                return assignedIt->second;
            }

            // Begin node: return the in_-prefixed argument name.
            // The in_ prefix ensures argument names never collide with output names
            // even when both are identically named in the 3MF function definition.
            if (dynamic_cast<nodes::Begin const *>(node) != nullptr)
            {
                return "in_" + portName;
            }

            // ConstantScalar: return the literal value
            if (nodeType == "ConstantScalar")
            {
                auto const & params = node->parameter();
                auto valIt = params.find(nodes::FieldNames::Value);
                if (valIt != params.end())
                {
                    auto val = valIt->second.getValue();
                    if (auto const * f = std::get_if<float>(&val))
                    {
                        return formatFloat(*f);
                    }
                }
                return "0";
            }

            // DecomposeVector: recurse into its A input and append .component
            if (nodeType == "DecomposeVector")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                if (aIt != params.end())
                {
                    std::string vecExpr = sourceExpression(
                      model, aIt->second, fanOut, assignedVars, statements, varCounter, 100,
                      assembly);
                    std::string expr = vecExpr + "." + portName;

                    assignedVars[cacheKey] = expr;
                    return expr;
                }
                return "0";
            }

            // Build expression for this node
            std::string expr;

            if (isBinaryOperatorNodeType(nodeType))
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                auto bIt = params.find(nodes::FieldNames::B);
                if (aIt == params.end() || bIt == params.end())
                {
                    return "0";
                }

                int myPrec = operatorPrecedence(nodeType);
                std::string left = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, myPrec,
                  assembly);
                std::string right = sourceExpression(
                  model, bIt->second, fanOut, assignedVars, statements, varCounter, myPrec + 1,
                  assembly);

                char op = binaryOperatorChar(nodeType);
                expr = left + " " + op + " " + right;

                if (myPrec < parentPrecedence)
                {
                    expr = "(" + expr + ")";
                }
            }
            else if (isUnaryNodeType(nodeType))
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                if (aIt == params.end())
                {
                    return "0";
                }
                std::string funcName = nodeTypeToFunctionName(nodeType);
                std::string arg = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = funcName + "(" + arg + ")";
            }
            else if (nodeType == "Pow")
            {
                auto const & params = node->parameter();
                auto baseIt = params.find(nodes::FieldNames::Base);
                auto expIt = params.find(nodes::FieldNames::Exponent);
                if (baseIt == params.end() || expIt == params.end())
                {
                    return "0";
                }
                std::string baseExpr = sourceExpression(
                  model, baseIt->second, fanOut, assignedVars, statements, varCounter, 0,
                  assembly);
                std::string expExpr = sourceExpression(
                  model, expIt->second, fanOut, assignedVars, statements, varCounter, 0,
                  assembly);
                expr = "pow(" + baseExpr + ", " + expExpr + ")";
            }
            else if (nodeType == "Select")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                auto bIt = params.find(nodes::FieldNames::B);
                auto cIt = params.find(nodes::FieldNames::C);
                auto dIt = params.find(nodes::FieldNames::D);
                if (aIt == params.end() || bIt == params.end() ||
                    cIt == params.end() || dIt == params.end())
                {
                    return "0";
                }
                std::string a = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string b = sourceExpression(
                  model, bIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string c = sourceExpression(
                  model, cIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string d = sourceExpression(
                  model, dIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "select(" + a + ", " + b + ", " + c + ", " + d + ")";
            }
            else if (nodeType == "Clamp")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                auto minIt = params.find(nodes::FieldNames::Min);
                auto maxIt = params.find(nodes::FieldNames::Max);
                if (aIt == params.end() || minIt == params.end() || maxIt == params.end())
                {
                    return "0";
                }
                std::string a = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string mn = sourceExpression(
                  model, minIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string mx = sourceExpression(
                  model, maxIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "clamp(" + a + ", " + mn + ", " + mx + ")";
            }
            else if (nodeType == "Min" || nodeType == "Max" ||
                     nodeType == "ArcTan2" || nodeType == "Fmod" || nodeType == "Mod")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                auto bIt = params.find(nodes::FieldNames::B);
                if (aIt == params.end() || bIt == params.end())
                {
                    return "0";
                }
                std::string funcName = nodeTypeToFunctionName(nodeType);
                std::string a = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string b = sourceExpression(
                  model, bIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = funcName + "(" + a + ", " + b + ")";
            }
            // T005: ComposeVector → vec3(x, y, z)
            else if (nodeType == "ComposeVector")
            {
                auto const & params = node->parameter();
                auto xIt = params.find(nodes::FieldNames::X);
                auto yIt = params.find(nodes::FieldNames::Y);
                auto zIt = params.find(nodes::FieldNames::Z);
                if (xIt == params.end() || yIt == params.end() || zIt == params.end())
                {
                    return "vec3(0, 0, 0)";
                }
                std::string x = sourceExpression(
                  model, xIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string y = sourceExpression(
                  model, yIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string z = sourceExpression(
                  model, zIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "vec3(" + x + ", " + y + ", " + z + ")";
            }
            // T006: ConstantVector → vec3(x, y, z) with literal values
            else if (nodeType == "ConstantVector")
            {
                auto * constVec = dynamic_cast<nodes::ConstantVector *>(node);
                if (constVec)
                {
                    auto val = constVec->getValue();
                    expr = "vec3(" + formatFloat(val.x) + ", " + formatFloat(val.y) +
                           ", " + formatFloat(val.z) + ")";
                }
                else
                {
                    expr = "vec3(0, 0, 0)";
                }
            }
            // T007: VectorFromScalar → vec3(s)
            else if (nodeType == "VectorFromScalar")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                if (aIt == params.end())
                {
                    return "vec3(0)";
                }
                std::string arg = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "vec3(" + arg + ")";
            }
            // T008: DotProduct → dot(a, b), CrossProduct → cross(a, b)
            else if (nodeType == "DotProduct")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                auto bIt = params.find(nodes::FieldNames::B);
                if (aIt == params.end() || bIt == params.end())
                {
                    return "0";
                }
                std::string a = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string b = sourceExpression(
                  model, bIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "dot(" + a + ", " + b + ")";
            }
            else if (nodeType == "CrossProduct")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                auto bIt = params.find(nodes::FieldNames::B);
                if (aIt == params.end() || bIt == params.end())
                {
                    return "vec3(0, 0, 0)";
                }
                std::string a = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string b = sourceExpression(
                  model, bIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "cross(" + a + ", " + b + ")";
            }
            // T009: ConstantMatrix → mat4(m00, ..., m33) with literal values
            else if (nodeType == "ConstantMatrix")
            {
                auto * constMat = dynamic_cast<nodes::ConstantMatrix *>(node);
                if (constMat)
                {
                    auto mat = constMat->getValue();
                    std::string matStr = "mat4(";
                    for (int i = 0; i < 4; ++i)
                    {
                        for (int j = 0; j < 4; ++j)
                        {
                            if (i > 0 || j > 0)
                            {
                                matStr += ", ";
                            }
                            matStr += formatFloat(mat[i][j]);
                        }
                    }
                    matStr += ")";
                    expr = matStr;
                }
                else
                {
                    expr = "mat4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)";
                }
            }
            // T010: Transpose → transpose(m), Inverse → inverse(m)
            else if (nodeType == "Transpose")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                if (aIt == params.end())
                {
                    return "mat4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)";
                }
                std::string arg = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "transpose(" + arg + ")";
            }
            else if (nodeType == "Inverse")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                if (aIt == params.end())
                {
                    return "mat4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1)";
                }
                std::string arg = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "inverse(" + arg + ")";
            }
            // T011: MatrixVectorMultiplication → matmul(m, v)
            else if (nodeType == "MatrixVectorMultiplication")
            {
                auto const & params = node->parameter();
                auto aIt = params.find(nodes::FieldNames::A);
                auto bIt = params.find(nodes::FieldNames::B);
                if (aIt == params.end() || bIt == params.end())
                {
                    return "vec3(0, 0, 0)";
                }
                std::string m = sourceExpression(
                  model, aIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                std::string v = sourceExpression(
                  model, bIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
                expr = "matmul(" + m + ", " + v + ")";
            }
            // T012: FunctionCall → functionName_id(args...)
            else if (nodeType == "FunctionCall")
            {
                auto * fc = dynamic_cast<nodes::FunctionCall *>(node);
                if (fc)
                {
                    fc->resolveFunctionId();
                    auto funcId = fc->getFunctionId();
                    std::string funcName = "func_" + std::to_string(funcId);
                    if (assembly)
                    {
                        auto refModel = assembly->findModel(funcId);
                        if (refModel)
                        {
                            auto displayName = refModel->getDisplayName();
                            if (displayName.has_value() && !displayName->empty())
                            {
                                funcName = ExpressionToGraphConverter::
                                  generateUniqueFunctionName(*displayName, funcId);
                            }
                        }
                    }
                    std::string args;
                    auto argList = fc->getArguments();
                    bool first = true;
                    for (auto const & [name, paramPtr] : argList)
                    {
                        if (!first)
                        {
                            args += ", ";
                        }
                        first = false;
                        args += sourceExpression(
                          model, *paramPtr, fanOut, assignedVars, statements,
                          varCounter, 0, assembly);
                    }
                    expr = funcName + "(" + args + ")";
                    if (fc->getOutputs().size() > 1 && !portName.empty())
                    {
                        expr += "." + portName;
                    }
                }
                else
                {
                    expr = std::string(ExpressionToGraphConverter::UNSUPPORTED_NODE_MARKER) + " FunctionCall */";
                }
            }
            // T013: FunctionGradient → gradient_functionName_id(pos)
            else if (nodeType == "FunctionGradient")
            {
                auto * fg = dynamic_cast<nodes::FunctionGradient *>(node);
                if (fg)
                {
                    fg->resolveFunctionId();
                    auto funcId = fg->getFunctionId();
                    std::string funcName = "func_" + std::to_string(funcId);
                    if (assembly)
                    {
                        auto refModel = assembly->findModel(funcId);
                        if (refModel)
                        {
                            auto displayName = refModel->getDisplayName();
                            if (displayName.has_value() && !displayName->empty())
                            {
                                funcName = ExpressionToGraphConverter::
                                  generateUniqueFunctionName(*displayName, funcId);
                            }
                        }
                    }
                    expr = "gradient_" + funcName + "(pos)";
                }
                else
                {
                    expr = std::string(ExpressionToGraphConverter::UNSUPPORTED_NODE_MARKER) + " FunctionGradient */";
                }
            }
            // T014: Resource-backed SDF nodes
            else if (nodeType == "SignedDistanceToMesh")
            {
                auto resId = extractLinkedResourceId(*node, nodes::FieldNames::Mesh, model);
                expr = "sdfMesh_" + std::to_string(resId) + "(pos)";
            }
            else if (nodeType == "UnsignedDistanceToMesh")
            {
                auto resId = extractLinkedResourceId(*node, nodes::FieldNames::Mesh, model);
                expr = "udfMesh_" + std::to_string(resId) + "(pos)";
            }
            else if (nodeType == "SignedDistanceToBeamLattice")
            {
                auto resId =
                  extractLinkedResourceId(*node, nodes::FieldNames::BeamLattice, model);
                expr = "sdfBeamLattice_" + std::to_string(resId) + "(pos)";
            }
            // T015: ImageSampler → sampleImage3D_id(pos)
            else if (nodeType == "ImageSampler")
            {
                auto resId =
                  extractLinkedResourceId(*node, nodes::FieldNames::ResourceId, model);
                expr = "sampleImage3D_" + std::to_string(resId) + "(pos)";
            }
            // T016: Transformation → transform(pos, matrix)
            else if (nodeType == "Transformation")
            {
                auto const & params = node->parameter();
                auto posIt = params.find(nodes::FieldNames::Pos);
                auto matIt = params.find(nodes::FieldNames::Transformation);
                if (posIt == params.end() || matIt == params.end())
                {
                    return "pos";
                }
                std::string posArg = sourceExpression(
                  model, posIt->second, fanOut, assignedVars, statements, varCounter, 0,
                  assembly);
                std::string matArg = sourceExpression(
                  model, matIt->second, fanOut, assignedVars, statements, varCounter, 0,
                  assembly);
                expr = "transform(" + posArg + ", " + matArg + ")";
            }
            // T016: NormalizeDistanceField → normalizeSDF(functionName_id, pos)
            else if (nodeType == "NormalizeDistanceField")
            {
                auto * ndf = dynamic_cast<nodes::NormalizeDistanceField *>(node);
                if (ndf)
                {
                    ndf->resolveFunctionId();
                    auto funcId = ndf->getFunctionId();
                    std::string funcName = "func_" + std::to_string(funcId);
                    if (assembly)
                    {
                        auto refModel = assembly->findModel(funcId);
                        if (refModel)
                        {
                            auto displayName = refModel->getDisplayName();
                            if (displayName.has_value() && !displayName->empty())
                            {
                                funcName = ExpressionToGraphConverter::
                                  generateUniqueFunctionName(*displayName, funcId);
                            }
                        }
                    }
                    expr = "normalizeSDF(" + funcName + ", pos)";
                }
                else
                {
                    expr = std::string(ExpressionToGraphConverter::UNSUPPORTED_NODE_MARKER) + " NormalizeDistanceField */";
                }
            }
            // Resource node: should not appear as an expression target, skip
            else if (nodeType == "Resource")
            {
                auto const & params = node->parameter();
                auto resIt = params.find(nodes::FieldNames::ResourceId);
                if (resIt != params.end())
                {
                    auto val = resIt->second.getValue();
                    if (auto const * rid = std::get_if<nodes::ResourceId>(&val))
                    {
                        return std::to_string(*rid);
                    }
                }
                return "0";
            }
            else
            {
                // Unknown node type: use a placeholder
                expr = std::string(ExpressionToGraphConverter::UNSUPPORTED_NODE_MARKER) + " " + nodeType + " */";
            }

            // If this node has fan-out > 1, assign it to a variable for reuse
            auto fanIt = fanOut.find(nodeId);
            int fanOutCount = (fanIt != fanOut.end()) ? fanIt->second : 0;
            if (fanOutCount > 1)
            {
                std::string varName = "v" + std::to_string(varCounter++);
                statements.push_back({"float " + varName + " = " + expr, varName, nodeId});
                assignedVars[cacheKey] = varName;
                return varName;
            }

            assignedVars[cacheKey] = expr;
            return expr;
        }
    } // anonymous namespace

    std::string ExpressionToGraphConverter::convertGraphToSnippet(
      nodes::Model & model,
      std::vector<FunctionArgument> const & arguments,
      FunctionOutput const & output,
      nodes::Assembly * assembly)
    {
        return convertGraphToSnippet(model, arguments, std::vector<FunctionOutput>{output}, assembly);
    }

    std::string ExpressionToGraphConverter::convertGraphToSnippet(
      nodes::Model & model,
      std::vector<FunctionArgument> const & arguments,
      std::vector<FunctionOutput> const & outputs,
      nodes::Assembly * assembly,
      GeneratedSnippetMap * sourceMap)
    {
        if (sourceMap)
        {
            sourceMap->clear();
        }
        nodes::End * endNode = model.getEndNode();
        if (!endNode)
        {
            return {};
        }

        auto fanOut = countFanOut(model);

        std::map<std::string, std::string> assignedVars;
        std::vector<SnippetStatement> statements;
        int varCounter = 0;

        auto const & endParams = endNode->parameter();

        // Collect the set of connected End-node parameters to emit.
        // If the caller supplied explicit outputs, use those names (in order).
        // Otherwise fall back to auto-detecting the first connected parameter.
        struct OutputEntry
        {
            std::string paramName;
        };
        std::vector<OutputEntry> connectedOutputs;

        if (outputs.size() > 1)
        {
            // Multi-output: use the caller-supplied names
            for (auto const & out : outputs)
            {
                auto it = endParams.find(out.name);
                if (it != endParams.end() && it->second.getConstSource().has_value())
                {
                    connectedOutputs.push_back({out.name});
                }
            }
        }

        if (connectedOutputs.empty())
        {
            // Single-output or fallback: find the best matching parameter
            std::string outputParamName;
            if (!outputs.empty())
            {
                outputParamName = outputs.front().name;
            }

            if (outputParamName.empty() || endParams.find(outputParamName) == endParams.end())
            {
                outputParamName.clear();
                for (auto const & [name, param] : endParams)
                {
                    if (param.getConstSource().has_value())
                    {
                        outputParamName = name;
                        break;
                    }
                }
            }

            if (outputParamName.empty())
            {
                return {};
            }
            connectedOutputs.push_back({outputParamName});
        }

        // Generate expressions for each output, sharing the variable namespace.
        std::vector<SnippetStatement> outputExprs;
        for (auto const & entry : connectedOutputs)
        {
            auto paramIt = endParams.find(entry.paramName);
            if (paramIt == endParams.end())
            {
                continue;
            }
            std::string expr = sourceExpression(
              model, paramIt->second, fanOut, assignedVars, statements, varCounter, 0, assembly);
            auto const & source = paramIt->second.getConstSource();
            outputExprs.push_back({std::move(expr), entry.paramName, source ? source->nodeId : 0});
        }

        if (outputExprs.empty())
        {
            return {};
        }

        std::string snippet;
        std::set<nodes::NodeId> namedRoots;
        if (sourceMap)
        {
            for (auto const & stmt : statements)
            {
                namedRoots.insert(stmt.root);
            }
        }
        std::size_t line = 1;
        auto const append = [&](std::string const & text, SnippetStatement const & stmt, bool const named)
        {
            if (sourceMap && stmt.root != 0 && text.find(UNSUPPORTED_NODE_MARKER) == std::string::npos)
            {
                std::vector<nodes::NodeId> pending;
                if (named || !namedRoots.contains(stmt.root))
                {
                    pending.push_back(stmt.root);
                }
                while (!pending.empty())
                {
                    auto const id = pending.back();
                    pending.pop_back();
                    if (!sourceMap->try_emplace(id, GeneratedSnippetSpan{line, stmt.symbol, text}).second)
                    {
                        continue;
                    }
                    auto const node = model.getNode(id);
                    if (node)
                    {
                        for (auto const & [name, parameter] : (*node)->constParameter())
                        {
                            auto const & source = parameter.getConstSource();
                            if (source && !namedRoots.contains(source->nodeId))
                            {
                                pending.push_back(source->nodeId);
                            }
                        }
                    }
                }
            }
            snippet += text;
            line += static_cast<std::size_t>(std::ranges::count(text, '\n'));
        };
        for (auto const & stmt : statements)
        {
            append(stmt.text + ";\n", stmt, true);
        }

        if (outputExprs.size() == 1)
        {
            // Single output: use return statement (backward compatible)
            auto const & output = outputExprs.front();
            append("return " + output.text + ";", output, false);
        }
        else
        {
            // Multiple outputs: use named assignments
            bool first = true;
            for (auto const & output : outputExprs)
            {
                if (!first)
                {
                    snippet += "\n";
                    ++line;
                }
                first = false;
                append(output.symbol + " = " + output.text + ";", output, false);
            }
        }

        return snippet;
    }

    std::string ExpressionToGraphConverter::convertProgramToSnippet(nodes::Assembly & assembly)
    {
        auto & functions = assembly.getFunctions();
        if (functions.empty())
        {
            return {};
        }

        auto const assemblyModelId = assembly.getAssemblyModelId();

        // Graph-based cycle check: scan FunctionCall/FunctionGradient/NormalizeDistanceField
        // nodes to detect structural cycles regardless of whether ports are wired.
        // This must run before snippet generation so that circular dependencies in the
        // raw graph are caught early and reported as runtime errors.
        {
            std::map<nodes::ResourceId, std::set<nodes::ResourceId>> graphDeps;
            // First pass: register all function IDs
            for (auto const & [id, model] : functions)
                if (id != assemblyModelId)
                    graphDeps[id] = {};
            // Second pass: populate edges
            for (auto const & [id, model] : functions)
            {
                if (id == assemblyModelId)
                    continue;
                for (auto const & [nodeId, nodePtr] : *model)
                {
                    nodes::ResourceId calledId = 0;
                    if (auto * fc = dynamic_cast<nodes::FunctionCall *>(nodePtr.get()))
                    {
                        fc->resolveFunctionId();
                        calledId = fc->getFunctionId();
                    }
                    else if (auto * fg = dynamic_cast<nodes::FunctionGradient *>(nodePtr.get()))
                    {
                        fg->resolveFunctionId();
                        calledId = fg->getFunctionId();
                    }
                    else if (auto * ndf =
                               dynamic_cast<nodes::NormalizeDistanceField *>(nodePtr.get()))
                    {
                        ndf->resolveFunctionId();
                        calledId = ndf->getFunctionId();
                    }
                    if (calledId != 0 && calledId != id && graphDeps.count(calledId) > 0)
                        graphDeps[id].insert(calledId);
                }
            }
            // Kahn's algorithm for cycle detection on graph-based deps
            std::map<nodes::ResourceId, int> inDegree;
            std::map<nodes::ResourceId, std::vector<nodes::ResourceId>> dependedByGraph;
            for (auto const & [id, depSet] : graphDeps)
            {
                inDegree[id] = static_cast<int>(depSet.size());
                for (auto dep : depSet)
                    dependedByGraph[dep].push_back(id);
            }
            std::set<nodes::ResourceId> readySet;
            for (auto const & [id, cnt] : inDegree)
                if (cnt == 0)
                    readySet.insert(id);
            std::vector<nodes::ResourceId> sortedGraph;
            while (!readySet.empty())
            {
                auto cur = *readySet.begin();
                readySet.erase(readySet.begin());
                sortedGraph.push_back(cur);
                for (auto dependentId : dependedByGraph[cur])
                    if (--inDegree[dependentId] == 0)
                        readySet.insert(dependentId);
            }
            if (sortedGraph.size() != graphDeps.size())
            {
                std::string cycleInfo;
                for (auto const & [id, cnt] : inDegree)
                {
                    if (cnt > 0)
                    {
                        auto const & model = functions.at(id);
                        auto displayName =
                          model->getDisplayName().value_or(model->getModelName());
                        auto uniqueName = generateUniqueFunctionName(displayName, id);
                        if (!cycleInfo.empty())
                            cycleInfo += " -> ";
                        cycleInfo += uniqueName;
                    }
                }
                throw std::runtime_error(
                  "Circular function call dependency detected: " + cycleInfo);
            }
        }

        // Pre-generate snippets for all functions.
        // Building the dependency graph from the emitted snippet text (rather than from the
        // raw graph node structure) keeps the topological order self-consistent across
        // round-trips: a function whose snippet is "return 0;" has no snippet-visible
        // dependents regardless of what its original graph contained. This prevents the
        // ordering instability that occurs when graph-level information (e.g. FunctionCall
        // nodes inside unsupported multi-output functions) is not reflected in the snippet.
        struct FuncSnippetInfo
        {
            std::vector<FunctionOutput> outputs;
            std::string snippet;
        };
        std::map<nodes::ResourceId, FuncSnippetInfo> snippetCache;

        for (auto const & [id, model] : functions)
        {
            if (id == assemblyModelId)
                continue;

            FuncSnippetInfo info;
            if (auto * endNode = model->getEndNode())
            {
                for (auto const & [name, param] : endNode->parameter())
                {
                    if (param.getConstSource().has_value())
                    {
                        FunctionOutput out;
                        out.name = name;
                        out.type =
                          (param.getTypeIndex() == std::type_index(typeid(nodes::float3)))
                            ? ArgumentType::Vector
                          : (param.getTypeIndex() == nodes::ParameterTypeIndex::Matrix4)
                            ? ArgumentType::Matrix
                            : ArgumentType::Scalar;
                        info.outputs.push_back(out);
                    }
                }
            }
            if (info.outputs.empty())
                info.outputs.push_back(FunctionOutput::defaultOutput());

            info.snippet = convertGraphToSnippet(*model, {}, info.outputs, &assembly);
            if (info.snippet.empty())
                info.snippet = "return 0;";

            snippetCache[id] = std::move(info);
        }

        // Build dependency graph from snippet text.
        // Matches emitted function-call tokens of the form: identifier_digits(
        std::map<nodes::ResourceId, std::set<nodes::ResourceId>> deps;
        static std::regex const funcCallRegex(R"(\b[a-zA-Z_]\w*_(\d+)\()");

        for (auto const & [id, info] : snippetCache)
        {
            deps[id] = {};
            // Functions with unsupported nodes produce no representable calls — skip dep scan.
            if (info.snippet.find(UNSUPPORTED_NODE_MARKER) != std::string::npos)
                continue;
            auto begin =
              std::sregex_iterator(info.snippet.begin(), info.snippet.end(), funcCallRegex);
            auto const end = std::sregex_iterator();
            for (auto it = begin; it != end; ++it)
            {
                auto calledId =
                  static_cast<nodes::ResourceId>(std::stoul((*it)[1].str()));
                if (calledId != id && calledId != assemblyModelId &&
                    snippetCache.count(calledId) > 0)
                {
                    deps[id].insert(calledId);
                }
            }
        }

        // Topological sort: callees before callers.
        // deps[fn] = set of functions that fn calls (depends on).
        // dependencyCount[fn] = how many unprocessed deps fn has.
        // dependedBy[fn] = list of functions that depend on fn.

        std::map<nodes::ResourceId, int> dependencyCount; // how many deps each fn has
        std::map<nodes::ResourceId, std::vector<nodes::ResourceId>>
          dependedBy; // fn -> list of fns that depend on fn

        for (auto const & [id, info] : snippetCache)
        {
            dependencyCount[id] = static_cast<int>(deps[id].size());
            for (auto calledId : deps[id])
            {
                dependedBy[calledId].push_back(id);
            }
        }

        // Use a sorted set so that among functions at the same dependency level,
        // the one with the smallest ID is always processed first (deterministic ordering).
        std::set<nodes::ResourceId> ready;
        for (auto const & [id, count] : dependencyCount)
        {
            if (count == 0)
            {
                ready.insert(id);
            }
        }

        std::vector<nodes::ResourceId> sorted;
        while (!ready.empty())
        {
            auto current = *ready.begin();
            ready.erase(ready.begin());
            sorted.push_back(current);

            for (auto dependentId : dependedBy[current])
            {
                if (--dependencyCount[dependentId] == 0)
                {
                    ready.insert(dependentId);
                }
            }
        }

        if (sorted.size() != dependencyCount.size())
        {
            // Find cycle for error message
            std::string cycleInfo;
            for (auto const & [id, count] : dependencyCount)
            {
                if (count > 0)
                {
                    auto const & model = functions.at(id);
                    auto displayName = model->getDisplayName().value_or(model->getModelName());
                    auto uniqueName = generateUniqueFunctionName(displayName, id);
                    if (!cycleInfo.empty())
                    {
                        cycleInfo += " -> ";
                    }
                    cycleInfo += uniqueName;
                }
            }
            throw std::runtime_error(
              "Circular function call dependency detected: " + cycleInfo);
        }

        // Generate output for each function in sorted order
        std::string result;
        for (auto funcId : sorted)
        {
            auto & model = functions.at(funcId);
            auto displayName = model->getDisplayName().value_or(model->getModelName());
            auto uniqueName = generateUniqueFunctionName(displayName, funcId);

            // Use the pre-generated snippet and outputs from the cache
            auto const & cached = snippetCache.at(funcId);
            auto const & funcOutputs = cached.outputs;
            auto snip = cached.snippet;

            // Skip functions with unsupported nodes — they cannot roundtrip
            if (snip.find(UNSUPPORTED_NODE_MARKER) != std::string::npos)
            {
                continue;
            }

            // Build function signature from Begin node arguments (sorted by definition order)
            std::string signature = "(";
            auto * beginNode = model->getBeginNode();
            if (beginNode)
            {
                bool first = true;
                for (auto const & [name, paramPtr] : beginNode->getArguments())
                {
                    if (!first)
                    {
                        signature += ", ";
                    }
                    first = false;
                    if (paramPtr->getTypeIndex() == std::type_index(typeid(nodes::float3)))
                    {
                        signature += "vec3 " + name;
                    }
                    else if (paramPtr->getTypeIndex() == nodes::ParameterTypeIndex::Matrix4)
                    {
                        signature += "mat4 " + name;
                    }
                    else
                    {
                        signature += "float " + name;
                    }
                }
            }
            if (signature == "(")
            {
                signature = "(vec3 pos";
            }
            signature += ")";

            // Indent the snippet body
            std::string indentedBody;
            std::istringstream stream(snip);
            std::string line;
            while (std::getline(stream, line))
            {
                indentedBody += "  " + line + "\n";
            }

            if (!result.empty())
            {
                result += "\n";
            }
            result += "// Function: " + displayName + " (ID: " + std::to_string(funcId) + ")\n";
            std::string returnType;
            if (funcOutputs.size() == 1)
            {
                auto const frontType = funcOutputs.front().type;
                returnType = (frontType == ArgumentType::Vector)  ? "vec3"
                           : (frontType == ArgumentType::Matrix) ? "mat4"
                                                                  : "float";
            }
            else
            {
                // Multi-output: (float shape, vec3 color)
                returnType = "(";
                bool first = true;
                for (auto const & out : funcOutputs)
                {
                    if (!first)
                    {
                        returnType += ", ";
                    }
                    first = false;
                    returnType += (out.type == ArgumentType::Vector   ? "vec3 "
                                 : out.type == ArgumentType::Matrix ? "mat4 "
                                                                     : "float ")
                                + out.name;
                }
                returnType += ")";
            }
            result += returnType + " " + uniqueName + signature + " {\n";
            result += indentedBody;
            result += "}\n";
        }

        return result;
    }

    std::string ExpressionToGraphConverter::annotateRootFunctions(
      std::string const & snippet,
      std::set<nodes::ResourceId> const & rootFunctionIds)
    {
        if (rootFunctionIds.empty())
        {
            return snippet;
        }

        std::string result = snippet;
        for (auto rootId : rootFunctionIds)
        {
            auto marker = "(ID: " + std::to_string(rootId) + ")";
            auto pos = result.find(marker);
            if (pos != std::string::npos)
            {
                auto insertPos = pos + marker.size();
                result.insert(insertPos, " [root]");
            }
        }
        return result;
    }

    void ExpressionToGraphConverter::setProgramSnippet(std::string const & program,
                                                       nodes::Assembly & assembly,
                                                       ExpressionParser & parser)
    {
        ProgramSnippetApplier::applyOrThrow(program, assembly, parser);
    }

} // namespace gladius
