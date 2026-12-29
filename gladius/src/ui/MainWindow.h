#pragma once

// use 32 bit indices for imgui

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <future>

#include "../ConfigManager.h"
#include "../Document.h"
#include "../compute/ComputeBackend.h"
#include "AboutDialog.h"
#include "AgentPanels.h"
#ifdef __EMSCRIPTEN__
#include "BrowserFileDropInbox.h"
#endif
#if defined(GLADIUS_ENABLE_OPENCL)
#include "CliExportDialog.h"
#endif
#include "CompactHiddenPanels.h"
#include "ExportState.h"
#include "FileDialogService.h"
#include "GLView.h"
#include "LibraryExportDialog.h"
#include "LogView.h"
#if defined(GLADIUS_ENABLE_OPENCL) || defined(GLADIUS_ENABLE_WEBGPU)
#include "MeshExportDialog.h"
#include "ViewportImageExportDialog.h"
#endif
#include "ModelEditor.h"
#include "Outline.h"
#include "ParameterThrottle.h"
#include "RecentFilesManager.h"
#include "RenderWindow.h"
#include "SliceView.h"
#include "WelcomeScreen.h"

// includes for the shortcut system
#include "ShortcutManager.h"
#include "ShortcutSettingsDialog.h"
#include "MeshSdfSettingsDialog.h"
#include "GamepadSettingsDialog.h"
#include "GamepadQuickRef.h"

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace ed = ax::NodeEditor;

namespace gladius::ui
{
    enum class PendingFileOperation
    {
        None,
        NewModel,
        OpenFile
    };

    /// @brief Identifies which async file dialog operation is pending
    enum class AsyncDialogOperation
    {
        None,
        ExportCliCurrentLayer,
        ExportCliSliced,
        ExportSvgCurrentLayer,
        ExportVdb,
        ExportNvdb,
        Import,
        Open,
        Merge,
        SaveAs,
        SaveCurrentFunction,
        ImportImageStack,
        OpenAfterSavePrompt  ///< Open dialog triggered from "save before opening" popup
    };

    class MainWindow
    {
      public:
        MainWindow();
                ~MainWindow();

        /**
         * @brief Set the ConfigManager reference
         * @param configManager Reference to the ConfigManager
         */
        void setConfigManager(ConfigManager & configManager)
        {
            m_configManager = &configManager;
            m_recentFilesManager = std::make_unique<RecentFilesManager>(m_configManager);
        }

        /// Apply a transient command-line preference without changing saved settings.
        void setComputeBackendOverride(std::optional<compute::ComputeBackendKind> backendOverride)
        {
            m_computeBackendOverride = backendOverride;
        }

        void setup(std::shared_ptr<ComputeCore> core,
                   std::shared_ptr<Document> doc,
                   events::SharedLogger logger);
        void dragParameter(const std::string & label, float * valuePtr, float minVal, float maxVal);
        void renderSettingsDialog();
        /// @brief Ray-march budget panel of the settings dialog.
        /// @return true when the user changed a value
        bool renderRayMarchSettingsSection(float itemWidth);
        /// @brief Ambient-occlusion panel of the settings dialog.
        /// @return true when the user changed a value
        bool renderAmbientOcclusionSettingsSection(float itemWidth);
        /// @brief Soft-shadow panel of the settings dialog.
        /// @return true when the user changed a value
        bool renderShadowSettingsSection(float itemWidth);
        /// @brief Field-overlay panel of the settings dialog.
        /// @return true when the user changed a value
        bool renderFieldSettingsSection(float itemWidth);
        /// @brief Translucency panel of the settings dialog.
        /// @return true when the user changed a value
        bool renderTranslucencySettingsSection(float itemWidth);
        void open(const std::filesystem::path & filename);
        void setStartupFile(std::filesystem::path filename);
        void startUiFpsBenchmark(std::filesystem::path outputPath,
                     std::chrono::seconds measurementDuration);
        void startMainLoop();
        void setup();

        // Enable or disable verbose OpenCL debug checks/output for any contexts created here
        void setOpenCLDebugEnabled(bool enabled)
        {
            m_openclDebugEnabled = enabled;
        }

