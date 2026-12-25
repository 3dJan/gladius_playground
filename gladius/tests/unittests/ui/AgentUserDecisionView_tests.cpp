#include "ui/AgentUserDecisionView.h"

#include <gtest/gtest.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <memory>
#include <string>

namespace gladius::ui::tests
{
    namespace
    {
        class DecisionViewFixture : public ::testing::Test
        {
          protected:
            void SetUp() override
            {
                m_context = ImGui::CreateContext();
                ImGuiIO & io = ImGui::GetIO();
                io.IniFilename = nullptr;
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

        class DecisionFrame
        {
          public:
            explicit DecisionFrame(float width)
                : m_width(width)
            {
            }

            void settle(agent::UserQuestion const & question, agent::UserDecisionHandoff & handoff)
            {
                render(question, handoff);
                render(question, handoff);
            }

            void clickAssumed(agent::UserQuestion const & question,
                              agent::UserDecisionHandoff & handoff)
            {
                ImVec2 const center = assumedCenter();
                ImGuiIO & io = ImGui::GetIO();
                io.AddMousePosEvent(center.x, center.y);
                io.AddMouseButtonEvent(0, true);
                render(question, handoff);
                io.AddMouseButtonEvent(0, false);
                render(question, handoff);
            }

            [[nodiscard]] ImVec2 assumedCenter() const
            {
                return ImVec2((m_assumedMin.x + m_assumedMax.x) * 0.5f,
                              (m_assumedMin.y + m_assumedMax.y) * 0.5f);
            }

          private:
            void render(agent::UserQuestion const & question, agent::UserDecisionHandoff & handoff)
            {
                ImGuiIO & io = ImGui::GetIO();
                io.DisplaySize = ImVec2(m_width, 600.f);
                io.DeltaTime = 1.f / 60.f;
                ImGui::NewFrame();
                ImGui::SetNextWindowSize(ImVec2(m_width, 600.f));
                ImGui::Begin("Design Agent");
                m_view.render(question, handoff);
                m_assumedMin = ImGui::GetItemRectMin();
                m_assumedMax = ImGui::GetItemRectMax();
                for (ImGuiWindow const * window : ImGui::GetCurrentContext()->Windows)
                {
                    std::string const name = window->Name != nullptr ? window->Name : "";
                    if (name.find("userDecisionCard") != std::string::npos
                        && name.find("decisionText") == std::string::npos)
                    {
                        m_assumedMin = ImVec2(window->DC.CursorStartPos.x,
                                              window->DC.CursorPosPrevLine.y);
                        m_assumedMax = ImVec2(window->DC.CursorPosPrevLine.x,
                                              window->DC.CursorPosPrevLine.y
                                                + window->DC.PrevLineSize.y);
                    }
                }
                ImGui::End();
                ImGui::Render();
            }

            float m_width = 0.f;
            AgentUserDecisionView m_view;
            ImVec2 m_assumedMin = ImVec2(0.f, 0.f);
            ImVec2 m_assumedMax = ImVec2(0.f, 0.f);
        };
    } // namespace

    TEST_F(DecisionViewFixture, Measure_NarrowPanel_WrapsQuestionAndGrowsCard)
    {
        agent::UserQuestion question;
        question.id = "q_layout";
        question.question = "Which drivetrain should the design use for this product?";
        question.reason = "The choice changes the housing and the manufacturing requirements.";
        question.options = {"Combustion", "Electric"};
        AgentUserDecisionView view;

        ImGui::NewFrame();
        ImGui::SetNextWindowSize(ImVec2(420.f, 600.f));
        ImGui::Begin("Design Agent");
        float const wideHeight = view.measure(question, 420.f);
        float const narrowHeight = view.measure(question, 220.f);
        question.questionNumber = 2;
        question.questionLimit = 5;
        question.recommended = 1;
        question.input = agent::UserQuestionInput::Dropdown;
        float const contextHeight = view.measure(question, 220.f);
        ImGui::End();
        ImGui::Render();

        EXPECT_GT(wideHeight, 0.f);
        EXPECT_GT(narrowHeight, wideHeight);
        EXPECT_GT(contextHeight, narrowHeight);
    }

    TEST_F(DecisionViewFixture, Render_AssumedFallback_ResolvesOpenQuestion)
    {
        agent::UserQuestion question;
        question.id = "q_open_ui";
        question.question = "What dimensions should I use?";
        question.input = agent::UserQuestionInput::Text;
        agent::UserDecisionHandoff handoff;
        handoff.begin(question);
        auto awaitable = std::make_shared<agent::UserDecisionAwaitable>(question);
        io::CancellationToken cancellation;
        auto waiter = awaitable->wait(cancellation);
        handoff.attach(awaitable);

        DecisionFrame frame(420.f);
        frame.settle(question, handoff);
        ASSERT_GT(frame.assumedCenter().x, 0.f);
        ASSERT_GT(frame.assumedCenter().y, 0.f);
        frame.clickAssumed(question, handoff);

        ASSERT_TRUE(awaitable->isResolved());
        auto const result = waiter.await_resume();
        EXPECT_TRUE(result.answer.assumed);
        EXPECT_EQ(result.answer.customText, "Proceed with best engineering judgment");
        handoff.end();
    }
} // namespace gladius::ui::tests
