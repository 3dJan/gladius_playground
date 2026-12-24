#pragma once

#include "../tools/ToolDefinition.h"
#include "../tools/ToolExecutor.h"

#include <nlohmann/json.hpp>

namespace gladius::agent
{
    /// @brief Controls how frequently the native agent asks the user for confirmation
    /// @details WorkAutonomously is the default: a run that waits on the panel parks forever when
    ///          nobody is watching, and the mode is one click away in the footer chip.
    enum class AutonomyLevel
    {
        AskFrequently,
        AskAtMajorDecisions,
        WorkAutonomously
    };

    /// @brief Autonomy used by a freshly constructed policy and by a fresh settings store
    constexpr AutonomyLevel defaultAutonomyLevel = AutonomyLevel::WorkAutonomously;

    /// @brief Explicit privacy gates controlling what local data may be sent to remote AI providers
    struct PrivacySettings
    {
        bool allowConversationText = true;
        bool allowModelMetadata = true;
        bool allowValidationResults = true;
        bool allowViewportImages = true;
        bool allowReferenceImages = true;
        bool allowRawGeometry = false;
    };

    /// @brief Privacy settings in which every category was permitted
    [[nodiscard]] inline PrivacySettings allPrivacyAllowed() noexcept
    {
        return PrivacySettings{.allowConversationText = true,
                               .allowModelMetadata = true,
                               .allowValidationResults = true,
                               .allowViewportImages = true,
                               .allowReferenceImages = true,
                               .allowRawGeometry = true};
    }

    /// @brief True when a summary produced with `producedWith` may be sent under `current`
    /// @details A summary has no reliable per-field provenance. If its source permitted a
    ///          category, the current request must permit that category too; categories that
    ///          were already withheld do not make the summary unsafe.
    [[nodiscard]] inline bool isSummaryAllowed(PrivacySettings const & producedWith,
                                               PrivacySettings const & current) noexcept
    {
        return (!producedWith.allowConversationText || current.allowConversationText)
               && (!producedWith.allowModelMetadata || current.allowModelMetadata)
               && (!producedWith.allowValidationResults || current.allowValidationResults)
               && (!producedWith.allowViewportImages || current.allowViewportImages)
               && (!producedWith.allowReferenceImages || current.allowReferenceImages)
               && (!producedWith.allowRawGeometry || current.allowRawGeometry);
    }

    /// @brief Enforces tool-execution authority and privacy boundaries
    class PermissionPolicy
    {
      public:
        PermissionPolicy() = default;
        PermissionPolicy(AutonomyLevel autonomy, PrivacySettings privacy)
            : m_autonomy(autonomy)
            , m_privacy(privacy)
        {
        }

        void setAutonomy(AutonomyLevel autonomy) noexcept
        {
            m_autonomy = autonomy;
        }

        [[nodiscard]] AutonomyLevel autonomy() const noexcept
        {
            return m_autonomy;
        }

        void setPrivacy(PrivacySettings privacy) noexcept
        {
            m_privacy = privacy;
        }

        [[nodiscard]] PrivacySettings const & privacy() const noexcept
        {
            return m_privacy;
        }

        /// @brief Check whether a tool call is permitted outright, requires confirmation, or is blocked
        [[nodiscard]] tools::PolicyDecision
        evaluateTool(tools::ToolDefinition const & def, nlohmann::json const & arguments) const;

        /// @brief Return true if user confirmation should be requested before running this tool
        [[nodiscard]] bool
        requiresConfirmation(tools::ToolDefinition const & def, nlohmann::json const & arguments) const;

      private:
        AutonomyLevel m_autonomy = defaultAutonomyLevel;
        PrivacySettings m_privacy;
    };
} // namespace gladius::agent
