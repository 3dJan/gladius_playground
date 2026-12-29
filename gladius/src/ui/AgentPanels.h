#pragma once

#include "../agent/AgentEvent.h"
#include "../agent/AgentLimitKind.h"
#include "../agent/AgentLoop.h"
#include "../agent/AgentRunControl.h"
#include "../agent/ContextBuilder.h"
#include "../agent/Conversation.h"
#include "../agent/CredentialStore.h"
#include "../agent/KnowledgeStore.h"
#include "../agent/PermissionPolicy.h"
#include "../agent/SkillLoader.h"
#include "../agent/SteeringQueue.h"
#include "../agent/UserDecision.h"
#include "../agent/providers/IAiProvider.h"
#include "../agent/providers/ImageProvider.h"
#include "../agent/providers/ModelDiscovery.h"
#include "../agent/providers/ProviderProfile.h"
#include "../agent/trace/AgentTrace.h"
#include "../agent/trace/AgentTraceProfile.h"
#include "../design/DesignCatalogue.h"
#include "../design/DesignGraph.h"
#include "../design/LibraryIndex.h"
#include "../design/ManufacturingRules.h"
#include "../design/DesignTools.h"
#include "../design/RequirementEditQueue.h"
#include "../design/TodoStore.h"
#include "../io/CancellationToken.h"
#include "../tools/CheckpointManager.h"
#include "../tools/ToolExecutor.h"
#include "../tools/ToolRegistry.h"
#include "../tools/TransactionManager.h"
#include "PromptInput.h"
#include "AgentConversationView.h"
#include "AgentUserDecisionView.h"
#include "WebImageAttachmentBridge.h"
#include "AgentPanelHeader.h"
#include "AgentStatsWindow.h"
#include "ManufacturingRulesPanel.h"
#include "AgentWorkflow.h"
#include "AgentWorkflowAnimation.h"
#include "AgentWorkflowView.h"
#include "ImageViewerWindow.h"
#include "WorkflowArtifacts.h"

#include <atomic>
#include <array>
#include <chrono>
#include <condition_variable>
#include <coro/coro.hpp>
#include <coroutine>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(GLADIUS_UI_BACKEND_WEBGPU)
#include <webgpu/webgpu_cpp.h>
#endif

namespace gladius
{
    class ConfigManager;
    class Document;
}

namespace gladius::ui
{
    /// @brief How many submitted prompts the composer history keeps
    constexpr std::size_t PROMPT_HISTORY_LIMIT = 10;

    /// @brief Decodes PNG, JPEG, or other supported image bytes into tightly-packed RGBA8 pixels.
    [[nodiscard]] bool decodeImageToRgba(std::vector<std::byte> const & imageBytes,
                                           std::vector<unsigned char> & rgbaOut,
                                           unsigned & widthOut,
                                           unsigned & heightOut);

    /// @brief Hosts the embedded Dear ImGui panels for the Gladius Native Design Agent
    struct StagedSurfaceComment;

    class AgentPanels
    {
      public:
        AgentPanels();
        ~AgentPanels();

        AgentPanels(AgentPanels const &) = delete;
        AgentPanels & operator=(AgentPanels const &) = delete;

        void bind(Document * document,
                  ConfigManager * configManager,
                  std::function<void()> onDocumentModified = nullptr);
        void setVisible(bool visible);
        [[nodiscard]] bool isVisible() const noexcept
        {
            return m_visible;
        }
        void toggleVisible();

        /// @brief True while the agent is actively executing and mutating the document
        [[nodiscard]] bool isDocumentLocked() const noexcept
        {
            return m_running.load();
        }

        /// @brief Attach an image file (e.g. from drag-and-drop) to the pending prompt attachments
        bool attachImageFile(std::filesystem::path const & path);
        bool stageSurfaceComment(std::string const & text, StagedSurfaceComment const & comment);

        /**
         * @brief Attach already-loaded image bytes to the pending prompt attachments
         * @details The single entry point every attach path uses: clipboard, native or browser file
         *          picker, image URL and drag-and-drop. The format is taken from the bytes themselves
         *          and the size is checked, so a rejected image is rejected the same way everywhere.
         */
        bool attachImageBytes(std::string const & filename,
                              std::vector<std::byte> bytes,
                              std::string const & mimeType);

        /// @brief Append a dropped .txt/.md instruction file to the prompt draft
        bool attachPromptTextFile(std::filesystem::path const & path);