        /**
         * @brief Minimal setup for headless operation (no UI/GL windows).
         * Initializes ComputeCore and Document so document operations work in headless mode.
         * Does not register any UI callbacks and keeps Document in non-UI mode to avoid backups.
         */
        void setupHeadless(events::SharedLogger logger);

        /**
         * @brief Returns whether compute/rendering is available.
         */
        bool isComputeAvailable() const
        {
            return m_computeAvailable;
        }

        GLView & getGLView()
        {
            return m_mainView;
        }

        /**
         * @brief Initialize the shortcut system
         * Registers standard keyboard shortcuts for the application
         */
        void initializeShortcuts();

        /**
         * @brief Process keyboard shortcuts based on the active context
         * @param activeContext The currently active context
         */
        void processShortcuts(ShortcutContext activeContext);

        /**
         * @brief Show the shortcut settings dialog
         */
        void showShortcutSettings();

        /**
         * @brief Show the mesh SDF settings dialog
         */
        void showMeshSdfSettings();

        /**
         * @brief Show the gamepad settings dialog
         */
        void showGamepadSettings();

        /**
         * @brief Show the gamepad quick reference overlay
         */
        void showGamepadQuickReference();

        /**
         * @brief Bind the persistent mesh SDF settings + apply hook used by the
         *        "Mesh SDF Settings" menu entry.
         */
        void setMeshSdfSettings(MeshSdfSettings * settings,
                                MeshSdfSettingsDialog::ApplyCallback applyCallback);

        /// Inform the mesh SDF settings dialog whether NanoVDB is supported
        /// on the active OpenCL device. Grays out the NanoVDB combo entry when false.
        /// @p reason is forwarded to the dialog as a tooltip (may be empty).
        void setVdbSupported(bool supported, std::string const & reason = {});
        [[nodiscard]] compute::RendererCapability getBackendCapabilities() const noexcept;

        /// Register a callback that is invoked once when the async OpenCL compute
        /// initialisation has finished (success or failure). Use this to react to
        /// device capabilities that are only known after init completes.
        void setOnComputeReadyCallback(ViewCallBack callback);

        /**
         * @brief Show the welcome screen and reset overlay opacity
         */
        void showWelcomeScreen();

        /**
         * @brief Hide the welcome screen
         */
        void hideWelcomeScreen();

        /**
         * @brief Create a new model
         */
        void newModel();

        /**
         * @brief Get the current document
         * @return Shared pointer to the current document
         */
        std::shared_ptr<Document> getCurrentDocument() const
        {
            return m_doc;
        }

        /**
         * @brief Get the export state for checking if export is in progress
         * @return Reference to the export state
         */
        ExportState & getExportState()
        {
            return m_exportState;
        }

        /**
         * @brief Get the export state (const version)
         * @return Const reference to the export state
         */
        ExportState const & getExportState() const
        {
            return m_exportState;
        }

      private:
        void render();
        void nodeEditor();
        void mainWindowDockingArea();

        void renderWindow();
        void mainMenu();
        void sliceWindow();
        void meshExportDialog();
        void cliExportDialog();
        void showExitPopUp();
        void showExportInProgressWarning();
        void showSaveBeforeFileOperationPopUp();
        void showSaveAsOverwriteConfirmation();
        void logViewer();
        void renderStatusBar();
        void renderComputeErrorModal();

        /// Renders a fullscreen semi-transparent overlay when export is in progress
        void renderExportOverlay();

        void refreshModel();

        void markFileAsChanged();
        void import();
        void updateContours();
        void close();
        void open();

        /**
         * @brief Routes a file dropped onto the viewport to the agent panels or the model
         * @param path Dropped file
         * @param screenPos Drop position, used by the STL import
         */
        void handleFileDrop(std::filesystem::path const & path, ImVec2 screenPos);
    #ifdef __EMSCRIPTEN__
        void requestBrowserFileOpen();
    #endif
        void merge();
        void resetEditorState();
        bool save();
        void updateModel();
        bool saveAs(std::filesystem::path defaultPath = {});
        void executeSaveAs(std::filesystem::path const & savePath);
        void saveCurrentFunction();
        void importImageStack();

