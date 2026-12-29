#include "DesignToolsInternal.h"

#include "AgentToolOutput.h"
#include "DesignDomain.h"
#include "MainComposition.h"
#include "Renderability.h"
#include "../Document.h"
#include "../ExpressionToGraphConverter.h"
#include "../io/3mf/ResourceIdUtil.h"
#include "../io/3mf/VolumetricScaffold.h"
#include "../ExpressionParser.h"
#include "../ProgramSnippetApplier.h"
#include "../nodes/Assembly.h"
#include "../nodes/IssueList.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <exception>
#include <limits>
#include <optional>
#include <sstream>
#include <string_view>
#include <tuple>

namespace gladius::design::detail
{
    namespace
    {
        /// @brief Validates the specification of a dimensions checklist entry; "" when it is valid.
        std::string validateDimensionsSpecification(nlohmann::json const & specification)
        {
            if (!specification.is_object())
            {
                return "dimensions checklist entries need a specification object";
            }
            if (!specification.contains("dimensionsMm") || !specification["dimensionsMm"].is_array()
                || specification["dimensionsMm"].size() != 3u)
            {
                return "dimensions entries need specification.dimensionsMm as an [x, y, z] array";
            }
            for (auto const & value : specification["dimensionsMm"])
            {
                if (!value.is_number() || !std::isfinite(value.get<double>())
                    || value.get<double>() <= 0.0
                    || value.get<double>() > static_cast<double>(std::numeric_limits<float>::max()))
                {
                    return "specification.dimensionsMm entries must be positive finite numbers";
                }
            }
            auto validOptionalNumber = [&specification](char const * key)
            {
                return !specification.contains(key)
                       || (specification[key].is_number() && std::isfinite(specification[key].get<double>())
                           && specification[key].get<double>() >= 0.0);
            };
            if (!validOptionalNumber("toleranceMm") || !validOptionalNumber("centerToleranceMm"))
            {
                return "specification.toleranceMm and centerToleranceMm must be non-negative numbers";
            }
            if (specification.contains("centerOffsetMm")
                && (!specification["centerOffsetMm"].is_array()
                    || specification["centerOffsetMm"].size() != 3u))
            {
                return "specification.centerOffsetMm must be an [x, y, z] array";
            }
            if (specification.contains("centerOffsetMm") && !specification.contains("centerToleranceMm"))
            {
                return "specification.centerOffsetMm requires centerToleranceMm";
            }
            return "";
        }

        std::string validatePlaneIntersectionSpecification(nlohmann::json const & specification)
        {
            if (!specification.is_object() || !specification.contains("plane")
                || !specification["plane"].is_object())
            {
                return "plane_intersection checklist entries need a specification.plane object";
            }

            auto const & plane = specification["plane"];
            if (plane.contains("preset") && !plane["preset"].is_string())
            {
                return "plane.preset must be a string";
            }
            bool const hasPreset = plane.contains("preset");
            bool const validPreset = hasPreset
                                     && (plane["preset"] == "xy" || plane["preset"] == "xz"
                                         || plane["preset"] == "yz");
            bool const hasOrigin = plane.contains("originMm") && plane["originMm"].is_array()
                                   && plane["originMm"].size() == 3u;
            bool const hasNormal = plane.contains("normal") && plane["normal"].is_array()
                                   && plane["normal"].size() == 3u;
            if (!validPreset && !(hasOrigin && hasNormal))
            {
                return "plane_intersection needs plane.preset (xy, xz, or yz), or both "
                       "plane.originMm and plane.normal arrays of three numbers";
            }
            if (hasPreset && !validPreset)
            {
                return "plane.preset must be one of xy, xz, or yz";
            }
            if (hasOrigin)
            {
                for (auto const & coordinate : plane["originMm"])
                {
                    if (!coordinate.is_number() || !std::isfinite(coordinate.get<double>())
                        || std::abs(coordinate.get<double>())
                             > static_cast<double>(std::numeric_limits<float>::max()))
                    {
                        return "plane.originMm entries must be finite float-range numbers";
                    }
                }
            }
            if (hasNormal)
            {
                double normSquared = 0.0;
                for (auto const & component : plane["normal"])
                {
                    if (!component.is_number())
                    {
                        return "plane.normal entries must be numbers";
                    }
                    double const value = component.get<double>();
                    if (!std::isfinite(value)
                        || std::abs(value) > static_cast<double>(std::numeric_limits<float>::max()))
                    {
                        return "plane.normal entries must be finite float-range numbers";
                    }
                    normSquared += value * value;
                }
                if (!std::isfinite(normSquared) || normSquared <= 1.0e-12)
                {
                    return "plane.normal must not be zero";
                }
            }
            if (plane.contains("offsetMm")
                && (!plane["offsetMm"].is_number()
                    || !std::isfinite(plane["offsetMm"].get<double>())
                    || std::abs(plane["offsetMm"].get<double>())
                         > static_cast<double>(std::numeric_limits<float>::max())))
            {
                return "plane.offsetMm must be a finite float-range number";
            }
            if (plane.contains("spanMm")
                && (!plane["spanMm"].is_number() || !std::isfinite(plane["spanMm"].get<double>())
                    || plane["spanMm"].get<double>() < 0.0
                    || plane["spanMm"].get<double>()
                         > static_cast<double>(std::numeric_limits<float>::max())))
            {
                return "plane.spanMm must be a finite non-negative float-range number";
            }
            for (char const * const dimension : {"width", "height"})
            {
                if (plane.contains(dimension))
                {
                    if (!plane[dimension].is_number())
                    {
                        return std::string("plane.") + dimension + " must be an integer from 64 to 1024";
                    }
                    double const value = plane[dimension].get<double>();
                    if (!std::isfinite(value) || std::floor(value) != value || value < 64.0 || value > 1024.0)
                    {
                        return std::string("plane.") + dimension + " must be an integer from 64 to 1024";
                    }
                }
            }

            constexpr std::array<char const *, 6> kThresholds{
              "minFilledAreaMm2",
              "maxFilledAreaMm2",
              "minContourLengthMm",
              "maxContourLengthMm",
              "minPerimeterToAreaRatio",
              "maxPerimeterToAreaRatio"};
            bool hasThreshold = false;
            for (char const * const key : kThresholds)
            {
                if (!specification.contains(key))
                {
                    continue;
                }
                if (!specification[key].is_number() || !std::isfinite(specification[key].get<double>())
                    || specification[key].get<double>() < 0.0)
                {
                    return std::string("specification.") + key + " must be a non-negative number";
                }
                hasThreshold = true;
            }
            if (!hasThreshold)
            {
                return "plane_intersection needs at least one area, contour-length, or "
                       "perimeter-to-area threshold";
            }
            if (specification.contains("minFilledAreaMm2")
                && specification.contains("maxFilledAreaMm2")
                && specification["minFilledAreaMm2"].get<double>()
                     > specification["maxFilledAreaMm2"].get<double>())
            {
                return "minFilledAreaMm2 must not exceed maxFilledAreaMm2";
            }
            if (specification.contains("minContourLengthMm")
                && specification.contains("maxContourLengthMm")
                && specification["minContourLengthMm"].get<double>()
                     > specification["maxContourLengthMm"].get<double>())
            {
                return "minContourLengthMm must not exceed maxContourLengthMm";
            }
            if (specification.contains("minPerimeterToAreaRatio")
                && specification.contains("maxPerimeterToAreaRatio")
                && specification["minPerimeterToAreaRatio"].get<double>()
                     > specification["maxPerimeterToAreaRatio"].get<double>())
            {
                return "minPerimeterToAreaRatio must not exceed maxPerimeterToAreaRatio";
            }
            return "";
        }
    } // namespace

