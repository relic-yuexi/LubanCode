// 伴侣认知与情感动力学(engine 层纯库):
//   - ALMA 三层情感:Big Five 参数化人格 -> PAD 连续心境与情绪惯性 -> OCC 脉冲映射
//   - 五维内驱力稳态(Homeostasis / SDT)与内心独白池
//   - Horvitz 混合主动权期望效用仲裁与连续未回复自适应退让
//   - 社会渗透阶段状态机、私密词源(Shared Symbols)、双轨用户状态与 ESConv 策略提示
//
// 边界纪律:纯算法与 JSON 存储,不碰 std::cin/cout/cerr/clog、cli/*、app/* 或 lubancore/*。
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace lubancode::companion {

struct BigFiveTraits {
    double openness = 0.68;
    double conscientiousness = 0.62;
    double extraversion = 0.52;
    double agreeableness = 0.72;
    double stability = 0.66;

    void Clamp();
    nlohmann::json ToJson() const;
    static BigFiveTraits FromJson(const nlohmann::json& j);
};

struct PadMood {
    double p = 0.15;  // Pleasure [-1, 1]
    double a = -0.10; // Arousal [-1, 1]
    double d = 0.10;  // Dominance [-1, 1]

    void Clamp();
    nlohmann::json ToJson() const;
    static PadMood FromJson(const nlohmann::json& j);
};

struct MoodExpressionPair {
    std::string mood;
    std::string expression_tag;
};

struct DriveState {
    double energy = 0.75;
    double curiosity = 0.55;
    double relatedness = 0.45;
    double autonomy = 0.50;
    double competence = 0.55;

    void Clamp();
    nlohmann::json ToJson() const;
    static DriveState FromJson(const nlohmann::json& j);
};

struct InnerThought {
    std::string id;
    std::string content;
    std::string source = "life";  // "life" | "study" | "turn" | "memory" | "repair"
    double urgency = 0.35;        // [0, 1]
    std::int64_t created_at_ms = 0;
    bool shared = false;

    nlohmann::json ToJson() const;
    static InnerThought FromJson(const nlohmann::json& j);
};

struct DriveStepResult {
    DriveState drives;
    // "study" | "diary" | "reflect" | "share_thought" | "rest"
    std::string recommended_intent = "reflect";
};

struct ProactiveUtilityDecision {
    bool should_initiate = false;
    double expected_value = 0.0;
    double disruption_cost = 0.0;
    double net_utility = 0.0;
    double threshold = 0.45;
    std::string reason;

    nlohmann::json ToJson() const;
};

struct SharedSymbol {
    std::string id;
    std::string phrase;
    std::string meaning;
    std::string origin = "co_created";  // "user" | "companion" | "co_created"
    std::string status = "proposed";    // "proposed" | "confirmed" | "deprecated"
    std::string source_card_id;
    std::string repair_note;
    int confirm_count = 0;
    std::int64_t last_used_at_ms = 0;
    std::int64_t created_at_ms = 0;

    nlohmann::json ToJson() const;
    static SharedSymbol FromJson(const nlohmann::json& j);
};

struct EmotionCausePair {
    std::string emotion;
    std::string cause;
    double confidence = 0.5;

    nlohmann::json ToJson() const;
    static EmotionCausePair FromJson(const nlohmann::json& j);
};

struct ImplicitUserSignals {
    std::size_t char_count = 0;
    bool very_short = false;
    bool no_punctuation = false;
    bool late_night = false;
    bool long_gap = false;

    nlohmann::json ToJson() const;
};

struct DualTrackUserState {
    std::string factual_state;         // 快变:当下具体事件/任务/DDL
    std::int64_t factual_updated_ms = 0;
    std::string personal_affect_state; // 慢变:底层情绪、担忧、在意的核心
    std::int64_t affect_updated_ms = 0;
    EmotionCausePair latest_ecpe;

    nlohmann::json ToJson() const;
    static DualTrackUserState FromJson(const nlohmann::json& j);
};

struct RelationshipState {
    // "orientation" | "exploratory" | "affective" | "stable_companion"
    std::string stage = "orientation";
    std::string max_stage_cap = "stable_companion";
    double trust_score = 0.25;  // [0, 1]
    int turn_count = 0;
    int active_days = 0;
    std::string last_active_date;
    // "casual" | "exploration" | "validation" | "insight" | "action"
    std::string support_mode = "casual";
    std::vector<SharedSymbol> shared_symbols;
    DualTrackUserState user_state;
    int repair_count = 0;
    std::string boundaries_note;

    nlohmann::json ToJson() const;
    static RelationshipState FromJson(const nlohmann::json& j);
};

// ALMA 纯函数
PadMood ComputeBaselinePad(const BigFiveTraits& traits);
PadMood DecayPadTowardBaseline(const PadMood& current, const BigFiveTraits& traits,
                               double elapsed_minutes);
PadMood ApplyOccImpulse(const PadMood& current, double dp, double da, double dd,
                        const BigFiveTraits& traits);
MoodExpressionPair PadToMoodAndExpression(const PadMood& pad);

// 五维内驱力与内心独白纯函数
DriveStepResult StepDrives(const DriveState& current, const BigFiveTraits& traits,
                           double elapsed_minutes, int local_hour, bool in_quiet_hours,
                           bool had_recent_chat, bool completed_study_chapter);
void PushInnerThought(std::vector<InnerThought>& pool, InnerThought thought,
                      std::size_t max_items = 12);

// Horvitz 混合主动权效用仲裁
ProactiveUtilityDecision EvaluateProactiveUtility(
    bool proactive_enabled, bool in_quiet_hours, std::int64_t last_proactive_ms,
    std::int64_t now_ms, int cooldown_minutes, int daily_count, int daily_limit,
    const DriveState& drives, const std::vector<InnerThought>& pool,
    int consecutive_ignored, double base_threshold, bool has_milestone_today,
    int local_hour);

// 社会学与 ESConv 纯函数
ImplicitUserSignals ComputeImplicitSignals(std::string_view user_text, int local_hour,
                                           int quiet_start, int quiet_end,
                                           std::int64_t last_interaction_ms,
                                           std::int64_t now_ms);
int StageRank(std::string_view stage);
void AdvanceRelationshipStage(RelationshipState& rel, std::string_view today_date,
                              int meaningful_cards_count, bool had_repair_event,
                              bool had_deep_disclosure);
void UpdateSupportMode(RelationshipState& rel, bool distress_detected, bool wants_advice,
                       bool feeling_settled);
std::string BuildRelationalAndStrategyDirective(const RelationshipState& rel,
                                                const PadMood& pad,
                                                std::int64_t now_ms);

// 持久化 (<companion_root>/memories/relationship.json)
std::filesystem::path RelationshipPath(const std::filesystem::path& companion_root);
RelationshipState LoadRelationshipState(const std::filesystem::path& companion_root);
std::expected<void, std::string> SaveRelationshipState(
    const std::filesystem::path& companion_root, const RelationshipState& state);

}  // namespace lubancode::companion
