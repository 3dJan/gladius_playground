#include "PrivacyFilter.h"

#include <algorithm>
#include <cctype>
#include <optional>

namespace gladius::agent
{
    namespace
    {
        [[nodiscard]] std::string lower(std::string value)
        {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c)
                           { return static_cast<char>(std::tolower(c)); });
            return value;
        }

        [[nodiscard]] bool containsAny(std::string const & value,
                                       std::initializer_list<char const *> needles)
        {
            return std::any_of(needles.begin(), needles.end(), [&value](char const * needle)
                               { return value.find(needle) != std::string::npos; });
        }

        [[nodiscard]] bool isOneOf(std::string const & name,
                                   std::initializer_list<char const *> names)
        {
            return std::any_of(names.begin(), names.end(),
                               [&name](char const * candidate) { return name == candidate; });
        }

        [[nodiscard]] bool isRawGeometryTool(std::string const & name)
        {
            return isOneOf(name, {"export_raw_mesh", "get_raw_mesh", "export_mesh", "get_mesh"})
                   || containsAny(name, {"raw_mesh", "rawmesh"});
        }

        [[nodiscard]] bool isValidationTool(std::string const & name)
        {
            return isOneOf(name,
                           {"check_printability",
                            "validate_program_snippet",
                            "get_program_validation",
                            "measure_thickness",
                            "get_bounding_box",
                            "inspect_plane_intersection",
                            "finish_design",
                            "request_visual_review",
                            "score_component_reusability",
                            "compare_checkpoint"});
        }

        [[nodiscard]] bool isConversationTool(std::string const & name)
        {
            return isOneOf(name,
                           {"ask_user",
                            "report_subtask",
                            "report_component",
                            "report_iteration_decision",
                            "report_library_selection",
                            "add_requirement",
                            "revise_requirement",
                            "create_todo_list",
                            "add_todo_item",
                            "update_todo_item",
                            "delete_todo_item",
                            "create_design_plan",
                            "update_design_plan"});
        }

        [[nodiscard]] bool isKnownTool(std::string const & name)
        {
            static constexpr char const * names[] = {
              "ask_user",          "report_subtask",       "report_component",
              "report_iteration_decision",               "report_library_selection",
              "add_requirement",   "revise_requirement",   "create_todo_list",
              "add_todo_item",     "update_todo_item",     "delete_todo_item",
              "create_design_plan", "update_design_plan",  "check_printability",
              "validate_program_snippet",                 "get_program_validation",
              "measure_thickness",
              "get_bounding_box",  "inspect_plane_intersection",
              "finish_design",     "request_visual_review", "score_component_reusability",
              "compare_checkpoint", "capture_viewport",     "generate_reference_image",
              "export_raw_mesh",   "get_raw_mesh",         "export_mesh",
              "get_mesh",          "get_model_summary",    "get_program_snippet",
              "set_program_snippet", "set_program_snippets", "get_design_summary",
              "get_design_plan",   "get_node",             "get_children",
              "search_library_items", "get_library_item",   "query_catalogue",
              "get_active_configuration",                  "list_todos",
              "search_knowledge",  "store_knowledge"};
            return std::any_of(std::begin(names),
                               std::end(names),
                               [&name](char const * candidate) { return name == candidate; })
                   || isRawGeometryTool(name) || isValidationTool(name)
                   || isConversationTool(name);
        }

        [[nodiscard]] bool isAllowed(ToolDataKind kind, PrivacySettings const & privacy) noexcept
        {
            switch (kind)
            {
            case ToolDataKind::Conversation:
                return privacy.allowConversationText;
            case ToolDataKind::ModelMetadata:
                return privacy.allowModelMetadata;
            case ToolDataKind::Validation:
                return privacy.allowValidationResults;
            case ToolDataKind::RawGeometry:
                return privacy.allowRawGeometry;
            }
            return false;
        }

        [[nodiscard]] char const * reasonFor(ToolDataKind kind) noexcept
        {
            switch (kind)
            {
            case ToolDataKind::Conversation:
                return "conversation text is disabled by privacy settings";
            case ToolDataKind::ModelMetadata:
                return "model metadata is disabled by privacy settings";
            case ToolDataKind::Validation:
                return "validation results are disabled by privacy settings";
            case ToolDataKind::RawGeometry:
                return "raw geometry is disabled by privacy settings";
            }
            return "payload is disabled by privacy settings";
        }

        [[nodiscard]] nlohmann::json redacted(ToolDataKind kind)
        {
            return nlohmann::json{{"redacted", true}, {"reason", reasonFor(kind)}};
        }

        enum class ImagePayloadKind
        {
            Viewport,
            Reference,
            Unknown
        };

        [[nodiscard]] bool isRawGeometryKey(std::string const & lowered) noexcept
        {
            return lowered == "mesh" || lowered == "geometry"
                   || containsAny(lowered,
                                  {"vertices", "indices", "rawmesh", "raw_mesh", "meshdata",
                                   "rawgeometry", "raw_geometry"});
        }

        [[nodiscard]] std::string normalizedKey(std::string const & lowered)
        {
            std::string out;
            out.reserve(lowered.size());
            for (unsigned char const c : lowered)
            {
                if (std::isalnum(c) != 0)
                {
                    out.push_back(static_cast<char>(std::tolower(c)));
                }
            }
            return out;
        }

        [[nodiscard]] bool isImagePayloadKey(std::string const & lowered)
        {
            // Match complete payload keys, not arbitrary text containing "image" or "png".
            // In particular, imageDescription/imageCaption are conversation metadata, not bytes.
            std::string const key = normalizedKey(lowered);
            return isOneOf(key,
                           {"base64",
                            "png",
                            "pngbase64",
                            "image",
                            "imagebase64",
                            "imagedata",
                            "imagedataurl",
                            "imageurl",
                            "jpeg",
                            "jpegbase64",
                            "jpg",
                            "jpgbase64",
                            "preview",
                            "previewbase64",
                            "previewpngbase64",
                            "reference",
                            "referencebase64",
                            "referencepngbase64",
                            "viewport",
                            "viewportbase64",
                            "viewportpngbase64"});
        }

        [[nodiscard]] bool isImageContainerKey(std::string const & lowered)
        {
            std::string const key = normalizedKey(lowered);
            return isOneOf(key,
                           {"image",
                            "images",
                            "preview",
                            "previews",
                            "viewport",
                            "viewports",
                            "reference",
                            "references",
                            "referenceimage",
                            "referenceimages",
                            "viewportimage",
                            "viewportimages",
                            "renderedimage",
                            "renderedimages"});
        }

        [[nodiscard]] bool isImageDataKey(std::string const & lowered)
        {
            std::string const key = normalizedKey(lowered);
            return isOneOf(key,
                           {"data",
                            "base64",
                            "bytes",
                            "content",
                            "dataurl",
                            "imageurl",
                            "png",
                            "jpeg",
                            "jpg"});
        }

        [[nodiscard]] bool isExplicitViewportImageKey(std::string const & lowered) noexcept
        {
            std::string const key = normalizedKey(lowered);
            return key.find("preview") != std::string::npos
                   || key.find("viewport") != std::string::npos
                   || key == "renderedimage" || key == "renderedimages";
        }

        [[nodiscard]] bool isExplicitReferenceImageKey(std::string const & lowered) noexcept
        {
            std::string const key = normalizedKey(lowered);
            return key.find("reference") != std::string::npos || key == "pngbase64";
        }

        [[nodiscard]] ImagePayloadKind imagePayloadKind(std::string const & toolName,
                                                        std::string const & lowered)
        {
            // An explicit key describes the payload itself and must win over the tool default.
            // This matters when one result contains both a viewport and a reference image.
            if (isExplicitViewportImageKey(lowered))
            {
                return ImagePayloadKind::Viewport;
            }
            if (isExplicitReferenceImageKey(lowered))
            {
                return ImagePayloadKind::Reference;
            }
            if (toolName == "generate_reference_image")
            {
                return ImagePayloadKind::Reference;
            }
            if (toolName == "capture_viewport" || toolName == "inspect_plane_intersection"
                || toolName == "set_program_snippet" || toolName == "set_program_snippets")
            {
                return ImagePayloadKind::Viewport;
            }
            return ImagePayloadKind::Unknown;
        }

        [[nodiscard]] ImagePayloadKind nestedImageKind(
          std::string const & toolName,
          std::string const & lowered,
          std::optional<ImagePayloadKind> const & inherited)
        {
            if (isExplicitViewportImageKey(lowered))
            {
                return ImagePayloadKind::Viewport;
            }
            if (isExplicitReferenceImageKey(lowered))
            {
                return ImagePayloadKind::Reference;
            }
            // Generic data/base64/content keys inherit the enclosing image's provenance. If the
            // enclosing object has no known provenance, retaining Unknown makes the leaf fail
            // closed instead of guessing from the tool name.
            if (inherited.has_value())
            {
                return *inherited;
            }
            return imagePayloadKind(toolName, lowered);
        }

        [[nodiscard]] bool isImagePayloadAllowed(ImagePayloadKind kind,
                                                 PrivacySettings const & privacy) noexcept
        {
            switch (kind)
            {
            case ImagePayloadKind::Viewport:
                return privacy.allowViewportImages;
            case ImagePayloadKind::Reference:
                return privacy.allowReferenceImages;
            case ImagePayloadKind::Unknown:
                return false;
            }
            return false;
        }

        [[nodiscard]] nlohmann::json redactedImage(ImagePayloadKind kind)
        {
            char const * reason = "image provenance is unknown; refusing to send it";
            if (kind == ImagePayloadKind::Viewport)
            {
                reason = "viewport images are disabled by privacy settings";
            }
            else if (kind == ImagePayloadKind::Reference)
            {
                reason = "reference images are disabled by privacy settings";
            }
            return nlohmann::json{{"redacted", true}, {"reason", reason}};
        }

        [[nodiscard]] bool classifySensitiveKey(std::string const & lowered,
                                                ToolDataKind & kind) noexcept
        {
            if (isRawGeometryKey(lowered))
            {
                kind = ToolDataKind::RawGeometry;
                return true;
            }
            if (containsAny(lowered,
                            {"validation", "printability", "thickness", "overhang", "bridge",
                             "renderable", "gate", "verdict", "issues", "metrics"}))
            {
                kind = ToolDataKind::Validation;
                return true;
            }
            if (containsAny(lowered,
                            {"text", "message", "prompt", "request", "goal", "description",
                             "label", "title", "summary", "answer", "question", "requirement",
                             "caption"}))
            {
                kind = ToolDataKind::Conversation;
                return true;
            }
            if (containsAny(lowered,
                            {"program", "snippet", "function", "graph", "catalog", "library",
                             "configuration", "inventory", "bounds", "nodeid", "variantid",
                             "referenceid", "checkpointid", "taskid", "todoid", "milestoneid",
                             "configurationid", "functionid", "modelresourceid", "phase", "status",
                             "success", "width", "height", "camera", "projection", "mimetype",
                             "activepreviewtarget", "imageattached", "visionunsupported",
                             "imageerror", "imagename", "imageid", "imagekind", "imagebytes"}))
            {
                kind = ToolDataKind::ModelMetadata;
                return true;
            }
            return false;
        }

        /// @brief A key can belong to several categories (for example validationDescription).
        /// @details Redact when any matching category is disabled; choosing only the first matching
        ///          category would otherwise leak the other category's value.
        [[nodiscard]] std::optional<ToolDataKind> disabledKeyKind(
          std::string const & lowered,
          PrivacySettings const & privacy) noexcept
        {
            if (isRawGeometryKey(lowered) && !privacy.allowRawGeometry)
            {
                return ToolDataKind::RawGeometry;
            }
            if (containsAny(lowered,
                            {"validation", "printability", "thickness", "overhang", "bridge",
                             "renderable", "gate", "verdict", "issues", "metrics"})
                && !privacy.allowValidationResults)
            {
                return ToolDataKind::Validation;
            }
            if (containsAny(lowered,
                            {"text", "message", "prompt", "request", "goal", "description",
                             "label", "title", "summary", "answer", "question", "requirement",
                             "caption"})
                && !privacy.allowConversationText)
            {
                return ToolDataKind::Conversation;
            }
            if (containsAny(lowered,
                            {"program", "snippet", "function", "graph", "catalog", "library",
                             "configuration", "inventory", "bounds", "nodeid", "variantid",
                             "referenceid", "checkpointid", "taskid", "todoid", "milestoneid",
                             "configurationid", "functionid", "modelresourceid", "phase", "status",
                             "success", "width", "height", "camera", "projection", "mimetype",
                             "activepreviewtarget", "imageattached", "visionunsupported",
                             "imageerror", "imagename", "imageid", "imagekind", "imagebytes"})
                && !privacy.allowModelMetadata)
            {
                return ToolDataKind::ModelMetadata;
            }
            return std::nullopt;
        }

        [[nodiscard]] bool containsImagePayload(nlohmann::json const & value,
                                                bool imageContext = false)
        {
            if (value.is_object())
            {
                for (auto it = value.begin(); it != value.end(); ++it)
                {
                    std::string const lowered = lower(it.key());
                    bool const childImageContext = imageContext || isImageContainerKey(lowered)
                                                   || isImagePayloadKey(lowered);
                    if (it.value().is_string()
                        && (isImagePayloadKey(lowered)
                            || (imageContext && isImageDataKey(lowered))))
                    {
                        return true;
                    }
                    if (containsImagePayload(it.value(), childImageContext))
                    {
                        return true;
                    }
                }
            }
            else if (value.is_array())
            {
                for (auto const & item : value)
                {
                    if (containsImagePayload(item, imageContext))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        [[nodiscard]] nlohmann::json redactJson(
          nlohmann::json const & value,
          PrivacySettings const & privacy,
          std::string const & toolName,
          ToolDataKind inheritedKind,
          std::optional<ImagePayloadKind> imageKind = std::nullopt)
        {
            if ((value.is_object() || value.is_array())
                && !isAllowed(inheritedKind, privacy)
                && !containsImagePayload(value, imageKind.has_value()))
            {
                return redacted(inheritedKind);
            }
            if (value.is_object())
            {
                nlohmann::json out = nlohmann::json::object();
                for (auto it = value.begin(); it != value.end(); ++it)
                {
                    std::string const lowered = lower(it.key());
                    bool const rawGeometryTool = isRawGeometryTool(toolName);
                    bool const imageKey = !rawGeometryTool && isImagePayloadKey(lowered);
                    bool const imageContainer = !rawGeometryTool && isImageContainerKey(lowered);
                    bool const imageData = !rawGeometryTool && imageKind.has_value()
                                           && isImageDataKey(lowered);
                    if ((imageKey || imageContainer || imageData)
                        && (it.value().is_string() || it.value().is_object()
                            || it.value().is_array()))
                    {
                        ImagePayloadKind const kind =
                          nestedImageKind(toolName, lowered, imageKind);
                        if (it.value().is_string())
                        {
                            out[it.key()] = isImagePayloadAllowed(kind, privacy)
                                              ? it.value()
                                              : redactedImage(kind);
                        }
                        else
                        {
                            out[it.key()] = redactJson(
                              it.value(), privacy, toolName, inheritedKind, kind);
                        }
                        continue;
                    }
                    if (auto const disabled = disabledKeyKind(lowered, privacy); disabled.has_value())
                    {
                        out[it.key()] = redacted(*disabled);
                        continue;
                    }
                    ToolDataKind keyKind = inheritedKind;
                    (void) classifySensitiveKey(lowered, keyKind);
                    out[it.key()] = redactJson(it.value(), privacy, toolName, keyKind);
                }
                return out;
            }
            if (value.is_array())
            {
                nlohmann::json out = nlohmann::json::array();
                for (auto const & item : value)
                {
                    out.push_back(
                      redactJson(item, privacy, toolName, inheritedKind, imageKind));
                }
                return out;
            }
            if (imageKind.has_value())
            {
                return isImagePayloadAllowed(*imageKind, privacy) ? value : redactedImage(*imageKind);
            }
            return isAllowed(inheritedKind, privacy) ? value : redacted(inheritedKind);
        }
    } // namespace

    ToolDataKind toolDataKind(std::string const & toolName) noexcept
    {
        if (isRawGeometryTool(toolName))
        {
            return ToolDataKind::RawGeometry;
        }
        if (isValidationTool(toolName))
        {
            return ToolDataKind::Validation;
        }
        if (isConversationTool(toolName))
        {
            return ToolDataKind::Conversation;
        }
        return ToolDataKind::ModelMetadata;
    }

    bool isImageAllowed(ImageContent const & image, PrivacySettings const & privacy) noexcept
    {
        switch (image.kind)
        {
        case ImageContentKind::Reference:
            return privacy.allowReferenceImages;
        case ImageContentKind::Viewport:
            return privacy.allowViewportImages;
        case ImageContentKind::Unknown:
            return false;
        }
        return false;
    }

    nlohmann::json redactToolPayload(nlohmann::json const & payload,
                                     PrivacySettings const & privacy,
                                     std::string const & toolName)
    {
        ToolDataKind const kind = toolDataKind(toolName);
        if (kind == ToolDataKind::RawGeometry && !privacy.allowRawGeometry)
        {
            return redacted(ToolDataKind::RawGeometry);
        }
        if (!isAllowed(kind, privacy) && !containsImagePayload(payload))
        {
            return redacted(kind);
        }
        // An unidentified result cannot be assigned to a privacy category. When textual privacy
        // is restricted, fail closed instead of relying on key names that the tool may not use.
        // The default raw-geometry setting alone must not stub every ordinary custom tool result.
        if (!isKnownTool(toolName)
            && (!privacy.allowConversationText || !privacy.allowModelMetadata
                || !privacy.allowValidationResults))
        {
            return redacted(ToolDataKind::ModelMetadata);
        }
        return redactJson(payload, privacy, toolName, kind);
    }

    Message filterMessageForPrivacy(
      Message const & message,
      PrivacySettings const & privacy,
      std::map<std::string, std::string> const & toolNamesByCallId,
      bool * droppedPart)
    {
        Message out;
        out.role = message.role;
        bool changed = false;
        for (auto const & part : message.parts)
        {
            if (auto const * text = std::get_if<TextContent>(&part))
            {
                if (!privacy.allowConversationText)
                {
                    // Keep the message and its position in the exchange. The placeholder contains
                    // no user or model data, so an empty message cannot invalidate a provider call.
                    out.parts.push_back(
                      TextContent{"[conversation text withheld by privacy settings]"});
                    changed = true;
                    continue;
                }
                out.parts.push_back(*text);
                continue;
            }
            if (auto const * image = std::get_if<ImageContent>(&part))
            {
                if (!isImageAllowed(*image, privacy))
                {
                    out.parts.push_back(TextContent{"[image withheld by privacy settings]"});
                    changed = true;
                    continue;
                }
                out.parts.push_back(*image);
                continue;
            }
            if (auto const * call = std::get_if<ToolCall>(&part))
            {
                ToolCall filtered = *call;
                filtered.arguments = redactToolPayload(call->arguments, privacy, call->name);
                changed = changed || filtered.arguments != call->arguments;
                out.parts.push_back(std::move(filtered));
                continue;
            }
            if (auto const * result = std::get_if<ToolResult>(&part))
            {
                ToolResult filtered = *result;
                auto const it = toolNamesByCallId.find(result->callId);
                std::string const toolName = it != toolNamesByCallId.end() ? it->second : std::string{};
                filtered.value = redactToolPayload(result->value, privacy, toolName);
                changed = changed || filtered.value != result->value;
                out.parts.push_back(std::move(filtered));
                continue;
            }
        }
        if (droppedPart != nullptr)
        {
            *droppedPart = changed;
        }
        return out;
    }
} // namespace gladius::agent
