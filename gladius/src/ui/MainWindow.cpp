#include "MainWindow.h"

#if defined(GLADIUS_ENABLE_OPENCL)
#include "ComputeContext.h"
#endif
#include "io/3mf/Writer3mf.h"
#include "SignalColors.h"
#include "Theme.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <iostream>
#include <sstream>
#include <utility>

#ifdef _WIN32
#include <shellapi.h>
#endif

#if defined(GLADIUS_ENABLE_OPENCL)
#include "../CliReader.h"
#include "../CliWriter.h"
#endif
#include "../EventLogger.h"
#include "../IconFontCppHeaders/IconsFontAwesome5.h"
#include "../TimeMeasurement.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "../io/MeshExporter.h"
#endif
#include "AgentPanelDocking.h"
#include "AboutDialog.h"
#include "FileChooser.h"
#include "FileSystemUtils.h"
#include "GLView.h"
#include "LibraryBrowser.h"
#include "Profiling.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "SvgWriter.h"
#endif
#include "compute/AmbientOcclusionConfig.h"
#include "compute/ComputeBackendSettings.h"
#include "compute/ApplicationComputeRuntime.h"
#include "compute/FieldConfig.h"
#include "compute/RayMarchConfig.h"
#include "compute/ShadowConfig.h"
#include "compute/types.h"
#if defined(GLADIUS_ENABLE_WEBGPU)
#include "webgpu/WebGPUComputeContext.h"
#include "webgpu/WebGPUThumbnailRenderer.h"
#endif
#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#endif
#include "exceptions.h"
#include "imgui.h"
#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif
#include "imgui_internal.h"
#include "io/3mf/ImageStackCreator.h"
#include "io/3mf/Writer3mf.h"
#if defined(GLADIUS_ENABLE_OPENCL)
#include "io/ImageStackExporter.h"
#endif
#include "render/RenderModeUpdatePolicy.h"
#include <cmrc/cmrc.hpp>
CMRC_DECLARE(gladius_resources);