        /// @brief Save/load agent state associated with the given .3mf document (sidecar/session)
        void saveSessionState();
        void loadSessionState();
        /// @brief Loads the prompt history shared by every Design Agent session
        void loadPromptHistory();
        /// @brief Writes the prompt history to its cross-session storage
        void savePromptHistory() const;
        /// @brief Serializes the current Design Agent session into the bound Document for .3mf saving
        void syncSessionToDocument();
        /// @brief Fills an empty design graph and transcript with the demo session when requested
        void applyDemoSession();
        /// @brief Clears the design state for a document that was just replaced
        void onNewDocument();
        void onDocumentSaved(std::filesystem::path const & docPath);
        void onDocumentOpened(std::filesystem::path const & docPath);

        /// @brief Render the design agent workflow panel and the provider settings panel
        void render();

      private:
        /// @brief Completion budget per turn; the ProviderConfig default is too small for a whole
        ///        program snippet and makes the model stop mid-tool-call
        static constexpr int kDefaultMaxOutputTokens = 8192;
        /// @brief Hidden-reasoning cap; unbounded reasoning dominated every turn of the benchmark
        static constexpr int kDefaultThinkingTokens = 1024;
        /// @brief Local endpoints need minutes per turn, not the cloud-oriented 120 seconds
        static constexpr int kDefaultRequestTimeoutSeconds = 600;
        /// @brief Attempts per provider before the fallback chain moves on; 1 means no retrying
        static constexpr int kDefaultRetryAttempts = 3;
        /// @brief Fixed wait between provider attempts, long enough for a rate limit to relax
        static constexpr int kDefaultRetryDelaySeconds = 2;
        /// @brief Turns a model may answer with nothing before the run fails
        static constexpr int kDefaultEmptyAnswerRetries = 2;
        /// @brief Effort for the primary/leaf role: `Auto` inherits whatever the server defaults to
        static constexpr agent::ReasoningEffort kDefaultPrimaryReasoningEffort = agent::ReasoningEffort::Auto;
        /// @brief Effort for the orchestrator/problem-solver role, which is the hard-thinking pass
        static constexpr agent::ReasoningEffort kDefaultOrchestratorReasoningEffort = agent::ReasoningEffort::High;

        struct ActivityEntry
        {
            std::string label;
            std::string detail;
            bool success = true;
            std::optional<agent::ImageContent> image;
            std::string imageKey;
        };

        struct PendingImageAttachment
        {
            std::string filename;
            std::vector<std::byte> bytes;
            std::string mimeType = "image/png";
            std::string comment;
            std::string previewKey;
        };

        /**
         * @brief One ready-to-call provider: the (profile, model) selection plus its resolved credential
         * @details Built on the UI thread before a run starts, so the run thread and the browser
         *          coroutine share one candidate list and never read settings for the secret.
         */
        struct RunCandidate
        {
            std::string label;
            agent::ApiType apiType = agent::ApiType::OpenAiCompatible;
            agent::ProviderConfig config;
        };

        struct CachedTexture
        {
            unsigned int glTextureId = 0;
#if defined(GLADIUS_UI_BACKEND_WEBGPU)
            wgpu::Texture wgpuTexture;
            wgpu::TextureView wgpuTextureView;
#endif
            std::uintptr_t textureId = 0;
            int width = 0;
            int height = 0;
            std::size_t sourceBytes = 0;
        };