    std::vector<std::string> readStringArray(nlohmann::json const & value)
    {
        if (value.is_null())
        {
            return {};
        }
        if (value.is_string())
        {
            return {value.get<std::string>()};
        }
        if (!value.is_array())
        {
            return {};
        }
        std::vector<std::string> out;
        out.reserve(value.size());
        for (auto const & entry : value)
        {
            if (entry.is_string())
            {
                out.push_back(entry.get<std::string>());
            }
            else if (entry.is_number() || entry.is_boolean())
            {
                out.push_back(entry.dump());
            }
        }
        return out;
    }

    std::vector<std::string> readStringArray(nlohmann::json const & args, char const * key)
    {
        auto const it = args.find(key);
        return readStringArray(it == args.end() ? nlohmann::json{} : *it);
    }

    std::string validateChecklist(nlohmann::json const & checklist, bool supportsVision)
    {
        if (checklist.is_null() || checklist.is_string())
        {
            return "";
        }
        if (!checklist.is_array())
        {
            return "checklist must be an array";
        }
        for (std::size_t i = 0; i < checklist.size(); ++i)
        {
            auto const & entry = checklist[i];
            if (entry.is_string())
            {
                continue;
            }
            if (!entry.is_object() || !entry.contains("label") || !entry["label"].is_string())
            {
                return "checklist entry " + std::to_string(i) + " needs a string label";
            }
            if (entry.contains("kind") && !parseChecklistKind(entry.value("kind", "")))
            {
                return "unknown checklist kind \"" + entry.value("kind", "") + "\" in entry "
                       + std::to_string(i);
            }
            ChecklistKind const kind = checklistKindFromString(entry.value("kind", "manual"));
            if (kind == ChecklistKind::Visual && !supportsVision)
            {
                return "visual checklist entry " + std::to_string(i) + " (\""
                       + entry.value("label", "")
                       + "\") cannot be verified: the active model has no vision. Use a measurable kind "
                         "(plane_intersection with a specification, dimensions with a tolerance, geometry, "
                         "domain_bounds for the clipping check, interface, manufacturing, renderability), "
                         "or a \"user\" entry signed off through ask_user";
            }
            if (isDeterministic(kind))
            {
                if (entry.value("checked", false))
                {
                    return "deterministic checklist entry " + std::to_string(i) + " (\""
                           + entry.value("label", "")
                           + "\") cannot be marked checked by the model; only validation gates can check it";
                }
                if (entry.contains("evidence") && !entry["evidence"].is_null()
                    && !(entry["evidence"].is_object() && entry["evidence"].empty()))
                {
                    return "deterministic checklist entry " + std::to_string(i) + " (\""
                           + entry.value("label", "")
                           + "\") cannot carry model-supplied evidence; gates record their own evidence";
                }
            }
            if (kind == ChecklistKind::PlaneIntersection)
            {
                if (!entry.contains("specification"))
                {
                    return "plane_intersection checklist entry " + std::to_string(i)
                           + " needs a sampling specification";
                }
                std::string const specError =
                  validatePlaneIntersectionSpecification(entry["specification"]);
                if (!specError.empty())
                {
                    return "invalid plane_intersection checklist entry " + std::to_string(i)
                           + ": " + specError;
                }
            }
            if (kind == ChecklistKind::Dimensions)
            {
                if (!entry.contains("specification"))
                {
                    return "dimensions checklist entry " + std::to_string(i)
                           + " needs a specification with dimensionsMm";
                }
                std::string const specError = validateDimensionsSpecification(entry["specification"]);
                if (!specError.empty())
                {
                    return "invalid dimensions checklist entry " + std::to_string(i) + ": " + specError;
                }
            }
        }
        return "";
    }

    bool parseChecklistEntries(nlohmann::json const & checklist,
                               std::vector<ChecklistEntry> & out,
                               std::string & errorOut,
                               bool supportsVision)
    {
        errorOut = validateChecklist(checklist, supportsVision);
        if (!errorOut.empty())
        {
            return false;
        }
        out.clear();
        if (checklist.is_null())
        {
            return true;
        }
        for (auto const & entry : checklist)
        {
            out.push_back(checklistEntryFromJson(entry));
        }
        return true;
    }

    double readNumber(nlohmann::json const & args, char const * key, double fallback)
    {
        auto const it = args.find(key);
        if (it == args.end())
        {
            return fallback;
        }
        if (it->is_number())
        {
            return it->get<double>();
        }
        if (it->is_string())
        {
            try
            {
                return std::stod(it->get<std::string>());
            }
            catch (std::exception const &)
            {
                return fallback;
            }
        }
        return fallback;
    }

    Evaluation defaultEvaluateConfiguration(DesignGraph const & graph,
                                            DesignCatalogue const & catalogue,
                                            Configuration const & cfg)
    {
        Evaluation eval;
        std::vector<std::string> violations;
        if (catalogue.checkCompatibility(cfg.selectedVariants, violations))
        {
            eval.deterministicPassed.push_back("All selected variants satisfy compatibility rules");
        }
        else
        {
            for (auto const & v : violations)
            {
                eval.deterministicWarnings.push_back("Compatibility violation: " + v);
            }
        }

        if (cfg.selectedVariants.size() >= graph.nodes().size() && !graph.nodes().empty())
        {
            eval.deterministicPassed.push_back("All design nodes have an assigned variant");
        }
        else if (!graph.nodes().empty())
        {
            std::string missing;
            for (auto const & [nodeId, node] : graph.nodes())
            {
                if (cfg.selectedVariants.contains(nodeId))
                {
                    continue;
                }
                if (!missing.empty())
                {
                    missing += ", ";
                }
                missing += nodeId + " (" + node.name + ")";
            }
            eval.deterministicWarnings.push_back(
              "Some design nodes lack a selected variant: " + missing
              + ". Pass a selectedVariants entry for each of them to create_configuration and "
                "activate the result before calling finish_design again.");
        }

        eval.pruningScore = static_cast<double>(eval.deterministicPassed.size()) * 10.0
                            - static_cast<double>(eval.deterministicWarnings.size()) * 15.0;
        return eval;
    }

    bool anyTokenMatches(std::string const & haystack, std::string const & query)
    {
        std::istringstream stream(query);
        std::string token;
        while (stream >> token)
        {
            if (!token.empty() && haystack.find(token) != std::string::npos)
            {
                return true;
            }
        }
        return false;
    }

    std::string gapsAsText(std::vector<ChecklistGap> const & gaps)
    {
        std::ostringstream out;
        for (auto const & gap : gaps)
        {
            if (!out.str().empty())
            {
                out << "; ";
            }
            out << gap.todoId << "[" << gap.index << "] " << toString(gap.kind);
            if (!gap.scopeNodeId.empty())
            {
                out << "@" << gap.scopeNodeId;
            }
            out << " '" << gap.label << "'";
            if (!gap.reason.empty())
            {
                out << " - " << gap.reason;
            }
        }
        return out.str();
    }