        /**
         * @brief Helper to load a file asynchronously and defer editor reset
         * @param filename Path to the file to load
         */
        void loadFileDeferred(const std::filesystem::path & filename);

        /**
         * @brief Save rendering settings to configuration
         */
        void saveRenderSettings();

        /**
         * @brief Load rendering settings from configuration
         */
        void loadRenderSettings();

        void onPreviewProgramSwap();

        /**
         * @brief Add a file to the recent files list
         * @param filePath Path to the file
         */
        void addToRecentFiles(std::filesystem::path const & filePath);

        /**
         * @brief Get the list of recent files
         * @param maxCount Maximum number of files to return
         * @return List of pairs containing file paths and timestamps
         */
        std::vector<std::pair<std::filesystem::path, std::time_t>>
        getRecentFiles(size_t maxCount = 100) const;

        /// Recent files manager
        std::unique_ptr<RecentFilesManager> m_recentFilesManager;

        GLView m_mainView;

        ModelEditor m_modelEditor;

        std::filesystem::path m_modelFileName;
        std::optional<std::filesystem::path> m_currentAssemblyFileName;
    #if defined(GLADIUS_ENABLE_OPENCL)
        std::shared_ptr<ComputeCore> m_core;
    #else
        // Keep the pure-WebGPU UI from instantiating shared_ptr<ComputeCore>'s
        // OpenCL-only destruction path.  The public setup API remains source
        // compatible for callers that pass nullptr.
        std::shared_ptr<void> m_core;
    #endif
        std::unique_ptr<compute::IBackendRuntime> m_runtime;
        /// First resolved backend attempted during startup, used before a runtime is active.
        std::optional<compute::ComputeBackendKind> m_computeBackendAtStartup;
        /// Transient command-line choice; never persisted as the user's backend preference.
        std::optional<compute::ComputeBackendKind> m_computeBackendOverride;
        std::vector<compute::ComputeBackendKind> m_computeBackendAttemptOrder;
        size_t m_computeBackendAttemptIndex{0};
        std::string m_computeBackendInitializationErrors;
        bool m_fileChanged{false};
        std::atomic<bool> m_dirty{true};
        std::atomic<bool> m_parameterDirty{false};
        std::atomic<bool> m_contoursDirty{false};
        ParameterThrottle m_parameterThrottle;

        ViewCallBack m_renderCallback;

        bool m_showStyleEditor{false};

        bool m_showMainMenu{false};
        bool m_isSlicePreviewVisible{false};
        /// Slice height (mm) used by the WebGPU slice preview slider
        float m_uiSliceHeight_mm{10.f};
        std::optional<compute::RenderBounds> m_uiSliceBounds;
        uint64_t m_uiSliceBoundsDocumentIdentity{0};
        uint64_t m_uiSliceBoundsStructuralEpoch{0};
        bool m_uiSliceHeightInitialized{false};
        bool m_showSaveBeforeExit{false};
        bool m_showSaveBeforeFileOperation{false};
        /// @brief Guards the one-shot default right-dock of the Design Agent panel
        bool m_defaultAgentPanelLayoutApplied{false};
        /// @brief Panels the compact layout hid, so returning to Desktop can restore them
        ui::CompactHiddenPanels m_compactHiddenPanels;
        /// @brief Surface profile the current dock layout was built for
        ui::SurfaceProfile m_surfaceProfile{ui::SurfaceProfile::Desktop};
        /// @brief ID of the main window dockspace, valid while the docking area is submitted
        ImGuiID m_mainDockspaceID{0};

        /**
         * @brief Shows one window in the main space on a compact surface, hiding the others.
         * @param windowName One of the main-space window names
         *                   ("Design Agent", "Preview", "Model Editor", "Slice").
         */
        void showCompactMainSpaceWindow(char const * windowName);

        /// @brief Reads the persisted layout mode into the view before the first frame
        void applyStoredLayoutModeOverride();

        /// @brief Layout mode selector inside the settings dialog
        void renderLayoutModeSelector();

