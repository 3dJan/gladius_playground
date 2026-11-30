#pragma once

#include "providers/IAiProvider.h"

#include <coro/coro.hpp>

#include <cstddef>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

namespace gladius::agent
{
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

        [[nodiscard]] coro::task<VisionVerdict> judge(
          std::string const & goal,
          std::vector<std::string> const & requirements,
          std::vector<std::string> const & visualRubric,
          std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
          std::vector<std::pair<std::string, nlohmann::json>> const & viewFraming,
          std::vector<VisionReferenceImage> const & referenceImages = {});

        /// @brief Blocking convenience wrapper of `judge` for native hosts only
        /// @details Web builds must never block the browser thread: provider callbacks can only
        ///        fire during a JavaScript turn, so awaiting synchronously there deadlocks.
        [[nodiscard]] VisionVerdict judgeBlocking(
          std::string const & goal,
          std::vector<std::string> const & requirements,
          std::vector<std::string> const & visualRubric,
          std::vector<std::pair<std::string, std::vector<std::byte>>> const & views,
          std::vector<std::pair<std::string, nlohmann::json>> const & viewFraming,
          std::vector<VisionReferenceImage> const & referenceImages = {});

        /// @brief Extracts the first JSON object from a model answer; null json when absent
        [[nodiscard]] static nlohmann::json extractJson(std::string const & text);

      private:
        IAiProvider & m_provider;
    };
} // namespace gladius::agent