    namespace
    {
        /// @brief Rubric keys sort and dedupe so an unchanged rubric hashes to one key
        [[nodiscard]] std::string rubricKeyOf(std::vector<std::string> const & rubric)
        {
            std::vector<std::string> sorted = rubric;
            std::sort(sorted.begin(), sorted.end());
            sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
            std::ostringstream key;
            for (auto const & item : sorted)
            {
                key << item << '\n';
            }
            return key.str();
        }
    } // namespace

    nlohmann::json visualVerdictAsJson(VisualJudgeResult const & verdict)
    {
        nlohmann::json json = {{"available", verdict.available},
                               {"passes", verdict.passes},
                               {"confidence", verdict.confidence},
                               {"observed", verdict.observed},
                               {"issues", verdict.issues},
                               {"error", verdict.error},
                               {"fromCache", verdict.fromCache},
                               {"abortedNotRenderable", verdict.abortedNotRenderable}};
        if (verdict.usage.isReported())
        {
            json["usage"] = {{"inputTokens", verdict.usage.inputTokens},
                             {"outputTokens", verdict.usage.outputTokens},
                             {"cacheReadTokens", verdict.usage.cacheReadTokens},
                             {"cacheWriteTokens", verdict.usage.cacheWriteTokens}};
        }
        if (!verdict.hint.empty())
        {
            json["hint"] = verdict.hint;
        }
        if (!verdict.abortEvidence.empty())
        {
            json["abortEvidence"] = verdict.abortEvidence;
        }
        return json;
    }

    std::string visualReviewBlocker(DesignToolContext const & ctx, nlohmann::json & evidence)
    {
        if (ctx.document == nullptr)
        {
            // Nothing to measure: a host that still provides captures (a headless harness or a
            // preview renderer) keeps its existing behaviour instead of being blocked here.
            return {};
        }
        // Compile errors first: their messages and fix suggestions are the most specific guidance
        // the caller can get, and any geometry rendered from them is stale.
        nlohmann::json programErrors = nlohmann::json::object();
        if (attachProgramValidationIfInvalid(ctx.document, programErrors))
        {
            evidence = {{"validationErrors", programErrors.value("validationErrors",
                                                                nlohmann::json::array())}};
            return "The program does not compile (" +
                   std::to_string(programErrors.value("validationErrorCount", 0)) +
                   " validation error(s))";
        }
        auto const facts = collectRenderabilityFacts(ctx.document);
        if (!facts.isRenderable())
        {
            nlohmann::json blockers = nlohmann::json::array();
            for (auto const & blocker : facts.blockers)
            {
                blockers.push_back({{"code", blocker.code},
                                    {"message", blocker.message},
                                    {"fix", blocker.fix}});
            }
            evidence = {{"renderabilityBlockers", std::move(blockers)}};
            return "The model does not render: " + facts.blockersAsText();
        }
        // The scene renders but its extent is not trustworthy, so every view would be framed on an
        // unknown or clipped box and a verdict on it would be meaningless.
        if (auto const failure = ctx.document->getBoundsFailure(); failure.has_value())
        {
            evidence = nlohmann::json::array({{{"boundsWarning", failure->toText()}}});
            return "The model has no usable bounding box: " + failure->toText();
        }
        return {};
    }

    coro::task<VisualJudgeResult> runVisualReview(DesignToolContext & ctx,
                                                  std::vector<std::string> const & visualRubric)
    {
        VisualJudgeResult verdict;
        if (!ctx.visualJudge || !ctx.captureViewport)
        {
            verdict.error = "Vision judge or viewport capture is unavailable";
            co_return verdict;
        }
        // Abort before spending a vision call: an uncompilable or empty scene judges to nothing,
        // and the caller already has the blockers and their fixes.
        nlohmann::json blockerEvidence = nlohmann::json::array();
        if (std::string const blocker = visualReviewBlocker(ctx, blockerEvidence);
            !blocker.empty())
        {
            verdict.abortedNotRenderable = true;
            verdict.error = blocker;
            verdict.abortEvidence = std::move(blockerEvidence);
            verdict.hint = "The model cannot be judged visually yet. Apply the named fix, verify "
                           "with get_model_summary, then request the review again.";
            co_return verdict;
        }
        std::string const rubricKey = rubricKeyOf(visualRubric) + "|" + ctx.userRequest;
        std::size_t const refCount = ctx.graph.referenceImages().size();
        for (auto const & entry : ctx.cache.verdictCache)
        {
            if (entry.revision == ctx.cache.assemblyRevision && entry.rubricKey == rubricKey
                && entry.referenceCount == refCount)
            {
                VisualJudgeResult cached = entry.verdict;
                cached.fromCache = true;
                co_return cached;
            }
        }

        std::vector<std::string> reqDescriptions;
        reqDescriptions.reserve(ctx.graph.requirements().size());
        for (auto const & req : ctx.graph.requirements())
        {
            reqDescriptions.push_back(req.description);
        }
        std::vector<std::pair<std::string, std::vector<std::byte>>> views;
        std::vector<std::pair<std::string, nlohmann::json>> viewFraming;
        std::size_t const buildItemCount =
          ctx.document != nullptr ? ctx.document->getBuildItems().size() : 0u;
        {
            ScopedFullPreviewTarget const fullPreviewGuard(ctx.document);
            for (char const * preset : {"isometric", "front", "top", "side"})
            {
                ViewportCaptureResult capture;
                if (ctx.document != nullptr)
                {
                    ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
                }
                std::uint64_t const currentPreviewRevision =
                  ctx.document != nullptr ? ctx.document->previewTargetRevision() : 0u;
                bool fromCache = false;
                for (auto const & entry : ctx.cache.viewportCache)
                {
                    if (entry.revision == ctx.cache.assemblyRevision
                        && entry.previewRevision == currentPreviewRevision && entry.width == 512
                        && entry.height == 512 && entry.cameraPreset == preset
                        && entry.projection == compute::ProjectionMode::Orthographic)
                    {
                        capture = entry.result;
                        fromCache = true;
                        break;
                    }
                }
                if (!fromCache)
                {
                    capture = co_await ctx.captureViewport(
                      512, 512, preset, compute::ProjectionMode::Orthographic);
                    if (!capture.png.empty())
                    {
                        ctx.cache.viewportCache.push_back({ctx.cache.assemblyRevision,
                                                           currentPreviewRevision,
                                                           512,
                                                           512,
                                                           preset,
                                                           compute::ProjectionMode::Orthographic,
                                                           capture});
                    }
                }
                if (!capture.png.empty())
                {
                    if (buildItemCount > 1u && capture.framing.is_object())
                    {
                        capture.framing["previewTarget"] = "Full Document";
                        capture.framing["buildItemCount"] = buildItemCount;
                    }
                    views.emplace_back(preset, std::move(capture.png));
                    viewFraming.emplace_back(preset, std::move(capture.framing));
                }
            }
        }
        if (views.empty())
        {
            verdict.error = "Viewport capture produced no images";
            co_return verdict;
        }

        ++ctx.visualReviewsUsed;
        VisualJudgeResult const fresh = co_await ctx.visualJudge(ctx.graph.goal(),
                                                                ctx.userRequest,
                                                                reqDescriptions,
                                                                visualRubric,
                                                                views,
                                                                viewFraming,
                                                                ctx.graph.referenceImages());
        ctx.visualReviewUsage.accumulate(fresh.usage);
        if (fresh.available)
        {
            ctx.cache.verdictCache.push_back(
              {ctx.cache.assemblyRevision, rubricKey, refCount, fresh});
        }
        co_return fresh;
    }