        /// @brief Restores the bundled default window layout and persists it immediately
        void resetWindowLayout();

        /// @brief Re-shows the panels the compact layout hid and clears the record
        void restorePanelsHiddenForCompact();
        bool m_showExportInProgressWarning{false};
        PendingFileOperation m_pendingFileOperation{PendingFileOperation::None};
        std::optional<std::filesystem::path> m_pendingOpenFilename;
        std::optional<std::filesystem::path> m_startupFile;

        float m_mainMenuPosX{-400.f}; // used for the move in animation

        bool m_moving = false;

        bool m_showAuthoringTools{true};
        // Keep the state alive longer than either export dialog.
        ExportState m_exportState;
    #if defined(GLADIUS_ENABLE_OPENCL) || defined(GLADIUS_ENABLE_WEBGPU)
        MeshExportDialog m_meshExporterDialog;
        ViewportImageExportDialog m_viewportImageExportDialog;
#endif
    #if defined(GLADIUS_ENABLE_OPENCL)
        CliExportDialog m_cliExportDialog;
    #endif
        LibraryExportDialog m_libraryExportDialog;
        AgentPanels m_agentPanels;
        SliceView m_sliceView;
        LogView m_logView;
        RenderWindow m_renderWindow;
        AboutDialog m_about;
        WelcomeScreen m_welcomeScreen;

        std::shared_ptr<Document> m_doc;
        events::SharedLogger m_logger;

        /// @brief State for async file loading coordination
        enum class AsyncLoadState
        {
            Idle,
            Loading,
            LoadingWithReset
        };
        AsyncLoadState m_asyncLoadState{AsyncLoadState::Idle};

        // Flag to remember if library browser was visible
        bool m_isLibraryBrowserVisible = false;

        double m_maxTimeSliceOptimization_s = 60.f;

        bool m_initialized = false;

        bool m_showSettings = true;

        size_t m_lastEventCount{};

        size_t m_lastWarningCount{};

        std::chrono::time_point<std::chrono::steady_clock> m_lastUpateTime;

        Outline m_outline;

        float m_uiScale = 1.f;

        /// Opacity value for the welcome screen overlay (0.0-1.0)
        float m_overlayOpacity = 1.0f;

        /// Flag indicating if welcome screen overlay fadeout is in progress
        bool m_overlayFadeoutActive = false;

        ConfigManager * m_configManager = nullptr; // Pointer to the Application's ConfigManager

        bool m_wasWelcomeScreenVisible = false;
    #ifdef __EMSCRIPTEN__
        bool m_createInitialModelOnWelcomeDismissal{false};
    #endif

        // Shortcut system
        std::shared_ptr<ShortcutManager> m_shortcutManager;
        ShortcutSettingsDialog m_shortcutSettingsDialog;
        MeshSdfSettingsDialog m_meshSdfSettingsDialog;

        // Gamepad system
        GamepadSettingsDialog m_gamepadSettingsDialog;
        GamepadQuickRef m_gamepadQuickRef;
        /// Mirror of the dialog's Apply callback so we can invoke it
        /// programmatically after a freshly loaded document — otherwise the
        /// persisted mesh-SDF method (e.g. FastWindingNumber) is never pushed
        /// into the renderer until the user opens the dialog and clicks Apply.
        MeshSdfSettingsDialog::ApplyCallback m_meshSdfApplyCallback;
        ViewCallBack m_onComputeReadyCallback;

        // Compute availability flag. If false, UI runs in a limited mode without rendering.
        bool m_computeAvailable{true};
        // Optional message why compute is disabled.
        std::string m_computeErrorMessage;
        // Controls visibility of the compute error details modal
        bool m_showComputeErrorModal{false};

        // Instance-level flag to propagate OpenCL debug verbosity to contexts we create
        bool m_openclDebugEnabled{false};

        // Async file dialog for non-blocking file/directory selection
        AsyncFileDialog m_asyncFileDialog;
        AsyncDialogOperation m_asyncDialogOp{AsyncDialogOperation::None};

