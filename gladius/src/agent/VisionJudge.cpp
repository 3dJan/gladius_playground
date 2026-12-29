#include "VisionJudge.h"

#include "Conversation.h"
#include "PrivacyFilter.h"
#include "trace/AgentTrace.h"
#include "../io/CancellationToken.h"

#include <algorithm>
#include <exception>
#include <string>
#include <utility>

namespace gladius::agent
{
    namespace
    {
        constexpr char const * const kVisionJudgeSystemPrompt =
          "You are a strict, independent QA judge for 3D CAD models produced by a design agent.\n"
          "You are shown the user's original request in their own words, the design goal, "
          "requirements, visual inspection criteria, and any user/concept reference images.\n"
          "The requirements were written by the design agent and may under-specify, over-specify, "
          "or misread what the user asked for. Reason from the user's request first: report what "
          "is missing to fulfil the user's stated intent even when the requirement list says the "
          "model is complete, and do not fail the model for agent-invented criteria the user never "
          "asked for.\n"
          "Judge only what is visible in the images.\n"
          "Faces that point away from the scene light are rendered dark; a dark area is not by "
          "itself evidence of a missing feature.\n"
          "When reference images are provided, also verify that the produced model preserves the "
          "reference morphology, topology, and key additive-manufacturing features (such as organic "
          "branching load paths, lattice/TPMS webs, or sculpted contours) rather than substituting "
          "a generic flat/rectilinear approximation.\n"
          "Answer with a single JSON object and nothing else, using exactly this shape:\n"
          "{\"passes\": true|false, \"confidence\": 0.0-1.0, \"observed\": \"<what you see>\", "
          "\"issues\": [\"<each reason the model fails, empty if none>\"]}\n"
          "Set passes to false whenever a required feature, connector, profile, or proportion is "
          "missing, deformed, or not clearly visible.";

        [[nodiscard]] std::size_t findObjectEnd(std::string const & text, std::size_t openPos)
        {
            int depth = 0;
            bool inString = false;
            bool escaped = false;
            for (std::size_t i = openPos; i < text.size(); ++i)
            {
                char const c = text[i];
                if (inString)
                {
                    if (escaped)
                    {
                        escaped = false;
                    }
                    else if (c == '\\')
                    {
                        escaped = true;
                    }
                    else if (c == '"')
                    {
                        inString = false;
                    }
                    continue;
                }
                if (c == '"')
                {
                    inString = true;
                }
                else if (c == '{')
                {
                    ++depth;
                }
                else if (c == '}' && --depth == 0)
                {
                    return i;
                }
            }
            return std::string::npos;
        }

        [[nodiscard]] double readConfidence(nlohmann::json const & obj)
        {
            if (!obj.contains("confidence"))
            {
                return 0.0;
            }
            auto const & value = obj["confidence"];
            if (value.is_number())
            {
                return value.get<double>();
            }
            if (value.is_string())
            {
                try
                {
                    return std::stod(value.get<std::string>());
                }
                catch (std::exception const &)
                {
                    return 0.0;
                }
            }
            return 0.0;
        }
    } // namespace

    nlohmann::json VisionVerdict::toJson() const
    {
        return {{"available", available},
                {"passes", passes},
                {"confidence", confidence},
                {"observed", observed},
                {"issues", issues},
                {"error", error}};
    }

    nlohmann::json VisionJudge::extractJson(std::string const & text)
    {
        auto const openPos = text.find('{');
        if (openPos == std::string::npos)
        {
            return nlohmann::json();
        }
        auto const closePos = findObjectEnd(text, openPos);
        if (closePos == std::string::npos)
        {
            return nlohmann::json();
        }
        auto parsed =
          nlohmann::json::parse(text.substr(openPos, closePos - openPos + 1), nullptr, false);
        return parsed.is_discarded() ? nlohmann::json() : parsed;
    }

