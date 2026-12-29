#include "DesignToolsInternal.h"

#include "AgentToolOutput.h"
#include "Renderability.h"
#include "MainComposition.h"
#include "../Document.h"
#include "../EventLogger.h"
#include "../ExpressionParser.h"
#include "../ExpressionToGraphConverter.h"
#include "../ProgramSnippetApplier.h"
#include "../agent/Conversation.h"
#include "../io/3mf/SceneWiringHelpers.h"
#include "../io/3mf/VolumetricScaffold.h"
#include "../nodes/Assembly.h"
#include "../nodes/FunctionDeduplicator.h"
#include "../nodes/GraphOptimizer.h"
#include "../nodes/IssueList.h"
#include "../nodes/ModelUtils.h"
#include "../nodes/Validator.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <typeindex>
#include <vector>

namespace gladius::design::detail
{
    namespace
    {
        /// @brief Snippet type name of a parameter, matching the program listing syntax
        std::string parameterTypeName(std::type_index const & type)
        {
            if (type == nodes::ParameterTypeIndex::Float3)
            {
                return "vec3";
            }
            if (type == nodes::ParameterTypeIndex::Matrix4)
            {
                return "mat4";
            }
            if (type == nodes::ParameterTypeIndex::Int)
            {
                return "int";
            }
            if (type == nodes::ParameterTypeIndex::String)
            {
                return "string";
            }
            return "float";
        }
    } // namespace

    /// @brief Callable signature, e.g. box(dim: vec3, pos: vec3) -> float
    /// @details A listing that only shows names forces the model to re-read the program to
    ///          learn what a function takes, so it re-implements primitives it already has.
    std::string functionSignature(nodes::Model & model)
    {
        std::string signature = model.getDisplayName().value_or("function") + "(";
        bool first = true;
        if (auto * beginNode = model.getBeginNode(); beginNode != nullptr)
        {
            for (auto const & [paramName, param] : beginNode->constParameter())
            {
                if (!first)
                {
                    signature += ", ";
                }
                first = false;
                signature += paramName + ": " + parameterTypeName(param.getTypeIndex());
            }
        }
        signature += ") -> ";
        bool firstOutput = true;
        if (auto * endNode = model.getEndNode(); endNode != nullptr)
        {
            auto const & endParams = endNode->constParameter();
            for (auto const & [paramName, param] : endParams)
            {
                if (!firstOutput)
                {
                    signature += ", ";
                }
                firstOutput = false;
                if (endParams.size() > 1)
                {
                    signature += paramName + ": ";
                }
                signature += parameterTypeName(param.getTypeIndex());
            }
        }
        if (firstOutput)
        {
            signature += "void";
        }
        return signature;
    }

    std::vector<std::pair<std::string, std::string>> functionOutputs(nodes::Model & model)
    {
        std::vector<std::pair<std::string, std::string>> outputs;
        if (auto * endNode = model.getEndNode(); endNode != nullptr)
        {
            for (auto const & [paramName, param] : endNode->constParameter())
            {
                outputs.emplace_back(paramName, parameterTypeName(param.getTypeIndex()));
            }
        }
        return outputs;
    }

    namespace
    {
        /// @brief Idempotency outcome of a snippet application, ready to merge into a tool result
        nlohmann::json applyReportExtras(ProgramSnippetApplyReport const & report)
        {
            nlohmann::json extras = nlohmann::json::object();
            if (!report.unchanged.empty())
            {
                nlohmann::json unchanged = nlohmann::json::array();
                for (auto const & entry : report.unchanged)
                {
                    unchanged.push_back(
                      {{"name", entry.displayName}, {"id", entry.resourceId}});
                }
                extras["unchangedFunctions"] = std::move(unchanged);
            }
            if (!report.hints.empty())
            {
                extras["hints"] = report.hints;
            }
            return extras;
        }

        /// @brief True when @p text contains a multi-component swizzle such as `.xy` or `.rgb`.
        /// @details The snippet expression language only supports single-component access
        ///          (.x, .y, .z); multi-component forms are the most common GLSL-ism the parser
        ///          rejects, so they get a targeted hint instead of a generic one.
        bool hasMultiComponentSwizzle(std::string const & text)
        {
            for (std::size_t i = 0; i < text.size(); ++i)
            {
                if (text[i] != '.')
                {
                    continue;
                }
                std::size_t count = 0;
                std::size_t j = i + 1;
                while (j < text.size()
                       && (std::strchr("xyzw", text[j]) != nullptr
                           || std::strchr("rgb", text[j]) != nullptr))
                {
                    ++count;
                    ++j;
                }
                if (count >= 2)
                {
                    return true;
                }
            }
            return false;
        }

