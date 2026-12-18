#include "FileSystemUtils.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <system_error>
#include <sys/stat.h>
#include <sys/types.h>
#include <cmrc/cmrc.hpp>
#ifndef _MSVC_LANG
#include <unistd.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif
#include <sago/platform_folders.h>

CMRC_DECLARE(gladius_resources);

namespace gladius
{
    namespace
    {
        constexpr char const * EMBEDDED_LIBRARY_ROOT = "library";
        constexpr char const * EMBEDDED_EXAMPLES_ROOT = "examples";

#ifdef _WIN32
        /// @brief Longest single filename component the Windows file systems accept.
        /// Windows has no NAME_MAX, so the NTFS/FAT limit is used instead.
        constexpr std::size_t MAX_FILENAME_COMPONENT = 255;
#else
        constexpr std::size_t MAX_FILENAME_COMPONENT = static_cast<std::size_t>(NAME_MAX);
#endif

        std::size_t syncEmbeddedThreeMfFiles(std::string const & resourceRoot,
                                             std::filesystem::path const & target)
        {
            auto const resources = cmrc::gladius_resources::get_filesystem();
            if (!resources.is_directory(resourceRoot))
            {
                return 0;
            }

            std::error_code error;
            std::filesystem::create_directories(target, error);
            if (error)
            {
                return 0;
            }

            std::size_t copiedCount = 0;
            auto copyDirectory = [&](auto && self,
                                     std::string const & resourceDirectory,
                                     std::filesystem::path const & targetDirectory) -> void
            {
                for (auto const entry : resources.iterate_directory(resourceDirectory))
                {
                    auto const filename = std::string(entry.filename());
                    auto const resourcePath = resourceDirectory + "/" + filename;
                    auto const targetPath = targetDirectory / filename;

                    if (entry.is_directory())
                    {
                        self(self, resourcePath, targetPath);
                        continue;
                    }

                    if (!entry.is_file() || !filename.ends_with(".3mf") ||
                        std::filesystem::exists(targetPath))
                    {
                        continue;
                    }

                    std::error_code createError;
                    std::filesystem::create_directories(targetDirectory, createError);
                    if (createError)
                    {
                        continue;
                    }

                    auto const resource = resources.open(resourcePath);
                    std::ofstream output(targetPath, std::ios::binary);
                    if (!output)
                    {
                        continue;
                    }

                    output.write(resource.begin(),
                                 static_cast<std::streamsize>(resource.size()));
                    if (output)
                    {
                        ++copiedCount;
                    }
                    else
                    {
                        std::error_code removeError;
                        std::filesystem::remove(targetPath, removeError);
                    }
                }
            };

            copyDirectory(copyDirectory, resourceRoot, target);

            return copiedCount;
        }

#ifdef __EMSCRIPTEN__
        std::size_t syncEmbeddedLibrary(std::filesystem::path const & target)
        {
            return syncEmbeddedThreeMfFiles(EMBEDDED_LIBRARY_ROOT, target);
        }
#endif
    }

    std::filesystem::path getAppDir()
    {
#ifdef __EMSCRIPTEN__
        // Emscripten has no /proc/self/exe; return a stable virtual path.
        return std::filesystem::path{"/gladius"};
#elif defined(WIN32)
        char * executablePath;
        if (_get_pgmptr(&executablePath) != 0)
        {
            return {};
        }
        return std::filesystem::path{executablePath}.parent_path();
#elif defined(__APPLE__)
        // macOS has no /proc/self/exe; _NSGetExecutablePath resolves the running binary.
        char executablePath[PATH_MAX];
        uint32_t bufferSize = static_cast<uint32_t>(sizeof(executablePath));
        if (_NSGetExecutablePath(executablePath, &bufferSize) != 0)
        {
            return {};
        }
        return std::filesystem::path{executablePath}.parent_path();
#else
        char executablePath[PATH_MAX];
        ssize_t len = ::readlink("/proc/self/exe", executablePath, sizeof(executablePath));
        if (len == -1 || len >= sizeof(executablePath))
            len = 0;
        executablePath[len] = '\0';

        return std::filesystem::path{executablePath}.parent_path();
#endif
    }

    bool fileExists(std::filesystem::path const & path)
    {
        std::error_code ec;
        return std::filesystem::exists(path, ec) && !ec;
    }

    bool isValidFilename(std::filesystem::path const & path)
    {
        auto const asString = path.string();
        if (asString.empty() || asString.starts_with("data:"))
        {
            return false;
        }
        if (path.filename().empty())
        {
            return false;
        }
#ifndef __EMSCRIPTEN__
        // A component longer than the OS limit cannot be queried or opened and makes
        // std::filesystem::status() fail with "File name too long".
        for (auto const & component : path)
        {
            if (component.string().size() > MAX_FILENAME_COMPONENT)
            {
                return false;
            }
        }
#endif
        return true;
    }

