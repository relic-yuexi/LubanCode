#include <doctest/doctest.h>

#include <cmath>
#include <string>
#include <vector>

#include "companion/companion_cognition.hpp"

using namespace lubancode::companion;

TEST_CASE("companion_cognition: ALMA Big Five baseline, decay, OCC damping, and 8-octant PAD") {
    BigFiveTraits calm_traits{0.7, 0.7, 0.6, 0.8, 0.9};
    BigFiveTraits sensitive_traits{0.7, 0.5, 0.4, 0.7, 0.2};

    const PadMood base = ComputeBaselinePad(calm_traits);
    CHECK(base.p > 0.0);

    // OCC impulse is dampened more strongly when emotional stability is higher.
    const PadMood imp_calm = ApplyOccImpulse(base, -0.5, 0.5, -0.4, calm_traits);
    const PadMood imp_sens = ApplyOccImpulse(base, -0.5, 0.5, -0.4, sensitive_traits);
    CHECK(std::abs(imp_calm.p - base.p) < std::abs(imp_sens.p - base.p));

    // Monotonic convergence toward baseline across elapsed time.
    const PadMood d1 = DecayPadTowardBaseline(imp_calm, calm_traits, 30.0);
    const PadMood d2 = DecayPadTowardBaseline(d1, calm_traits, 120.0);
    CHECK(std::abs(d1.p - base.p) < std::abs(imp_calm.p - base.p));
    CHECK(std::abs(d2.p - base.p) < std::abs(d1.p - base.p));

    // All 8 octants map to non-empty mood & expression pairs.
    for (double p : {-0.5, 0.5}) {
        for (double a : {-0.5, 0.5}) {
            for (double d : {-0.5, 0.5}) {
                const auto pair = PadToMoodAndExpression({p, a, d});
                CHECK_FALSE(pair.mood.empty());
                CHECK_FALSE(pair.expression_tag.empty());
            }
        }
    }
}

TEST_CASE("companion_cognition: 5-drive homeostasis and inner thought cap") {
    BigFiveTraits traits;
    DriveState init{0.70, 0.50, 0.40, 0.50, 0.50};

    const auto awake = StepDrives(init, traits, 120.0, 14, false, false, false);
    CHECK(awake.drives.energy < init.energy);
    CHECK(awake.drives.curiosity > init.curiosity);
    CHECK(awake.drives.relatedness > init.relatedness);

    const auto quiet = StepDrives(awake.drives, traits, 180.0, 2, true, false, false);
    CHECK(quiet.drives.energy > awake.drives.energy);

    const auto after_chat_study = StepDrives(awake.drives, traits, 10.0, 15, false, true, true);
    CHECK(after_chat_study.drives.relatedness < awake.drives.relatedness);
    CHECK(after_chat_study.drives.curiosity < awake.drives.curiosity);
    CHECK(after_chat_study.drives.competence > awake.drives.competence);

    std::vector<InnerThought> pool;
    for (int i = 0; i < 16; ++i) {
        PushInnerThought(pool, {"", "thought-" + std::to_string(i), "life", 0.35, 1000 + i, false}, 12);
    }
    CHECK(pool.size() == 12);
}

TEST_CASE("companion_cognition: Horvitz proactive utility and consecutive-ignore backoff") {
    const std::int64_t now = 1798545600000LL;
    DriveState high_drives{0.8, 0.7, 0.9, 0.5, 0.6};
    std::vector<InnerThought> urgent = {{"t1", "忽然想到一个问题", "life", 0.85, now, false}};

    const auto disabled = EvaluateProactiveUtility(false, false, 0, now, 180, 0, 3, high_drives,
                                                   urgent, 0, 0.45, false, 14);
    CHECK_FALSE(disabled.should_initiate);

    const auto quiet = EvaluateProactiveUtility(true, true, 0, now, 180, 0, 3, high_drives,
                                                urgent, 0, 0.45, false, 2);
    CHECK_FALSE(quiet.should_initiate);

    const auto cooldown = EvaluateProactiveUtility(true, false, now - 60000, now, 180, 0, 3,
                                                   high_drives, urgent, 0, 0.45, false, 14);
    CHECK_FALSE(cooldown.should_initiate);

    const auto quota = EvaluateProactiveUtility(true, false, 0, now, 180, 3, 3, high_drives,
                                                urgent, 0, 0.45, false, 14);
    CHECK_FALSE(quota.should_initiate);

    const auto ok = EvaluateProactiveUtility(true, false, 0, now, 180, 0, 3, high_drives,
                                             urgent, 0, 0.45, true, 14);
    CHECK(ok.should_initiate);
    CHECK(ok.net_utility >= ok.threshold);

    // Consecutive ignores raise the effective threshold and suppress initiation.
    const auto backed_off = EvaluateProactiveUtility(true, false, 0, now, 180, 0, 3, high_drives,
                                                     urgent, 4, 0.45, false, 14);
    CHECK(backed_off.threshold > ok.threshold);
    CHECK_FALSE(backed_off.should_initiate);
}

TEST_CASE("companion_cognition: relationship stages, maxStageCap, ESConv, and directive") {
    const auto sig = ComputeImplicitSignals("好累", 23, 23, 8, 1000, 1000 + 86400000LL * 3);
    CHECK(sig.very_short);
    CHECK_FALSE(sig.no_punctuation);
    CHECK(sig.late_night);
    CHECK(sig.long_gap);

    const auto long_sig = ComputeImplicitSignals("今天真的好累一直开会到晚上都没休息", 14, 23, 8, 1000, 2000);
    CHECK_FALSE(long_sig.very_short);
    CHECK(long_sig.no_punctuation);
    CHECK_FALSE(long_sig.late_night);
    CHECK_FALSE(long_sig.long_gap);

    RelationshipState rel;
    rel.max_stage_cap = "exploratory";
    rel.active_days = 30;
    rel.turn_count = 100;
    rel.trust_score = 0.95;
    AdvanceRelationshipStage(rel, "2026-12-29", 30, true, true);
    CHECK(StageRank(rel.stage) <= StageRank("exploratory"));
    CHECK(rel.repair_count == 1);

    UpdateSupportMode(rel, true, false, false);
    CHECK((rel.support_mode == "validation" || rel.support_mode == "exploration"));
    UpdateSupportMode(rel, false, true, false);
    CHECK(rel.support_mode == "action");
    UpdateSupportMode(rel, false, false, true);
    CHECK(rel.support_mode == "casual");

    rel.shared_symbols.push_back({"s1", "停顿热茶", "晚间休息暗号", "co_created", "confirmed", "", "", 2, 100, 100});
    rel.user_state.factual_state = "周五演示";
    rel.user_state.personal_affect_state = "担心节奏太紧";
    const std::string directive = BuildRelationalAndStrategyDirective(rel, {0.2, -0.1, 0.1}, 1000);
    CHECK_FALSE(directive.empty());
    CHECK(directive.find("停顿热茶") != std::string::npos);
}