        void drainEvents();
        void startRun(std::string const & userPrompt);
        /**
         * @brief Starts the run machinery: candidates, providers, limits and the worker/coroutine.
         * @param promptForKnowledge Prompt shown in the workflow and used for knowledge lookup
         * @param appendUserMessage False when the failed prompt is already in the conversation, so
         *                          retrying resumes without sending the same message twice.
         */
        void launchRun(std::string promptForKnowledge, bool appendUserMessage);
        /// @brief Retry policy from settings: attempts per provider and the fixed wait between them
        [[nodiscard]] agent::RetryPolicy retryPolicy() const noexcept;
        /// @brief Turns the panel turns into loop limits, including the empty-answer retry budget
        [[nodiscard]] agent::AgentLimits runLimits() const;
        /// @brief Reports an automatic provider retry in the status line and drops stale stream text
        void reportProviderRetry(agent::RetryNotice const & notice);
        /// @brief True when a failed run can be resumed from the error line's Retry button
        [[nodiscard]] bool isRetryAvailable() const;
        /// @brief Resumes the run that failed on a provider problem, without a duplicate prompt
        /// @param automatic True for the autonomous-mode retry, which keeps the retry budget
        void retryFailedRun(bool automatic = false);
        /// @brief Retries a failed run on its own while the agent is in autonomous mode
        void maybeAutoRetryFailedRun();
        /// @brief Submits the composer draft: starts a run, or steers the one already running
        void submitComposer();
        /// @brief Queues the composer draft as a steering message for the running session
        void queueSteer();
        /**
         * @brief Puts steering messages that never reached the model back into the composer.
         * @details A message the user typed during the last turn of a run is still their request;
         *          dropping it would make the cap on the queue invisible and lose real input.
         */
        void restoreSteers(std::vector<agent::SteeringMessage> steers);
        /// @brief Handles steering messages the run ended without applying (render thread)
        void applyLeftoverSteers();
        /// @brief True when at least one configured provider/model can be called right now
        [[nodiscard]] bool hasUsableModel() const;
        /// @brief Models the composer's picker can offer, i.e. configured and currently callable
        [[nodiscard]] std::size_t countSelectableModels() const;
        /// @brief False when the selected primary model is known not to accept images
        [[nodiscard]] bool primaryModelSupportsVision() const;
        void stopRun();
        [[nodiscard]] agent::DesignContextSnapshot buildContextSnapshot();
        /// @brief Authoritative graph when idle, or the UI's published snapshot while a run is active
        [[nodiscard]] design::DesignGraph const & uiGraph() const noexcept;
        /// @brief Authoritative todo store when idle, or the UI's published snapshot while running
        [[nodiscard]] design::TodoStore const & uiTodos() const noexcept;
        /// @brief Library research of the current run, read from the UI-side snapshot
        [[nodiscard]] std::map<std::string, std::vector<design::LibraryRef>> const &
        uiLibrarySelection() const noexcept;
        /// @brief True once the librarian reported a selection (possibly empty)
        [[nodiscard]] bool uiLibrarySelectionReported() const noexcept;
        /// @brief Copies `m_graph` and `m_todos` for the UI thread (run thread only)
        void publishUiSnapshot();
        /// @brief Moves the latest published snapshot into `m_uiGraph` and `m_uiTodos` (UI thread)
        void consumePublishedUiSnapshot();
        /// @brief Applies a goal edit directly when idle, or stages it while a run owns the graph
        void stageGoalEdit(std::string goal);
        /// @brief Folds any staged goal edit into `m_graph` (run thread or after run ends)
        void applyPendingGoalEdit();
        void loadSettings();
        void saveSettings();
        /// @brief Credential currently held for a provider profile (empty when none is configured)
        [[nodiscard]] std::string profileCredential(std::string const & profileId) const;
        /// @brief True when a credential is available for the profile (no secret is read out)
        [[nodiscard]] bool hasProfileCredential(std::string const & profileId) const;
        /// @brief Stores or clears the credential of a provider profile
        void setProfileCredential(std::string const & profileId, std::string const & apiKey);
        /// @brief True when the profile/model pair can be called with the credentials on hand
        [[nodiscard]] bool isModelUsable(agent::ProviderProfile const & profile,
                                         std::string const & model) const;
        /// @brief Provider configs (with credentials) for the current selection, in fallback order
        [[nodiscard]] std::vector<RunCandidate> buildRunCandidates() const;
        /// @brief Provider configs for the orchestrator / problem-solver model (empty if same as primary)
        [[nodiscard]] std::vector<RunCandidate> buildOrchestratorCandidates() const;
        /// @brief Reasoning efforts a selection's model advertises (empty means "unknown")
        [[nodiscard]] std::vector<agent::ReasoningEffort> advertisedReasoningEfforts(
          agent::ModelSelection const & selection) const;
        /// @brief True when the effort can be sent to the given model
        [[nodiscard]] bool isReasoningEffortSelectable(agent::ModelSelection const & selection,
                                                       agent::ReasoningEffort effort) const;
        /// @brief True when a separate orchestrator model is configured (escalation active)
        [[nodiscard]] bool orchestratorEscalationEnabled() const;
        /// @brief Model the orchestrator role runs on: the escalation model, else the primary
        [[nodiscard]] agent::ModelSelection orchestratorModel() const;
        /// @brief Per-role reasoning-effort combos in the provider settings panel
        void renderReasoningEffortTunables();
        /// @brief Picks up the credential the browser form submitted (browser builds)
        void pollCredentialDialog();
        /// @brief Opens the credential dialog for one profile (browser builds)
        void requestCredential(std::string const & profileId, std::string const & title);
        /// @brief Opens the credential dialog for the image provider (browser builds)
        void requestImageCredential();
        /// @brief Drops the credential held for a profile
        void forgetCredential(std::string const & profileId);
        /// @brief Credential of the legacy single-provider config
        [[nodiscard]] std::string legacyCredential() const;
        /// @brief Adds an empty provider profile with a fresh id
        void addProviderProfile();
        /**
         * @brief Credential row of the browser settings/wizard: state plus configure/forget buttons
         * @details Browser builds never edit a key inside ImGui, so the browser's password manager
         *          can own the credential through the DOM form.
         */
        void renderWebCredentialRow(std::string const & profileId,
                                    std::string const & label,
                                    bool keyOptional);
        /// @brief Credential row of the desktop provider settings (password field + OS store)
        void renderCredentialEditor(std::string const & profileId);
        /// @brief Shared credential row of the image provider (settings section and setup wizard)
        void renderImageCredentialEditor();
        void releaseTextures();
        std::uintptr_t getOrCreatePreviewTexture(std::string const & key,
                                                 std::vector<std::byte> const & imageBytes,
                                                 int & outW,
                                                 int & outH);