namespace gladius::ui
{
    bool bigMenuItem(char const * label)
    {
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_MenuBarBg));
        const bool result = ImGui::Button(label);
        ImGui::PopStyleColor();
        return result;
    }

    char const * getRenderBackendStatusLabel(RenderBackend backend)
    {
        switch (backend)
        {
        case RenderBackend::CommandStream:
            return "Interactive";
        case RenderBackend::Optimized:
            return "Optimized";
        case RenderBackend::Unavailable:
        default:
            return "N/A";
        }
    }

    char const * getRenderBackendStatusTooltip(RenderBackend backend, bool isCompiling)
    {
        if (isCompiling)
        {
            return "Compiling: no renderable model kernel is ready yet.";
        }

        switch (backend)
        {
        case RenderBackend::CommandStream:
            return "Interactive: command-stream preview kernel for immediate feedback while the "
                   "optimized kernel is compiling.";
        case RenderBackend::Optimized:
            return "Optimized: fully compiled OpenCL kernel for fastest steady-state rendering.";
        case RenderBackend::Unavailable:
        default:
            return "Render backend is not available.";
        }
    }

    MainWindow::MainWindow()
        : m_logger(std::make_shared<events::Logger>())
        , m_shortcutSettingsDialog(nullptr) // Initialize with nullptr, we'll set it later
    {
        m_mainView.setRequestCloseCallBack([&]() { close(); });
    }

    MainWindow::~MainWindow()
    {
        m_sliceView.waitForPendingContourGeneration();
    }

    void MainWindow::setup(std::shared_ptr<ComputeCore> core,
                           std::shared_ptr<Document> doc,
                           events::SharedLogger logger)
    {
        m_core = std::move(core);
        m_doc = std::move(doc);
        m_logger = std::move(logger);
        m_doc->setBackendRuntime(m_runtime.get());
        m_outline.setDocument(m_doc);

        // Set UI mode to true since we're using the MainWindow (UI interface)
        m_doc->setUiMode(true);

#ifdef __EMSCRIPTEN__
        if (!m_browserFileDropInbox.has_value())
        {
            m_browserFileDropInbox.emplace(getAppDir() / "browser-imports");
        }
        if (!m_browserFileDropInbox->ensureDirectory() && m_logger)
        {
            m_logger->addEvent({"Browser file-drop inbox is unavailable",
                                events::Severity::Warning});
        }
#endif

        m_modelEditor.setDocument(m_doc);
        m_agentPanels.bind(m_doc.get(), m_configManager, [this]() {
            markFileAsChanged();
            m_modelEditor.invalidatePrimitiveData();
            m_modelEditor.resetEditorContext();
            m_modelEditor.markModelAsUpToDate();
            if (m_doc)
            {
                m_doc->invalidatePrimitiveData();
                m_doc->signalStructuralEdit();
            }
            m_parameterThrottle.reset();
            m_parameterDirty = true;
            m_contoursDirty = true;
            m_dirty = true;
            m_renderWindow.invalidateViewDuetoModelUpdate();
            m_sliceView.invalidateContours();
        });

        // Sync shipped library items into the user's persistent library directory.
        // This copies new files without overwriting existing user customizations.
        (void) syncShippedLibrary();
        m_modelEditor.setLibraryRootDirectory(getUserLibraryDir());

        using namespace gladius;

        // Initialize keyboard shortcuts
        initializeShortcuts();

            #if defined(GLADIUS_ENABLE_OPENCL)
                m_renderWindow.initialize(
                  m_core.get(), &m_mainView, m_shortcutManager, m_configManager, m_runtime.get());
            #else
                m_renderWindow.initialize(
                  nullptr, &m_mainView, m_shortcutManager, m_configManager, m_runtime.get());
            #endif
        m_renderWindow.setRenderSettingsChangedCallback([this]() { saveRenderSettings(); });
        m_modelEditor.setPreviewTargetChangedCallback(
          [this]() { m_renderWindow.invalidateViewDuetoModelUpdate(); });
                m_renderWindow.setSliceHeightChangedCallback(
                    [this](float const sliceHeight)
                    {
                            m_uiSliceHeight_mm = sliceHeight;
                            m_uiSliceHeightInitialized = true;
                            m_sliceView.setSliceHeight(sliceHeight);
                            m_contoursDirty = true;
                    });
        m_renderWindow.setDocument(m_doc.get());
        m_renderWindow.getPickComment().bind(m_doc,
          [this](std::string const & text, StagedSurfaceComment const & comment)
          { return m_agentPanels.stageSurfaceComment(text, comment); });
        m_renderWindow.setExportState(&m_exportState);
            #if defined(GLADIUS_ENABLE_OPENCL)
                if (m_core)
                {
                    m_core->getPreviewRenderProgram()->setOnProgramSwapCallBack(
                      [&]() { onPreviewProgramSwap(); });
                    m_core->getOptimzedRenderProgram()->setOnProgramSwapCallBack(
                      [&]() { onPreviewProgramSwap(); });
                }
            #endif

        m_dirty = true;

        m_renderCallback = [&]() { updateModel(); };

        m_mainView.setRenderCallback(m_renderCallback);

        m_mainView.clearViewCallback();
        m_mainView.addViewCallBack([&]() { render(); });
        nodeEditor();

        m_mainView.setFileDropCallback(
          [this](std::filesystem::path const & path, ImVec2 screenPos)
          { handleFileDrop(path, screenPos); });

        // Set up welcome screen callbacks
        m_welcomeScreen.setNewModelCallback(
          [this]()
          {
              newModel();
              m_welcomeScreen.hide();
          });

        m_welcomeScreen.setOpenFileCallback(
          [this](const std::filesystem::path & path)
          {
              if (path.empty())
              {
                  open();
#ifdef __EMSCRIPTEN__
                  if (m_showSaveBeforeFileOperation)
                  {
                      m_welcomeScreen.hide();
                  }
#else
                  m_welcomeScreen.hide();
#endif
              }
              else
              {
                  open(path);
                  m_welcomeScreen.hide();
              }
          });

        // Set the logger for the welcome screen
        m_welcomeScreen.setLogger(m_logger);

        // Set backup manager for the welcome screen
        m_welcomeScreen.setBackupManager(&m_doc->getBackupManager());

        // Set backup restore callback
        m_welcomeScreen.setRestoreBackupCallback([this](const std::filesystem::path & backupPath)
                                                 { open(backupPath); });

        // Set recent files
    #ifndef __EMSCRIPTEN__
        m_welcomeScreen.setRecentFiles(getRecentFiles(100));
        m_welcomeScreen.setExamplesDirectory(getAppDir() / "examples");
    #else
        (void) syncEmbeddedExamples(getAppDir() / "examples");
        m_welcomeScreen.setExamplesDirectory(getAppDir() / "examples");
        m_welcomeScreen.show();
        m_createInitialModelOnWelcomeDismissal = true;
    #endif

        // Wire up export state to dialogs and editors that need it
    #if defined(GLADIUS_ENABLE_OPENCL) || defined(GLADIUS_ENABLE_WEBGPU)
        m_meshExporterDialog.setExportState(&m_exportState);
        m_viewportImageExportDialog.setExportState(&m_exportState);
    #endif
        m_modelEditor.setExportState(&m_exportState);

        // Defer the initial template load while the welcome screen is visible.
        // Starting it now would set isLoadingInProgress(), causing a click on a
        // thumbnail to be silently dropped by open().  The template is loaded
        // later when the welcome screen closes without a file selection.
        if (!m_welcomeScreen.isVisible())
        {
            newModel();
        }
    #ifdef __EMSCRIPTEN__
        m_modelEditor.setVisibility(false); // nicer for using the webversion as viewer initally.
    #endif
        loadRenderSettings();
    }

    void MainWindow::dragParameter(std::string const & label,
                                   float * valuePtr,
                                   float minVal,
                                   float maxVal)
    {
        bool const changed = ImGui::DragFloat(label.c_str(), valuePtr, 0.001f, minVal, maxVal);
        m_contoursDirty = changed || m_contoursDirty;
        m_parameterDirty = changed || m_parameterDirty;
    }

    void MainWindow::renderSettingsDialog()
    {
        ImGui::Begin("Settings");

        if (ImGui::CollapsingHeader("Compute Backend", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (!m_configManager)
            {
                ImGui::TextDisabled("Compute backend settings are unavailable.");
            }
            else
            {
                auto const backendName = [](compute::ComputeBackendKind backend) -> char const *
                {
                    switch (backend)
                    {
                    case compute::ComputeBackendKind::OpenCL:
                        return "OpenCL";
                    case compute::ComputeBackendKind::WebGPU:
                        return "WebGPU";
                    }
                    return "Unknown";
                };

                auto configuredBackend =
                  compute::getConfiguredComputeBackend(*m_configManager);
                bool const openCLBuilt =
                  compute::isComputeBackendBuilt(compute::ComputeBackendKind::OpenCL);
                bool const webGPUBuilt =
                  compute::isComputeBackendBuilt(compute::ComputeBackendKind::WebGPU);

                if (openCLBuilt && webGPUBuilt)
                {
                    if (ImGui::BeginCombo("Backend", backendName(configuredBackend)))
                    {
                        auto addBackendOption = [&](compute::ComputeBackendKind backend)
                        {
                            if (!compute::isComputeBackendBuilt(backend))
                            {
                                return;
                            }

                            bool const isSelected = backend == configuredBackend;
                            if (ImGui::Selectable(backendName(backend), isSelected))
                            {
                                compute::setConfiguredComputeBackend(*m_configManager, backend);
                                m_configManager->save();
                                configuredBackend = backend;
                            }
                            if (isSelected)
                            {
                                ImGui::SetItemDefaultFocus();
                            }
                        };

                        addBackendOption(compute::ComputeBackendKind::OpenCL);
                        addBackendOption(compute::ComputeBackendKind::WebGPU);
                        ImGui::EndCombo();
                    }
                }
                else if (openCLBuilt || webGPUBuilt)
                {
                    ImGui::Text("Backend: %s", backendName(configuredBackend));
                    ImGui::TextDisabled("Only one compute backend is available in this build.");
                }
                else
                {
                    ImGui::TextDisabled("No compute backend is available in this build.");
                }

                auto const backendInUse =
                  (m_computeAvailable && m_runtime)
                    ? std::optional<compute::ComputeBackendKind>{m_runtime->getBackendKind()}
                    : m_computeBackendAtStartup;
                if (backendInUse.has_value() && configuredBackend != *backendInUse)
                {
                    ImGui::TextWrapped("Restart Gladius to apply this change.");
                }
            }
        }

        if (ImGui::CollapsingHeader("Rendering", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (!m_computeAvailable)
            {
                ImGui::TextWrapped("Rendering settings are unavailable because compute "
                                   "initialization failed.");
                ImGui::Separator();
                if (ImGui::Button("Close"))
                {
                    // Nothing else to do when compute is disabled
                }
            }
            else
            {
                // Add save/load buttons for settings if ConfigManager is available
                if (m_configManager)
                {
                    if (ImGui::Button("Save Settings"))
                    {
                        saveRenderSettings();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Load Settings"))
                    {
                        loadRenderSettings();
#if defined(GLADIUS_ENABLE_OPENCL)
                        if (!m_core)
#endif
                        {
                            m_renderWindow.invalidateViewDueToRenderSettingsChange();
                        }
                        refreshModel();
                    }
                    ImGui::Separator();
                }

                // The knobs are grouped so a first-time reader is not faced with a wall of
                // sliders: each effect keeps its own toggle and its own tuning range.
                auto const itemWidth = 220.f * m_uiScale;
                if (renderRayMarchSettingsSection(itemWidth))
                {
                    m_renderWindow.invalidateViewDueToRenderSettingsChange();
                    saveRenderSettings();
                }
                if (renderAmbientOcclusionSettingsSection(itemWidth))
                {
                    m_renderWindow.invalidateViewDueToRenderSettingsChange();
                    saveRenderSettings();
                }
                if (renderShadowSettingsSection(itemWidth))
                {
                    m_renderWindow.invalidateViewDueToRenderSettingsChange();
                    saveRenderSettings();
                }
                if (renderFieldSettingsSection(itemWidth))
                {
                    m_renderWindow.invalidateViewDueToRenderSettingsChange();
                    saveRenderSettings();
                }
                if (renderTranslucencySettingsSection(itemWidth))
                {
                    m_renderWindow.invalidateView();
                    saveRenderSettings();
                }
            }
        }

        if (ImGui::CollapsingHeader("Appearance"))
        {
            auto & names = themeNames();
            int currentIdx = static_cast<int>(m_mainView.getCurrentTheme());
            if (ImGui::Combo("Theme", &currentIdx, names.data(), THEME_COUNT))
            {
                m_mainView.setCurrentTheme(static_cast<ThemeId>(currentIdx));
            }
            renderLayoutModeSelector();

            ImGui::Separator();
            if (ImGui::Button("Reset Window Layout"))
            {
                resetWindowLayout();
            }
            ImGui::TextDisabled("Restores the default window layout (window positions and sizes).");
        }

        if (ImGui::CollapsingHeader("Keyboard Shortcuts"))
        {
            if (ImGui::Button("Configure Shortcuts"))
            {
                showShortcutSettings();
            }
            ImGui::SameLine();
            if (ImGui::Button("Reset to Defaults") && m_shortcutManager)
            {
                m_shortcutManager->resetAllShortcutsToDefault();
                m_logger->addEvent(
                  {"Keyboard shortcuts reset to defaults", events::Severity::Info});
            }

            ImGui::Text("Use Ctrl+K to open the keyboard shortcuts dialog");
            ImGui::Separator();

            // Show a few common shortcuts
            ImGui::Text("Common Shortcuts:");
            if (m_shortcutManager)
            {
                ImGui::Text("New: %s",
                            m_shortcutManager->getShortcut("file.new").toString().c_str());
                ImGui::Text("Open: %s",
                            m_shortcutManager->getShortcut("file.open").toString().c_str());
                ImGui::Text("Save: %s",
                            m_shortcutManager->getShortcut("file.save").toString().c_str());
                ImGui::Text("Save As: %s",
                            m_shortcutManager->getShortcut("file.saveAs").toString().c_str());
            }
        }

        if (ImGui::CollapsingHeader("Gamepad"))
        {
            if (ImGui::Button("Configure Gamepad"))
            {
                showGamepadSettings();
            }
            ImGui::Separator();
            ImGui::Text("Use a gamepad to navigate the model editor");
            ImGui::Separator();
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        if (!m_computeAvailable || !m_doc)
        {
            ImGui::End();
            return;
        }

        if (m_core)
        {
            auto z = m_core->getSliceHeight();
            if (ImGui::SliderFloat("Slice Position [mm]", &z, -20.f, 300.))
            {
                m_core->setSliceHeight(z);
            }
            bool tmp_m_dirty = m_dirty.load();

            ImGui::Checkbox("m_dirty", &tmp_m_dirty);
            ImGui::Checkbox("m_moving", &m_moving);

            if (ImGui::Button("Show Events"))
            {
                m_logView.show();
            }
            ImGui::End();
            return;
        }
#else
        if (!m_computeAvailable || !m_doc)
        {
            ImGui::End();
            return;
        }
#endif

        auto const documentIdentity = m_doc->documentIdentity();
        auto const structuralEditEpoch = m_doc->structuralEditEpoch();
        if (m_uiSliceBoundsDocumentIdentity != documentIdentity ||
            m_uiSliceBoundsStructuralEpoch != structuralEditEpoch)
        {
            m_uiSliceBounds.reset();
            m_uiSliceBoundsDocumentIdentity = documentIdentity;
            m_uiSliceBoundsStructuralEpoch = structuralEditEpoch;
            m_uiSliceHeightInitialized = false;
        }

        if (!m_uiSliceBounds.has_value())
        {
            if (auto const bounds = m_renderWindow.getCurrentModelBounds();
                bounds.has_value() && bounds->isValid())
            {
                m_uiSliceBounds = bounds;
            }
        }

        float zMin = 0.f;
        float zMax = 100.f;
        if (m_uiSliceBounds.has_value())
        {
            constexpr float boundsMargin_mm = 1.0f;
            zMin = m_uiSliceBounds->min[2] - boundsMargin_mm;
            zMax = m_uiSliceBounds->max[2] + boundsMargin_mm;
        }
        else
        {
            auto const bb = m_doc->computeBoundingBox();
            zMin = (bb.min.z < FLT_MAX) ? bb.min.z : 0.f;
            zMax = (bb.max.z > -FLT_MAX) ? bb.max.z : 100.f;
        }
        zMin = std::min(zMin, -1.f);
        zMax = std::max(zMax, zMin + 1.f);

        float const previousSliceHeight = m_uiSliceHeight_mm;
        if (!m_uiSliceHeightInitialized)
        {
            m_uiSliceHeight_mm = (zMin + zMax) * 0.5f;
            m_uiSliceHeightInitialized = true;
        }
        m_uiSliceHeight_mm = std::clamp(m_uiSliceHeight_mm, zMin, zMax);
        bool sliceHeightChanged = m_uiSliceHeight_mm != previousSliceHeight;

        if (ImGui::SliderFloat("Slice Position [mm]", &m_uiSliceHeight_mm, zMin, zMax))
        {
            sliceHeightChanged = true;
        }
        if (sliceHeightChanged)
        {
            m_renderWindow.setNeutralSliceHeight(m_uiSliceHeight_mm);
        }

        if (ImGui::Button("Show Events"))
        {
            m_logView.show();
        }
        ImGui::End();
    }

    void MainWindow::setup()
    {
        //ProfileFunction;
        LOG_SCOPE_DURATION_NAMED("MainWindow::setup()");
        m_initialized = true;

        // Create the GL context up-front so any GL-backed resources can be created safely
        {
            LOG_SCOPE_DURATION_NAMED("MainWindow::setup() - ensureInitialized");
            m_mainView.ensureInitialized();
        }
        applyStoredLayoutModeOverride();

        // Set up minimal UI immediately so window appears responsive
        {
            LOG_SCOPE_DURATION_NAMED("MainWindow::setup() - setLogger");
            m_welcomeScreen.setLogger(m_logger);
#ifdef __EMSCRIPTEN__
            m_welcomeScreen.hide();
            (void) syncEmbeddedExamples(getAppDir() / "examples");
            m_welcomeScreen.setExamplesDirectory(getAppDir() / "examples");
#endif
        }
        {
            LOG_SCOPE_DURATION_NAMED("MainWindow::setup() - getRecentFiles");
#ifndef __EMSCRIPTEN__
            m_welcomeScreen.setRecentFiles(getRecentFiles(100));
#endif
        }

        // Set up minimal callbacks - will be replaced after compute init completes
        m_mainView.clearViewCallback();
        m_renderCallback = [&]() { pollComputeInit(); };
        m_mainView.setRenderCallback(m_renderCallback);
        m_mainView.addViewCallBack([&]() { render(); });
        m_mainView.setFileDropCallback(
          [this](std::filesystem::path const & path, ImVec2 screenPos)
          { handleFileDrop(path, screenPos); });

        // Start asynchronous initialization of the selected backend.
        startAsyncComputeInit();
    }

    void MainWindow::startAsyncComputeInit()
    {
        LOG_SCOPE_DURATION_NAMED("MainWindow::startAsyncComputeInit()");

        if (m_computeInitState != ComputeInitState::NotStarted)
        {
            return; // Already started or completed
        }

        m_computeAvailable = false;
        auto const configuredBackend = getExplicitlyConfiguredBackend();
    #if defined(GLADIUS_ENABLE_OPENCL)
        constexpr auto defaultBackend = compute::ComputeBackendKind::OpenCL;
    #else
        constexpr auto defaultBackend = compute::ComputeBackendKind::WebGPU;
    #endif
        auto const preferredBackend = configuredBackend.value_or(
          m_configManager != nullptr ? compute::getConfiguredComputeBackend(*m_configManager)
                                     : defaultBackend);
        m_computeBackendAttemptOrder = compute::getComputeBackendAttemptOrder(preferredBackend);
        m_computeBackendAttemptIndex = 0;
        m_computeBackendInitializationErrors.clear();
        m_computeBackendAtStartup = m_computeBackendAttemptOrder.empty()
                                      ? std::optional<compute::ComputeBackendKind>{preferredBackend}
                                      : std::optional<compute::ComputeBackendKind>{
                                          m_computeBackendAttemptOrder.front()};

        if (configuredBackend.has_value() && !compute::isComputeBackendBuilt(*configuredBackend) &&
            !m_computeBackendAttemptOrder.empty() && m_logger)
        {
            m_logger->addEvent(
              {fmt::format("Configured compute backend '{}' is not built; trying '{}' instead",
                           compute::toString(*configuredBackend),
                           compute::toString(m_computeBackendAttemptOrder.front())),
               events::Severity::Warning});
        }

        startNextComputeBackendAttempt();
    }

    void MainWindow::startNextComputeBackendAttempt()
    {
        if (m_computeBackendAttemptIndex >= m_computeBackendAttemptOrder.size())
        {
            m_computeInitState = ComputeInitState::Finalized;
            auto const errorMessage = m_computeBackendInitializationErrors.empty()
                                        ? "No supported compute backend is available in this build."
                                        : "No compute backend could be initialized:\n" +
                                            m_computeBackendInitializationErrors;
            setComputeUnavailable(errorMessage, true);
            m_welcomeScreen.hide();
            if (m_logger)
            {
                m_logger->addEvent({m_computeErrorMessage, events::Severity::Warning});
            }
#ifdef __EMSCRIPTEN__
            // Keep the browser status visible when no backend can initialize.
            EM_ASM({
                var status = document.getElementById('gladius-status');
                if (status)
                {
                    status.textContent = 'Compute backend unavailable';
                    status.dataset.ready = 'false';
                }
                var canvas = document.getElementById('gladius-canvas');
                if (canvas) canvas.style.display = 'none';
            });
#endif
            if (m_onComputeReadyCallback)
            {
                m_onComputeReadyCallback();
            }
            return;
        }

        auto const backend = m_computeBackendAttemptOrder[m_computeBackendAttemptIndex++];
        m_computeInitState = ComputeInitState::InProgress;
        if (m_logger)
        {
            m_logger->addEvent(
              {fmt::format("Initializing {} compute backend", compute::toString(backend)),
               events::Severity::Info});
        }

        if (backend == compute::ComputeBackendKind::WebGPU)
        {
            std::unique_ptr<compute::IBackendRuntime> runtime;
            try
            {
                runtime = compute::ApplicationComputeRuntime::createWebGPU();
                if (!runtime->isAvailable())
                {
#ifdef __EMSCRIPTEN__
                    if (auto const context = runtime->getWebGPUContext();
                        context && context->isInitializing())
                    {
                        m_runtime = std::move(runtime);
                        return;
                    }
#endif
                    auto const errorMessage = runtime->getErrorMessage().empty()
                                                ? "WebGPU runtime is unavailable"
                                                : runtime->getErrorMessage();
                    throw std::runtime_error(errorMessage);
                }
            }
            catch (std::exception const & exception)
            {
                runtime.reset();
                handleComputeBackendInitializationFailure(backend, exception.what());
                return;
            }

            m_runtime = std::move(runtime);
            try
            {
                finalizeWebGPUInitialization();
            }
            catch (std::exception const & exception)
            {
                handleComputeBackendFinalizationFailure(backend, exception.what());
                return;
            }
            if (m_onComputeReadyCallback)
            {
                m_onComputeReadyCallback();
            }
            return;
        }

    #if defined(GLADIUS_ENABLE_OPENCL)
        // Phase 1: Run the slow device enumeration on a background thread
        // The GL context is NOT required for this phase
        try
        {
            m_computeInitFuture = std::async(
              std::launch::async,
              []() -> ComputeEnumResult
              {
                  ComputeEnumResult result;
                  try
                  {
                      // This is the slow part - OpenCL platform/device enumeration
                      std::ostringstream logStream;
                      auto accelerators = queryAccelerators(logStream);

                      if (accelerators.empty())
                      {
                          result.success = false;
                          result.errorMessage = "No suitable OpenCL devices found";
                          return result;
                      }

                      // Sort by performance estimation (best first)
                      std::stable_sort(std::begin(accelerators),
                                       std::end(accelerators),
                                       [](Accelerator const & lhs, Accelerator const & rhs)
                                       {
                                           return lhs.capabilities.performanceEstimation >
                                                  rhs.capabilities.performanceEstimation;
                                       });

                      result.accelerators = std::move(accelerators);
                      result.success = true;
                  }
                  catch (GladiusException const & e)
                  {
                      result.success = false;
                      result.errorMessage = e.what();
                  }
                  catch (std::exception const & e)
                  {
                      result.success = false;
                      result.errorMessage = e.what();
                  }
                  return result;
              });
        }
        catch (std::exception const & exception)
        {
            handleComputeBackendInitializationFailure(backend, exception.what());
        }
#else
        handleComputeBackendInitializationFailure(backend, "OpenCL backend is not built");
#endif
    }

    void MainWindow::handleComputeBackendInitializationFailure(
      compute::ComputeBackendKind const backend,
      std::string errorMessage)
    {
        if (errorMessage.empty())
        {
            errorMessage = "No error details were provided";
        }
        auto const failure = fmt::format("{} initialization failed: {}",
                                         compute::toString(backend),
                                         errorMessage);
        if (!m_computeBackendInitializationErrors.empty())
        {
            m_computeBackendInitializationErrors += "\n";
        }
        m_computeBackendInitializationErrors += failure;
        m_runtime.reset();

        if (m_logger)
        {
            m_logger->addEvent({failure, events::Severity::Warning});
            if (m_computeBackendAttemptIndex < m_computeBackendAttemptOrder.size())
            {
                m_logger->addEvent(
                  {fmt::format("Trying {} as the alternate compute backend",
                               compute::toString(
                                 m_computeBackendAttemptOrder[m_computeBackendAttemptIndex])),
                   events::Severity::Info});
            }
        }
        startNextComputeBackendAttempt();
    }

    void MainWindow::handleComputeBackendFinalizationFailure(
      compute::ComputeBackendKind const backend,
      std::string errorMessage)
    {
        m_computeInitState = ComputeInitState::Finalized;
        setComputeUnavailable(
          fmt::format("{} initialized, but application setup failed: {}",
                      compute::toString(backend),
                      errorMessage),
          true);
        m_welcomeScreen.hide();
        if (m_logger)
        {
            m_logger->addEvent({m_computeErrorMessage, events::Severity::Error});
        }
        if (m_onComputeReadyCallback)
        {
            m_onComputeReadyCallback();
        }
    }

    void MainWindow::finalizeWebGPUInitialization()
    {
        m_core.reset();
        m_doc = std::make_shared<Document>(m_logger);
        m_computeAvailable = true;
        m_computeErrorMessage.clear();
#if defined(GLADIUS_UI_BACKEND_WEBGPU)
        auto context = m_runtime->getWebGPUContext();
        m_mainView.setWebGPUContext(context);
        m_welcomeScreen.setWebGPUContext(context);
        m_modelEditor.setWebGPUContext(context);
#endif
        setup(nullptr, m_doc, m_logger);

        if (m_startupFile)
        {
            loadFileDeferred(*m_startupFile);
            m_startupFile.reset();
        }

        if (m_logger)
        {
            m_logger->addEvent({"WebGPU initialized successfully", events::Severity::Info});
        }
        m_computeInitState = ComputeInitState::Finalized;
    }

    void MainWindow::pollComputeInit()
    {
#ifdef __EMSCRIPTEN__
        if (m_computeInitState == ComputeInitState::InProgress && m_runtime &&
            m_runtime->getBackendKind() == compute::ComputeBackendKind::WebGPU)
        {
            // Browser adapter/device requests use AllowSpontaneous callbacks.
            // Calling Instance::ProcessEvents() here can block the browser event
            // loop before those callbacks get a chance to run.
            auto const context = m_runtime->getWebGPUContext();
            if (context && context->isInitializing())
            {
                try
                {
                    (void) context->completeDeviceInitialization();
                }
                catch (std::exception const & exception)
                {
                    handleComputeBackendInitializationFailure(
                      compute::ComputeBackendKind::WebGPU, exception.what());
                    return;
                }
            }
            bool const runtimeAvailable = m_runtime->isAvailable();
            if (runtimeAvailable)
            {
                try
                {
                    finalizeWebGPUInitialization();
                }
                catch (std::exception const & exception)
                {
                    handleComputeBackendFinalizationFailure(
                      compute::ComputeBackendKind::WebGPU, exception.what());
                    return;
                }
                if (m_onComputeReadyCallback)
                {
                    m_onComputeReadyCallback();
                }
            }
            else
            {
                bool const contextInitializing = context && context->isInitializing();
                if (!contextInitializing)
                {
                    auto errorMessage = m_runtime->getErrorMessage();
                    if (errorMessage.empty())
                    {
                        errorMessage = "WebGPU initialization failed";
                    }
                    handleComputeBackendInitializationFailure(
                      compute::ComputeBackendKind::WebGPU, std::move(errorMessage));
                }
            }
            return;
        }
#endif
#if !defined(GLADIUS_ENABLE_OPENCL)
        return;
#else
        if (m_computeInitState != ComputeInitState::InProgress)
        {
            return;
        }

        // Check if future is ready (non-blocking)
        if (!m_computeInitFuture.valid())
        {
            return;
        }

        if (m_computeInitFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
        {
            return; // Still in progress
        }

        // Future is ready - get the result and finalize on the main thread.
        m_computeInitState = ComputeInitState::Completed;

        ComputeEnumResult result;
        try
        {
            result = m_computeInitFuture.get();
        }
        catch (std::exception const & exception)
        {
            handleComputeBackendInitializationFailure(
              compute::ComputeBackendKind::OpenCL, exception.what());
            return;
        }

        if (!result.success || result.accelerators.empty())
        {
            auto const errorMessage = result.errorMessage.empty()
                                        ? "No suitable OpenCL devices found"
                                        : result.errorMessage;
            handleComputeBackendInitializationFailure(
              compute::ComputeBackendKind::OpenCL, errorMessage);
            return;
        }

        std::shared_ptr<ComputeCore> candidateCore;
        std::unique_ptr<compute::IBackendRuntime> candidateRuntime;
        try
        {
            // Phase 2: Create the OpenCL context on the main thread (GL context is current).
            auto const & selectedAccelerator = result.accelerators.front();
            auto context = std::make_shared<ComputeContext>(
              EnableGLOutput::enabled, selectedAccelerator);
            context->setLogger(m_logger);
            context->setDebugOutputEnabled(m_openclDebugEnabled);
            gladius::setGlobalLogger(m_logger);

            if (!context->isValid())
            {
                throw OpenCLContextCreationError("Context invalid after initialization");
            }

            candidateCore = std::make_shared<ComputeCore>(
              context, RequiredCapabilities::OpenGLInterop, m_logger);
            candidateRuntime = compute::ApplicationComputeRuntime::createOpenCL(candidateCore);
            if (!candidateRuntime->isAvailable())
            {
                auto const errorMessage = candidateRuntime->getErrorMessage().empty()
                                            ? "OpenCL runtime is unavailable"
                                            : candidateRuntime->getErrorMessage();
                throw std::runtime_error(errorMessage);
            }
        }
        catch (std::exception const & exception)
        {
            candidateRuntime = nullptr;
            candidateCore = nullptr;
            handleComputeBackendInitializationFailure(
              compute::ComputeBackendKind::OpenCL, exception.what());
            return;
        }

        m_core = std::move(candidateCore);
        m_runtime = std::move(candidateRuntime);
        try
        {
            m_doc = std::make_shared<Document>(m_core);
            m_computeAvailable = true;
            m_computeErrorMessage.clear();

            if (m_configManager)
            {
                loadRenderSettings();
            }

            setup(m_core, m_doc, m_logger);

            if (m_startupFile)
            {
                loadFileDeferred(*m_startupFile);
                m_startupFile.reset();
            }

            if (m_logger)
            {
                m_logger->addEvent({"OpenCL initialized successfully", events::Severity::Info});
            }
        }
        catch (std::exception const & exception)
        {
            handleComputeBackendFinalizationFailure(
              compute::ComputeBackendKind::OpenCL, exception.what());
            return;
        }

        m_computeInitState = ComputeInitState::Finalized;

        if (m_onComputeReadyCallback)
        {
            m_onComputeReadyCallback();
        }
#endif
    }

    void MainWindow::setupHeadless(events::SharedLogger logger)
    {
        ProfileFunction;
        // Only run once
        if (m_initialized && m_doc && (m_core || m_runtime))
        {
            return;
        }

        m_logger = std::move(logger);
        m_initialized = true;
        m_computeAvailable = false;
        auto const configuredBackend = getExplicitlyConfiguredBackend();
#if defined(GLADIUS_ENABLE_OPENCL)
        constexpr auto defaultBackend = compute::ComputeBackendKind::OpenCL;
#else
        constexpr auto defaultBackend = compute::ComputeBackendKind::WebGPU;
#endif
        auto const preferredBackend = configuredBackend.value_or(
          m_configManager != nullptr ? compute::getConfiguredComputeBackend(*m_configManager)
                                     : defaultBackend);
        m_computeBackendAttemptOrder = compute::getComputeBackendAttemptOrder(preferredBackend);
        m_computeBackendAttemptIndex = 0;
        m_computeBackendInitializationErrors.clear();
        m_computeBackendAtStartup = m_computeBackendAttemptOrder.empty()
                                      ? std::optional<compute::ComputeBackendKind>{preferredBackend}
                                      : std::optional<compute::ComputeBackendKind>{
                                          m_computeBackendAttemptOrder.front()};

        if (configuredBackend.has_value() && !compute::isComputeBackendBuilt(*configuredBackend) &&
            !m_computeBackendAttemptOrder.empty() && m_logger)
        {
            m_logger->addEvent(
              {fmt::format("Configured compute backend '{}' is not built; trying '{}' instead",
                           compute::toString(*configuredBackend),
                           compute::toString(m_computeBackendAttemptOrder.front())),
               events::Severity::Warning});
        }

        for (std::size_t index = 0; index < m_computeBackendAttemptOrder.size(); ++index)
        {
            auto const backend = m_computeBackendAttemptOrder[index];
            m_computeBackendAttemptIndex = index + 1;
            if (m_logger)
            {
                m_logger->addEvent(
                  {fmt::format("Initializing {} headless compute backend",
                               compute::toString(backend)),
                   events::Severity::Info});
            }

            try
            {
                if (backend == compute::ComputeBackendKind::WebGPU)
                {
                    auto runtime = compute::ApplicationComputeRuntime::createWebGPU();
                    if (!runtime->isAvailable())
                    {
                        auto const errorMessage = runtime->getErrorMessage().empty()
                                                    ? "WebGPU runtime is unavailable"
                                                    : runtime->getErrorMessage();
                        throw std::runtime_error(errorMessage);
                    }
                    m_core.reset();
                    m_runtime = std::move(runtime);
                    m_doc = std::make_shared<Document>(m_logger);
                }
                else
                {
#if defined(GLADIUS_ENABLE_OPENCL)
                    // Headless OpenCL does not require GL interop.
                    auto context = std::make_shared<ComputeContext>(EnableGLOutput::disabled);
                    context->setLogger(m_logger);
                    gladius::setGlobalLogger(m_logger);
                    context->setDebugOutputEnabled(m_openclDebugEnabled);
                    if (!context->isValid())
                    {
                        throw OpenCLContextCreationError(
                          "Context invalid after initialization (headless)");
                    }

                    m_core = std::make_shared<ComputeCore>(
                      context, RequiredCapabilities::ComputeOnly, m_logger);
                    m_runtime = compute::ApplicationComputeRuntime::createOpenCL(m_core);
                    if (!m_runtime->isAvailable())
                    {
                        auto const errorMessage = m_runtime->getErrorMessage().empty()
                                                    ? "OpenCL runtime is unavailable"
                                                    : m_runtime->getErrorMessage();
                        throw std::runtime_error(errorMessage);
                    }
                    m_doc = std::make_shared<Document>(m_core);
#else
                    throw std::runtime_error("OpenCL backend is not built");
#endif
                }

                m_doc->setBackendRuntime(m_runtime.get());
                m_doc->setUiMode(false);
                m_computeAvailable = true;
                m_computeErrorMessage.clear();
                return;
            }
            catch (GladiusException const & exception)
            {
                auto const failure = fmt::format("{} headless initialization failed: {}",
                                                 compute::toString(backend),
                                                 exception.what());
                if (!m_computeBackendInitializationErrors.empty())
                {
                    m_computeBackendInitializationErrors += "\n";
                }
                m_computeBackendInitializationErrors += failure;
                m_doc.reset();
                m_runtime.reset();
                m_core.reset();
                if (m_logger)
                {
                    m_logger->addEvent({failure, events::Severity::Warning});
                }
            }
            catch (std::exception const & exception)
            {
                auto const failure = fmt::format("{} headless initialization failed: {}",
                                                 compute::toString(backend),
                                                 exception.what());
                if (!m_computeBackendInitializationErrors.empty())
                {
                    m_computeBackendInitializationErrors += "\n";
                }
                m_computeBackendInitializationErrors += failure;
                m_doc.reset();
                m_runtime.reset();
                m_core.reset();
                if (m_logger)
                {
                    m_logger->addEvent({failure, events::Severity::Warning});
                }
            }
        }

        auto const errorMessage = m_computeBackendInitializationErrors.empty()
                                    ? "No supported compute backend is available in this build."
                                    : "No compute backend could be initialized:\n" +
                                        m_computeBackendInitializationErrors;
        setComputeUnavailable(errorMessage, false);
        if (m_logger)
        {
            m_logger->addEvent({m_computeErrorMessage, events::Severity::Warning});
        }
    }

    bool MainWindow::isWebGPUBackendRequested() const
    {
        return m_computeBackendAtStartup.has_value() &&
               *m_computeBackendAtStartup == compute::ComputeBackendKind::WebGPU;
    }

    std::optional<compute::ComputeBackendKind> MainWindow::getExplicitlyConfiguredBackend() const
    {
        if (m_computeBackendOverride.has_value())
        {
            return m_computeBackendOverride;
        }
        if (m_configManager == nullptr)
        {
            return std::nullopt;
        }

        return compute::getConfiguredComputeBackendPreference(*m_configManager);
    }

    void MainWindow::setComputeUnavailable(std::string errorMessage, bool showModal)
    {
        m_computeAvailable = false;
        m_computeErrorMessage = std::move(errorMessage);
        m_showComputeErrorModal = showModal;
    }

    void MainWindow::render()
    {
        ProfileFunction;
        m_uiScale = ImGui::GetIO().FontGlobalScale * 2.0f;

        // The preview derives its realtime default from the surface, so it has to know early.
        m_renderWindow.setCompactSurface(m_mainView.getSurfaceProfile() ==
                                         ui::SurfaceProfile::Compact);

        pollNativeSave();

        // Poll for async compute initialization completion
        pollComputeInit();

    #ifdef __EMSCRIPTEN__
        pollBrowserFileDrop();
    #endif

        // Detect completion of async file load and refresh editors to the new Assembly.
        // (MainWindow::open() starts the async load; we defer resetEditorState() until loading finishes.)
        if (m_computeAvailable && m_doc)
        {
            bool const loadingNow = m_doc->isLoadingInProgress();
            if (loadingNow)
            {
                m_mainView.startAnimationMode();
            }
            if (m_asyncLoadState != AsyncLoadState::Idle && !loadingNow)
            {
                if (m_asyncLoadState == AsyncLoadState::LoadingWithReset)
                {
                    resetEditorState();
                    m_renderWindow.invalidateViewDuetoModelUpdate();
                    m_renderWindow.centerView();
                    m_agentPanels.onDocumentOpened(
                      m_currentAssemblyFileName.value_or(std::filesystem::path{}));
                }
                m_asyncLoadState = AsyncLoadState::Idle;
                // Push persisted mesh-SDF settings (method, β, etc.) into the
                // freshly loaded document. Without this the renderer would
                // ignore the saved method and silently fall back to its
                // default until the user opens the settings dialog.
                if (m_meshSdfApplyCallback)
                {
                    m_meshSdfApplyCallback();
                }
            }
        }

        // Check if welcome screen is visible first
        bool welcomeScreenVisible = m_welcomeScreen.isVisible();

        bool welcomeScreenHasbeenClosed = !welcomeScreenVisible && m_wasWelcomeScreenVisible;
        if (welcomeScreenHasbeenClosed)
        {
            m_overlayFadeoutActive = true;
            m_mainView.startAnimationMode();

            // Process any pending file open from the welcome screen
            if (auto pendingPath = m_welcomeScreen.processFileOpen())
            {
                if (fileExists(*pendingPath))
                {
                    open(*pendingPath);
                }
                else
                {
                    m_logger->addEvent(
                      {fmt::format("File not found: {}", pendingPath->string()),
                       events::Severity::Error});
                }
            }
            else if (m_asyncLoadState == AsyncLoadState::Idle &&
                     !m_asyncFileDialog.isActive()
#ifdef __EMSCRIPTEN__
                     && !m_showSaveBeforeFileOperation
#endif
            )
            {
                // Welcome screen closed without selecting a file and no other
                // operation was already started (e.g. "New Project" or "Open
                // Existing").  Load the default template so the user has a
                // blank model to work with.
#ifndef __EMSCRIPTEN__
                newModel();
#else
                if (m_createInitialModelOnWelcomeDismissal)
                {
                    newModel();
                }
#endif
            }
        }
        m_wasWelcomeScreenVisible = welcomeScreenVisible;

        // Check for keyboard shortcuts
        ImGuiIO & io = ImGui::GetIO();
        processShortcuts(ShortcutContext::Global);

        // Process gamepad input (only active when Model Editor is visible)
        if (m_modelEditor.isVisible())
        {
            m_modelEditor.processGamepadInput();

            if (m_modelEditor.consumeGamepadQuickRefRequest())
            {
                showGamepadQuickReference();
            }
        }
        // If compute is available, validate the legacy OpenCL context.
    #if defined(GLADIUS_ENABLE_OPENCL)
        if (m_computeAvailable && m_core)
        {
            // try to get the compute token
            auto computeToken = m_core->requestComputeToken();
            if (computeToken)
            {
                if (!m_core->getComputeContext()->isValid())
                {
                    m_logger->addEvent({"Reinitializing compute context", events::Severity::Info});

                    try
                    {
                        const auto context =
                          std::make_shared<ComputeContext>(EnableGLOutput::enabled);
                        context->setLogger(m_logger);
                        gladius::setGlobalLogger(m_logger);
                        context->setDebugOutputEnabled(m_openclDebugEnabled);
                        if (!context->isValid())
                        {
                            throw OpenCLContextCreationError("Context invalid after reinit");
                        }
                        m_core->setComputeContext(context);
                    }
                    catch (const std::exception & e)
                    {
                        // Switch to compute-disabled mode
                        m_computeAvailable = false;
                        m_computeErrorMessage = e.what();
                        m_logger->addEvent(
                          {std::string("Compute disabled after failure: ") + e.what(),
                           events::Severity::Error});
                    }
                }
            }
        }
#endif

        try
        {
            // If welcome screen is visible or fadeout is active, create a blocking overlay
            if (welcomeScreenVisible || (m_overlayFadeoutActive && m_overlayOpacity > 0.0f))
            {
                // Get the entire viewport size
                const ImVec2 viewportSize = ImGui::GetIO().DisplaySize;

                // Update overlay opacity if fadeout is active
                if (m_overlayFadeoutActive)
                {
                    // Reduce opacity based on frame time (smooth transition)
                    float const deltaTime = ImGui::GetIO().DeltaTime;
                    m_overlayOpacity -= deltaTime * 1.0f; // Adjust speed by changing multiplier

                    // Clamp to avoid negative values
                    if (m_overlayOpacity <= 0.0f)
                    {
                        m_overlayOpacity = 0.0f;

                        m_welcomeScreen.hide();
                        m_overlayFadeoutActive = false;
                    }

                    // Trigger animation mode to ensure continuous rendering during fadeout
                    m_mainView.startAnimationMode();
                }

                // Create a fullscreen, top-level modal overlay
                ImGui::SetNextWindowPos(ImVec2(0, 0));
                ImGui::SetNextWindowSize(viewportSize);

                // Special flags to ensure it blocks all input and stays on top
                ImGuiWindowFlags overlayFlags =
                  ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse |
                  ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus |
                  ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoNav;

                ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);

                // Begin a blocking overlay
                ImGui::Begin("##WelcomeScreenFullOverlay", nullptr, overlayFlags);

                // Draw a fully opaque rect over the entire screen
                ImDrawList * drawList = ImGui::GetWindowDrawList();
                drawList->AddRectFilled(
                  ImVec2(0, 0),
                  viewportSize,
                  ImGui::ColorConvertFloat4ToU32(ImVec4(0.0f, 0.0f, 0.0f, m_overlayOpacity)));

                ImGui::End();
                ImGui::PopStyleVar();
            }
            // Always render the docking area to preserve layout (even behind welcome screen)
            // This ensures the dock space state is maintained across welcome screen transitions
            mainWindowDockingArea();

            // Only render the normal UI if welcome screen is not visible and fadeout is complete
            if (!welcomeScreenVisible)
            {
                // If compute is not available, show a non-blocking banner in status areas
                if (m_showStyleEditor)
                {
                    ImGui::Begin("Style Editor", &m_showStyleEditor);
                    ImGui::ShowStyleEditor();
                    ImGui::End();
                }
                if (m_mainView.isViewSettingsVisible())
                {
                    renderSettingsDialog();
                }

                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                    {12.f * m_uiScale, 8.f * m_uiScale});
                bool const showMainMenu = true;
                if (showMainMenu && ImGui::BeginMainMenuBar())
                {
                    if (bigMenuItem(reinterpret_cast<const char *>(ICON_FA_BARS)))
                    {
                        m_showMainMenu = !m_showMainMenu;
                    }

                    // Compact surfaces have a single main-space slot, so every toggle swaps the
                    // window that owns it instead of toggling visibility of a shared layout.
                    bool const compact =
                      m_surfaceProfile == ui::SurfaceProfile::Compact && m_mainDockspaceID != 0;

                    if (compact)
                    {
                        auto const compactToggle = [&](char const * icon,
                                                       char const * label,
                                                       char const * windowName)
                        {
                            std::string const text = std::string(icon) + "\t" + label;
                            if (bigMenuItem(text.c_str()))
                            {
                                showCompactMainSpaceWindow(windowName);
                            }
                        };
                        compactToggle(ICON_FA_PROJECT_DIAGRAM, "Graph", "Model Editor");
                        compactToggle(ICON_FA_DESKTOP, "Preview", "Preview");
                        compactToggle(ICON_FA_MAGIC, "AI", kAgentPanelWindowName);
                        compactToggle(ICON_FA_LAYER_GROUP, "Slice", "Slice");
                    }
                    else
                    {
                        if (m_modelEditor.isVisible())
                        {
                            if (ImGui::Button(
                                  reinterpret_cast<const char *>(ICON_FA_PROJECT_DIAGRAM "\tGraph")))
                            {
                                m_modelEditor.setVisibility(false);
                            }
                        }
                        else
                        {
                            if (bigMenuItem(
                                  reinterpret_cast<const char *>(ICON_FA_PROJECT_DIAGRAM "\tGraph")))
                            {
                                m_modelEditor.setVisibility(true);
                            }
                        }

                        if (m_renderWindow.isVisible())
                        {
                            if (ImGui::Button(
                                  reinterpret_cast<const char *>(ICON_FA_DESKTOP "\tPreview")))
                            {
                                m_renderWindow.hide();
                            }
                        }
                        else
                        {
                            if (bigMenuItem(
                                  reinterpret_cast<const char *>(ICON_FA_DESKTOP "\tPreview")))
                            {
                                m_renderWindow.show();
                            }
                        }

                        if (m_agentPanels.isVisible())
                        {
                            if (ImGui::Button(
                                  reinterpret_cast<const char *>(ICON_FA_MAGIC "\tAI")))
                            {
                                m_agentPanels.setVisible(false);
                            }
                        }
                        else
                        {
                            if (bigMenuItem(
                                  reinterpret_cast<const char *>(ICON_FA_MAGIC "\tAI")))
                            {
                                m_agentPanels.setVisible(true);
                            }
                        }

                        if (m_isSlicePreviewVisible)
                        {
                            if (ImGui::Button(reinterpret_cast<const char *>(
                                  ICON_FA_LAYER_GROUP "\tSlice")))
                            {
                                m_sliceView.hide();
                            }
                        }
                        else
                        {
                            if (bigMenuItem(reinterpret_cast<const char *>(
                                  ICON_FA_LAYER_GROUP "\tSlice")))
                            {
                                m_sliceView.show();
                            }
                        }
                    }

                    // Window mode buttons: toggle fullscreen and span (if available)
                    {
                        using gladius::FullscreenMode;
                        auto mode = m_mainView.getFullscreenMode();
                        bool const isWindowed = (mode == FullscreenMode::Windowed);
                        bool const isSpanning = (mode == FullscreenMode::SpanAllSameHeight);

                        // Toggle between windowed and fullscreen (single monitor)
                        if (bigMenuItem(reinterpret_cast<const char *>(
                              isWindowed ? ICON_FA_EXPAND "" : ICON_FA_COMPRESS "")))
                        {
                            m_mainView.setFullscreenMode(isWindowed ? FullscreenMode::SingleMonitor
                                                                    : FullscreenMode::Windowed);
                        }
                        if (ImGui::IsItemHovered())
                        {
                            ImGui::SetTooltip("%s", isWindowed ? "Fullscreen" : "Windowed");
                        }

                        // Span across monitors button (only show if available)
                        if (m_mainView.isSpanModeAvailable())
                        {
                            // Use different style when span mode is active
                            if (isSpanning)
                            {
                                ImGui::PushStyleColor(ImGuiCol_Button,
                                                      ImVec4(1.0f, 0.0f, 0.0f, 0.6f));
                                ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                                      ImVec4(1.0f, 0.0f, 0.0f, 0.8f));
                                ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                                                      ImVec4(1.0f, 0.0f, 0.0f, 1.0f));
                            }

                            if (bigMenuItem(
                                  reinterpret_cast<const char *>(ICON_FA_ARROWS_ALT_H "")))
                            {
                                m_mainView.setFullscreenMode(isSpanning
                                                               ? FullscreenMode::Windowed
                                                               : FullscreenMode::SpanAllSameHeight);
                            }

                            if (isSpanning)
                            {
                                ImGui::PopStyleColor(3);
                            }

                            if (ImGui::IsItemHovered())
                            {
                                ImGui::SetTooltip(
                                  "%s", isSpanning ? "Exit Span Mode" : "Span Across Displays");
                            }
                        }
                    }

                    // Add keyboard shortcuts button
                    if (!compact &&
                        bigMenuItem(reinterpret_cast<const char *>(ICON_FA_KEYBOARD "\tShortcuts")))
                    {
                        showShortcutSettings();
                    }

                    if (m_currentAssemblyFileName)
                    {
                        if (m_fileChanged)
                        {
                            if (bigMenuItem(
                                  reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave")))
                            {
                                save();
                            }
                            ImGui::TextUnformatted(
                              fmt::format("*{}", m_currentAssemblyFileName.value().string())
                                .c_str());
                        }
                        else
                        {
                            ImGui::TextUnformatted(
                              fmt::format("{}", m_currentAssemblyFileName.value().string())
                                .c_str());
                        }
                    }

#ifdef __EMSCRIPTEN__
                    if (bigMenuItem(
                          reinterpret_cast<const char *>(ICON_FA_DOWNLOAD "\tDownload 3MF")))
                    {
                        save();
                    }
#endif

                    ImGui::EndMainMenuBar();
                }
                ImGui::PopStyleVar();

                if (m_computeAvailable)
                {
                    sliceWindow();
                    renderWindow();

                    // Render export overlay BEFORE dialogs so they appear on top
                    renderExportOverlay();

                    meshExportDialog();
#if defined(GLADIUS_ENABLE_OPENCL) || defined(GLADIUS_ENABLE_WEBGPU)
                    if (m_viewportImageExportDialog.isBusy())
                    {
                        m_mainView.startAnimationMode();
                    }
                    m_viewportImageExportDialog.render(m_doc, m_renderWindow, m_runtime.get());
#endif
                    cliExportDialog();
                }

                // Library export dialog (modal, renders independently of compute)
                m_libraryExportDialog.render();
                m_agentPanels.render();
                if (m_libraryExportDialog.wasExportCompleted())
                {
                    m_modelEditor.refreshLibraryDirectories();
                }
                if (m_libraryExportDialog.hadError())
                {
                    m_logView.show();
                }

                mainMenu();
                showExitPopUp();
                showExportInProgressWarning();
                showSaveBeforeFileOperationPopUp();
                showSaveAsOverwriteConfirmation();

                // Render library browser only when the model editor is visible.
                if (m_modelEditor.isVisible())
                {
                    ImGui::BeginDisabled(m_agentPanels.isDocumentLocked());
                    m_modelEditor.renderLibraryBrowser();
                    ImGui::EndDisabled();
                }

                if (m_shortcutSettingsDialog.isVisible())
                {
                    m_shortcutSettingsDialog.render();
                }

                if (m_meshSdfSettingsDialog.isVisible())
                {
                    m_meshSdfSettingsDialog.render();
                }

                if (m_gamepadSettingsDialog.isVisible())
                {
                    m_gamepadSettingsDialog.render();
                }

                m_gamepadQuickRef.render();
            }

            m_welcomeScreen.render();

            logViewer();
            m_about.render();
            // Camera update moved to RenderWindow::render() methods where core is guaranteed to be
            // ready m_renderWindow.updateCamera();

            // Render compute error modal ALWAYS (even when welcome screen is visible)
            // This ensures critical errors are shown immediately
            renderComputeErrorModal();

            // Process async file dialog results (must be after UI but before exception catch)
            processAsyncFileDialog();

            // Render status bar if welcome screen is not visible
            if (!welcomeScreenVisible)
            {
                renderStatusBar();
            }

            // Library browser is rendered from the main UI loop.
        }
    #if defined(GLADIUS_ENABLE_OPENCL)
        catch (OpenCLError & e)
        {
            m_logger->addEvent(
              {fmt::format("Unexpected exception: {}", e.what()), events::Severity::Error});
            m_logView.show();
        }
    #endif
        catch (std::exception & e)
        {
            m_logger->addEvent(fmt::format("Unexpected exception: {}", e.what()));
            m_logView.show();
        }

        // Update event counts for status bar (removed automatic popup)
        m_lastEventCount = m_logger->getErrorCount();
        m_lastWarningCount = m_logger->getWarningCount();
    }

    void MainWindow::processAsyncFileDialog()
    {
        auto result = m_asyncFileDialog.checkResult();
        if (!result)
        {
            return; // No result yet
        }

        auto const operation = m_asyncDialogOp;
        m_asyncDialogOp = AsyncDialogOperation::None;

        // User cancelled the dialog
        if (!result->has_value())
        {
            // If we were waiting for OpenAfterSavePrompt, reset the popup state
            if (operation == AsyncDialogOperation::OpenAfterSavePrompt)
            {
                m_showSaveBeforeFileOperation = false;
                m_pendingFileOperation = PendingFileOperation::None;
                m_pendingOpenFilename.reset();
            }
            return;
        }

        std::filesystem::path const filename = result->value();

        switch (operation)
        {
        case AsyncDialogOperation::ExportCliCurrentLayer:
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            CliWriter writer;
            writer.saveCurrentLayer(filename, *m_core);
#ifdef WIN32
            ShellExecuteW(
              nullptr, L"open", writer.getFilename().c_str(), nullptr, nullptr, SW_SHOW);
#endif
#else
            throw std::runtime_error("CLI export is unavailable for the selected backend");
#endif
            break;
        }
        case AsyncDialogOperation::ExportCliSliced:
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            auto exportPath = filename;
            exportPath.replace_extension(".cli");
            m_cliExportDialog.beginExport(exportPath, *m_core);
#else
            throw std::runtime_error("CLI export is unavailable for the selected backend");
#endif
            break;
        }
        case AsyncDialogOperation::ExportSvgCurrentLayer:
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            SvgWriter svgWriter;
            svgWriter.saveCurrentLayer(filename, *m_core);
#ifdef WIN32
            ShellExecuteW(nullptr, L"open", filename.c_str(), nullptr, nullptr, SW_SHOW);
#endif
#else
            throw std::runtime_error("SVG export is unavailable for the selected backend");
#endif
            break;
        }
        case AsyncDialogOperation::ExportVdb:
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            vdb::MeshExporter exporter;
            exporter.setQualityLevel(1);
            exporter.beginExport(filename, *m_core);
            while (exporter.advanceExport(*m_core)) {}
            exporter.finalizeExportVdb();
#else
            throw std::runtime_error("VDB export is unavailable for the selected backend");
#endif
            break;
        }
        case AsyncDialogOperation::ExportNvdb:
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            vdb::MeshExporter exporter;
            exporter.setQualityLevel(1);
            exporter.beginExport(filename, *m_core);
            while (exporter.advanceExport(*m_core)) {}
            exporter.finalizeExportNanoVdb();
#else
            throw std::runtime_error("NanoVDB export is unavailable for the selected backend");
#endif
            break;
        }
        case AsyncDialogOperation::Import:
        {
            throw std::runtime_error("Import not implemented");
        }
        case AsyncDialogOperation::Open:
        {
            open(filename);
            break;
        }
        case AsyncDialogOperation::Merge:
        {
            m_doc->merge(filename);
            break;
        }
        case AsyncDialogOperation::SaveAs:
        {
            auto savePath = filename;
            savePath.replace_extension(".3mf");
            if (fileExists(savePath))
            {
                m_pendingSaveAsPath = savePath;
                m_showSaveAsOverwriteConfirmation = true;
            }
            else
            {
                executeSaveAs(savePath);
            }
            break;
        }
        case AsyncDialogOperation::SaveCurrentFunction:
        {
            auto function = m_modelEditor.currentModel();
            if (function)
            {
                auto savePath = filename;
                savePath.replace_extension(".3mf");
                gladius::io::saveFunctionTo3mfFile(savePath, *function);
            }
            break;
        }
        case AsyncDialogOperation::ImportImageStack:
        {
            io::ImageStackCreator creator;
            auto result = creator.importDirectoryWithPadding(m_doc->get3mfModel(), filename);

            // T052: Show notification if any images were padded
            if (result.hasPaddedFiles() && m_logger)
            {
                std::string message = fmt::format(
                    "ImageStack imported with padding to {}x{}. Padded {} file(s): ",
                    result.maxWidth,
                    result.maxHeight,
                    result.paddedFiles.size());

                // List first few padded files
                size_t const maxFilesToShow = 5;
                for (size_t i = 0; i < std::min(result.paddedFiles.size(), maxFilesToShow); ++i)
                {
                    if (i > 0)
                    {
                        message += ", ";
                    }
                    message += result.paddedFiles[i];
                }
                if (result.paddedFiles.size() > maxFilesToShow)
                {
                    message += fmt::format(
                        " and {} more", result.paddedFiles.size() - maxFilesToShow);
                }

                m_logger->addEvent({message, events::Severity::Info});
            }
            break;
        }
        case AsyncDialogOperation::OpenAfterSavePrompt:
        {
            loadFileDeferred(filename);

            // Close the save-before-file-operation popup
            m_showSaveBeforeFileOperation = false;
            m_pendingFileOperation = PendingFileOperation::None;
            m_pendingOpenFilename.reset();
            break;
        }
        case AsyncDialogOperation::None:
            break;
        }
    }

    void MainWindow::refreshModel()
    {
        if (m_doc->refreshModelIfNoCompilationIsRunning())
        {
            // Clear errors and warnings from events list when compilation is successful
            m_logger->clear();

            // invalidateViewDuetoModelUpdate() already calls invalidateView() internally —
            // no separate invalidateView() needed (that would cause a redundant epoch bump).
            m_renderWindow.invalidateViewDuetoModelUpdate();
            m_modelEditor.markModelAsUpToDate();
        }
        else
        {
            // Compilation is still running — just mark dirty for visual feedback
            // without bumping the epoch (which would cancel in-flight work).
            m_renderWindow.invalidateView();
        }
    }

    void MainWindow::nodeEditor()
    {
        m_mainView.addViewCallBack(
          [&]()
          {
              if (!m_modelEditor.isVisible())
              {
                  return;
              }

              bool const docLocked = m_agentPanels.isDocumentLocked();
              // Process model editor shortcuts if visible and hovered
              if (!docLocked && m_modelEditor.isHovered())
              {
                  processShortcuts(ShortcutContext::ModelEditor);
              }

              ImGui::BeginDisabled(docLocked);
              const auto parameterModifiedByModelEditor = m_modelEditor.showAndEdit();
              ImGui::EndDisabled();
              // T047: Route parameter changes through throttle
              if (parameterModifiedByModelEditor)
              {
                  m_parameterThrottle.onParameterChanged();
              }
              m_parameterDirty = parameterModifiedByModelEditor || m_parameterDirty;
              m_dirty = m_parameterDirty || m_dirty;
              bool const modelWasModified = m_modelEditor.modelWasModified();
              bool const compileRequested = m_modelEditor.isCompileRequested();

              // updateInputsAndOutputs() and updateParameterRegistration() are called at the
              // start of refreshWorker() on the background thread. Running them here on the
              // UI thread was a redundant O(N·models) stall per structural edit. Nodes
              // self-register in create()/insert(); the lazy updateGraphAndOrderIfNeeded()
              // in visitNodes() keeps the render path consistent for the current frame.

              if (modelWasModified || parameterModifiedByModelEditor)
              {
                  markFileAsChanged();
              }

              // Refresh model when compile is explicitly requested (structural changes)
              // Instead of triggering immediately, signal a structural edit so the
              // debouncer can coalesce rapid sequential edits (e.g. paste, multi-link).
              if (compileRequested)
              {
                  m_doc->signalStructuralEdit();
                  m_parameterThrottle.reset(); // Full compile resets throttle state
                  m_contoursDirty = true;
              }
              // For parameter-only changes, m_parameterDirty is already set above.
              // updateModel() will handle it using the fast updateParameter() path
              // and call invalidateViewDueToParameterChange() which bumps the epoch.

              // Clear modified flags after signaling. The debouncer in
              // Document::dispatchStructuralUpdateIfReady() handles retry
              // when a compilation is already in-progress — the UI-side
              // flags no longer need to survive across frames.
              if (modelWasModified || parameterModifiedByModelEditor)
              {
                  m_modelEditor.markModelAsUpToDate();
              }
          });
    }

    void MainWindow::mainWindowDockingArea()
    {
        ImGuiWindowFlags window_flags =
          ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoFocusOnAppearing |
          ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
          ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoTitleBar;
#ifdef IMGUI_HAS_DOCK
        window_flags |= ImGuiWindowFlags_NoDocking;
#endif

        // Measure the menu bar height using the SAME padding as the actual menu bar in render()
        // The actual menu bar uses: ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {12.f * m_uiScale, 8.f * m_uiScale});
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {12.f * m_uiScale, 8.f * m_uiScale});
        ImGui::BeginMainMenuBar();
        float const menuBarHeight = ImGui::GetWindowHeight();
        ImGui::EndMainMenuBar();
        ImGui::PopStyleVar();

        const auto & io = ImGui::GetIO();

        ImGui::SetNextWindowBgAlpha(0.0f);
        auto constexpr silderWidth = 1;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0, 0});
        ImGui::Begin("MainWindowDockingArea", nullptr, window_flags);

        // Account for status bar height
        float const statusBarHeight = ImGui::GetFrameHeight();
        ImGui::SetWindowSize(ImVec2(io.DisplaySize.x - silderWidth,
                                    io.DisplaySize.y - menuBarHeight - statusBarHeight));

