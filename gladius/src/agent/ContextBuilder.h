#pragma once

#include "Conversation.h"
#include "PermissionPolicy.h"
#include "SkillLoader.h"
#include "providers/IAiProvider.h"
#include "../tools/ToolRegistry.h"

#include <string>
#include <vector>

namespace gladius::agent
{
    /// @brief Structured engineering context injected into each model turn
    struct DesignContextSnapshot
    {
        AutonomyLevel autonomy = defaultAutonomyLevel;
        bool isIncremental = false;
        bool isFollowUpRequest = false;
        std::string designPhase = "ClarifyRequirements";
        /// @brief One line on whether the document actually renders, empty when it does
        std::string renderabilitySummary;
        /// @brief One line on bounds that are not authoritative, empty when the extent is trusted
        std::string renderWarningSummary;
        /// @brief Warning when a configured execution budget is nearly exhausted; empty when unlimited or plenty remains
        std::string budgetWarningSummary;
        /// @brief Independent visual reviews spent so far and what one more costs; empty when vision is off
        std::string visualReviewSummary;
        std::string requirementsSummary;
        /// @brief Active milestone, done-when, invariants and rejected approaches; empty without a plan
        std::string designPlanSummary;
        std::string requirementChangesSummary;
        std::string existingModelSummary;
        std::string designGraphSummary;
        std::string activeConfigurationSummary;
        std::string manufacturingConstraints;
        std::string relevantCatalogueSummary;
        std::string validationSummary;
        std::string todoSummary;
        /// @brief Checklist entries owned by the scoped node only (acceptance criteria for it)
        std::string assignedChecklistSummary;
        /// @brief Design-graph node this run is scoped to; empty for whole-design runs.
        /// When set, orchestrator-level state (graph summary, todos, skills, knowledge) is
        /// withheld so a component agent only ever sees its own contract.
        std::string scopeNodeId;
        /// @brief Required function-name prefix for scoped component runs (e.g. "outer_block")
        std::string namespacePrefix;
        /// @brief Only the scoped node and its descendants; never the whole graph
        std::string subtreeSummary;
        /// @brief The user's original request, kept live so generated constraints cannot replace it
        std::string goalSummary;
        /// @brief Requirements the scoped node must satisfy, with provenance markers
        std::string componentRequirementsSummary;
        /// @brief Compact id/name/signature inventory of the functions already in the document
        std::string functionInventorySummary;
        /// @brief Pre-formatted interface contract the scoped node must obey
        std::string inheritedContract;
        /// @brief Active variant of the scoped node, so the designer models one thing only
        std::string assignedVariantSummary;
        /// @brief Library entries that may already implement the scoped node
        std::string libraryCandidatesSummary;
        /// @brief False when the active model cannot see images, so prompts must not ask it to
        /// @details In no-vision mode viewport captures are previews for the user, never evidence
        ///          for the model, and acceptance criteria must be measurable without images.
        bool supportsVision = true;
    };

    /// @brief Roles of the hierarchical (divide-and-conquer) agent topology
    enum class AgentRole
    {
        Default,       ///< Monolithic design agent: owns the whole loop
        Requirements,  ///< Requirement engineer: requirements and acceptance checklist
        Decomposition, ///< Decomposer: design tree, leaf split, interface contracts
        Component,     ///< Component designer: solves one scoped node in isolation
        Review,        ///< Orchestrator review gate: evaluates one component against its contract
        ProductOwner,  ///< Scrum owner: reviews an iteration and decides what happens next
        Librarian,     ///< Library scout: selects and imports reusable items before components run
        Integrator,    ///< Integration agent: wires frozen component functions into the root main
        Concept,       ///< Concept planner: grounds the request and writes the design plan
    };

    /// @brief Stable lowercase name of an agent role (trace/event field)
    [[nodiscard]] char const * agentRoleName(AgentRole role) noexcept;

    /// @brief Static system-prompt descriptor. Kept byte-constant per role/surface pair so the
    /// provider prompt cache survives every turn of a run.
    struct RolePrompt
    {
        AgentRole role = AgentRole::Default;
        /// @brief True when only the geometry tool surface is registered and the visual-review +
        /// finish-design ceremony is therefore part of the prompt
        bool geometryToolSurface = false;

        bool operator==(RolePrompt const & other) const noexcept
        {
            return role == other.role && geometryToolSurface == other.geometryToolSurface;
        }
    };

