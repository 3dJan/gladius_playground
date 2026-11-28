#include "VisionJudge.h"

#include "Conversation.h"
#include "../io/CancellationToken.h"

#include <coro/sync_wait.hpp>
#include <exception>
#include <string>
#include <utility>

namespace gladius::agent
{
    namespace
    {
        constexpr char const * const kVisionJudgeSystemPrompt =
          "You are a strict, independent QA judge for 3D CAD models produced by a design agent.\n"
          "You are shown rendered views of the produced model together with the design goal, "
          "requirements, and visual inspection criteria. Judge only what is visible in the images.\n"
          "Faces that point away from the scene light are rendered dark; a dark area is not by "
          "itself evidence of a missing feature.\n"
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

    VisionVerdict VisionJudge::judge(
      std::string const & goal,
      std::vector<std::string> const & requirements,
      std::vector<std::string> const & visualRubric,
      std::vector<std::pair<std::string, std::vector<std::byte>>> const & views)
    {
        VisionVerdict verdict;
        if (views.empty())
        {
            verdict.error = "No rendered views to judge";
            return verdict;
        }

        std::string prompt = "Design goal: " + (goal.empty() ? "(unspecified)" : goal) + "\n";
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
        prompt += "\nThe following images are rendered views of the produced model (in order: ";
        for (std::size_t i = 0; i < views.size(); ++i)
        {
            if (i > 0)
            {
                prompt += ", ";
            }
            prompt += views[i].first;
        }
        prompt += ").";

        Conversation conversation;
        std::vector<Content> parts;
        parts.emplace_back(TextContent{std::move(prompt)});
        for (auto const & [viewName, png] : views)
        {
            (void) viewName;
            parts.emplace_back(ImageContent{png, "image/png"});
        }
        conversation.append(Message{MessageRole::User, std::move(parts)});

        CompletionRequest request;
        request.systemPrompt = kVisionJudgeSystemPrompt;
        request.messages = conversation.messages();

        CompletionResponse const response =
          coro::sync_wait(m_provider.complete(request, nullptr, io::CancellationToken{}));
        verdict.usage = response.usage;

        if (!response.success)
        {
            verdict.error = response.error.empty() ? "Vision judge call failed" : response.error;
            return verdict;
        }

        auto const parsed = extractJson(response.text);
        if (!parsed.is_object() || !parsed.contains("passes"))
        {
            verdict.error = "Vision judge answer had no usable verdict JSON";
            verdict.observed = response.text;
            return verdict;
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
        return verdict;
    }
} // namespace gladius::agent