#ifdef IMGUI_HAS_DOCK
        const auto dockspaceID = ImGui::GetID("MainDockingSpace");
        m_mainDockspaceID = dockspaceID;
        ImGui::DockSpace(dockspaceID,
                         ImVec2(0.0f, 0.0f),
                         ImGuiDockNodeFlags_None |
                           ImGuiDockNodeFlags_PassthruCentralNode /*|ImGuiDockNodeFlags_NoResize*/);

        // First-run default: dock the Design Agent panel to the right edge. ImGui only stores window
        // settings for a panel the user actually had, so "no settings" means "no layout of their own".
        // A surface profile switch (rotate, resize, manual override) is a stronger signal than a
        // stored layout: the saved split belongs to a surface that no longer exists.
        ui::SurfaceProfile const profile = m_mainView.getSurfaceProfile();
        bool const profileChanged = profile != m_surfaceProfile;
        if (profileChanged)
        {
            clearStoredLayout(dockspaceID, {kAgentPanelWindowName});
            m_surfaceProfile = profile;
            m_defaultAgentPanelLayoutApplied = false;
            if (profile == ui::SurfaceProfile::Desktop)
            {
                // The compact layout hid the panels that compete for the main space; bring back
                // the ones that were visible so the desktop layout is complete again.
                restorePanelsHiddenForCompact();
            }
        }

        if (!m_defaultAgentPanelLayoutApplied &&
            ImGui::FindWindowSettingsByID(ImHashStr(kAgentPanelWindowName)) == nullptr)
        {
            applyLayoutForProfile(dockspaceID, profile);
            m_defaultAgentPanelLayoutApplied = true;

            // On a phone the panel owns the main space, so the panels that compete for it start
            // hidden; the top bar toggles bring them back one at a time. Remember which of them
            // were visible so the return to Desktop can restore them.
            if (profile == ui::SurfaceProfile::Compact)
            {
                m_compactHiddenPanels.capture(m_modelEditor.isVisible(),
                                              m_sliceView.isVisible(),
                                              m_renderWindow.isVisible());
                m_modelEditor.setVisibility(false);
                m_sliceView.hide();
                m_isSlicePreviewVisible = false;
                m_renderWindow.hide();
                m_agentPanels.setVisible(true);
            }
        }