    /// @brief How much conversation history is worth resending to the model
    /// @details History is append-only: a message that has been sent once is sent again unchanged.
    ///          Sliding-window retention (keep the newest N images, compact everything older) rewrites
    ///          the oldest messages on every turn, which breaks the endpoint's prompt cache right after
    ///          the tool block and makes it re-prefill the whole conversation. Old content is dropped
    ///          in whole messages instead, in chunks, so the sent prefix stays byte-identical between
    ///          prunes and the cache only breaks at a chunk boundary.
    struct ContextPolicy
    {
        /// @brief Conversation messages sent before the oldest part starts being dropped; 0 is unlimited
        std::size_t maxHistoryMessages = 96;
        /// @brief Messages dropped at once once the budget is exceeded
        std::size_t pruneChunkMessages = 32;
        /// @brief Estimated history token cap derived from the active model's contextLength; 0 is unlimited
        std::size_t maxContextTokens = 0;
        /// @brief Images kept in the sent window before whole messages are dropped; 0 is unlimited
        std::size_t maxImagesInHistory = 0;
        /// @brief When true, strips ImageContent from history messages (used on overflow recovery)
        bool dropHistoryImages = false;
        /// @brief Images dropped at once once the image budget is exceeded
        std::size_t imagePruneChunk = 2;
        /**
         * @brief Most bytes the whole request may carry, images included; 0 is unlimited.
         * @details The token estimate cannot see this: an endpoint refuses a request that is too large
         *          for its request-body limit long before the token count matters, and a handful of
         *          full-size pictures is what gets there. Pruning on measured bytes catches that, and
         *          it is the only budget that can shrink the opening message, which is where a
         *          user's attachments live and which no token budget ever reaches.
         */
        std::size_t maxPayloadBytes = 0;
        /// @brief False to keep dropping pruned messages silently as before
        bool llmCompaction = true;
        /// @brief Target character cap one rolling summary should stay under; 0 falls back to 8000
        std::size_t summaryMaxChars = 8000;
        /**
         * @brief Newly dropped messages that trigger one re-summarization; 0 falls back to pruneChunkMessages
         * @details Summarizing costs a model call per event, so a whole prune chunk of silent drops
         *          has to accumulate first. The failure backoff is the same: a failed summary is
         *          retried once the next batch of that size piles up.
         */
        std::size_t summarizeChunkMessages = 32;
    };

    /// @brief What a build() kept or dropped, so the caller can put it in the trace
    struct ContextBuildStats
    {
        std::size_t imagesKept = 0;
        /// @brief Images omitted by history pruning, privacy filtering, or overflow recovery
        std::size_t imagesDropped = 0;
        /// @brief Conversation messages actually sent
        std::size_t messagesSent = 0;
        /// @brief Oldest messages dropped because the history budget was exceeded
        std::size_t messagesPruned = 0;
        /**
         * @brief Index in the sent conversation where the kept suffix starts (0 keeps everything)
         * @details Lets the caller tell exactly which leading window was pruned and fold it into a
         *          rolling summary, without recomputing the boundary rules.
         */
        std::size_t firstSent = 0;
        /// @brief Bytes of image payload actually sent
        std::size_t imageBytesSent = 0;
        /// @brief Total bytes of the request as measured: system prompt, tool schemas and history
        std::size_t payloadBytes = 0;
        /// @brief Estimated tokens of the fixed part: system prompt, tool schemas and live context
        std::size_t fixedTokens = 0;
        /// @brief Measured bytes of the fixed part: system prompt, tool schemas, live context and
        ///        the rolling summary when one is injected
        std::size_t fixedPayloadBytes = 0;
        /// @brief Oversized tool results that were replaced by a preview to fit the token budget
        std::size_t toolResultsTruncated = 0;
    };

    /// @brief Builds provider-neutral CompletionRequests while respecting privacy settings
    class ContextBuilder
    {
      public:
        /**
         * @brief Assembles the next completion request.
         *
         * The system prompt is deliberately run-constant: anything that changes between turns goes
         * into a final "current state" user message instead, because a changed system block
         * invalidates the provider's prompt cache and forces a full re-prefill.
         */
        [[nodiscard]] CompletionRequest build(Conversation const & conversation,
                                              tools::ToolRegistry const & registry,
                                              PrivacySettings const & privacy,
                                              DesignContextSnapshot const & snapshot = {},
                                              ContextBuildStats * stats = nullptr,
                                              bool appendLiveContext = true) const;

        /// @brief Format the per-turn authoritative state snapshot
        [[nodiscard]] std::string buildLiveContext(DesignContextSnapshot const & snapshot,
                                                   PrivacySettings const & privacy) const;

