#include "design/DesignPlan.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace gladius::design::tests
{
    namespace
    {
        [[nodiscard]] std::vector<PlanMilestone> threeMilestones()
        {
            std::vector<PlanMilestone> milestones(3);
            milestones[0].title = "Body";
            milestones[0].doneWhen = "x/y/z spans 20-28/7-14/28-36 mm";
            milestones[0].verification = {"check_printability"};
            milestones[1].title = "Studs";
            milestones[1].doneWhen = "stud pitch is 8 mm";
            milestones[1].verification = {"get_bounding_box"};
            milestones[2].title = "Validate";
            milestones[2].doneWhen = "no renderability blockers";
            milestones[2].verification = {"check_printability"};
            return milestones;
        }

        [[nodiscard]] DesignPlan makePlan()
        {
            DesignPlan plan;
            std::string reason;
            EXPECT_TRUE(plan.create("A 3x4 LEGO compatible brick.",
                                    {"Overall spans stay in the requested ranges"},
                                    {"One body function plus stud helper"},
                                    threeMilestones(),
                                    {},
                                    {},
                                    &reason));
            return plan;
        }
    } // namespace

    TEST(DesignPlan, Create_WithoutDoneWhen_RejectsAndNamesTheMilestone)
    {
        // Arrange
        DesignPlan plan;
        auto milestones = threeMilestones();
        milestones[1].doneWhen.clear();

        // Act
        std::string reason;
        bool const created = plan.create(
          "brick", {"stay in bounds"}, {}, milestones, {}, {}, &reason);

        // Assert
        EXPECT_FALSE(created);
        EXPECT_TRUE(plan.empty());
        EXPECT_NE(reason.find("m2"), std::string::npos);
        EXPECT_NE(reason.find("done-when"), std::string::npos);
    }

    TEST(DesignPlan, Create_ValidPlan_AssignsOrderedIds)
    {
        // Arrange / Act
        auto const plan = makePlan();

        // Assert
        ASSERT_EQ(plan.milestones().size(), 3u);
        EXPECT_EQ(plan.milestones()[0].id, "m1");
        EXPECT_EQ(plan.milestones()[1].id, "m2");
        EXPECT_EQ(plan.milestones()[2].id, "m3");
        ASSERT_NE(plan.activeMilestone(), nullptr);
        EXPECT_EQ(plan.activeMilestone()->id, "m1");
        EXPECT_TRUE(plan.validate().empty());
    }

    TEST(DesignPlan, Activate_SecondMilestone_LeavesExactlyOneActive)
    {
        // Arrange
        auto plan = makePlan();
        ASSERT_TRUE(plan.activateMilestone("m1"));

        // Act
        ASSERT_TRUE(plan.activateMilestone("m2"));

        // Assert
        EXPECT_EQ(plan.activeMilestone()->id, "m2");
        EXPECT_EQ(plan.activeIndex(), 2u);
        EXPECT_EQ(plan.findMilestone("m1")->status, MilestoneStatus::Pending);
    }

    TEST(DesignPlan, Complete_WithoutEvidence_Rejects)
    {
        // Arrange
        auto plan = makePlan();
        ASSERT_TRUE(plan.activateMilestone("m1"));

        // Act
        std::string reason;
        bool const completed = plan.completeMilestone("m1", "", &reason);

        // Assert
        EXPECT_FALSE(completed);
        EXPECT_EQ(plan.findMilestone("m1")->status, MilestoneStatus::Active);
        EXPECT_NE(reason.find("evidence"), std::string::npos);
    }

    TEST(DesignPlan, Complete_WithEvidence_RecordsItAndCountsDone)
    {
        // Arrange
        auto plan = makePlan();

        // Act
        ASSERT_TRUE(plan.completeMilestone("m1", "measured 24/10/32 mm"));

        // Assert
        EXPECT_EQ(plan.findMilestone("m1")->status, MilestoneStatus::Done);
        EXPECT_EQ(plan.findMilestone("m1")->evidence, "measured 24/10/32 mm");
        EXPECT_EQ(plan.doneCount(), 1u);
        ASSERT_NE(plan.activeMilestone(), nullptr);
        EXPECT_EQ(plan.activeMilestone()->id, "m2");
    }

    TEST(DesignPlan, AddRejectedApproach_SameApproachTwice_Rejects)
    {
        // Arrange
        auto plan = makePlan();
        ASSERT_TRUE(plan.addRejectedApproach("boolean cut of the studs", "creates non-manifold rim"));

        // Act
        std::string error;
        bool const added = plan.addRejectedApproach("Boolean cut of the studs", "same idea again", &error);

        // Assert
        EXPECT_FALSE(added);
        EXPECT_EQ(plan.rejectedApproaches().size(), 1u);
        EXPECT_NE(error.find("already recorded"), std::string::npos);
    }

    TEST(DesignPlan, Revise_WithoutReason_Rejects)
    {
        // Arrange
        auto plan = makePlan();

        // Act
        std::string error;
        bool const revised = plan.revise("", "changed the stud approach", &error);

        // Assert
        EXPECT_FALSE(revised);
        EXPECT_TRUE(plan.revisionLog().empty());
        EXPECT_NE(error.find("reason"), std::string::npos);
    }

    TEST(DesignPlan, ToAndFromJson_WithAmendments_RoundTrips)
    {
        // Arrange
        auto plan = makePlan();
        ASSERT_TRUE(plan.activateMilestone("m1"));
        ASSERT_TRUE(plan.completeMilestone("m1", "spans 24/10/32 mm"));
        ASSERT_TRUE(plan.addRejectedApproach("solid brick", "fill fraction would be 1.0"));
        ASSERT_TRUE(plan.addInvariant("underside cavity stays open"));
        ASSERT_TRUE(plan.revise("first gate failed", "split the studs into their own milestone"));
        auto const json = plan.toJson();

        // Act
        DesignPlan restored;
        ASSERT_TRUE(restored.fromJson(json));

        // Assert
        EXPECT_EQ(restored.intent(), plan.intent());
        EXPECT_EQ(restored.milestones().size(), 3u);
        EXPECT_EQ(restored.findMilestone("m1")->evidence, "spans 24/10/32 mm");
        EXPECT_EQ(restored.rejectedApproaches().size(), 1u);
        EXPECT_EQ(restored.invariants().size(), 2u);
        EXPECT_EQ(restored.revisionLog().size(), 1u);
    }

    TEST(DesignPlan, SummarizeCard_WithActiveMilestone_NamesItAndRejectedApproaches)
    {
        // Arrange
        auto plan = makePlan();
        ASSERT_TRUE(plan.activateMilestone("m2"));
        ASSERT_TRUE(plan.addRejectedApproach("one giant snippet", "truncated twice"));

        // Act
        auto const card = plan.summarizeCard();

        // Assert
        EXPECT_NE(card.find("active milestone 2/3"), std::string::npos);
        EXPECT_NE(card.find("Studs"), std::string::npos);
        EXPECT_NE(card.find("Done when"), std::string::npos);
        EXPECT_NE(card.find("one giant snippet"), std::string::npos);
        EXPECT_NE(card.find("never repeat a rejected approach"), std::string::npos);
    }

    TEST(DesignPlan, SummarizeCard_LongContent_IsCapped)
    {
        // Arrange
        DesignPlan plan;
        std::string reason;
        auto milestones = threeMilestones();
        for (auto & milestone : milestones)
        {
            milestone.doneWhen = std::string(400, 'x');
        }
        ASSERT_TRUE(plan.create(std::string(400, 'i'),
                                {std::string(400, 'v')},
                                {},
                                milestones,
                                {},
                                {},
                                &reason));

        // Act
        auto const card = plan.summarizeCard(200);

        // Assert
        EXPECT_LE(card.size(), 200u);
        EXPECT_NE(card.find("..."), std::string::npos);
    }

    TEST(DesignPlan, SummarizeReanchor_WithoutActiveMilestone_AsksToActivateOne)
    {
        // Arrange
        auto plan = makePlan();
        ASSERT_TRUE(plan.blockMilestone("m1", "waiting on constraint"));

        // Act
        auto const reanchor = plan.summarizeReanchor();

        // Assert
        EXPECT_NE(reanchor.find("no milestone is active"), std::string::npos);
        EXPECT_NE(reanchor.find("revise the plan"), std::string::npos);
    }
} // namespace gladius::design::tests
