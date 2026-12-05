#include "LibraryExport.h"

#include "../Document.h"
#include "../FileSystemUtils.h"
#include "../io/3mf/Lib3mfLoader.h"
#include "../io/3mf/LibraryMetadata.h"
#include "../nodes/Assembly.h"

#include <algorithm>
#include <exception>

namespace gladius::design
{
    LibraryExportResult exportFunctionToLibrary(Document & document,
                                                LibraryExportRequest const & request,
                                                std::vector<std::byte> const & thumbnailPng)
    {
        LibraryExportResult result;
        if (!document.getAssembly() || !document.get3mfModel())
        {
            result.error = "No active document";
            return result;
        }
        if (request.functionId == 0 || request.category.empty() || request.name.empty())
        {
            result.error = "functionId, category, and name are required";
            return result;
        }

        auto const assembly = document.getAssembly();
        bool functionExists = false;
        {
            // Token: the lookup must not race with function-map mutations.
            auto const assemblyToken = document.waitForAssemblyToken();
            functionExists =
              assembly->getFunctions().find(request.functionId) != assembly->getFunctions().end();
        }
        if (!functionExists)
        {
            result.error = "Function ID not found in active document";
            return result;
        }

        std::filesystem::path const targetDir = getUserLibraryDir() / request.category;
        std::filesystem::path const targetPath = targetDir / (request.name + ".3mf");
        std::error_code ec;
        if (std::filesystem::exists(targetPath, ec) && !request.overwrite)
        {
            // Naming the existing entry tells the model the goal is already met, so it moves on
            // instead of retrying the export for several more turns.
            result.error = "Library item already exists at " + targetPath.string()
                           + ". The component is already reusable: import_library_item to use it, "
                             "or call export_library_item again with overwrite=true only if the "
                             "geometry actually changed.";
            return result;
        }

        try
        {
            std::filesystem::create_directories(targetDir, ec);
            std::filesystem::path const tempPath =
              std::filesystem::temp_directory_path()
              / ("gladius_lib_export_" + std::to_string(request.functionId) + ".3mf");

            document.update3mfModel();
            {
                auto writer = document.get3mfModel()->QueryWriter("3mf");
                writer->WriteToFile(tempPath.string());
            }

            auto wrapper = io::loadLib3mfScoped();
            auto exportedModel = wrapper->CreateModel();
            {
                auto reader = exportedModel->QueryReader("3mf");
                reader->ReadFromFile(tempPath.string());
            }

            io::LibraryMetadata meta;
            meta.libraryFunctions =
              io::serializeResourceIds({static_cast<Lib3MF_uint32>(request.functionId)});
            meta.libraryDescription = request.description;
            for (std::size_t i = 0; i < request.tags.size(); ++i)
            {
                if (i > 0)
                {
                    meta.libraryTags += ",";
                }
                meta.libraryTags += request.tags[i];
            }
            io::writeLibraryMetadata(exportedModel, meta);

            if (!thumbnailPng.empty())
            {
                std::vector<Lib3MF_uint8> buffer(thumbnailPng.size());
                std::transform(thumbnailPng.begin(),
                               thumbnailPng.end(),
                               buffer.begin(),
                               [](std::byte value) { return static_cast<Lib3MF_uint8>(value); });
                if (exportedModel->HasPackageThumbnailAttachment())
                {
                    exportedModel->RemovePackageThumbnailAttachment();
                }
                auto thumbnail = exportedModel->CreatePackageThumbnailAttachment();
                thumbnail->ReadFromBuffer(buffer);
            }

            {
                auto writer = exportedModel->QueryWriter("3mf");
                writer->WriteToFile(targetPath.string());
            }
            std::filesystem::remove(tempPath, ec);

            result.success = true;
            result.path = targetPath;
            return result;
        }
        catch (std::exception const & ex)
        {
            result.error = ex.what();
            return result;
        }
    }
} // namespace gladius::design
