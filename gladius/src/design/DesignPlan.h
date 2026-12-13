#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace gladius::design
{
    /// @brief Progress state of one plan milestone
    enum class MilestoneStatus
    {
        Pending,
        Active,
        Done,
        Blocked
    };

    [[nodiscard]] inline char const * toString(MilestoneStatus status) noexcept
    {
        switch (status)
        {
        case MilestoneStatus::Pending:
            return "pending";
        case MilestoneStatus::Active:
            return "active";
        case MilestoneStatus::Done:
            return "done";
        case MilestoneStatus::Blocked:
            return "blocked";
        }
        return "pending";
    }

    [[nodiscard]] inline MilestoneStatus milestoneStatusFromString(std::string const & str) noexcept
    {
        if (str == "active")
            return MilestoneStatus::Active;
        if (str == "done")
            return MilestoneStatus::Done;
        if (str == "blocked")
            return MilestoneStatus::Blocked;
        return MilestoneStatus::Pending;
    }

    /// @brief One ordered step of the design plan with an observable completion criterion
    struct PlanMilestone
    {
        std::string id;
        std::string title;
        /// @brief Observable statement that proves the milestone is done ("z span 8-12 mm")
        std::string doneWhen;
        MilestoneStatus status = MilestoneStatus::Pending;
        /// @brief Measurement or observation recorded when the milestone completed
        std::string evidence;
        /// @brief Reason a blocked milestone is blocked
        std::string notes;
        /// @brief Requirement ids this milestone addresses
        std::vector<std::string> addressesRequirements;
        /// @brief Checklist labels or deterministic tool names that can verify it
        std::vector<std::string> verification;
        /// @brief True once the independent vision judge reviewed the model at this milestone
        bool visualChecked = false;
        /// @brief The judge's verdict at this milestone, meaningful only when visualChecked
        bool visualPasses = false;
        /// @brief Issues the judge observed when it reviewed this milestone
        std::vector<std::string> visualIssues;
    };

    /// @brief An approach that was tried and must not be retried unchanged
    struct RejectedApproach
    {
        std::string approach;
        std::string reason;
    };

    /// @brief Append-only record of a plan amendment
    struct PlanRevision
    {
        std::string reason;
        std::string summary;
    };

    /**
     * @brief Small structured concept plan that the harness re-surfaces to the agent
     * @details The plan is not a free-form note: milestones carry an observable done-when, and
     *          every amendment is logged with a reason so the model cannot silently rewrite the
     *          plan to match whatever it just did. It is owned by the DesignGraph and rendered
     *          into the per-turn live context instead of the system prompt, so the provider
     *          prompt cache stays valid.
     */
    class DesignPlan
    {
      public:
        /// @brief Hard cap of milestones; a longer plan stops fitting in a per-turn card
        static constexpr std::size_t MAX_MILESTONES = 6;

        [[nodiscard]] bool empty() const noexcept
        {
            return m_milestones.empty();
        }

        [[nodiscard]] std::string const & intent() const noexcept
        {
            return m_intent;
        }

        [[nodiscard]] std::vector<std::string> const & invariants() const noexcept
        {
            return m_invariants;
        }

        [[nodiscard]] std::vector<std::string> const & architectureNotes() const noexcept
        {
            return m_architectureNotes;
        }

        [[nodiscard]] std::vector<PlanMilestone> const & milestones() const noexcept
        {
            return m_milestones;
        }

        [[nodiscard]] std::vector<RejectedApproach> const & rejectedApproaches() const noexcept
        {
            return m_rejectedApproaches;
        }

        [[nodiscard]] std::vector<std::string> const & openQuestions() const noexcept
        {
            return m_openQuestions;
        }

        [[nodiscard]] std::vector<PlanRevision> const & revisionLog() const noexcept
        {
            return m_revisionLog;
        }

        /// @brief True when the harness derived the plan because the concept loop failed
        [[nodiscard]] bool derivedByHarness() const noexcept
        {
            return m_derivedByHarness;
        }

        [[nodiscard]] PlanMilestone const * findMilestone(std::string const & id) const;

        /// @brief The single active milestone, nullptr when none is active
        [[nodiscard]] PlanMilestone const * activeMilestone() const;

        /// @brief 1-based position of the active milestone, 0 when none is active
        [[nodiscard]] std::size_t activeIndex() const;

        [[nodiscard]] std::size_t doneCount() const;

        /// @brief Structural validation of the artifact; empty when the plan is usable
        [[nodiscard]] std::string validate() const;

        /**
         * @brief Replaces the plan with a new one after validating it
         * @details Refuses while a plan already exists: growth is an amendment, not a rewrite.
         *          Milestone ids are assigned in order (m1..mN).
         */
        bool create(std::string intent,
                    std::vector<std::string> invariants,
                    std::vector<std::string> architectureNotes,
                    std::vector<PlanMilestone> milestones,
                    std::vector<RejectedApproach> rejectedApproaches,
                    std::vector<std::string> openQuestions,
                    std::string * reason = nullptr);

        /// @brief Makes one milestone active; any previously active one returns to pending
        bool activateMilestone(std::string const & id, std::string * reason = nullptr);

        /// @brief Marks an active milestone done; evidence is mandatory
        bool completeMilestone(std::string const & id,
                               std::string evidence,
                               std::string * reason = nullptr);

        /// @brief Marks a milestone blocked with a reason
        bool blockMilestone(std::string const & id,
                            std::string reason,
                            std::string * errorOut = nullptr);

        /// @brief Records an approach that must not be retried unchanged
        bool addRejectedApproach(std::string approach,
                                 std::string reason,
                                 std::string * errorOut = nullptr);

        bool addInvariant(std::string invariant, std::string * errorOut = nullptr);

        /**
         * @brief Records the independent vision judge's verdict on a milestone.
         * @details Lets the next review name the issues that did not change, which is what stops
         *          the agent from repeating an edit that already failed.
         */
        bool recordVisualVerdict(std::string const & id,
                                 bool passes,
                                 std::vector<std::string> issues,
                                 std::string * errorOut = nullptr);

        /// @brief Logs an amendment with its reason; the plan itself is changed by the actions
        bool revise(std::string reason, std::string summary, std::string * errorOut = nullptr);

        void markDerivedByHarness() noexcept
        {
            m_derivedByHarness = true;
        }

        /// @brief Compact per-turn recall card, capped at `maxChars`
        [[nodiscard]] std::string summarizeCard(std::size_t maxChars = 1200) const;

        /// @brief Stall re-anchor text: active milestone, done-when, rejected approaches
        [[nodiscard]] std::string summarizeReanchor(std::size_t maxChars = 600) const;

        [[nodiscard]] nlohmann::json toJson() const;
        bool fromJson(nlohmann::json const & json);
        void clear();

      private:
        std::string m_intent;
        std::vector<std::string> m_invariants;
        std::vector<std::string> m_architectureNotes;
        std::vector<PlanMilestone> m_milestones;
        std::vector<RejectedApproach> m_rejectedApproaches;
        std::vector<std::string> m_openQuestions;
        std::vector<PlanRevision> m_revisionLog;
        bool m_derivedByHarness = false;
    };
} // namespace gladius::design