#endif
        ImGui::SetWindowPos("MainWindowDockingArea", {0, menuBarHeight}, ImGuiCond_Always);
        ImGui::End();
        ImGui::PopStyleVar();
    }

    void MainWindow::applyStoredLayoutModeOverride()
    {
        if (!m_configManager)
        {
            return;
        }

        auto const stored =
          m_configManager->getValue<std::string>("ui", "layoutMode", "auto");
        m_mainView.setStoredLayoutModeOverride(ui::layoutModeOverrideFromString(stored));
    }

    void MainWindow::renderLayoutModeSelector()
    {
        if (!m_configManager)
        {
            ImGui::TextDisabled("Layout mode settings are unavailable.");
            return;
        }

        ui::LayoutModeOverride const current = m_mainView.getLayoutModeOverride();
        int currentIdx = static_cast<int>(current);
        char const * const names[] = {"Auto", "Desktop", "Compact"};
        ImGui::TextDisabled("Auto picks the compact layout on phones and small windows.");
        if (ImGui::Combo("Layout mode", &currentIdx, names, IM_ARRAYSIZE(names)))
        {
            auto const mode = static_cast<ui::LayoutModeOverride>(currentIdx);
            m_mainView.setLayoutModeOverride(mode);
            m_configManager->setValue<std::string>(
              "ui", "layoutMode", ui::layoutModeOverrideToString(mode));
            m_configManager->save();
        }
    }

    void MainWindow::resetWindowLayout()
    {
        // Loading the bundled default layout re-applies it to the live windows, so the reset
        // takes effect immediately instead of only on the next start.
        try
        {
            auto const resources = cmrc::gladius_resources::get_filesystem();
            if (resources.exists("src/imgui.ini"))
            {
                auto const defaultLayout = resources.open("src/imgui.ini");
                ImGui::LoadIniSettingsFromMemory(defaultLayout.begin(), defaultLayout.size());
            }
        }
        catch (const std::exception & ex)
        {
            std::cerr << "Warning: Failed to load the default window layout: " << ex.what() << "\n";
        }

        // Let the next frame re-apply the profile's default dock layout on top of the bundled
        // tree: the shipped layout may predate panels added after it was recorded (e.g. the
        // Design Agent), and the bundled tree alone carries no dock reference for them.
        m_defaultAgentPanelLayoutApplied = false;

        // The reset also brings back panels the compact layout hid, so the desktop layout is
        // complete again instead of leaving them hidden.
        restorePanelsHiddenForCompact();

        // Write the reset layout to disk right away so a crash or browser close cannot lose it.
        m_mainView.storeWindowSettings();

        if (m_logger)
        {
            m_logger->addEvent({"Window layout reset to defaults", events::Severity::Info});
        }
    }

    void MainWindow::restorePanelsHiddenForCompact()
    {
        if (!m_compactHiddenPanels.any())
        {
            return;
        }

        if (m_compactHiddenPanels.restoreModelEditor)
        {
            m_modelEditor.setVisibility(true);
        }
        if (m_compactHiddenPanels.restoreSlice)
        {
            m_sliceView.show();
        }
        if (m_compactHiddenPanels.restorePreview)
        {
            m_renderWindow.show();
        }

        m_compactHiddenPanels.clear();
    }

    void MainWindow::showCompactMainSpaceWindow(char const * windowName)
    {
        if (windowName == nullptr || m_mainDockspaceID == 0)
        {
            return;
        }

        // Exactly one window may own the main space on a phone, so the others are hidden rather
        // than resized into a leftover sliver of the dock tree.
        bool const showAgent = std::string_view(windowName) == kAgentPanelWindowName;
        bool const showPreview = std::string_view(windowName) == "Preview";
        bool const showGraph = std::string_view(windowName) == "Model Editor";
        bool const showSlice = std::string_view(windowName) == "Slice";

        m_agentPanels.setVisible(showAgent);
        showPreview ? m_renderWindow.show() : m_renderWindow.hide();
        m_modelEditor.setVisibility(showGraph);
        showSlice ? m_sliceView.show() : m_sliceView.hide();
        if (!showSlice)
        {
            m_isSlicePreviewVisible = false;
        }

        showWindowInMainSpace(m_mainDockspaceID,
                              windowName,
                              {kAgentPanelWindowName, "Preview", "Model Editor", "Slice"});
    }

    void MainWindow::newModel()
    {
#ifdef __EMSCRIPTEN__
        m_createInitialModelOnWelcomeDismissal = false;
#endif
        if (!m_computeAvailable || !m_doc)
        {
            if (m_logger)
            {
                m_logger->addEvent({"New model is unavailable: compute/renderer disabled",
                                    events::Severity::Warning});
            }
            return;
        }
        // Don't allow new model while loading or agent work is in progress
        if (m_doc->isLoadingInProgress() || m_agentPanels.isDocumentLocked())
        {
            return;
        }
        if (m_fileChanged)
        {
            m_pendingFileOperation = PendingFileOperation::NewModel;
            m_pendingOpenFilename.reset();
            m_showSaveBeforeFileOperation = true;
            return;
        }

        // Cancel all in-flight async GPU work before loading (same reason as loadFileDeferred).
        m_renderWindow.cancelAllAsyncWork();

        // Defer editor reset until the async load inside newFromTemplate() completes.
        // (Same deferred pattern used by loadFileDeferred().)
        m_modelFileName.clear();
        m_currentAssemblyFileName.reset();
    m_asyncLoadState = AsyncLoadState::LoadingWithReset;
    m_doc->newFromTemplate();
    m_agentPanels.onNewDocument();
    }

    void MainWindow::renderWindow()
    {
        if (!m_computeAvailable)
        {
            return; // skip rendering UI when compute is disabled
        }

        m_renderWindow.renderWindow();
        m_modelEditor.setPickHighlights(m_renderWindow.isVisible()
                                          ? m_renderWindow.getPickComment().highlights()
                                          : std::span<nodes::PickContribution const>{});
        m_modelEditor.setSurfaceProbe(m_renderWindow.isVisible()
                                        ? m_renderWindow.getPickComment().getProbe() : nullptr);

        // Process render window shortcuts after rendering so current-frame hover/focus state is
        // available. This lets mouse-wheel zoom work as soon as the cursor is over the preview.
        if (m_renderWindow.isVisible() && m_renderWindow.isHovered() &&
            !m_renderWindow.isNeutralBackendActive())
        {
            processShortcuts(ShortcutContext::RenderWindow);
        }
    }

    void MainWindow::mainMenu()
    {
        if (!m_showMainMenu)
        {
            return;
        }

        // NoDecoration would also drop the scrollbar, which hides the bottom entries of the list on
        // a short screen. Keep the decoration off by name and leave the scrollbar available instead.
        ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav;
#ifdef IMGUI_HAS_DOCK
        window_flags |= ImGuiWindowFlags_NoDocking;
#endif
        ImGui::BeginMainMenuBar();
        const auto menuBarHeight = ImGui::GetWindowHeight();
        ImGui::EndMainMenuBar();
        auto & io = ImGui::GetIO();
        auto const menuWidth = std::min(400.f * m_uiScale, io.DisplaySize.x);
        auto closeMenu = [&]()
        {
            m_showMainMenu = false;
            m_mainMenuPosX = -menuWidth;
        };

        ImGui::SetNextWindowBgAlpha(0.95f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4{0.0f, 0.0f, 0.0f, 1.0f});
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {20 * m_uiScale, 20 * m_uiScale});

        ImGui::Begin("Menu", &m_showMainMenu, window_flags);

        ImGui::SetWindowSize(ImVec2(menuWidth, io.DisplaySize.y - menuBarHeight));

        // Check if export or file loading is in progress - disable model-modifying operations
        bool const exportInProgress = m_exportState.isExportInProgress();
        bool const loadingInProgress = m_doc && m_doc->isLoadingInProgress();
        bool const operationInProgress = exportInProgress || loadingInProgress;

        if (loadingInProgress)
        {
            ImGui::TextColored(ImVec4{0.2F, 0.6F, 1.0F, 1.0F},
                               ICON_FA_HOURGLASS_HALF " Loading file...");
            ImGui::Separator();
        }
        else if (exportInProgress)
        {
            ImGui::TextColored(ImVec4{1.0F, 0.6F, 0.2F, 1.0F},
                               ICON_FA_HOURGLASS_HALF " Export in progress...");
            ImGui::Separator();
        }

        ImGui::BeginDisabled(operationInProgress);
        if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_FILE "\tNew")))
        {
            closeMenu();
            newModel();
        }
        if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_FOLDER_OPEN "\tOpen")))
        {
            closeMenu();
            open();
        }

        if (m_showAuthoringTools)
        {
            if (ImGui::MenuItem(
                  reinterpret_cast<const char *>(ICON_FA_FOLDER_OPEN "\tImport functions")))
            {
                closeMenu();
                merge();
            }

            if (ImGui::MenuItem(
                  reinterpret_cast<const char *>(ICON_FA_FOLDER_OPEN "\tImport Image Stack")))
            {
                closeMenu();
                importImageStack();
            }
#ifdef __EMSCRIPTEN__
            if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_DOWNLOAD
                                                               "\tDownload 3MF")))
            {
                closeMenu();
                save();
            }
#else
            if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave As")))
            {
                closeMenu();
                saveAs();
            }
#endif

            if (ImGui::MenuItem(
                  reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave Current Function As")))
            {
                closeMenu();
                saveCurrentFunction();
            }

            if (ImGui::MenuItem(
                  reinterpret_cast<const char *>(ICON_FA_BOOK "\tExport to Library...")))
            {
                closeMenu();
                m_libraryExportDialog.open(m_doc, getUserLibraryDir());
            }

            if (m_currentAssemblyFileName)
            {
                if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave")))
                {
                    closeMenu();
                    save();
                }
            }
        }
        ImGui::EndDisabled(); // End export lock for file operations

        if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_HOME "\tHome")))
        {
            closeMenu();
            showWelcomeScreen();
        }
        if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_MAGIC "\tDesign Agent"),
                            nullptr,
                            m_agentPanels.isVisible()))
        {
            closeMenu();
            m_agentPanels.toggleVisible();
        }

        // Disable export menu items if an asynchronous file dialog is active.
        bool dialogActive = m_asyncFileDialog.isActive();

    #if defined(GLADIUS_ENABLE_OPENCL) || defined(GLADIUS_ENABLE_WEBGPU)
        dialogActive = dialogActive || m_meshExporterDialog.isVisible() ||
                       m_viewportImageExportDialog.isVisible();
    #endif

    #if defined(GLADIUS_ENABLE_OPENCL)
        bool const openCLSelected =
          m_runtime && m_runtime->getBackendKind() == compute::ComputeBackendKind::OpenCL;
    #else
        bool const openCLSelected = false;
    #endif
    #if defined(GLADIUS_ENABLE_WEBGPU)
        bool const webGPUSelected =
          m_runtime && m_runtime->getBackendKind() == compute::ComputeBackendKind::WebGPU;
    #else
        bool const webGPUSelected = false;
    #endif

        #if defined(GLADIUS_ENABLE_OPENCL)
        if (openCLSelected)
        {
            ImGui::Separator();
            ImGui::TextUnformatted("Export");
        }

        if (m_computeAvailable && openCLSelected)
        {
            ImGui::BeginDisabled(dialogActive);
            if (ImGui::MenuItem(reinterpret_cast<const char *>("\t" ICON_FA_MINUS
                                                               "\tExport current layer as CLI")))
            {
                closeMenu();
                m_asyncDialogOp = AsyncDialogOperation::ExportCliCurrentLayer;
                m_asyncFileDialog.saveFile({"*.cli"});
            }

            if (ImGui::MenuItem(reinterpret_cast<const char *>("\t" ICON_FA_ALIGN_JUSTIFY
                                                               "\tSliced Geometry as CLI")))
            {
                closeMenu();
                m_asyncDialogOp = AsyncDialogOperation::ExportCliSliced;
                std::filesystem::path defaultPath = "part.cli";
                if (m_currentAssemblyFileName.has_value())
                {
                    defaultPath = m_currentAssemblyFileName.value();
                    defaultPath.replace_extension("cli");
                }
                m_asyncFileDialog.saveFile({"*.cli"}, defaultPath);
            }

            if (ImGui::MenuItem(reinterpret_cast<const char *>("\t" ICON_FA_MINUS
                                                               "\tExport current layer as SVG")))
            {
                closeMenu();
                m_asyncDialogOp = AsyncDialogOperation::ExportSvgCurrentLayer;
                m_asyncFileDialog.saveFile({"*.svg"});
            }

            if (ImGui::MenuItem(reinterpret_cast<const char *>("\t" ICON_FA_FILE_CODE "\tOpenVDB")))
            {
                closeMenu();
                m_asyncDialogOp = AsyncDialogOperation::ExportVdb;
                m_asyncFileDialog.saveFile({"*.vdb"});
            }

            if (ImGui::MenuItem(reinterpret_cast<const char *>("\t" ICON_FA_FILE_CODE "\tNanoVDB")))
            {
                closeMenu();
                m_asyncDialogOp = AsyncDialogOperation::ExportNvdb;
                m_asyncFileDialog.saveFile({"*.nvdb"});
            }

            ImGui::EndDisabled();
        }
    #endif

        if (openCLSelected || webGPUSelected)
        {
            if (!openCLSelected)
            {
                ImGui::Separator();
                ImGui::TextUnformatted("Export");
            }

            ImGui::BeginDisabled(!m_computeAvailable || !m_doc || loadingInProgress ||
                                 dialogActive || m_exportState.isExportInProgress());
            if (ImGui::MenuItem(
                  reinterpret_cast<const char *>("\t" ICON_FA_FILE_CODE "\tMesh Export...")))
            {
                closeMenu();
                std::filesystem::path suggestedFilename = "part.model.3mf";
                if (m_currentAssemblyFileName.has_value())
                {
                    auto const sourceFilename = m_currentAssemblyFileName.value();
                    auto stem = sourceFilename.stem();
                    while (stem.extension() == ".implicit" || stem.extension() == ".model")
                    {
                        stem = stem.stem();
                    }
                    suggestedFilename =
                      sourceFilename.parent_path() / (stem.string() + ".model.3mf");
                }
                m_meshExporterDialog.show(std::move(suggestedFilename));
            }
            if (ImGui::MenuItem("Viewport Image..."))
            {
                closeMenu();
                m_viewportImageExportDialog.show("viewport.png");
            }
            ImGui::EndDisabled();
        }

        if (!m_computeAvailable || !m_runtime)
        {
            ImGui::Separator();
            ImGui::TextDisabled("Export is unavailable: the selected compute backend is not ready.");
        }

        ImGui::Separator();

        // Add Library Browser menu item
        if (ImGui::MenuItem(
              reinterpret_cast<const char *>(ICON_FA_FOLDER_OPEN "\tLibrary Browser")))
        {
            closeMenu();
            if (!m_modelEditor.isVisible())
            {
                m_modelEditor.setVisibility(true);
            }
            m_modelEditor.setLibraryRootDirectory(getUserLibraryDir());
            m_modelEditor.setLibraryVisibility(true);
            m_isLibraryBrowserVisible = true;
        }

        if (m_showSettings)
        {
            if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_COG "\tSettings")))
            {
                closeMenu();
                m_mainView.setViewSettingsVisible(true);
            }

            if (ImGui::MenuItem(
                  reinterpret_cast<const char *>(ICON_FA_KEYBOARD "\tKeyboard Shortcuts")))
            {
                closeMenu();
                showShortcutSettings();
            }

            ImGui::Separator();

            if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_GAMEPAD "\tGamepad Bindings...")))
            {
                closeMenu();
                showGamepadSettings();
            }

            if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_QUESTION_CIRCLE "\tGamepad Quick Reference")))
            {
                closeMenu();
                showGamepadQuickReference();
            }

            {
                bool const gpConnected = GamepadState::instance().isAnyConnected();
                ImGui::TextDisabled("%s", gpConnected ? "\xe2\x97\x8f Gamepad connected" : "\xe2\x97\x8b No gamepad");
            }

            ImGui::Separator();
            if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_CUBE "\tMesh SDF Settings")))
            {
                closeMenu();
                showMeshSdfSettings();
            }

            if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_LIST "\tShow Log")))
            {
                closeMenu();
                m_logView.show();
            }
        }

        if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_QUESTION "\tAbout Gladius")))
        {
            closeMenu();
            m_about.show();
        }

        ImGui::Separator();
        if (ImGui::MenuItem(reinterpret_cast<const char *>(ICON_FA_POWER_OFF "\tExit")))
        {
            closeMenu();
            close();
        }

        // Hide the drawer when something outside of it is clicked. Neither a focus nor a hover test
        // works here: the hamburger lives in the main menu bar, so that bar - never the drawer - is
        // the focused window, and the drawer is repositioned every frame, which leaves hover stale on
        // the web build. Hit testing the rects we already know is both cheap and reliable.
        bool const clicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
        ImVec2 const clickPos = ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Left];
        bool const clickInMenuBar = clickPos.y < menuBarHeight;
        bool const clickInDrawer =
          clickPos.x >= m_mainMenuPosX && clickPos.x <= m_mainMenuPosX + menuWidth &&
          clickPos.y >= menuBarHeight;
        if (clicked && !clickInMenuBar && !clickInDrawer)
        {
            closeMenu();
        }

        ImGui::End();

        ImGui::PopStyleVar();
        ImGui::PopStyleColor();

        // Animation
        const auto deltaTime = ImGui::GetIO().DeltaTime;
        m_mainMenuPosX -= m_mainMenuPosX * 20.f * deltaTime;
        m_mainMenuPosX = std::min(m_mainMenuPosX, 0.f);
        if (m_mainMenuPosX < -0.5f)
        {
            m_mainView.startAnimationMode();
        }
        else
        {
            m_mainMenuPosX = 0.f;
        }
        const auto window_pos = ImVec2(m_mainMenuPosX, menuBarHeight);
        ImGui::SetWindowPos("Menu", window_pos, ImGuiCond_Always);
    }

    void MainWindow::sliceWindow()
    {
#if !defined(GLADIUS_ENABLE_OPENCL)
        if (!m_doc)
        {
            m_isSlicePreviewVisible = false;
            return;
        }
        m_sliceView.setModelBounds(m_renderWindow.getCurrentModelBounds());
        m_isSlicePreviewVisible = m_sliceView.render(*m_doc, m_mainView);

        // Process slice window shortcuts if visible and hovered
        if (m_isSlicePreviewVisible && m_sliceView.isHovered())
        {
            processShortcuts(ShortcutContext::SlicePreview);
        }
#else
        updateContours();
        if (!m_core)
        {
            // WebGPU backend active in an OpenCL-enabled build: no ComputeCore exists.
            if (!m_doc)
            {
                m_isSlicePreviewVisible = false;
                return;
            }
            m_sliceView.setModelBounds(m_renderWindow.getCurrentModelBounds());
            m_isSlicePreviewVisible = m_sliceView.render(*m_doc, m_mainView);
        }
        else
        {
            m_isSlicePreviewVisible = m_sliceView.render(*m_core, m_mainView);
        }

        // Process slice window shortcuts if visible and hovered
        if (m_isSlicePreviewVisible && m_sliceView.isHovered())
        {
            processShortcuts(ShortcutContext::SlicePreview);
        }
#endif
    }

    void MainWindow::meshExportDialog()
    {
#if defined(GLADIUS_ENABLE_OPENCL) || defined(GLADIUS_ENABLE_WEBGPU)
        if (!m_doc)
        {
            return;
        }

        if (m_meshExporterDialog.isVisible())
        {
            m_mainView.startAnimationMode();
        }
        m_meshExporterDialog.render(m_doc);
#endif
    }

    void MainWindow::cliExportDialog()
    {
    #if !defined(GLADIUS_ENABLE_OPENCL)
        return;
    #else
        if (!m_core)
        {
            return;
        }

        if (m_cliExportDialog.isVisible())
        {
            m_mainView.startAnimationMode();
        }
        m_cliExportDialog.render(*m_core);
    #endif
    }

    void MainWindow::import()
    {
        if (m_asyncFileDialog.isActive())
        {
            return;
        }
        m_asyncDialogOp = AsyncDialogOperation::Import;
        m_asyncFileDialog.openFile({{"*.3mf"}});
    }

    void MainWindow::updateContours()
    {
        if (m_contoursDirty)
        {
#if defined(GLADIUS_ENABLE_OPENCL)
            if (m_core)
            {
                if (!m_isSlicePreviewVisible)
                {
                    return;
                }
                m_core->invalidateContourCache();
            }
            else
#endif
            {
                // WebGPU contour regeneration is handled inside SliceView's document-based
                // render loop; forward invalidation even in an OpenCL-enabled mixed build.
                m_sliceView.invalidateContours();
            }
            m_contoursDirty = false;
        }
    }

    void MainWindow::markFileAsChanged()
    {
        m_fileChanged = true;
        if (m_doc)
        {
            m_doc->markFileAsChanged();
        }
    }

    void MainWindow::open()
    {
        if (!m_computeAvailable || !m_doc || m_asyncFileDialog.isActive())
        {
            if (m_logger && !m_asyncFileDialog.isActive())
            {
                m_logger->addEvent(
                  {"Open is unavailable: compute/renderer disabled", events::Severity::Warning});
            }
            return;
        }
        // Don't allow opening while loading is in progress
        if (m_doc->isLoadingInProgress())
        {
            return;
        }
        if (m_fileChanged)
        {
#ifdef __EMSCRIPTEN__
            m_createInitialModelOnWelcomeDismissal = false;
#endif
            m_pendingFileOperation = PendingFileOperation::OpenFile;
            m_pendingOpenFilename.reset();
            m_showSaveBeforeFileOperation = true;
            return;
        }

#ifdef __EMSCRIPTEN__
        requestBrowserFileOpen();
#else
        m_asyncDialogOp = AsyncDialogOperation::Open;
        m_asyncFileDialog.openFile({{"*.3mf"}});
#endif
    }

#ifdef __EMSCRIPTEN__
    void MainWindow::requestBrowserFileOpen()
    {
        EM_ASM(
          {
              if (typeof window.gladiusOpenBrowserFile === 'function')
              {
                  window.gladiusOpenBrowserFile();
              }
              else if (typeof window.gladiusSetBrowserFileStatus === 'function')
              {
                  window.gladiusSetBrowserFileStatus('The browser file picker is unavailable.',
                                                      true);
              }
          });
    }
