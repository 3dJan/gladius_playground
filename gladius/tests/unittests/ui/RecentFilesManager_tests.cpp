#include "../EnvironmentVariableOverrides.h"
#include "ConfigManager.h"
#include "ui/RecentFilesManager.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>

namespace gladius::ui::tests
{
    namespace
    {
        /// @brief Write a recent-files list into a settings.json inside the sandbox config dir.
        void writeRecentFiles(std::filesystem::path const & configDir, nlohmann::json const & files)
        {
            std::filesystem::create_directories(configDir);
            nlohmann::json config = nlohmann::json::object();
            config["recentFiles"]["files"] = files;
            std::ofstream out(configDir / "settings.json");
            out << config.dump(4);
        }

        /// @brief Read the stored recent-files list from the sandbox settings.json.
        nlohmann::json readRecentFiles(std::filesystem::path const & configDir)
        {
            std::ifstream in(configDir / "settings.json");
            if (!in)
            {
                return nlohmann::json::array();
            }
            auto const config = nlohmann::json::parse(in, nullptr, false);
            if (config.is_discarded() || !config.contains("recentFiles") ||
                !config["recentFiles"].contains("files"))
            {
                return nlohmann::json::array();
            }
            return config["recentFiles"]["files"];
        }

        /// @brief Builds a recent-files array from (path, timestamp) pairs, most recent first.
        nlohmann::json makeEntries(std::vector<std::pair<std::string, std::time_t>> const & entries)
        {
            nlohmann::json files = nlohmann::json::array();
            for (auto const & [path, timestamp] : entries)
            {
                nlohmann::json entry;
                entry["path"] = path;
                entry["timestamp"] = timestamp;
                files.push_back(entry);
            }
            return files;
        }

        /// @brief ConfigManager is hermetic: the config dir is redirected via GLADIUS_CONFIG_DIR.
        class RecentFilesManager_Test : public ::testing::Test
        {
          protected:
            void SetUp() override
            {
                m_tempDir = std::filesystem::temp_directory_path() / "gladius_recent_files_test";
                std::filesystem::remove_all(m_tempDir);
                std::filesystem::create_directories(m_tempDir);
                gladius::tests::setEnvironmentVariable("GLADIUS_CONFIG_DIR", m_tempDir.string());
            }

            void TearDown() override
            {
                gladius::tests::unsetEnvironmentVariable("GLADIUS_CONFIG_DIR");
                std::filesystem::remove_all(m_tempDir);
            }

            /// @brief Path of a 3MF file that exists in the sandbox.
            std::filesystem::path createExisting3mf(std::string const & name) const
            {
                auto const path = m_tempDir / name;
                std::ofstream out(path);
                out << "3mf";
                return path;
            }

            /// @brief A data URL of the kind that used to poison the recent files list.
            static std::string dataUrl()
            {
                return "data:image/jpeg;base64," + std::string(100'000, 'A');
            }

            std::filesystem::path m_tempDir;
        };
    } // namespace

    TEST_F(RecentFilesManager_Test,
           GetFiles_WithOverlongDataUrlEntry_DoesNotThrowAndRepairsConfig)
    {
        // Arrange
        auto const valid = createExisting3mf("model.3mf");
        writeRecentFiles(m_tempDir,
                         makeEntries({{valid.string(), 1}, {dataUrl(), 2}, {"notes.txt", 3}}));
        ConfigManager configManager;
        RecentFilesManager manager{&configManager};

        // Act
        std::vector<std::pair<std::filesystem::path, std::time_t>> files;
        EXPECT_NO_THROW(files = manager.getFiles());

        // Assert
        ASSERT_EQ(files.size(), 1u);
        EXPECT_EQ(files.front().first, valid);
        EXPECT_EQ(readRecentFiles(m_tempDir).size(), 1u);
    }

    TEST_F(RecentFilesManager_Test, GetFiles_WithMissingFile_SkipsItWithoutRewritingConfig)
    {
        // Arrange
        writeRecentFiles(m_tempDir, makeEntries({{(m_tempDir / "missing.3mf").string(), 1}}));
        ConfigManager configManager;
        RecentFilesManager manager{&configManager};

        // Act
        auto const files = manager.getFiles();

        // Assert
        EXPECT_TRUE(files.empty());
        EXPECT_EQ(readRecentFiles(m_tempDir).size(), 1u);
    }

    TEST_F(RecentFilesManager_Test, AddFile_WithUnsupportedExtension_IsNotStored)
    {
        // Arrange
        auto const image = m_tempDir / "photo.jpg";
        std::ofstream out(image);
        out << "jpg";
        ConfigManager configManager;
        RecentFilesManager manager{&configManager};

        // Act
        manager.addFile(dataUrl());
        manager.addFile(image);

        // Assert
        EXPECT_TRUE(readRecentFiles(m_tempDir).empty());
    }

    TEST_F(RecentFilesManager_Test, AddFile_WithExisting3mf_MovesItToTop)
    {
        // Arrange
        auto const first = createExisting3mf("first.3mf");
        auto const second = createExisting3mf("second.3mf");
        writeRecentFiles(m_tempDir, makeEntries({{first.string(), 1}, {second.string(), 2}}));
        ConfigManager configManager;
        RecentFilesManager manager{&configManager};

        // Act
        manager.addFile(first);

        // Assert
        auto const stored = readRecentFiles(m_tempDir);
        ASSERT_EQ(stored.size(), 2u);
        EXPECT_EQ(stored[0]["path"].get<std::string>(), first.string());
        EXPECT_EQ(manager.getFiles().size(), 2u);
    }

    TEST_F(RecentFilesManager_Test, AddFile_WithCompoundExtension_IsStored)
    {
        // Arrange
        auto const path = createExisting3mf("part.model.3mf");
        ConfigManager configManager;
        RecentFilesManager manager{&configManager};

        // Act
        manager.addFile(path);

        // Assert
        EXPECT_EQ(readRecentFiles(m_tempDir).size(), 1u);
    }

} // namespace gladius::ui::tests
