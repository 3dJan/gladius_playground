#include "agent/PermissionPolicy.h"
#include "tools/ToolDefinition.h"

#include <gtest/gtest.h>

namespace agent::tests
{
    namespace
    {
        using gladius::agent::AutonomyLevel;
        using gladius::agent::PermissionPolicy;
        using gladius::agent::PrivacySettings;
        using gladius::tools::ToolDefinition;
        using gladius::tools::ToolPolicy;

        [[nodiscard]] ToolDefinition makeModelTool(std::string const & name)
        {
            return ToolDefinition{name, name, {{"type", "object"}}, ToolPolicy::ModelModification};
        }
    } // namespace

    TEST(PermissionPolicy, DefaultAutonomy_WorkAutonomously)
    {
        // Arrange / Act
        PermissionPolicy policy;

        // Assert: the agent runs unattended unless the user dials the mode down
        EXPECT_EQ(policy.autonomy(), AutonomyLevel::WorkAutonomously);
    }

    TEST(PermissionPolicy, DefaultAutonomy_SaveDocumentRunsWithoutConfirmation)
    {
        // Arrange
        PermissionPolicy policy;

        // Act
        bool const needsConfirmation
          = policy.requiresConfirmation(makeModelTool("save_document"), nlohmann::json{});

        // Assert
        EXPECT_FALSE(needsConfirmation);
    }

    TEST(PermissionPolicy, DefaultAutonomy_ExternalSideEffectRunsWithoutConfirmation)
    {
        // Arrange
        PermissionPolicy policy;
        ToolDefinition const external{
          "external_tool", "external_tool", {{"type", "object"}}, ToolPolicy::ExternalSideEffect};

        // Act
        bool const needsConfirmation = policy.requiresConfirmation(external, nlohmann::json{});

        // Assert
        EXPECT_FALSE(needsConfirmation);
    }

    TEST(PermissionPolicy, RequiresConfirmation_AskAtMajorDecisions_GatesOnlyPersistingTools)
    {
        // Arrange
        PermissionPolicy policy(AutonomyLevel::AskAtMajorDecisions, PrivacySettings{});

        // Act / Assert
        EXPECT_TRUE(policy.requiresConfirmation(makeModelTool("save_document"), nlohmann::json{}));
        EXPECT_TRUE(policy.requiresConfirmation(makeModelTool("commit_edit"), nlohmann::json{}));
        EXPECT_FALSE(policy.requiresConfirmation(makeModelTool("set_parameter"), nlohmann::json{}));
    }

    TEST(PermissionPolicy, EvaluateTool_PlaneInspectionCanKeepMetricsWithoutViewport)
    {
        PrivacySettings privacy;
        privacy.allowViewportImages = false;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, privacy);

        auto const capture = policy.evaluateTool(makeModelTool("capture_viewport"), nlohmann::json{});
        auto const inspect = policy.evaluateTool(makeModelTool("inspect_plane_intersection"), nlohmann::json{});

        EXPECT_FALSE(capture.allowed);
        EXPECT_TRUE(inspect.allowed);
    }

    TEST(PermissionPolicy, EvaluateTool_ReferenceImagePermissionDoesNotBlockPromptGeneration)
    {
        PrivacySettings privacy;
        privacy.allowReferenceImages = false;
        privacy.allowConversationText = true;
        PermissionPolicy policy(AutonomyLevel::WorkAutonomously, privacy);

        auto const generate = policy.evaluateTool(makeModelTool("generate_reference_image"), nlohmann::json{});
        EXPECT_TRUE(generate.allowed);

        privacy.allowConversationText = false;
        PermissionPolicy textRestricted(AutonomyLevel::WorkAutonomously, privacy);
        auto const blocked = textRestricted.evaluateTool(makeModelTool("generate_reference_image"), nlohmann::json{});
        EXPECT_FALSE(blocked.allowed);
    }

    TEST(PermissionPolicy, EvaluateTool_DefaultPrivacy_BlocksRawGeometry)
    {
        // Arrange
        PermissionPolicy policy;

        // Act
        auto const raw = policy.evaluateTool(makeModelTool("get_raw_mesh"), nlohmann::json{});
        auto const save = policy.evaluateTool(makeModelTool("save_document"), nlohmann::json{});

        // Assert: autonomy governs confirmations, privacy still gates outbound data
        EXPECT_FALSE(raw.allowed);
        EXPECT_TRUE(save.allowed);
    }
} // namespace agent::tests