#endif

    void MainWindow::merge()
    {
        if (!m_computeAvailable || !m_doc || m_asyncFileDialog.isActive())
        {
            if (m_logger && !m_asyncFileDialog.isActive())
            {
                m_logger->addEvent(
                  {"Merge is unavailable: compute/renderer disabled", events::Severity::Warning});
            }
            return;
        }
        // Don't allow merge while loading is in progress
        if (m_doc->isLoadingInProgress())
        {
            return;
        }
        m_asyncDialogOp = AsyncDialogOperation::Merge;
        m_asyncFileDialog.openFile({{"*.3mf"}});
    }

    void MainWindow::resetEditorState()
    {
        m_modelEditor.resetEditorContext();
        m_modelEditor.setDocument(m_doc);
        m_modelEditor.invalidatePrimitiveData();
        m_renderWindow.invalidateView();
        m_dirty = true;
        m_renderCallback();
        m_modelEditor.triggerNodePositionUpdate();
        m_fileChanged = false;
        m_modelEditor.resetUndo();
    }

    void MainWindow::open(const std::filesystem::path & filename)
    {
#ifdef __EMSCRIPTEN__
        m_createInitialModelOnWelcomeDismissal = false;
#endif
        if (!m_computeAvailable || !m_doc)
        {
            if (m_logger)
            {
                m_logger->addEvent(
                  {"Open is unavailable: compute/renderer disabled", events::Severity::Warning});
            }
            return;
        }
        // Don't allow opening while loading or agent work is in progress
        if (m_doc->isLoadingInProgress() || m_agentPanels.isDocumentLocked())
        {
            return;
        }
        if (m_fileChanged)
        {
            m_pendingFileOperation = PendingFileOperation::OpenFile;
            m_pendingOpenFilename = filename;
            m_showSaveBeforeFileOperation = true;
            return;
        }

        loadFileDeferred(filename);
    }

    void MainWindow::handleFileDrop(std::filesystem::path const & path, ImVec2 screenPos)
    {
        if (hasExtension(path, {".png", ".jpg", ".jpeg", ".webp"}))
        {
            // A dropped image belongs to the agent prompt, never to the document.
            if (m_agentPanels.attachImageFile(path))
            {
                if (m_logger)
                {
                    m_logger->addEvent({fmt::format("Attached image to agent prompt: {}",
                                                    path.filename().string()),
                                        events::Severity::Info});
                }
            }
            else if (m_logger)
            {
                m_logger->addEvent({fmt::format("Could not attach image: {}",
                                                path.filename().string()),
                                    events::Severity::Warning});
            }
            return;
        }
        if (PromptInput::isSupportedTextFile(path))
        {
            if (m_agentPanels.attachPromptTextFile(path))
            {
                if (m_logger)
                {
                    m_logger->addEvent({fmt::format("Attached text file to agent prompt: {}",
                                                    path.filename().string()),
                                        events::Severity::Info});
                }
            }
            else if (m_logger)
            {
                m_logger->addEvent({fmt::format("Could not attach text file: {}",
                                                path.filename().string()),
                                    events::Severity::Warning});
            }
            return;
        }
        if (m_agentPanels.isDocumentLocked())
        {
            return;
        }
        if (path.extension() == ".stl" && m_doc && m_modelEditor.isVisible() &&
            !m_doc->isLoadingInProgress())
        {
            m_modelEditor.importStlDrop(path, screenPos);
            return;
        }
        if (!isSupportedDocumentFile(path))
        {
            if (m_logger)
            {
                m_logger->addEvent({fmt::format("Unsupported dropped file: {} (only .3mf files, images "
                                                "and text files can be dropped here)",
                                                path.filename().string()),
                                    events::Severity::Warning});
            }
            return;
        }
        open(path);
    }

#ifdef __EMSCRIPTEN__
    void MainWindow::pollBrowserFileDrop()
    {
        if (!m_browserFileDropInbox || !m_computeAvailable || !m_doc ||
            m_doc->isLoadingInProgress() || m_asyncLoadState != AsyncLoadState::Idle ||
            m_showSaveBeforeFileOperation)
        {
            return;
        }

        auto filename = m_browserFileDropInbox->claimNext();
        if (!filename.has_value())
        {
            return;
        }

        if (m_logger)
        {
            m_logger->addEvent({fmt::format("Opening dropped browser file: {}",
                                            filename->filename().string()),
                                events::Severity::Info});
        }
        m_welcomeScreen.hide();
        open(filename.value());
    }
#endif

    void MainWindow::setStartupFile(std::filesystem::path filename)
    {
        if (m_computeAvailable && m_doc && !m_doc->isLoadingInProgress())
        {
            loadFileDeferred(filename);
            return;
        }

        m_startupFile = std::move(filename);
    }

    void MainWindow::startUiFpsBenchmark(std::filesystem::path outputPath,
                                         std::chrono::seconds measurementDuration)
    {
        m_renderWindow.setUiFpsBenchmarkStageTimingEnabled(true);
        m_mainView.startUiFpsBenchmark(
          std::move(outputPath),
          measurementDuration,
          [this]()
          {
              UiFpsBenchmarkState state;
              state.documentLoaded = m_doc != nullptr && !m_doc->isLoadingInProgress() &&
                                     m_asyncLoadState == AsyncLoadState::Idle;
              state.previewPresented = m_renderWindow.hasPresentedFrame();
              state.previewViewportPx = m_renderWindow.previewViewportDimensions();
              state.renderSettled = m_renderWindow.isSettledForUiBenchmark();
              state.backend = m_renderWindow.isNeutralBackendActive() ? "webgpu" : "opencl";
              state.uiScale = m_uiScale;
              state.stageTimings = m_renderWindow.uiFpsBenchmarkStageTimings();
              return state;
          });
    }

    void MainWindow::loadFileDeferred(const std::filesystem::path & filename)
    {
#ifdef __EMSCRIPTEN__
        m_createInitialModelOnWelcomeDismissal = false;
#endif
        m_currentAssemblyFileName = filename;
        m_welcomeScreen.hide();

        // Cancel all in-flight async GPU work before loading.
        // refreshWorker() (on the loading thread) rebuilds CL programs and
        // resources.  Any async job still running on the worker thread would
        // access those resources concurrently, causing a segfault.
        m_renderWindow.cancelAllAsyncWork();

        // Defer editor reset until the new Assembly has been loaded.
        m_asyncLoadState = AsyncLoadState::LoadingWithReset;
        m_doc->loadNonBlocking(filename);
        m_agentPanels.onDocumentOpened(filename);

        // Add to recent files list
        addToRecentFiles(filename);
    }

    void MainWindow::startMainLoop()
    {
        m_mainView.startMainLoop();
    }

    bool MainWindow::save()
    {
        // Allow saving even if compute is disabled; just skip thumbnail generation.
        if (!m_doc)
        {
            return false;
        }

#ifdef __EMSCRIPTEN__
        return saveBrowser3mf();
#else
        if (!m_currentAssemblyFileName || m_currentAssemblyFileName->empty())
        {
            return saveAs();
        }
        m_agentPanels.syncSessionToDocument();
        enqueueNativeSave(m_currentAssemblyFileName.value());
        m_agentPanels.onDocumentSaved(m_currentAssemblyFileName.value());
        return true;
#endif
    }

    bool MainWindow::saveAs(std::filesystem::path defaultPath)
    {
        // Allow saving even if compute is disabled; just skip thumbnail generation.
        if (!m_doc)
        {
            return false;
        }

#ifdef __EMSCRIPTEN__
        (void) defaultPath;
        return saveBrowser3mf();
#else
        if (m_asyncFileDialog.isActive())
        {
            return false;
        }
        if (defaultPath.empty())
        {
            defaultPath = m_currentAssemblyFileName.value_or(std::filesystem::path{});
        }
        m_asyncDialogOp = AsyncDialogOperation::SaveAs;
        m_asyncFileDialog.saveFile({"*.implicit.3mf"}, defaultPath);
        return true;
#endif
    }

#ifdef __EMSCRIPTEN__
    bool MainWindow::saveBrowser3mf()
    {
        if (!m_doc)
        {
            return false;
        }

        m_agentPanels.syncSessionToDocument();
        auto const sourcePath = m_currentAssemblyFileName.value_or(std::filesystem::path{});
        auto downloadName = sourcePath.empty() ? std::filesystem::path{"gladius-model.3mf"}
                                               : sourcePath.filename();
        if (downloadName.empty())
        {
            downloadName = "gladius-model.3mf";
        }
        if (downloadName.extension().empty())
        {
            downloadName += ".3mf";
        }

        auto const logicalSavePath = sourcePath.empty() ? downloadName : sourcePath;
        auto const temporaryPath = makeBrowserSaveTempPath();

        auto reportFailure = [this](std::string const & message)
        {
            if (m_logger)
            {
                m_logger->addEvent({message, events::Severity::Error});
            }
            EM_ASM({
                if (window.gladiusSetBrowserFileStatus) {
                    window.gladiusSetBrowserFileStatus(
                      '3MF download failed: ' + UTF8ToString($0), true);
                }
            }, message.c_str());
        };

        std::error_code directoryError;
        std::filesystem::create_directories(temporaryPath.parent_path(), directoryError);
        if (directoryError)
        {
            reportFailure(fmt::format("Could not prepare the browser download directory: {}",
                                      directoryError.message()));
            return false;
        }

        bool success = false;
        try
        {
            auto snapshot = m_doc->createSaveSnapshot();
            io::Writer3mf writer(m_logger);
            if (!writer.save(temporaryPath, snapshot, false))
            {
                reportFailure("The 3MF writer rejected the save snapshot.");
            }
            else
            {
                auto const temporaryPathString = temporaryPath.string();
                auto const sourcePathString = sourcePath.string();
                auto const downloadNameString = downloadName.string();
                int const downloadStarted = EM_ASM_INT({
                    if (typeof window.gladiusDownloadBrowserFile !== 'function') {
                        return 0;
                    }
                    return window.gladiusDownloadBrowserFile(
                             UTF8ToString($0), UTF8ToString($1), UTF8ToString($2))
                               ? 1
                               : 0;
                },
                                                        temporaryPathString.c_str(),
                                                        sourcePathString.c_str(),
                                                        downloadNameString.c_str());

                if (downloadStarted == 0)
                {
                    reportFailure("The browser did not accept the generated 3MF file.");
                }
                else if (!m_doc->completeSave(logicalSavePath,
                                              snapshot.documentIdentity,
                                              snapshot.version))
                {
                    reportFailure("The document changed while the 3MF file was being saved.");
                }
                else
                {
                    m_fileChanged = false;
                    m_currentAssemblyFileName = logicalSavePath;
                    success = true;
                }
            }
        }
        catch (std::exception const & exception)
        {
            reportFailure(fmt::format("Could not save the editable 3MF project: {}",
                                      exception.what()));
        }

        std::error_code cleanupError;
        std::filesystem::remove(temporaryPath, cleanupError);
        return success;
    }

    std::filesystem::path MainWindow::makeBrowserSaveTempPath()
    {
        return getAppDir() / "browser-downloads" /
               fmt::format("save-{}.3mf", ++m_browserSaveSequence);
    }
#endif

    void MainWindow::executeSaveAs(std::filesystem::path const & savePath)
    {
        if (!m_doc)
        {
            return;
        }
        enqueueNativeSave(savePath);
    }

    void MainWindow::enqueueNativeSave(std::filesystem::path filename)
    {
        if (!m_doc)
        {
            return;
        }

        try
        {
            PendingNativeSave save{std::move(filename), m_doc->createSaveSnapshot(), m_doc};
            if (m_nativeSaveInProgress)
            {
                m_pendingNativeSave = std::move(save);
                return;
            }
            startNativeSave(std::move(save));
        }
        catch (std::exception const & e)
        {
            m_logger->addEvent({fmt::format("Could not capture native 3MF save snapshot: {}",
                                            e.what()),
                                events::Severity::Error});
        }
    }

    void MainWindow::startNativeSave(PendingNativeSave save)
    {
        auto const tempFilename = makeNativeSaveTempPath(save.filename);
        auto snapshot = std::move(save.snapshot);
        auto const filename = save.filename;
        auto const snapshotDocumentIdentity = snapshot.documentIdentity;
        auto const snapshotVersion = snapshot.version;
        auto const sourceDocument = save.sourceDocument;
        auto logger = m_logger;
        auto const selectedBackend =
          m_runtime ? std::optional<compute::ComputeBackendKind>{m_runtime->getBackendKind()}
                    : std::optional<compute::ComputeBackendKind>{};
#if defined(GLADIUS_ENABLE_WEBGPU)
        auto webGpuContext =
          selectedBackend.has_value() && *selectedBackend == compute::ComputeBackendKind::WebGPU
            ? m_runtime->getWebGPUContext()
            : std::shared_ptr<webgpu::WebGPUComputeContext>{};
#endif

        m_nativeSaveInProgress = true;
        m_nativeSaveFuture = std::async(
          std::launch::async,
          [filename,
           tempFilename,
           snapshotDocumentIdentity,
           snapshotVersion,
           selectedBackend,
#if defined(GLADIUS_ENABLE_WEBGPU)
           webGpuContext,
#endif
           sourceDocument,
           snapshot = std::move(snapshot),
           logger]() mutable
          {
              NativeSaveResult result{filename,
                                      snapshotDocumentIdentity,
                                      snapshotVersion,
                                      false,
                                      {},
                                      sourceDocument};
              auto saveWithoutThumbnail = [&]()
              {
                  try
                  {
                      io::Writer3mf writer(logger);
                      if (!writer.save(tempFilename, snapshot, false))
                      {
                          result.error = "The 3MF writer rejected the save snapshot.";
                      }
                      else
                      {
                          std::error_code renameError;
                          std::filesystem::rename(tempFilename, filename, renameError);
                          if (renameError)
                          {
                              result.error = fmt::format(
                                "Could not publish saved file: {}", renameError.message());
                          }
                          else
                          {
                              result.success = true;
                          }
                      }
                  }
                  catch (std::exception const & error)
                  {
                      result.error = error.what();
                  }

                  std::error_code cleanupError;
                  std::filesystem::remove(tempFilename, cleanupError);
              };

              bool thumbnailHandled = false;
#if defined(GLADIUS_ENABLE_OPENCL)
              if (selectedBackend.has_value() &&
                  *selectedBackend == compute::ComputeBackendKind::OpenCL)
              {
                  thumbnailHandled = true;
                  auto thumbnailInput = tempFilename;
                  thumbnailInput.replace_extension(".3mf");
                  try
                  {
                      io::Writer3mf writer(logger);
                      if (!writer.save(thumbnailInput, snapshot, false))
                      {
                          result.error = "The 3MF writer rejected the save snapshot.";
                      }
                      else
                      {
                          auto thumbnailContext =
                            std::make_shared<ComputeContext>(EnableGLOutput::disabled);
                          if (!thumbnailContext->isValid())
                          {
                              result.error = "No valid compute context is available for thumbnail "
                                             "generation.";
                          }
                          else
                          {
                              auto thumbnailCore = std::make_shared<ComputeCore>(
                                thumbnailContext, RequiredCapabilities::ComputeOnly, logger);
                              auto thumbnailDocument = std::make_shared<Document>(thumbnailCore);
                              thumbnailDocument->setUiMode(false);
                              thumbnailDocument->load(thumbnailInput);

                              if (!thumbnailCore->prepareImageRendering())
                              {
                                  result.error = "The isolated thumbnail renderer could not prepare "
                                                 "the snapshot model.";
                              }
                              else
                              {
                                  auto thumbnail = thumbnailCore->createThumbnailPng();
                                  if (!writer.attachThumbnail(snapshot.model, thumbnail.data))
                                  {
                                      result.error = "The generated thumbnail could not be attached "
                                                     "to the 3MF package.";
                                  }
                                  else if (!writer.save(tempFilename, snapshot, false))
                                  {
                                      result.error = "The 3MF writer rejected the thumbnail package.";
                                  }
                                  else
                                  {
                                      std::error_code renameError;
                                      std::filesystem::rename(tempFilename,
                                                              filename,
                                                              renameError);
                                      if (renameError)
                                      {
                                          result.error = fmt::format(
                                            "Could not publish saved file: {}",
                                            renameError.message());
                                      }
                                      else
                                      {
                                          result.success = true;
                                      }
                                  }
                              }
                          }
                      }
                  }
                  catch (std::exception const & error)
                  {
                      result.error = error.what();
                  }

                  std::error_code cleanupError;
                  std::filesystem::remove(tempFilename, cleanupError);
                  std::filesystem::remove(thumbnailInput, cleanupError);
              }
#endif
#if defined(GLADIUS_ENABLE_WEBGPU)
              if (!thumbnailHandled && selectedBackend.has_value() &&
                  *selectedBackend == compute::ComputeBackendKind::WebGPU)
              {
                  thumbnailHandled = true;
                  auto thumbnailInput = tempFilename;
                  thumbnailInput.replace_extension(".3mf");
                  auto outputTempFilename = thumbnailInput;
                  try
                  {
                      io::Writer3mf writer(logger);
                      if (!writer.save(thumbnailInput, snapshot, false))
                      {
                          result.error = "The 3MF writer rejected the save snapshot.";
                      }
                      else
                      {
                          bool thumbnailAttached = false;
                          try
                          {
                              if (!webGpuContext || !webGpuContext->isValid())
                              {
                                  throw std::runtime_error(
                                    "No valid WebGPU context is available for thumbnail generation.");
                              }

                              Document thumbnailDocument(logger);
                              thumbnailDocument.setUiMode(false);
                              thumbnailDocument.load(thumbnailInput);
                              auto const flatAssembly = thumbnailDocument.getFlatAssembly();
                              if (!flatAssembly || !flatAssembly->assemblyModel())
                              {
                                  throw std::runtime_error(
                                    "The WebGPU thumbnail renderer could not load the saved snapshot.");
                              }

                              auto thumbnail = webgpu::WebGPUThumbnailRenderer::renderPng(
                                webGpuContext,
                                *flatAssembly,
                                thumbnailDocument.getResourceManager(),
                                256u,
                                256u,
                                std::max<std::uint64_t>(
                                  thumbnailDocument.structuralEditEpoch(), 1u));
                              if (!writer.attachThumbnail(snapshot.model, thumbnail.data))
                              {
                                  throw std::runtime_error(
                                    "The generated WebGPU thumbnail could not be attached to the 3MF package.");
                              }
                              thumbnailAttached = true;
                          }
                          catch (std::exception const & error)
                          {
                              if (logger)
                              {
                                  logger->addEvent(
                                    {fmt::format("Could not generate WebGPU save thumbnail; "
                                                 "saving without a new thumbnail: {}",
                                                 error.what()),
                                     events::Severity::Warning});
                              }
                          }

                          if (thumbnailAttached && writer.save(tempFilename, snapshot, false))
                          {
                              outputTempFilename = tempFilename;
                          }
                          else if (thumbnailAttached && logger)
                          {
                              logger->addEvent(
                                {"Could not rewrite the save snapshot with its WebGPU thumbnail; "
                                 "saving the snapshot without a new thumbnail.",
                                 events::Severity::Warning});
                          }

                          if (result.error.empty())
                          {
                              std::error_code renameError;
                              std::filesystem::rename(outputTempFilename, filename, renameError);
                              if (renameError)
                              {
                                  result.error = fmt::format(
                                    "Could not publish saved file: {}", renameError.message());
                              }
                              else
                              {
                                  result.success = true;
                              }
                          }
                      }
                  }
                  catch (std::exception const & error)
                  {
                      result.error = error.what();
                  }

                  std::error_code cleanupError;
                  std::filesystem::remove(tempFilename, cleanupError);
                  std::filesystem::remove(thumbnailInput, cleanupError);
              }
#endif
              if (!thumbnailHandled)
              {
                  saveWithoutThumbnail();
              }
              return result;
          });
    }

    void MainWindow::pollNativeSave()
    {
        if (!m_nativeSaveInProgress || !m_nativeSaveFuture.valid() ||
            m_nativeSaveFuture.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
        {
            return;
        }

        auto result = m_nativeSaveFuture.get();
        m_nativeSaveInProgress = false;

        if (result.success)
        {
            bool currentDocumentWasSaved = false;
            auto sourceDocument = result.sourceDocument.lock();
            bool isCurrentDocument = sourceDocument && sourceDocument.get() == m_doc.get();
            if (isCurrentDocument)
            {
                currentDocumentWasSaved = m_doc->completeSave(result.filename,
                                                               result.snapshotDocumentIdentity,
                                                               result.snapshotVersion);
                if (currentDocumentWasSaved)
                {
                    m_fileChanged = false;
                    m_currentAssemblyFileName = result.filename;
                }
            }

            if (isCurrentDocument && !currentDocumentWasSaved)
            {
                m_fileChanged = true;
            }
            addToRecentFiles(result.filename);
        }
        else
        {
            m_logger->addEvent({fmt::format("Native 3MF save failed: {}", result.error),
                                events::Severity::Error});
        }

        if (m_pendingNativeSave)
        {
            auto nextSave = std::move(*m_pendingNativeSave);
            m_pendingNativeSave.reset();
            startNativeSave(std::move(nextSave));
        }
    }

        std::filesystem::path MainWindow::makeNativeSaveTempPath(
            std::filesystem::path const & filename)
    {
        auto tempFilename = filename;
        tempFilename += fmt::format(".gladius-save-{}.tmp", ++m_nativeSaveSequence);
        return tempFilename;
    }

    void MainWindow::saveCurrentFunction()
    {
        if (!m_computeAvailable || !m_doc || m_asyncFileDialog.isActive())
        {
            if (m_logger && !m_asyncFileDialog.isActive())
            {
                m_logger->addEvent(
                  {"Save Current Function is unavailable: compute/renderer disabled",
                   events::Severity::Warning});
            }
            return;
        }
        auto function = m_modelEditor.currentModel();
        if (!function)
        {
            return;
        }

        m_asyncDialogOp = AsyncDialogOperation::SaveCurrentFunction;
        m_asyncFileDialog.saveFile({"*.3mf"},
                                   m_currentAssemblyFileName.value_or(std::filesystem::path{}));
    }

    void MainWindow::importImageStack()
    {
        if (!m_computeAvailable || !m_doc || m_asyncFileDialog.isActive())
        {
            if (m_logger && !m_asyncFileDialog.isActive())
            {
                m_logger->addEvent({"Import Image Stack is unavailable: compute/renderer disabled",
                                    events::Severity::Warning});
            }
            return;
        }
        m_asyncDialogOp = AsyncDialogOperation::ImportImageStack;
        m_asyncFileDialog.selectDirectory();
    }

    void MainWindow::onPreviewProgramSwap()
    {
        if (!m_doc)
        {
            return;
        }

        m_parameterDirty = true;
        m_contoursDirty = true;
        m_dirty = true;
        m_moving = true;
        m_doc->updateParameter();
        m_renderWindow.invalidateViewDuetoModelUpdate();
        m_renderWindow.updateCamera();
    }

    void MainWindow::close()
    {
        saveRenderSettings();

        // Block close if export is in progress
        if (m_exportState.isExportInProgress())
        {
            m_showExportInProgressWarning = true;
            return;
        }

        // Gracefully stop any ongoing OpenCL compilations before exit
    #if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            auto & programManager = m_core->getProgramManager();
            if (programManager.isAnyCompilationInProgressNonBlocking())
            {
                programManager.requestShutdownAll();
                programManager.waitForAllCompilations();
            }
        }
#endif

        if (m_fileChanged)
        {
            m_showSaveBeforeExit = true;
            return;
        }
        exit(EXIT_SUCCESS);
    }

    void MainWindow::showExitPopUp()
    {
        if (!m_showSaveBeforeExit)
        {
            return;
        }

        auto constexpr windowTitle = "Do you want to save before leaving Gladius?";
        if (!ImGui::IsPopupOpen(windowTitle))
        {
            ImGui::OpenPopup(windowTitle);
        }
        const ImGuiWindowFlags windowFlags =
          ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;

        if (ImGui::BeginPopupModal(windowTitle, nullptr, windowFlags))
        {
            ImGui::NewLine();
            ImGui::NewLine();

            if (m_currentAssemblyFileName)
            {
                ImGui::TextUnformatted(
                  fmt::format("{} \nhas changed. \nDo you want to save before leaving?",
                              m_currentAssemblyFileName.value().string())
                    .c_str());

                ImGui::NewLine();
                ImGui::NewLine();

                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.4f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.6f, 0.f, 0.f, 1.f));
                if (ImGui::Button(
                      reinterpret_cast<const char *>(ICON_FA_POWER_OFF "\tLeave without saving")))
                {
                    std::exit(EXIT_SUCCESS);
                }
                ImGui::PopStyleColor(3);

                ImGui::SameLine();
                if (ImGui::Button("Continue working"))
                {
                    m_showSaveBeforeExit = false;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave")))
                {
                    if (save())
                    {
                        m_showSaveBeforeExit = false;
                        std::exit(EXIT_SUCCESS);
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave As")))
                {
                    if (saveAs())
                    {
                        m_showSaveBeforeExit = false;
                        std::exit(EXIT_SUCCESS);
                    }
                }
            }
            else
            {
                ImGui::TextUnformatted("The current assembly has not been saved yet. \nDo you want "
                                       "to save before leaving?");

                ImGui::NewLine();
                ImGui::NewLine();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.4f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.6f, 0.f, 0.f, 1.f));
                if (ImGui::Button(
                      reinterpret_cast<const char *>(ICON_FA_POWER_OFF "\tLeave without saving")))
                {
                    std::exit(EXIT_SUCCESS);
                }
                ImGui::PopStyleColor(3);

                ImGui::SameLine();
                if (ImGui::Button("Continue working"))
                {
                    m_showSaveBeforeExit = false;
                }
                ImGui::SameLine();
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave As")))
                {
                    if (saveAs())
                    {
                        m_showSaveBeforeExit = false;
                        std::exit(EXIT_SUCCESS);
                    }
                }
            }
            ImGui::EndPopup();
        }
    }

    void MainWindow::showExportInProgressWarning()
    {
        if (!m_showExportInProgressWarning)
        {
            return;
        }

        auto constexpr windowTitle = "Export in Progress";
        if (!ImGui::IsPopupOpen(windowTitle))
        {
            ImGui::OpenPopup(windowTitle);
        }
        ImGuiWindowFlags const windowFlags =
          ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;

        if (ImGui::BeginPopupModal(windowTitle, nullptr, windowFlags))
        {
            ImGui::NewLine();
            ImGui::TextUnformatted("An export operation is currently in progress.");
            ImGui::TextUnformatted("Please wait for it to complete before closing the application.");
            ImGui::NewLine();

            if (ImGui::Button("OK"))
            {
                m_showExportInProgressWarning = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
    }

    void MainWindow::showSaveAsOverwriteConfirmation()
    {
        if (!m_showSaveAsOverwriteConfirmation || !m_pendingSaveAsPath)
        {
            return;
        }

        auto constexpr windowTitle = "File Already Exists";
        if (!ImGui::IsPopupOpen(windowTitle))
        {
            ImGui::OpenPopup(windowTitle);
        }
        ImGuiWindowFlags const windowFlags =
          ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;

        if (ImGui::BeginPopupModal(windowTitle, nullptr, windowFlags))
        {
            ImGui::NewLine();

            ImGui::PushStyleColor(ImGuiCol_Text, colorWarn());
            ImGui::TextUnformatted(ICON_FA_EXCLAMATION_TRIANGLE " Warning");
            ImGui::PopStyleColor();

            ImGui::TextWrapped("A file with this name already exists:");
            ImGui::TextUnformatted(m_pendingSaveAsPath->string().c_str());
            ImGui::TextWrapped("If you overwrite it, the existing file will be permanently lost. "
                               "We suggest selecting another file name.");

            ImGui::NewLine();

            // Safe action is the default / leftmost to prevent accidental overwrites.
            if (ImGui::Button(ICON_FA_FOLDER_OPEN "\tChoose Different Name", ImVec2(220, 0)))
            {
                auto const fallbackPath = *m_pendingSaveAsPath;
                m_pendingSaveAsPath.reset();
                m_showSaveAsOverwriteConfirmation = false;
                ImGui::CloseCurrentPopup();
                saveAs(fallbackPath);
            }

            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(120, 0)))
            {
                m_pendingSaveAsPath.reset();
                m_showSaveAsOverwriteConfirmation = false;
                ImGui::CloseCurrentPopup();
            }

            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.7f, 0.0f, 0.0f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.9f, 0.0f, 0.0f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.0f, 0.0f, 0.0f, 1.0f));
            if (ImGui::Button(ICON_FA_TRASH "\tOverwrite Existing File", ImVec2(220, 0)))
            {
                executeSaveAs(*m_pendingSaveAsPath);
                m_pendingSaveAsPath.reset();
                m_showSaveAsOverwriteConfirmation = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor(3);

            ImGui::EndPopup();
        }
    }

    void MainWindow::renderExportOverlay()
    {
        if (!m_exportState.isExportInProgress())
        {
            return;
        }

        // Get the entire viewport size
        ImGuiViewport const * viewport = ImGui::GetMainViewport();
        ImVec2 const viewportPos = viewport->Pos;
        ImVec2 const viewportSize = viewport->Size;

        // Create a fullscreen overlay window
        ImGui::SetNextWindowPos(viewportPos);
        ImGui::SetNextWindowSize(viewportSize);

        ImGuiWindowFlags const overlayFlags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.6f));

        if (ImGui::Begin("##ExportOverlay", nullptr, overlayFlags))
        {
            // Centered message using window draw list
            ImDrawList * drawList = ImGui::GetWindowDrawList();
            char const * message = "Export in progress...";
            ImVec2 const textSize = ImGui::CalcTextSize(message);
            ImVec2 const textPos(viewportPos.x + (viewportSize.x - textSize.x) / 2.0f,
                                 viewportPos.y + (viewportSize.y - textSize.y) / 2.0f);
            drawList->AddText(textPos, IM_COL32(255, 255, 255, 255), message);

            // Invisible button to capture clicks and redirect focus to export dialog
            ImGui::SetCursorPos(ImVec2(0, 0));
            if (ImGui::InvisibleButton("##ExportOverlayBlocker", viewportSize))
            {
                // When clicked, refocus the visible export dialog
                // Try all known export dialog window titles - SetWindowFocus is a no-op
                // if the window doesn't exist
                ImGui::SetWindowFocus("Exporting STL");
                ImGui::SetWindowFocus("Exporting 3MF");
                ImGui::SetWindowFocus("Export Mesh");
                ImGui::SetWindowFocus("Export in progress");
            }
        }
        ImGui::End();

        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }

    void MainWindow::renderStatusBar()
    {
        if (!m_logger)
        {
            return;
        }

        // Create status bar at the bottom of the main window
        ImGuiViewport const * viewport = ImGui::GetMainViewport();
        ImVec2 const statusBarPos =
          ImVec2(viewport->Pos.x, viewport->Pos.y + viewport->Size.y - ImGui::GetFrameHeight());
        ImVec2 const statusBarSize = ImVec2(viewport->Size.x, ImGui::GetFrameHeight());

        ImGui::SetNextWindowPos(statusBarPos);
        ImGui::SetNextWindowSize(statusBarSize);

        ImGuiWindowFlags const statusBarFlags =
          ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse |
          ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
          ImGuiWindowFlags_NoNavInputs;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 4.0f));

        if (ImGui::Begin("##StatusBar", nullptr, statusBarFlags))
        {
            size_t const errorCount = m_logger->getErrorCount();
            size_t const warningCount = m_logger->getWarningCount();

            // Error indicator - clickable to show log view
            if (errorCount > 0)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, colorError());
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.9f, 0.3f, 0.3f, 0.2f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.9f, 0.3f, 0.3f, 0.4f));
            }
            else
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.6f, 0.6f, 0.6f, 0.2f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.6f, 0.6f, 0.6f, 0.4f));
            }

            std::string const errorText = fmt::format("{} {} {}",
                                                      ICON_FA_EXCLAMATION_TRIANGLE,
                                                      errorCount,
                                                      errorCount == 1 ? "Error" : "Errors");

            if (ImGui::Button(errorText.c_str()))
            {
                m_logView.show();
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine();

            // Warning indicator - clickable to show log view
            if (warningCount > 0)
            {
                ImGui::PushStyleColor(ImGuiCol_Text, colorWarn());
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.9f, 0.7f, 0.3f, 0.2f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.9f, 0.7f, 0.3f, 0.4f));
            }
            else
            {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.6f, 0.6f, 0.6f, 0.2f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.6f, 0.6f, 0.6f, 0.4f));
            }

            std::string const warningText = fmt::format("{} {} {}",
                                                        ICON_FA_EXCLAMATION_CIRCLE,
                                                        warningCount,
                                                        warningCount == 1 ? "Warning" : "Warnings");

            if (ImGui::Button(warningText.c_str()))
            {
                m_logView.show();
            }
            ImGui::PopStyleColor(4);

            // Show UI scale, FPS, rendering mode, and compute status on the right
            ImGui::SameLine();
            
            // Get rendering mode info from ComputeCore
            // Show preview mode while camera is moving, HQ mode when still
            char const * renderModeStr = "N/A";
            char const * sdfStatusStr = "";
            char const * renderBackendStr = "N/A";
            auto selectedRenderBackend = RenderBackend::Unavailable;
            auto isRenderBackendCompiling = false;
