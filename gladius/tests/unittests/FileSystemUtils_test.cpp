#include "EnvironmentVariableOverrides.h"
#include "FileSystemUtils.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <string>

namespace gladius::tests
{
    /// @brief Helper to create a file with optional content.
    static void createTestFile(std::filesystem::path const & path,
                               std::string const & content = "test")
    {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream ofs(path);
        ofs << content;
    }

    class SyncShippedLibrary_Test : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            m_tempDir =
              std::filesystem::temp_directory_path() / "gladius_sync_test";
            m_shipped = m_tempDir / "shipped";
            m_user = m_tempDir / "user";

            // Start clean
            std::filesystem::remove_all(m_tempDir);
            std::filesystem::create_directories(m_shipped);
            std::filesystem::create_directories(m_user);
        }

        void TearDown() override
        {
            std::filesystem::remove_all(m_tempDir);
        }

        /// @brief Run a sync from m_shipped → m_user using the real implementation.
        std::size_t syncDirs() const
        {
            return syncLibraryDirectory(m_shipped, m_user);
        }

        std::filesystem::path m_tempDir;
        std::filesystem::path m_shipped;
        std::filesystem::path m_user;
    };

    TEST_F(SyncShippedLibrary_Test,
           Sync_WithEmptyShipped_CopiesNothing)
    {
        EXPECT_EQ(syncDirs(), 0u);
    }

    TEST_F(SyncShippedLibrary_Test,
           Sync_WithNewFiles_CopiesAll)
    {
        createTestFile(m_shipped / "primitives" / "cube.3mf", "cube");
        createTestFile(m_shipped / "primitives" / "sphere.3mf", "sphere");
        createTestFile(m_shipped / "lattices" / "gyroid.3mf", "gyroid");

        EXPECT_EQ(syncDirs(), 3u);

        EXPECT_TRUE(std::filesystem::exists(m_user / "primitives" / "cube.3mf"));
        EXPECT_TRUE(
          std::filesystem::exists(m_user / "primitives" / "sphere.3mf"));
        EXPECT_TRUE(
          std::filesystem::exists(m_user / "lattices" / "gyroid.3mf"));
    }

    TEST_F(SyncShippedLibrary_Test,
           Sync_WithExistingUserFile_DoesNotOverwrite)
    {
        // Shipped version
        createTestFile(m_shipped / "primitives" / "cube.3mf", "shipped-v2");

        // User's customized version — must survive the sync
        createTestFile(m_user / "primitives" / "cube.3mf", "my-custom-cube");

        EXPECT_EQ(syncDirs(), 0u);

        // Verify user file was NOT overwritten
        std::ifstream ifs(m_user / "primitives" / "cube.3mf");
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        EXPECT_EQ(content, "my-custom-cube");
    }

    TEST_F(SyncShippedLibrary_Test,
           Sync_WithMixedExistingAndNew_CopiesOnlyNew)
    {
        createTestFile(m_shipped / "primitives" / "cube.3mf", "shipped");
        createTestFile(m_shipped / "primitives" / "sphere.3mf", "shipped");

        // User already has cube
        createTestFile(m_user / "primitives" / "cube.3mf", "user-cube");

        EXPECT_EQ(syncDirs(), 1u);

        EXPECT_TRUE(
          std::filesystem::exists(m_user / "primitives" / "sphere.3mf"));

        // cube.3mf should still be the user's version
        std::ifstream ifs(m_user / "primitives" / "cube.3mf");
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        EXPECT_EQ(content, "user-cube");
    }

    TEST_F(SyncShippedLibrary_Test,
           Sync_CalledTwice_SecondCallCopiesNothing)
    {
        createTestFile(m_shipped / "lattices" / "gyroid.3mf", "gyroid");

        EXPECT_EQ(syncDirs(), 1u);
        EXPECT_EQ(syncDirs(), 0u);
    }

    TEST_F(SyncShippedLibrary_Test,
           Sync_WithUserOnlyFiles_PreservesUserFiles)
    {
        // User has a custom file that doesn't exist in shipped
        createTestFile(m_user / "my_designs" / "custom.3mf", "custom");

        EXPECT_EQ(syncDirs(), 0u);

        EXPECT_TRUE(
          std::filesystem::exists(m_user / "my_designs" / "custom.3mf"));
    }

    TEST_F(SyncShippedLibrary_Test,
           Sync_CreatesSubdirectories)
    {
        createTestFile(
          m_shipped / "deep" / "nested" / "folder" / "item.3mf", "deep");

        EXPECT_EQ(syncDirs(), 1u);

        EXPECT_TRUE(std::filesystem::exists(
          m_user / "deep" / "nested" / "folder" / "item.3mf"));
    }

    class SyncEmbeddedExamples_Test : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            m_target = std::filesystem::temp_directory_path() /
                       "gladius_sync_embedded_examples_test";
            std::filesystem::remove_all(m_target);
        }

        void TearDown() override
        {
            std::filesystem::remove_all(m_target);
        }

        std::filesystem::path m_target;
    };

    TEST_F(SyncEmbeddedExamples_Test, Sync_CopiesEmbeddedTemplateAndIsIdempotent)
    {
        EXPECT_GT(syncEmbeddedExamples(m_target), 0u);
        EXPECT_TRUE(std::filesystem::exists(m_target / "template.3mf"));
        EXPECT_EQ(syncEmbeddedExamples(m_target), 0u);
    }

    TEST_F(SyncEmbeddedExamples_Test, Sync_DoesNotOverwriteExistingTemplate)
    {
        createTestFile(m_target / "template.3mf", "user-template");

        EXPECT_EQ(syncEmbeddedExamples(m_target), 0u);

        std::ifstream input(m_target / "template.3mf");
        std::string content((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
        EXPECT_EQ(content, "user-template");
    }

    // ────────────────────────────────────────────────────────────────
    // getBinDir tests
    // ────────────────────────────────────────────────────────────────

    TEST(GetBinDir, ReturnsPathEndingWithDotBin)
    {
        auto const binDir = getBinDir();
        EXPECT_EQ(binDir.filename().string(), ".bin");
    }

    TEST(GetBinDir, IsInsideUserLibraryDir)
    {
        auto const binDir = getBinDir();
        auto const userLib = getUserLibraryDir();
        EXPECT_EQ(binDir.parent_path(), userLib);
    }

    // ────────────────────────────────────────────────────────────────
    // isShippedEntry tests
    // ────────────────────────────────────────────────────────────────

    TEST(IsShippedEntry, NonexistentEntry_ReturnsFalse)
    {
        // A totally fabricated name that won't exist in the shipped dir
        EXPECT_FALSE(isShippedEntry("nonexistent_category_xyz", "nonexistent_entry_xyz"));
    }

    // ────────────────────────────────────────────────────────────────
    // disambiguateFilename tests
    // ────────────────────────────────────────────────────────────────

    class DisambiguateFilename_Test : public ::testing::Test
    {
      protected:
        void SetUp() override
        {
            m_tempDir =
              std::filesystem::temp_directory_path() / "gladius_disambiguate_test";
            std::filesystem::remove_all(m_tempDir);
            std::filesystem::create_directories(m_tempDir);
        }

        void TearDown() override
        {
            std::filesystem::remove_all(m_tempDir);
        }

        std::filesystem::path m_tempDir;
    };

    TEST_F(DisambiguateFilename_Test,
           NoConflict_ReturnsBasePath)
    {
        auto result = disambiguateFilename(m_tempDir, "sphere", ".3mf");
        EXPECT_EQ(result, m_tempDir / "sphere.3mf");
    }

    TEST_F(DisambiguateFilename_Test,
           OneConflict_ReturnsSuffix1)
    {
        createTestFile(m_tempDir / "sphere.3mf");
        auto result = disambiguateFilename(m_tempDir, "sphere", ".3mf");
        EXPECT_EQ(result, m_tempDir / "sphere_1.3mf");
    }

    TEST_F(DisambiguateFilename_Test,
           TwoConflicts_ReturnsSuffix2)
    {
        createTestFile(m_tempDir / "sphere.3mf");
        createTestFile(m_tempDir / "sphere_1.3mf");
        auto result = disambiguateFilename(m_tempDir, "sphere", ".3mf");
        EXPECT_EQ(result, m_tempDir / "sphere_2.3mf");
    }

    TEST(UserLibraryDir, EnvOverride_ReturnsSandboxDirectory)
    {
        // Arrange
        auto const sandbox = std::filesystem::temp_directory_path() / "gladius_user_lib_override";
        char const * const previous = std::getenv("GLADIUS_USER_LIBRARY_DIR");
        std::string const previousValue = previous != nullptr ? previous : "";
        gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", sandbox.string());

        auto const dir = getUserLibraryDir();
        auto const binDir = getBinDir();

        gladius::tests::unsetEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR");
        if (!previousValue.empty())
        {
            gladius::tests::setEnvironmentVariable("GLADIUS_USER_LIBRARY_DIR", previousValue);
        }
        std::error_code ec;
        std::filesystem::remove_all(sandbox, ec);

        // Assert
        EXPECT_EQ(dir, sandbox);
        EXPECT_EQ(binDir, sandbox / ".bin") << "The bin dir must follow the sandbox";
    }

    TEST_F(DisambiguateFilename_Test,
           GapInNumbers_UsesFirstAvailable)
    {
        createTestFile(m_tempDir / "sphere.3mf");
        // sphere_1 does not exist
        createTestFile(m_tempDir / "sphere_2.3mf");
        auto result = disambiguateFilename(m_tempDir, "sphere", ".3mf");
        EXPECT_EQ(result, m_tempDir / "sphere_1.3mf");
    }

    TEST(FileExists, WithOverlongComponent_ReturnsFalseInsteadOfThrowing)
    {
        // A component longer than NAME_MAX makes the throwing exists() overload
        // raise filesystem_error ("File name too long").
        auto const path = std::filesystem::path{"/tmp"} / std::string(100'000, 'A');
        EXPECT_NO_THROW(EXPECT_FALSE(fileExists(path)));
    }

    TEST(FileExists, WithExistingFile_ReturnsTrue)
    {
        auto const sandbox = std::filesystem::temp_directory_path() / "gladius_file_exists_test";
        createTestFile(sandbox / "model.3mf");
        EXPECT_TRUE(fileExists(sandbox / "model.3mf"));
        EXPECT_FALSE(fileExists(sandbox / "missing.3mf"));
        std::filesystem::remove_all(sandbox);
    }

    TEST(IsValidFilename, WithDataUrlOrOversizedComponent_ReturnsFalse)
    {
        EXPECT_FALSE(isValidFilename("data:image/jpeg;base64,/9j/AAAA"));
        EXPECT_FALSE(isValidFilename(std::filesystem::path{"/tmp"} / std::string(1000, 'A')));
        EXPECT_FALSE(isValidFilename(std::filesystem::path{}));
    }

    TEST(IsValidFilename, WithNormalPath_ReturnsTrue)
    {
        EXPECT_TRUE(isValidFilename("/home/user/model.3mf"));
        EXPECT_TRUE(isValidFilename("part.model.3mf"));
    }

    TEST(HasExtension, WithMixedCaseAndCompoundExtensions_MatchesLastExtension)
    {
        EXPECT_TRUE(hasExtension("model.3MF", {".3mf"}));
        EXPECT_TRUE(hasExtension("part.model.3mf", {".3mf"}));
        EXPECT_FALSE(hasExtension("part.3mf.model", {".3mf"}));
        EXPECT_FALSE(hasExtension("photo.jpg", {".3mf", ".vdb"}));
    }

    TEST(IsSupportedDocumentFile, WithDataUrlFromDroppedImage_ReturnsFalse)
    {
        auto const dataUrl = "data:image/jpeg;base64," + std::string(100'000, 'A');
        EXPECT_FALSE(isSupportedDocumentFile(dataUrl));
        EXPECT_FALSE(isSupportedDocumentFile("photo.png"));
        EXPECT_TRUE(isSupportedDocumentFile("/tmp/model.3mf"));
    }

} // namespace gladius::tests