    bool hasExtension(std::filesystem::path const & path,
                      std::vector<std::string> const & extensions)
    {
        auto actual = path.extension().string();
        std::transform(actual.begin(), actual.end(), actual.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return std::any_of(extensions.begin(), extensions.end(),
                           [&actual](std::string const & extension)
                           {
                               return extension.size() == actual.size() &&
                                      std::equal(extension.begin(), extension.end(), actual.begin(),
                                                 [](char lhs, char rhs)
                                                 {
                                                     return std::tolower(static_cast<unsigned char>(lhs)) == rhs;
                                                 });
                           });
    }

    bool isSupportedDocumentFile(std::filesystem::path const & path)
    {
        if (!isValidFilename(path))
        {
            return false;
        }
        if (hasExtension(path, {".3mf"}))
        {
            return true;
        }
#if defined(GLADIUS_ENABLE_OPENCL) && defined(GLADIUS_ENABLE_OPENVDB)
        return hasExtension(path, {".vdb"});
#else
        return false;
#endif
    }

    std::filesystem::path getShippedLibraryDir()
    {
        return getAppDir() / "library";
    }

    std::filesystem::path getUserLibraryDir()
    {
#ifdef __EMSCRIPTEN__
    // Keep user entries separate from the read-only library embedded with CMRC.
    // MEMFS is session-local unless persistence is added.
    auto const dir = std::filesystem::path{"/gladius/user-library"};
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return dir;
#else
        // Benchmarks and tests use a hermetic sandbox instead of the developer's library.
        char const * const override = std::getenv("GLADIUS_USER_LIBRARY_DIR");
        auto const dir = override != nullptr && *override != '\0'
          ? std::filesystem::path{override}
          : std::filesystem::path{sago::getDataHome()} / "gladius" / "library";

        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        // Silently ignore errors — the caller will notice if the dir is missing.
        return dir;
#endif
    }

    std::size_t syncLibraryDirectory(
      std::filesystem::path const & source,
      std::filesystem::path const & target)
    {
        if (!std::filesystem::exists(source) ||
            !std::filesystem::is_directory(source))
        {
            return 0;
        }

        std::size_t copiedCount = 0;

        for (auto const & entry :
             std::filesystem::recursive_directory_iterator(source))
        {
            auto const relativePath =
              std::filesystem::relative(entry.path(), source);
            auto const targetPath = target / relativePath;

            if (entry.is_directory())
            {
                std::error_code ec;
                std::filesystem::create_directories(targetPath, ec);
            }
            else if (entry.is_regular_file() &&
                     !std::filesystem::exists(targetPath))
            {
                std::error_code ec;
                std::filesystem::create_directories(targetPath.parent_path(), ec);
                std::filesystem::copy_file(
                  entry.path(),
                  targetPath,
                  std::filesystem::copy_options::skip_existing,
                  ec);
                if (!ec)
                {
                    ++copiedCount;
                }
            }
        }

        return copiedCount;
    }

    std::size_t syncShippedLibrary()
    {
#ifdef __EMSCRIPTEN__
        return syncEmbeddedLibrary(getUserLibraryDir());
#else
        return syncLibraryDirectory(getShippedLibraryDir(), getUserLibraryDir());
#endif
    }

    std::size_t syncEmbeddedExamples(std::filesystem::path const & target)
    {
        return syncEmbeddedThreeMfFiles(EMBEDDED_EXAMPLES_ROOT, target);
    }

    std::filesystem::path getBinDir()
    {
        return getUserLibraryDir() / ".bin";
    }

    bool isShippedEntry(std::string const & category, std::string const & name)
    {
#ifdef __EMSCRIPTEN__
        auto const resources = cmrc::gladius_resources::get_filesystem();
        return resources.is_file(std::string(EMBEDDED_LIBRARY_ROOT) + "/" + category + "/" +
                                 name + ".3mf");
#else
        auto const shippedPath = getShippedLibraryDir() / category / (name + ".3mf");
        return std::filesystem::exists(shippedPath);
#endif
    }

    std::filesystem::path disambiguateFilename(std::filesystem::path const & directory,
                                               std::string const & stem,
                                               std::string const & extension)
    {
        auto basePath = directory / (stem + extension);
        if (!std::filesystem::exists(basePath))
        {
            return basePath;
        }

        for (int i = 1; i <= 999; ++i)
        {
            auto candidate = directory / (stem + "_" + std::to_string(i) + extension);
            if (!std::filesystem::exists(candidate))
            {
                return candidate;
            }
        }

        // Practically unreachable
        throw std::runtime_error(
          "Cannot disambiguate filename: all 999 suffix slots exhausted for '" + stem + extension +
          "' in " + directory.string());
    }

    std::filesystem::path getExecutablePath()
    {
#ifdef WIN32
        char * executablePath;
        if (_get_pgmptr(&executablePath) != 0)
        {
            return {};
        }
        return std::filesystem::path{executablePath};
#else
        char executablePath[PATH_MAX];
        ssize_t len = ::readlink("/proc/self/exe", executablePath, sizeof(executablePath));
        if (len == -1 || len >= static_cast<ssize_t>(sizeof(executablePath)))
        {
            return {};
        }
        executablePath[len] = '\0';
        return std::filesystem::path{executablePath};
#endif
    }

    bool openFileInNewInstance(std::filesystem::path const & filePath)
    {
        auto const exe = getExecutablePath();
        if (exe.empty())
        {
            return false;
        }

#ifdef WIN32
        // ShellExecuteW detaches by default.
        auto const wExe = exe.wstring();
        auto const wArg = filePath.wstring();
        auto result = ShellExecuteW(nullptr, L"open", wExe.c_str(), wArg.c_str(), nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<intptr_t>(result) > 32;
#else
        pid_t const pid = fork();
        if (pid == 0)
        {
            // Child — detach from parent and exec.
            setsid();
            execl(exe.c_str(), exe.c_str(), filePath.c_str(), nullptr);
            _exit(127); // exec failed
        }
        return pid > 0;
#endif
    }
}
