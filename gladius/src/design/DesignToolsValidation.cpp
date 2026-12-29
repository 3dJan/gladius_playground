#include "../compute/ApplicationComputeRuntime.h"
#include "../compute/AsyncTaskBridge.h"
#if defined(GLADIUS_ENABLE_WEBGPU)
#include "../webgpu/WebGPUComputeContext.h"
#endif
#include "DesignToolsInternal.h"

#include "CadGates.h"
#include "DesignDomain.h"
#include "ManufacturingValidator.h"
#include "Renderability.h"
#include "../Document.h"
#include "../agent/Conversation.h"
#include "../agent/UserDecision.h"
#include "../compute/PlaneIntersection.h"
#include "../compute/ViewportFraming.h"
#include "../nodes/Assembly.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace gladius::design::detail
{
    namespace
    {
        class GenerateReferenceImageTool final : public tools::ITool
        {
          public:
            explicit GenerateReferenceImageTool(DesignToolContext & context)
                : m_ctx(context)
            {
            }

            [[nodiscard]] tools::ToolDefinition definition() const override
            {
                return {"generate_reference_image",
                        "Generate a visual concept reference image using the configured image generator and store it in the design graph.",
                        {{"type", "object"},
                         {"required", {"prompt"}},
                         {"properties",
                          {{"prompt", {{"type", "string"}}},
                           {"size", {{"type", "string"}}},
                           {"caption", {{"type", "string"}}},
                           {"nodeId", {{"type", "string"}}},
                           {"variantId", {{"type", "string"}}}}}},
                        tools::ToolPolicy::DesignGraphModification};
            }

            [[nodiscard]] coro::task<nlohmann::json>
            execute(nlohmann::json const & args, io::CancellationToken const & cancellation) override
            {
                if (!m_ctx.generateImage)
                {
                    co_return nlohmann::json{{"success", false},
                                             {"error", "No image generator is configured"}};
                }
                std::string const prompt = args.value("prompt", "");
                if (prompt.empty())
                {
                    co_return nlohmann::json{{"success", false}, {"error", "prompt is required"}};
                }
                agent::ImageGenerationRequest req;
                req.prompt = prompt;
                req.size = args.value("size", "1024x1024");
                auto const resp = co_await m_ctx.generateImage(req, cancellation);
                if (!resp.success || resp.image.data.empty())
                {
                    co_return nlohmann::json{
                      {"success", false},
                      {"error", resp.error.empty() ? "Image generation failed" : resp.error}};
                }
                std::string const caption = args.value("caption", prompt);
                std::string const nodeId = args.value("nodeId", "");
                std::string const variantId = args.value("variantId", "");
                std::string const refId = m_ctx.graph.addReferenceImage(
                  prompt, caption, resp.image.data, resp.image.mimeType, nodeId, variantId);
                co_return nlohmann::json{{"success", true},
                                         {"referenceId", refId},
                                         {"mimeType", resp.image.mimeType},
                                         {"base64", agent::encodeBase64(resp.image.data)},
                                         {"linkedNodeId", nodeId},
                                         {"linkedVariantId", variantId}};
            }

          private:
            DesignToolContext & m_ctx;
        };

        class AskUserTool final : public tools::ITool
        {
          public:
            explicit AskUserTool(DesignToolContext & context)
                : m_ctx(context)
            {
            }

            [[nodiscard]] tools::ToolDefinition definition() const override
            {
                return {"ask_user",
                        "Ask the user to choose between alternatives and apply the answer to the design graph. "
                        "Use it where several designs are legitimately different, for example a combustion or an "
                        "electric engine: list the options, mark the one you recommend, name the node and, when "
                        "the options are existing variants, their variantIds so the choice is applied. "
                        "Use input=buttons for a short list, dropdown for a longer list, checkbox for a "
                        "two-option yes/no question, or text for an open question. The panel always offers "
                        "a written answer as a fallback.",
                        {{"type", "object"},
                         {"required", {"question"}},
                         {"properties",
                          {{"question", {{"type", "string"}}},
                           {"options", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                           {"optionVariantIds", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                           {"recommended", {{"type", "integer"}}},
                           {"input",
                            {{"type", "string"},
                             {"enum", {"buttons", "checkbox", "dropdown", "text"}}}},
                           {"defaultChoice", {{"type", "integer"}}},
                           {"reason", {{"type", "string"}}},
                           {"nodeId", {{"type", "string"}}},
                           {"todoId", {{"type", "string"}}},
                           {"checkIndex", {{"type", "integer"}}}}}},
                        tools::ToolPolicy::ReadOnly};
            }

            [[nodiscard]] coro::task<nlohmann::json>
            execute(nlohmann::json const & args, io::CancellationToken const & cancellation) override
            {
                if (!m_ctx.autonomous && !m_ctx.askUser)
                {
                    co_return nlohmann::json{{"success", false},
                                             {"error", "This host cannot ask the user; decide yourself"}};
                }
                std::string const questionText = args.value("question", "");
                if (questionText.empty())
                {
                    co_return nlohmann::json{{"success", false}, {"error", "question is required"}};
                }
                if (!m_ctx.autonomous && m_ctx.userQuestionsAsked >= agent::kMaxUserQuestions)
                {
                    co_return nlohmann::json{{"success", false},
                                             {"error", "Question budget reached; decide yourself"}};
                }

                agent::UserQuestion question;
                question.id = "q_" + std::to_string(m_ctx.userQuestionsAsked + 1);
                question.questionNumber = m_ctx.userQuestionsAsked + 1u;
                question.questionLimit = m_ctx.autonomous ? 0u : agent::kMaxUserQuestions;
                question.question = questionText;
                question.reason = args.value("reason", "");
                question.nodeId = args.value("nodeId", "");
                if (args.contains("options") && args["options"].is_array())
                {
                    for (auto const & option : args["options"])
                    {
                        if (option.is_string())
                        {
                            question.options.push_back(option.get<std::string>());
                        }
                    }
                }
                std::string const input = args.value("input", "buttons");
                if (input == "buttons")
                {
                    question.input = agent::UserQuestionInput::Buttons;
                }
                else if (input == "checkbox")
                {
                    question.input = agent::UserQuestionInput::Checkbox;
                }
                else if (input == "dropdown")
                {
                    question.input = agent::UserQuestionInput::Dropdown;
                }
                else if (input == "text")
                {
                    question.input = agent::UserQuestionInput::Text;
                }
                else
                {
                    co_return nlohmann::json{
                      {"success", false}, {"error", "input must be buttons, checkbox, dropdown, or text"}};
                }
                if (question.input == agent::UserQuestionInput::Checkbox
                    && question.options.size() != 2u)
                {
                    co_return nlohmann::json{
                      {"success", false}, {"error", "checkbox input requires exactly two options"}};
                }
                if (question.input == agent::UserQuestionInput::Text && !question.options.empty())
                {
                    co_return nlohmann::json{
                      {"success", false}, {"error", "text input does not accept options"}};
                }
                std::vector<std::string> variantIds;
                if (args.contains("optionVariantIds") && args["optionVariantIds"].is_array())
                {
                    for (auto const & id : args["optionVariantIds"])
                    {
                        variantIds.push_back(id.is_string() ? id.get<std::string>() : "");
                    }
                }
                int recommended = args.value("recommended", -1);
                if (recommended < 0 || static_cast<std::size_t>(recommended) >= question.options.size())
                {
                    recommended = -1;
                }
                question.recommended = recommended;
                int defaultChoice = args.value("defaultChoice", -1);
                if (defaultChoice < -1
                    || (defaultChoice >= 0
                        && static_cast<std::size_t>(defaultChoice) >= question.options.size()))
                {
                    co_return nlohmann::json{
                      {"success", false}, {"error", "defaultChoice is outside the options"}};
                }
                question.defaultChoice = defaultChoice;

                ++m_ctx.userQuestionsAsked;
                agent::UserDecisionResult result;
                if (m_ctx.autonomous)
                {
                    result.answered = true;
                    result.answer.assumed = true;
                    if (!question.options.empty())
                    {
                        int const selected = question.defaultChoice >= 0
                                               ? question.defaultChoice
                                               : (recommended >= 0 ? recommended : 0);
                        result.answer.choice =
                          question.options[static_cast<std::size_t>(selected)];
                    }
                    else
                    {
                        result.answer.customText = "Proceed with best engineering judgment";
                    }
                }
                else
                {
                    result = co_await m_ctx.askUser(question, cancellation);
                }
                if (result.cancelled)
                {
                    co_return nlohmann::json{
                      {"success", false},
                      {"error", result.error.empty() ? "The user did not answer" : result.error}};
                }
                if (!result.answered && !result.answer.assumed)
                {
                    co_return nlohmann::json{
                      {"success", false},
                      {"error", result.error.empty() ? "No answer received" : result.error}};
                }

                std::string choice = result.answer.choice;
                bool freeText = false;
                if (choice.empty() && !result.answer.customText.empty())
                {
                    auto const match =
                      std::find_if(question.options.begin(),
                                   question.options.end(),
                                   [&](std::string const & option)
                                   {
                                       return option.size() == result.answer.customText.size()
                                              && std::equal(option.begin(),
                                                            option.end(),
                                                            result.answer.customText.begin(),
                                                            [](char a, char b)
                                                            { return std::tolower(a) == std::tolower(b); });
                                   });
                    if (match != question.options.end())
                    {
                        choice = *match;
                    }
                    else
                    {
                        choice = result.answer.customText;
                        freeText = true;
                    }
                }
                std::size_t const choiceIndex = static_cast<std::size_t>(
                  std::distance(question.options.begin(),
                                std::find(question.options.begin(), question.options.end(), choice)));

                nlohmann::json response{{"success", true},
                                        {"questionId", question.id},
                                        {"choice", choice},
                                        {"freeText", freeText},
                                        {"assumed", result.answer.assumed}};

                std::string const variantId =
                  !freeText && choiceIndex < variantIds.size() ? variantIds[choiceIndex] : "";
                if (!variantId.empty())
                {
                    std::string error;
                    if (applyDecisionVariant(m_ctx, question.nodeId, variantId, error))
                    {
                        response["appliedVariantId"] = variantId;
                        if (m_ctx.onDocumentModified)
                        {
                            m_ctx.onDocumentModified();
                        }
                    }
                    else
                    {
                        response["success"] = false;
                        response["error"] = "Answer cannot be applied: " + error;
                    }
                }

                if (args.contains("todoId"))
                {
                    std::string const todoId = args.value("todoId", "");
                    auto const checkIndex = args.value("checkIndex", -1);
                    std::string reason;
                    bool recorded = false;
                    if (m_ctx.todos != nullptr && checkIndex >= 0)
                    {
                        nlohmann::json evidence{{"question", question.question},
                                                {"choice", choice},
                                                {"questionId", question.id}};
                        if (result.answer.assumed)
                        {
                            evidence["assumed"] = true;
                        }
                        recorded = m_ctx.todos->checkByUser(todoId,
                                                            static_cast<std::size_t>(checkIndex),
                                                            std::move(evidence),
                                                            result.answer.assumed,
                                                            &reason);
                    }
                    response["checklistRecorded"] = recorded;
                    if (!recorded)
                    {
                        response["checklistError"] =
                          reason.empty() ? "todoId and checkIndex required" : reason;
                    }
                }
                co_return response;
            }

          private:
            /**
             * @brief Selects a variant for a node as the outcome of a user decision.
             * @details Reuses `substituteVariant` so an answer that violates a frozen node or an
             *          interface contract is refused by the same gate a model-authored switch faces.
             */
            static bool applyDecisionVariant(DesignToolContext & ctx,
                                             std::string const & nodeId,
                                             std::string const & variantId,
                                             std::string & errorOut)
            {
                if (ctx.graph.findNode(nodeId) == nullptr)
                {
                    errorOut = "Unknown nodeId: " + nodeId;
                    return false;
                }
                auto const * variant = ctx.graph.findVariant(variantId);
                if (variant == nullptr)
                {
                    errorOut = "Unknown variantId: " + variantId;
                    return false;
                }
                if (auto const active = ctx.graph.activeConfiguration())
                {
                    return ctx.graph.substituteVariant(active->id, nodeId, variantId, errorOut);
                }
                std::string const cfgId =
                  ctx.graph.createConfiguration("Decision " + variant->name, {{nodeId, variantId}});
                if (!ctx.graph.activateConfiguration(cfgId))
                {
                    errorOut = "Could not activate configuration " + cfgId;
                    return false;
                }
                return true;
            }

            DesignToolContext & m_ctx;
        };
    } // namespace

    void registerDesignValidationTools(tools::ToolRegistry & registry, DesignToolContext & ctx)
    {
        design::registerCoroutineTool(registry,
          {"capture_viewport",
           "Capture the current 3D viewport as a PNG image for visual assessment. Uses orthographic projection without AO or shadows by default for accurate geometric inspection. Returns framing metadata including scale and bounds provenance; a warning identifies fallback framing. Supports camera presets (isometric, front, back, left, right, top, bottom, side) and optional variant/nodeId preview recording.",
           {{"type", "object"},
            {"properties",
             {{"width", {{"type", "integer"}, {"minimum", 64}, {"maximum", 1024}}},
              {"height", {{"type", "integer"}, {"minimum", 64}, {"maximum", 1024}}},
              {"camera",
               {{"type", "string"},
                {"description",
                 "Camera preset: isometric, front, back, left, right, top, bottom, or side"}}},
              {"projection",
               {{"type", "string"},
                {"enum", {"orthographic", "perspective"}},
                {"description",
                 "Projection mode (default: orthographic for accurate measurement)"}}},
              {"variant", {{"type", "string"}}},
              {"nodeId", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              if (!ctx.captureViewport)
              {
                  co_return {{"success", false}, {"error", "Viewport capture is not attached"}};
              }
              if (ctx.maxViewportReviews != 0 && ctx.viewportReviewsUsed >= ctx.maxViewportReviews)
              {
                  co_return {{"success", false},
                          {"error",
                           "Viewport review budget exhausted. Continue with set_program_snippet "
                           "and call finish_design; the geometry is already what you described."}};
              }
              std::string targetVariantId = args.value("variant", "");
              std::string const targetNodeId = args.value("nodeId", "");
              if (targetVariantId.empty() && !targetNodeId.empty())
              {
                  if (auto const active = ctx.graph.activeConfiguration())
                  {
                      auto selIt = active->selectedVariants.find(targetNodeId);
                      if (selIt != active->selectedVariants.end())
                      {
                          targetVariantId = selIt->second;
                      }
                  }
              }
              if (!targetVariantId.empty() && ctx.graph.findVariant(targetVariantId) == nullptr)
              {
                  co_return {{"success", false},
                          {"error",
                           unknownIdError("variant",
                                          targetVariantId,
                                          ctx.graph.variants(),
                                          [](DesignVariant const & v) { return v.name; })}};
              }
              if (targetVariantId.empty() && ctx.viewportReviewsUsed > 0 && ctx.todos != nullptr
                  && !ctx.todos->items().empty())
              {
                  bool hasUnresolvedVisual = false;
                  for (auto const & item : ctx.todos->items())
                  {
                      for (auto const & entry : item.checklist)
                      {
                          if (entry.kind == ChecklistKind::Visual && !entry.checked)
                          {
                              hasUnresolvedVisual = true;
                              break;
                          }
                      }
                      if (hasUnresolvedVisual)
                      {
                          break;
                      }
                  }
                  if (!hasUnresolvedVisual)
                  {
                      co_return {{"success", false},
                              {"error",
                               "No unresolved visual checklist entry requires another capture; "
                               "a viewport capture already exists for this run."}};
                  }
              }

              int const w = std::clamp(args.value("width", 512), 64, 1024);
              int const h = std::clamp(args.value("height", 512), 64, 1024);
              std::string const cam = args.value("camera", "isometric");
              std::string const projection = args.value("projection", "orthographic");
              compute::ProjectionMode projectionMode;
              if (projection == "orthographic")
              {
                  projectionMode = compute::ProjectionMode::Orthographic;
              }
              else if (projection == "perspective")
              {
                  projectionMode = compute::ProjectionMode::Perspective;
              }
              else
              {
                  co_return {{"success", false}, {"error", "Projection must be orthographic or perspective"}};
              }
              if (ctx.document != nullptr)
              {
                  ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
              }
              std::uint64_t const currentPreviewRevision =
                ctx.document != nullptr ? ctx.document->previewTargetRevision() : 0u;
              ViewportCaptureResult capture;
              bool fromCache = false;
              for (auto const & entry : ctx.cache.viewportCache)
              {
                  if (entry.revision == ctx.cache.assemblyRevision
                      && entry.previewRevision == currentPreviewRevision && entry.width == w
                      && entry.height == h && entry.cameraPreset == cam
                      && entry.projection == projectionMode)
                  {
                      capture = entry.result;
                      fromCache = true;
                      break;
                  }
              }
              if (!fromCache)
              {
                  capture = co_await ctx.captureViewport(w, h, cam, projectionMode);
                  if (!capture.png.empty())
                  {
                      ctx.cache.viewportCache.push_back({ctx.cache.assemblyRevision,
                                                         currentPreviewRevision,
                                                         w,
                                                         h,
                                                         cam,
                                                         projectionMode,
                                                         capture});
                  }
              }
              if (capture.png.empty())
              {
                  nlohmann::json err = {
                    {"success", false},
                    {"error", capture.error.empty() ? "Viewport capture returned empty image"
                                                    : capture.error}};
                  (void) attachProgramValidationBriefIfInvalid(ctx.document, err);
                  co_return err;
              }
              if (!fromCache)
              {
                  ++ctx.viewportReviewsUsed;
              }
              if (!targetVariantId.empty())
              {
                  ctx.graph.setVariantPreview(targetVariantId, capture.png);
              }
              nlohmann::json res = {{"success", true},
                                    {"width", w},
                                    {"height", h},
                                    {"camera", cam},
                                    {"projection", projection},
                                    {"framing", capture.framing},
                                    {"mimeType", "image/png"},
                                    {"base64", agent::encodeBase64(capture.png)}};
              if (ctx.document != nullptr)
              {
                  res.update(detail::previewTargetMetadata(*ctx.document));
              }
              if (capture.framing.contains("warning"))
              {
                  res["framingWarning"] = capture.framing["warning"];
              }
              if (capture.framing.contains("fix"))
              {
                  res["boundsFix"] = capture.framing["fix"];
              }
              if (!targetNodeId.empty())
              {
                  res["nodeId"] = targetNodeId;
              }
              if (!targetVariantId.empty())
              {
                  res["variantId"] = targetVariantId;
                  if (auto const * var = ctx.graph.findVariant(targetVariantId))
                  {
                      if (!var->functionName.empty())
                      {
                          res["functionName"] = var->functionName;
                      }
                      if (var->modelResourceId != 0)
                      {
                          res["modelResourceId"] = var->modelResourceId;
                      }
                  }
              }
              // An empty render is otherwise indistinguishable from "the shape looks wrong", and the
              // model spends its remaining turns polishing geometry that is never sampled.
              if (ctx.document != nullptr)
              {
                  auto const facts = collectRenderabilityFacts(ctx.document);
                  bool const noSurface =
                    capture.framing.value("boundsErrorCode", std::string{}) == "no_surface";
                  if (!facts.isRenderable())
                  {
                      res["emptyBuildVolume"] = true;
                      res["emptySceneNote"] =
                        "The image shows no geometry: " + facts.blockersAsText();
                  }
                  else if (noSurface)
                  {
                      res["emptyBuildVolume"] = true;
                      res["emptySceneNote"] =
                        "The build volume is empty (no surface found). Check that the root shape "
                        "output is connected, the SDF is negative inside the part, and the "
                        "geometry lies within the build volume.";
                  }
                  // The capture succeeded even though the extent is not trusted, so say what the
                  // image actually shows: geometry cut off where it leaves the design domain.
                  if (auto const failure = ctx.document->getBoundsFailure(); failure.has_value())
                  {
                      res["boundsWarning"] = failure->toText();
                  }
                  (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
              }
              co_return res;
          });

        design::registerCoroutineTool(registry,
          {"inspect_plane_intersection",
           "Render an orthographic plane intersection view of the model (axis-aligned preset 'xy'/'xz'/'yz' with optional offsetMm, or arbitrary originMm + normal) as either a 2D SDF distance field or a shaded cross-section, with mm scale bar, coordinate grid, scale metadata, and world-space image corner coordinates (plane.cornersWorldMm).",
           {{"type", "object"},
            {"properties",
             {{"preset",
               {{"type", "string"},
                {"enum", {"xy", "xz", "yz"}},
                {"description", "Axis-aligned plane preset (omit for arbitrary originMm + normal)"}}},
              {"offsetMm",
               {{"type", "number"},
                {"description", "Plane offset along preset normal axis in mm (defaults to model center)"}}},
              {"originMm",
               {{"type", "array"},
                {"items", {{"type", "number"}}},
                {"minItems", 3},
                {"maxItems", 3},
                {"description", "Plane origin [x, y, z] in mm for arbitrary planes"}}},
              {"normal",
               {{"type", "array"},
                {"items", {{"type", "number"}}},
                {"minItems", 3},
                {"maxItems", 3},
                {"description", "Plane normal [nx, ny, nz] for arbitrary planes"}}},
              {"mode",
               {{"type", "string"},
                {"enum", {"distance_field", "shaded"}},
                {"description", "Rendering mode: 'distance_field' (default) or 'shaded' cross-section"}}},
              {"width", {{"type", "integer"}}},
              {"height", {{"type", "integer"}}},
              {"spanMm",
               {{"type", "number"},
                {"description", "View width in mm (0 = auto-fit to model bounds)"}}},
              {"gridSpacingMm",
               {{"type", "number"},
                {"description", "Coordinate grid spacing in mm (default: 10, 0 = off)"}}},
              {"includeSpatialContext",
               {{"type", "boolean"},
                {"description",
                 "Include the world-placement scene graph even when it was already sent for this "
                 "document revision"}}},
              {"force",
               {{"type", "boolean"},
                {"description",
                 "Re-render even when the same plane was already rendered for this revision"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              if (ctx.document == nullptr)
              {
                  co_return nlohmann::json{{"success", false}, {"error", "No active document"}};
              }
              try
              {
                  compute::PlaneIntersectionSpec spec;
                  spec.preset = args.value("preset", std::string{});
                  if (args.contains("offsetMm") && args["offsetMm"].is_number())
                  {
                      spec.offsetMm = args["offsetMm"].get<float>();
                  }
                  if (args.contains("originMm") && args["originMm"].is_array() &&
                      args["originMm"].size() == 3u)
                  {
                      spec.originMm = {args["originMm"][0].get<float>(),
                                       args["originMm"][1].get<float>(),
                                       args["originMm"][2].get<float>()};
                  }
                  if (args.contains("normal") && args["normal"].is_array() &&
                      args["normal"].size() == 3u)
                  {
                      spec.normal = {args["normal"][0].get<float>(),
                                     args["normal"][1].get<float>(),
                                     args["normal"][2].get<float>()};
                  }
                  std::string const modeStr = args.value("mode", std::string{"distance_field"});
                  spec.mode = (modeStr == "shaded")
                                ? compute::PlaneIntersectionMode::Shaded
                                : compute::PlaneIntersectionMode::DistanceField;
                  spec.width = static_cast<std::uint32_t>(
                    std::clamp(args.value("width", 512), 64, 1024));
                  spec.height = static_cast<std::uint32_t>(
                    std::clamp(args.value("height", 512), 64, 1024));
                  spec.spanMm = std::max(0.0f, args.value("spanMm", 0.0f));
                  spec.gridSpacingMm = std::max(0.0f, args.value("gridSpacingMm", 10.0f));
                  ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
                  std::string const planeKey = args.dump();
                  if (!args.value("force", false)
                      && ctx.cache.lastPlaneRevision == ctx.cache.assemblyRevision
                      && ctx.cache.lastPlanePreviewRevision
                           == ctx.cache.lastPreviewTargetRevision
                      && ctx.cache.lastPlaneKey == planeKey
                      && ctx.cache.lastPlaneResult.is_object())
                  {
                      nlohmann::json cached = ctx.cache.lastPlaneResult;
                      cached["unchanged"] = true;
                      cached["note"] =
                        "Same plane and document revision as the previous result; the image was "
                        "not re-rendered. Pass force=true to resend it.";
                      co_return cached;
                  }

                  auto attachSpatialContext = [&](nlohmann::json & response)
                  {
                      bool const changed =
                        ctx.cache.lastSpatialContextRevision != ctx.cache.assemblyRevision
                        || ctx.cache.lastSpatialContextPreviewRevision
                             != ctx.cache.lastPreviewTargetRevision;
                      if (changed || args.value("includeSpatialContext", false))
                      {
                          response["spatialContext"] = spatialContext(*ctx.document);
                          ctx.cache.lastSpatialContextRevision = ctx.cache.assemblyRevision;
                          ctx.cache.lastSpatialContextPreviewRevision =
                            ctx.cache.lastPreviewTargetRevision;
                      }
                  };

#if defined(GLADIUS_ENABLE_WEBGPU)
                  auto const pumpWebGpu = [&ctx]
                  {
                      if (auto * runtime = ctx.document->getBackendRuntime())
                      {
                          if (auto context = runtime->getWebGPUContext())
                          {
                              context->processEvents();
                          }
                      }
                  };
                  // Same policy as the viewport capture: frame with what the probe measured, even
                  // when the extent turns out to be clipped, and report why it is not authoritative.
                  auto const framing = co_await compute::driveAsyncTask(
                    compute::resolveViewportBoundsAsync(*ctx.document, /*usePreviewTarget=*/true),
                    pumpWebGpu);
#else
                  auto const framing =
                    compute::resolveViewportBounds(*ctx.document, /*usePreviewTarget=*/true);
#endif
                  auto const renderBounds = framing.bounds;

                  auto const resolved = compute::resolvePlaneIntersection(spec, renderBounds);
                  auto const facts = collectRenderabilityFacts(ctx.document);
                  if (!facts.isRenderable())
                  {
                      std::string const note =
                        "The build volume is empty (no renderable geometry: "
                        + facts.blockersAsText()
                        + "). Do not scan other plane offsets or directions looking for the part; "
                          "fix the model geometry, root shape connection, or placement first.";
                      nlohmann::json res = {{"success", true},
                                            {"plane", resolved.toMetadataJson()},
                                            {"emptyBuildVolume", true},
                                            {"emptySceneNote", note},
                                            {"planeHint", note}};
                      res.update(framing.toJson());
                      attachSpatialContext(res);
                      if (auto const failure = ctx.document->getBoundsFailure(); failure.has_value())
                      {
                          res["boundsWarning"] = failure->toText();
                      }
                      (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
                      co_return res;
                  }
#if defined(GLADIUS_ENABLE_WEBGPU)
                  auto image = co_await compute::driveAsyncTask(
                    ctx.document->createThumbnailPngAsync(resolved.width,
                                                          resolved.height,
                                                          resolved.camera,
                                                          resolved.settings,
                                                          /*usePreviewTarget=*/true),
                    pumpWebGpu);
#else
                  auto image = ctx.document->createThumbnailPng(
                    resolved.width, resolved.height, resolved.camera, resolved.settings);
#endif
                  if (spec.drawScaleBar)
                  {
                      compute::annotatePlaneIntersectionPng(image, resolved);
                  }

                  std::uint32_t const metricW = std::min(resolved.width, 256u);
                  std::uint32_t const metricH = std::min(resolved.height, 256u);
#if defined(GLADIUS_ENABLE_WEBGPU)
                  auto const sdfSamples = co_await compute::driveAsyncTask(
                    ctx.document->sampleSdfPlaneAsync(
                      resolved, metricW, metricH, /*usePreviewTarget=*/true),
                    pumpWebGpu);
#else
                  auto const sdfSamples = ctx.document->sampleSdfPlane(
                    resolved, metricW, metricH, /*usePreviewTarget=*/true);
#endif
                  auto const metrics = compute::computePlaneIntersectionMetrics(
                    sdfSamples, metricW, metricH, resolved.widthMm, resolved.heightMm);

                  std::vector<std::byte> bytes(image.data.size());
                  std::transform(image.data.begin(),
                                 image.data.end(),
                                 bytes.begin(),
                                 [](unsigned char b) { return static_cast<std::byte>(b); });
                  nlohmann::json res = {{"success", true},
                                        {"mimeType", "image/png"},
                                        {"base64", agent::encodeBase64(bytes)},
                                        {"plane", resolved.toMetadataJson()},
                                        {"metrics", metrics.toJson()}};
                  res.update(detail::previewTargetMetadata(*ctx.document));
                  res.update(framing.toJson());
                  attachSpatialContext(res);
                  if (auto const failure = ctx.document->getBoundsFailure(); failure.has_value())
                  {
                      res["boundsWarning"] = failure->toText();
                  }
                  bool const noSurface =
                    framing.failure.has_value() && framing.failure->errorCode == "no_surface";
                  if (noSurface)
                  {
                      std::string const note =
                        "The build volume is empty (no surface found inside the sampled region). "
                        "Do not scan other plane offsets or directions looking for the part; "
                        "fix the model geometry, root shape connection, or placement first.";
                      res["emptyBuildVolume"] = true;
                      res["emptySceneNote"] = note;
                      res["planeHint"] = note;
                  }
                  else
                  {
                      // A preset with an explicit offset can resolve to a plane that misses the
                      // model entirely; the empty slice then reads as "the model is broken".
                      auto const & rb = framing.bounds;
                      std::array<float, 3> const origin{resolved.originMm[0],
                                                       resolved.originMm[1],
                                                       resolved.originMm[2]};
                      std::array<float, 3> const normal{resolved.normal[0],
                                                       resolved.normal[1],
                                                       resolved.normal[2]};
                      if (planeMissesBox(origin, normal, rb.min, rb.max))
                      {
                          res["planeMissesModel"] = true;
                          res["modelCenterMm"] = {(rb.min[0] + rb.max[0]) * 0.5f,
                                                  (rb.min[1] + rb.max[1]) * 0.5f,
                                                  (rb.min[2] + rb.max[2]) * 0.5f};
                          res["planeHint"] =
                            "The requested plane does not intersect the model bounds, so the "
                            "image is empty. Omit offsetMm (a preset is centred on the model) or "
                            "pass originMm at the model centre.";
                      }
                  }
                  (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
                  {
                      nlohmann::json cached = res;
                      cached.erase("base64");
                      ctx.cache.lastPlaneRevision = ctx.cache.assemblyRevision;
                      ctx.cache.lastPlanePreviewRevision = ctx.cache.lastPreviewTargetRevision;
                      ctx.cache.lastPlaneKey = planeKey;
                      ctx.cache.lastPlaneResult = std::move(cached);
                  }
                  co_return res;
              }
              catch (std::exception const & ex)
              {
                  nlohmann::json err = {{"success", false}, {"error", ex.what()}};
                  (void) attachProgramValidationBriefIfInvalid(ctx.document, err);
                  co_return err;
              }
          });

        design::registerCoroutineTool(registry,
          {"request_visual_review",
           "Ask the independent vision judge to assess the current model against the goal, requirements and unchecked visual checklist entries. Costs several viewport captures plus a separate vision call; the verdict is advisory unless a reference image or an explicit visual criterion exists. Returns the verdict as text only - no image enters this conversation.",
           {{"type", "object"},
            {"properties",
             {{"focus",
               {{"type", "string"},
                {"description", "Optional question to add to the rubric, e.g. 'are the walls uniform'"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> coro::task<nlohmann::json>
          {
              if (!ctx.visualJudge || !ctx.captureViewport)
              {
                  co_return {{"success", false},
                          {"error",
                           "No vision judge or viewport capture is available; ask the user to sign "
                           "off subjective criteria or convert them into measurable gates."}};
              }
              if (ctx.maxVisualReviews != 0 && ctx.visualReviewsUsed >= ctx.maxVisualReviews)
              {
                  co_return {{"success", false},
                          {"error",
                           "Visual review budget exhausted. Improve the model from the deterministic "
                           "gates you already have, then call finish_design."}};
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
              // A caller may pass no arguments at all, which arrives as a null json rather than an
              // object, and value() on null throws.
              std::string const focus =
                args.is_object() ? args.value("focus", std::string{}) : std::string{};
              if (!focus.empty())
              {
                  rubric.push_back(focus);
              }
              auto const verdict = co_await detail::runVisualReview(ctx, rubric);
              if (verdict.abortedNotRenderable)
              {
                  co_return {{"success", false},
                          {"abortedNotRenderable", true},
                          {"error", verdict.error},
                          {"hint", verdict.hint},
                          {"abortEvidence", verdict.abortEvidence}};
              }
              if (auto const active = ctx.graph.activeConfiguration())
              {
                  detail::recordVisualVerdict(ctx.graph, active->id, verdict);
              }
              nlohmann::json response = {{"success", verdict.available},
                                         {"abortedNotRenderable", verdict.abortedNotRenderable},
                                         {"fromCache", verdict.fromCache},
                                         {"visualVerdict", detail::visualVerdictAsJson(verdict)},
                                         {"activePreviewTarget",
                                          {{"kind", "full"},
                                           {"buildItemIndex", 0},
                                           {"componentPath", nlohmann::json::array()},
                                           {"resourceId", 0},
                                           {"label", "Full Document"}}},
                                         {"hint",
                                          verdict.available
                                            ? "Act on the issues with set_program_snippets, then call "
                                              "finish_design; a reference image or a visual checklist entry makes a "
                                              "failed verdict blocking."
                                            : verdict.hint}};
              if (ctx.document != nullptr)
              {
                  auto const buildItemCount = ctx.document->getBuildItems().size();
                  if (buildItemCount > 1u)
                  {
                      response["previewTargetCount"] = buildItemCount;
                      response["viewNote"] =
                        "Visual review evaluated the Full Document ("
                        + std::to_string(buildItemCount) + " build items).";
                  }
              }
              co_return response;
          });

        design::registerCoroutineTool(registry,
          {"finish_design",
           "Run final deterministic validation and mark the design complete if valid.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const &) -> coro::task<nlohmann::json>
          {
              // The document is the only thing that can prove something was actually built. Graph
              // bookkeeping and snippet compilation both succeed on a document that renders
              // nothing, so the scene itself has to be checked before the design may be complete.
              RenderabilityFacts facts;
              bool factsCollected = false;
              auto const pumpWebGpu = [&ctx]
              {
#if defined(GLADIUS_ENABLE_WEBGPU)
                  if (ctx.document != nullptr)
                  {
                      if (auto * runtime = ctx.document->getBackendRuntime())
                      {
                          if (auto context = runtime->getWebGPUContext())
                          {
                              context->processEvents();
                          }
                      }
                  }
#else
                  (void) ctx;
#endif
              };
              auto const collectFacts =
                [&ctx, &facts, &factsCollected, &pumpWebGpu]() -> coro::task<RenderabilityFacts const &>
              {
                  if (!factsCollected)
                  {
                      // Measuring bounds blocks on the render thread, so the run collects them once
                      // and shares them with every checklist gate.
                      facts = collectRenderabilityFacts(ctx.document, true);
#if defined(GLADIUS_ENABLE_WEBGPU)
                      if (ctx.document != nullptr && !facts.boundsNumeric)
                      {
                          if (auto const bounds = co_await compute::driveAsyncTask(
                                ctx.document->computeModelBoundsAsync(), pumpWebGpu);
                              bounds.has_value() && bounds->modelBounds.has_value())
                          {
                              auto const & b = *bounds->modelBounds;
                              facts.boundsUsable = bounds->isUsable();
                              facts.boundsNumeric = true;
                              for (std::size_t axis = 0; axis < 3; ++axis)
                              {
                                  facts.boundsMinMax[axis] = b.min[axis];
                                  facts.boundsMinMax[axis + 3] = b.max[axis];
                              }
                              facts.modelBounds = fmt::format(
                                "[{:.1f},{:.1f},{:.1f}]..[{:.1f},{:.1f},{:.1f}]",
                                b.min[0],
                                b.min[1],
                                b.min[2],
                                b.max[0],
                                b.max[1],
                                b.max[2]);
                          }
                      }
#else
                      (void) pumpWebGpu;
#endif
                      factsCollected = true;
                  }
                  co_return facts;
              };

              if (ctx.document != nullptr)
              {
                  nlohmann::json invalidResp;
                  if (attachProgramValidationIfInvalid(ctx.document, invalidResp))
                  {
                      invalidResp["success"] = false;
                      invalidResp["valid"] = false;
                      invalidResp["error"] =
                        "Program is in an invalid state (" +
                        std::to_string(invalidResp.value("validationErrorCount", 0)) +
                        " error(s)); fix the validationErrors with set_program_snippet, then call "
                        "finish_design again.";
                      invalidResp["hint"] =
                        "Fix the reported graph validation errors (such as missing connections or "
                        "type mismatches) with set_program_snippet, then call finish_design again.";
                      co_return invalidResp;
                  }
                  auto const & renderFacts = co_await collectFacts();
                  if (!renderFacts.isRenderable())
                  {
                      nlohmann::json blockers = nlohmann::json::array();
                      for (auto const & blocker : renderFacts.blockers)
                      {
                          blockers.push_back({{"code", blocker.code},
                                              {"message", blocker.message},
                                              {"fix", blocker.fix}});
                      }
                      co_return {{"success", false},
                              {"valid", false},
                              {"error", "The design does not render: " + renderFacts.blockersAsText()},
                              {"renderabilityBlockers", std::move(blockers)},
                              {"hint",
                               "Apply the named fix (ensure_output_chain wires the root "
                               "function into a level set and build item), verify with "
                               "get_model_summary, then call finish_design again."}};
                  }
              }
              if (ctx.autoCompleteDesignGraphOnFinish && !isGraphFinishReady(ctx.graph))
              {
                  autoCompleteDesignGraph(ctx);
              }
              auto const active = ctx.graph.activeConfiguration();
              if (!active.has_value())
              {
                  co_return {{"success", false},
                          {"error",
                           "No active configuration to validate. Create one with "
                           "create_configuration (a selectedVariants entry for every design node), "
                           "then call activate_configuration, then finish_design."}};
              }
              Evaluation const eval =
                ctx.validateModel
                  ? ctx.validateModel(ctx.graph, *active)
                  : defaultEvaluateConfiguration(ctx.graph, ctx.catalogue, *active);
              ctx.graph.setConfigurationEvaluation(active->id, eval);
              if (!eval.deterministicWarnings.empty())
              {
                  notifyDesignStateChanged(ctx);
                  co_return {{"success", false},
                          {"valid", false},
                          {"passed", eval.deterministicPassed},
                          {"warnings", eval.deterministicWarnings}};
              }
              // A checklist entry is the definition of done, so completion is only allowed once a
              // The verdict is worth reporting on the success path too, so it is declared outside
              // the checklist block that normally produces it.
              std::optional<VisualJudgeResult> visualVerdict;
              // deterministic gate has proved each one. The model cannot flip those flags itself.
              if (ctx.todos != nullptr)
              {
                  struct UnprovedVisualEntry
                  {
                      std::string todoId;
                      std::size_t index = 0;
                      std::string label;
                  };
                  std::function<GateResult(ChecklistEntry const &)> visualEvaluator;
                  std::vector<UnprovedVisualEntry> visualEntries;
                  std::vector<std::string> visualLabels;
                  for (auto const & item : ctx.todos->items())
                  {
                      for (std::size_t index = 0; index < item.checklist.size(); ++index)
                      {
                          auto const & entry = item.checklist[index];
                          if (entry.kind == ChecklistKind::Visual && !entry.checked)
                          {
                              visualLabels.push_back(entry.label);
                              visualEntries.push_back(UnprovedVisualEntry{item.id, index, entry.label});
                          }
                      }
                  }
                  if (!visualEntries.empty() && (!ctx.visualJudge || !ctx.captureViewport))
                  {
                      nlohmann::json entries = nlohmann::json::array();
                      for (auto const & entry : visualEntries)
                      {
                          entries.push_back({{"todoId", entry.todoId},
                                             {"index", entry.index},
                                             {"label", entry.label}});
                      }
                      std::string const reason =
                        !ctx.visualJudge
                          ? "the active model has no vision and no vision judge is available"
                          : "viewport capture is unavailable";
                      std::string const remediation =
                        !ctx.visualJudge
                          ? "Reclassify each entry with reclassify_checklist_entry into a measurable "
                            "gate (plane_intersection with thresholds, dimensions, geometry, "
                            "domain_bounds, interface, manufacturing, renderability), or ask the user to sign it off "
                            "with ask_user using its todoId and checkIndex."
                          : "Restore viewport capture, or ask the user to sign each entry off with "
                            "ask_user using its todoId and checkIndex.";
                      co_return {{"success", false},
                              {"valid", false},
                              {"unverifiedVisualEntries", std::move(entries)},
                              {"error",
                               "Visual checklist entries cannot be verified: " + reason + ". "
                                 + remediation},
                              {"hint",
                               "A visual criterion that cannot be measured is a user decision, not a "
                               "gate: do not mark it checked yourself."}};
                  }
                  // The judge runs whenever it can: the rubric may be empty, but a verdict the
                  // owner can read is worth one call, and the result is memoised per revision so
                  // a finish_design retry after an unchanged model costs nothing.
                  if (ctx.visualJudge && ctx.captureViewport
                      && (ctx.maxVisualReviews == 0 || ctx.visualReviewsUsed < ctx.maxVisualReviews))
                  {
                      visualVerdict = co_await detail::runVisualReview(ctx, visualLabels);
                      if (active)
                      {
                          detail::recordVisualVerdict(ctx.graph, active->id, *visualVerdict);
                      }
                      visualEvaluator = [&visualVerdict](ChecklistEntry const &) -> GateResult {
                          if (!visualVerdict.has_value() || !visualVerdict->available)
                          {
                              std::string const err =
                                visualVerdict.has_value() && !visualVerdict->error.empty()
                                  ? visualVerdict->error
                                  : "Vision judge unavailable";
                              return GateResult::fail(err, {{"available", false}});
                          }
                          nlohmann::json ev = {{"observed", visualVerdict->observed},
                                               {"confidence", visualVerdict->confidence},
                                               {"issues", visualVerdict->issues}};
                          if (visualVerdict->passes)
                          {
                              return GateResult::pass(std::move(ev));
                          }
                          return GateResult::fail(
                            "Visual inspection rejected the geometry: " + visualVerdict->observed,
                            std::move(ev));
                      };

                      // An empty rubric leaves the judge grading pure subjective quality, so only a
                      // reference image makes that verdict strong enough to block completion.
                      if (visualLabels.empty() && !ctx.graph.referenceImages().empty()
                          && visualVerdict.has_value() && visualVerdict->available
                          && !visualVerdict->passes)
                      {
                          nlohmann::json failure = {
                            {"success", false},
                            {"valid", false},
                            {"error",
                             "Visual inspection against reference image(s) failed: "
                               + visualVerdict->observed},
                            {"visualVerdict", detail::visualVerdictAsJson(*visualVerdict)}};
                          co_return failure;
                      }
                  }

                  auto const & currentFacts = co_await collectFacts();
                  std::function<GateResult(ChecklistEntry const &)> planeIntersectionEvaluator;
#if defined(GLADIUS_ENABLE_WEBGPU)
                  std::vector<std::pair<ChecklistEntry const *, GateResult>> planeResults;
                  if (ctx.document != nullptr)
                  {
                      for (auto const & item : ctx.todos->items())
                      {
                          for (auto const & entry : item.checklist)
                          {
                              if (entry.kind == ChecklistKind::PlaneIntersection && !entry.checked)
                              {
                                  auto gateResult = co_await compute::driveAsyncTask(
                                    checkPlaneIntersectionAsync(*ctx.document, entry, currentFacts),
                                    pumpWebGpu);
                                  planeResults.emplace_back(&entry, std::move(gateResult));
                              }
                          }
                      }
                      if (!planeResults.empty())
                      {
                          planeIntersectionEvaluator =
                            [&planeResults](ChecklistEntry const & entry) -> GateResult {
                              for (auto const & [ptr, res] : planeResults)
                              {
                                  if (ptr == &entry)
                                  {
                                      return res;
                                  }
                              }
                              return GateResult::fail(
                                "Plane-intersection checklist entry was not pre-evaluated",
                                {{"measured", false}});
                          };
                      }
                  }
#endif

                  auto const gaps = ctx.todos->uncheckedDeterministicEntries(
                    buildChecklistGateEvaluator(ctx.graph,
                                                *active,
                                                ctx.document,
                                                currentFacts,
                                                kDefaultFlatNodeBudget,
                                                visualEvaluator,
                                                planeIntersectionEvaluator,
                                                ctx.manufacturingRules));
                  if (!gaps.empty())
                  {
                      nlohmann::json json = nlohmann::json::array();
                      for (auto const & gap : gaps)
                      {
                          json.push_back({{"todoId", gap.todoId},
                                          {"index", gap.index},
                                          {"label", gap.label},
                                          {"kind", toString(gap.kind)},
                                          {"scopeNodeId", gap.scopeNodeId},
                                          {"reason", gap.reason}});
                      }
                      nlohmann::json failure = {
                        {"success", false},
                        {"valid", false},
                        {"uncheckedChecklistEntries", std::move(json)},
                        {"error",
                         "Deterministic checklist entries are still unproved: " + gapsAsText(gaps)},
                        {"hint",
                         "Each entry is proved by its own gate on the live model. "
                         "Fix the geometry it describes, then call finish_design "
                         "again; passing gates checks the entries automatically."}};
                      if (visualVerdict.has_value())
                      {
                          failure["visualVerdict"] = detail::visualVerdictAsJson(*visualVerdict);
                      }
                      co_return failure;
                  }
              }
              notifyDesignStateChanged(ctx, DesignPhase::Complete);
              if (ctx.captureViewport)
              {
                  auto png = (co_await ctx.captureViewport(
                  256, 256, "isometric", compute::ProjectionMode::Orthographic))
                    .png;
                  if (!png.empty())
                  {
                      ctx.graph.setConfigurationPreview(active->id, std::move(png));
                  }
              }
              nlohmann::json response = {{"success", true},
                                         {"valid", true},
                                         {"phase", toString(ctx.graph.phase())},
                                         {"passed", eval.deterministicPassed}};
              // A verdict the agent never sees cannot improve the next design, so report it even
              // when the design passed; the owner sees the same text under "Agent assessment".
              if (visualVerdict.has_value())
              {
                  response["visualVerdict"] = detail::visualVerdictAsJson(*visualVerdict);
              }
              if (!(ctx.visualJudge && ctx.captureViewport) && !ctx.graph.referenceImages().empty())
              {
                  response["warnings"] = nlohmann::json::array(
                    {"Reference images were not compared: no vision judge or viewport capture is "
                     "available"});
              }
              if (ctx.todos != nullptr)
              {
                  nlohmann::json assumed = nlohmann::json::array();
                  for (auto const & item : ctx.todos->items())
                  {
                      for (std::size_t index = 0; index < item.checklist.size(); ++index)
                      {
                          auto const & entry = item.checklist[index];
                          if (entry.checked && entry.assumed)
                          {
                              assumed.push_back(
                                {{"todoId", item.id}, {"index", index}, {"label", entry.label}});
                          }
                      }
                  }
                  if (!assumed.empty())
                  {
                      response["assumedChecklistEntries"] = std::move(assumed);
                  }
              }
              co_return response;
          });

        registry.registerSyncTool(
          {"prune_beam",
           "Filter incompatible configurations via catalogue rules and prune candidates to the top beamWidth concepts.",
           {{"type", "object"},
            {"properties",
             {{"beamWidth", {{"type", "integer"}}},
              {"candidateIds", {{"type", "array"}, {"items", {{"type", "string"}}}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::size_t const beamWidth =
                static_cast<std::size_t>(std::max(1, args.value("beamWidth", 3)));
              std::vector<std::string> requested = readStringArray(args, "candidateIds");
              std::vector<Configuration> candidates;
              for (auto const & [cid, cfg] : ctx.graph.configurations())
              {
                  if (!requested.empty()
                      && std::find(requested.begin(), requested.end(), cid) == requested.end())
                  {
                      continue;
                  }
                  Configuration evaluated = cfg;
                  if (ctx.validateModel)
                  {
                      evaluated.evaluation = ctx.validateModel(ctx.graph, evaluated);
                  }
                  else
                  {
                      evaluated.evaluation =
                        defaultEvaluateConfiguration(ctx.graph, ctx.catalogue, evaluated);
                  }
                  candidates.push_back(std::move(evaluated));
              }
              auto const survivors = ctx.catalogue.pruneBeam(candidates, beamWidth);
              nlohmann::json kept = nlohmann::json::array();
              for (auto const & s : survivors)
              {
                  kept.push_back({{"configurationId", s.id},
                                  {"name", s.name},
                                  {"pruningScore", s.evaluation.pruningScore},
                                  {"passed", s.evaluation.deterministicPassed},
                                  {"warnings", s.evaluation.deterministicWarnings}});
              }
              return {{"success", true},
                      {"beamWidth", beamWidth},
                      {"candidateCount", candidates.size()},
                      {"survivors", std::move(kept)}};
          });

        registry.registerSyncTool(
          {"get_bounding_box",
           "Return the current model bounding box, overall dimensions and placement in millimetres (world coordinates).",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (!ctx.document)
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              ctx.cache.syncPreviewTargetRevision(ctx.document->previewTargetRevision());
              if (ctx.cache.cachedBoundingBoxRevision == ctx.cache.assemblyRevision
                  && ctx.cache.cachedBoundingBoxPreviewRevision
                       == ctx.cache.lastPreviewTargetRevision
                  && ctx.cache.cachedBoundingBox.is_object())
              {
                  nlohmann::json cached = ctx.cache.cachedBoundingBox;
                  cached["cached"] = true;
                  return cached;
              }
              auto const bbox = ctx.document->computeBoundingBox();
              bool const valid =
                bbox.min.x < bbox.max.x && bbox.min.y < bbox.max.y && bbox.min.z < bbox.max.z;
              if (!valid)
              {
                  nlohmann::json err = {{"success", false}, {"error", "Bounding box is empty or invalid"}};
                  (void) attachProgramValidationBriefIfInvalid(ctx.document, err);
                  return err;
              }
              double const centerX = 0.5 * (static_cast<double>(bbox.min.x) + bbox.max.x);
              double const centerY = 0.5 * (static_cast<double>(bbox.min.y) + bbox.max.y);
              double const centerZ = 0.5 * (static_cast<double>(bbox.min.z) + bbox.max.z);
              nlohmann::json res = {{"success", true},
                                    {"min", {bbox.min.x, bbox.min.y, bbox.min.z}},
                                    {"max", {bbox.max.x, bbox.max.y, bbox.max.z}},
                                    {"dimensionsMm",
                                     {bbox.max.x - bbox.min.x, bbox.max.y - bbox.min.y,
                                      bbox.max.z - bbox.min.z}},
                                    // The offset is what most often makes a correct model look
                                    // wrong: geometry sits where the document placed it.
                                    {"centerMm", {centerX, centerY, centerZ}},
                                    {"offsetFromOriginMm", {centerX, centerY, centerZ}}};
              // The domain gates measure |min|/|max| per axis against the origin, so a box that
              // sits far from the origin can touch the domain even when its extent is small.
              // Without this context the agent sees two tools disagree and re-derives the same
              // contradiction forever.
              double const halfExtent = kDomainHalfExtentMm;
              std::array<double, 3> const boxMin{bbox.min.x, bbox.min.y, bbox.min.z};
              std::array<double, 3> const boxMax{bbox.max.x, bbox.max.y, bbox.max.z};
              auto const relation = classifyAgainstDomain(boxMin, boxMax, halfExtent);
              bool const entirelyOutside = relation == DomainRelation::Outside;
              bool const crossesDomain = relation == DomainRelation::Crossing;
              res["evaluationDomainHalfExtentMm"] = halfExtent;
              res["reachesDomain"] = entirelyOutside || crossesDomain;
              res["outsideEvaluationDomain"] = entirelyOutside;
              std::array<double, 3> const objectOrigin = designOriginMm(*ctx.document);
              res["objectOriginMm"] = {objectOrigin[0], objectOrigin[1], objectOrigin[2]};
              std::string domainInterpretation;
              if (entirelyOutside)
              {
                  domainInterpretation =
                    "World coordinates: the document transform places the model away from the "
                    "origin; do not move the geometry. Use minPoint/maxPoint around the model "
                    "when the domain matters.";
              }
              else if (crossesDomain)
              {
                  domainInterpretation =
                    "World coordinates: the box crosses the +/-"
                    + std::to_string(halfExtent)
                    + " mm evaluation domain and is clipped at the boundary.";
              }
              else if (std::abs(bbox.min.x) > halfExtent * 0.5 || std::abs(bbox.max.x) > halfExtent * 0.5
                       || std::abs(bbox.min.y) > halfExtent * 0.5
                       || std::abs(bbox.max.y) > halfExtent * 0.5
                       || std::abs(bbox.min.z) > halfExtent * 0.5
                       || std::abs(bbox.max.z) > halfExtent * 0.5)
              {
                  domainInterpretation =
                    "World coordinates: the box is offset from the origin; domain gates compare "
                    "each coordinate with +/-"
                    + std::to_string(halfExtent) + " mm, not the box extent.";
              }
              if (!domainInterpretation.empty())
              {
                  res["interpretation"] = std::move(domainInterpretation);
              }
              // A placeholder box is not a measurement: unlabelled, it reads as if the model really
              // is 400 mm across, which hides the out-of-bounds case entirely.
              compute::RenderBounds const asRenderBounds{
                .min = {bbox.min.x, bbox.min.y, bbox.min.z},
                .max = {bbox.max.x, bbox.max.y, bbox.max.z}};
              res["measured"] = !compute::isPlaceholderBuildVolume(asRenderBounds);
              if (auto const failure = ctx.document->getBoundsFailure(); failure.has_value())
              {
                  res.update(failure->toJson());
              }
              if (auto const probe = ctx.document->computeProbeBoundsIfUsable(); probe.has_value())
              {
                  // Voxel-sampled probes carry a known error margin; surfacing it keeps the agent
                  // from chasing sub-millimetre agreement that the probe cannot deliver.
                  res["errorBoundMm"] = probe->errorBound;
                  res["authoritative"] = probe->authoritative;
                  res["guarantee"] = toString(probe->guarantee);
                  res["probeDomainMm"] = {{"min",
                                           {probe->probeDomain.min[0],
                                            probe->probeDomain.min[1],
                                            probe->probeDomain.min[2]}},
                                          {"max",
                                           {probe->probeDomain.max[0],
                                            probe->probeDomain.max[1],
                                            probe->probeDomain.max[2]}}};
                  std::string const probeNote =
                    "Voxel probe error: +/-" + std::to_string(probe->errorBound) + " mm per axis.";
                  if (res.contains("interpretation"))
                  {
                      res["interpretation"] =
                        res["interpretation"].get<std::string>() + " " + probeNote;
                  }
                  else
                  {
                      res["interpretation"] = probeNote;
                  }
              }
              (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
              ctx.cache.cachedBoundingBoxRevision = ctx.cache.assemblyRevision;
              ctx.cache.cachedBoundingBoxPreviewRevision = ctx.cache.lastPreviewTargetRevision;
              ctx.cache.cachedBoundingBox = res;
              return res;
          });

        registry.registerSyncTool(
          {"measure_thickness",
           "Measure deterministic minimum wall thickness on the current model.",
           {{"type", "object"},
            {"properties", {{"minWallThicknessMm", {{"type", "number"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document)
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              auto ruleSet = ManufacturingValidator::resolveRuleSet(ctx.graph, ctx.manufacturingRules);
              ruleSet.limits.minWallThicknessMm =
                args.value("minWallThicknessMm", ruleSet.limits.minWallThicknessMm);
              PrintabilityLimits const limits = ruleSet.limits;
              auto const report =
                ManufacturingValidator::analyzeDocument(*ctx.document, ctx.graph, limits, &ruleSet);
              nlohmann::json res = {{"success", true},
                                    {"process", toString(ctx.graph.manufacturingProcess())},
                                    {"hasMeshMetrics", report.hasMeshMetrics},
                                    {"minWallThicknessMm", report.minWallThicknessMm},
                                    {"thresholdMm", limits.minWallThicknessMm},
                                    {"passed",
                                     report.minWallThicknessMm <= 0.0
                                       || report.minWallThicknessMm >= limits.minWallThicknessMm},
                                    {"warnings", report.warnings}};
              (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
              return res;
          });

        registry.registerSyncTool(
          {"check_printability",
           "Run full deterministic manufacturing and printability analysis (3MF validity, bounds, wall thickness, overhangs, bridges, materials).",
           {{"type", "object"},
            {"properties",
             {{"minWallThicknessMm", {{"type", "number"}}},
              {"maxOverhangAngleDeg", {{"type", "number"}}},
              {"maxBridgeLengthMm", {{"type", "number"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (!ctx.document)
              {
                  return {{"success", false}, {"error", "No active document"}};
              }
              auto ruleSet = ManufacturingValidator::resolveRuleSet(ctx.graph, ctx.manufacturingRules);
              ruleSet.limits.minWallThicknessMm =
                args.value("minWallThicknessMm", ruleSet.limits.minWallThicknessMm);
              ruleSet.limits.maxOverhangAngleDeg =
                args.value("maxOverhangAngleDeg", ruleSet.limits.maxOverhangAngleDeg);
              ruleSet.limits.maxBridgeLengthMm =
                args.value("maxBridgeLengthMm", ruleSet.limits.maxBridgeLengthMm);
              PrintabilityLimits const limits = ruleSet.limits;
              auto const report =
                ManufacturingValidator::analyzeDocument(*ctx.document, ctx.graph, limits, &ruleSet);
              notifyDesignStateChanged(ctx, DesignPhase::Validate);
              nlohmann::json res = report.toJson();
              res["success"] = true;
              res["process"] = toString(ctx.graph.manufacturingProcess());
              res["ruleSetId"] = ruleSet.id;
              // "Not measured on purpose" must never read as "measured and clean".
              res["analysisSkipped"] = ruleSet.isUnconstrained();
              res["blockingViolations"] = hasBlockingViolations(evaluateRules(report, ruleSet));
              (void) attachProgramValidationBriefIfInvalid(ctx.document, res);
              return res;
          });

        registry.registerSyncTool(
          {"set_manufacturing_process",
           "Set the target manufacturing process preset (fdm, dmls_alsi10mg, sls_pa12, sla) or 'unconstrained' for concept design with no DfAM limits, plus optional printability limit overrides for validation and finish_design.",
           {{"type", "object"},
            {"properties",
             {{"process",
               {{"type", "string"},
                {"enum",
                 {"unconstrained",
                  "none",
                  "design_only",
                  "fdm",
                  "dmls_alsi10mg",
                  "metal_am",
                  "dmls",
                  "sls_pa12",
                  "sls",
                  "sla"}}}},
              {"minWallThicknessMm", {{"type", "number"}}},
              {"maxOverhangAngleDeg", {{"type", "number"}}},
              {"maxUnsupportedOverhangRatio", {{"type", "number"}}},
              {"maxBridgeLengthMm", {{"type", "number"}}},
              {"minClearanceMm", {{"type", "number"}}},
              {"maxBuildVolumeMm",
               {{"type", "array"}, {"items", {{"type", "number"}}}, {"minItems", 3}, {"maxItems", 3}}}}},
            {"required", {"process"}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const procStr = args.value("process", "fdm");
              ManufacturingProcess const process = manufacturingProcessFromString(procStr);
              ctx.graph.setManufacturingProcess(process);
              // Echo the active rule set's limits, not leftover per-graph defaults, so the
              // response never contradicts the rule set validation will use (e.g. FDM numbers
              // under "unconstrained"). The catalogue has the last word; the per-graph limits
              // are the fallback.
              PrintabilityLimits limits = ctx.graph.printabilityLimits();
              if (auto const * preset =
                    ctx.manufacturingRules != nullptr
                      ? ctx.manufacturingRules->find(ctx.graph.ruleSetId())
                      : nullptr)
              {
                  limits = preset->limits;
              }
              limits.minWallThicknessMm =
                args.value("minWallThicknessMm", limits.minWallThicknessMm);
              limits.maxOverhangAngleDeg =
                args.value("maxOverhangAngleDeg", limits.maxOverhangAngleDeg);
              limits.maxUnsupportedOverhangRatio =
                args.value("maxUnsupportedOverhangRatio", limits.maxUnsupportedOverhangRatio);
              limits.maxBridgeLengthMm = args.value("maxBridgeLengthMm", limits.maxBridgeLengthMm);
              limits.minClearanceMm = args.value("minClearanceMm", limits.minClearanceMm);
              if (args.contains("maxBuildVolumeMm") && args["maxBuildVolumeMm"].is_array()
                  && args["maxBuildVolumeMm"].size() == 3)
              {
                  limits.maxBuildVolumeMm = {args["maxBuildVolumeMm"][0].get<double>(),
                                             args["maxBuildVolumeMm"][1].get<double>(),
                                             args["maxBuildVolumeMm"][2].get<double>()};
              }
              ctx.graph.setPrintabilityLimits(limits);
              notifyDesignStateChanged(ctx);
              return {{"success", true},
                      {"process", toString(ctx.graph.manufacturingProcess())},
                      {"ruleSetId", ctx.graph.ruleSetId()},
                      {"limits",
                       {{"minWallThicknessMm", limits.minWallThicknessMm},
                        {"maxOverhangAngleDeg", limits.maxOverhangAngleDeg},
                        {"maxUnsupportedOverhangRatio", limits.maxUnsupportedOverhangRatio},
                        {"maxBridgeLengthMm", limits.maxBridgeLengthMm},
                        {"minClearanceMm", limits.minClearanceMm},
                        {"maxBuildVolumeMm", limits.maxBuildVolumeMm}}}};
          });

        registry.registerSyncTool(
          {"list_manufacturing_rule_sets",
           "List available manufacturing rule sets (shipped presets and user overrides) with their ids, families, and enabled rules.",
           {{"type", "object"}, {"properties", nlohmann::json::object()}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const &) -> nlohmann::json
          {
              if (ctx.manufacturingRules == nullptr)
              {
                  return {{"success", false}, {"error", "No manufacturing rule catalogue available"}};
              }
              nlohmann::json sets = nlohmann::json::array();
              for (auto const & set : ctx.manufacturingRules->ruleSets())
              {
                  sets.push_back({{"id", set.id},
                                  {"displayName", set.displayName},
                                  {"family", set.family},
                                  {"powderBed", set.isPowderBed()},
                                  {"rules", set.toJson()["rules"]}});
              }
              return {{"success", true},
                      {"activeRuleSetId", ctx.graph.ruleSetId()},
                      {"ruleSets", std::move(sets)}};
          });

        registry.registerSyncTool(
          {"get_manufacturing_rules",
           "Get the active (or a named) manufacturing rule set: limits, rule severities, and enabled flags.",
           {{"type", "object"},
            {"properties", {{"ruleSetId", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              auto const ruleSet = ManufacturingValidator::resolveRuleSet(ctx.graph, ctx.manufacturingRules);
              std::string const requested = args.value("ruleSetId", "");
              if (!requested.empty() && ctx.manufacturingRules != nullptr)
              {
                  if (auto const * found = ctx.manufacturingRules->find(requested))
                  {
                      return {{"success", true}, {"active", requested == ruleSet.id}, {"ruleSet", found->toJson()}};
                  }
                  return {{"success", false}, {"error", "Unknown ruleSetId: " + requested}};
              }
              return {{"success", true}, {"active", true}, {"ruleSet", ruleSet.toJson()}};
          });

        registry.registerSyncTool(
          {"set_manufacturing_rules",
           "Choose a shipped manufacturing rule set by id, or adjust the active rule set: enable/disable rules, change severities, and override limits. Applies to this graph only unless saveAsUserDefault is true.",
           {{"type", "object"},
            {"properties",
             {{"ruleSetId", {{"type", "string"}}},
              {"rules",
               {{"type", "array"},
                {"items",
                 {{"type", "object"},
                  {"properties",
                   {{"id", {{"type", "string"}}},
                    {"severity", {{"enum", {"info", "warning", "error"}}}},
                    {"enabled", {{"type", "boolean"}}}}},
                  {"required", {"id"}}}}}},
              {"limits", {{"type", "object"}}},
              {"saveAsUserDefault", {{"type", "boolean"}}}}}},
           tools::ToolPolicy::DesignGraphModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              if (ctx.manufacturingRules == nullptr)
              {
                  return {{"success", false}, {"error", "No manufacturing rule catalogue available"}};
              }
              ManufacturingRuleSet ruleSet = ManufacturingValidator::resolveRuleSet(ctx.graph, ctx.manufacturingRules);
              if (args.contains("ruleSetId") && args["ruleSetId"].is_string())
              {
                  auto const * base = ctx.manufacturingRules->find(args["ruleSetId"].get<std::string>());
                  if (base == nullptr)
                  {
                      return {{"success", false}, {"error", "Unknown ruleSetId"}};
                  }
                  ruleSet = *base;
              }
              if (args.contains("limits") && args["limits"].is_object())
              {
                  nlohmann::json merged = ruleSet.toJson();
                  merged["limits"] = args["limits"];
                  ManufacturingRuleSet probe;
                  if (!probe.fromJson(merged))
                  {
                      return {{"success", false}, {"error", "Invalid limits object"}};
                  }
                  ruleSet.limits = probe.limits;
              }
              if (args.contains("rules") && args["rules"].is_array())
              {
                  for (auto const & entry : args["rules"])
                  {
                      if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string())
                      {
                          continue;
                      }
                      std::string const ruleId = entry["id"].get<std::string>();
                      auto spec = std::find_if(ruleSet.rules.begin(),
                                               ruleSet.rules.end(),
                                               [&ruleId](RuleSpec const & s) { return s.id == ruleId; });
                      if (spec == ruleSet.rules.end())
                      {
                          return {{"success", false}, {"error", "Unknown rule id for this rule set: " + ruleId}};
                      }
                      if (entry.contains("enabled") && entry["enabled"].is_boolean())
                      {
                          spec->enabled = entry["enabled"].get<bool>();
                      }
                      if (entry.contains("severity") && entry["severity"].is_string())
                      {
                          RuleSeverity severity = spec->severity;
                          if (!ruleSeverityFromString(entry["severity"].get<std::string>(), severity))
                          {
                              return {{"success", false}, {"error", "Unknown severity"}};
                          }
                          spec->severity = severity;
                      }
                  }
              }
              ctx.graph.setRuleSetOverride(ruleSet);
              if (args.value("saveAsUserDefault", false) && !ctx.manufacturingRulesUserFile.empty())
              {
                  if (!ctx.manufacturingRules->saveUserOverride(ctx.manufacturingRulesUserFile, ruleSet))
                  {
                      return {{"success", true},
                              {"ruleSetId", ruleSet.id},
                              {"warning", "Applied to graph, but writing the user default file failed"}};
                  }
              }
              notifyDesignStateChanged(ctx);
              return {{"success", true}, {"ruleSetId", ruleSet.id}, {"ruleSet", ruleSet.toJson()}};
          });

        registry.registerSyncTool(
          {"compare_variants",
           "Compare two or more variants (or all variants of a nodeId) side by side across parameters, interfaces, and evaluations.",
           {{"type", "object"},
            {"properties",
             {{"nodeId", {{"type", "string"}}},
              {"variantIds", {{"type", "array"}, {"items", {{"type", "string"}}}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::vector<std::string> ids = readStringArray(args, "variantIds");
              std::string const nid = args.value("nodeId", "");
              if (ids.empty() && !nid.empty())
              {
                  if (auto const * node = ctx.graph.findNode(nid))
                  {
                      ids = node->variantIds;
                  }
              }
              if (ids.empty())
              {
                  return {{"success", false}, {"error", "Provide variantIds or a nodeId with variants"}};
              }
              nlohmann::json compared = nlohmann::json::array();
              for (auto const & vid : ids)
              {
                  auto const * v = ctx.graph.findVariant(vid);
                  if (!v)
                  {
                      continue;
                  }
                  compared.push_back({{"id", v->id},
                                      {"nodeId", v->nodeId},
                                      {"name", v->name},
                                      {"status", toString(v->status)},
                                      {"fidelity", toString(v->fidelity)},
                                      {"parameters", v->parameters},
                                      {"functionName", v->functionName},
                                      {"modelResourceId", v->modelResourceId},
                                      {"interfaceCount", v->interfaces.size()},
                                      {"pruningScore", v->evaluation.pruningScore},
                                      {"passed", v->evaluation.deterministicPassed},
                                      {"warnings", v->evaluation.deterministicWarnings}});
              }
              return {{"success", true}, {"variants", std::move(compared)}};
          });

        registry.registerSyncTool(
          {"compare_checkpoint",
           "Compare a stored checkpoint against the current assembly.",
           {{"type", "object"},
            {"required", {"checkpointId"}},
            {"properties", {{"checkpointId", {{"type", "string"}}}}}},
           tools::ToolPolicy::ReadOnly},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const cid = args.value("checkpointId", "");
              if (!ctx.checkpoints.hasCheckpoint(cid))
              {
                  return {{"success", false}, {"error", "Unknown checkpointId: " + cid}};
              }
              if (ctx.document && ctx.document->getAssembly())
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  nlohmann::json diff =
                    ctx.checkpoints.compareCheckpoint(cid, *ctx.document->getAssembly());
                  diff["success"] = true;
                  return diff;
              }
              nodes::Assembly emptyAssembly;
              nlohmann::json diff = ctx.checkpoints.compareCheckpoint(cid, emptyAssembly);
              diff["success"] = true;
              return diff;
          });

        registry.registerSyncTool(
          {"fork_from_checkpoint",
           "Restore a checkpoint and fork a new active configuration in the design graph to explore an alternative branch.",
           {{"type", "object"},
            {"required", {"checkpointId"}},
            {"properties",
             {{"checkpointId", {{"type", "string"}}}, {"name", {{"type", "string"}}}}}},
           tools::ToolPolicy::ModelModification},
          [&ctx](nlohmann::json const & args) -> nlohmann::json
          {
              std::string const cpId = args.value("checkpointId", "");
              if (!ctx.checkpoints.hasCheckpoint(cpId))
              {
                  return {{"success", false}, {"error", "Unknown checkpointId: " + cpId}};
              }
              if (ctx.document && ctx.document->getAssembly())
              {
                  auto const assemblyToken = ctx.document->waitForAssemblyToken();
                  if (!ctx.checkpoints.restoreCheckpoint(cpId, *ctx.document->getAssembly()))
                  {
                      return {{"success", false},
                              {"error", "Failed to restore checkpoint: " + cpId}};
                  }
              }
              std::unordered_map<std::string, std::string> baseSelections;
              if (auto const active = ctx.graph.activeConfiguration())
              {
                  baseSelections = active->selectedVariants;
              }
              std::string const forkName = args.value("name", "Fork from " + cpId);
              std::string const newCfgId =
                ctx.graph.createConfiguration(forkName, std::move(baseSelections));
              (void)ctx.graph.activateConfiguration(newCfgId);
              return {{"success", true},
                      {"checkpointId", cpId},
                      {"configurationId", newCfgId},
                      {"name", forkName}};
          });

        registry.registerTool(std::make_shared<AskUserTool>(ctx));
        registry.registerTool(std::make_shared<GenerateReferenceImageTool>(ctx));
    }
} // namespace gladius::design::detail