        // --- Workflow panel ---
        [[nodiscard]] WorkflowSignals workflowSignals() const;
        [[nodiscard]] std::string phaseSummary(std::size_t index) const;
        void renderWorkflowPanel();
        void renderConversationSection();
        void renderDiagnosticsSection();
        /// @brief One-time warning shown before the first run against a remote (non-local)
        ///        provider; acknowledged through AgentPrivacy/remoteAcknowledged
        void renderRemotePrivacyWarning();
        /// @brief Endpoints of the profiles the current run would use (primary + fallbacks,
        ///        plus the legacy endpoint), used to detect remote providers
        [[nodiscard]] std::vector<std::string> activeEndpointList() const;
        [[nodiscard]] std::string buildDeveloperTrace() const;

        /// @brief Everything the pinned panel footer needs, measured once per frame
        struct FooterMetrics
        {
            PromptInput::CardMetrics composer;
            float statusLineHeight = 0.f;
            float controlRowsHeight = 0.f;
            float confirmationHeight = 0.f;
            /// @brief Space for the pinned agent reply card, 0 while nothing awaits a reply
            float replyCardHeight = 0.f;
            /// @brief Space for the provider error line, 0 while nothing failed
            float errorLineHeight = 0.f;
            /// @brief Space for the limit banner, 0 while no execution limit stopped a run
            float limitBannerHeight = 0.f;
            /// @brief Space for the "attach image from URL" row, 0 while it is closed
            float imageUrlRowHeight = 0.f;
            float totalHeight = 0.f;
            std::size_t controlRows = 1u;
        };

