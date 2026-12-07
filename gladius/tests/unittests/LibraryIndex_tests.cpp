#include "TestDataPath.h"
#include "design/LibraryIndex.h"

#include <gtest/gtest.h>

#include <filesystem>

namespace gladius::design::tests
{
    namespace
    {
        std::filesystem::path makeSandbox(char const * suffix)
        {
            auto const root = std::filesystem::temp_directory_path() / "gladius_library_index_tests" / suffix;
            std::filesystem::remove_all(root);
            std::filesystem::create_directories(root / "widgets");
            std::filesystem::copy_file(
              gladius::tests::resolveTestDataPath("testdata/SimpleGyroid.3mf"),
              root / "widgets" / "gyroid_widget.3mf",
              std::filesystem::copy_options::overwrite_existing);
            std::filesystem::copy_file(
              gladius::tests::resolveTestDataPath("testdata/ImplicitGyroid.3mf"),
              root / "widgets" / "implicit_gyroid.3mf",
              std::filesystem::copy_options::overwrite_existing);
            return root;
        }
    } // namespace

    TEST(LibraryIndex_Search, PagedQuery_ReturnsPageSizeAndHasMore)
    {
        // Arrange
        auto const root = makeSandbox("paging");
        LibraryIndex index({root});

        // Act
        auto const first = index.search("gyroid", "", 0, 1);
        auto const second = index.search("gyroid", "", 1, 1);

        // Assert
        EXPECT_EQ(first.total, 2u);
        ASSERT_EQ(first.items.size(), 1u);
        EXPECT_TRUE(first.hasMore);
        ASSERT_EQ(second.items.size(), 1u);
        EXPECT_FALSE(second.hasMore);
        EXPECT_NE(first.items.front().entry.name, second.items.front().entry.name);
        std::filesystem::remove_all(root);
    }

    TEST(LibraryIndex_Search, EmptyQuery_ReturnsNoItems)
    {
        // Arrange
        auto const root = makeSandbox("empty_query");
        LibraryIndex index({root});

        // Act
        auto const result = index.search("", "", 0, 10);

        // Assert: a query-less call must never dump the library
        EXPECT_EQ(result.total, 0u);
        EXPECT_TRUE(result.items.empty());
        std::filesystem::remove_all(root);
    }

    TEST(LibraryIndex_Categories, ScannedRoot_CountsEntries)
    {
        // Arrange
        auto const root = makeSandbox("categories");
        LibraryIndex index({root});

        // Act
        auto const categories = index.categories();

        // Assert
        ASSERT_EQ(categories.size(), 1u);
        EXPECT_EQ(categories.front().name, "widgets");
        EXPECT_EQ(categories.front().count, 2u);
        std::filesystem::remove_all(root);
    }

    TEST(LibraryIndex_Find, ExistingAndUnknownKeys)
    {
        // Arrange
        auto const root = makeSandbox("find");
        LibraryIndex index({root});

        // Act
        auto const found = index.find("widgets", "gyroid_widget");
        auto const missing = index.find("widgets", "no_such_item");

        // Assert
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->name, "gyroid_widget");
        EXPECT_FALSE(missing.has_value());
        std::filesystem::remove_all(root);
    }

    TEST(LibraryIndex_Entries, ScannedRoot_ReturnsEveryEntrySorted)
    {
        // Arrange
        auto const root = makeSandbox("entries");
        LibraryIndex index({root});

        // Act
        auto const entries = index.entries();

        // Assert: the whole catalogue is readable, not just search hits
        ASSERT_EQ(entries.size(), 2u);
        EXPECT_EQ(entries[0].name, "gyroid_widget");
        EXPECT_EQ(entries[1].name, "implicit_gyroid");
        EXPECT_EQ(entries[0].category, "widgets");
        EXPECT_FALSE(entries[0].path.empty());
        std::filesystem::remove_all(root);
    }
} // namespace gladius::design::tests
