#pragma once

#include <string>

namespace gladius::ui
{
    /// @brief Text formatting shared by the Design Agent panel sections
    namespace agentText
    {
        /**
         * @brief Turns a snake_case tool id into something that reads like an operation.
         * @details "set_requirements" becomes "Set Requirements"; the transcript and the running
         *          status line both show tool names to the user, so neither should show an identifier.
         */
        [[nodiscard]] std::string humaniseName(std::string const & toolName);

        /**
         * @brief Single-line, length-capped label for a prompt history entry.
         * @details Whitespace runs (including newlines) collapse to one space, the ends are
         *          trimmed, and the text is cut on a UTF-8 code point boundary with "..." when it
         *          exceeds maxChars.
         */
        [[nodiscard]] std::string historyLabel(std::string const & prompt, std::size_t maxChars);
    } // namespace agentText
} // namespace gladius::ui