        [[nodiscard]] FooterMetrics measureFooter();
        [[nodiscard]] float measureStatusLineHeight();
        /// @brief Derives the composer's font-relative layout from the current UI scale
        void applyComposerMetrics();
        [[nodiscard]] std::size_t measureControlRows();
        [[nodiscard]] float measureControlRowHeight() const;
        /// @brief Widths of the compact idle buttons, in draw order
        [[nodiscard]] std::vector<float> measureIdleButtonWidths() const;
        void renderStatusLine();
        void renderControlRow();
        /// @brief Keeps the newest submitted prompts, newest first, capped at PROMPT_HISTORY_LIMIT
        void recordPromptHistory(std::string const & prompt);
        /// @brief History icon button of the idle tool row and its prompt popup
        void renderPromptHistoryButton();
        /// @brief Square icon button that matches the composer toolbar's buttons
        [[nodiscard]] bool iconButton(char const * icon, char const * tooltip);
        void clearSession();
        /// @brief How the panel answers design questions, derived from the autonomy level
        [[nodiscard]] agent::DecisionPolicy decisionPolicy() const;
        void renderConfirmation();
        /// @brief Pinned card with the agent's last reply when it is waiting on the user
        void renderReplyCard();
        /// @brief Height the reply card needs, 0 when nothing awaits a reply
        [[nodiscard]] float measureReplyCard() const;
        /// @brief One-line provider failure with a settings shortcut, 0 height when nothing failed
        void renderErrorLine();
        /// @brief Width of the buttons renderErrorLine() puts after the message text
        [[nodiscard]] float measureErrorActionsWidth() const;
        /// @brief Banner naming the execution limit that parked a run, with continue buttons
        void renderLimitBanner();
        /// @brief Height the limit banner needs in the footer, 0 while no limit stopped a run
        [[nodiscard]] float measureLimitBanner() const;
        /// @brief Continues a run parked on a limit: fresh segment budget or unlimited from now on
        void continueAfterLimit(bool unlimitedFromNow);
        /// @brief "Execution Limits" rows of the settings panel, all unlimited-capable
        void renderExecutionLimits();
        /// @brief "Knowledge Base" rows: what the agent has learned, per-entry pruning and clear-all
        void renderKnowledgeBase();
        /// @brief The provider failure in user terms, empty when nothing failed
        [[nodiscard]] std::string errorSummary() const;
        /// @brief Label and icon of the autonomy chip ("Autonomous", "Ask often", ...)
        [[nodiscard]] std::string modeChipText() const;
        /// @brief What the current mode and topology flags actually run, in one sentence
        [[nodiscard]] std::string effectiveModeText() const;
        /// @brief Width the autonomy chip occupies in the header title row
        [[nodiscard]] float modeChipWidth() const;
        /// @brief Right-aligned autonomy chip in the panel header: shows the mode and switches it
        void drawHeaderModeChip(AgentPanelHeader::Commands const & commands);
        /// @brief The mode/topology popup body opened by the header chip
        void renderModePopup();
        /// @brief Continues a run that stopped on a question, optionally after a mode change
        void continueAfterReply();
        void renderComposer(PromptInput::CardMetrics const & metrics);
        void renderComposerToolbar(PromptInput::ToolbarLayout const & layout, int row);
        void renderImageControls();
        /// @brief "Attach image from URL" row: the field, the attach action and its status
        void renderImageUrlRow();
        /// @brief Height the image URL row needs, 0 while it is closed
        [[nodiscard]] float measureImageUrlRow() const;
        /// @brief Starts the URL download on the platform's own transport
        void requestImageUrlAttachment();
        /// @brief Drops the URL row and any in-flight download for it
        void cancelImageUrlRow();
        /// @brief Picks up a downloaded URL image (desktop) or browser bridge image and attaches it
        void pollImageAttachments();
        [[nodiscard]] float leadingControlsWidth();
        void renderFooter();
        void attachClipboardImage();
        void renderPendingAttachments();
        /// @brief Model and fallback pickers, or the setup action while nothing is selectable
        void renderModelCombos(PromptInput::ToolbarLayout const & layout, int row);

        void renderProviderSettingsPanel();
        void renderProviderSetupWizard();
        void openProviderSetupWizard();
        /// @brief Clears wizard draft state (and a credential configured for a profile that was
        ///        never created) once the wizard is closed
        void discardWizardDraft();
        void renderImageProviderSetupWizard();
        void openImageProviderSetupWizard();
        /// @brief Copies the image wizard step-1 buffers into the live config and saves
        void applyImageWizardStep1();
        void applyModelContextLimit();
        void startModelFetch(std::string const & profileId,
                             bool freeOnly = false,
                             bool autoAddToProfile = false);
        void pollModelFetch();
#ifdef __EMSCRIPTEN__
        coro::task<void> runModelFetchWeb(agent::ProviderProfile profileCopy,
                                          std::string apiKey,
                                          bool freeOnly,
                                          bool autoAddToProfile);
        coro::task<void> runAgentWeb(std::vector<agent::ModelSelection> selections,
                                     std::vector<agent::ProviderProfile> profilesCopy,
                                     std::vector<RunCandidate> candidates,
                                     agent::ProviderConfig legacyCfg,
                                     int legacyProviderIdx,
                                     std::string promptForKnowledge,
                                     int maxOutputTokens,
                                     int thinkingTokens,
                                     int requestTimeoutSeconds,
                                     std::string cacheBreakpointMode);
#endif

