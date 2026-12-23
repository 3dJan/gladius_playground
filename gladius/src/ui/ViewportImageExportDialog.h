#pragma once

#include "ExportState.h"
#include "FileDialogService.h"
#include "io/MeshExportJob.h"
#include "io/ViewportImageExport.h"

#include <filesystem>
#include <memory>
#include <string>

namespace gladius
{
    class Document;
}

namespace gladius::compute
{
    class IBackendRuntime;
}

namespace gladius::ui
{
    class RenderWindow;

    class ViewportImageExportDialog final
    {
      public:
        ~ViewportImageExportDialog();

        void setExportState(ExportState * exportState) noexcept;
        void show(std::filesystem::path suggestedFilename = {});
        void render(std::shared_ptr<Document> const & document,
                    RenderWindow & renderWindow,
                    compute::IBackendRuntime * runtime);

        [[nodiscard]] bool isVisible() const noexcept;
        [[nodiscard]] bool isBusy() const;

      private:
        void startExport(std::shared_ptr<Document> const & document,
                         RenderWindow & renderWindow,
                         compute::IBackendRuntime * runtime,
                         io::ViewportImageDimensions dimensions,
                         std::filesystem::path outputPath);
        void pollExportJob();
        void deliverBrowserDownload();

        AsyncFileDialog m_fileDialog;
        std::unique_ptr<io::MeshExportJob> m_exportJob;
        std::filesystem::path m_suggestedFilename;
        std::filesystem::path m_outputPath;
        std::string m_downloadName;
        std::string m_statusMessage;
        std::string m_errorMessage;
        ExportState * m_exportState{nullptr};
        io::ViewportImageDimensions m_pendingDimensions{1920u, 1080u};
        int m_resolutionPreset{0};
        int m_customWidth{1920};
        int m_customHeight{1080};
        bool m_visible{false};
        bool m_exportInProgress{false};
    };
} // namespace gladius::ui
