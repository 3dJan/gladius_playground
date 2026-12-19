
#include "Document.h"
#include "EventLogger.h"
#include "ExpressionParser.h"
#include "ProgramSnippetApplier.h"
#include "agent/SafeSnapshotWriter.h"
#include "io/3mf/Writer3mf.h"
#include "nodes/types.h"
#include "nodes/utils.h"

#include <gmock/gmock.h>

#include <algorithm>
#include <filesystem>

namespace gladius_tests
{

    using namespace gladius;

    TEST(Writer3mfTest, ConvertMatrix4x4)
    {
        // Test case 1: Identity matrix
        gladius::nodes::Matrix4x4 identityMat = identityMatrix();
        
        Lib3MF::sMatrix4x4 convertedMatrix = io::convertMatrix4x4(identityMat);
        for (int row = 0; row < 4; ++row)
        {
            for (int col = 0; col < 4; ++col)
            {
                if (row == col)
                    EXPECT_EQ(convertedMatrix.m_Field[row][col], 1.0);
                else
                    EXPECT_EQ(convertedMatrix.m_Field[row][col], 0.0);
            }
        }

        // Test case 2: Arbitrary matrix
        gladius::nodes::Matrix4x4 arbitraryMatrix = zeroMatrix();
        
        arbitraryMatrix[0] [0] = 1.0;
        arbitraryMatrix[1] [1] = 2.0;
        arbitraryMatrix[2] [2] = 3.0;
        arbitraryMatrix[3] [3] = 4.0;
        
        convertedMatrix = io::convertMatrix4x4(arbitraryMatrix);
        for (int row = 0; row < 4; ++row)
        {
            for (int col = 0; col < 4; ++col)
            {
                if (row == col)
                    EXPECT_EQ(convertedMatrix.m_Field[row][col], arbitraryMatrix[row][col]);
                else
                    EXPECT_EQ(convertedMatrix.m_Field[row][col], 0.0);
            }
        }
    }

    namespace
    {
        /// @brief Collects all error events which were added to the logger since `beginOffset`
        std::vector<std::string> collectErrors(events::SharedLogger const & logger,
                                               std::size_t beginOffset)
        {
            std::vector<std::string> errors;
            for (auto it = logger->cbegin() + static_cast<long>(beginOffset);
                 it != logger->cend();
                 ++it)
            {
                if (it->getSeverity() == events::Severity::Error
                    || it->getSeverity() == events::Severity::FatalError)
                {
                    errors.push_back(it->getMessage());
                }
            }
            return errors;
        }
    } // namespace

    TEST(Writer3mfTest, UpdateModel_ForwardReferencingHelper_WritesWithoutErrors)
    {
        // Arrange: a low id function which calls a helper that carries a higher id. Writing the
        // functions in ascending id order would need the helper to exist before it is written.
        constexpr char const * const snippet =
          "// Function: sphere (ID: 60)\n"
          "float sphere_60(vec3 pos, float radius) {\n"
          "  return length(pos) - radius;\n"
          "}\n"
          "\n"
          "// Function: main (ID: 3)\n"
          "(vec3 color, float shape) main_3(vec3 pos) {\n"
          "  color = vec3(0.1, 0.2, 1.0);\n"
          "  shape = sphere_60(pos, 5.0);\n"
          "}\n";

        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc{logger};
        doc.newModel();
        auto assembly = doc.getAssembly();
        ASSERT_NE(assembly, nullptr);

        ExpressionParser parser;
        auto const report = ProgramSnippetApplier::apply(snippet, *assembly, parser);
        ASSERT_TRUE(report.failed.empty()) << report.failed.front().message;
        doc.rebuildResourceDependencyGraph();

        // Act
        auto const before = logger->size();
        doc.update3mfModel();

        // Assert: no writer errors and both functions landed in the 3MF model
        auto const errors = collectErrors(logger, before);
        EXPECT_TRUE(errors.empty())
          << (errors.empty() ? std::string{"no error"} : errors.front());

        std::vector<std::string> writtenNames;
        auto functionIter = doc.get3mfModel()->GetFunctions();
        while (functionIter->MoveNext())
        {
            writtenNames.push_back(functionIter->GetCurrentFunction()->GetDisplayName());
        }
        EXPECT_THAT(writtenNames, ::testing::AllOf(::testing::Contains("main"),
                                                  ::testing::Contains("sphere")));
    }

    TEST(Writer3mfTest, SaveAndLoad_PreservesEmbeddedAgentSessionJson)
    {
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc{logger};
        doc.newModel();
        std::string const sessionPayload = R"({"version":1,"designGraph":{"goal":"Test clamp"}})";
        doc.setAgentSessionJson(sessionPayload);

        std::filesystem::path const tempFile =
          std::filesystem::temp_directory_path() / "gladius_agent_session_roundtrip_test.3mf";
        std::filesystem::remove(tempFile);

        doc.saveAs(tempFile, false);

        Document loaded{logger};
        loaded.load(tempFile);
        EXPECT_EQ(loaded.getAgentSessionJson(), sessionPayload);

        std::filesystem::remove(tempFile);
    }

