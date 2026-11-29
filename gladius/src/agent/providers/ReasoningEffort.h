#pragma once

#include <array>
#include <string>

namespace gladius::agent
{
    /// @brief Provider-neutral reasoning effort, mirroring the `reasoning_effort` vocabulary used by
    ///        OpenAI-compatible gateways (Ollama, llama.cpp, LM Studio, OpenRouter, …).
    enum class ReasoningEffort
    {
        Auto = 0,   ///< Leave the model/provider default untouched (nothing is sent).
        None,       ///< Explicitly disable extended thinking.
        Low,
        Medium,
        High,
        Max         ///< Provider-specific maximum; sent as `"max"`.
    };

    /// @brief Wire value for an effort (`""` for ::Auto, which is never sent).
    [[nodiscard]] inline char const * toString(ReasoningEffort effort) noexcept
    {
        switch (effort)
        {
        case ReasoningEffort::None:
            return "none";
        case ReasoningEffort::Low:
            return "low";
        case ReasoningEffort::Medium:
            return "medium";
        case ReasoningEffort::High:
            return "high";
        case ReasoningEffort::Max:
            return "max";
        case ReasoningEffort::Auto:
            break;
        }
        return "";
    }

    /// @brief Parses a wire value; unknown values (including `xhigh`) map to ::Auto.
    [[nodiscard]] inline ReasoningEffort reasoningEffortFromString(std::string const & value) noexcept
    {
        if (value == "none")
        {
            return ReasoningEffort::None;
        }
        if (value == "low")
        {
            return ReasoningEffort::Low;
        }
        if (value == "medium")
        {
            return ReasoningEffort::Medium;
        }
        if (value == "high")
        {
            return ReasoningEffort::High;
        }
        if (value == "max" || value == "xhigh")
        {
            return ReasoningEffort::Max;
        }
        return ReasoningEffort::Auto;
    }

    /// @brief Every selectable effort, in UI order (::Auto first).
    inline constexpr std::array<ReasoningEffort, 6> kReasoningEfforts{
      ReasoningEffort::Auto, ReasoningEffort::None, ReasoningEffort::Low, ReasoningEffort::Medium, ReasoningEffort::High, ReasoningEffort::Max};

    /// @brief Human-readable label for UI combos.
    [[nodiscard]] inline char const * toDisplayString(ReasoningEffort effort) noexcept
    {
        switch (effort)
        {
        case ReasoningEffort::Auto:
            return "Auto (model default)";
        case ReasoningEffort::None:
            return "Off";
        case ReasoningEffort::Low:
            return "Low";
        case ReasoningEffort::Medium:
            return "Medium";
        case ReasoningEffort::High:
            return "High";
        case ReasoningEffort::Max:
            return "Max";
        }
        return "Auto (model default)";
    }
}