        /**
         * @brief Renders the run-invariant part of a snapshot for one-time seeding into the
         *        conversation prefix
         * @details Uses the same privacy checks and section caps as `buildLiveContext`. Callers
         *          clear the rendered fields from their per-turn snapshot so the uncached
         *          CURRENT STATE tail only carries volatile state.
         */
        [[nodiscard]] std::string renderStaticRunContext(DesignContextSnapshot const & snapshot,
                                                          PrivacySettings const & privacy) const;

        /// @brief Engineering-design system instructions for a role
        /// @details The Default role yields the classic monolithic prompt. All prompts are
        ///          byte-constant per RolePrompt value so the provider prompt cache survives a run.
        [[nodiscard]] static std::string defaultSystemPrompt(RolePrompt const & prompt);

        /// @brief Legacy overload: Default role, optional geometry-only tool surface
        [[nodiscard]] static std::string defaultSystemPrompt(bool geometryToolSurface = false);

        /// @brief Completion instruction for the active role, shared by prompts and retry guidance
        [[nodiscard]] static std::string roleCompletionGuidance(AgentRole role);

        /// @brief History budget used for image and tool-result retention
        void setContextPolicy(ContextPolicy policy) noexcept
        {
            m_policy = policy;
        }

        /// @brief Active history budget used for image and tool-result retention
        [[nodiscard]] ContextPolicy const & contextPolicy() const noexcept
        {
            return m_policy;
        }

        /**
         * @brief Sets the rolling summary of pruned history, injected after the opening request
         * @details The window [system, opening, summary, kept tail] is byte-stable between
         *          compaction events: the summary only changes when a new prune chunk is folded into
         *          it, which is the same cadence at which chunk pruning already breaks the prompt
         * cache. An empty summary restores today's drop-only behaviour. The one-argument form
         * represents legacy unknown provenance and is therefore withheld unless every privacy
         * category is allowed; pass the settings used to produce a filtered summary explicitly.
         */
        void setSummary(std::string summary) noexcept
        {
            setSummary(std::move(summary), allPrivacyAllowed());
        }

        /// @brief Sets a rolling summary together with the privacy settings used to produce it
        void setSummary(std::string summary, PrivacySettings producedWith) noexcept
        {
            m_summary = std::move(summary);
            m_summaryProducedWith = producedWith;
        }

        /**
         * @brief Tell the builder that only the geometry tool surface is registered.
         * @details Prompt text that describes unregistered tools is pure cost: it is re-prefilled on
         *          every turn and invites the model to plan steps it cannot perform.
         */
        void setGeometryToolSurface(bool geometryOnly) noexcept
        {
            m_geometryToolSurface = geometryOnly;
        }

        /// @brief True while only the geometry tool surface is registered
        [[nodiscard]] bool geometryToolSurface() const noexcept
        {
            return m_geometryToolSurface;
        }

        /**
         * @brief Tell the builder which role of the hierarchical topology this run plays.
         * @details The role only changes the static prompt, never the live context cadence, so the
         *          prompt cache stays valid for the whole run.
         */
        void setRole(AgentRole role) noexcept
        {
            m_role = role;
        }

        /// @brief Role of this run (Default for the monolithic agent)
        [[nodiscard]] AgentRole role() const noexcept
        {
            return m_role;
        }

        /// @brief Fix the skills advertised for this run from its final tool registry
        void setAvailableSkills(tools::ToolRegistry const & registry,
                                SkillLoader const & skills);

      private:
        [[nodiscard]] std::string buildStaticSystemPrompt(DesignContextSnapshot const & snapshot,
                                                          PrivacySettings const & privacy) const;

        /**
         * @brief Selects the messages worth sending, within the history budgets
         * @param fixedBytes Bytes the system prompt and the tool schemas already occupy
         * @details The payload budget is a property of the whole request, so the caller hands over the
         *          part pruning can never reclaim and the history is measured against what is left.
         */
        [[nodiscard]] std::vector<Message> filterHistory(Conversation const & conversation,
                                                         PrivacySettings const & privacy,
                                                         ContextBuildStats * stats,
                                                         std::size_t fixedBytes = 0) const;

        ContextPolicy m_policy;
        bool m_geometryToolSurface = false;
        AgentRole m_role = AgentRole::Default;
        std::string m_summary;
        PrivacySettings m_summaryProducedWith = allPrivacyAllowed();
        std::string m_availableSkillsSummary;
        bool m_skillLoadingAvailable = false;
    };
} // namespace gladius::agent