    TEST(Writer3mfTest, SaveSnapshot_OversizedAgentSessionMetadata_FallsBackAndSavesModel)
    {
        // Arrange: a valid document with a gladius:agent-session metadata blob larger than
        // lib3mf's XML writer text buffer limit (~16 MB triggers Invalid buffer size).
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc{logger};
        doc.newModel();

        std::string const hugeSession(16u * 1024u * 1024u, 'a');
        doc.setAgentSessionJson(hugeSession);

        auto const snapshot = doc.createSaveSnapshot();
        auto const tempFile =
          std::filesystem::temp_directory_path() / "gladius_oversized_session_test.3mf";
        std::filesystem::remove(tempFile);

        io::Writer3mf writer(logger);

        // Act
        bool const saved = writer.save(tempFile, snapshot, false);

        // Assert: the 3MF file still saves without failing on the oversized metadata.
        EXPECT_TRUE(saved);
        EXPECT_TRUE(std::filesystem::exists(tempFile));

        std::filesystem::remove(tempFile);
    }

    TEST(Writer3mfTest, UpdateModel_WithUnresolvableOutputLink_PreservesPreviousLive3mfModel)
    {
        // Arrange: build a valid model and sync it into the live 3MF model.
        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc{logger};
        doc.newModel();
        doc.update3mfModel();
        auto const previousModel = doc.get3mfModel();
        ASSERT_NE(previousModel, nullptr);

        auto assembly = doc.getAssembly();
        ASSERT_NE(assembly, nullptr);
        auto model = assembly->assemblyModel();
        ASSERT_NE(model, nullptr);
        auto * const endNode = model->getEndNode();
        ASSERT_NE(endNode, nullptr);
        auto & shapeParam = endNode->parameter().at(nodes::FieldNames::Shape);
        auto const originalSource = shapeParam.getSource();

        // Corrupt the output source to point to a non-existent port id.
        nodes::Source dangling{};
        dangling.portId = 999999;
        dangling.nodeId = 999999;
        dangling.shortName = "missing";
        dangling.uniqueName = "missing.out";
        shapeParam.setSource(dangling);

        // Act: attempt to update the live 3MF model.
        auto const before = logger->size();
        doc.update3mfModel();

        // Assert: the previous valid live 3MF model is preserved and save snapshots still succeed.
        EXPECT_EQ(doc.get3mfModel(), previousModel);
        EXPECT_FALSE(collectErrors(logger, before).empty());
        EXPECT_NO_THROW({
            auto const snapshot = doc.createSaveSnapshot();
            EXPECT_NE(snapshot.model, nullptr);
        });

        // Restoring the valid link allows subsequent updates to swap cleanly again.
        shapeParam.setSource(originalSource);
        doc.update3mfModel();
        EXPECT_NE(doc.get3mfModel(), nullptr);
    }

    TEST(Writer3mfTest, ResolveSnapshotDirectory_UsesBesideDocumentOrFallback)
    {
        auto const fallbackDir =
          std::filesystem::temp_directory_path() / "gladius_snapshot_fallback_dir";
        auto const docPath = std::filesystem::path{"/tmp/project/design.implicit.3mf"};

        EXPECT_EQ(agent::resolveSnapshotDirectory(docPath, fallbackDir),
                  std::filesystem::path{"/tmp/project/snapshots"});
        EXPECT_EQ(agent::resolveSnapshotDirectory(std::nullopt, fallbackDir), fallbackDir);
    }

    TEST(Writer3mfTest, RollingSnapshotRecorder_WritesAtomicallyAndPrunesToMaxKeep)
    {
        auto const tempRoot =
          std::filesystem::temp_directory_path() / "gladius_rolling_snapshot_test";
        std::filesystem::remove_all(tempRoot);

        auto logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        Document doc{logger};
        doc.newModel();
        doc.markFileAsChanged();
        auto const originalFilename = doc.getCurrentAssemblyFilename();
        bool const originalChanged = doc.isFileChanged();

        {
            agent::RollingSnapshotRecorder recorder(logger, 2, tempRoot);
            for (int i = 0; i < 4; ++i)
            {
                auto const path = recorder.captureAndWrite(doc, "commit_" + std::to_string(i));
                ASSERT_FALSE(path.empty());
            }
            recorder.flush();
            EXPECT_EQ(recorder.writtenCount(), 4u);
        }

        // Snapshot writes must not mutate live document filename or dirty state.
        EXPECT_EQ(doc.getCurrentAssemblyFilename(), originalFilename);
        EXPECT_EQ(doc.isFileChanged(), originalChanged);

        std::vector<std::string> snapshotFiles;
        std::vector<std::string> tempFiles;
        for (auto const & entry : std::filesystem::directory_iterator(tempRoot))
        {
            auto const ext = entry.path().extension().string();
            if (ext == ".3mf")
            {
                snapshotFiles.push_back(entry.path().filename().string());
            }
            else if (ext == ".tmp")
            {
                tempFiles.push_back(entry.path().filename().string());
            }
        }
        std::sort(snapshotFiles.begin(), snapshotFiles.end());
        EXPECT_TRUE(tempFiles.empty());
        ASSERT_EQ(snapshotFiles.size(), 2u);
        EXPECT_EQ(snapshotFiles[0], "untitled.snap-000003.3mf");
        EXPECT_EQ(snapshotFiles[1], "untitled.snap-000004.3mf");

        std::filesystem::remove_all(tempRoot);
    }
} // namespace gladius_tests