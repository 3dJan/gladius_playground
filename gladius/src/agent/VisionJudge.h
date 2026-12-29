#pragma once

#include "PermissionPolicy.h"
#include "providers/IAiProvider.h"

#include <coro/coro.hpp>

#include <cstddef>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent
{
    namespace trace
    {
        class AgentTraceRecorder;
    }

    /// @brief Rubric-based vision-judge verdict for a rendered 3D model
    struct VisionVerdict
    {
        bool available = false;
        bool passes = false;
        double confidence = 0.0;
        std::string observed;
        std::vector<std::string> issues;
        std::string error;
        TokenUsage usage;

        [[nodiscard]] nlohmann::json toJson() const;
    };

    /// @brief Reference image passed to VisionJudge alongside rendered model views
    struct VisionReferenceImage
    {
        std::string caption;
        std::vector<std::byte> bytes;
        std::string mimeType = "image/png";
    };

    /// @brief Evaluates rendered viewport images in a fresh toolless conversation against a rubric
    class VisionJudge
    {
      public:
        explicit VisionJudge(IAiProvider & provider)
            : m_provider(provider)
        {
        }

        /// @brief Optional trace sink; records the judge exchange as an `llm_call` note
        void setTraceRecorder(trace::AgentTraceRecorder * recorder) noexcept
        {
            m_trace = recorder;
        }

        [[nodiscard]] coro::task<VisionVerdict> judge(
          std::string const & goal,
          std::string const & userRequest,
          std::vector<std::string> const & requirements,
          std::vector<std::string> const & visualRubric,
          std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
          std::vector<std::pair<std::string, nlohmann::json>> const & viewFraming,
          std::vector<VisionReferenceImage> const & referenceImages = {},
          PrivacySettings const & privacy = {});

        /// @brief Extracts the first JSON object from a model answer; null json when absent
        [[nodiscard]] static nlohmann::json extractJson(std::string const & text);

      private:
        IAiProvider & m_provider;
        trace::AgentTraceRecorder * m_trace = nullptr;
    };
} // namespace gladius::agent