        /// @brief Path selected by Save As that already exists and waits for overwrite confirmation
        std::optional<std::filesystem::path> m_pendingSaveAsPath;
        /// @brief Whether to show the Save As overwrite confirmation modal
        bool m_showSaveAsOverwriteConfirmation{false};

        /// @brief Process async file dialog results and execute pending operations
        void processAsyncFileDialog();

                struct NativeSaveResult
                {
                        std::filesystem::path filename;
                    io::DocumentIdentity snapshotDocumentIdentity{0};
                        uint64_t snapshotVersion{0};
                        bool success{false};
                        std::string error;
                    std::weak_ptr<Document> sourceDocument;
                };

                struct PendingNativeSave
                {
                        std::filesystem::path filename;
                        io::SaveSnapshot snapshot;
                        std::weak_ptr<Document> sourceDocument;
                };

                void enqueueNativeSave(std::filesystem::path filename);
                void startNativeSave(PendingNativeSave save);
                void pollNativeSave();
                [[nodiscard]] std::filesystem::path makeNativeSaveTempPath(
                    std::filesystem::path const & filename);

            #ifdef __EMSCRIPTEN__
                /// @brief Serializes the editable project and downloads it through the browser shell.
                [[nodiscard]] bool saveBrowser3mf();

                /// @brief Returns a unique temporary path in Emscripten's virtual filesystem.
                [[nodiscard]] std::filesystem::path makeBrowserSaveTempPath();
            #endif

        // --- Deferred OpenCL initialization ---
        /// @brief State of the async compute initialization
        enum class ComputeInitState
        {
            NotStarted,   ///< Not yet started
            InProgress,   ///< Async device enumeration running
            Completed,    ///< Enumeration completed, needs finalization on main thread
            Finalized     ///< Fully initialized
        };
        ComputeInitState m_computeInitState{ComputeInitState::NotStarted};

        /// @brief Result of async device enumeration
        struct ComputeEnumResult
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            AcceleratorList accelerators;
#endif
            bool success = false;
            std::string errorMessage;
        };

        /// @brief Future for async compute initialization
        std::future<ComputeEnumResult> m_computeInitFuture;

        /// @brief Active background native 3MF save. The worker owns only snapshot data.
        std::future<NativeSaveResult> m_nativeSaveFuture;
        std::optional<PendingNativeSave> m_pendingNativeSave;
        uint64_t m_nativeSaveSequence{0};
        bool m_nativeSaveInProgress{false};

    #ifdef __EMSCRIPTEN__
        uint64_t m_browserSaveSequence{0};
    #endif

        /// @brief Start async compute initialization
        void startAsyncComputeInit();

        /// @brief Start the next built backend in the bounded startup attempt order.
        void startNextComputeBackendAttempt();

        /// @brief Record an initialization failure and try the next backend, if any.
                void handleComputeBackendInitializationFailure(
                    compute::ComputeBackendKind backend,
                    std::string errorMessage);

        /// @brief Report setup failures that occur after a backend runtime has been activated.
                void handleComputeBackendFinalizationFailure(
                    compute::ComputeBackendKind backend,
                    std::string errorMessage);

        /// @brief Finalize a WebGPU runtime after its device callback completes.
        void finalizeWebGPUInitialization();

        /// @brief Poll and finalize async compute initialization (called from render loop)
        void pollComputeInit();

        /// @brief Returns whether WebGPU is the first resolved startup attempt.
        [[nodiscard]] bool isWebGPUBackendRequested() const;

        /// @brief Returns the transient override or explicitly persisted backend preference.
        [[nodiscard]] std::optional<compute::ComputeBackendKind>
        getExplicitlyConfiguredBackend() const;

        /// @brief Marks compute unavailable without constructing a different backend.
        void setComputeUnavailable(std::string errorMessage, bool showModal);

    #ifdef __EMSCRIPTEN__
        /// @brief Open completed browser file drops after the WebGPU document is ready.
        void pollBrowserFileDrop();
    #endif

    #ifdef __EMSCRIPTEN__
        std::optional<BrowserFileDropInbox> m_browserFileDropInbox;
    #endif
    };
}