    coro::task<std::string> milestoneVisualReview(DesignToolContext & ctx,
                                                  std::string const & milestoneId)
    {
        if (!ctx.milestoneVisualReviewEnabled || !ctx.visualJudge || !ctx.captureViewport)
        {
            co_return std::string{};
        }
        if (ctx.maxVisualReviews != 0 && ctx.visualReviewsUsed >= ctx.maxVisualReviews)
        {
            co_return std::string{"Visual review budget exhausted; no new review at this milestone."};
        }
        std::vector<std::string> rubric;
        if (ctx.todos != nullptr)
        {
            for (auto const & item : ctx.todos->items())
            {
                for (auto const & entry : item.checklist)
                {
                    if (entry.kind == ChecklistKind::Visual && !entry.checked)
                    {
                        rubric.push_back(entry.label);
                    }
                }
            }
        }
        // Issues the judge already reported at an earlier milestone, for the unchanged check.
        std::vector<std::string> previousIssues;
        for (auto const & milestone : ctx.graph.plan().milestones())
        {
            if (milestone.id == milestoneId || !milestone.visualChecked)
            {
                continue;
            }
            previousIssues.insert(previousIssues.end(),
                                  milestone.visualIssues.begin(),
                                  milestone.visualIssues.end());
        }

        VisualJudgeResult const verdict = co_await runVisualReview(ctx, rubric);
        std::ostringstream out;
        if (verdict.abortedNotRenderable || !verdict.available)
        {
            out << "Independent visual check at milestone " << milestoneId
                << " was skipped: " << verdict.error;
            if (!verdict.hint.empty())
            {
                out << " " << verdict.hint;
            }
            co_return out.str();
        }
        (void)ctx.graph.plan().recordVisualVerdict(milestoneId,
                                                   verdict.passes,
                                                   verdict.issues);
        if (auto const active = ctx.graph.activeConfiguration(); active.has_value())
        {
            recordVisualVerdict(ctx.graph, active->id, verdict);
        }
        out << "Independent visual check at milestone " << milestoneId << ": "
            << (verdict.passes ? "PASS" : "FAIL") << ". Observed: " << verdict.observed;
        for (auto const & issue : verdict.issues)
        {
            out << "\n- " << issue;
        }
        std::vector<std::string> unchanged;
        for (auto const & issue : verdict.issues)
        {
            if (std::find(previousIssues.begin(), previousIssues.end(), issue)
                != previousIssues.end())
            {
                unchanged.push_back(issue);
            }
        }
        if (!unchanged.empty())
        {
            out << "\nUnchanged since an earlier milestone (repeating the same edit will not "
                   "change these):";
            for (auto const & issue : unchanged)
            {
                out << "\n- " << issue;
            }
        }
        if (!verdict.passes)
        {
            out << "\nFix these before calling finish_design; the verdict is advisory but a failed "
                   "check is a reason to improve the geometry.";
        }
        co_return out.str();
    }

    void recordVisualVerdict(DesignGraph & graph,
                             std::string const & configurationId,
                             VisualJudgeResult const & verdict)
    {
        if (!verdict.available)
        {
            return;
        }
        auto const & configs = graph.configurations();
        auto cfgIt = configs.find(configurationId);
        if (cfgIt == configs.end())
        {
            return;
        }
        Evaluation eval = cfgIt->second.evaluation;
        eval.subjectiveNotes.push_back(
          std::string("Visual judge ") + (verdict.passes ? "PASS" : "FAIL")
          + " (confidence " + std::to_string(verdict.confidence) + "): " + verdict.observed);
        for (auto const & issue : verdict.issues)
        {
            eval.subjectiveNotes.push_back("Visual judge issue: " + issue);
        }
        (void) graph.setConfigurationEvaluation(configurationId, std::move(eval));
    }

    bool isGraphFinishReady(DesignGraph const & graph)
    {
        auto const active = graph.activeConfiguration();
        if (!active.has_value())
        {
            return false;
        }
        return std::all_of(graph.nodes().begin(),
                           graph.nodes().end(),
                           [&active](auto const & node)
                           { return active->selectedVariants.contains(node.first); });
    }

    void autoCompleteDesignGraph(DesignToolContext & ctx)
    {
        if (ctx.graph.nodes().empty())
        {
            ctx.graph.addNode(DesignNodeType::Component, "Model");
        }

        std::unordered_map<std::string, std::string> selectedVariants;
        for (auto const & [nodeId, node] : ctx.graph.nodes())
        {
            std::string variantId;
            for (auto const & [id, variant] : ctx.graph.variants())
            {
                if (variant.nodeId == nodeId && variant.status != DesignStatus::Rejected)
                {
                    variantId = id;
                    break;
                }
            }
            if (variantId.empty())
            {
                variantId = ctx.graph.createVariant(nodeId,
                                                    node.name,
                                                    "Derived from the applied program by finish_design.",
                                                    FidelityLevel::Detailed);
            }
            selectedVariants.emplace(nodeId, std::move(variantId));
        }

        std::string const configurationId =
          ctx.graph.createConfiguration("Applied program", std::move(selectedVariants));
        (void)ctx.graph.activateConfiguration(configurationId);
    }

    std::string functionGeometryChannel(nodes::Assembly & assembly, int functionId)
    {
        auto const model = assembly.findModel(static_cast<ResourceId>(functionId));
        if (!model)
        {
            return {};
        }
        auto * endNode = model->getEndNode();
        if (!endNode)
        {
            return {};
        }
        // The End node's parameters are the function's outputs. A scalar named shape is the
        // canonical geometry output, but a plain float function exposes its single value as
        // result: both are a samplable signed distance, and the level set channel follows the name.
        auto const isFloat = [endNode](char const * name)
        {
            auto const * parameter = endNode->getParameter(name);
            return parameter != nullptr
                   && parameter->getTypeIndex() == nodes::ParameterTypeIndex::Float;
        };
        if (isFloat(nodes::FieldNames::Shape))
        {
            return nodes::FieldNames::Shape;
        }
        if (isFloat(nodes::FieldNames::Result))
        {
            return nodes::FieldNames::Result;
        }
        return {};
    }

    bool functionReturnsShape(nodes::Assembly & assembly, int functionId)
    {
        return !functionGeometryChannel(assembly, functionId).empty();
    }

    int pickOutputChainFunction(Lib3MF::PModel const & model)
    {
        if (auto const bound = findRootFunctionId(model); bound != 0)
        {
            return static_cast<int>(bound);
        }

        std::vector<int> candidates;
        try
        {
            auto functions = model->GetFunctions();
            while (functions->MoveNext())
            {
                auto const function = functions->GetCurrentFunction();
                if (!function)
                {
                    continue;
                }
                auto const displayName = function->GetDisplayName();
                if (displayName.empty())
                {
                    continue;
                }
                auto const id = static_cast<int>(function->GetModelResourceID());
                if (displayName == "main")
                {
                    return id;
                }
                candidates.push_back(id);
            }
        }
        catch (Lib3MF::ELib3MFException const &)
        {
            return 0;
        }

        return candidates.size() == 1 ? candidates.front() : 0;
    }

    bool readDomainPoint(nlohmann::json const & args,
                         char const * field,
                         std::array<float, 3> & out)
    {
        if (!args.contains(field))
        {
            return true;
        }
        auto const & value = args.at(field);
        if (!value.is_array() || value.size() != 3)
        {
            return false;
        }
        for (std::size_t i = 0; i < 3; ++i)
        {
            if (!value[i].is_number())
            {
                return false;
            }
            out[i] = value[i].get<float>();
        }
        return true;
    }

