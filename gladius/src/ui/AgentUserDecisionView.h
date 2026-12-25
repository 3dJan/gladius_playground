#pragma once

#include "../agent/UserDecision.h"

#include <optional>
#include <string>

namespace gladius::ui
{
    /**
     * @brief Presents one pending agent question without owning agent or design state.
     * @details The view keeps only per-question draft state. Answers are handed back through
     *          `UserDecisionHandoff`, which remains the single transport to the agent.
     */
    class AgentUserDecisionView
    {
      public:
        /// @brief Drops the draft when no question is pending or a new question replaces it
        void reset() noexcept;

        /// @brief Measures the complete card at the supplied outer width
        [[nodiscard]] float measure(agent::UserQuestion const & question, float width) const;

        /// @brief Draws the card and resolves the handoff when the user submits an answer
        void render(agent::UserQuestion const & question, agent::UserDecisionHandoff & handoff);

      private:
        struct Draft
        {
            std::string questionId;
            agent::UserQuestionInput input = agent::UserQuestionInput::Buttons;
            std::string text;
            int choice = -1;
            bool checked = false;
            bool choiceMade = false;
        };

        void syncDraft(agent::UserQuestion const & question);
        [[nodiscard]] std::optional<agent::UserAnswer>
        renderStructuredAnswer(agent::UserQuestion const & question);
        [[nodiscard]] std::optional<agent::UserAnswer>
        renderFreeTextAnswer(agent::UserQuestion const & question);
        [[nodiscard]] std::optional<agent::UserAnswer>
        renderAssumedAnswer(agent::UserQuestion const & question);

        Draft m_draft;
    };
} // namespace gladius::ui
