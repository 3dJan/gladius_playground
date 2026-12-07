#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <map>
#include <string>

namespace gladius::agent
{
    /**
     * @brief Detects runs that repeat the same observation without making progress
     * @details A small model that cannot reconcile contradictory tool output can loop forever:
     *          re-issuing the same inspection call, or re-deriving the same reasoning text, while
     *          the document stays unchanged. This detector hashes each observed tool call and each
     *          assistant text block, counts repeats between document mutations, and reports when
     *          a repetition streak exceeds the configured threshold. The first trigger escalates
     *          (stronger model); a trigger that survives escalation blocks the current todo.
     */
    class ObservationStallDetector
    {
      public:
        /// @brief What the loop should do about a detected repetition streak
        enum class Verdict
        {
            None,    ///< No stall
            Escalate ///< Repeat the same observation; escalate and nudge
        };

        /**
         * @param repeatThreshold Identical observations allowed before a stall is reported;
         *                        0 disables stall detection entirely
         */
        explicit ObservationStallDetector(std::size_t repeatThreshold) noexcept
          : m_repeatThreshold(repeatThreshold)
        {
        }

        /// @brief Records one tool call of the latest assistant turn
        void observeToolCall(std::string const & toolName, nlohmann::json const & arguments);

        /// @brief Records the assistant text (or reasoning) of the latest assistant turn
        void observeText(std::string const & text);

        /**
         * @brief Records that the document changed, resetting all repetition counters
         * @details Mutating tools and todo-status updates both prove the agent acted on what it
         *          observed, so neither streak may survive them.
         */
        void noteMutation();

        /// @brief Current verdict; the loop consumes it after each assistant turn
        [[nodiscard]] Verdict check() const noexcept;

        /// @brief True once a stall was escalated at least once
        [[nodiscard]] bool hasEscalated() const noexcept
        {
            return m_everEscalated;
        }

        /// @brief Repeats of the most repeated observation, for trace and event reporting
        [[nodiscard]] std::size_t worstRepeatCount() const noexcept;

        /**
         * @brief Records that a stall was escalated, then clears the streaks
         * @details The escalation memory survives, so a streak that forms after an escalation is
         *          a repeat the model could not fix; the cleared streaks give the escalated model
         *          a fresh count before the loop blocks the todo.
         */
        void noteEscalation() noexcept;

      private:
        /// @brief Normalizes whitespace/case and hashes the first bytes of one observation
        [[nodiscard]] static std::size_t hashObservation(std::string const & text) noexcept;

        std::size_t const m_repeatThreshold;
        std::map<std::size_t, std::size_t> m_toolRepeatCounts;
        std::map<std::size_t, std::size_t> m_textRepeatCounts;
        /// @brief Most repeated identical long line inside one text block
        std::size_t m_worstIntraTextRepeat = 0;
        bool m_everEscalated = false;
    };
} // namespace gladius::agent