    bool checkComponentScope(DesignToolContext const & ctx,
                             std::string const & snippet,
                             std::string & errorOut)
    {
        if (!ctx.componentScope.has_value() || ctx.componentScope->namespacePrefix.empty())
        {
            return true;
        }
        std::string const & prefix = ctx.componentScope->namespacePrefix;
        std::istringstream lines{snippet};
        std::string line;
        while (std::getline(lines, line))
        {
            constexpr std::string_view header = "// Function: ";
            if (line.rfind(header, 0) != 0)
            {
                continue;
            }
            std::string const rest = line.substr(header.size());
            std::size_t const separator = rest.find(" (ID:");
            std::string const name = separator == std::string::npos ? rest : rest.substr(0, separator);
            if (name.empty())
            {
                continue;
            }
            if (name == "main")
            {
                errorOut = "Function 'main' is owned by the orchestrator and cannot be edited by a "
                            "component. Put the geometry in a function named with the prefix '"
                            + prefix + "' and let the integrator wire it.";
                return false;
            }
            if (name.rfind(prefix, 0) != 0)
            {
                errorOut = "Function '" + name + "' is outside this component's namespace. Name "
                           "every function you define with the prefix '" + prefix
                           + "' (for example '" + prefix + "_helper'), so it cannot collide with "
                             "another component's work.";
                return false;
            }
        }
        return true;
    }

    std::string autoQualifyCalls(std::string const & snippet,
                                  std::vector<std::string> const & errorMessages)
    {
        std::string out = snippet;
        constexpr std::string_view marker = "must be qualified as '";
        for (auto const & message : errorMessages)
        {
            auto const pos = message.find(marker);
            if (pos == std::string::npos)
            {
                continue;
            }
            auto const start = pos + marker.size();
            auto const end = message.find('\'', start);
            if (end == std::string::npos)
            {
                continue;
            }
            std::string const qualified = message.substr(start, end - start);
            auto const separator = qualified.rfind('_');
            if (separator == std::string::npos || separator == 0)
            {
                continue;
            }
            std::string const name = qualified.substr(0, separator);
            std::string const search = name + "(";
            std::string const replace = qualified + "(";
            std::size_t cursor = 0;
            while ((cursor = out.find(search, cursor)) != std::string::npos)
            {
                out.replace(cursor, search.size(), replace);
                cursor += replace.size();
            }
        }
        return out;
    }

    namespace
    {
        /// @brief One `// Function: name (ID: n)` header found in a snippet
        struct SnippetHeader
        {
            std::size_t lineStart = 0;
            std::size_t lineEnd = 0;
            std::string name;
            unsigned id = 0;
        };

        [[nodiscard]] std::vector<SnippetHeader> findHeaders(std::string const & snippet)
        {
            std::vector<SnippetHeader> headers;
            std::size_t lineStart = 0;
            while (lineStart < snippet.size())
            {
                auto const lineEnd = snippet.find('\n', lineStart);
                std::string const line = snippet.substr(
                  lineStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart);
                constexpr std::string_view marker = "// Function: ";
                if (line.rfind(marker, 0) == 0)
                {
                    SnippetHeader header;
                    header.lineStart = lineStart;
                    header.lineEnd = lineEnd == std::string::npos ? snippet.size() : lineEnd;
                    std::string const rest = line.substr(marker.size());
                    auto const idPos = rest.rfind(" (ID: ");
                    if (idPos == std::string::npos)
                    {
                        header.name = rest;
                    }
                    else
                    {
                        header.name = rest.substr(0, idPos);
                        try
                        {
                            header.id = static_cast<unsigned>(
                              std::stoul(rest.substr(idPos + 6)));
                        }
                        catch (std::exception const &)
                        {
                            header.id = 0;
                        }
                    }
                    headers.push_back(std::move(header));
                }
                if (lineEnd == std::string::npos)
                {
                    break;
                }
                lineStart = lineEnd + 1;
            }
            return headers;
        }

        /// @brief True when `c` can be part of an identifier
        [[nodiscard]] bool isIdentifierChar(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
        }

        /// @brief Replace every call `from(` that is not already part of a longer identifier
        void replaceCalls(std::string & text, std::string const & from, std::string const & to)
        {
            std::size_t cursor = 0;
            while ((cursor = text.find(from + "(", cursor)) != std::string::npos)
            {
                bool const qualified =
                  cursor > 0 && isIdentifierChar(text[cursor - 1]);
                if (!qualified)
                {
                    text.replace(cursor, from.size(), to);
                    cursor += to.size();
                }
                else
                {
                    cursor += from.size();
                }
            }
        }

        /// @brief Replace every call `name(` or `name_<id>(` with `to(`
        /// @details A snippet may call a function by its bare name or by a stale qualified id
        ///          (the agent guesses ids); rewriting both to the one surviving id keeps the
        ///          call graph pointing at a single function instead of an old duplicate.
        void replaceCallsOfAnyId(std::string & text,
                                 std::string const & name,
                                 std::string const & to)
        {
            std::size_t cursor = 0;
            while ((cursor = text.find(name, cursor)) != std::string::npos)
            {
                if (cursor > 0 && isIdentifierChar(text[cursor - 1]))
                {
                    cursor += name.size();
                    continue;
                }
                std::size_t calleeEnd = cursor + name.size();
                if (calleeEnd < text.size() && text[calleeEnd] == '_')
                {
                    std::size_t digitsEnd = calleeEnd + 1;
                    while (digitsEnd < text.size()
                           && std::isdigit(static_cast<unsigned char>(text[digitsEnd])) != 0)
                    {
                        ++digitsEnd;
                    }
                    if (digitsEnd > calleeEnd + 1 && digitsEnd < text.size()
                        && text[digitsEnd] == '(')
                    {
                        calleeEnd = digitsEnd;
                    }
                }
                if (calleeEnd < text.size() && text[calleeEnd] == '(')
                {
                    text.replace(cursor, calleeEnd - cursor, to);
                    cursor += to.size();
                }
                else
                {
                    cursor += name.size();
                }
            }
        }
    } // namespace

