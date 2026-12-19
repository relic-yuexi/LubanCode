#include <doctest/doctest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include "api/usage_totals.hpp"
#include "app/commands/goal_commands.hpp"
#include "app/usage_summary.hpp"
#include "runtime/goal_coordinator.hpp"
#include "runtime/goal_service.hpp"
#include "runtime/goal_types.hpp"
#include "runtime/id_authority.hpp"
#include "runtime/turn_collector.hpp"

namespace {

using lubancode::api::CheckedTotalInputTokens;
using lubancode::api::CheckedTotalTokens;
using lubancode::api::Usage;
using lubancode::api::UsageReport;
using lubancode::app::CheckedAccumulateTokenCounter;
using lubancode::app::FormatGoalStatus;
using lubancode::app::FormatGoalV3Status;
using lubancode::app::FormatUsageCount;
using lubancode::app::SummarizeUsage;
using lubancode::runtime::goal::GoalContract;
using lubancode::runtime::goal::GoalCoordinator;
using lubancode::runtime::goal::GoalLifecycle;
using lubancode::runtime::goal::GoalLineageProjection;
using lubancode::runtime::goal::GoalPhase;
using lubancode::runtime::goal::GoalProjectionGap;
using lubancode::runtime::goal::GoalTask;
using lubancode::runtime::goal::GoalUsage;

constexpr auto kMaxI64 = (std::numeric_limits<std::int64_t>::max)();

bool ContainsLineWith(const lubancode::app::GoalCommandOutcome& outcome, const std::string& needle) {
    for (const auto& line : outcome.lines) {
        if (line.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

}  // namespace

TEST_CASE("CheckedTotalTokens handles normal, reasoning subset, and overflow") {
    Usage normal{1200, 300, 48000, 500, 200};
    REQUIRE(CheckedTotalInputTokens(normal).has_value());
    CHECK(*CheckedTotalInputTokens(normal) == 49700);
    REQUIRE(CheckedTotalTokens(normal).has_value());
    // Reasoning is already part of output_tokens and must not be added twice.
    CHECK(*CheckedTotalTokens(normal) == 50000);

    Usage input_overflow{kMaxI64, 1, 1, 0, 0};
    CHECK_FALSE(CheckedTotalInputTokens(input_overflow).has_value());
    CHECK_FALSE(CheckedTotalTokens(input_overflow).has_value());

    Usage output_overflow{kMaxI64, 1, 0, 0, 0};
    REQUIRE(CheckedTotalInputTokens(output_overflow).has_value());
    CHECK(*CheckedTotalInputTokens(output_overflow) == kMaxI64);
    CHECK_FALSE(CheckedTotalTokens(output_overflow).has_value());
}

TEST_CASE("SummarizeUsage and FormatUsageCount distinguish missing, zero, and overflow") {
    // Missing / unreported stays empty and never fabricates zero.
    const auto missing = SummarizeUsage(Usage{10, 20, 30, 40, 5}, false);
    CHECK_FALSE(missing.usage_reported);
    CHECK_FALSE(missing.overflow);
    CHECK_FALSE(missing.input_tokens.has_value());
    CHECK_FALSE(missing.output_tokens.has_value());
    CHECK_FALSE(missing.total_input_tokens.has_value());
    CHECK_FALSE(missing.total_tokens.has_value());
    CHECK(FormatUsageCount(missing.total_tokens, missing.usage_reported) == "未报告");

    // Explicitly reported zero stays concrete zero.
    const auto zero = SummarizeUsage(Usage{0, 0, 0, 0, 0}, true);
    CHECK(zero.usage_reported);
    CHECK_FALSE(zero.overflow);
    REQUIRE(zero.total_input_tokens.has_value());
    REQUIRE(zero.total_tokens.has_value());
    CHECK(*zero.total_input_tokens == 0);
    CHECK(*zero.total_tokens == 0);
    CHECK(FormatUsageCount(zero.total_tokens, zero.usage_reported) == "0");

    // Reported overflow marks unknown overflow instead of wrapping negative.
    const auto overflow = SummarizeUsage(Usage{kMaxI64, 1, 0, 0, 0}, true);
    CHECK(overflow.usage_reported);
    CHECK(overflow.overflow);
    REQUIRE(overflow.total_input_tokens.has_value());
    CHECK_FALSE(overflow.total_tokens.has_value());
    CHECK(FormatUsageCount(overflow.total_tokens, overflow.usage_reported) == "未知（溢出）");
}

TEST_CASE("CheckedAccumulateTokenCounter freezes last representable prefix and latches overflow") {
    std::int64_t total = kMaxI64 - 5;
    bool overflow = false;

    CheckedAccumulateTokenCounter(total, overflow, 3);
    CHECK_FALSE(overflow);
    CHECK(total == kMaxI64 - 2);

    CheckedAccumulateTokenCounter(total, overflow, 10);
    CHECK(overflow);
    CHECK(total == kMaxI64 - 2);

    // Sticky overflow: subsequent valid deltas do not clear or modify total.
    CheckedAccumulateTokenCounter(total, overflow, 1);
    CHECK(overflow);
    CHECK(total == kMaxI64 - 2);

    // Nullopt delta also latches overflow without turning into zero.
    std::int64_t second = 42;
    bool second_overflow = false;
    CheckedAccumulateTokenCounter(second, second_overflow, std::nullopt);
    CHECK(second_overflow);
    CHECK(second == 42);
}

TEST_CASE("GoalUsage::Add checks overflow and preserves last representable prefix") {
    GoalUsage a;
    a.input_tokens = kMaxI64 - 10;
    a.output_tokens = 20;
    a.usage_reported = true;

    GoalUsage b;
    b.input_tokens = 5;
    b.output_tokens = 3;
    b.usage_reported = true;
    a.Add(b);
    CHECK_FALSE(a.tokens_overflow);
    CHECK(a.input_tokens == kMaxI64 - 5);
    CHECK(a.output_tokens == 23);

    GoalUsage c;
    c.input_tokens = 10;
    c.output_tokens = 7;
    a.Add(c);
    CHECK(a.tokens_overflow);
    CHECK(a.input_tokens == kMaxI64 - 5);
    CHECK(a.output_tokens == 23);
    CHECK(a.usage_reported);

    GoalUsage target;
    target.input_tokens = 1;
    target.Add(a);
    CHECK(target.tokens_overflow);
}

TEST_CASE("GoalCoordinator::CheckBudgetHeadroom closes token gate on overflow") {
    GoalCoordinator::Options opts;
    opts.goals_enabled = true;
    opts.default_max_iterations = 10;
    opts.default_max_elapsed_ms = 60 * 60 * 1000;

    GoalCoordinator src(opts);
    REQUIRE(src.Create("overflow guard", "/repo", "repo@main", 1000).ok);
    GoalContract contract;
    contract.objective = "overflow guard";
    contract.criteria.push_back({"c-1", "done", true});
    contract.validation_commands = {"ctest"};
    REQUIRE(src.SubmitContract(contract, 1100).ok);

    GoalTask capped = *src.task();
    capped.budget.max_total_tokens = 1000;

    GoalCoordinator coordinator(opts);
    REQUIRE(coordinator.ForkFrom(capped, "/repo", "repo@main", 1200, [] { return "goal-ov"; }).ok);
    REQUIRE(coordinator.Resume(coordinator.task()->revision, 1300).ok);

    GoalUsage huge;
    huge.input_tokens = kMaxI64;
    huge.output_tokens = 1;
    huge.usage_reported = true;
    coordinator.AddUsage(huge);

    std::string reason;
    CHECK_FALSE(coordinator.CheckBudgetHeadroom(1400, &reason));
    CHECK_FALSE(reason.empty());
}

TEST_CASE("TurnCollector::OnUsage latches tokens_overflow without wrapping") {
    lubancode::runtime::IdAuthority ids;
    lubancode::runtime::TurnCollector collector(ids, "turn-overflow");

    UsageReport first;
    first.usage = Usage{kMaxI64 - 4, 10, 0, 0, 0};
    collector.OnUsage(first);
    CHECK_FALSE(collector.view().metrics.tokens_overflow);
    CHECK(collector.view().metrics.input_tokens == kMaxI64 - 4);
    CHECK(collector.view().metrics.output_tokens == 10);

    UsageReport second;
    second.usage = Usage{10, 5, 0, 0, 0};
    collector.OnUsage(second);
    CHECK(collector.view().metrics.tokens_overflow);
    CHECK(collector.view().metrics.input_tokens == kMaxI64 - 4);
    CHECK(collector.view().metrics.output_tokens == 10);
}

TEST_CASE("FormatGoalStatus and FormatGoalV3Status distinguish unreported and overflow") {
    GoalCoordinator::Options opts;
    opts.goals_enabled = true;
    opts.default_max_iterations = 5;
    opts.default_max_elapsed_ms = 60 * 60 * 1000;

    GoalCoordinator coordinator(opts);
    REQUIRE(coordinator.Create("status fmt", "/repo", "repo@main", 1000).ok);

    const auto unreported = FormatGoalStatus(coordinator, 1100);
    REQUIRE(unreported.ok);
    CHECK(ContainsLineWith(unreported, "token 未报告"));

    GoalUsage overflow_usage;
    overflow_usage.input_tokens = kMaxI64;
    overflow_usage.output_tokens = 1;
    overflow_usage.usage_reported = true;
    coordinator.AddUsage(overflow_usage);

    const auto overflowed = FormatGoalStatus(coordinator, 1200);
    REQUIRE(overflowed.ok);
    CHECK(ContainsLineWith(overflowed, "token 未知（溢出）"));

    GoalLineageProjection lineage;
    lineage.found = true;
    lineage.projection.has_goal = true;
    lineage.projection.gap = GoalProjectionGap::None;
    lineage.projection.goal_id = "goal-ov";
    lineage.projection.session_id = "s1";
    lubancode::runtime::goal::GoalStateSnapshot snapshot;
    snapshot.goal_id = "goal-ov";
    snapshot.session_id = "s1";
    snapshot.run_id = "run-ov";
    snapshot.lifecycle = GoalLifecycle::Active;
    snapshot.phase = GoalPhase::Idle;
    snapshot.usage.input_tokens = kMaxI64;
    snapshot.usage.output_tokens = 1;
    snapshot.usage.usage_reported = true;
    lineage.projection.snapshot = snapshot;

    const auto v3_overflowed = FormatGoalV3Status(lineage);
    REQUIRE(v3_overflowed.ok);
    CHECK(ContainsLineWith(v3_overflowed, "token 未知（溢出）"));
}