#if defined(GLADIUS_ENABLE_OPENCL)
            if (m_core)
            {
                bool const cameraMoving = m_renderWindow.isCameraMoving();
                auto const approx = cameraMoving 
                    ? m_core->getLastUsedPreviewApproximation()
                    : m_core->getLastUsedHQApproximation();
                bool const sdfValid = m_core->isSdfValid();
                
                if (approx & AM_FULL_MODEL)
                {
                    renderModeStr = "FULL";
                }
                else if (approx & AM_ONLY_PRECOMPSDF)
                {
                    renderModeStr = "TEX3D";
                }
                else if (approx & AM_HYBRID)
                {
                    renderModeStr = "HYB";
                }
                else
                {
                    renderModeStr = "?";
                }
                
                // Show SDF status when moving: indicates SDF is still computing
                sdfStatusStr = (cameraMoving && !sdfValid) ? " (SDF...)" : "";

                selectedRenderBackend =
                  m_core->tryGetSelectedRenderBackend().value_or(selectedRenderBackend);
                isRenderBackendCompiling = !m_core->tryIsRenderProgramReady().value_or(false);
                renderBackendStr = isRenderBackendCompiling
                                     ? "Compiling"
                                     : getRenderBackendStatusLabel(selectedRenderBackend);
            }
#endif
            
            // Bounding box dimensions
#if defined(GLADIUS_ENABLE_OPENCL)
            if (m_core)
            {
                auto const bb = m_core->getBoundingBox();
                if (bb.has_value())
                {
                    ImGui::Text("%s %.3f x %.3f x %.3f mm",
                                ICON_FA_CUBE,
                                bb->max.x - bb->min.x,
                                bb->max.y - bb->min.y,
                                bb->max.z - bb->min.z);
                    ImGui::SameLine();
                }
            }
#else
            if (auto const bb = m_renderWindow.neutralModelBounds(); bb.has_value() && bb->isValid())
            {
                ImGui::Text("%s %.3f x %.3f x %.3f mm",
                            ICON_FA_CUBE,
                            bb->max[0] - bb->min[0],
                            bb->max[1] - bb->min[1],
                            bb->max[2] - bb->min[2]);
                ImGui::SameLine();
            }