    coro::task<VisionVerdict> VisionJudge::judge(
      std::string const & goal,
      std::string const & userRequest,
      std::vector<std::string> const & requirements,
      std::vector<std::string> const & visualRubric,
      std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
      std::vector<std::pair<std::string, nlohmann::json>> const & viewFraming,
      std::vector<VisionReferenceImage> const & referenceImages,
      PrivacySettings const & privacy)
    {
        VisionVerdict verdict;
        if (views.empty())
        {
            verdict.error = "No rendered views to judge";
            co_return verdict;
        }

        std::vector<VisionReferenceImage const *> usableRefs;
        usableRefs.reserve(referenceImages.size());
        if (privacy.allowReferenceImages)
        {
            for (auto const & ref : referenceImages)
            {
                if (!ref.bytes.empty())
                {
                    usableRefs.push_back(&ref);
                }
            }
        }

        std::vector<std::size_t> usableViews;
        if (privacy.allowViewportImages)
        {
            for (std::size_t i = 0; i < views.size(); ++i)
            {
                if (!views[i].second.empty())
                {
                    usableViews.push_back(i);
                }
            }
        }
        if (usableViews.empty())
        {
            verdict.error = views.empty() ? "No rendered views to judge"
                                          : "No rendered views allowed by privacy settings";
            co_return verdict;
        }

        // This prefix is structural instruction text, not conversation data. It remains useful
        // when the user's wording and all generated requirements are withheld.
        std::string prompt =
          "Judge only the supplied images; reference images describe the requested morphology.\n";
        if (privacy.allowConversationText)
        {
            if (!userRequest.empty())
            {
                prompt += "The user asked, in their own words:\n" + userRequest + "\n";
            }
            prompt += "Design goal: " + (goal.empty() ? "(unspecified)" : goal) + "\n";
            if (!requirements.empty())
            {
                prompt += "\nRequirements:\n";
                for (auto const & req : requirements)
                {
                    prompt += "- " + req + "\n";
                }
            }
            if (!visualRubric.empty())
            {
                prompt += "\nVisual acceptance criteria:\n";
                for (auto const & item : visualRubric)
                {
                    prompt += "- " + item + "\n";
                }
            }
        }

        if (!usableRefs.empty())
        {
            prompt += "\nThe first " + std::to_string(usableRefs.size())
                      + " image(s) are user/concept reference images";
            if (privacy.allowConversationText)
            {
                bool hasCaption = false;
                for (auto const * ref : usableRefs)
                {
                    if (!ref->caption.empty())
                    {
                        prompt += hasCaption ? ", " : " (";
                        prompt += ref->caption;
                        hasCaption = true;
                    }
                }
                if (hasCaption)
                {
                    prompt += ")";
                }
            }
            prompt += ".\n";
        }

        prompt += "\nThe following " + std::to_string(usableViews.size())
                  + " image(s) are rendered views of the produced model (in order: ";
        for (std::size_t i = 0; i < usableViews.size(); ++i)
        {
            if (i > 0)
            {
                prompt += ", ";
            }
            std::string const & viewName = views[usableViews[i]].first;
            prompt += privacy.allowModelMetadata && !viewName.empty()
                        ? viewName
                        : "view " + std::to_string(i + 1);
        }
        prompt += ").";

        // Framing values are deterministic validation data. Names are model metadata; use generic
        // labels when names are restricted and let the payload filter remove any mixed fields.
        if (privacy.allowValidationResults && !viewFraming.empty())
        {
            prompt +=
              "\nFraming values are provided for rendered views. Orthographic mmPerPixel values "
              "can be used to compare physical scale; a bounds fallback warning means the scale "
              "is approximate.\n";
            for (std::size_t i = 0; i < usableViews.size(); ++i)
            {
                std::string const & viewName = views[usableViews[i]].first;
                auto const framingIt = std::find_if(
                  viewFraming.begin(), viewFraming.end(), [&viewName](auto const & item)
                  { return item.first == viewName; });
                if (framingIt == viewFraming.end() || !framingIt->second.is_object())
                {
                    continue;
                }
                prompt += privacy.allowModelMetadata && !viewName.empty()
                            ? "- " + viewName + ": "
                            : "- view " + std::to_string(i + 1) + ": ";
                prompt += redactToolPayload(framingIt->second, privacy, "get_bounding_box").dump()
                        + "\n";
            }
        }

        std::vector<Content> parts;
        parts.emplace_back(TextContent{std::move(prompt)});
        for (auto const * ref : usableRefs)
        {
            parts.emplace_back(ImageContent{ref->bytes,
                                            ref->mimeType.empty() ? "image/png" : ref->mimeType,
                                            ImageContentKind::Reference});
        }
        for (auto const index : usableViews)
        {
            parts.emplace_back(
              ImageContent{views[index].second, "image/png", ImageContentKind::Viewport});
        }
        // The prompt above is already assembled category by category. Running the whole text part
        // through generic conversation filtering would erase these safe structural instructions
        // when conversation text is disabled; image selection above already enforces provenance.
        Message const message{MessageRole::User, std::move(parts)};

        CompletionRequest request;
        request.systemPrompt = kVisionJudgeSystemPrompt;
        request.messages.push_back(message);

        std::int64_t const callStart = m_trace != nullptr ? m_trace->mark() : 0;
        CompletionResponse response =
          co_await m_provider.complete(request, nullptr, io::CancellationToken{});
        if (m_trace != nullptr)
        {
            nlohmann::json fields = {{"caller", "vision_judge"},
                                      {"durationMs", m_trace->mark() - callStart},
                                      {"tokenCost", trace::tokenCostToJson(response.usage)}};
            if (m_trace->promptDumpEnabled())
            {
                fields["request"] = trace::requestToTraceJson(request);
                fields["response"] = trace::responseToTraceJson(response);
            }
            m_trace->recordNote("llm_call", std::move(fields));
        }
        verdict.usage = response.usage;

        if (!response.success)
        {
            verdict.error = response.error.empty() ? "Vision judge call failed" : response.error;
            co_return verdict;
        }

        auto const parsed = extractJson(response.text);
        if (!parsed.is_object() || !parsed.contains("passes"))
        {
            verdict.error = "Vision judge answer had no usable verdict JSON";
            verdict.observed = response.text;
            co_return verdict;
        }

        verdict.available = true;
        verdict.passes =
          parsed["passes"].is_boolean() ? parsed["passes"].get<bool>() : parsed["passes"] != 0;
        verdict.confidence = readConfidence(parsed);
        verdict.observed = parsed.value("observed", std::string{});
        if (parsed.contains("issues") && parsed["issues"].is_array())
        {
            for (auto const & issue : parsed["issues"])
            {
                verdict.issues.push_back(issue.is_string() ? issue.get<std::string>() : issue.dump());
            }
        }
        co_return verdict;
    }
} // namespace gladius::agent
