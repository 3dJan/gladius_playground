#include "agent/KnowledgeStore.h"

#include <gtest/gtest.h>

#include <filesystem>

namespace gladius::agent::tests
{
    namespace
    {
        std::filesystem::path sandboxPath(char const * name)
        {
            auto const path = std::filesystem::temp_directory_path() / name;
            std::filesystem::remove(path);
            return path;
        }
    } // namespace

    TEST(KnowledgeStore_Search, StopwordOnlyQuery_ReturnsNothing)
    {
        // Arrange
        KnowledgeStore store(sandboxPath("gladius_knowledge_stopwords.json"));
        store.clear();
        (void) store.store("Gyroid lattice",
                           "sdf-modeling",
                           {"gyroid"},
                           "Use the gyroid function with a wall thickness parameter.");

        // Act
        auto const hits = store.search("design a part");

        // Assert: filler words alone must not match every entry
        EXPECT_TRUE(hits.empty());
    }

    TEST(KnowledgeStore_Search, SpecificQuery_RanksMatchingEntryFirst)
    {
        // Arrange
        KnowledgeStore store(sandboxPath("gladius_knowledge_rank.json"));
        store.clear();
        (void) store.store("Gyroid lattice",
                           "sdf-modeling",
                           {"gyroid"},
                           "Use the gyroid function with a wall thickness parameter.");
        (void) store.store("Fillet radii", "sdf-modeling", {"fillet"}, "Smooth union blend radius.");

        // Act
        auto const hits = store.search("gyroid wall thickness");

        // Assert
        ASSERT_FALSE(hits.empty());
        EXPECT_EQ(hits.front().title, "Gyroid lattice");
    }

    TEST(KnowledgeStore_Get, ExistingAndUnknownIds)
    {
        // Arrange
        KnowledgeStore store(sandboxPath("gladius_knowledge_get.json"));
        store.clear();
        auto const id = store.store("Fillet radii",
                                    "sdf-modeling",
                                    {"fillet"},
                                    "Smooth union blend radius controls the fillet.");

        // Act
        auto const found = store.get(id);
        auto const missing = store.get("no-such-id");

        // Assert
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->title, "Fillet radii");
        EXPECT_EQ(found->summary, "Smooth union blend radius controls the fillet.");
        EXPECT_FALSE(missing.has_value());
    }
} // namespace gladius::agent::tests