        /// @brief True when a failed statement is a variable declaration the parser rejected:
        ///        either several variables in one statement (`vec3 a, b = ...`) or a bare
        ///        declaration without an initializer (`vec3 a;`).
        bool hasRejectedDeclaration(std::string const & message)
        {
            std::size_t const quote = message.find('\'');
            if (quote == std::string::npos)
            {
                return false;
            }
            std::size_t const close = message.find('\'', quote + 1);
            if (close == std::string::npos)
            {
                return false;
            }
            std::string const stmt = message.substr(quote + 1, close - quote - 1);
            for (std::string const & type : {"float ", "vec3 ", "mat4 "})
            {
                if (stmt.rfind(type, 0) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        /// @brief True when a failed statement is a tuple-destructuring assignment such as
        ///        `(vec3 a, vec3 b) = f(...)`, which the snippet language does not support.
        bool isTupleAssignment(std::string const & message)
        {
            std::size_t const quote = message.find('\'');
            if (quote == std::string::npos)
            {
                return false;
            }
            std::size_t const close = message.find('\'', quote + 1);
            if (close == std::string::npos)
            {
                return false;
            }
            std::string const stmt = message.substr(quote + 1, close - quote - 1);
            if (stmt.rfind('(', 0) != 0)
            {
                return false;
            }
            std::size_t const parenClose = stmt.find(')');
            if (parenClose == std::string::npos || stmt.find(',', 1) >= parenClose)
            {
                return false;
            }
            std::size_t pos = parenClose + 1;
            while (pos < stmt.size() && (stmt[pos] == ' ' || stmt[pos] == '\t'))
            {
                ++pos;
            }
            return pos < stmt.size() && stmt[pos] == '=';
        }

        /// @brief Builds an actionable failure response from ProgramSnippetApplier::apply()
        nlohmann::json buildSnippetFailureResponse(ProgramSnippetApplyReport const & report,
                                                   std::string const & scopeError)
        {
            constexpr std::size_t MAX_REPORTED_FAILURES = 10;
            constexpr std::size_t MAX_MESSAGE_CHARS = 300;
            nlohmann::json errs = nlohmann::json::array();
            bool hasUnqualified = false;
            bool hasArityOrParse = false;
            bool hasMinMaxArity = false;
            bool hasDangling = false;
            bool hasMultiDecl = false;
            bool hasSwizzle = false;
            bool hasVectorCast = false;
            bool hasTupleAssign = false;
            bool hasTupleReturn = false;
            for (auto const & f : report.failed)
            {
                if (errs.size() < MAX_REPORTED_FAILURES)
                {
                    std::string message = f.message;
                    if (message.size() > MAX_MESSAGE_CHARS)
                    {
                        message = message.substr(0, MAX_MESSAGE_CHARS) + "...";
                    }
                    errs.push_back(
                      {{"name", f.displayName}, {"id", f.resourceId}, {"message", std::move(message)}});
                }
                if (f.message.find("must be qualified as") != std::string::npos)
                {
                    hasUnqualified = true;
                }
                if ((f.message.find("min") != std::string::npos
                     || f.message.find("max") != std::string::npos)
                    && f.message.find("expects ") != std::string::npos)
                {
                    hasMinMaxArity = true;
                }
                if (f.message.find("expects ") != std::string::npos
                    || f.message.find("Failed to parse") != std::string::npos
                    || f.message.find("Unsupported function") != std::string::npos
                    || f.message.find("Unrecognized") != std::string::npos)
                {
                    hasArityOrParse = true;
                }
                if (f.message.find("not found") != std::string::npos
                    || f.message.find("Dangling") != std::string::npos)
                {
                    hasDangling = true;
                }
                if (f.message.find("Unrecognized statement") != std::string::npos
                    && isTupleAssignment(f.message))
                {
                    hasTupleAssign = true;
                }
                if (f.message.find("Failed to parse return expression") != std::string::npos)
                {
                    hasTupleReturn = true;
                }
                if (f.message.find("Unrecognized statement") != std::string::npos
                    && hasRejectedDeclaration(f.message))
                {
                    hasMultiDecl = true;
                }
                if (f.message.find("Failed to parse") != std::string::npos
                    && hasMultiComponentSwizzle(f.message))
                {
                    hasSwizzle = true;
                }
                if (f.message.find("Unsupported function '") != std::string::npos
                    && (f.message.find("'vec2'") != std::string::npos
                        || f.message.find("'vec4'") != std::string::npos
                        || f.message.find("'int'") != std::string::npos
                        || f.message.find("'bool'") != std::string::npos
                        || f.message.find("'double'") != std::string::npos))
                {
                    hasVectorCast = true;
                }
            }

            std::string hint = "Nothing was applied: fix the reported syntax first. ";
            if (hasUnqualified)
            {
                hint += "Use the id-qualified name (<name>_<id>) when calling another function. ";
            }
            if (hasMultiDecl)
            {
                hint += "Declare exactly one variable per statement with an initializer; never "
                        "`vec3 a, b = ...;` and never a bare `vec3 a;`. ";
            }
            if (hasTupleAssign || hasTupleReturn)
            {
                hint += "There is no tuple assignment like `(vec3 a, float b) = f(...)` and no "
                        "tuple return `return (a, b);`. Read each output with "
                        "`float d = f_18(pos).shape;` and `vec3 c = f_18(pos).color;`. ";
            }
            if (hasMinMaxArity)
            {
                hint += "min/max take exactly 2 arguments; nest them, e.g. min(min(a, b), c). ";
            }
            if (hasVectorCast)
            {
                hint += "Only float, vec3 and mat4 exist - no vec2, vec4, int or bool: use "
                        "vec3(x, y, z) and .x/.y/.z. ";
            }
            if (hasSwizzle)
            {
                hint += "Swizzles are single-component only: use v.x and v.y. ";
            }
            if (hasArityOrParse)
            {
                hint += "One declaration per statement; float/vec3/mat4 only; no if/for; use "
                        "min/max/clamp/select in expressions. ";
            }
            if (hasDangling)
            {
                hint += "Reference only functions that exist or are defined earlier in the same "
                        "snippet. ";
            }
            if (!hasUnqualified && !hasArityOrParse && !hasDangling)
            {
                hint += "Prefix every function with `// Function: <name> (ID: <n>)` and connect "
                        "every parameter.";
            }
            if (!scopeError.empty())
            {
                hint += " Also: " + scopeError;
            }

            std::string errorText = report.failed.front().message;
            if (!report.failed.front().displayName.empty())
            {
                errorText = report.failed.front().displayName + " (ID "
                            + std::to_string(report.failed.front().resourceId) + "): "
                            + errorText;
            }
            nlohmann::json res = {{"success", false},
                                  {"error", std::move(errorText)},
                                  {"failed", std::move(errs)},
                                  {"failedCount", report.failed.size()},
                                  {"hint", std::move(hint)}};
            if (report.failed.size() > MAX_REPORTED_FAILURES)
            {
                res["omittedFailedCount"] = report.failed.size() - MAX_REPORTED_FAILURES;
            }
            if (!scopeError.empty())
            {
                res["scopeError"] = scopeError;
            }
            return res;
        }
        /// @brief Resource id the level set currently renders, 0 when unknown.
        ResourceId currentRootFunctionId(DesignToolContext const & ctx)
        {
            if (ctx.document == nullptr)
            {
                return 0;
            }
            auto const model = ctx.document->get3mfModel();
            if (!model)
            {
                return 0;
            }
            return findRootFunctionId(model);
        }

        /// @brief Merges duplicate functions owned by the component scope.
        /// @details Keeps the newest id of each structurally identical group, rewires all callers
        ///          and drops the removed ids from the scope's ownership list. Empty when the run
        ///          is not scoped or nothing was merged.
        nlohmann::json deduplicateScopedFunctions(DesignToolContext & ctx, nodes::Assembly & assembly)
        {
            nlohmann::json extras = nlohmann::json::object();
            if (!ctx.componentScope.has_value())
            {
                return extras;
            }
            auto const result = nodes::FunctionDeduplicator::deduplicate(
              assembly, ctx.componentScope->namespacePrefix, {currentRootFunctionId(ctx)});
            if (result.groups.empty())
            {
                return extras;
            }
            auto & owned = ctx.componentScope->ownedFunctionIds;
            nlohmann::json merged = nlohmann::json::array();
            for (auto const & group : result.groups)
            {
                nlohmann::json removedIds = nlohmann::json::array();
                for (auto const member : group.members)
                {
                    if (member == group.canonical)
                    {
                        continue;
                    }
                    removedIds.push_back(member);
                    owned.erase(std::remove(owned.begin(), owned.end(), member), owned.end());
                }
                if (std::find(owned.begin(), owned.end(), group.canonical) == owned.end())
                {
                    owned.push_back(group.canonical);
                }
                merged.push_back({{"keptId", group.canonical},
                                  {"removedIds", std::move(removedIds)}});
            }
            extras["deduplicatedFunctions"] = std::move(merged);
            extras["deduplicatedReferences"] = result.updatedReferences;
            return extras;
        }

        /// @brief Outcome of applying one snippet to the live assembly
        struct AtomicSnippetApply
        {
            bool ok = false;
            /// @brief Complete tool response when ok is false
            nlohmann::json failure = nlohmann::json::object();
            std::size_t appliedCount = 0;
            std::vector<std::string> appliedNames;
            nlohmann::json functions = nlohmann::json::array();
            nlohmann::json extras = nlohmann::json::object();
            /// @brief Listing of the candidate program, only computed when a caller needs it
            std::string normalizedSnippet;
            /// @brief Validation errors that existed before this edit
            std::size_t preExistingValidationErrorCount = 0;
        };

        /**
         * @brief Applies a snippet and validates the candidate before anything is published
         * @details The assembly is snapshotted first. A parse, scope, sync or validation error
         *          restores the snapshot, so a failed call is indistinguishable from never having
         *          run: no duplicate functions, no invalid revision, no stale render state.
         *          Validation is delta-scoped: errors that existed before the edit and are still
         *          present elsewhere do not block an unrelated component's edit, while any new
         *          error introduced by the candidate still rolls it back.
         * @param inScope False when the naming check failed; the snippet is then parsed against a
         *        throwaway copy so real syntax errors are still reported
         * @param retryQualifiedCalls Retry once with mechanically qualified cross-function calls
         * @param trackOwnedFunctionIds Record applied ids in the component scope
         * @param computeNormalizedSnippet Fill result.normalizedSnippet from the candidate
         */
        AtomicSnippetApply applySnippetAtomically(DesignToolContext & ctx,
                                                  std::string const & snippet,
                                                  bool inScope,
                                                  std::string const & scopeError,
                                                  bool retryQualifiedCalls,
                                                  bool trackOwnedFunctionIds,
                                                  bool computeNormalizedSnippet = false)
        {
            AtomicSnippetApply result;
            auto const token = ctx.document->waitForAssemblyToken();
            auto assembly = ctx.document->getAssembly();
            nodes::Assembly const snapshot = *assembly;

            (void) ctx.document->validateAssemblyIfDirty(nodes::ValidationContext::Interactive);
            std::map<std::string, std::size_t> baselineErrorCounts;
            for (auto const & signature : validationIssueSignatures(ctx.document->getIssueList()))
            {
                ++baselineErrorCounts[signature];
            }
            result.preExistingValidationErrorCount = validationIssueSignatures(
                                                          ctx.document->getIssueList())
                                                        .size();

            ExpressionParser parser;
            std::optional<nodes::Assembly> scopeTestAssembly;
            nodes::Assembly & targetAssembly =
              inScope ? *assembly : scopeTestAssembly.emplace(snapshot);

            auto report = ProgramSnippetApplier::apply(snippet, targetAssembly, parser, ctx.componentScope.has_value());
            if (!report.failed.empty() && retryQualifiedCalls)
            {
                std::vector<std::string> messages;
                messages.reserve(report.failed.size());
                for (auto const & failure : report.failed)
                {
                    messages.push_back(failure.message);
                }
                std::string const qualified = autoQualifyCalls(snippet, messages);
                if (qualified != snippet)
                {
                    targetAssembly = snapshot;
                    report = ProgramSnippetApplier::apply(qualified, targetAssembly, parser, ctx.componentScope.has_value());
                }
            }
            if (!report.failed.empty())
            {
                *assembly = snapshot;
                result.failure = buildSnippetFailureResponse(report, scopeError);
                result.failure["rolledBack"] = true;
                return result;
            }
            if (!inScope)
            {
                *assembly = snapshot;
                result.failure = {{"success", false},
                                  {"error", scopeError},
                                  {"rolledBack", true}};
                return result;
            }

            for (auto & [functionId, functionModel] : targetAssembly.getFunctions())
            {
                if (functionModel)
                {
                    (void) nodes::GraphOptimizer::optimize(*functionModel);
                }
            }
            result.appliedCount = report.parsed.size();
            result.extras = applyReportExtras(report);
            for (auto const & parsed : report.parsed)
            {
                result.appliedNames.push_back(parsed.displayName);
                result.functions.push_back(
                  {{"name", parsed.displayName}, {"id", parsed.resourceId}});
                if (trackOwnedFunctionIds && ctx.componentScope.has_value()
                    && parsed.resourceId != 0)
                {
                    auto & owned = ctx.componentScope->ownedFunctionIds;
                    if (std::find(owned.begin(), owned.end(), parsed.resourceId) == owned.end())
                    {
                        owned.push_back(parsed.resourceId);
                    }
                }
            }
            auto const dedupExtras = deduplicateScopedFunctions(ctx, targetAssembly);
            for (auto const & [key, value] : dedupExtras.items())
            {
                result.extras[key] = value;
            }
            if (!result.functions.empty())
            {
                nlohmann::json existing = nlohmann::json::array();
                for (auto const & entry : result.functions)
                {
                    if (targetAssembly.findModel(entry.value("id", 0u)) != nullptr)
                    {
                        existing.push_back(entry);
                    }
                }
                result.functions = std::move(existing);
            }

            std::optional<std::string> syncError;
            try
            {
                targetAssembly.updateInputsAndOutputs();
            }
            catch (std::exception const & ex)
            {
                syncError = ex.what();
            }

            ctx.document->markValidationDirty();
            (void) ctx.document->validateAssemblyIfDirty(nodes::ValidationContext::Interactive);
            auto const & issueList = ctx.document->getIssueList();
            std::size_t totalErrorCount = 0;
            nodes::IssueList newIssues;
            auto remainingBaseline = baselineErrorCounts;
            for (auto const & issue : issueList.getAll())
            {
                if (issue.severity != nodes::IssueSeverity::Error)
                {
                    continue;
                }
                ++totalErrorCount;
                auto const signature = validationIssueSignature(issue);
                auto const baseline = remainingBaseline.find(signature);
                if (baseline != remainingBaseline.end() && baseline->second > 0)
                {
                    --baseline->second;
                    continue;
                }
                newIssues.add(issue);
            }

            bool const hasNewErrors = newIssues.hasErrors();
            if (!hasNewErrors && !syncError.has_value())
            {
                result.ok = true;
                if (totalErrorCount > 0)
                {
                    result.extras["preExistingValidationErrorCount"] = totalErrorCount;
                }
                result.extras["functions"] = result.functions;
                if (computeNormalizedSnippet)
                {
                    result.normalizedSnippet =
                      ExpressionToGraphConverter::convertProgramToSnippet(targetAssembly);
                }
                return result;
            }

            // The candidate is rejected: restore the last valid state and revalidate it so the
            // document's issue list describes the restored program, not the rejected one.
            *assembly = snapshot;
            ctx.document->markValidationDirty();
            (void) ctx.document->validateAssemblyIfDirty(nodes::ValidationContext::Interactive);

            nlohmann::json validation = nlohmann::json::object();
            if (hasNewErrors)
            {
                appendProgramValidation(newIssues, validation);
                validation["success"] = false;
                validation["error"] =
                  "New validation error(s) introduced (" +
                  std::to_string(newIssues.errorCount()) +
                  "); the edit was rolled back: " +
                  newIssues.getAll().front().message;
                validation["newValidationErrorCount"] = newIssues.errorCount();
                validation["preExistingValidationErrorCount"] = result.preExistingValidationErrorCount;
                validation["totalValidationErrorCount"] = totalErrorCount;
                validation["appliedFunctions"] = result.appliedCount;
                validation["appliedNames"] = result.appliedNames;

                std::string signature;
                for (auto const & issue : newIssues.getAll())
                {
                    if (issue.severity == nodes::IssueSeverity::Error)
                    {
                        signature += validationIssueSignature(issue) + '\n';
                    }
                }
                if (!signature.empty())
                {
                    std::size_t const repeats = ++ctx.validationErrorCounts[signature];
                    if (repeats >= 2)
                    {
                        validation["repeatValidationErrorCount"] = repeats;
                        validation["repeatHint"] =
                          "This exact validation error has now been reported "
                          + std::to_string(repeats)
                          + " times. Re-applying the same shape cannot fix it: inspect the "
                            "function, change the construction, or restore a checkpoint.";
                    }
                }
            }
            else
            {
                validation = {{"success", false},
                              {"error", *syncError},
                              {"programValid", false}};
                if (syncError->find("references itself") != std::string::npos)
                {
                    validation["hint"] =
                      "A function calls itself. Remove the self-call from that function's body, "
                      "or call another existing function: a function cannot reference its own "
                      "ID. Re-applying the same snippet cannot succeed.";
                }
                std::size_t const repeats = ++ctx.validationErrorCounts["sync|" + *syncError];
                if (repeats >= 2)
                {
                    validation["repeatValidationErrorCount"] = repeats;
                    validation["repeatHint"] =
                      "This exact sync error has now been reported " + std::to_string(repeats)
                      + " times. Change the construction instead of re-applying the same "
                        "snippet.";
                }
            }
            validation["rolledBack"] = true;
            if (!validation.contains("hint"))
            {
                validation["hint"] =
                  "The snippet was rolled back and the program is unchanged. Fix the reported "
                  "issues before re-applying.";
            }
            result.failure = std::move(validation);
            return result;
        }
    } // namespace

    void registerDesignModelTools(tools::ToolRegistry & registry, DesignToolContext & ctx)
    {
        registry.registerSyncTool(
          {"begin_edit",
           "Begin a grouped edit transaction so multiple model edits form a single undo step.",
           {{"type", "object"},
            {"required", {"description"}},
            {"properties", {{"description", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (auto blocker = planEditBlocker(ctx))
              {
                  return *blocker;
              }
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              auto const assemblyToken = ctx.document->waitForAssemblyToken();
              // Starting an edit while one is open is the agent forgetting to commit, not a new
              // intent: keep the existing transaction instead of failing the turn.
              if (ctx.transactions.isActive())
              {
                  return nlohmann::json{
                    {"success", true},
                    {"note",
                     "An edit transaction is already active ('"
                       + ctx.transactions.activeDescription()
                       + "'); it stays open. Call commit_edit when the edits are done."}};
              }
              bool const ok = ctx.transactions.beginEdit(
                args.value("description", "Agent edit"), *ctx.document->getAssembly());
              if (ok)
              {
                  notifyDesignStateChanged(ctx, DesignPhase::DevelopComponents);
              }
              return ok ? nlohmann::json{{"success", true}}
                        : nlohmann::json{{"success", false}, {"error", "Transaction already active: call commit_edit (or rollback_edit) before starting another edit"}};
          });

        registry.registerSyncTool(
          {"commit_edit",
           "Commit the active edit transaction to the user undo history.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              bool ok = false;
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  ok = ctx.transactions.commitEdit(*ctx.document->getAssembly());
              }
              if (ok && ctx.onSnapshotRequested)
              {
                  ctx.onSnapshotRequested("commit_edit");
              }
              return ok ? nlohmann::json{{"success", true}}
                        : nlohmann::json{{"success", false}, {"error", "No active transaction"}};
          });

        registry.registerSyncTool(
          {"rollback_edit",
           "Roll back the active edit transaction, restoring the pre-edit assembly.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              auto const assemblyToken = ctx.document->waitForAssemblyToken();
              bool const ok = ctx.transactions.rollbackEdit(*ctx.document->getAssembly());
              if (ok)
              {
                  ctx.cache.invalidate();
              }
              return ok ? nlohmann::json{{"success", true}}
                        : nlohmann::json{{"success", false}, {"error", "No active transaction"}};
          });

        design::registerCoroutineTool(registry,
          {"create_checkpoint",
           "Create a named design checkpoint of the current assembly.",
           {{"type", "object"},
            {"required", {"label"}},
            {"properties", {{"label", {{"type", "string"}}}, {"level", {{"type", "integer"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              std::vector<std::byte> png;
              if (ctx.captureViewport)
              {
                  png = (co_await ctx.captureViewport(
                256, 256, "isometric", compute::ProjectionMode::Orthographic))
                .png;
              }
              std::string id;
              if (ctx.document && ctx.document->getAssembly())
              {
                  // Token: snapshotting the assembly copies every node graph.
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  id = ctx.checkpoints.createCheckpoint(args.value("label", ""),
                                                        args.value("level", 0),
                                                        *ctx.document->getAssembly(),
                                                        std::move(png));
              }
              else
              {
                  nodes::Assembly emptyAssembly;
                  id = ctx.checkpoints.createCheckpoint(
                    args.value("label", ""), args.value("level", 0), emptyAssembly, std::move(png));
              }
              co_return {{"success", true}, {"checkpointId", id}};
          });

        registry.registerSyncTool(
          {"restore_checkpoint",
           "Restore a previously saved assembly checkpoint.",
           {{"type", "object"},
            {"required", {"checkpointId"}},
            {"properties", {{"checkpointId", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document assembly"}};
              }
              std::string const id = args.value("checkpointId", "");
              nlohmann::json diff = nlohmann::json::object();
              bool ok = false;
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  diff = ctx.checkpoints.compareCheckpoint(id, *ctx.document->getAssembly());
                  ok = ctx.checkpoints.restoreCheckpoint(id, *ctx.document->getAssembly());
              }
              nlohmann::json res = ok
                                     ? nlohmann::json{{"success", true}, {"checkpointId", id}}
                                     : nlohmann::json{{"success", false},
                                                      {"error", "Unknown checkpointId: " + id}};
              if (!ok)
              {
                  return res;
              }
              // A restored assembly is only useful once the document renders it again.
              ctx.cache.invalidate();
              ctx.document->update3mfModel();
              ctx.document->rebuildResourceDependencyGraph();
              ctx.document->refreshModelBlocking();
              ctx.document->markFileAsChanged();
              ctx.document->signalStructuralEdit();
              if (ctx.onDocumentModified)
              {
                  ctx.onDocumentModified();
              }
              if (diff.value("success", false))
              {
                  res["diff"] = std::move(diff);
              }
              return res;
          });

        registry.registerSyncTool(
          {"list_checkpoints",
           "List saved assembly checkpoints so the last valid state can be restored by id.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              nlohmann::json items = nlohmann::json::array();
              for (auto const & checkpoint : ctx.checkpoints.listCheckpoints())
              {
                  items.push_back(
                    {{"checkpointId", checkpoint.id},
                     {"label", checkpoint.label},
                     {"level", checkpoint.level},
                     {"functionCount", checkpoint.functionCount},
                     {"hasPreview", !checkpoint.previewPng.empty()},
                     {"userFeedback", checkpoint.userFeedback},
                     {"createdAt",
                      static_cast<std::int64_t>(
                        std::chrono::system_clock::to_time_t(checkpoint.createdAt))}});
              }
              return {{"success", true}, {"checkpoints", std::move(items)}};
          });

        registry.registerSyncTool(
          {"get_model_summary",
           "Inspect the currently open 3MF document's functions (each with its callable signature), node counts, bounds and build items. In a component run only this component's functions are listed unless includeFunctions is true.",
           {{"type", "object"},
            {"properties",
             {{"bounds",
               {{"type", "boolean"},
                {"description",
                 "Measure the current model bounds (cached per document revision)"}}},
              {"includeFunctions",
               {{"type", "boolean"},
                {"description",
                 "List all functions; defaults to false in component scope so template functions "
                 "do not dominate the response"}}},
              {"includeScene",
               {{"type", "boolean"},
                {"description",
                 "Include the world-placement scene graph; defaults to true outside component "
                 "scope"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
              bool const withBounds = args.value("bounds", false);
              std::string const scopePrefix =
                ctx.componentScope.has_value() ? ctx.componentScope->namespacePrefix
                                                : std::string{};
              bool const scoped = !scopePrefix.empty();
              bool const includeFunctions =
                args.value("includeFunctions", !scoped);
              bool const includeScene = args.value("includeScene", !scoped);
              std::string const cacheKey =
                scopePrefix + '|' + (withBounds ? "1" : "0") + (includeFunctions ? "1" : "0")
                + (includeScene ? "1" : "0");
              if (ctx.cache.cachedSummaryRevision == ctx.cache.assemblyRevision
                  && ctx.cache.cachedSummaryPreviewRevision == ctx.cache.lastPreviewTargetRevision
                  && ctx.cache.cachedSummaryKey == cacheKey
                  && ctx.cache.cachedModelSummary.is_object())
              {
                  nlohmann::json cached = ctx.cache.cachedModelSummary;
                  cached["cached"] = true;
                  return cached;
              }
              auto const assembly = ctx.document->getAssembly();
              nlohmann::json funcs = nlohmann::json::array();
              nlohmann::json ownedFuncs = nlohmann::json::array();
              std::size_t totalFunctions = 0;
              // Token: reading every function graph must not overlap with mutations.
              // Released before collectRenderabilityFacts(), which probes the 3MF model.
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  for (auto const & [fid, model] : assembly->getFunctions())
                  {
                      if (!model)
                      {
                          continue;
                      }
                      ++totalFunctions;
                      nlohmann::json outputs = nlohmann::json::array();
                      for (auto const & [outputName, outputType] : functionOutputs(*model))
                      {
                          outputs.push_back(
                            {{"name", outputName}, {"type", outputType}});
                      }
                      std::string const name = model->getDisplayName().value_or("");
                      nlohmann::json item = {{"id", fid},
                                              {"name", name},
                                              {"signature", functionSignature(*model)},
                                              {"outputs", std::move(outputs)},
                                              {"nodeCount", model->getSize()}};
                      if (!scopePrefix.empty() && name.rfind(scopePrefix, 0) == 0)
                      {
                          ownedFuncs.push_back(item);
                      }
                      if (includeFunctions)
                      {
                          funcs.push_back(std::move(item));
                      }
                  }
              }
              // Function counts alone cannot tell the model whether anything will be visible, which
              // is why the scene facts ride along. The bounds probe samples the whole model on the
              // GPU, so it stays behind an explicit flag.
              auto const facts = collectRenderabilityFacts(ctx.document, withBounds);
              nlohmann::json res = {{"success", true},
                                    {"functionCount", totalFunctions},
                                    {"assemblyModelId", assembly->getAssemblyModelId()},
                                    {"buildItemCount", facts.buildItemCount},
                                    {"levelSetCount", facts.levelSetCount},
                                    {"rootFunctionId", facts.rootFunctionId},
                                    {"rootOutputConsumed", facts.rootShapeConsumed},
                                    {"isRenderable", facts.isRenderable()}};
              if (includeFunctions)
              {
                  res["functions"] = std::move(funcs);
              }
              else if (scoped)
              {
                  res["functions"] = std::move(ownedFuncs);
                  res["functionsNote"] =
                    "Only functions in this component's namespace are listed; the other "
                    + std::to_string(totalFunctions - res["functions"].size())
                    + " function(s) are template/imported/other components. Use "
                      "get_program_snippet(name) for a body.";
              }
              if (!facts.modelBounds.empty())
              {
                  res["bounds"] = facts.modelBounds;
                  res["boundsUsable"] = facts.boundsUsable;
                  if (std::isfinite(facts.boundsErrorBound))
                  {
                      res["boundsErrorBoundMm"] = facts.boundsErrorBound;
                  }
              }
              if (facts.boundsFailure.has_value())
              {
                  res.update(facts.boundsFailure->toJson());
              }
              if (!facts.warnings.empty())
              {
                  res["modelWarnings"] = facts.warningsAsText();
              }
              if (!facts.isRenderable())
              {
                  res["notRenderedBecause"] = facts.blockersAsText();
              }
              if (includeScene)
              {
                  res["scene"] = spatialContext(*ctx.document);
                  if (res["scene"]["buildItems"].size() == 1)
                  {
                      // One built object means its transform is unambiguously the one that places
                      // main's geometry on the plate, which answers "why is my box not at the origin".
                      res["scene"]["mainObjectTransform"] =
                        res["scene"]["buildItems"][0]["transform"];
                      res["scene"]["mainObjectTransformNote"] =
                        "Only one 3MF object is built, so this transform (plus any component "
                        "transforms above) places main's geometry on the build plate.";
                  }
              }
              (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
              ctx.cache.cachedSummaryRevision = ctx.cache.assemblyRevision;
              ctx.cache.cachedSummaryPreviewRevision = ctx.cache.lastPreviewTargetRevision;
              ctx.cache.cachedSummaryKey = cacheKey;
              ctx.cache.cachedModelSummary = res;
              return res;
          });

        registry.registerSyncTool(
          {"ensure_output_chain",
           "Make the geometry visible by wiring the level set, bounding-box domain and build item "
           "that sample a shape function; a program alone never renders. Only needed when the model "
           "is not rendering yet (get_model_summary reports isRenderable false).",
           {{"type", "object"},
            {"properties",
             {{"functionId",
               {{"type", "integer"},
                {"description",
                 "Shape function to render. Omit to use the root or "
                 "the only function of the document."}}},
              {"minPoint", {{"type", "array"}, {"items", {{"type", "number"}}}}},
              {"maxPoint", {{"type", "array"}, {"items", {{"type", "number"}}}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }

              std::array<float, 3> minPoint{-kDefaultDomainHalfExtent,
                                            -kDefaultDomainHalfExtent,
                                            -kDefaultDomainHalfExtent};
              std::array<float, 3> maxPoint{kDefaultDomainHalfExtent,
                                            kDefaultDomainHalfExtent,
                                            kDefaultDomainHalfExtent};
              if (!readDomainPoint(args, "minPoint", minPoint)
                  || !readDomainPoint(args, "maxPoint", maxPoint))
              {
                  return {{"success", false},
                          {"error", "minPoint and maxPoint must be [x,y,z] number arrays"}};
              }

              try
              {
                  ctx.document->update3mfModel();

                  int functionId = args.value("functionId", 0);
                  auto const scaffold = [&]() -> io::VolumetricOutputChainReconciliation
                  {
                      // Everything in this scope inspects or mutates the node graph, so it runs
                      // while the assembly token is held. updateDocumentFrom3mfModel() and
                      // refreshModelBlocking() acquire their own locks and must stay outside.
                      auto const assemblyToken = ctx.document->waitForAssemblyToken();

                      ctx.document->getAssembly()->updateInputsAndOutputs();
                      auto const fail = [](std::string message)
                      {
                          io::VolumetricOutputChainReconciliation result{};
                          result.error = std::move(message);
                          return result;
                      };
                      auto const model = ctx.document->get3mfModel();
                      if (!model)
                      {
                          return fail("No 3MF model available");
                      }

                      if (functionId == 0)
                      {
                          functionId = pickOutputChainFunction(model);
                          if (functionId == 0)
                          {
                              return fail(
                                "Cannot tell which function to render. Pass functionId with the id "
                                "of the function that returns the shape.");
                          }
                      }

                      auto function = io::findFunctionResource(model,
                                                               static_cast<ResourceId>(functionId));
                      if (!function)
                      {
                          // A function the agent added lives in the 3MF model under the next free
                          // id, so look it up by the display name the caller already knows.
                          if (auto const gladiusModel = ctx.document->getAssembly()->findModel(
                                static_cast<ResourceId>(functionId));
                              gladiusModel)
                          {
                              function = io::findFunctionResourceByName(
                                model, gladiusModel->getDisplayName().value_or(""));
                          }
                      }
                      if (!function)
                      {
                          return fail("Function " + std::to_string(functionId)
                                      + " does not exist. Read get_model_summary for the ids.");
                      }

                      // lib3mf reports a default 'shape' port for every function, so the Gladius
                      // function is the only place that can say whether the snippet actually
                      // returned one. Checking it here keeps the failure from arriving half
                      // applied, after the level set already exists.
                      std::string const channel = functionGeometryChannel(
                        *ctx.document->getAssembly(), functionId);
                      if (channel.empty())
                      {
                          return fail(
                            "Function " + std::to_string(functionId)
                            + " has no scalar geometry output, so nothing can be sampled from it. "
                              "Return the signed distance from an output named shape or result (a "
                              "'color' output alone is not geometry).");
                      }

                      return io::reconcileVolumetricOutputChain(
                        model,
                        function,
                        minPoint,
                        maxPoint,
                        ctx.document->getSharedLogger(),
                        /*replaceDomain=*/args.contains("minPoint") || args.contains("maxPoint"),
                        channel);
                  }();
                  if (!scaffold.success)
                  {
                      return {{"success", false}, {"error", scaffold.error}};
                  }

                  ctx.document->updateDocumentFrom3mfModel();
                  ctx.document->rebuildResourceDependencyGraph();
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  ctx.cache.invalidate();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }

                  auto const facts = collectRenderabilityFacts(ctx.document);
                  nlohmann::json res = {{"success", facts.isRenderable()},
                                        {"levelSetId", scaffold.levelSetId},
                                        {"domainMeshId", scaffold.domainMeshId},
                                        {"channel", scaffold.channel},
                                        {"functionId", functionId},
                                        {"isRenderable", facts.isRenderable()}};
                  // Tells the caller when nothing had to change, so a repeated call is not mistaken
                  // for a second chain having been added.
                  res["chainAction"] =
                    scaffold.action == io::VolumetricOutputChainAction::AlreadyWired
                      ? "already-wired"
                      : (scaffold.action == io::VolumetricOutputChainAction::Rebound
                           ? "rebound"
                           : "created");
                  // Echo the wired domain so a repeated call with new bounds learns immediately
                  // whether the domain was actually replaced.
                  if (scaffold.hasDomainBounds)
                  {
                      auto const echoAxis = [](std::array<float, 3> const & point)
                      {
                          return nlohmann::json{{point[0], point[1], point[2]}};
                      };
                      res["domainMm"] = {{"min", echoAxis(scaffold.domainMin)},
                                         {"max", echoAxis(scaffold.domainMax)}};
                      if (minPoint != scaffold.domainMin || maxPoint != scaffold.domainMax)
                      {
                          res["domainNote"] = "The wired domain differs from the bounds requested "
                                              "by this call; pass minPoint/maxPoint again (they "
                                              "replace the domain mesh) or accept the wired "
                                              "domain.";
                      }
                  }
                  if (!facts.isRenderable())
                  {
                      res["error"] = "The output chain was added but the model still does not render: "
                                     + facts.blockersAsText();
                  }
                  return res;
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
          });

        registry.registerSyncTool(
          {"get_program_snippet",
           "Read the current open document's implicit function program listing. Pass functions to "
           "read only the named ones; otherwise the whole program is returned once per revision "
           "(an unchanged repeat returns a marker instead of a second copy).",
           {{"type", "object"},
            {"properties",
             {{"functions", {{"type", "array"}, {"items", {{"type", "string"}}}}},
              {"force",
               {{"type", "boolean"},
                {"description",
                 "Re-send the full listing even when it is unchanged since the last send"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              auto const assembly = ctx.document->getAssembly();
              std::string snippet;
              if (ctx.cache.cachedSnippetRevision == ctx.cache.assemblyRevision
                  && !ctx.cache.cachedProgramSnippet.empty())
              {
                  snippet = ctx.cache.cachedProgramSnippet;
              }
              else
              {
                  // Token: the listing conversion traverses every function graph.
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  snippet = ExpressionToGraphConverter::convertProgramToSnippet(*assembly);
                  ctx.cache.cachedSnippetRevision = ctx.cache.assemblyRevision;
                  ctx.cache.cachedProgramSnippet = snippet;
              }
              std::vector<std::string> wanted;
              if (args.contains("functions") && args["functions"].is_array())
              {
                  wanted = args["functions"].get<std::vector<std::string>>();
              }
              if (!wanted.empty())
              {
                  auto const ambiguous =
                    agent_tool_output::ambiguousProgramFunctions(snippet, wanted);
                  if (!ambiguous.empty())
                  {
                      return {{"success", false},
                              {"error",
                               "Ambiguous function name(s): pass the qualified name_ID from "
                               "ambiguousFunctions instead of a bare name."},
                              {"ambiguousFunctions", ambiguous}};
                  }
                  std::string requestKey;
                  for (auto const & name : wanted)
                  {
                      requestKey += name;
                      requestKey += '\n';
                  }
                  bool const force = args.value("force", false);
                  if (!force
                      && ctx.cache.lastFilteredSnippetRevision == ctx.cache.assemblyRevision
                      && ctx.cache.lastFilteredSnippetKey == requestKey)
                  {
                      return {{"success", true},
                              {"unchanged", true},
                              {"snippet", ""},
                              {"programRevision", ctx.cache.assemblyRevision},
                              {"note",
                               "These functions are unchanged since the last read. Pass "
                               "force=true to resend them."}};
                  }
                  std::string const filtered =
                    agent_tool_output::filterProgramListing(snippet, wanted);
                  if (filtered.empty())
                  {
                      std::vector<std::string> const entries =
                        agent_tool_output::programFunctionEntries(snippet);
                      std::string names;
                      for (auto const & entry : entries)
                      {
                          if (!names.empty())
                          {
                              names += ", ";
                          }
                          names += entry;
                      }
                      return {{"success", false},
                              {"error",
                               "No function matched the requested names. Available (pass the "
                               "name, or name_ID for one duplicate): "
                                 + (names.empty() ? std::string("<none>") : names)},
                              {"availableFunctions", entries}};
                  }
                  ctx.cache.lastFilteredSnippetRevision = ctx.cache.assemblyRevision;
                  ctx.cache.lastFilteredSnippetKey = requestKey;
                  nlohmann::json res = {{"success", true},
                                        {"snippet", filtered},
                                        {"programRevision", ctx.cache.assemblyRevision}};
                  (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
                  return res;
              }
              // The whole program is the authoritative document the agent must not reinvent.
              // It is large, but history is append-only, so sending it once keeps it cached; an
              // unchanged repeat only adds tokens, so answer with a marker instead.
              if (!args.value("force", false)
                  && ctx.cache.lastSentSnippetRevision == ctx.cache.assemblyRevision)
              {
                  return {{"success", true},
                          {"unchanged", true},
                          {"snippet", ""},
                          {"programRevision", ctx.cache.assemblyRevision},
                          {"note",
                           "The program is unchanged since it was last sent. Pass functions to "
                           "read specific functions, or force=true to resend the whole listing."}};
              }
              ctx.cache.lastSentSnippetRevision = ctx.cache.assemblyRevision;
              nlohmann::json res = {{"success", true},
                                    {"snippet", snippet},
                                    {"programRevision", ctx.cache.assemblyRevision}};
              (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
              return res;
          });

        registry.registerSyncTool(
          {"set_program_snippet",
           "Apply signed-distance-function (SDF) geometry to the open document and refresh the viewport. "
           "Geometry is implicit: each function returns a signed distance at pos — negative inside the "
           "solid, zero at the surface. Combine solids with min(a,b)=UNION, max(a,b)=INTERSECTION, "
           "max(a,-b)=SUBTRACTION. Takes a multi-function snippet; every block needs a "
           "`// Function: <name> (ID: <n>)` header.",
           {{"type", "object"},
            {"required", {"snippet"}},
            {"properties", {{"snippet", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              if (auto blocker = planEditBlocker(ctx))
              {
                  return *blocker;
              }
              std::string const snippet = args.value("snippet", "");
              if (snippet.empty())
              {
                  return {{"success", false}, {"error", "snippet is required"}};
              }
              if (ctx.cache.lastAppliedSnippetRevision == ctx.cache.assemblyRevision
                  && ctx.cache.lastAppliedSnippet == snippet)
              {
                  return {{"success", true},
                          {"unchanged", true},
                          {"programRevision", ctx.cache.assemblyRevision},
                          {"note",
                           "Snippet is identical to the last applied snippet at this revision; "
                           "no rebuild needed."}};
              }
              std::string scopeError;
              bool const inScope = checkComponentScope(ctx, snippet, scopeError);
              std::string const scopedSnippet = normalizeScopedSnippet(ctx, snippet);
              auto const applied =
                applySnippetAtomically(ctx, scopedSnippet, inScope, scopeError, true, true);
              if (!applied.ok)
              {
                  return applied.failure;
              }
              try
              {
                  auto const logger = ctx.document->getSharedLogger();
                  std::size_t const prevLogSize = logger ? logger->size() : 0u;

                  ctx.document->update3mfModel();
                  ctx.document->rebuildResourceDependencyGraph();
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  ctx.cache.invalidate();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }

                  std::vector<std::string> errors;
                  if (logger && logger->size() > prevLogSize)
                  {
                      for (auto it = logger->cbegin() + static_cast<long>(prevLogSize);
                           it != logger->cend();
                           ++it)
                      {
                          if (it->getSeverity() == events::Severity::Error
                              || it->getSeverity() == events::Severity::FatalError)
                          {
                              errors.push_back(it->getMessage());
                          }
                      }
                  }
                  if (!errors.empty())
                  {
                      nlohmann::json err = {
                        {"success", false},
                        {"error", errors.front()},
                        {"errors", errors},
                        {"appliedFunctions", applied.appliedCount},
                        {"appliedNames", applied.appliedNames}};
                      (void) attachProgramValidationBriefIfInvalid(ctx.document, err);
                      return err;
                  }
                  // The snippet is not echoed back on success: the model just wrote it, and the copy
                  // would sit in history and be re-prefilled for every later turn.
                  ctx.cache.lastAppliedSnippetRevision = ctx.cache.assemblyRevision;
                  ctx.cache.lastAppliedSnippet = snippet;
                  notifyDesignStateChanged(ctx, DesignPhase::DevelopComponents);
                  auto const facts = collectRenderabilityFacts(ctx.document);
                  nlohmann::json res = {{"success", true},
                                        {"programRevision", ctx.cache.assemblyRevision},
                                        {"appliedFunctions", applied.appliedCount},
                                        {"appliedNames", applied.appliedNames},
                                        {"rootFunctionId", facts.rootFunctionId},
                                        {"isRenderable", facts.isRenderable()}};
                  if (!facts.modelBounds.empty())
                  {
                      if (!std::isfinite(facts.boundsErrorBound) || facts.boundsErrorBound <= 2.0)
                      {
                          res["bounds"] = facts.modelBounds;
                          res["boundsUsable"] = facts.boundsUsable;
                          if (std::isfinite(facts.boundsErrorBound))
                          {
                              res["boundsErrorBoundMm"] = facts.boundsErrorBound;
                          }
                      }
                      else
                      {
                          res["boundsErrorBoundMm"] = facts.boundsErrorBound;
                          res["boundsNote"] =
                            "Cached bounds are too coarse (error bound > 2 mm); call "
                            "get_bounding_box for exact bounds.";
                      }
                  }
                  if (!facts.warnings.empty())
                  {
                      res["modelWarnings"] = facts.warningsAsText();
                  }
                  if (!facts.isRenderable())
                  {
                      res["notRenderedBecause"] = facts.blockersAsText();
                  }
                  for (auto const & [key, value] : applied.extras.items())
                  {
                      res[key] = value;
                  }
                  return res;
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
          });

        registry.registerSyncTool(
          {"get_program_validation",
           "Report graph validation errors of the open program without changing it. Optionally "
           "filter by functionName, functionId or namespacePrefix. Returns capped, deduplicated "
           "errors; read-only.",
           {{"type", "object"},
            {"properties",
             {{"functionName", {{"type", "string"}}},
              {"functionId", {{"type", "integer"}}},
              {"namespacePrefix", {{"type", "string"}}},
              {"maxErrors", {{"type", "integer"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              (void) ctx.document->validateAssemblyIfDirty(
                nodes::ValidationContext::Interactive);
              auto const issues = ctx.document->getIssueList().getAll();
              std::size_t totalErrors = 0;
              for (auto const & issue : issues)
              {
                  if (issue.severity == nodes::IssueSeverity::Error)
                  {
                      ++totalErrors;
                  }
              }
              unsigned const functionId = static_cast<unsigned>(args.value("functionId", 0));
              std::string const functionName = args.value("functionName", std::string{});
              std::string const prefix = args.value("namespacePrefix", std::string{});
              std::set<unsigned> targetIds;
              if (functionId != 0)
              {
                  if (ctx.document->getAssembly()->findModel(functionId) == nullptr)
                  {
                      return {{"success", false},
                              {"error", "Unknown functionId: " + std::to_string(functionId)}};
                  }
                  targetIds.insert(functionId);
              }
              if (!functionName.empty())
              {
                  for (auto const & [fid, model] : ctx.document->getAssembly()->getFunctions())
                  {
                      if (!model)
                      {
                          continue;
                      }
                      auto const name = model->getDisplayName().value_or("");
                      if (name == functionName
                          || (name + "_" + std::to_string(fid)) == functionName)
                      {
                          targetIds.insert(fid);
                      }
                  }
                  if (targetIds.empty())
                  {
                      return {{"success", false},
                              {"error", "Unknown function: " + functionName}};
                  }
              }

              nodes::IssueList filtered;
              std::size_t filteredErrors = 0;
              for (auto const & issue : issues)
              {
                  if (issue.severity != nodes::IssueSeverity::Error)
                  {
                      continue;
                  }
                  if (!targetIds.empty() && targetIds.find(issue.modelId) == targetIds.end())
                  {
                      continue;
                  }
                  if (!prefix.empty() && issue.model.rfind(prefix, 0) != 0)
                  {
                      continue;
                  }
                  filtered.add(issue);
                  ++filteredErrors;
              }

              ValidationAttachmentOptions options;
              options.detail = ValidationDetail::Compact;
              options.maxErrors = static_cast<std::size_t>(
                std::clamp(args.value("maxErrors", 12), 1, 32));
              nlohmann::json res = {{"success", true},
                                    {"programValid", totalErrors == 0},
                                    {"totalValidationErrorCount", totalErrors},
                                    {"scopeValid", filteredErrors == 0},
                                    {"validationErrorCount", filteredErrors}};
              if (filteredErrors > 0)
              {
                  appendProgramValidation(filtered, res, options);
              }
              if (!targetIds.empty() && filteredErrors == 0 && totalErrors > 0)
              {
                  res["note"] =
                    "The requested functions are valid; the program has errors in other functions.";
              }
              return res;
          });

        registry.registerSyncTool(
          {"validate_program_snippet",
           "Dry-run a program snippet and report parse, scope and graph validation errors "
           "without changing the document.",
           {{"type", "object"},
            {"required", {"snippet"}},
            {"properties", {{"snippet", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              std::string const snippet = args.value("snippet", "");
              if (snippet.empty())
              {
                  return {{"success", false}, {"error", "snippet is required"}};
              }
              std::string scopeError;
              bool const inScope = checkComponentScope(ctx, snippet, scopeError);
              std::string const scopedSnippet = normalizeScopedSnippet(ctx, snippet);

              auto const token = ctx.document->waitForAssemblyToken();
              (void) ctx.document->validateAssemblyIfDirty(nodes::ValidationContext::Interactive);
              std::map<std::string, std::size_t> baselineErrorCounts;
              for (auto const & signature : validationIssueSignatures(ctx.document->getIssueList()))
              {
                  ++baselineErrorCounts[signature];
              }
              std::size_t const baselineErrorCount = validationIssueSignatures(
                                                         ctx.document->getIssueList())
                                                       .size();
              nodes::Assembly candidate = *ctx.document->getAssembly();
              ExpressionParser parser;
              auto report = ProgramSnippetApplier::apply(scopedSnippet, candidate, parser, ctx.componentScope.has_value());
              if (!report.failed.empty())
              {
                  std::vector<std::string> messages;
                  messages.reserve(report.failed.size());
                  for (auto const & failure : report.failed)
                  {
                      messages.push_back(failure.message);
                  }
                  std::string const qualified = autoQualifyCalls(scopedSnippet, messages);
                  if (qualified != scopedSnippet)
                  {
                      candidate = *ctx.document->getAssembly();
                      report = ProgramSnippetApplier::apply(qualified, candidate, parser, ctx.componentScope.has_value());
                  }
              }
              if (!report.failed.empty())
              {
                  auto res = buildSnippetFailureResponse(report, scopeError);
                  res["dryRun"] = true;
                  return res;
              }
              if (!inScope)
              {
                  return {{"success", false}, {"error", scopeError}, {"dryRun", true}};
              }
              for (auto & [functionId, functionModel] : candidate.getFunctions())
              {
                  if (functionModel)
                  {
                      (void) nodes::GraphOptimizer::optimize(*functionModel);
                  }
              }

              nlohmann::json res = {{"dryRun", true},
                                    {"appliedFunctions", report.parsed.size()}};
              std::optional<std::string> syncError;
              try
              {
                  candidate.updateInputsAndOutputs();
              }
              catch (std::exception const & ex)
              {
                  syncError = ex.what();
              }
              nodes::Validator validator;
              nodes::IssueList issues;
              (void) validator.validate(candidate, issues);
              auto remainingBaseline = baselineErrorCounts;
              nodes::IssueList newIssues;
              std::size_t totalErrorCount = 0;
              for (auto const & issue : issues.getAll())
              {
                  if (issue.severity != nodes::IssueSeverity::Error)
                  {
                      continue;
                  }
                  ++totalErrorCount;
                  auto const signature = validationIssueSignature(issue);
                  auto const baseline = remainingBaseline.find(signature);
                  if (baseline != remainingBaseline.end() && baseline->second > 0)
                  {
                      --baseline->second;
                      continue;
                  }
                  newIssues.add(issue);
              }
              if (newIssues.hasErrors())
              {
                  appendProgramValidation(newIssues, res);
                  res["success"] = false;
                  res["error"] =
                    "New validation error(s) introduced (" +
                    std::to_string(newIssues.errorCount()) + "): " +
                    newIssues.getAll().front().message;
                  res["newValidationErrorCount"] = newIssues.errorCount();
                  res["preExistingValidationErrorCount"] = baselineErrorCount;
                  res["totalValidationErrorCount"] = totalErrorCount;
                  return res;
              }
              if (syncError.has_value())
              {
                  return {{"success", false}, {"error", *syncError}, {"dryRun", true}};
              }
              res["success"] = true;
              if (baselineErrorCount > 0)
              {
                  res["preExistingValidationErrorCount"] = baselineErrorCount;
              }
              return res;
          });

        design::registerCoroutineTool(registry,
          {"set_program_snippets",
           "Apply multiple implicit geometry program snippets together in a single rebuild pass, "
           "optionally wiring the output chain and capturing a viewport preview in the same call.",
           {{"type", "object"},
            {"required", {"snippets"}},
            {"properties",
             {{"snippets",
               {{"type", "array"},
                {"items",
                 {{"type", "string"},
                  {"description",
                   "Program snippet block starting with `// Function: <name> (ID: <n>)`"}}}}},
              {"ensureOutputChain", {{"type", "boolean"}}},
              {"functionId", {{"type", "integer"}}},
              {"minPoint", {{"type", "array"}, {"items", {{"type", "number"}}}}},
              {"maxPoint", {{"type", "array"}, {"items", {{"type", "number"}}}}},
              {"captureViewport", {{"type", "boolean"}}},
              {"camera", {{"type", "string"}}},
              {"width", {{"type", "integer"}, {"minimum", 64}, {"maximum", 1024}}},
              {"height", {{"type", "integer"}, {"minimum", 64}, {"maximum", 1024}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              if (auto blocker = planEditBlocker(ctx))
              {
                  co_return *blocker;
              }
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  co_return {{"success", false}, {"error", "No active document"}};
              }
              if (!args.contains("snippets") || !args["snippets"].is_array()
                  || args["snippets"].empty())
              {
                  co_return {{"success", false},
                          {"error", "snippets must be a non-empty array of snippet strings"}};
              }

              std::string combined;
              std::string scopeError;
              for (auto const & entry : args["snippets"])
              {
                  std::string part;
                  if (entry.is_string())
                  {
                      part = entry.get<std::string>();
                      if (scopeError.empty())
                      {
                          (void) checkComponentScope(ctx, part, scopeError);
                      }
                      part = normalizeScopedSnippet(ctx, part);
                  }
                  else if (entry.is_object() && entry.contains("snippet")
                           && entry["snippet"].is_string())
                  {
                      part = entry["snippet"].get<std::string>();
                  }
                  if (!part.empty())
                  {
                      if (!combined.empty())
                      {
                          combined += "\n\n";
                      }
                      combined += part;
                  }
              }
              if (combined.empty())
              {
                  co_return {{"success", false}, {"error", "No non-empty snippets provided"}};
              }

              auto const applied = applySnippetAtomically(
                ctx, combined, scopeError.empty(), scopeError, true, true, true);
              if (!applied.ok)
              {
                  co_return applied.failure;
              }
              try
              {
                  auto const logger = ctx.document->getSharedLogger();
                  std::size_t const prevLogSize = logger ? logger->size() : 0u;

                  ctx.document->update3mfModel();

                  bool chainWired = false;
                  std::string chainAction;
                  std::string chainFailure;
                  if (args.value("ensureOutputChain", false))
                  {
                      std::array<float, 3> minPoint{-kDefaultDomainHalfExtent,
                                                    -kDefaultDomainHalfExtent,
                                                    -kDefaultDomainHalfExtent};
                      std::array<float, 3> maxPoint{kDefaultDomainHalfExtent,
                                                    kDefaultDomainHalfExtent,
                                                    kDefaultDomainHalfExtent};
                      if (!readDomainPoint(args, "minPoint", minPoint)
                          || !readDomainPoint(args, "maxPoint", maxPoint))
                      {
                          co_return {{"success", false},
                                  {"error", "minPoint and maxPoint must be [x,y,z] number arrays"}};
                      }
                      // Everything in this scope inspects or mutates the node graph, so it runs
                      // while the assembly token is held. updateDocumentFrom3mfModel() and
                      // refreshModelBlocking() acquire their own locks and must stay outside,
                      // otherwise the same thread re-locks the non-recursive assembly mutex.
                      [&]()
                      {
                          auto const assemblyToken = ctx.document->waitForAssemblyToken();
                          ctx.document->getAssembly()->updateInputsAndOutputs();
                          auto const model = ctx.document->get3mfModel();
                          if (!model)
                          {
                              chainFailure = "ensureOutputChain: document has no 3MF model";
                              return;
                          }
                          int functionId = args.value("functionId", 0);
                          if (functionId == 0)
                          {
                              functionId = pickOutputChainFunction(model);
                          }
                          if (functionId == 0)
                          {
                              chainFailure =
                                "ensureOutputChain: no unambiguous root/output function found; "
                                "pass functionId explicitly";
                              return;
                          }
                          auto function = io::findFunctionResource(
                            model, static_cast<ResourceId>(functionId));
                          std::string const channel = function
                                                        ? functionGeometryChannel(
                                                            *ctx.document->getAssembly(),
                                                            functionId)
                                                        : std::string{};
                          if (function && !channel.empty())
                          {
                              auto const scaffold = io::reconcileVolumetricOutputChain(
                                model,
                                function,
                                minPoint,
                                maxPoint,
                                logger,
                                /*replaceDomain=*/args.contains("minPoint")
                                  || args.contains("maxPoint"),
                                channel);
                              chainWired = scaffold.success;
                              chainAction =
                                scaffold.action == io::VolumetricOutputChainAction::AlreadyWired
                                  ? "already-wired"
                                  : (scaffold.action == io::VolumetricOutputChainAction::Rebound
                                       ? "rebound"
                                       : "created");
                              if (!scaffold.error.empty())
                              {
                                  chainFailure = scaffold.error;
                              }
                          }
                          else
                          {
                              chainFailure = "ensureOutputChain: function "
                                + std::to_string(functionId) + " has no geometry output channel";
                          }
                      }();
                      ctx.document->updateDocumentFrom3mfModel();
                  }

                  ctx.document->rebuildResourceDependencyGraph();
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  ctx.cache.invalidate();
                  ctx.cache.cachedSnippetRevision = ctx.cache.assemblyRevision;
                  ctx.cache.cachedProgramSnippet = applied.normalizedSnippet;
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }

                  std::vector<std::string> errors;
                  if (logger && logger->size() > prevLogSize)
                  {
                      for (auto it = logger->cbegin() + static_cast<long>(prevLogSize);
                           it != logger->cend();
                           ++it)
                      {
                          if (it->getSeverity() == events::Severity::Error
                              || it->getSeverity() == events::Severity::FatalError)
                          {
                              errors.push_back(it->getMessage());
                          }
                      }
                  }
                  if (!errors.empty())
                  {
                      nlohmann::json err = {
                        {"success", false},
                        {"error", errors.front()},
                        {"errors", errors},
                        {"appliedFunctions", applied.appliedCount},
                        {"appliedNames", applied.appliedNames}};
                      (void) attachProgramValidationBriefIfInvalid(ctx.document, err);
                      co_return err;
                  }

                  notifyDesignStateChanged(ctx, DesignPhase::DevelopComponents);
                  nlohmann::json res = {{"success", true},
                                        {"appliedFunctions", applied.appliedCount},
                                        {"appliedNames", applied.appliedNames}};
                  for (auto const & [key, value] : applied.extras.items())
                  {
                      res[key] = value;
                  }
                  if (args.value("ensureOutputChain", false))
                  {
                      res["outputChainWired"] = chainWired;
                      if (!chainAction.empty())
                      {
                          res["chainAction"] = chainAction;
                      }
                      if (!chainFailure.empty())
                      {
                          res["chainFailure"] = chainFailure;
                      }
                  }
                  if (args.value("captureViewport", false) && ctx.captureViewport
                      && (ctx.maxViewportReviews == 0
                          || ctx.viewportReviewsUsed < ctx.maxViewportReviews))
                  {
                      int const w = std::clamp(args.value("width", 512), 64, 1024);
                      int const h = std::clamp(args.value("height", 512), 64, 1024);
                      std::string const cam = args.value("camera", "isometric");
                      auto const capture = co_await ctx.captureViewport(w, h, cam, compute::ProjectionMode::Orthographic);
                      if (!capture.png.empty())
                      {
                          ++ctx.viewportReviewsUsed;
                          res["width"] = w;
                          res["height"] = h;
                          res["camera"] = cam;
                          res["framing"] = capture.framing;
                          res["mimeType"] = "image/png";
                          res["base64"] = agent::encodeBase64(capture.png);
                          ctx.cache.viewportCache.push_back(
                            {ctx.cache.assemblyRevision,
                             ctx.document != nullptr ? ctx.document->previewTargetRevision() : 0u,
                             w,
                             h,
                             cam,
                             compute::ProjectionMode::Orthographic,
                             capture});
                      }
                  }
                  co_return res;
              }
              catch (std::exception const & ex)
              {
                  co_return {{"success", false}, {"error", ex.what()}};
              }
          });

        registry.registerSyncTool(
          {"insert_image_to_document",
           "Insert an image file into the currently open 3MF document as an image stack resource.",
           {{"type", "object"},
            {"required", {"path"}},
            {"properties", {{"path", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document)
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              std::filesystem::path const imgPath(args.value("path", ""));
              if (imgPath.empty() || !std::filesystem::exists(imgPath))
              {
                  return {{"success", false}, {"error", "Image file does not exist"}};
              }
              try
              {
                  auto const key = ctx.document->addImageStackResource(imgPath);
                  ctx.document->refreshModelBlocking();
                  ctx.document->markFileAsChanged();
                  ctx.document->signalStructuralEdit();
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }
                  return {{"success", true},
                          {"resourceId", key.getResourceId().value_or(0)},
                          {"displayName", key.getDisplayName()}};
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false}, {"error", ex.what()}};
              }
          });

        nlohmann::json const composeMainSchema = nlohmann::json::parse(R"json({
          "type": "object",
          "required": ["components"],
          "properties": {
            "components": {
              "type": "array",
              "minItems": 1,
              "items": {
                "type": "object",
                "required": ["function"],
                "properties": {
                  "function": { "type": "string" },
                  "operation": {
                    "type": "string",
                    "enum": ["union", "intersection", "difference", "smooth_union"]
                  },
                  "blendRadiusMm": { "type": "number", "minimum": 0.0 }
                }
              }
            }
          }
        })json");

        registry.registerSyncTool(
          {"compose_main",
           "Compose the root main_3(pos) signed-distance function from one or more scalar SDF "
           "functions f(pos) — negative inside, zero at the surface — using boolean operations "
           "(union = min, intersection = max, difference = max(a,-b), smooth_union) without "
           "writing main_3 boilerplate by hand.",
           composeMainSchema,
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              if (!args.contains("components") || !args["components"].is_array()
                  || args["components"].empty())
              {
                  return {{"success", false}, {"error", "components must be a non-empty array"}};
              }

              std::vector<ComposedComponent> components;
              components.reserve(args["components"].size());
              for (auto const & entry : args["components"])
              {
                  ComposedComponent comp;
                  if (entry.is_string())
                  {
                      comp.functionName = entry.get<std::string>();
                  }
                  else if (entry.is_object())
                  {
                      comp.functionName = entry.value("function", "");
                      comp.composition = entry.value("operation", "union");
                      comp.blendRadiusMm = entry.value("blendRadiusMm", 0.0);
                  }
                  if (comp.functionName.empty())
                  {
                      return {{"success", false},
                              {"error", "Each component entry must specify a non-empty function name"}};
                  }
                  components.push_back(std::move(comp));
              }

              std::string composeError;
              if (!composeMain3FromInterfaces(*ctx.document, components, composeError))
              {
                  return {{"success", false}, {"error", composeError}};
              }

              auto const facts = collectRenderabilityFacts(ctx.document);
              notifyDesignStateChanged(ctx, DesignPhase::DevelopComponents);
              if (ctx.onDocumentModified)
              {
                  ctx.onDocumentModified();
              }
              return {{"success", true},
                      {"composedCount", components.size()},
                      {"rootFunctionId", facts.rootFunctionId},
                      {"isRenderable", facts.isRenderable()}};
          });

        nlohmann::json const previewSchema = nlohmann::json::parse(R"json({
          "type": "object",
          "required": ["function"],
          "properties": {
            "function": { "type": "string" },
            "minPoint": { "type": "array", "items": { "type": "number" } },
            "maxPoint": { "type": "array", "items": { "type": "number" } }
          }
        })json");

        registry.registerSyncTool(
          {"preview_component",
           "Temporarily render one of your functions as the root output so it can be inspected in "
           "isolation (screenshots, plane intersections, bounds). Pass the function name you "
           "authored; the previous root is saved. Call restore_main when done; the orchestrator "
           "restores automatically at the end of your run.",
           previewSchema,
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              std::string const functionName = args.value("function", "");
              if (functionName.empty())
              {
                  return {{"success", false}, {"error", "function is required"}};
              }
              if (ctx.componentScope.has_value())
              {
                  std::string const & prefix = ctx.componentScope->namespacePrefix;
                  bool allowed = prefix.empty() || functionName.rfind(prefix, 0) == 0;
                  if (!allowed)
                  {
                      for (auto const id : ctx.componentScope->baselineFunctionIds)
                      {
                          if (auto const model = ctx.document->getAssembly()->findModel(id);
                              model && model->getDisplayName().value_or("") == functionName)
                          {
                              allowed = true;
                              break;
                          }
                      }
                  }
                  if (!allowed)
                  {
                      return {{"success", false},
                              {"error", "You can preview only functions you own (prefix '" + prefix
                                          + "') or functions that already existed in the document."}};
                  }
              }
              std::optional<std::array<float, 3>> minPoint;
              std::optional<std::array<float, 3>> maxPoint;
              if (args.contains("minPoint") || args.contains("maxPoint"))
              {
                  std::array<float, 3> minValue{-kDefaultDomainHalfExtent,
                                                -kDefaultDomainHalfExtent,
                                                -kDefaultDomainHalfExtent};
                  std::array<float, 3> maxValue{kDefaultDomainHalfExtent,
                                                kDefaultDomainHalfExtent,
                                                kDefaultDomainHalfExtent};
                  if (!readDomainPoint(args, "minPoint", minValue)
                      || !readDomainPoint(args, "maxPoint", maxValue))
                  {
                      return {{"success", false},
                              {"error", "minPoint and maxPoint must be [x,y,z] number arrays"}};
                  }
                  minPoint = minValue;
                  maxPoint = maxValue;
              }
              std::string previewError;
              if (!applyPreview(ctx, functionName, 0, minPoint, maxPoint, previewError))
              {
                  return {{"success", false}, {"error", previewError}};
              }
              bool const includeBounds = minPoint.has_value() && maxPoint.has_value();
              auto const facts = collectRenderabilityFacts(ctx.document, includeBounds);
              nlohmann::json spatial = spatialContext(*ctx.document);
              if (minPoint && maxPoint)
              {
                  spatial["previewDomainMm"] = {{"min", *minPoint}, {"max", *maxPoint}};
              }
              nlohmann::json res = {{"success", true},
                                     {"previewing", functionName},
                                     {"rootFunctionId", facts.rootFunctionId},
                                     {"isRenderable", facts.isRenderable()},
                                     {"spatialContext", std::move(spatial)}};
              if (auto const assembly = ctx.document->getAssembly())
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  for (auto const & [fid, model] : assembly->getFunctions())
                  {
                      if (model && model->getDisplayName().value_or("") == functionName)
                      {
                          res["functionId"] = fid;
                          break;
                      }
                  }
              }
              if (!facts.modelBounds.empty())
              {
                  res["bounds"] = facts.modelBounds;
                  res["boundsUsable"] = facts.boundsUsable;
                  if (std::isfinite(facts.boundsErrorBound))
                  {
                      res["boundsErrorBoundMm"] = facts.boundsErrorBound;
                  }
              }
              return res;
          });

        registry.registerSyncTool(
          {"restore_main",
           "Restore the root function and evaluation domain saved by preview_component. Safe to "
           "call when no preview is active.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              std::string error;
              if (!restorePreview(ctx, error))
              {
                  return {{"success", false}, {"error", error}};
              }
              return {{"success", true}, {"restored", true}};
          });

        registry.registerSyncTool(
          {"add_part_from_function",
           "Append a new renderable 3MF build item backed by a level set that samples an existing "
           "function (must take a single 'pos' vector input and expose the requested scalar output "
           "channel per 3MF Volumetric Extension 1.0.0 Ch. 4.1.1). Unlike ensure_output_chain, "
           "this always creates an additional part so multiple components can be placed side by "
           "side on the build plate.",
           {{"type", "object"},
            {"required", {"function"}},
            {"properties",
             {{"function",
               {{"type", "string"},
                {"description", "Display name of the existing function to sample."}}},
              {"channel",
               {{"type", "string"},
                {"description", "Scalar output channel name (default: 'shape')."}}},
              {"name",
               {{"type", "string"},
                {"description", "Optional human-readable label for the new part."}}},
              {"positionMm",
               {{"type", "array"},
                {"items", {{"type", "number"}}},
                {"minItems", 3},
                {"maxItems", 3},
                {"description", "Optional build-plate translation [x, y, z] in mm."}}},
              {"minPoint",
               {{"type", "array"},
                {"items", {{"type", "number"}}},
                {"minItems", 3},
                {"maxItems", 3},
                {"description", "Optional evaluation domain min [x, y, z] in mm (default [-50,-50,-50])."}}},
              {"maxPoint",
               {{"type", "array"},
                {"items", {{"type", "number"}}},
                {"minItems", 3},
                {"maxItems", 3},
                {"description", "Optional evaluation domain max [x, y, z] in mm (default [50,50,50])."}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              std::string const functionName = args.value("function", "");
              if (functionName.empty())
              {
                  return {{"success", false}, {"error", "function is required"}};
              }
              std::string const channel = args.value("channel", "shape");
              std::string const partName = args.value("name", "");

              std::array<float, 3> minPoint{-kDefaultDomainHalfExtent,
                                            -kDefaultDomainHalfExtent,
                                            -kDefaultDomainHalfExtent};
              std::array<float, 3> maxPoint{kDefaultDomainHalfExtent,
                                            kDefaultDomainHalfExtent,
                                            kDefaultDomainHalfExtent};
              if (!readDomainPoint(args, "minPoint", minPoint)
                  || !readDomainPoint(args, "maxPoint", maxPoint))
              {
                  return {{"success", false},
                          {"error", "minPoint and maxPoint must be [x,y,z] number arrays"}};
              }
              for (std::size_t i = 0; i < 3; ++i)
              {
                  if (!(minPoint[i] < maxPoint[i]))
                  {
                      return {{"success", false},
                              {"error", "minPoint must be strictly less than maxPoint on every axis"}};
                  }
              }

              std::array<float, 3> positionMm{0.0f, 0.0f, 0.0f};
              if (args.contains("positionMm") && !readDomainPoint(args, "positionMm", positionMm))
              {
                  return {{"success", false},
                          {"error", "positionMm must be a [x,y,z] number array"}};
              }

              // Validate 3MF volumetric levelset qualification against the live assembly first
              // so invalid functions fail before mutating the 3MF model.
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  auto const assembly = ctx.document->getAssembly();
                  nodes::Model * targetModel = nullptr;
                  for (auto const & [fid, model] : assembly->getFunctions())
                  {
                      (void) fid;
                      if (model && model->getDisplayName().value_or("") == functionName)
                      {
                          targetModel = model.get();
                          break;
                      }
                  }
                  if (targetModel == nullptr)
                  {
                      return {{"success", false},
                              {"error", "Function '" + functionName + "' not found in document"}};
                  }
                  auto const outputs = functionOutputs(*targetModel);
                  bool hasScalarChannel = false;
                  for (auto const & [outName, outType] : outputs)
                  {
                      if (outName == channel && outType == "float")
                      {
                          hasScalarChannel = true;
                          break;
                      }
                  }
                  if (!hasScalarChannel)
                  {
                      return {{"success", false},
                              {"error",
                               "Function '" + functionName + "' does not expose scalar output channel '"
                                 + channel + "'"}};
                  }
                  if (!nodes::isQualifiedForLevelset(*targetModel))
                  {
                      // Allow multi-output functions that still have a single 'pos' Float3 input
                      // and the requested scalar output channel.
                      bool singlePosInput = false;
                      auto * beginNode = targetModel->getBeginNode();
                      if (beginNode != nullptr)
                      {
                          auto const & outs = beginNode->getOutputs();
                          singlePosInput = outs.size() == 1u && outs.count("pos") == 1u
                                           && outs.at("pos").getTypeIndex()
                                                == nodes::ParameterTypeIndex::Float3;
                      }
                      if (!singlePosInput)
                      {
                          return {{"success", false},
                                  {"error",
                                   "Function '" + functionName
                                     + "' must take a single vector input named 'pos' to be used "
                                       "as a 3MF level set (3MF Volumetric Extension 1.0.0 Ch. 4.1.1)"}};
                      }
                  }
              }

              try
              {
                  ctx.document->update3mfModel();
                  auto const model3mf = ctx.document->get3mfModel();
                  if (!model3mf)
                  {
                      return {{"success", false}, {"error", "No 3MF model available"}};
                  }
                  auto const function = io::findFunctionResourceByName(model3mf, functionName);
                  if (!function)
                  {
                      return {{"success", false},
                              {"error",
                               "Function '" + functionName + "' was not found in the 3MF model"}};
                  }

                  std::size_t const newBuildItemIndex =
                    static_cast<std::size_t>(model3mf->GetBuildItems()->Count());
                  auto const created = io::addPartFromFunction(
                    model3mf, function, minPoint, maxPoint, nullptr, channel);
                  if (!created.success)
                  {
                      return {{"success", false},
                              {"error",
                               created.error.empty()
                                 ? "Failed to create part from function '" + functionName + "'"
                                 : created.error}};
                  }
                  if (!partName.empty())
                  {
                      if (auto const levelSet = model3mf->GetLevelSetByID(created.levelSetId))
                      {
                          levelSet->SetName(partName);
                      }
                      if (auto const buildItem =
                            io::getBuildItemByIndex(model3mf, newBuildItemIndex))
                      {
                          buildItem->SetPartNumber(partName);
                      }
                  }
                  if (positionMm[0] != 0.0f || positionMm[1] != 0.0f || positionMm[2] != 0.0f)
                  {
                      (void) io::setBuildItemPosition(model3mf, newBuildItemIndex, positionMm);
                  }

                  ctx.document->updateDocumentFrom3mfModel();
                  ctx.document->refreshModelBlocking();
                  ctx.document->refreshPreviewRenderTargetOptions();
                  ctx.cache.invalidate();
                  ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }
                  if (ctx.onSnapshotRequested)
                  {
                      ctx.onSnapshotRequested("add_part_from_function");
                  }

                  nlohmann::json spatial = spatialContext(*ctx.document);
                  std::string createdLabel = partName.empty() ? functionName : partName;
                  for (auto const & entry : spatial["previewTargets"])
                  {
                      if (entry.value("kind", "") == "build_item"
                          && entry.value("buildItemIndex", std::size_t{0}) == newBuildItemIndex)
                      {
                          createdLabel = entry.value("label", createdLabel);
                          break;
                      }
                  }
                  return {{"success", true},
                          {"buildItemIndex", newBuildItemIndex},
                          {"label", createdLabel},
                          {"function", functionName},
                          {"channel", channel},
                          {"positionMm", positionMm},
                          {"domainMm", {{"min", minPoint}, {"max", maxPoint}}},
                          {"previewTargets", spatial["previewTargets"]}};
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false},
                          {"error", std::string("add_part_from_function failed: ") + ex.what()}};
              }
          });

        registry.registerSyncTool(
          {"remove_part",
           "Remove a 3MF build item (for example a temporary testbed part created while "
           "developing a component) without deleting its underlying function definition, so the "
           "component remains callable when integrated into another part. Refuses to remove the "
           "last remaining build item.",
           {{"type", "object"},
            {"properties",
             {{"buildItemIndex",
               {{"type", "integer"},
                {"description", "0-based index of the build item to remove."}}},
              {"target",
               {{"type", "string"},
                {"description",
                 "Label of the build_item target from get_model_summary.scene.previewTargets."}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document)
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              auto model3mf = ctx.document->get3mfModel();
              if (!model3mf)
              {
                  return {{"success", false}, {"error", "No 3MF model loaded"}};
              }

              auto const toLower = [](std::string value)
              {
                  std::transform(value.begin(),
                                 value.end(),
                                 value.begin(),
                                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                  return value;
              };

              std::vector<Lib3MF::PBuildItem> items;
              {
                  auto it = model3mf->GetBuildItems();
                  while (it->MoveNext())
                  {
                      items.push_back(it->GetCurrent());
                  }
              }
              if (items.size() <= 1u)
              {
                  return {{"success", false},
                          {"error", "Cannot remove the last remaining build item in the document"}};
              }

              std::optional<std::size_t> removeIndex;
              std::string removedLabel;
              auto const options = ctx.document->getPreviewRenderTargetOptions();

              if (args.contains("buildItemIndex") && args["buildItemIndex"].is_number_integer())
              {
                  int const rawIdx = args["buildItemIndex"].get<int>();
                  if (rawIdx < 0 || static_cast<std::size_t>(rawIdx) >= items.size())
                  {
                      return {{"success", false},
                              {"error",
                               "buildItemIndex out of range (valid: 0.."
                                 + std::to_string(items.size() - 1u) + ")"}};
                  }
                  removeIndex = static_cast<std::size_t>(rawIdx);
                  for (auto const & opt : options)
                  {
                      if (opt.target.kind == PreviewRenderTarget::Kind::BuildItem
                          && opt.target.buildItemIndex == *removeIndex)
                      {
                          removedLabel = opt.label;
                          break;
                      }
                  }
              }
              else if (args.contains("target") && args["target"].is_string())
              {
                  std::string const wanted = toLower(args["target"].get<std::string>());
                  for (auto const & opt : options)
                  {
                      if (opt.target.kind == PreviewRenderTarget::Kind::BuildItem
                          && toLower(opt.label) == wanted)
                      {
                          if (opt.target.buildItemIndex < items.size())
                          {
                              removeIndex = opt.target.buildItemIndex;
                              removedLabel = opt.label;
                          }
                          break;
                      }
                  }
                  if (!removeIndex.has_value())
                  {
                      return {{"success", false},
                              {"error",
                               "Unknown build_item target '" + args["target"].get<std::string>()
                                 + "'"}};
                  }
              }
              else
              {
                  return {{"success", false},
                          {"error", "Provide either buildItemIndex or target label."}};
              }

              try
              {
                  auto const activeBefore = ctx.document->getPreviewRenderTarget();
                  bool const activeAffected =
                    !activeBefore.isFullDocument() && activeBefore.buildItemIndex >= *removeIndex;

                  model3mf->RemoveBuildItem(items[*removeIndex].get());

                  ctx.document->updateDocumentFrom3mfModel();
                  ctx.document->refreshModelBlocking();
                  ctx.document->refreshPreviewRenderTargetOptions();
                  if (activeAffected)
                  {
                      ctx.document->setPreviewRenderTarget(PreviewRenderTarget{});
                  }
                  ctx.cache.invalidate();
                  ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
                  if (ctx.onDocumentModified)
                  {
                      ctx.onDocumentModified();
                  }
                  if (ctx.onSnapshotRequested)
                  {
                      ctx.onSnapshotRequested("remove_part");
                  }

                  nlohmann::json spatial = spatialContext(*ctx.document);
                  return {{"success", true},
                          {"removedBuildItemIndex", *removeIndex},
                          {"removedLabel", removedLabel},
                          {"activePreviewTarget", spatial["activePreviewTarget"]},
                          {"previewTargets", spatial["previewTargets"]}};
              }
              catch (std::exception const & ex)
              {
                  return {{"success", false},
                          {"error", std::string("remove_part failed: ") + ex.what()}};
              }
          });

        registry.registerSyncTool(
          {"set_preview_target",
           "Switch the active preview target so subsequent capture_viewport and "
           "inspect_plane_intersection calls (and the Preview window dropdown) isolate a single "
           "build item, nested component, or the Full Document. View-only: never modifies 3MF "
           "geometry, saving, export, or slicing. Pass target='full' to restore the full plate.",
           {{"type", "object"},
            {"properties",
             {{"target",
               {{"type", "string"},
                {"description",
                 "'full' / 'Full Document' to show all parts, or a target label from "
                 "get_model_summary.scene.previewTargets."}}},
              {"buildItemIndex",
               {{"type", "integer"},
                {"description", "Select a specific build item by index."}}},
              {"componentPath",
               {{"type", "array"},
                {"items", {{"type", "integer"}}},
                {"description",
                 "Optional nested component indices under buildItemIndex."}}},
              {"showAll",
               {{"type", "boolean"},
                {"description",
                 "When true, clears all hidden targets and resets preview to Full Document."}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document || !ctx.document->getAssembly())
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              auto const toLower = [](std::string value)
              {
                  std::transform(value.begin(),
                                 value.end(),
                                 value.begin(),
                                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                  return value;
              };

              auto const options = ctx.document->getPreviewRenderTargetOptions();
              if (args.value("showAll", false))
              {
                  ctx.document->showAllPreviewTargets();
              }
              else if (args.contains("buildItemIndex") && args["buildItemIndex"].is_number_integer())
              {
                  int const rawIdx = args["buildItemIndex"].get<int>();
                  if (rawIdx < 0)
                  {
                      return {{"success", false}, {"error", "buildItemIndex must be >= 0"}};
                  }
                  PreviewRenderTarget requested;
                  requested.buildItemIndex = static_cast<std::size_t>(rawIdx);
                  if (args.contains("componentPath") && args["componentPath"].is_array()
                      && !args["componentPath"].empty())
                  {
                      requested.kind = PreviewRenderTarget::Kind::Component;
                      for (auto const & elem : args["componentPath"])
                      {
                          if (!elem.is_number_integer() || elem.get<int>() < 0)
                          {
                              return {{"success", false},
                                      {"error", "componentPath entries must be non-negative integers"}};
                          }
                          requested.componentPath.push_back(static_cast<std::size_t>(elem.get<int>()));
                      }
                  }
                  else
                  {
                      requested.kind = PreviewRenderTarget::Kind::BuildItem;
                  }
                  bool found = false;
                  for (auto const & opt : options)
                  {
                      if (opt.target.matchesSelection(requested))
                      {
                          ctx.document->setPreviewRenderTarget(opt.target);
                          found = true;
                          break;
                      }
                  }
                  if (!found)
                  {
                      nlohmann::json valid = nlohmann::json::array();
                      for (auto const & opt : options)
                      {
                          valid.push_back(opt.label);
                      }
                      return {{"success", false},
                              {"error", "Requested buildItemIndex/componentPath was not found"},
                              {"validTargets", std::move(valid)}};
                  }
              }
              else if (args.contains("target") && args["target"].is_string())
              {
                  std::string const rawTarget = args["target"].get<std::string>();
                  std::string const lowerTarget = toLower(rawTarget);
                  if (lowerTarget.empty() || lowerTarget == "full" || lowerTarget == "full document")
                  {
                      ctx.document->setPreviewRenderTarget(PreviewRenderTarget{});
                  }
                  else
                  {
                      std::vector<PreviewRenderTargetOption> matches;
                      for (auto const & opt : options)
                      {
                          if (opt.label == rawTarget || toLower(opt.label) == lowerTarget)
                          {
                              matches.push_back(opt);
                          }
                      }
                      if (matches.empty())
                      {
                          nlohmann::json valid = nlohmann::json::array();
                          for (auto const & opt : options)
                          {
                              valid.push_back(opt.label);
                          }
                          return {{"success", false},
                                  {"error", "Unknown preview target '" + rawTarget + "'"},
                                  {"validTargets", std::move(valid)}};
                      }
                      if (matches.size() > 1u)
                      {
                          return {{"success", false},
                                  {"error",
                                   "Ambiguous preview target label '" + rawTarget
                                     + "'; pass buildItemIndex (and optional componentPath) instead."}};
                      }
                      ctx.document->setPreviewRenderTarget(matches.front().target);
                  }
              }
              else
              {
                  return {{"success", false},
                          {"error",
                           "Provide target ('full' or label), buildItemIndex, or showAll=true."}};
              }

              ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
              ctx.cache.viewportCache.clear();
              ctx.cache.cachedSummaryRevision = std::numeric_limits<std::uint64_t>::max();
              if (ctx.onDocumentModified)
              {
                  ctx.onDocumentModified();
              }
              auto const facts = collectRenderabilityFacts(ctx.document);
              nlohmann::json spatial = spatialContext(*ctx.document);
              return {{"success", true},
                      {"activePreviewTarget", spatial["activePreviewTarget"]},
                      {"isRenderable", facts.isRenderable()},
                      {"previewTargets", spatial["previewTargets"]}};
          });
    }
} // namespace gladius::design::detail