#endif

            // HQ progressive render progress bar - lets the user see the progressive
            // rendering advancing and, when the view is invalidated (camera move, model
            // update, resize), the bar resets, making aborts and restarts visible.
            auto const hqProgress = m_renderWindow.hqProgressiveRenderProgress();
            if (hqProgress.active)
            {
                ImGui::SameLine();
                float const barHeight = ImGui::GetTextLineHeight();
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.3f, 0.7f, 0.9f, 1.0f));
                ImGui::ProgressBar(hqProgress.fraction,
                                   ImVec2(120.0f, barHeight),
                                   fmt::format("HQ {:.0f}%", hqProgress.fraction * 100.0f).c_str());
                ImGui::PopStyleColor();
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("High-quality progressive render progress");
                }
            }

            auto const statusText = fmt::format("{:.0f} FPS | {}{} | Render: {}",
                                                ImGui::GetIO().Framerate,
                                                renderModeStr,
                                                sdfStatusStr,
                                                renderBackendStr);
            auto const statusTextWidth = ImGui::CalcTextSize(statusText.c_str()).x;
            auto const rightAlignedStatusX = ImGui::GetWindowWidth() - statusTextWidth - 8.0f;
            ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), rightAlignedStatusX));
            ImGui::TextUnformatted(statusText.c_str());
            if (ImGui::IsItemHovered())
            {
                ImGui::SetTooltip("%s",
                                  getRenderBackendStatusTooltip(selectedRenderBackend,
                                                                isRenderBackendCompiling));
            }

            if (!m_computeAvailable)
            {
                ImGui::SameLine();
                if (ImGui::SmallButton("Compute: disabled"))
                {
                    m_showComputeErrorModal = true;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::BeginTooltip();
                    ImGui::TextUnformatted("Compute backend unavailable. Click for details.");
                    if (!m_computeErrorMessage.empty())
                    {
                        ImGui::Separator();
                        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 50.0f);
                        ImGui::TextWrapped("%s", m_computeErrorMessage.c_str());
                        ImGui::PopTextWrapPos();
                    }
                    ImGui::EndTooltip();
                }
            }
        }
        ImGui::End();

        ImGui::PopStyleVar(3);
    }

    void MainWindow::renderComputeErrorModal()
    {
        // Compute error details modal - rendered independently of other UI elements
        // to ensure a backend initialization failure is always visible.
        if (m_showComputeErrorModal)
        {
            if (!ImGui::IsPopupOpen("Compute Backend Unavailable"))
            {
                ImGui::OpenPopup("Compute Backend Unavailable");
            }
            if (ImGui::BeginPopupModal("Compute Backend Unavailable",
                                       &m_showComputeErrorModal,
                                       ImGuiWindowFlags_AlwaysAutoResize |
                                         ImGuiWindowFlags_NoSavedSettings))
            {
                bool const retryWebGpu = isWebGPUBackendRequested();
                ImGui::TextWrapped(
                                    "Gladius couldn't initialize an available compute backend. "
                  "Rendering and slicing are disabled.");
                ImGui::Separator();

                if (!m_computeErrorMessage.empty())
                {
                    ImGui::TextUnformatted("Error Details:");
                    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.08f, 0.08f, 0.08f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.2f, 0.2f, 0.2f, 1.0f));
                    ImGui::BeginChild("##oclErrDetails", ImVec2(600, 160), true);
                    ImGui::PushTextWrapPos();
                    ImGui::TextWrapped("%s", m_computeErrorMessage.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::EndChild();
                    ImGui::PopStyleColor(2);
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                ImGui::TextWrapped("Troubleshooting:");
                ImGui::BulletText("Check GPU availability and drivers for the backends listed above.");
                auto const openCLBuilt =
                  compute::isComputeBackendBuilt(compute::ComputeBackendKind::OpenCL);
                auto const webGPUBuilt =
                  compute::isComputeBackendBuilt(compute::ComputeBackendKind::WebGPU);
                if (openCLBuilt)
                {
                    ImGui::BulletText(
                      "For OpenCL, verify the vendor runtime is installed (on Linux, run clinfo).");
                }
                if (webGPUBuilt)
                {
                    ImGui::BulletText("For WebGPU, check that Dawn can see a compatible adapter.");
                }
                ImGui::BulletText("Restart Gladius after updating GPU drivers.");

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                if (ImGui::Button("Retry Initialization"))
                {
                    try
                    {
                        if (retryWebGpu)
                        {
                            m_runtime = compute::ApplicationComputeRuntime::createWebGPU();
                            if (!m_runtime->isAvailable())
                            {
                                throw std::runtime_error(m_runtime->getErrorMessage());
                            }
                            m_core.reset();
                            m_doc = std::make_shared<Document>(m_logger);
                            setup(nullptr, m_doc, m_logger);
                        }
                        else
                        {
#if defined(GLADIUS_ENABLE_OPENCL)
                            auto const context =
                              std::make_shared<ComputeContext>(EnableGLOutput::enabled);
                            context->setLogger(m_logger);
                            gladius::setGlobalLogger(m_logger);
                            context->setDebugOutputEnabled(m_openclDebugEnabled);
                            if (!context->isValid())
                            {
                                throw OpenCLContextCreationError("Context invalid after retry");
                            }
                            if (!m_core)
                            {
                                m_core = std::make_shared<ComputeCore>(
                                  context, RequiredCapabilities::OpenGLInterop, m_logger);
                                m_runtime = compute::ApplicationComputeRuntime::createOpenCL(m_core);
                                m_doc = std::make_shared<Document>(m_core);

                                // If retry successful, complete the full setup
                                setup(m_core, m_doc, m_logger);
                            }
                            else
                            {
                                m_core->setComputeContext(context);
                                m_runtime = compute::ApplicationComputeRuntime::createOpenCL(m_core);
                            }
#else
                            throw std::runtime_error(
                              "OpenCL retry is unavailable for the selected backend");
#endif
                        }
                        m_renderWindow.setBackendRuntime(m_runtime.get());
                        m_computeAvailable = true;
                        m_computeErrorMessage.clear();
                        m_showComputeErrorModal = false;
                        loadRenderSettings();

                        if (m_logger)
                        {
                            m_logger->addEvent(
                              {retryWebGpu ? "WebGPU initialized successfully!"
                                               : "OpenCL initialized successfully!",
                               events::Severity::Info});
                        }
                    }
                    catch (const std::exception & e)
                    {
                        m_computeAvailable = false;
                        m_computeErrorMessage = e.what();

                        if (m_logger)
                        {
                            m_logger->addEvent(
                              {std::string("Retry failed: ") + e.what(), events::Severity::Error});
                        }
                    }
                }

                ImGui::SameLine();
                if (ImGui::Button("Copy Details"))
                {
                    std::string details = "Gladius Compute Backend Initialization Error\n\n";
                    details += m_computeErrorMessage.empty() ? std::string("No details available")
                                                             : m_computeErrorMessage;
                    ImGui::SetClipboardText(details.c_str());
                }

                ImGui::SameLine();
                if (ImGui::Button("Continue Without Compute"))
                {
                    m_showComputeErrorModal = false;
                    // Show welcome screen again so user can browse examples or documentation
                    m_welcomeScreen.show();
                }

                ImGui::EndPopup();
            }
        }
    }

    void MainWindow::showSaveBeforeFileOperationPopUp()
    {
        if (!m_showSaveBeforeFileOperation)
        {
            return;
        }

        // If async dialog is active, wait for result in processAsyncFileDialog
        bool const dialogActive = m_asyncFileDialog.isActive();

        auto constexpr windowTitle = "Do you want to save before continuing?";
        if (!ImGui::IsPopupOpen(windowTitle))
        {
            ImGui::OpenPopup(windowTitle);
        }
        const ImGuiWindowFlags windowFlags =
          ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings;

        if (ImGui::BeginPopupModal(windowTitle, nullptr, windowFlags))
        {
            ImGui::NewLine();
            ImGui::NewLine();

            // Lambda to handle the "open after" action - starts async dialog or uses pending
            // filename
            auto handleOpenAfterAction = [this, dialogActive]() -> bool
            {
                if (m_pendingFileOperation == PendingFileOperation::NewModel)
                {
                    m_doc->newFromTemplate();
                    resetEditorState();
                    m_modelFileName.clear();
                    m_currentAssemblyFileName.reset();
                    m_renderWindow.centerView();
                    return true; // Action complete
                }
                else if (m_pendingFileOperation == PendingFileOperation::OpenFile)
                {
                    if (m_pendingOpenFilename.has_value())
                    {
                        // Direct file open (e.g., from recent files)
                        loadFileDeferred(m_pendingOpenFilename.value());
                        return true;
                    }
                    else if (!dialogActive)
                    {
#ifdef __EMSCRIPTEN__
                        requestBrowserFileOpen();
                        return true; // The browser picker owns the next step
#else
                        // Start async file dialog
                        m_asyncDialogOp = AsyncDialogOperation::OpenAfterSavePrompt;
                        m_asyncFileDialog.openFile({{"*.3mf"}});
                        return false; // Wait for dialog
#endif
                    }
                    return false; // Dialog in progress
                }
                return true;
            };

            if (m_currentAssemblyFileName)
            {
                const char * operationText =
                  (m_pendingFileOperation == PendingFileOperation::NewModel)
                    ? "creating a new model"
                    : "opening a file";

                ImGui::TextUnformatted(
                  fmt::format("{} \nhas changed. \nDo you want to save before {}?",
                              m_currentAssemblyFileName.value().string(),
                              operationText)
                    .c_str());

                ImGui::NewLine();
                ImGui::NewLine();

                // Disable buttons while dialog is active
                ImGui::BeginDisabled(dialogActive);

                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.4f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.6f, 0.f, 0.f, 1.f));
                if (ImGui::Button(
                      reinterpret_cast<const char *>(ICON_FA_TIMES "\tContinue without saving")))
                {
                    if (handleOpenAfterAction())
                    {
                        m_showSaveBeforeFileOperation = false;
                        m_pendingFileOperation = PendingFileOperation::None;
                        m_pendingOpenFilename.reset();
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::PopStyleColor(3);

                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                {
                    m_showSaveBeforeFileOperation = false;
                    m_pendingFileOperation = PendingFileOperation::None;
                    m_pendingOpenFilename.reset();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave")))
                {
                    bool const saveSucceeded = save();
                    if (saveSucceeded && handleOpenAfterAction())
                    {
                        m_showSaveBeforeFileOperation = false;
                        m_pendingFileOperation = PendingFileOperation::None;
                        m_pendingOpenFilename.reset();
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave As")))
                {
                    bool const saveSucceeded = saveAs();
                    if (saveSucceeded && handleOpenAfterAction())
                    {
                        m_showSaveBeforeFileOperation = false;
                        m_pendingFileOperation = PendingFileOperation::None;
                        m_pendingOpenFilename.reset();
                        ImGui::CloseCurrentPopup();
                    }
                }

                ImGui::EndDisabled();
            }
            else
            {
                const char * operationText =
                  (m_pendingFileOperation == PendingFileOperation::NewModel)
                    ? "creating a new model"
                    : "opening a file";

                ImGui::TextUnformatted(
                  fmt::format(
                    "The current assembly has not been saved yet. \nDo you want to save before {}?",
                    operationText)
                    .c_str());

                ImGui::NewLine();
                ImGui::NewLine();

                // Disable buttons while dialog is active
                ImGui::BeginDisabled(dialogActive);

                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.4f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.f, 0.f, 0.f, 1.f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.6f, 0.f, 0.f, 1.f));
                if (ImGui::Button(
                      reinterpret_cast<const char *>(ICON_FA_TIMES "\tContinue without saving")))
                {
                    if (handleOpenAfterAction())
                    {
                        m_showSaveBeforeFileOperation = false;
                        m_pendingFileOperation = PendingFileOperation::None;
                        m_pendingOpenFilename.reset();
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::PopStyleColor(3);

                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                {
                    m_showSaveBeforeFileOperation = false;
                    m_pendingFileOperation = PendingFileOperation::None;
                    m_pendingOpenFilename.reset();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button(reinterpret_cast<const char *>(ICON_FA_SAVE "\tSave As")))
                {
                    bool const saveSucceeded = saveAs();
                    if (saveSucceeded && handleOpenAfterAction())
                    {
                        m_showSaveBeforeFileOperation = false;
                        m_pendingFileOperation = PendingFileOperation::None;
                        m_pendingOpenFilename.reset();
                        ImGui::CloseCurrentPopup();
                    }
                }

                ImGui::EndDisabled();
            }
            ImGui::EndPopup();
        }
    }

    void MainWindow::logViewer()
    {
        if (!m_logger)
        {
            return;
        }
        m_logView.render(*m_logger);
    }

    void MainWindow::updateModel()
    {
        // Avoid touching document/compute state while a file is being loaded on a background thread.
        if (m_doc && (m_doc->isLoadingInProgress() || m_asyncLoadState != AsyncLoadState::Idle))
        {
            return;
        }

        // Dispatch debounced structural edits to the background worker.
        if (m_doc && m_doc->dispatchStructuralUpdateIfReady())
        {
            // A compilation was launched — mirror the side-effects of refreshModel().
            if (m_logger)
            {
                m_logger->clear();
            }
            // invalidateViewDuetoModelUpdate() already calls invalidateView() internally —
            // no separate invalidateView() needed (that would cause a redundant epoch bump).
            m_renderWindow.invalidateViewDuetoModelUpdate();
        }

        // Suppress HQ front-buffer display when a parameter change is pending.
        // This runs before renderWindow() (in displayUI()) so the stale HQ image
        // (with shadows) is not shown while the parameter push is in progress.
        // Unlike invalidateView(), this does not bump the epoch or disrupt
        // in-flight SDF/preview work.
        if (m_parameterDirty)
        {
            m_renderWindow.suppressHQDisplay();
        }

        if (!m_core)
        {
            bool const contoursNeedUpdate = m_parameterDirty || m_contoursDirty;
            if (m_parameterDirty)
            {
                m_doc->updateFlatAssemblyParameterValues();
                m_renderWindow.invalidateViewDueToParameterChange();
            }
            if (contoursNeedUpdate)
            {
                m_sliceView.invalidateContours();
            }
            m_parameterDirty = false;
            m_contoursDirty = false;
            m_dirty = false;
            return;
        }

#if defined(GLADIUS_ENABLE_OPENCL)
        auto const timeSinceLastUpdate = std::chrono::steady_clock::now() - m_lastUpateTime;
        auto const rateLimit = std::chrono::milliseconds(static_cast<int>(ImGui::GetIO().DeltaTime * 5000.f));
        
        // For parameter changes, use a shorter rate limit for more responsive updates
        bool const hasParameterChange = m_parameterDirty;
        auto const effectiveRateLimit = hasParameterChange ? std::chrono::milliseconds(16) : rateLimit;

        if (timeSinceLastUpdate < effectiveRateLimit)
        {
            return;
        }

        m_lastUpateTime = std::chrono::steady_clock::now();

        // Skip if nothing to do, but allow parameter updates even during rendering
        if (!hasParameterChange && (!(m_dirty || m_contoursDirty) || m_renderWindow.isRenderingInProgress() ||
            !m_core->isRendererReady()))
        {
            return;
        }
        
        // For non-parameter updates, still check rendering state
        if (!hasParameterChange && !m_core->isRendererReady())
        {
            return;
        }

        if (m_modelEditor.primitveDataNeedsUpdate())
        {
            m_doc->invalidatePrimitiveData();
            m_modelEditor.markPrimitiveDataAsUpToDate();
        }

        if (m_modelEditor.isCompileRequested() && m_core->isRendererReady())
        {
            // Route manual compile requests through the debouncer instead of
            // calling refreshModel() directly, which would bypass the async
            // structural-edit pipeline and block the UI thread.
            m_doc->signalStructuralEdit();
            m_modelEditor.markModelAsUpToDate();
        }

        if (m_core->getSlicerProgram()->isCompilationInProgress() ||
            m_modelEditor.isCompileRequested() || !m_core->isRendererReady())
        {
            return;
        }

        if (m_parameterDirty)
        {
            // T047: Only update parameters when throttle allows (debounce interval expired).
            // When the throttle has no pending recompile it means it already fired but the
            // previous push failed (compute lock held by background worker).  In that case
            // bypass the throttle — the debounce already elapsed, we just need to retry.
            if (m_parameterThrottle.shouldRecompile() || !m_parameterThrottle.hasPendingRecompile())
            {
                auto const parameterDispatch = async_rendering::classifyParameterChange(
                  async_rendering::ParameterChangeDispatchInput{
                    .mode = m_renderWindow.realtimeRaymarchMode(),
                    .streamingPreviewActive = m_renderWindow.isStreamingPreviewActive(),
                    .autoRealtimeActive = m_renderWindow.isRealtimeActive()});

                // Streaming preview mode: the worker coroutine becomes the sole GPU
                // writer, reading the latest Assembly values and pushing them to the
                // parameter buffer in a tight loop.  This eliminates the UI-frame
                // round-trip latency that limits one-shot preview scheduling.
                // In Force realtime mode, parameter changes should be served by exact
                // full-frame raymarching instead of the low-res streaming preview.
                if (parameterDispatch.invalidateInteraction)
                {
                    m_renderWindow.invalidateViewDueToParameterChange();
                }
                if (parameterDispatch.refreshStreamingInteraction)
                {
                    m_renderWindow.refreshStreamingParameterInteraction();
                }
                if (parameterDispatch.startStreamingPreview)
                {
                    m_renderWindow.startStreamingPreview();
                }
                m_parameterDirty = false;
                m_contoursDirty = true;
            }
        }
        updateContours();
#endif
    }

    /**
     * @brief Add a file to the list of recently modified files
     * @param filePath Path to the file that has been modified
     */
    void MainWindow::addToRecentFiles(const std::filesystem::path & filePath)
    {
#ifdef __EMSCRIPTEN__
        if (m_browserFileDropInbox && m_browserFileDropInbox->isManagedPath(filePath))
        {
            return;
        }
#endif
        if (m_recentFilesManager)
        {
            m_recentFilesManager->addFile(filePath);
        }
    }

    /**
     * @brief Get the list of recently modified files
     * @param maxCount Maximum number of files to return
     * @return List of pairs containing file paths and timestamps
     */
    std::vector<std::pair<std::filesystem::path, std::time_t>>
    MainWindow::getRecentFiles(size_t maxCount) const
    {
        if (m_recentFilesManager)
        {
            return m_recentFilesManager->getFiles(maxCount);
        }
        return {};
    }

    void MainWindow::initializeShortcuts()
    {
        if (!m_configManager)
        {
            return;
        }

        // Create shortcut manager
        m_shortcutManager = std::make_shared<ShortcutManager>(
          std::shared_ptr<ConfigManager>(m_configManager, [](ConfigManager *) {}));
        m_shortcutSettingsDialog.setShortcutManager(m_shortcutManager);

        // Register global shortcuts
        m_shortcutManager->registerAction("file.new",
                                          "New",
                                          "Create a new model",
                                          ShortcutContext::Global,
                                          ShortcutCombo(ImGuiKey_N, true), // Ctrl+N
                                          [this]() { newModel(); });

        m_shortcutManager->registerAction("file.open",
                                          "Open",
                                          "Open an existing model",
                                          ShortcutContext::Global,
                                          ShortcutCombo(ImGuiKey_O, true), // Ctrl+O
                                          [this]() { open(); });

        m_shortcutManager->registerAction("file.save",
                                          "Save",
                                          "Save the current model",
                                          ShortcutContext::Global,
                                          ShortcutCombo(ImGuiKey_S, true), // Ctrl+S
                                          [this]() { save(); });

        m_shortcutManager->registerAction(
          "file.saveAs",
          "Save As",
          "Save the current model with a new name",
          ShortcutContext::Global,
          ShortcutCombo(ImGuiKey_S, true, false, true), // Ctrl+Shift+S
          [this]() { saveAs(); });

        m_shortcutManager->registerAction(
          "edit.library",
          "Toggle Library Browser",
          "Show or hide the library browser",
          ShortcutContext::Global,
          ShortcutCombo(ImGuiKey_B, true), // Ctrl+B
          [this]()
          {
              if (!m_modelEditor.isVisible())
              {
                  m_modelEditor.setVisibility(true);
              }
              m_modelEditor.setLibraryRootDirectory(getUserLibraryDir());
              m_modelEditor.toggleLibraryVisibility();
              m_isLibraryBrowserVisible = m_modelEditor.isLibraryVisible();
          });

        m_shortcutManager->registerAction("view.resetView",
                                          "Reset View",
                                          "Reset the camera view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_R), // R
                                          [this]() { m_renderWindow.centerView(); });

        // Model editor shortcuts
        m_shortcutManager->registerAction("edit.undo",
                                          "Undo",
                                          "Undo the last action",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_Z, true), // Ctrl+Z
                                          [this]()
                                          {
                                              // Handle this in the UI code since undo/redo are
                                              // private
                                              if (ImGui::GetIO().KeyCtrl &&
                                                  ImGui::IsKeyPressed(ImGuiKey_Z, false))
                                              {
                                                  ed::NavigateToContent();
                                              }
                                          });

        m_shortcutManager->registerAction("edit.redo",
                                          "Redo",
                                          "Redo the last undone action",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_Y, true), // Ctrl+Y
                                          [this]()
                                          {
                                              // Handle this in the UI code since undo/redo are
                                              // private
                                              if (ImGui::GetIO().KeyCtrl &&
                                                  ImGui::IsKeyPressed(ImGuiKey_Y, false))
                                              {
                                                  ed::NavigateToContent();
                                              }
                                          });

        m_shortcutManager->registerAction("edit.compile",
                                          "Compile Model",
                                          "Compile the current model",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_F5), // F5
                                          [this]()
                                          {
                                              // The model editor will handle compilation based on
                                              // the F5 key press We'll let the native ImGui input
                                              // handling take care of this
                                          });

        // Add shortcut for showing settings dialog
        m_shortcutManager->registerAction("view.shortcuts",
                                          "Keyboard Shortcuts",
                                          "Show keyboard shortcuts dialog",
                                          ShortcutContext::Global,
                                          ShortcutCombo(ImGuiKey_K, true), // Ctrl+K
                                          [this]() { showShortcutSettings(); });

        m_shortcutManager->registerAction("view.uiScaleIncrease",
                                          "Increase UI Scale",
                                          "Increase UI scaling (Ctrl +)",
                                          ShortcutContext::Global,
                                          ShortcutCombo(ImGuiKey_Equal, true), // Ctrl +/=
                                          [this]() { m_mainView.adjustUserScale(1.10f); });

        m_shortcutManager->registerAction("view.uiScaleDecrease",
                                          "Decrease UI Scale",
                                          "Decrease UI scaling (Ctrl -)",
                                          ShortcutContext::Global,
                                          ShortcutCombo(ImGuiKey_Minus, true), // Ctrl -
                                          [this]() { m_mainView.adjustUserScale(1.0f / 1.10f); });

        m_shortcutManager->registerAction(
          "view.uiScaleReset",
          "Reset UI Scale",
          "Reset UI scaling (Ctrl+Shift+0)",
          ShortcutContext::Global,
          ShortcutCombo(ImGuiKey_0, true, false, true), // Ctrl+Shift+0
          [this]() { m_mainView.resetUserScale(); });

        // Model editor shortcuts - Compile implicit function
        m_shortcutManager->registerAction("model.compileImplicit",
                                          "Compile Implicit Function",
                                          "Manually compile the implicit function",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_F7), // F7
                                          [this]() { m_modelEditor.requestManualCompile(); });

        // Model editor: Copy / Paste
        m_shortcutManager->registerAction("model.copy",
                                          "Copy Nodes",
                                          "Copy selected nodes to clipboard",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_C, true), // Ctrl+C
                                          [this]()
                                          {
                                              if (m_modelEditor.isHovered())
                                              {
                                                  // Delegate to editor, which reads current
                                                  // selection Note: copySelectionToClipboard is
                                                  // private; use keyboard in editor
                                              }
                                          });
        m_shortcutManager->registerAction("model.paste",
                                          "Paste Nodes",
                                          "Paste nodes from clipboard",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_V, true), // Ctrl+V
                                          [this]()
                                          {
                                              if (m_modelEditor.isHovered())
                                              {
                                                  // Editor handles Ctrl+V; we keep registration for
                                                  // UI visibility
                                              }
                                          });

        // Model editor: History navigation (Back/Forward)
        m_shortcutManager->registerAction(
          "model.historyBack",
          "Navigate Back",
          "Go back to the previously viewed function",
          ShortcutContext::ModelEditor,
          ShortcutCombo(ImGuiKey_LeftArrow, false, true, false), // Alt+Left
          [this]()
          {
              if (m_modelEditor.isHovered())
              {
                  m_modelEditor.goBack();
              }
          });

        m_shortcutManager->registerAction(
          "model.historyForward",
          "Navigate Forward",
          "Go forward to the next viewed function",
          ShortcutContext::ModelEditor,
          ShortcutCombo(ImGuiKey_RightArrow, false, true, false), // Alt+Right
          [this]()
          {
              if (m_modelEditor.isHovered())
              {
                  m_modelEditor.goForward();
              }
          });

        // Standard CAD view shortcuts for RenderWindow
        // Based on industry standards (Blender, 3ds Max, Maya, AutoCAD, SolidWorks)

        // Basic view controls
        m_shortcutManager->registerAction(
          "camera.centerView",
          "Center View",
          "Center the camera view on the model",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_Period), // . (standard in many CAD apps)
          [this]() { m_renderWindow.centerView(); });

        m_shortcutManager->registerAction(
          "camera.togglePermanentCentering",
          "Toggle Permanent Centering",
          "Toggle automatic view centering when model or camera changes",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_Period, true), // Ctrl+. for permanent centering
          [this]() { m_renderWindow.togglePermanentCentering(); });

        m_shortcutManager->registerAction("camera.frameAll",
                                          "Frame All",
                                          "Frame all objects in view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Home), // Home key
                                          [this]() { m_renderWindow.frameAll(); });

        // Orthographic views (Numpad standard)
        m_shortcutManager->registerAction("camera.frontView",
                                          "Front View",
                                          "Set camera to front view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad1), // Numpad 1
                                          [this]() { m_renderWindow.setFrontView(); });

        m_shortcutManager->registerAction("camera.backView",
                                          "Back View",
                                          "Set camera to back view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad1, true), // Ctrl+Numpad 1
                                          [this]() { m_renderWindow.setBackView(); });

        m_shortcutManager->registerAction("camera.rightView",
                                          "Right View",
                                          "Set camera to right view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad3), // Numpad 3
                                          [this]() { m_renderWindow.setRightView(); });

        m_shortcutManager->registerAction("camera.leftView",
                                          "Left View",
                                          "Set camera to left view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad3, true), // Ctrl+Numpad 3
                                          [this]() { m_renderWindow.setLeftView(); });

        m_shortcutManager->registerAction("camera.topView",
                                          "Top View",
                                          "Set camera to top view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad7), // Numpad 7
                                          [this]() { m_renderWindow.setTopView(); });

        m_shortcutManager->registerAction("camera.bottomView",
                                          "Bottom View",
                                          "Set camera to bottom view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad7, true), // Ctrl+Numpad 7
                                          [this]() { m_renderWindow.setBottomView(); });

        // Isometric and perspective views
        m_shortcutManager->registerAction("camera.isoView",
                                          "Isometric View",
                                          "Set camera to isometric view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad0), // Numpad 0
                                          [this]() { m_renderWindow.setIsometricView(); });

        m_shortcutManager->registerAction("camera.perspectiveToggle",
                                          "Toggle Perspective/Orthographic",
                                          "Toggle between perspective and orthographic projection",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad5), // Numpad 5
                                          [this]() { m_renderWindow.togglePerspective(); });

        // Alternative view shortcuts for keyboards without numpad
        m_shortcutManager->registerAction("camera.frontViewAlt",
                                          "Front View (Alt)",
                                          "Set camera to front view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_1), // 1
                                          [this]() { m_renderWindow.setFrontView(); });

        m_shortcutManager->registerAction("camera.rightViewAlt",
                                          "Right View (Alt)",
                                          "Set camera to right view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_3), // 3
                                          [this]() { m_renderWindow.setRightView(); });

        m_shortcutManager->registerAction("camera.topViewAlt",
                                          "Top View (Alt)",
                                          "Set camera to top view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_7), // 7
                                          [this]() { m_renderWindow.setTopView(); });

        m_shortcutManager->registerAction("camera.backViewAlt",
                                          "Back View (Alt)",
                                          "Set camera to back view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_1, true), // Ctrl+1
                                          [this]() { m_renderWindow.setBackView(); });

        m_shortcutManager->registerAction("camera.leftViewAlt",
                                          "Left View (Alt)",
                                          "Set camera to left view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_3, true), // Ctrl+3
                                          [this]() { m_renderWindow.setLeftView(); });

        m_shortcutManager->registerAction("camera.bottomViewAlt",
                                          "Bottom View (Alt)",
                                          "Set camera to bottom view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_7, true), // Ctrl+7
                                          [this]() { m_renderWindow.setBottomView(); });

        // Camera movement shortcuts
        m_shortcutManager->registerAction("camera.panLeft",
                                          "Pan Left",
                                          "Pan camera to the left",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad4), // Numpad 4
                                          [this]() { m_renderWindow.panLeft(); });

        m_shortcutManager->registerAction("camera.panRight",
                                          "Pan Right",
                                          "Pan camera to the right",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad6), // Numpad 6
                                          [this]() { m_renderWindow.panRight(); });

        m_shortcutManager->registerAction("camera.panUp",
                                          "Pan Up",
                                          "Pan camera up",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad8), // Numpad 8
                                          [this]() { m_renderWindow.panUp(); });

        m_shortcutManager->registerAction("camera.panDown",
                                          "Pan Down",
                                          "Pan camera down",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Keypad2), // Numpad 2
                                          [this]() { m_renderWindow.panDown(); });

        // Rotation shortcuts
        m_shortcutManager->registerAction(
          "camera.rotateLeft",
          "Rotate Left",
          "Rotate camera to the left",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_Keypad4, false, true), // Shift+Numpad 4
          [this]() { m_renderWindow.rotateLeft(); });

        m_shortcutManager->registerAction(
          "camera.rotateRight",
          "Rotate Right",
          "Rotate camera to the right",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_Keypad6, false, true), // Shift+Numpad 6
          [this]() { m_renderWindow.rotateRight(); });

        m_shortcutManager->registerAction(
          "camera.rotateUp",
          "Rotate Up",
          "Rotate camera up",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_Keypad8, false, true), // Shift+Numpad 8
          [this]() { m_renderWindow.rotateUp(); });

        m_shortcutManager->registerAction(
          "camera.rotateDown",
          "Rotate Down",
          "Rotate camera down",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_Keypad2, false, true), // Shift+Numpad 2
          [this]() { m_renderWindow.rotateDown(); });

        // Zoom shortcuts for RenderWindow (CAD standard)
        m_shortcutManager->registerAction("camera.zoomIn",
                                          "Zoom In",
                                          "Zoom in the camera view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_KeypadAdd), // Numpad +
                                          [this]() { m_renderWindow.zoomIn(); });

        m_shortcutManager->registerAction("camera.zoomOut",
                                          "Zoom Out",
                                          "Zoom out the camera view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_KeypadSubtract), // Numpad -
                                          [this]() { m_renderWindow.zoomOut(); });

        m_shortcutManager->registerAction("camera.zoomInAlt",
                                          "Zoom In (Alt)",
                                          "Zoom in the camera view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Equal, false, true), // Alt+=
                                          [this]() { m_renderWindow.zoomIn(); });

        m_shortcutManager->registerAction("camera.zoomOutAlt",
                                          "Zoom Out (Alt)",
                                          "Zoom out the camera view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Minus, false, true), // Alt-
                                          [this]() { m_renderWindow.zoomOut(); });

        m_shortcutManager->registerAction("camera.zoomExtents",
                                          "Zoom Extents",
                                          "Zoom to fit all objects in view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_KeypadMultiply), // Numpad *
                                          [this]() { m_renderWindow.zoomExtents(); });

        m_shortcutManager->registerAction("camera.zoomSelected",
                                          "Zoom Selected",
                                          "Zoom to fit selected objects",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_KeypadDivide), // Numpad /
                                          [this]() { m_renderWindow.zoomSelected(); });

        m_shortcutManager->registerAction("camera.resetZoom",
                                          "Reset Zoom",
                                          "Reset the camera zoom level",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_0, true), // Ctrl+0
                                          [this]() { m_renderWindow.resetZoom(); });

        // CAD-specific view shortcuts
        m_shortcutManager->registerAction(
          "camera.previousView",
          "Previous View",
          "Go to previous view",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_LeftArrow, false, true), // Shift+Left Arrow
          [this]() { m_renderWindow.previousView(); });

        m_shortcutManager->registerAction(
          "camera.nextView",
          "Next View",
          "Go to next view",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_RightArrow, false, true), // Shift+Right Arrow
          [this]() { m_renderWindow.nextView(); });

        m_shortcutManager->registerAction("camera.saveView",
                                          "Save View",
                                          "Save current view",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_V, true), // Ctrl+V
                                          [this]() { m_renderWindow.saveCurrentView(); });

        m_shortcutManager->registerAction(
          "camera.restoreView",
          "Restore View",
          "Restore saved view",
          ShortcutContext::RenderWindow,
          ShortcutCombo(ImGuiKey_V, true, false, true), // Ctrl+Shift+V
          [this]() { m_renderWindow.restoreSavedView(); });

        // Mouse wheel zoom (handled via shortcut manager)
        m_shortcutManager->registerAction("camera.zoomInWheel",
                                          "Zoom In (Wheel)",
                                          "Zoom in using mouse wheel",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo::fromString("WheelUp"),
                                          [this]() { m_renderWindow.zoomIn(); });

        m_shortcutManager->registerAction("camera.zoomOutWheel",
                                          "Zoom Out (Wheel)",
                                          "Zoom out using mouse wheel",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo::fromString("WheelDown"),
                                          [this]() { m_renderWindow.zoomOut(); });

        // Fly/Walk mode shortcuts
        m_shortcutManager->registerAction("camera.flyMode",
                                          "Toggle Fly Mode",
                                          "Toggle fly/walk camera mode",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_F), // F
                                          [this]() { m_renderWindow.toggleFlyMode(); });

        // Additional professional CAD shortcuts
        m_shortcutManager->registerAction("camera.orbitMode",
                                          "Orbit Mode",
                                          "Enter orbit camera mode",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_O), // O
                                          [this]() { m_renderWindow.setOrbitMode(); });

        m_shortcutManager->registerAction("camera.panMode",
                                          "Pan Mode",
                                          "Enter pan camera mode",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_P), // P
                                          [this]() { m_renderWindow.setPanMode(); });

        m_shortcutManager->registerAction("camera.zoomMode",
                                          "Zoom Mode",
                                          "Enter zoom camera mode",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_Z), // Z
                                          [this]() { m_renderWindow.setZoomMode(); });

        m_shortcutManager->registerAction("camera.resetOrientation",
                                          "Reset Orientation",
                                          "Reset camera orientation only",
                                          ShortcutContext::RenderWindow,
                                          ShortcutCombo(ImGuiKey_R, true), // Ctrl+R
                                          [this]() { m_renderWindow.resetOrientation(); });

        // Model editor node shortcuts
        m_shortcutManager->registerAction("model.autoLayout",
                                          "Auto Layout",
                                          "Automatically arrange nodes in the editor",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_L, true), // Ctrl+L
                                          [this]()
                                          {
                                              m_modelEditor.autoLayoutNodes(
                                                200.0f); // Use default distance
                                          });

        m_shortcutManager->registerAction("model.createNode",
                                          "Create Node",
                                          "Open the create node menu",
                                          ShortcutContext::ModelEditor,
                                          ShortcutCombo(ImGuiKey_G, true), // Ctrl+G
                                          [this]() { m_modelEditor.showCreateNodePopup(); });

        // Slice preview shortcuts
        m_shortcutManager->registerAction("sliceview.zoomin",
                                          "Zoom In",
                                          "Zoom in slice view",
                                          ShortcutContext::SlicePreview,
                                          ShortcutCombo(ImGuiKey_Equal, false, true), // Alt+=
                                          [this]()
                                          {
                                              if (m_isSlicePreviewVisible)
                                              {
                                                  m_sliceView.zoomIn();
                                              }
                                          });

        m_shortcutManager->registerAction("sliceview.zoomout",
                                          "Zoom Out",
                                          "Zoom out slice view",
                                          ShortcutContext::SlicePreview,
                                          ShortcutCombo(ImGuiKey_Minus, false, true), // Alt-
                                          [this]()
                                          {
                                              if (m_isSlicePreviewVisible)
                                              {
                                                  m_sliceView.zoomOut();
                                              }
                                          });

        // Slice preview wheel zoom
        m_shortcutManager->registerAction("sliceview.zoominWheel",
                                          "Zoom In (Wheel)",
                                          "Zoom in slice view using mouse wheel",
                                          ShortcutContext::SlicePreview,
                                          ShortcutCombo::fromString("WheelUp"),
                                          [this]()
                                          {
                                              if (m_isSlicePreviewVisible)
                                              {
                                                  m_sliceView.zoomIn();
                                              }
                                          });

        m_shortcutManager->registerAction("sliceview.zoomoutWheel",
                                          "Zoom Out (Wheel)",
                                          "Zoom out slice view using mouse wheel",
                                          ShortcutContext::SlicePreview,
                                          ShortcutCombo::fromString("WheelDown"),
                                          [this]()
                                          {
                                              if (m_isSlicePreviewVisible)
                                              {
                                                  m_sliceView.zoomOut();
                                              }
                                          });

        // Global UI scaling via Ctrl + Mouse Wheel
        m_shortcutManager->registerAction("view.uiScaleIncreaseWheel",
                                          "Increase UI Scale (Ctrl+Wheel)",
                                          "Increase UI scale using Ctrl+Mouse Wheel",
                                          ShortcutContext::Global,
                                          ShortcutCombo::fromString("Ctrl+WheelUp"),
                                          [this]() { m_mainView.adjustUserScale(1.10f); });

        m_shortcutManager->registerAction("view.uiScaleDecreaseWheel",
                                          "Decrease UI Scale (Ctrl+Wheel)",
                                          "Decrease UI scale using Ctrl+Mouse Wheel",
                                          ShortcutContext::Global,
                                          ShortcutCombo::fromString("Ctrl+WheelDown"),
                                          [this]() { m_mainView.adjustUserScale(1.0f / 1.10f); });

        m_shortcutManager->registerAction("sliceview.reset",
                                          "Reset View",
                                          "Reset the slice view",
                                          ShortcutContext::SlicePreview,
                                          ShortcutCombo(ImGuiKey_R), // R
                                          [this]()
                                          {
                                              if (m_isSlicePreviewVisible)
                                              {
                                                  m_sliceView.resetView();
                                              }
                                          });
    }

    void MainWindow::processShortcuts(ShortcutContext activeContext)
    {
        if (m_shortcutManager)
        {
            m_shortcutManager->processInput(activeContext);
        }
    }

    void MainWindow::showShortcutSettings()
    {
        m_shortcutSettingsDialog.show();
    }

    void MainWindow::showMeshSdfSettings()
    {
        m_meshSdfSettingsDialog.show();
    }

    void MainWindow::showGamepadSettings()
    {
        m_gamepadSettingsDialog.show();
    }

    void MainWindow::showGamepadQuickReference()
    {
        m_gamepadQuickRef.show();
    }

    void MainWindow::setMeshSdfSettings(MeshSdfSettings * settings,
                                        MeshSdfSettingsDialog::ApplyCallback applyCallback)
    {
        m_meshSdfSettingsDialog.setSettings(settings);
        m_meshSdfApplyCallback = applyCallback;
        m_meshSdfSettingsDialog.setApplyCallback(std::move(applyCallback));
        m_meshSdfSettingsDialog.setNanoVdbIssueProvider(
          [this]() -> NanoVdbBuildIssueSummary
          {
              if (!m_doc)
              {
                  return {};
              }
              return m_doc->getNanoVdbBuildIssueSummary();
          });
        m_meshSdfSettingsDialog.setMeshQualityIssueProvider(
          [this]() -> MeshQualityIssueSummary
          {
              if (!m_doc)
              {
                  return {};
              }
              return m_doc->getMeshQualityIssueSummary();
          });
    }

    void MainWindow::setVdbSupported(bool supported, std::string const & reason)
    {
        m_meshSdfSettingsDialog.setVdbSupported(supported, reason);
    }

    compute::RendererCapability MainWindow::getBackendCapabilities() const noexcept
    {
        return m_runtime ? m_runtime->getCapabilities() : compute::RendererCapability::None;
    }

    void MainWindow::setOnComputeReadyCallback(ViewCallBack callback)
    {
        m_onComputeReadyCallback = std::move(callback);
    }

    void MainWindow::showWelcomeScreen()
    {
        m_overlayOpacity = 1.0f;
        m_overlayFadeoutActive = false;
        m_welcomeScreen.show();
    }

    void MainWindow::hideWelcomeScreen()
    {
        m_welcomeScreen.hide();
    }

    void MainWindow::saveRenderSettings()
    {
        if (!m_configManager)
        {
            return;
        }

        // Save rendering settings if the selected runtime is available.
        if (m_computeAvailable && (m_core || m_runtime))
        {
            nlohmann::json renderJson;
            auto const saveSettings = [&](float const quality, std::uint32_t const flags)
            {
                auto const hasFlag = [flags](std::uint32_t const flag)
                {
                    return (flags & flag) != 0u;
                };

                renderJson["quality"] = quality;
                renderJson["showBuildPlate"] = hasFlag(RF_SHOW_BUILDPLATE);
                renderJson["cutOffObject"] = hasFlag(RF_CUT_OFF_OBJECT);
                // Keep the established key for compatibility with existing settings files.
                renderJson["sdfVisEnabled"] = hasFlag(RF_SHOW_FIELD);
                renderJson["showStack"] = hasFlag(RF_SHOW_STACK);
                renderJson["showCoordinateSystem"] = hasFlag(RF_SHOW_COORDINATE_SYSTEM);
                renderJson["fineGridEnabled"] = hasFlag(RF_SHOW_FINE_GRID);
                renderJson["translucencyEnabled"] = hasFlag(RF_ENABLE_TRANSLUCENCY);
                renderJson["ambientOcclusionEnabled"] = !hasFlag(RF_DISABLE_AO);
                renderJson["shadowsEnabled"] = !hasFlag(RF_DISABLE_SHADOWS);
                renderJson["highQualityEnabled"] = m_renderWindow.isHighQualityRenderingEnabled();
            };
#if defined(GLADIUS_ENABLE_OPENCL)
            if (m_core)
            {
                auto & renderSettings = m_core->getResourceContext()->getRenderingSettings();
                saveSettings(renderSettings.quality, static_cast<std::uint32_t>(renderSettings.flags));
            }
            else
#endif
            {
                auto const & renderSettings = m_renderWindow.getNeutralRenderSettings();
                saveSettings(renderSettings.quality, renderSettings.flags);
            }

            auto const rayMarch = m_renderWindow.getRayMarchSettings();
            renderJson["maxRaySteps"] = rayMarch.maxRaySteps;
            renderJson["previewMaxRaySteps"] = rayMarch.previewMaxRaySteps;
            renderJson["maxTravelDistanceMm"] = rayMarch.maxTravelDistanceMm;

            auto const ambientOcclusion = m_renderWindow.readActiveAmbientOcclusion();
            renderJson["aoTapCount"] = ambientOcclusion.tapCount;
            renderJson["aoStartDistanceMm"] = ambientOcclusion.startDistanceMm;
            renderJson["aoTapSpacingMm"] = ambientOcclusion.tapSpacingMm;
            renderJson["aoIntensity"] = ambientOcclusion.intensity;

            auto const shadow = m_renderWindow.readActiveShadow();
            renderJson["shadowTapCount"] = shadow.tapCount;
            renderJson["shadowSoftnessMm"] = shadow.softnessMm;
            renderJson["shadowExitThreshold"] = shadow.exitThreshold;

            auto const field = m_renderWindow.readActiveField();
            renderJson["fieldSliceThicknessMm"] = field.sliceThicknessMm;
            renderJson["fieldStackHeightMm"] = field.stackHeightMm;
            renderJson["fieldStackThicknessMm"] = field.stackThicknessMm;

            m_configManager->setValue("rendering", "settings", renderJson);
        }

        // Save UI settings (always available)
        m_configManager->setValue("ui", "userScale", m_mainView.getUserScale());
        m_configManager->setValue(
          "ui", "theme", std::string(themeIdToString(m_mainView.getCurrentTheme())));

        // Save shortcuts too
        if (m_shortcutManager)
        {
            m_shortcutManager->saveShortcuts();
        }

        // Write to disk
        m_configManager->save();

        // Log success
        m_logger->addEvent({"Settings saved", events::Severity::Info});
    }

    void MainWindow::loadRenderSettings()
    {
        if (!m_configManager)
        {
            return;
        }

        // Load UI settings that don't require compute
        float const userScale = m_configManager->getValue<float>("ui", "userScale", 1.0f);
        m_mainView.setUserScale(userScale);

        std::string const themeName =
          m_configManager->getValue<std::string>("ui", "theme", "Modern");
        m_mainView.setCurrentTheme(themeIdFromString(themeName));

        if (!m_computeAvailable)
        {
            return;
        }

        // Get render settings from config (or use default empty object if not found)
        nlohmann::json renderJson = m_configManager->getValue<nlohmann::json>(
          "rendering", "settings", nlohmann::json::object());

        // Skip if there are no saved settings
        if (!renderJson.is_object() || renderJson.empty())
        {
            return;
        }

        float quality = m_renderWindow.getNeutralRenderSettings().quality;
        std::uint32_t currentFlags = m_renderWindow.getNeutralRenderSettings().flags;
#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            auto const & renderSettings = m_core->getResourceContext()->getRenderingSettings();
            quality = renderSettings.quality;
            currentFlags = static_cast<std::uint32_t>(renderSettings.flags);
        }
