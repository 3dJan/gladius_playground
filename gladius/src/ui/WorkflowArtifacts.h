#pragma once

#include "AgentWorkflow.h"

#include "../design/DesignGraph.h"
#include "../design/RequirementEditQueue.h"
#include "../design/TodoStore.h"
#include "../tools/CheckpointManager.h"

#include <array>
#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace gladius
{
    class Document;
}

namespace gladius::ui
{
    class AgentWorkflowAnimationState;

    /**
     * @brief Draws the artifacts that live under each workflow phase.
     * @details Everything is read straight from the authoritative design state (graph, todos,
     *          checkpoints). Nothing is synthesised: no thumbnails are invented, no evaluation is
     *          claimed unless a tool actually recorded it, and measured results are kept visibly
     *          apart from agent assertions.
     */
    class WorkflowArtifacts
    {
      public:
        /// @brief Textures are owned by the host; this resolves a cache key to a GPU texture id
        using PreviewTextureResolver =
          std::function<std::uintptr_t(std::string const & key,
                                       std::vector<std::byte> const & pngBytes,
                                       int & outWidth,
                                       int & outHeight)>;

        void bind(design::DesignGraph & graph,
                  design::TodoStore & todos,
                  tools::CheckpointManager & checkpoints,
                  Document * document,
                  std::function<void()> onDocumentModified,
                  PreviewTextureResolver previewTexture) noexcept
        {
            m_graph = &graph;
            m_todos = &todos;
            m_checkpoints = &checkpoints;
            m_document = document;
            m_onDocumentModified = std::move(onDocumentModified);
            m_previewTexture = std::move(previewTexture);
        }

        /**
         * @brief Switch which graph/todo instances the panel reads and whether direct mutations are allowed.
         * @details While the agent run thread owns the authoritative graph and todo store, the UI
         *          points here at its own snapshot copy with `readOnly = true`.
         */
        void setDesignState(design::DesignGraph & graph,
                            design::TodoStore & todos,
                            bool readOnly) noexcept
        {
            m_graph = &graph;
            m_todos = &todos;
            m_readOnly = readOnly;
        }

        /**
         * @brief Route requirement edits to a staging queue instead of straight into the graph.
         * @details While the agent runs, the run thread owns the graph; the UI writes to the queue
         *          and the rows draw through `setRequirementSource`, so the user still sees their
         *          edit immediately.
         */
        void bindRequirementEdits(design::RequirementEditQueue * edits) noexcept
        {
            m_requirementEdits = edits;
        }

        /// @brief Rule-set catalogue and the sink that applies a chosen rule set to the design
        /// @details The Validate section shows the active rule set and lets the user switch it
        ///          while no agent run owns the graph.
        void bindManufacturingRules(design::ManufacturingRuleCatalog const * catalogue,
                                    std::function<void(std::string const &)> onRuleSetSelected) noexcept
        {
            m_manufacturingRules = catalogue;
            m_onRuleSetSelected = std::move(onRuleSetSelected);
        }

        /// @brief Library research of the active run: imported items per component node
        /// @details Points at the UI-side snapshot while the run is active, so the panel never
        ///          reads state the run thread is mutating.
        void setLibrarySelection(
          std::map<std::string, std::vector<design::LibraryRef>> const * selection,
          bool reported) noexcept
        {
            m_librarySelection = selection;
            m_libraryReported = reported;
        }

        /// @brief Rows the requirements section draws: graph plus staged edits
        using RequirementSource = std::function<std::vector<design::Requirement>()>;
        void setRequirementSource(RequirementSource source) noexcept
        {
            m_requirementSource = std::move(source);
        }

        /// @brief Requirements under Understand, separated by hard/soft and marked as unverified
        void renderUnderstand(AgentWorkflowAnimationState & animation);

        /// @brief Functional and component structure under Decompose
        void renderDecompose(AgentWorkflowAnimationState & animation);

        /// @brief Alternatives and configurations under Explore, with real previews only
        void renderExplore(AgentWorkflowAnimationState & animation);

        /// @brief Planning tasks and the element being developed under Develop
        void renderDevelop(AgentWorkflowAnimationState & animation);

        /// @brief Measured checks versus agent assertions under Validate
        void renderValidate(AgentWorkflowAnimationState & animation);

        /// @brief Configurations the user checked for recombination
        std::vector<std::string> selectedRecombineConfigs;

        /// @brief Name of the tool the agent is currently running, empty when idle
        std::string activeToolName;

      private:
        /// @brief Horizontal layout of one requirement row, measured in screen coordinates
        struct Columns
        {
            float rowLeft = 0.0f;
            float rowRight = 0.0f;
            float descriptionWidth = 0.0f;
            float classX = 0.0f;
            float classWidth = 0.0f;
            /// @brief Left edge of the provenance tag drawn in front of the class toggle
            float provenanceX = 0.0f;
            float provenanceWidth = 0.0f;
            float trailingX = 0.0f;
            float trailingWidth = 0.0f;
        };

        [[nodiscard]] Columns measureColumns();
        bool classToggle(Columns const & columns, bool mandatory);

        struct NodeRow
        {
            std::string id;
            std::string name;
            std::size_t depth = 0;
        };

        void collectNodeRows(std::string const & nodeId,
                             std::size_t depth,
                             std::vector<NodeRow> & out) const;

        [[nodiscard]] std::vector<NodeRow> designStructureRows() const;

        void renderRequirementRow(design::Requirement const & requirement,
                                  AgentWorkflowAnimationState & animation);

        /// @param letter Chip label of the alternative within its element (A, B, C ...)
        void renderVariantCard(design::DesignVariant const & variant,
                               bool selected,
                               AgentWorkflowAnimationState & animation,
                               char letter);

        void renderConfigurationRow(design::Configuration const & configuration,
                                    AgentWorkflowAnimationState & animation);

        void renderCheckpointRow(tools::CheckpointSummary const & checkpoint,
                                 AgentWorkflowAnimationState & animation);

        void renderReferenceImages(AgentWorkflowAnimationState & animation);

        /// @brief Fades a row in when it first appears; returns the row's alpha
        float noteArrival(std::string const & key, AgentWorkflowAnimationState & animation) const;

        design::DesignGraph * m_graph = nullptr;
        design::RequirementEditQueue * m_requirementEdits = nullptr;
        RequirementSource m_requirementSource;
        design::TodoStore * m_todos = nullptr;
        tools::CheckpointManager * m_checkpoints = nullptr;
        design::ManufacturingRuleCatalog const * m_manufacturingRules = nullptr;
        std::function<void(std::string const &)> m_onRuleSetSelected;
        bool m_readOnly = false;
        /// @brief Library selection to draw under Explore; null hides the section
        std::map<std::string, std::vector<design::LibraryRef>> const * m_librarySelection =
          nullptr;
        bool m_libraryReported = false;
        Document * m_document = nullptr;
        std::function<void()> m_onDocumentModified;
        PreviewTextureResolver m_previewTexture;

        char m_newRequirementBuf[256] = "";
        char m_newRequirementCategoryBuf[64] = "functional";
        bool m_newRequirementMandatory = true;
        std::string m_exploredNodeId;
        std::string m_comparedReferenceId;
    };
} // namespace gladius::ui