    std::string normalizeScopedSnippet(DesignToolContext & ctx, std::string const & snippet)
    {
        if (!ctx.componentScope.has_value() || ctx.componentScope->namespacePrefix.empty()
            || ctx.document == nullptr || ctx.document->getAssembly() == nullptr)
        {
            return snippet;
        }
        std::string const & prefix = ctx.componentScope->namespacePrefix;
        auto const assembly = ctx.document->getAssembly();

        std::map<std::string, unsigned> idByName;
        unsigned maxId = ctx.graph.functionIdHighWater();
        for (auto const & [fid, model] : assembly->getFunctions())
        {
            maxId = std::max(maxId, static_cast<unsigned>(fid));
            if (!model)
            {
                continue;
            }
            auto const name = model->getDisplayName().value_or("");
            if (name.empty())
            {
                continue;
            }
            auto const it = idByName.find(name);
            if (it == idByName.end() || fid > it->second)
            {
                idByName[name] = fid;
            }
        }

        auto headers = findHeaders(snippet);
        if (headers.empty())
        {
            return snippet;
        }

        std::string out = snippet;
        std::map<std::string, unsigned> remapByName;
        for (auto const & header : headers)
        {
            if (header.name.empty() || header.name == "main")
            {
                continue;
            }
            if (header.name.rfind(prefix, 0) != 0)
            {
                continue;
            }
            unsigned target = header.id;
            if (auto const existing = idByName.find(header.name); existing != idByName.end())
            {
                target = existing->second;
            }
            else
            {
                // A component never chooses a raw function ID: allocate a fresh one from the
                // monotonic high-water mark so rollbacks and retries cannot hand out an ID that
                // another component or an earlier attempt still references.
                target = ++maxId;
            }
            // Remember the resolved id so a second header with the same name in the same
            // snippet maps to the same function instead of minting another duplicate.
            idByName[header.name] = target;
            remapByName[header.name] = target;
            if (target != header.id)
            {
                std::string const oldHeader =
                  "// Function: " + header.name + " (ID: " + std::to_string(header.id) + ")";
                std::string const newHeader =
                  "// Function: " + header.name + " (ID: " + std::to_string(target) + ")";
                auto pos = out.find(oldHeader);
                while (pos != std::string::npos)
                {
                    out.replace(pos, oldHeader.size(), newHeader);
                    pos = out.find(oldHeader, pos + newHeader.size());
                }
            }
        }
        ctx.graph.raiseFunctionIdHighWater(maxId);
        for (auto const & [name, target] : remapByName)
        {
            // One pass per name rewrites both the bare and every stale qualified call form to
            // the surviving id, so a later header can never redirect an earlier call.
            replaceCallsOfAnyId(out, name, name + "_" + std::to_string(target));
        }
        return out;
    }

    std::string componentNamespace(DesignGraph const & graph,
                                   std::string const & nodeId,
                                   std::string const & nodeName)
    {
        std::string slug;
        for (unsigned char c : nodeName)
        {
            if (std::isalnum(c) != 0)
            {
                slug.push_back(static_cast<char>(std::tolower(c)));
            }
            else if (!slug.empty() && slug.back() != '_')
            {
                slug.push_back('_');
            }
        }
        while (!slug.empty() && slug.back() == '_')
        {
            slug.pop_back();
        }
        if (slug.empty())
        {
            slug = "part";
        }
        // No graph index in the name: it changed whenever a node was inserted before this one,
        // so reusing a function from an earlier run became a guessing game. A numeric suffix is
        // only added when another component already owns the name.
        auto const isTaken = [&graph, &nodeId](std::string const & candidate)
        {
            for (auto const & [id, node] : graph.nodes())
            {
                if (id != nodeId && node.functionNamespace == candidate)
                {
                    return true;
                }
            }
            return false;
        };
        std::string candidate = slug;
        for (std::size_t suffix = 2; isTaken(candidate); ++suffix)
        {
            candidate = slug + "_" + std::to_string(suffix);
        }
        return candidate;
    }

    namespace
    {
        /// @brief Wire the level set/domain to the root function at the given corners
        bool wirePreviewDomain(DesignToolContext & ctx,
                               std::array<float, 3> const & minPoint,
                               std::array<float, 3> const & maxPoint,
                               std::string & errorOut)
        {
            if (ctx.document == nullptr || ctx.document->getAssembly() == nullptr)
            {
                errorOut = "No active document";
                return false;
            }
            auto const facts = collectRenderabilityFacts(ctx.document);
            if (facts.rootFunctionId == 0)
            {
                errorOut = "The previewed function is not consumed by the root output";
                return false;
            }
            // The graph inspection and mutation below run under the assembly token.
            // updateDocumentFrom3mfModel() and refreshModelBlocking() acquire their own
            // locks, so the token is scoped to this lambda: holding it across those calls
            // would make the same thread re-lock the non-recursive assembly mutex.
            auto wireResult = [&]()
            {
                auto const assemblyToken = ctx.document->waitForAssemblyToken();
                auto const model = ctx.document->get3mfModel();
                if (!model)
                {
                    return false;
                }
                auto function = io::findFunctionResource(
                  model, static_cast<ResourceId>(facts.rootFunctionId));
                std::string const channel = functionGeometryChannel(*ctx.document->getAssembly(),
                                                                    facts.rootFunctionId);
                if (!function || channel.empty())
                {
                    return false;
                }
                (void) io::reconcileVolumetricOutputChain(model,
                                                          function,
                                                          minPoint,
                                                          maxPoint,
                                                          ctx.document->getSharedLogger(),
                                                          /*replaceDomain=*/true,
                                                          channel);
                return true;
            }();
            if (!wireResult)
            {
                errorOut = "No 3MF model available or the previewed function has no scalar "
                           "geometry output";
                return false;
            }
            ctx.document->updateDocumentFrom3mfModel();
            ctx.document->rebuildResourceDependencyGraph();
            ctx.document->refreshModelBlocking();
            ctx.document->markFileAsChanged();
            ctx.document->signalStructuralEdit();
            ctx.cache.invalidate();
            return true;
        }
        /// @brief Reads the current level-set domain box; false when there is none
        bool readLevelSetDomain(Lib3MF::PModel const & model,
                                std::array<float, 3> & minPoint,
                                std::array<float, 3> & maxPoint)
        {
            if (!model)
            {
                return false;
            }
            auto iter = model->GetResources();
            while (iter->MoveNext())
            {
                auto const levelSet =
                  std::dynamic_pointer_cast<Lib3MF::CLevelSet>(iter->GetCurrent());
                if (!levelSet)
                {
                    continue;
                }
                auto const mesh = levelSet->GetMesh();
                if (!mesh)
                {
                    continue;
                }
                std::vector<Lib3MF::sPosition> vertices;
                mesh->GetVertices(vertices);
                if (vertices.empty())
                {
                    continue;
                }
                minPoint = {vertices.front().m_Coordinates[0],
                            vertices.front().m_Coordinates[1],
                            vertices.front().m_Coordinates[2]};
                maxPoint = minPoint;
                for (auto const & vertex : vertices)
                {
                    for (std::size_t axis = 0; axis < 3; ++axis)
                    {
                        minPoint[axis] = std::min(minPoint[axis], vertex.m_Coordinates[axis]);
                        maxPoint[axis] = std::max(maxPoint[axis], vertex.m_Coordinates[axis]);
                    }
                }
                return true;
            }
            return false;
        }
    } // namespace

    bool applyPreview(DesignToolContext & ctx,
                      std::string const & functionName,
                      unsigned functionId,
                      std::optional<std::array<float, 3>> minPoint,
                      std::optional<std::array<float, 3>> maxPoint,
                      std::string & errorOut)
    {
        if (ctx.document == nullptr || ctx.document->getAssembly() == nullptr)
        {
            errorOut = "No active document";
            return false;
        }
        if (!ctx.previewGuard.active)
        {
            auto const token = ctx.document->waitForAssemblyToken();
            std::string const listing =
              ExpressionToGraphConverter::convertProgramToSnippet(*ctx.document->getAssembly());
            ctx.previewGuard.mainSnippet =
              agent_tool_output::filterProgramListing(listing, {"main"});
            ctx.previewGuard.active = true;
        }
        ComposedComponent component;
        component.functionName = functionName;
        component.functionId = functionId;
        if (!composeMain3FromInterfaces(*ctx.document, {component}, errorOut))
        {
            return false;
        }
        if (minPoint.has_value() && maxPoint.has_value())
        {
            if (!ctx.previewGuard.hasDomain)
            {
                // Save the domain the document had before the preview, so restore returns to it
                // rather than leaving the preview's probe box behind.
                std::array<float, 3> originalMin{};
                std::array<float, 3> originalMax{};
                if (readLevelSetDomain(ctx.document->get3mfModel(), originalMin, originalMax))
                {
                    ctx.previewGuard.hasDomain = true;
                    ctx.previewGuard.minPoint = originalMin;
                    ctx.previewGuard.maxPoint = originalMax;
                }
            }
            if (!wirePreviewDomain(ctx, *minPoint, *maxPoint, errorOut))
            {
                return false;
            }
        }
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
        return true;
    }