#endif

        auto const readBool = [&renderJson](char const * const key, bool const defaultValue)
        {
            auto const value = renderJson.find(key);
            return value != renderJson.end() && value->is_boolean() ? value->get<bool>()
                                                                      : defaultValue;
        };

        auto const qualityValue = renderJson.find("quality");
        if (qualityValue != renderJson.end() && qualityValue->is_number())
        {
            try
            {
                auto const configuredQuality = qualityValue->get<float>();
                if (std::isfinite(configuredQuality) && configuredQuality > 0.0f)
                {
                    quality = configuredQuality;
                }
            }
            catch (nlohmann::json::exception const &)
            {
                // Ignore malformed numeric values and retain the active quality.
            }
        }

        auto const highQualityValue = renderJson.find("highQualityEnabled");
        if (highQualityValue != renderJson.end() && highQualityValue->is_boolean())
        {
            m_renderWindow.setHighQualityRenderingEnabled(highQualityValue->get<bool>());
        }

        auto rayMarch = m_renderWindow.getRayMarchSettings();
        auto const readSteps = [&renderJson](char const * key,
                                             std::uint32_t const minValue,
                                             std::uint32_t const fallback)
        {
            auto const value = renderJson.find(key);
            if (value == renderJson.end() || !value->is_number_integer())
            {
                return fallback;
            }
            try
            {
                return compute::readRayMarchSteps(value->get<std::int64_t>(), minValue, fallback);
            }
            catch (nlohmann::json::exception const &)
            {
                return fallback;
            }
        };
        rayMarch.maxRaySteps =
          readSteps("maxRaySteps", compute::MIN_RAY_STEPS, rayMarch.maxRaySteps);
        rayMarch.previewMaxRaySteps = readSteps("previewMaxRaySteps",
                                                compute::MIN_PREVIEW_RAY_STEPS,
                                                rayMarch.previewMaxRaySteps);
        auto const travelValue = renderJson.find("maxTravelDistanceMm");
        if (travelValue != renderJson.end() && travelValue->is_number())
        {
            try
            {
                auto const distance = travelValue->get<float>();
                if (std::isfinite(distance) && distance > 0.0f)
                {
                    rayMarch.maxTravelDistanceMm = distance;
                }
            }
            catch (nlohmann::json::exception const &)
            {
                // Ignore malformed numeric values and retain the active distance.
            }
        }
        m_renderWindow.setRayMarchSettings(rayMarch);

        auto ambientOcclusion = m_renderWindow.readActiveAmbientOcclusion();
        ambientOcclusion.tapCount = readSteps("aoTapCount",
                                              compute::MIN_AO_TAPS,
                                              ambientOcclusion.tapCount);
        auto const readFloat = [&renderJson](char const * key, float const fallback)
        {
            auto const value = renderJson.find(key);
            if (value == renderJson.end() || !value->is_number())
            {
                return fallback;
            }
            try
            {
                return value->get<float>();
            }
            catch (nlohmann::json::exception const &)
            {
                return fallback;
            }
        };
        ambientOcclusion.startDistanceMm =
          readFloat("aoStartDistanceMm", ambientOcclusion.startDistanceMm);
        ambientOcclusion.tapSpacingMm = readFloat("aoTapSpacingMm", ambientOcclusion.tapSpacingMm);
        ambientOcclusion.intensity = readFloat("aoIntensity", ambientOcclusion.intensity);
        // A settings file predating the toggle keeps whatever the running view has.
        ambientOcclusion.fastTapCount = ambientOcclusion.tapCount;
        ambientOcclusion.fastTapSpacingMm = ambientOcclusion.tapSpacingMm;
        m_renderWindow.applyActiveAmbientOcclusion(ambientOcclusion);

        auto shadow = m_renderWindow.readActiveShadow();
        auto const readShadowSteps =
          [&renderJson](char const * key, std::uint32_t const fallback)
        {
            auto const value = renderJson.find(key);
            if (value == renderJson.end() || !value->is_number_integer())
            {
                return fallback;
            }
            try
            {
                return compute::readShadowTaps(
                  value->get<std::int64_t>(), compute::MIN_SHADOW_TAPS, fallback);
            }
            catch (nlohmann::json::exception const &)
            {
                return fallback;
            }
        };
        shadow.tapCount = readShadowSteps("shadowTapCount", shadow.tapCount);
        shadow.softnessMm = readFloat("shadowSoftnessMm", shadow.softnessMm);
        shadow.exitThreshold = readFloat("shadowExitThreshold", shadow.exitThreshold);
        // A settings file predating the fast tier keeps whatever the running view has.
        shadow.fastTapCount = shadow.tapCount;
        shadow.fastSoftnessMm = shadow.softnessMm;
        shadow.fastExitThreshold = shadow.exitThreshold;
        m_renderWindow.applyActiveShadow(shadow);

        auto field = m_renderWindow.readActiveField();
        field.sliceThicknessMm = readFloat("fieldSliceThicknessMm", field.sliceThicknessMm);
        field.stackHeightMm = readFloat("fieldStackHeightMm", field.stackHeightMm);
        field.stackThicknessMm = readFloat("fieldStackThicknessMm", field.stackThicknessMm);
        m_renderWindow.applyActiveField(field);

        auto persistentFlags = currentFlags;
        auto const applyFlag = [&persistentFlags](std::uint32_t const flag, bool const enabled)
        {
            if (enabled)
            {
                persistentFlags |= flag;
            }
            else
            {
                persistentFlags &= ~flag;
            }
        };
        applyFlag(RF_SHOW_BUILDPLATE,
                  readBool("showBuildPlate", (currentFlags & RF_SHOW_BUILDPLATE) != 0u));
        applyFlag(RF_CUT_OFF_OBJECT,
                  readBool("cutOffObject", (currentFlags & RF_CUT_OFF_OBJECT) != 0u));
        applyFlag(RF_SHOW_FIELD,
                  readBool("sdfVisEnabled", (currentFlags & RF_SHOW_FIELD) != 0u));
        applyFlag(RF_SHOW_STACK,
                  readBool("showStack", (currentFlags & RF_SHOW_STACK) != 0u));
        applyFlag(RF_SHOW_COORDINATE_SYSTEM,
                  readBool("showCoordinateSystem",
                           (currentFlags & RF_SHOW_COORDINATE_SYSTEM) != 0u));
        applyFlag(RF_SHOW_FINE_GRID,
                  readBool("fineGridEnabled", (currentFlags & RF_SHOW_FINE_GRID) != 0u));
        applyFlag(RF_ENABLE_TRANSLUCENCY,
                  readBool("translucencyEnabled", (currentFlags & RF_ENABLE_TRANSLUCENCY) != 0u));
        auto const ambientOcclusionValue = renderJson.find("ambientOcclusionEnabled");
        auto const ambientOcclusionEnabled =
          ambientOcclusionValue != renderJson.end() && ambientOcclusionValue->is_boolean()
            ? ambientOcclusionValue->get<bool>()
            : (persistentFlags & RF_DISABLE_AO) == 0u;
        applyFlag(RF_DISABLE_AO, !ambientOcclusionEnabled);

        auto const shadowsValue = renderJson.find("shadowsEnabled");
        auto const shadowsEnabled = shadowsValue != renderJson.end() && shadowsValue->is_boolean()
                                      ? shadowsValue->get<bool>()
                                      : (persistentFlags & RF_DISABLE_SHADOWS) == 0u;
        applyFlag(RF_DISABLE_SHADOWS, !shadowsEnabled);

#if defined(GLADIUS_ENABLE_OPENCL)
        if (m_core)
        {
            auto & renderSettings = m_core->getResourceContext()->getRenderingSettings();
            renderSettings.quality = quality;
            renderSettings.flags = static_cast<int>(persistentFlags);
        }
        else
#endif
        {
            auto & renderSettings = m_renderWindow.getNeutralRenderSettings();
            renderSettings.quality = quality;
            renderSettings.flags = persistentFlags;
            // The widgets draw against plain bools, so keep their caches in step with the flags.
            renderSettings.ambientOcclusionEnabled = ambientOcclusionEnabled;
            renderSettings.shadowsEnabled = shadowsEnabled;
            renderSettings.fieldOverlayEnabled = (persistentFlags & RF_SHOW_FIELD) != 0u;
            renderSettings.stackOverlayEnabled = (persistentFlags & RF_SHOW_STACK) != 0u;
        }
        m_renderWindow.setRenderQuality(quality);

        // Log success
        m_logger->addEvent({"Rendering settings loaded", events::Severity::Info});
    }

    bool MainWindow::renderRayMarchSettingsSection(float const itemWidth)
    {
        if (!ImGui::CollapsingHeader("Ray Marching"))
        {
            return false;
        }
        auto config = m_renderWindow.getRayMarchSettings();
        if (!renderRayMarchControls(config, itemWidth))
        {
            return false;
        }
        m_renderWindow.setRayMarchSettings(config);
        return true;
    }

    bool MainWindow::renderAmbientOcclusionSettingsSection(float const itemWidth)
    {
        if (!ImGui::CollapsingHeader("Ambient Occlusion"))
        {
            return false;
        }
        auto & neutral = m_renderWindow.getNeutralRenderSettings();
        if (!renderAmbientOcclusionControls(neutral, neutral.ambientOcclusionEnabled, itemWidth))
        {
            return false;
        }
        compute::setAmbientOcclusionEnabled(neutral, neutral.ambientOcclusionEnabled);
        m_renderWindow.applyActiveAmbientOcclusion(compute::readAmbientOcclusion(neutral));
        return true;
    }

    bool MainWindow::renderShadowSettingsSection(float const itemWidth)
    {
        if (!ImGui::CollapsingHeader("Shadows"))
        {
            return false;
        }
        auto & neutral = m_renderWindow.getNeutralRenderSettings();
        if (!renderShadowControls(neutral, itemWidth))
        {
            return false;
        }
        compute::setShadowEnabled(neutral, neutral.shadowsEnabled);
        m_renderWindow.applyActiveShadow(compute::readShadow(neutral));
        return true;
    }

    bool MainWindow::renderFieldSettingsSection(float const itemWidth)
    {
        if (!ImGui::CollapsingHeader("Fields"))
        {
            return false;
        }
        auto & neutral = m_renderWindow.getNeutralRenderSettings();
        if (!renderFieldControls(neutral, itemWidth))
        {
            return false;
        }
        m_renderWindow.applyActiveField(compute::readField(neutral));
        return true;
    }

    bool MainWindow::renderTranslucencySettingsSection(float const itemWidth)
    {
        if (!ImGui::CollapsingHeader("Translucency"))
        {
            return false;
        }
        auto config = m_renderWindow.readActiveTranslucency();
        if (!renderTranslucencyControls(config, itemWidth))
        {
            return false;
        }
        m_renderWindow.applyActiveTranslucency(config);
        return true;
    }
}
