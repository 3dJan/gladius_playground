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

    TEST(KnowledgeStore_Clear, EntriesStayGoneAfterReload)
    {
        // Arrange
        KnowledgeStore store(sandboxPath("gladius_knowledge_clear.json"));
        store.clear();
        (void) store.store("Gyroid walls", "patterns", {}, "Wall thickness halves the offset.");
        ASSERT_EQ(store.count(), 1u);

        // Act
        store.clear();
        KnowledgeStore reloaded(store.storagePath());
        (void) reloaded.load();

        // Assert: clear must persist, otherwise the entries reappear on the next start
        EXPECT_EQ(store.count(), 0u);
        EXPECT_TRUE(reloaded.listAll().empty());
    }

    TEST(KnowledgeStore_NormaliseCategories, AliasesFoldOntoOneSpelling)
    {
        // Arrange
        KnowledgeStore store(sandboxPath("gladius_knowledge_categories.json"));
        store.clear();
        (void) store.store("No ternary", "gladius-snippet-language", {}, "Use clamp instead.");
        (void) store.store("Colour chain", "snippet-authoring", {}, "Keep mix chains flat.");
        (void) store.store("Loft axis", "geometry-convention", {}, "Match the existing loft.");
        (void) store.store("Keep this", "thermal", {}, "Fin pitch of 3 mm.");

        // Act
        auto const rewritten = store.normaliseCategories();
        KnowledgeStore reloaded(store.storagePath());
        (void) reloaded.load();

        // Assert
        EXPECT_EQ(rewritten, 3u);
        auto const entries = reloaded.listAll();
        ASSERT_EQ(entries.size(), 4u);
        EXPECT_EQ(entries[0].category, "snippet-language");
        EXPECT_EQ(entries[1].category, "snippet-language");
        EXPECT_EQ(entries[2].category, "geometry-pattern");
        EXPECT_EQ(entries[3].category, "thermal");
        EXPECT_EQ(store.normaliseCategories(), 0u);
    }

    TEST(KnowledgeStore_FindSuspectPairs, TwoWriteUpsOfOneLesson_AreFlagged)
    {
        // Arrange
        KnowledgeStore store(sandboxPath("gladius_knowledge_pairs.json"));
        store.clear();
        (void) store.store("SDF boolean polarity: max is intersection",
                           "snippet-language",
                           {},
                           "In Gladius snippets the solid is negative, so max(a,b) is intersection "
                           "and min(a,b) is union. A cavity must be max(solid, -cavity).");
        (void) store.store("Gladius SDF booleans: min union max intersection",
                           "snippet-language",
                           {},
                           "Because the solid is the negative region, max(a,b) is intersection, "
                           "min(a,b) is union, and every cavity is max(solid, -cavity).");
        (void) store.store("AM4 fan envelope",
                           "thermal",
                           {},
                           "A 92 mm fan frame needs 92 mm of the height axis.");

        // Act
        auto const pairs = store.findSuspectPairs();

        // Assert
        ASSERT_EQ(pairs.size(), 1u);
        EXPECT_EQ(pairs.front().first, "know_1");
        EXPECT_EQ(pairs.front().second, "know_2");
    }

    TEST(KnowledgeStore_WriteBackup, BackupCopiesEntriesBesideStore)
    {
        // Arrange
        KnowledgeStore store(sandboxPath("gladius_knowledge_backup.json"));
        store.clear();
        (void) store.store("Gyroid walls", "patterns", {}, "Wall thickness halves the offset.");

        // Act
        auto const backup = store.writeBackup();
        store.clear();

        // Assert
        ASSERT_FALSE(backup.empty());
        KnowledgeStore restored(backup);
        ASSERT_TRUE(restored.load());
        EXPECT_EQ(restored.count(), 1u);
        std::filesystem::remove(backup);
    }
} // namespace gladius::agent::tests
