#include "ViewportImageExportDialog.h"

#include "../Document.h"
#include "../FileSystemUtils.h"
#include "BrowserDownload.h"
#include "RenderWindow.h"
#include "compute/ApplicationComputeRuntime.h"
#include "imgui.h"

#if defined(GLADIUS_ENABLE_OPENCL)
#include "compute/ComputeCore.h"
#endif

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <system_error>
#include <utility>

namespace gladius::ui
{
    namespace
    {
        constexpr std::array<char const *, 4> RESOLUTION_LABELS{
          "Full HD (1920 x 1080)",
          "QHD (2560 x 1440)",
          "4K UHD (3840 x 2160)",
          "Custom"};
        constexpr std::array<io::ViewportImageDimensions, 3> PRESET_DIMENSIONS{
          io::ViewportImageDimensions{1920u, 1080u},
          io::ViewportImageDimensions{2560u, 1440u},
          io::ViewportImageDimensions{3840u, 2160u}};

#ifdef __EMSCRIPTEN__
        constexpr bool IS_BROWSER_BUILD = true;
#else
        constexpr bool IS_BROWSER_BUILD = false;
#endif

        [[nodiscard]] std::filesystem::path browserOutputPath()
        {
            auto const directory = getAppDir() / "browser-downloads";
            std::filesystem::create_directories(directory);
            return directory / "viewport-image.png";
        }

        [[nodiscard]] std::string pngFilename(std::filesystem::path filename)
        {
            if (filename.empty())
            {
                filename = "viewport.png";
            }
            filename = filename.filename();
            if (filename.extension() != ".png")
            {
                filename.replace_extension(".png");
            }
            return filename.string();
        }

        [[nodiscard]] std::filesystem::path withPngExtension(std::filesystem::path filename)
        {
            if (filename.extension() != ".png")
            {
                filename.replace_extension(".png");
            }
            return filename;
        }
    }

    ViewportImageExportDialog::~ViewportImageExportDialog()
    {
        if (m_exportJob)
        {
            m_exportJob->requestCancellation();
        }
        if (m_exportInProgress && m_exportState != nullptr)
        {
            m_exportState->endExport();
        }
    }

    void ViewportImageExportDialog::setExportState(ExportState * exportState) noexcept
    {
        m_exportState = exportState;
    }

    void ViewportImageExportDialog::show(std::filesystem::path suggestedFilename)
    {
        m_visible = true;
        if (!suggestedFilename.empty())
        {
            m_suggestedFilename = std::move(suggestedFilename);
        }
        if (!m_exportInProgress)
        {
            m_statusMessage.clear();
            m_errorMessage.clear();
        }
    }