        bool m_visible = true;
        bool m_showSettings = false;
        bool m_showStatsWindow = false;
        bool m_showRulesPanel = false;
        bool m_showSetupWizard = false;
        int m_wizardStep = 0;
        int m_wizardPresetIndex = 0;
        std::string m_wizardProfileId;
        /// @brief Id the wizard reserved for the profile it is creating
        std::string m_wizardDraftProfileId;
        char m_wizardNameBuf[128] = "";
        char m_wizardEndpointBuf[512] = "";
        /// @brief Key typed in the desktop wizard; browser builds use the DOM credential form
        char m_wizardApiKeyBuf[512] = "";
        /// @brief Desktop edit of one profile's key, committed to the credential store on focus loss
        char m_profileKeyBuf[512] = "";
        std::string m_profileKeyBufProfileId;
        bool m_profileKeyEditing = false;
        int m_wizardApiType = 0;
        bool m_showImageSetupWizard = false;
        int m_imageWizardStep = 0;
        int m_imageWizardPresetIndex = 0;
        int m_imageWizardApiType = 0;
        char m_imageWizardEndpointBuf[512] = "";
        char m_imageWizardModelBuf[256] = "";
        char m_imageWizardSizeBuf[64] = "";
        /// @brief Key typed in the desktop image wizard; browser builds use the DOM credential form
        char m_imageWizardApiKeyBuf[512] = "";
        /// @brief Desktop edit of the image provider key, committed on focus loss
        char m_imageKeyBuf[512] = "";
        bool m_imageKeyEditing = false;
        bool m_showDeveloperTrace = false;
        Document * m_document = nullptr;
        ConfigManager * m_configManager = nullptr;
        std::function<void()> m_onDocumentModified;
        std::atomic<bool> m_documentModifiedPending{false};

        design::DesignGraph m_graph;
        /// @brief UI-thread snapshot of `m_graph`, updated from `m_publishedState` while running
        design::DesignGraph m_uiGraph;
        /// @brief Requirement edits the UI made while the run thread owned the graph
        design::RequirementEditQueue m_requirementEdits;
        design::DesignCatalogue m_catalogue;
        /// @brief Shipped + user manufacturing rule sets used by validation and the rules panel
        design::ManufacturingRuleCatalog m_manufacturingRules;
        design::TodoStore m_todos;
        /// @brief UI-thread snapshot of `m_todos`, updated from `m_publishedState` while running
        design::TodoStore m_uiTodos;
        /// @brief UI-thread snapshot of the librarian's selection while a run is active
        std::map<std::string, std::vector<design::LibraryRef>> m_uiLibrarySelection;
        bool m_uiLibrarySelectionReported = false;
        struct PublishedDesignState
        {
            design::DesignGraph graph;
            design::TodoStore todos;
            std::map<std::string, std::vector<design::LibraryRef>> librarySelection;
            bool librarySelectionReported = false;
        };
        mutable std::mutex m_publishedStateMutex;
        std::optional<PublishedDesignState> m_publishedState;
        std::mutex m_pendingGoalMutex;
        std::optional<std::string> m_pendingGoal;
        tools::TransactionManager m_transactions;
        tools::CheckpointManager m_checkpoints;
        tools::ToolRegistry m_registry;
        tools::ToolExecutor m_executor;
        std::unique_ptr<design::DesignToolContext> m_toolCtx;

        agent::Conversation m_conversation;
        /// @brief Sticky-routing key of the current conversation; providers such as OpenRouter
        ///        keep one upstream provider per key, preserving the prompt cache across turns
        std::string m_providerSessionId;
        agent::ContextBuilder m_contextBuilder;
        agent::PermissionPolicy m_policy;
        /// @brief Run the hierarchical DesignSession instead of one monolithic loop (desktop)
        bool m_useHierarchicalSession = true;
        /// @brief Run Requirements + Checklist followed by one continuous Develop loop on main
        bool m_useContinuousDevelop = true;
        /// @brief Concept plan (recall card, edit gate, stall re-anchor) in the continuous loop
        bool m_useDesignPlan = true;
        /// @brief Route one-obvious-primitive requests to the monolithic agent
        bool m_simpleRequestFastPath = true;
        agent::AgentEventQueue m_eventQueue;
        agent::AgentLimits m_limits;
        /// @brief Vision-judge calls a continuous run may make; 0 is unlimited
        std::size_t m_maxVisualReviews = 0;
        std::unique_ptr<agent::ICredentialStore> m_credentialStore;
        /// @brief Profiles that currently have a credential. A cache of availability only: it never
        ///        holds the secret, and it keeps the model combos off the OS keychain every frame.
        std::unordered_set<std::string> m_profilesWithCredential;
        agent::KnowledgeStore m_knowledge;
        /// @brief Filter text of the knowledge list in the settings panel
        std::array<char, 128> m_knowledgeFilter{};
        /// @brief Id of the knowledge entry whose full summary is expanded, empty when none
        std::string m_knowledgeExpanded;
        /// @brief Set while "Clear all" waits for the confirming second click
        bool m_knowledgeClearArmed = false;
        /// @brief Last knowledge clear that was refused because no backup could be written
        bool m_knowledgeBackupFailed = false;
        agent::SkillLoader m_skills;
        /// @brief Cached library metadata shared by the library tools of this panel
        design::LibraryIndex m_libraryIndex;
        io::CancellationToken m_cancellation;
        agent::AgentRunControl m_runControl;
        /// @brief Composer messages submitted while a run is in progress
        agent::SteeringQueue m_steering;