    bool restorePreview(DesignToolContext & ctx, std::string & errorOut)
    {
        if (!ctx.previewGuard.active)
        {
            return true;
        }
        if (ctx.document == nullptr || ctx.document->getAssembly() == nullptr)
        {
            errorOut = "No active document to restore";
            return false;
        }
        if (!ctx.previewGuard.mainSnippet.empty())
        {
            auto const token = ctx.document->waitForAssemblyToken();
            ExpressionParser parser;
            auto const report = ProgramSnippetApplier::apply(ctx.previewGuard.mainSnippet,
                                                             *ctx.document->getAssembly(),
                                                             parser);
            if (!report.failed.empty())
            {
                errorOut = "Could not restore the root function: " + report.failed.front().message;
                return false;
            }
        }
        ctx.document->update3mfModel();
        ctx.document->rebuildResourceDependencyGraph();
        ctx.document->refreshModelBlocking();
        if (ctx.previewGuard.hasDomain)
        {
            std::string domainError;
            (void) wirePreviewDomain(
              ctx, ctx.previewGuard.minPoint, ctx.previewGuard.maxPoint, domainError);
        }
        ctx.document->markFileAsChanged();
        ctx.document->signalStructuralEdit();
        ctx.cache.invalidate();
        ctx.previewGuard = {};
        if (ctx.onDocumentModified)
        {
            ctx.onDocumentModified();
        }
        return true;
    }

    std::optional<nlohmann::json> planEditBlocker(DesignToolContext const & ctx)
    {
        if (!ctx.requireDesignPlanBeforeEdit || !ctx.graph.plan().empty())
        {
            return std::nullopt;
        }
        return nlohmann::json{
          {"success", false},
          {"error",
           "No design plan exists yet. Call create_design_plan first with your intent and 1-6 "
           "short steps (title + doneWhen). Step 1 activates automatically."}};
    }

    void notifyDesignStateChanged(DesignToolContext & ctx,
                                  std::optional<DesignPhase> targetPhase)
    {
        if (targetPhase.has_value())
        {
            DesignPhase const current = ctx.graph.phase();
            if (current != DesignPhase::Complete)
            {
                if (*targetPhase == DesignPhase::Complete
                    || static_cast<int>(*targetPhase) > static_cast<int>(current)
                    || (*targetPhase == DesignPhase::Validate
                        && current == DesignPhase::DevelopComponents)
                    || (*targetPhase == DesignPhase::DevelopComponents
                        && current == DesignPhase::Validate))
                {
                    ctx.graph.setPhase(*targetPhase);
                }
            }
        }
        if (ctx.onDesignStateChanged)
        {
            ctx.onDesignStateChanged();
        }
    }

    namespace
    {
        char const * issueTypeName(nodes::IssueType type) noexcept
        {
            switch (type)
            {
              case nodes::IssueType::MissingConnection:
                  return "MissingConnection";
              case nodes::IssueType::TypeMismatch:
                  return "TypeMismatch";
              case nodes::IssueType::InvalidReference:
                  return "InvalidReference";
              case nodes::IssueType::CyclicDependency:
                  return "CyclicDependency";
              case nodes::IssueType::FunctionNotFound:
                  return "FunctionNotFound";
              case nodes::IssueType::GraphSyncError:
                  return "GraphSyncError";
            }
            return "Unknown";
        }
    } // namespace

    namespace
    {
        std::string clipValidationText(std::string const & text, std::size_t maxChars)
        {
            if (text.size() <= maxChars)
            {
                return text;
            }
            return text.substr(0, maxChars) + "...";
        }

        struct GroupedIssue
        {
            nodes::ValidationIssue issue;
            std::size_t occurrences = 0;
        };
    } // namespace

    std::string validationIssueSignature(nodes::ValidationIssue const & issue)
    {
        return std::string{issueTypeName(issue.type)} + '|' + std::to_string(issue.modelId)
               + '|' + issue.model + '|' + issue.node + '|' + issue.parameter + '|'
               + issue.message;
    }

    std::vector<std::string> validationIssueSignatures(nodes::IssueList const & issueList)
    {
        std::vector<std::string> signatures;
        for (auto const & issue : issueList.getAll())
        {
            if (issue.severity != nodes::IssueSeverity::Error)
            {
                continue;
            }
            signatures.push_back(validationIssueSignature(issue));
        }
        return signatures;
    }

    bool attachProgramValidationIfInvalid(Document * document,
                                          nlohmann::json & response,
                                          ValidationAttachmentOptions const & options)
    {
        if (document == nullptr || !document->getAssembly())
        {
            return false;
        }
        (void) document->validateAssemblyIfDirty(nodes::ValidationContext::Interactive);
        auto const & issueList = document->getIssueList();
        if (!issueList.hasErrors())
        {
            return false;
        }
        return appendProgramValidation(issueList, response, options);
    }

    bool attachProgramValidationBriefIfInvalid(Document * document, nlohmann::json & response)
    {
        ValidationAttachmentOptions options;
        options.detail = ValidationDetail::Count;
        return attachProgramValidationIfInvalid(document, response, options);
    }

    bool appendProgramValidation(nodes::IssueList const & issueList,
                                  nlohmann::json & response,
                                  ValidationAttachmentOptions const & options)
    {
        auto const issues = issueList.getAll();
        std::vector<GroupedIssue> grouped;
        std::size_t errorCount = 0;
        for (auto const & issue : issues)
        {
            if (issue.severity != nodes::IssueSeverity::Error)
            {
                continue;
            }
            ++errorCount;
            auto const existing = std::find_if(grouped.begin(),
                                                grouped.end(),
                                                [&](GroupedIssue const & entry)
                                                { return validationIssueSignature(entry.issue) == validationIssueSignature(issue); });
            if (existing != grouped.end())
            {
                ++existing->occurrences;
            }
            else
            {
                grouped.push_back({issue, 1});
            }
        }

        if (errorCount == 0)
        {
            return false;
        }

        response["programValid"] = false;
        response["validationErrorCount"] = errorCount;
        if (options.detail == ValidationDetail::Count)
        {
            return true;
        }

        std::sort(grouped.begin(),
                  grouped.end(),
                  [](GroupedIssue const & lhs, GroupedIssue const & rhs)
                  {
                      auto const key = [](nodes::ValidationIssue const & issue)
                      {
                          return std::make_tuple(issue.modelId,
                                                 issue.model,
                                                 issue.node,
                                                 issue.parameter,
                                                 static_cast<int>(issue.type),
                                                 issue.message);
                      };
                      return key(lhs.issue) < key(rhs.issue);
                  });

        nlohmann::json errorArray = nlohmann::json::array();
        std::size_t included = 0;
        for (auto const & entry : grouped)
        {
            if (errorArray.size() >= options.maxErrors)
            {
                break;
            }
            auto const & issue = entry.issue;
            nlohmann::json item = {{"type", issueTypeName(issue.type)},
                                    {"modelId", issue.modelId},
                                    {"message", clipValidationText(issue.message, 240)}};
            if (!issue.model.empty())
            {
                item["model"] = issue.model;
            }
            if (!issue.node.empty())
            {
                item["node"] = issue.node;
            }
            if (!issue.parameter.empty())
            {
                item["parameter"] = issue.parameter;
            }
            if (!issue.fixSuggestion.empty())
            {
                item["fixSuggestion"] = clipValidationText(issue.fixSuggestion, 120);
            }
            if (entry.occurrences > 1)
            {
                item["occurrences"] = entry.occurrences;
            }
            included += entry.occurrences;
            errorArray.push_back(std::move(item));
        }
        response["validationErrors"] = std::move(errorArray);
        if (included < errorCount)
        {
            response["omittedValidationErrorCount"] = errorCount - included;
        }
        return true;
    }