    void ViewportImageExportDialog::render(std::shared_ptr<Document> const & document,
                                           RenderWindow & renderWindow,
                                           compute::IBackendRuntime * runtime)
    {
        pollExportJob();
        if (auto const result = m_fileDialog.checkResult();
            result.has_value() && result->has_value())
        {
            startExport(document,
                        renderWindow,
                        runtime,
                        m_pendingDimensions,
                        **result);
        }
        else if (result.has_value() && !result->has_value())
        {
            m_statusMessage = "Save dialog cancelled.";
            m_errorMessage.clear();
        }

        if (!m_visible)
        {
            return;
        }

        ImGui::SetNextWindowSize(ImVec2(500.0F, 0.0F), ImGuiCond_FirstUseEver);
        if (!ImGui::Begin("Export Viewport Image", &m_visible))
        {
            ImGui::End();
            return;
        }

        ImGui::TextWrapped(
          "The current camera pose is preserved. Output dimensions set the aspect ratio; rendering "
          "uses 1.4x supersampling, analytic ray marching, full-quality shadows, and ambient occlusion.");
        ImGui::Separator();

        ImGui::BeginDisabled(m_exportInProgress || m_fileDialog.isActive());
        ImGui::Combo("Resolution", &m_resolutionPreset, RESOLUTION_LABELS.data(),
                     static_cast<int>(RESOLUTION_LABELS.size()));
        auto dimensions = m_resolutionPreset >= 0 &&
                                  m_resolutionPreset < static_cast<int>(PRESET_DIMENSIONS.size())
                            ? PRESET_DIMENSIONS[static_cast<std::size_t>(m_resolutionPreset)]
                            : io::ViewportImageDimensions{
                                .width = m_customWidth > 0
                                           ? static_cast<std::uint32_t>(m_customWidth)
                                           : 0u,
                                .height = m_customHeight > 0
                                            ? static_cast<std::uint32_t>(m_customHeight)
                                            : 0u};
        if (m_resolutionPreset == static_cast<int>(PRESET_DIMENSIONS.size()))
        {
            ImGui::InputInt("Width", &m_customWidth, 128, 512);
            ImGui::InputInt("Height", &m_customHeight, 128, 512);
            dimensions = {.width = m_customWidth > 0
                                     ? static_cast<std::uint32_t>(m_customWidth)
                                     : 0u,
                          .height = m_customHeight > 0
                                      ? static_cast<std::uint32_t>(m_customHeight)
                                      : 0u};
        }
        ImGui::EndDisabled();

        bool const validDimensions = io::isValidViewportImageDimensions(dimensions);
        if (validDimensions)
        {
            ImGui::Text("Output: %u x %u", dimensions.width, dimensions.height);
        }
        else
        {
            ImGui::TextColored(ImVec4(1.0F, 0.35F, 0.3F, 1.0F),
                               "Choose dimensions from 1 x 1 up to 7680 x 4320.");
        }

        if (m_exportInProgress && m_exportJob)
        {
            auto const status = m_exportJob->getStatus();
            ImGui::ProgressBar(static_cast<float>(std::clamp(status.progress, 0.0, 1.0)),
                               ImVec2(-1.0F, 0.0F));
            ImGui::TextWrapped("%s", status.phase.c_str());
            if (status.state == io::MeshExportJobState::Cancelling)
            {
                ImGui::BeginDisabled();
                ImGui::Button("Cancelling...");
                ImGui::EndDisabled();
            }
            else if (ImGui::Button("Cancel Export"))
            {
                m_exportJob->requestCancellation();
                if (m_exportState != nullptr)
                {
                    m_exportState->requestCancellation();
                }
            }
        }
        else if (m_fileDialog.isActive())
        {
            ImGui::TextDisabled("Waiting for the save-file dialog...");
        }
        else
        {
            bool const unavailable = !document || runtime == nullptr || !runtime->isAvailable() ||
                                     !validDimensions || m_exportInProgress;
            ImGui::BeginDisabled(unavailable);
            if (IS_BROWSER_BUILD)
            {
                if (ImGui::Button("Download PNG"))
                {
                    try
                    {
                        startExport(document,
                                    renderWindow,
                                    runtime,
                                    dimensions,
                                    browserOutputPath());
                    }
                    catch (std::exception const & error)
                    {
                        m_errorMessage = error.what();
                    }
                }
            }
            else if (ImGui::Button("Export PNG..."))
            {
                m_pendingDimensions = dimensions;
                auto suggestedFilename = withPngExtension(
                  m_suggestedFilename.empty() ? std::filesystem::path{"viewport.png"}
                                              : m_suggestedFilename);
                m_statusMessage.clear();
                m_errorMessage.clear();
                m_fileDialog.saveFile({"*.png"}, std::move(suggestedFilename));
            }
            ImGui::EndDisabled();
        }

        if (!document)
        {
            ImGui::TextDisabled("No active document is available for export.");
        }
        if (!m_statusMessage.empty())
        {
            ImGui::TextWrapped("%s", m_statusMessage.c_str());
        }
        if (!m_errorMessage.empty())
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0F, 0.35F, 0.3F, 1.0F));
            ImGui::TextWrapped("%s", m_errorMessage.c_str());
            ImGui::PopStyleColor();
        }

        if (!m_visible && m_exportInProgress)
        {
            m_visible = true;
        }
        ImGui::End();
    }

    bool ViewportImageExportDialog::isVisible() const noexcept
    {
        return m_visible;
    }

    bool ViewportImageExportDialog::isBusy() const
    {
        return m_fileDialog.isActive() || m_exportInProgress;
    }

    void ViewportImageExportDialog::startExport(std::shared_ptr<Document> const & document,
                                                RenderWindow & renderWindow,
                                                compute::IBackendRuntime * runtime,
                                                io::ViewportImageDimensions const dimensions,
                                                std::filesystem::path outputPath)
    {
        if (m_exportInProgress)
        {
            return;
        }

        bool exportStateStarted = false;
        try
        {
            if (!document)
            {
                throw std::runtime_error("No active document is available for viewport image export");
            }
            if (runtime == nullptr || !runtime->isAvailable())
            {
                throw std::runtime_error("The selected compute backend is unavailable");
            }
            if (!io::isValidViewportImageDimensions(dimensions))
            {
                throw std::invalid_argument("Viewport image dimensions are invalid");
            }

            auto baseRequest = renderWindow.createViewportExportRequest(dimensions.width,
                                                                        dimensions.height);
            if (!baseRequest.has_value())
            {
                throw std::runtime_error("Unable to capture the current viewport render state");
            }
            auto request =
              io::makeViewportImageRenderRequest(std::move(*baseRequest), dimensions);

#ifdef __EMSCRIPTEN__
            outputPath = browserOutputPath();
            m_downloadName = pngFilename(m_suggestedFilename);
#else
            if (outputPath.empty())
            {
                throw std::invalid_argument("No output filename was selected");
            }
            outputPath = withPngExtension(std::move(outputPath));
#endif

            if (m_exportState != nullptr)
            {
                m_exportState->beginExport("Viewport image export");
                exportStateStarted = true;
            }

            m_outputPath = outputPath;
            m_statusMessage = "Exporting " + pngFilename(outputPath) + "...";
            m_errorMessage.clear();

            if (runtime->getBackendKind() == compute::ComputeBackendKind::WebGPU)
            {
#if defined(GLADIUS_ENABLE_WEBGPU)
                auto * const session = runtime->getRenderBackendSession();
                if (session == nullptr || !session->isAvailable() ||
                    !session->hasMaterializedScene())
                {
                    throw std::runtime_error("The WebGPU renderer has no active scene");
                }
                m_exportJob = std::make_unique<io::SteppedMeshExportJob>(
                  [session,
                   request = std::move(request),
                   dimensions,
                   outputPath = std::move(outputPath)](auto shouldCancel, auto reportProgress) mutable {
                      return io::exportViewportImageWebGPUAsync(session,
                                                                std::move(request),
                                                                dimensions,
                                                                std::move(outputPath),
                                                                std::move(shouldCancel),
                                                                std::move(reportProgress));
                  });
#else
                throw std::runtime_error("WebGPU viewport image export is unavailable in this build");
#endif
            }
            else if (runtime->getBackendKind() == compute::ComputeBackendKind::OpenCL)
            {
#if defined(GLADIUS_ENABLE_OPENCL)
                auto core = runtime->getOpenCLCore();
                if (!core)
                {
                    throw std::runtime_error("The OpenCL renderer has no active compute core");
                }
                auto session = core->createRenderSession();
                m_exportJob = std::make_unique<io::AsyncMeshExportJob>(
                  [session = std::move(session),
                   request = std::move(request),
                   dimensions,
                   outputPath = std::move(outputPath)](auto const & shouldCancel,
                                                       auto const & reportProgress) mutable {
                      io::exportViewportImageOpenCL(std::move(session),
                                                    std::move(request),
                                                    dimensions,
                                                    std::move(outputPath),
                                                    shouldCancel,
                                                    reportProgress);
                  });
#else
                throw std::runtime_error("OpenCL viewport image export is unavailable in this build");
#endif
            }
            else
            {
                throw std::runtime_error("The selected compute backend cannot export viewport images");
            }

            m_exportInProgress = true;
        }
        catch (std::exception const & error)
        {
            if (exportStateStarted && m_exportState != nullptr)
            {
                m_exportState->endExport();
            }
            m_exportInProgress = false;
            m_statusMessage.clear();
            m_errorMessage = error.what();
        }
    }

    void ViewportImageExportDialog::pollExportJob()
    {
        if (!m_exportInProgress || !m_exportJob)
        {
            return;
        }

        m_exportJob->poll();
        auto const status = m_exportJob->getStatus();
        if (status.state == io::MeshExportJobState::Running ||
            status.state == io::MeshExportJobState::Cancelling)
        {
            return;
        }

        if (status.state == io::MeshExportJobState::Completed)
        {
#ifdef __EMSCRIPTEN__
            deliverBrowserDownload();
#else
            m_statusMessage = "Image exported: " + m_outputPath.string();
            m_errorMessage.clear();
#endif
        }
        else if (status.state == io::MeshExportJobState::Cancelled)
        {
            m_statusMessage = "Image export cancelled.";
            m_errorMessage.clear();
        }
        else
        {
            m_statusMessage.clear();
            m_errorMessage = status.errorMessage.empty()
                               ? "Unknown error while exporting the viewport image."
                               : status.errorMessage;
        }

#ifdef __EMSCRIPTEN__
        std::error_code error;
        std::filesystem::remove(m_outputPath, error);
#endif

        m_exportInProgress = false;
        m_exportJob.reset();
        if (m_exportState != nullptr)
        {
            m_exportState->endExport();
        }
    }

    void ViewportImageExportDialog::deliverBrowserDownload()
    {
        std::error_code error;
        bool const exists = std::filesystem::exists(m_outputPath, error);
        auto const size = exists && !error ? std::filesystem::file_size(m_outputPath, error) : 0u;
        if (error || !exists || size == 0u)
        {
            m_statusMessage.clear();
            m_errorMessage = "Viewport image export finished without a valid PNG file.";
            return;
        }

        if (!startBrowserDownload(m_outputPath, m_downloadName, "image/png"))
        {
            m_statusMessage.clear();
            m_errorMessage = "The browser did not start the PNG download.";
            return;
        }

        m_statusMessage = "Download started: " + m_downloadName;
        m_errorMessage.clear();
    }
} // namespace gladius::ui
