/**
 * @file ResourceView_render_tests.cpp
 * @brief Backend-less ImGui tests for the mesh resources outline section.
 * @details Mesh resources must stay available in the outline on builds without an OpenCL
 *          ComputeCore (the WebGPU runtime), where the document only owns a resource manager.
 */

#include "Document.h"
#include "EventLogger.h"
#include "ui/ResourceView.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <memory>

namespace gladius::ui::tests
{
    namespace
    {
        /// @brief Facts read back from rendering the mesh resources section
        struct MeshResourcesRenderFacts
        {
            /// @brief Tree node open state, or -1 when the node was not rendered
            int sectionOpenState = -1;
            /// @brief Number of vertices submitted to the window draw list
            int vertexCount = 0;
        };

        MeshResourcesRenderFacts renderMeshResources(SharedDocument const & document,
                                                      char const * windowName)
        {
            ResourceView view;

            ImGui::NewFrame();
            ImGui::SetNextWindowSize(ImVec2(800.f, 600.f));
            ImGui::Begin(windowName);
            // Force the first tree node open so its state is persisted and can be read back even
            // though it is DefaultOpen.
            ImGui::SetNextItemOpen(true, ImGuiCond_Always);
            view.renderMeshResources(document);

            ImGuiWindow * window = ImGui::GetCurrentWindow();
            ImGuiID const sectionId = window->GetID("Mesh Resources");
            MeshResourcesRenderFacts facts;
            facts.sectionOpenState = window->DC.StateStorage->GetInt(sectionId, -1);
            facts.vertexCount = window->DrawList->VtxBuffer.Size;

            ImGui::End();
            ImGui::Render();
            return facts;
        }

        class ResourceViewRenderFixture : public ::testing::Test
        {
          protected:
            void SetUp() override
            {
                m_context = ImGui::CreateContext();
                ImGuiIO & io = ImGui::GetIO();
                io.IniFilename = nullptr;
                io.DisplaySize = ImVec2(1024.f, 768.f);
                io.DisplayFramebufferScale = ImVec2(1.f, 1.f);
                unsigned char * pixels = nullptr;
                int width = 0;
                int height = 0;
                io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
                ASSERT_TRUE(io.Fonts->IsBuilt());
            }

            void TearDown() override
            {
                ImGui::DestroyContext(m_context);
            }

            ImGuiContext * m_context = nullptr;
        };
    } // namespace

    TEST_F(ResourceViewRenderFixture,
           RenderMeshResources_CorelessDocumentWithMesh_RendersOpenMeshResourcesSection)
    {
        // Arrange
        auto logger = std::make_shared<events::Logger>();
        auto emptyDocument = std::make_shared<Document>(logger);
        auto meshDocument = std::make_shared<Document>(logger);
        meshDocument->load("testdata/SphereInACageSimplifiedMesh.3mf");

        ASSERT_FALSE(meshDocument->getResourceManager().getResourceMap().empty());
        ASSERT_FALSE(meshDocument->getCore());

        // Act
        auto const emptyFacts = renderMeshResources(emptyDocument, "EmptyOutline");
        auto const meshFacts = renderMeshResources(meshDocument, "MeshOutline");

        // Assert
        EXPECT_EQ(emptyFacts.sectionOpenState, 1);
        EXPECT_EQ(meshFacts.sectionOpenState, 1);
        EXPECT_GT(meshFacts.vertexCount, emptyFacts.vertexCount);
    }
} // namespace gladius::ui::tests