        // Workflow rail presentation (never holds authoritative state)
        AgentWorkflowView m_workflowView;
        AgentWorkflowAnimationState m_workflowAnimation;
        AgentPanelHeader m_header;
        AgentConversationView m_conversationView;
        AgentUserDecisionView m_userDecisionView;
        std::string m_lastDecisionQuestionId;
        WorkflowArtifacts m_artifacts;
        std::array<bool, kWorkflowPhaseCount> m_phaseExpanded{};
        bool m_conversationExpanded = false;
        /// @brief False keeps the transcript to its newest turns with short bodies
        bool m_transcriptExpanded = false;
        bool m_activityLogExpanded = false;
        bool m_diagnosticsExpanded = false;
        /// @brief True once the user dismissed the remote-provider privacy warning
        bool m_remotePrivacyAcknowledged = false;
        /// @brief Endpoint the warning was shown for; a switch to another remote endpoint re-arms it
        std::string m_remotePrivacyWarnedEndpoint;
        std::size_t m_lastActivePhaseIndex = kWorkflowPhaseCount;

        bool m_followUpRequest = false;
        ImageViewerWindow m_imageViewer;
        AgentStatsWindow m_statsWindow;
        ManufacturingRulesPanel m_rulesPanel;
        std::unique_ptr<agent::trace::AgentTraceRecorder> m_liveTraceRecorder;
        /// @brief Cached profile of the live trace, refreshed when its record count changes
        std::size_t m_liveTraceProfileRecordCount = 0;
        agent::trace::AgentTraceProfile m_liveTraceProfile;
        agent::trace::SessionTraceHistory m_sessionTraceHistory;
        mutable std::mutex m_traceHistoryMutex;

        std::vector<agent::ProviderProfile> m_providerProfiles;
        int m_editingProfileIndex = 0;
        agent::ModelSelection m_primarySelection;
        agent::ModelSelection m_orchestratorSelection;
        std::vector<agent::ModelSelection> m_fallbackSelections;
        agent::ImageProviderConfig m_imageProviderConfig;

        int m_providerIndex = 0; // legacy fallback
        char m_endpointBuf[512] = "";
        char m_modelBuf[256] = "";

        /// @brief Per-request provider knobs shared by every profile of a run
        /// @details `m_cacheBreakpointMode == "auto"` caches the tool block only on Anthropic's own
        ///          API, where the breakpoint is honoured; local servers ignore it and charge for it.
        int m_contextWindowTokens = 0; ///< 0 = Auto (use discovered model metadata)
        int m_maxOutputTokens = kDefaultMaxOutputTokens;
        int m_thinkingTokens = kDefaultThinkingTokens;
        int m_requestTimeoutSeconds = kDefaultRequestTimeoutSeconds;
        /// @brief Provider attempts and the fixed wait between them when an endpoint does not answer
        int m_retryAttempts = kDefaultRetryAttempts;
        int m_retryDelaySeconds = kDefaultRetryDelaySeconds;
        /// @brief Turns a model may answer with nothing before the run fails
        int m_emptyAnswerRetries = kDefaultEmptyAnswerRetries;
        std::string m_cacheBreakpointMode = "auto";
        /// @brief Reasoning effort per role; the two roles can share a model and differ only here
        agent::ReasoningEffort m_primaryReasoningEffort = kDefaultPrimaryReasoningEffort;
        agent::ReasoningEffort m_orchestratorReasoningEffort = kDefaultOrchestratorReasoningEffort;