    bool planeMissesBox(std::array<float, 3> const & origin,
                        std::array<float, 3> const & normal,
                        std::array<float, 3> const & boxMin,
                        std::array<float, 3> const & boxMax,
                        double toleranceMm)
    {
        double const planeOffset = static_cast<double>(normal[0]) * origin[0]
                                   + static_cast<double>(normal[1]) * origin[1]
                                   + static_cast<double>(normal[2]) * origin[2];
        double boxMinProjection = 0.0;
        double boxMaxProjection = 0.0;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            double const n = normal[axis];
            double const lo = boxMin[axis];
            double const hi = boxMax[axis];
            boxMinProjection += n >= 0.0 ? n * lo : n * hi;
            boxMaxProjection += n >= 0.0 ? n * hi : n * lo;
        }
        return planeOffset < boxMinProjection - toleranceMm
               || planeOffset > boxMaxProjection + toleranceMm;
    }

    DomainRelation classifyAgainstDomain(std::array<double, 3> const & boxMin,
                                         std::array<double, 3> const & boxMax,
                                         double halfExtent)
    {
        bool outside = false;
        bool crossing = false;
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            if (boxMax[axis] < -halfExtent || boxMin[axis] > halfExtent)
            {
                outside = true;
            }
            else if (boxMin[axis] < -halfExtent || boxMax[axis] > halfExtent)
            {
                crossing = true;
            }
        }
        if (outside)
        {
            return DomainRelation::Outside;
        }
        return crossing ? DomainRelation::Crossing : DomainRelation::Inside;
    }

    nlohmann::json spatialContext(Document const & document)
    {
        auto const matrixToJson = [](nodes::Matrix4x4 const & matrix)
        {
            nlohmann::json rows = nlohmann::json::array();
            for (auto const & row : matrix)
            {
                rows.push_back({row[0], row[1], row[2], row[3]});
            }
            return rows;
        };

        auto const targetKindToString = [](PreviewRenderTarget::Kind const kind) -> char const *
        {
            switch (kind)
            {
            case PreviewRenderTarget::Kind::FullDocument:
                return "full";
            case PreviewRenderTarget::Kind::BuildItem:
                return "build_item";
            case PreviewRenderTarget::Kind::Component:
                return "component";
            }
            return "full";
        };

        auto const targetToJson = [&](PreviewRenderTarget const & target) -> nlohmann::json
        {
            return {{"kind", targetKindToString(target.kind)},
                    {"buildItemIndex", target.buildItemIndex},
                    {"componentPath", target.componentPath},
                    {"resourceId", target.resourceId},
                    {"label", target.label}};
        };

        nlohmann::json buildItems = nlohmann::json::array();
        for (auto const & item : document.getBuildItems())
        {
            nlohmann::json components = nlohmann::json::array();
            for (auto const & component : item.getComponents())
            {
                components.push_back(
                  {{"objectId", component.id}, {"transform", matrixToJson(component.transform)}});
            }
            buildItems.push_back({{"objectId", item.getId()},
                                  {"name", item.getName()},
                                  {"transform", matrixToJson(item.getTransform())},
                                  {"components", std::move(components)}});
        }

        nlohmann::json previewTargets = nlohmann::json::array();
        for (auto const & option : document.getPreviewRenderTargetOptions())
        {
            nlohmann::json entry = targetToJson(option.target);
            entry["label"] = option.label;
            entry["depth"] = option.depth;
            entry["isLeaf"] = option.isLeaf;
            entry["hidden"] = document.isPreviewTargetHidden(option.target);
            previewTargets.push_back(std::move(entry));
        }

        std::array<double, 3> const objectOrigin = designOriginMm(document);
        return {
          {"coordinateSystem",
           "World/build-plate coordinates in millimetres. A 3MF transform is row-vector "
           "(p_world = p_local * transform), so the translation is the last row. main(pos) runs "
           "in the local space of the object that calls it; the build item transform places that "
           "object on the plate. Geometry written at the local origin therefore appears at "
           "objectOriginMm, not at the build-plate origin."},
          {"buildPlateOriginMm", {0.0, 0.0, 0.0}},
          {"objectOriginMm", {objectOrigin[0], objectOrigin[1], objectOrigin[2]}},
          {"buildItems", std::move(buildItems)},
          {"activePreviewTarget", targetToJson(document.getPreviewRenderTarget())},
          {"previewTargets", std::move(previewTargets)}};
    }

    nlohmann::json previewTargetMetadata(Document const & document)
    {
        auto const targetKindToString = [](PreviewRenderTarget::Kind const kind) -> char const *
        {
            switch (kind)
            {
            case PreviewRenderTarget::Kind::FullDocument:
                return "full";
            case PreviewRenderTarget::Kind::BuildItem:
                return "build_item";
            case PreviewRenderTarget::Kind::Component:
                return "component";
            }
            return "full";
        };

        auto const active = document.getPreviewRenderTarget();
        nlohmann::json activeJson = {{"kind", targetKindToString(active.kind)},
                                     {"buildItemIndex", active.buildItemIndex},
                                     {"componentPath", active.componentPath},
                                     {"resourceId", active.resourceId},
                                     {"label", active.label}};

        auto const buildItemCount = document.getBuildItems().size();
        std::size_t selectableCount = 0u;
        for (auto const & option : document.getPreviewRenderTargetOptions())
        {
            if (!option.target.isFullDocument())
            {
                ++selectableCount;
            }
        }
        bool const hasHidden = document.hasHiddenPreviewTargets();

        nlohmann::json meta = {{"activePreviewTarget", std::move(activeJson)},
                               {"previewTargetCount", selectableCount}};
        if (selectableCount > 1u || buildItemCount > 1u || !active.isFullDocument() || hasHidden)
        {
            if (!active.isFullDocument())
            {
                meta["viewNote"] =
                  "Viewing isolated part '" + active.label
                  + "'. Use set_preview_target({\"target\":\"full\"}) to view the full plate.";
            }
            else if (hasHidden)
            {
                meta["viewNote"] =
                  "Viewing Full Document with some preview targets hidden. Use "
                  "set_preview_target({\"showAll\":true}) to show all parts.";
            }
            else
            {
                meta["viewNote"] = "Viewing Full Document (" + std::to_string(buildItemCount)
                                   + " build items). Use set_preview_target to inspect a single "
                                     "part.";
            }
        }
        return meta;
    }
} // namespace gladius::design::detail
