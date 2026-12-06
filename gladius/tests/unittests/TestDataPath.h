#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace gladius::tests
{
    /// @brief Resolve a fixture path under `testdata/` regardless of the working directory
    [[nodiscard]] inline std::filesystem::path
      resolveTestDataPath(std::filesystem::path const & relativePath)
    {
        namespace fs = std::filesystem;

        if (fs::exists(relativePath))
        {
            return relativePath;
        }

        // Strip a leading "testdata/" prefix so callers can pass either "testdata/foo.3mf" or "foo.3mf".
        fs::path subPath = relativePath;
        auto it = relativePath.begin();
        if (it != relativePath.end() && *it == "testdata")
        {
            subPath.clear();
            ++it;
            for (; it != relativePath.end(); ++it)
            {
                subPath /= *it;
            }
        }

        fs::path const thisDir = fs::path{__FILE__}.parent_path();
        std::vector<fs::path> const roots = {
          fs::path{"testdata"},
          fs::path{"tests/unittests/testdata"},
          fs::path{"gladius/tests/unittests/testdata"},
          fs::path{"out/build/linux-releaseWithDebug/tests/unittests/testdata"},
          fs::path{"gladius/out/build/linux-releaseWithDebug/tests/unittests/testdata"},
          thisDir / "testdata",
          thisDir.parent_path().parent_path() / "out/build/linux-releaseWithDebug/tests/unittests/testdata"};

        for (fs::path const & root : roots)
        {
            fs::path candidate = root / subPath;
            if (fs::exists(candidate))
            {
                return candidate;
            }
        }
        return relativePath;
    }
} // namespace gladius::tests