        std::atomic<bool> m_modelFetchRunning{false};
        std::thread m_modelFetchThread;
        std::mutex m_modelFetchMutex;
        bool m_modelFetchPendingApply = false;
        bool m_modelFetchAutoAdd = false;
        std::string m_modelFetchProfileId;
        agent::ModelDiscoveryResult m_modelFetchResult;
        std::string m_modelFetchStatus;
        std::string m_queriedModelsProfileId;
        std::vector<agent::ModelMetadata> m_queriedModels;
        /// @brief Draft image URL typed into the composer's "attach image from URL" row
        std::string m_imageUrlDraft;
        /// @brief True while the image URL row is visible under the tool row
        bool m_imageUrlRowOpen = false;
        /// @brief True while a URL image is being downloaded (desktop thread or browser fetch)
        std::atomic<bool> m_imageFetchRunning{false};
        /// @brief Desktop URL download; the browser build downloads in the shell page instead
        std::thread m_imageFetchThread;
        /// @brief Cancels a desktop URL download when the row is closed
        io::CancellationToken m_imageFetchCancel;
        std::mutex m_imageFetchMutex;
        /// @brief Downloaded image waiting to be attached, held between worker and UI thread
        bool m_imageFetchPendingApply = false;
        ImageAttachmentResult m_imageFetchResult;
        /// @brief Id of the outstanding URL request, so a replaced one cannot attach late
        std::string m_imageFetchRequestId;
        /// @brief Counter used to mint m_imageFetchRequestId
        unsigned long long m_imageFetchRequestCounter = 0;
        /// @brief Progress or failure text shown in the URL row
        std::string m_imageFetchStatus;
        char m_modelFilterBuf[128] = "";
        std::string m_credentialWarning;
        /// @brief Profile id (or kImageCredentialRequest) the open browser credential form belongs to
        std::string m_credentialRequestId;
        PromptInput m_prompt;
        std::shared_ptr<StagedSurfaceComment const> m_surfaceComment;
        /// @brief Last submitted prompts, newest first, restored with the session state
        std::vector<std::string> m_promptHistory;
        std::size_t m_nextAttachmentId = 1;

        std::string m_streamingBuffer;
        std::string m_activeToolName;
        std::chrono::steady_clock::time_point m_runStartTime;
        std::vector<ActivityEntry> m_activityLog;
        /// @brief Hidden model reasoning from every agent loop in the run, in arrival order
        std::vector<std::string> m_reasoningLog;
        std::vector<PendingImageAttachment> m_pendingImages;
        std::unordered_map<std::string, CachedTexture> m_previewTextures;
        /// @brief Steers the run ended without applying; set by the run thread, read by the UI
        std::vector<agent::SteeringMessage> m_leftoverSteers;
        /// @brief Set when a run that had steering possible has ended, once per run
        bool m_steeringClosed = false;
        /// @brief True when the run that just ended was stopped by the user
        bool m_runWasStopped = false;
        mutable std::mutex m_leftoverSteersMutex;
        std::string m_lastError;
        /// @brief Prompt of the last started run, kept so a failed run can be resumed
        std::string m_lastRunPrompt;
        /// @brief True when that prompt was already appended to the conversation
        bool m_lastRunAppended = false;
        /// @brief Automatic retry currently in flight, shown on the status line
        std::string m_retryNotice;
        /// @brief Autonomous-mode retries already spent on the current failure streak
        std::size_t m_autonomousRetries = 0;
        /// @brief A failed run is waiting for the autonomous retry the next frame performs
        bool m_autoRetryPending = false;
        /// @brief Preserves a tightened ContextPolicy across a context-overflow retry
        bool m_preserveTightenedContextOnRetry = false;
        std::string m_lastToolError;
        std::string m_lastToolErrorHint;
        /// @brief Classified m_lastError, shown in the footer with a settings shortcut
        agent::ProviderError m_lastProviderError;
        /// @brief Limit that parked the current run, empty while no limit was hit
        std::optional<agent::AgentLimitKind> m_pendingLimitKind;
        /// @brief Raw limit text of the parked limit, kept for tooltips and diagnostics
        std::string m_pendingLimitError;
        /// @brief How much of the budget was used when the parked limit fired
        std::size_t m_pendingLimitUsed = 0;
        /// @brief Last assistant text of a run that stopped without finishing the design
        std::string m_lastAgentMessage;
        /// @brief True while the agent's last reply expects an answer from the user
        bool m_awaitingUserReply = false;
        bool m_replyExpanded = false;

        std::atomic<bool> m_running{false};
        std::thread m_workerThread;
#ifdef __EMSCRIPTEN__
        std::optional<coro::task<void>> m_webModelFetchTask;
        std::optional<coro::task<void>> m_webRunTask;
        std::coroutine_handle<> m_webConfirmHandle;
#endif

        // Confirmation handshake between worker thread and UI thread
        std::mutex m_confirmMutex;
        std::condition_variable m_confirmCv;
        bool m_awaitingConfirmation = false;
        bool m_confirmationResolved = false;
        bool m_confirmationApproved = false;
        std::string m_pendingConfirmPrompt;

        // Design-question handshake between the ask_user tool and the UI thread
        /// @brief Pending design questions raised by the agent's ask_user tool
        agent::UserDecisionHandoff m_userDecisions;
    };
} // namespace gladius::ui
