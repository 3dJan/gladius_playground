#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace gladius
{
    /// @brief Checks whether a path exists without throwing.
    /// Paths that the operating system cannot query (for example a component longer
    /// than the maximum filename length) are reported as non-existing instead of
    /// raising std::filesystem::filesystem_error.
    /// @param path Path to test.
    /// @return true if the path exists.
    bool fileExists(std::filesystem::path const & path);

    /// @brief Checks whether a path is a valid filename that can be handled by the OS.
    /// Rejects empty paths, path components longer than the maximum filename length
    /// and data URLs, which are never files on disk.
    /// @param path Path to test.
    /// @return true if the path can be used as a filename.
    bool isValidFilename(std::filesystem::path const & path);

    /// @brief Checks whether a filename has one of the given extensions.
    /// Comparison is case-insensitive and uses the last extension of the filename
    /// (".model.3mf" therefore matches ".3mf").
    /// @param path Path or filename to test.
    /// @param extensions Extensions to accept, each including the leading dot.
    /// @return true if the filename has one of the given extensions.
    bool hasExtension(std::filesystem::path const & path,
                      std::vector<std::string> const & extensions);

    /// @brief Checks whether a file can be loaded as a document.
    /// Accepts 3MF files and, in builds with OpenCL/OpenVDB support, VDB files.
    /// Invalid filenames are never supported.
    /// @param path Path to test.
    /// @return true if the file can be loaded as a document.
    bool isSupportedDocumentFile(std::filesystem::path const & path);

    /// @brief Returns the directory containing the running executable.
    std::filesystem::path getAppDir();

    /// @brief Returns the shipped (read-only) library directory: <appDir>/library.
    /// Browser builds use CMRC resources and materialize them into the user library.
    std::filesystem::path getShippedLibraryDir();

    /// @brief Returns the per-user library directory: ~/.local/share/gladius/library
    /// (or /gladius/user-library in browser builds).
    /// Creates the directory if it does not exist.
    std::filesystem::path getUserLibraryDir();

    /// @brief Copies files from a source directory into a target directory.
    /// Existing target files are never overwritten. Sub-folder structure is preserved.
    /// @param source Source directory to copy from.
    /// @param target Target directory to copy into.
    /// @return The number of files that were copied.
    [[nodiscard]] std::size_t syncLibraryDirectory(
      std::filesystem::path const & source,
      std::filesystem::path const & target);

    /// @brief Copies new files from the shipped library into the user library.
    /// Existing user files are never overwritten. Sub-folder structure is preserved.
    /// @return The number of files that were copied.
    [[nodiscard]] std::size_t syncShippedLibrary();

    /// @brief Copies CMRC-bundled example 3MFs into a directory for path-based loading.
    /// Existing target files are never overwritten; nested paths are preserved.
    /// @param target Destination examples directory.
    /// @return The number of files that were copied.
    [[nodiscard]] std::size_t syncEmbeddedExamples(std::filesystem::path const & target);

    /// @brief Returns the bin directory for soft-deleted library entries: <userLib>/.bin
    std::filesystem::path getBinDir();

    /// @brief Checks whether a library entry is a shipped entry (or synced copy).
    /// Returns true if a file with the same category/name exists in the shipped library dir.
    /// @param category Category subdirectory name (e.g., "primitives").
    /// @param name Entry name without extension (e.g., "sphere").
    bool isShippedEntry(std::string const & category, std::string const & name);

    /// @brief Returns a non-colliding path in the given directory by appending _1, _2, etc.
    /// If the base path does not exist, returns it unchanged.
    /// @param directory Target directory.
    /// @param stem Filename stem (e.g., "sphere").
    /// @param extension File extension including dot (e.g., ".3mf").
    /// @return A path that does not yet exist on disk.
    std::filesystem::path disambiguateFilename(std::filesystem::path const & directory,
                                               std::string const & stem,
                                               std::string const & extension);

    /// @brief Returns the full path to the currently running executable.
    std::filesystem::path getExecutablePath();

    /// @brief Opens a file in a new (detached) instance of Gladius.
    /// @param filePath The file to open.
    /// @return true if the process was spawned successfully.
    bool openFileInNewInstance(std::filesystem::path const & filePath);
}
