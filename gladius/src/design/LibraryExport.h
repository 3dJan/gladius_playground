#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace gladius
{
    class Document;
}

namespace gladius::design
{
    /// @brief One reusable function to write into the user library
    struct LibraryExportRequest
    {
        std::uint32_t functionId = 0;
        std::string category;
        std::string name;
        std::string description;
        std::vector<std::string> tags;
        /// @brief Replace an existing entry with the same category/name
        bool overwrite = false;
    };

    struct LibraryExportResult
    {
        bool success = false;
        std::string error;
        std::filesystem::path path;
    };

    /**
     * @brief Non-destructively export one function of the open document into the user library
     * @details The document is not modified. The entry is written as a standalone 3MF with library
     *          metadata, the tagged function resource id, and an optional thumbnail. Shared by the
     *          `export_library_item` tool and the orchestrator's freeze step so both produce
     *          identical entries.
     * @param thumbnailPng Optional package thumbnail; empty skips it
     */
    [[nodiscard]] LibraryExportResult
    exportFunctionToLibrary(Document & document,
                            LibraryExportRequest const & request,
                            std::vector<std::byte> const & thumbnailPng = {});
} // namespace gladius::design
