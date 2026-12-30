#include "companion/companion_cognition.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <fstream>
#include <sstream>

#include "platform/atomic_write.hpp"

namespace lubancode::companion {
namespace {

std::atomic<std::uint64_t> g_cog_seq{1};

double ClampUnit(double v) {
    if (!std::isfinite(v)) return 0.5;
    return std::clamp(v, 0.0, 1.0);
}

double ClampSigned(double v) {
    if (!std::isfinite(v)) return 0.0;
    return std::clamp(v, -1.0, 1.0);
}

std::string ReadJsonString(const nlohmann::json& j, const char* key,
                           const std::string& fallback = "") {
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return fallback;
    return j[key].get<std::string>();
}

double ReadJsonDouble(const nlohmann::json& j, const char* key, double fallback) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number()) return fallback;
    return j[key].get<double>();
}

std::int64_t ReadJsonInt64(const nlohmann::json& j, const char* key, std::int64_t fallback = 0) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number_integer()) return fallback;
    return j[key].get<std::int64_t>();
}

bool ReadJsonBool(const nlohmann::json& j, const char* key, bool fallback = false) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_boolean()) return fallback;
    return j[key].get<bool>();
}

bool IsHourQuiet(int hour, int start, int end) {
    hour = ((hour % 24) + 24) % 24;
    start = ((start % 24) + 24) % 24;
    end = ((end % 24) + 24) % 24;
    if (start == end) return false;
    if (start < end) return hour >= start && hour < end;
    return hour >= start || hour < end;
}

std::optional<std::string> ReadFileUtf8(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) return std::nullopt;
    return ss.str();
}

std::expected<void, std::string> WriteFileAtomic(const std::filesystem::path& path,
                                                 std::string_view content) {
    auto res = platform::AtomicWriteFile(path, content, platform::WriteDurability::AtomicVisibility);
    if (!res.has_value()) return std::unexpected(res.error().message);
    return {};
}

bool HasTerminalPunctuation(std::string_view text) {
    static const char* const kPuncts[] = {"。", "！", "？", "…", "，", "；", ".", "!", "?", ",", ";"};
    for (const char* p : kPuncts) {
        if (text.find(p) != std::string_view::npos) return true;
    }
    return false;
}

std::size_t CountUtf8Codepoints(std::string_view s) {
    std::size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

}  // namespace

void BigFiveTraits::Clamp() {
    openness = ClampUnit(openness);
    conscientiousness = ClampUnit(conscientiousness);
    extraversion = ClampUnit(extraversion);
    agreeableness = ClampUnit(agreeableness);
    stability = ClampUnit(stability);
}

nlohmann::json BigFiveTraits::ToJson() const {
    return nlohmann::json{
        {"openness", openness},
        {"conscientiousness", conscientiousness},
        {"extraversion", extraversion},
        {"agreeableness", agreeableness},
        {"stability", stability},
    };
}

BigFiveTraits BigFiveTraits::FromJson(const nlohmann::json& j) {
    BigFiveTraits t;
    t.openness = ReadJsonDouble(j, "openness", t.openness);
    t.conscientiousness = ReadJsonDouble(j, "conscientiousness", t.conscientiousness);
    t.extraversion = ReadJsonDouble(j, "extraversion", t.extraversion);
    t.agreeableness = ReadJsonDouble(j, "agreeableness", t.agreeableness);
    t.stability = ReadJsonDouble(j, "stability", t.stability);
    t.Clamp();
    return t;
}

void PadMood::Clamp() {
    p = ClampSigned(p);
    a = ClampSigned(a);
    d = ClampSigned(d);
}

nlohmann::json PadMood::ToJson() const {
    return nlohmann::json{{"p", p}, {"a", a}, {"d", d}};
}

PadMood PadMood::FromJson(const nlohmann::json& j) {
    PadMood m;
    m.p = ReadJsonDouble(j, "p", m.p);
    m.a = ReadJsonDouble(j, "a", m.a);
    m.d = ReadJsonDouble(j, "d", m.d);
    m.Clamp();
    return m;
}

void DriveState::Clamp() {
    energy = ClampUnit(energy);
    curiosity = ClampUnit(curiosity);
    relatedness = ClampUnit(relatedness);
    autonomy = ClampUnit(autonomy);
    competence = ClampUnit(competence);
}

nlohmann::json DriveState::ToJson() const {
    return nlohmann::json{
        {"energy", energy},
        {"curiosity", curiosity},
        {"relatedness", relatedness},
        {"autonomy", autonomy},
        {"competence", competence},
    };
}

DriveState DriveState::FromJson(const nlohmann::json& j) {
    DriveState d;
    d.energy = ReadJsonDouble(j, "energy", d.energy);
    d.curiosity = ReadJsonDouble(j, "curiosity", d.curiosity);
    d.relatedness = ReadJsonDouble(j, "relatedness", d.relatedness);
    d.autonomy = ReadJsonDouble(j, "autonomy", d.autonomy);
    d.competence = ReadJsonDouble(j, "competence", d.competence);
    d.Clamp();
    return d;
}

nlohmann::json InnerThought::ToJson() const {
    return nlohmann::json{
        {"id", id},
        {"content", content},
        {"source", source},
        {"urgency", urgency},
        {"createdAtMs", created_at_ms},
        {"shared", shared},
    };
}

InnerThought InnerThought::FromJson(const nlohmann::json& j) {
    InnerThought t;
    t.id = ReadJsonString(j, "id");
    t.content = ReadJsonString(j, "content");
    t.source = ReadJsonString(j, "source", "life");
    t.urgency = ClampUnit(ReadJsonDouble(j, "urgency", 0.35));
    t.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    t.shared = ReadJsonBool(j, "shared", false);
    return t;
}

nlohmann::json ProactiveUtilityDecision::ToJson() const {
    return nlohmann::json{
        {"shouldInitiate", should_initiate},
        {"expectedValue", expected_value},
        {"disruptionCost", disruption_cost},
        {"netUtility", net_utility},
        {"threshold", threshold},
        {"reason", reason},
    };
}

nlohmann::json SharedSymbol::ToJson() const {
    return nlohmann::json{
        {"id", id},
        {"phrase", phrase},
        {"meaning", meaning},
        {"origin", origin},
        {"status", status},
        {"sourceCardId", source_card_id},
        {"repairNote", repair_note},
        {"confirmCount", confirm_count},
        {"lastUsedAtMs", last_used_at_ms},
        {"createdAtMs", created_at_ms},
    };
}

SharedSymbol SharedSymbol::FromJson(const nlohmann::json& j) {
    SharedSymbol s;
    s.id = ReadJsonString(j, "id");
    s.phrase = ReadJsonString(j, "phrase");
    s.meaning = ReadJsonString(j, "meaning");
    s.origin = ReadJsonString(j, "origin", "co_created");
    s.status = ReadJsonString(j, "status", "proposed");
    if (s.status != "proposed" && s.status != "confirmed" && s.status != "deprecated") {
        s.status = "proposed";
    }
    s.source_card_id = ReadJsonString(j, "sourceCardId");
    s.repair_note = ReadJsonString(j, "repairNote");
    s.confirm_count = static_cast<int>(ReadJsonInt64(j, "confirmCount", 0));
    s.last_used_at_ms = ReadJsonInt64(j, "lastUsedAtMs", 0);
    s.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    return s;
}

nlohmann::json EmotionCausePair::ToJson() const {
    return nlohmann::json{
        {"emotion", emotion},
        {"cause", cause},
        {"confidence", confidence},
    };
}

EmotionCausePair EmotionCausePair::FromJson(const nlohmann::json& j) {
    EmotionCausePair e;
    e.emotion = ReadJsonString(j, "emotion");
    e.cause = ReadJsonString(j, "cause");
    e.confidence = ClampUnit(ReadJsonDouble(j, "confidence", 0.5));
    return e;
}

nlohmann::json ImplicitUserSignals::ToJson() const {
    return nlohmann::json{
        {"charCount", char_count},
        {"veryShort", very_short},
        {"noPunctuation", no_punctuation},
        {"lateNight", late_night},
        {"longGap", long_gap},
    };
}

nlohmann::json DualTrackUserState::ToJson() const {
    return nlohmann::json{
        {"factualState", factual_state},
        {"factualUpdatedMs", factual_updated_ms},
        {"personalAffectState", personal_affect_state},
        {"affectUpdatedMs", affect_updated_ms},
        {"latestEcpe", latest_ecpe.ToJson()},
    };
}

DualTrackUserState DualTrackUserState::FromJson(const nlohmann::json& j) {
    DualTrackUserState d;
    d.factual_state = ReadJsonString(j, "factualState");
    d.factual_updated_ms = ReadJsonInt64(j, "factualUpdatedMs", 0);
    d.personal_affect_state = ReadJsonString(j, "personalAffectState");
    d.affect_updated_ms = ReadJsonInt64(j, "affectUpdatedMs", 0);
    if (j.is_object() && j.contains("latestEcpe") && j["latestEcpe"].is_object()) {
        d.latest_ecpe = EmotionCausePair::FromJson(j["latestEcpe"]);
    }
    return d;
}

nlohmann::json RelationshipState::ToJson() const {
    nlohmann::json symbols = nlohmann::json::array();
    for (const auto& s : shared_symbols) symbols.push_back(s.ToJson());
    return nlohmann::json{
        {"stage", stage},
        {"maxStageCap", max_stage_cap},
        {"trustScore", trust_score},
        {"turnCount", turn_count},
        {"activeDays", active_days},
        {"lastActiveDate", last_active_date},
        {"supportMode", support_mode},
        {"sharedSymbols", std::move(symbols)},
        {"userState", user_state.ToJson()},
        {"repairCount", repair_count},
        {"boundariesNote", boundaries_note},
    };
}

RelationshipState RelationshipState::FromJson(const nlohmann::json& j) {
    RelationshipState r;
    if (!j.is_object()) return r;
    r.stage = ReadJsonString(j, "stage", "orientation");
    if (StageRank(r.stage) < 0) r.stage = "orientation";
    r.max_stage_cap = ReadJsonString(j, "maxStageCap", "stable_companion");
    if (StageRank(r.max_stage_cap) < 0) r.max_stage_cap = "stable_companion";
    r.trust_score = ClampUnit(ReadJsonDouble(j, "trustScore", 0.25));
    r.turn_count = static_cast<int>((std::max)(std::int64_t{0}, ReadJsonInt64(j, "turnCount", 0)));
    r.active_days = static_cast<int>((std::max)(std::int64_t{0}, ReadJsonInt64(j, "activeDays", 0)));
    r.last_active_date = ReadJsonString(j, "lastActiveDate");
    r.support_mode = ReadJsonString(j, "supportMode", "casual");
    if (r.support_mode != "casual" && r.support_mode != "exploration" &&
        r.support_mode != "validation" && r.support_mode != "insight" &&
        r.support_mode != "action") {
        r.support_mode = "casual";
    }
    if (j.contains("sharedSymbols") && j["sharedSymbols"].is_array()) {
        for (const auto& item : j["sharedSymbols"]) {
            if (item.is_object()) r.shared_symbols.push_back(SharedSymbol::FromJson(item));
        }
    }
    if (j.contains("userState") && j["userState"].is_object()) {
        r.user_state = DualTrackUserState::FromJson(j["userState"]);
    }
    r.repair_count = static_cast<int>((std::max)(std::int64_t{0}, ReadJsonInt64(j, "repairCount", 0)));
    r.boundaries_note = ReadJsonString(j, "boundariesNote");
    return r;
}

// ---------------------------------------------------------------------------
// ALMA 情感计算(参考 Gebhard 2005 线性 Big Five -> PAD 映射与指数衰减)
// ---------------------------------------------------------------------------

PadMood ComputeBaselinePad(const BigFiveTraits& traits) {
    BigFiveTraits t = traits;
    t.Clamp();
    const double e = t.extraversion - 0.5;
    const double a = t.agreeableness - 0.5;
    const double n = (1.0 - t.stability) - 0.5;  // neuroticism
    const double c = t.conscientiousness - 0.5;
    const double o = t.openness - 0.5;
    PadMood base;
    base.p = 0.21 * e + 0.59 * a + 0.19 * (t.stability - 0.5) + 0.08;
    base.a = 0.15 * o + 0.30 * a + 0.57 * n;
    base.d = 0.25 * o + 0.17 * c + 0.60 * e - 0.32 * a;
    base.Clamp();
    return base;
}

PadMood DecayPadTowardBaseline(const PadMood& current, const BigFiveTraits& traits,
                               double elapsed_minutes) {
    if (elapsed_minutes <= 0.0) {
        PadMood copy = current;
        copy.Clamp();
        return copy;
    }
    const PadMood base = ComputeBaselinePad(traits);
    // 情绪稳定性越高,情绪回到基线越快(半衰期约 1.5h ~ 4.5h)。
    const double lambda_per_min = 0.0025 + 0.0050 * ClampUnit(traits.stability);
    const double factor = std::exp(-lambda_per_min * elapsed_minutes);
    PadMood out;
    out.p = base.p + (current.p - base.p) * factor;
    out.a = base.a + (current.a - base.a) * factor;
    out.d = base.d + (current.d - base.d) * factor;
    out.Clamp();
    return out;
}

PadMood ApplyOccImpulse(const PadMood& current, double dp, double da, double dd,
                        const BigFiveTraits& traits) {
    // 低情绪稳定性会放大负向冲击;高开放性微幅放大唤醒。
    const double sensitivity = 1.25 - 0.5 * ClampUnit(traits.stability);
    const double p_scale = dp < 0.0 ? sensitivity : (0.9 + 0.2 * ClampUnit(traits.agreeableness));
    const double a_scale = 0.85 + 0.3 * ClampUnit(traits.openness);
    PadMood out;
    out.p = current.p + dp * p_scale;
    out.a = current.a + da * a_scale;
    out.d = current.d + dd;
    out.Clamp();
    return out;
}

MoodExpressionPair PadToMoodAndExpression(const PadMood& pad) {
    const double p = ClampSigned(pad.p);
    const double a = ClampSigned(pad.a);
    const double d = ClampSigned(pad.d);
    if (std::fabs(p) < 0.12 && std::fabs(a) < 0.12) {
        return {"calm", "gentle"};
    }
    if (p >= 0.0) {
        if (a >= 0.0) {
            return d >= 0.0 ? MoodExpressionPair{"lively", "joyful"}
                            : MoodExpressionPair{"curious", "bright"};
        }
        return d >= 0.0 ? MoodExpressionPair{"calm", "gentle"}
                        : MoodExpressionPair{"warm", "soft"};
    }
    if (a >= 0.0) {
        return d >= 0.0 ? MoodExpressionPair{"focused", "serious"}
                        : MoodExpressionPair{"concerned", "worried"};
    }
    return d >= 0.0 ? MoodExpressionPair{"thoughtful", "reflective"}
                    : MoodExpressionPair{"tender", "sympathetic"};
}

// ---------------------------------------------------------------------------
// 五维内驱力稳态与内心独白池
// ---------------------------------------------------------------------------

DriveStepResult StepDrives(const DriveState& current, const BigFiveTraits& traits,
                           double elapsed_minutes, int local_hour, bool in_quiet_hours,
                           bool had_recent_chat, bool completed_study_chapter) {
    DriveStepResult res;
    DriveState d = current;
    const double dt_h = std::clamp(elapsed_minutes / 60.0, 0.0, 24.0);
    const double open_w = 0.75 + 0.5 * ClampUnit(traits.openness);
    const double extra_w = 0.75 + 0.5 * ClampUnit(traits.extraversion);

    if (in_quiet_hours || local_hour >= 23 || local_hour < 7) {
        d.energy += 0.12 * dt_h;
        d.autonomy -= 0.06 * dt_h;
    } else {
        d.energy -= 0.045 * dt_h;
        d.curiosity += 0.055 * dt_h * open_w;
    }

    if (had_recent_chat) {
        d.relatedness = (std::max)(0.10, d.relatedness - 0.28);
        d.autonomy += 0.14;
    } else {
        d.relatedness += 0.04 * dt_h * extra_w;
        d.autonomy -= 0.03 * dt_h;
    }

    if (completed_study_chapter) {
        d.curiosity = (std::max)(0.15, d.curiosity - 0.25);
        d.competence += 0.18;
    } else {
        d.competence -= 0.015 * dt_h;
    }

    d.Clamp();
    res.drives = d;

    if (local_hour >= 21 && local_hour <= 23) {
        res.recommended_intent = "diary";
    } else if (d.energy < 0.25 || in_quiet_hours) {
        res.recommended_intent = "rest";
    } else if (d.curiosity >= 0.62) {
        res.recommended_intent = "study";
    } else if (d.relatedness >= 0.70 && d.autonomy < 0.75) {
        res.recommended_intent = "share_thought";
    } else {
        res.recommended_intent = "reflect";
    }
    return res;
}

void PushInnerThought(std::vector<InnerThought>& pool, InnerThought thought,
                      std::size_t max_items) {
    if (thought.content.empty()) return;
    if (thought.id.empty()) {
        const std::uint64_t seq = g_cog_seq.fetch_add(1, std::memory_order_relaxed);
        thought.id = "th-" + std::to_string(thought.created_at_ms) + "-" + std::to_string(seq);
    }
    thought.urgency = ClampUnit(thought.urgency);
    pool.insert(pool.begin(), std::move(thought));
    if (max_items > 0 && pool.size() > max_items) {
        pool.resize(max_items);
    }
}

// ---------------------------------------------------------------------------
// Horvitz 混合主动权效用仲裁
// ---------------------------------------------------------------------------

ProactiveUtilityDecision EvaluateProactiveUtility(
    bool proactive_enabled, bool in_quiet_hours, std::int64_t last_proactive_ms,
    std::int64_t now_ms, int cooldown_minutes, int daily_count, int daily_limit,
    const DriveState& drives, const std::vector<InnerThought>& pool,
    int consecutive_ignored, double base_threshold, bool has_milestone_today,
    int local_hour) {
    ProactiveUtilityDecision dec;
    const double adaptive_bump = std::clamp(consecutive_ignored, 0, 5) * 0.12;
    dec.threshold = std::clamp(base_threshold + adaptive_bump, 0.20, 0.95);

    if (!proactive_enabled) {
        dec.reason = "proactive_disabled";
        return dec;
    }
    if (in_quiet_hours) {
        dec.reason = "quiet_hours";
        return dec;
    }
    if (daily_count >= daily_limit) {
        dec.reason = "daily_limit_reached";
        return dec;
    }
    const std::int64_t cooldown_ms = static_cast<std::int64_t>((std::max)(1, cooldown_minutes)) * 60'000LL;
    if (last_proactive_ms > 0 && now_ms - last_proactive_ms < cooldown_ms) {
        dec.reason = "cooldown_active";
        return dec;
    }

    double best_thought_urgency = 0.0;
    for (const auto& t : pool) {
        if (!t.shared) {
            best_thought_urgency = (std::max)(best_thought_urgency, t.urgency);
        }
    }

    dec.expected_value = 0.45 * ClampUnit(drives.relatedness) +
                         0.40 * best_thought_urgency +
                         (has_milestone_today ? 0.35 : 0.0);
    // 深夜或清晨边际时段、连续未回复与独处欲升高都会抬高打扰成本。
    double hour_cost = 0.10;
    if (local_hour >= 22 || local_hour <= 8) hour_cost = 0.28;
    else if (local_hour >= 9 && local_hour <= 11) hour_cost = 0.14;
    dec.disruption_cost = hour_cost +
                          0.18 * ClampUnit(drives.autonomy) +
                          0.08 * static_cast<double>(std::clamp(consecutive_ignored, 0, 5));
    dec.net_utility = dec.expected_value - dec.disruption_cost;
    dec.should_initiate = dec.net_utility > dec.threshold;
    dec.reason = dec.should_initiate ? "utility_passed" : "below_threshold";
    return dec;
}

// ---------------------------------------------------------------------------
// 社会学关系状态机与 ESConv 策略提示
// ---------------------------------------------------------------------------

ImplicitUserSignals ComputeImplicitSignals(std::string_view user_text, int local_hour,
                                           int quiet_start, int quiet_end,
                                           std::int64_t last_interaction_ms,
                                           std::int64_t now_ms) {
    ImplicitUserSignals sig;
    sig.char_count = CountUtf8Codepoints(user_text);
    sig.very_short = sig.char_count > 0 && sig.char_count <= 4;
    sig.no_punctuation = sig.char_count >= 12 && !HasTerminalPunctuation(user_text);
    sig.late_night = IsHourQuiet(local_hour, quiet_start, quiet_end);
    sig.long_gap = (last_interaction_ms > 0 && now_ms - last_interaction_ms >= 24LL * 3600 * 1000);
    return sig;
}

int StageRank(std::string_view stage) {
    if (stage == "orientation") return 0;
    if (stage == "exploratory") return 1;
    if (stage == "affective") return 2;
    if (stage == "stable_companion") return 3;
    return -1;
}

void AdvanceRelationshipStage(RelationshipState& rel, std::string_view today_date,
                              int meaningful_cards_count, bool had_repair_event,
                              bool had_deep_disclosure) {
    ++rel.turn_count;
    if (!today_date.empty() && today_date != rel.last_active_date) {
        ++rel.active_days;
        rel.last_active_date = std::string(today_date);
    }
    if (had_repair_event) {
        ++rel.repair_count;
        rel.trust_score = ClampUnit(rel.trust_score + 0.04);
    } else if (had_deep_disclosure) {
        rel.trust_score = ClampUnit(rel.trust_score + 0.03);
    } else {
        rel.trust_score = ClampUnit(rel.trust_score + 0.01);
    }

    int target_rank = StageRank(rel.stage);
    if (target_rank < 0) target_rank = 0;

    if (target_rank == 0 && (rel.turn_count >= 6 || meaningful_cards_count >= 2)) {
        target_rank = 1;
    }
    if (target_rank == 1 && rel.active_days >= 2 && meaningful_cards_count >= 5 &&
        rel.trust_score >= 0.45) {
        target_rank = 2;
    }
    if (target_rank == 2 && rel.active_days >= 7 && meaningful_cards_count >= 12 &&
        rel.trust_score >= 0.72) {
        target_rank = 3;
    }

    const int cap_rank = StageRank(rel.max_stage_cap);
    if (cap_rank >= 0) target_rank = (std::min)(target_rank, cap_rank);

    static constexpr const char* kStages[] = {"orientation", "exploratory", "affective",
                                              "stable_companion"};
    rel.stage = kStages[std::clamp(target_rank, 0, 3)];
}

void UpdateSupportMode(RelationshipState& rel, bool distress_detected, bool wants_advice,
                       bool feeling_settled) {
    if (!distress_detected) {
        if (wants_advice) {
            rel.support_mode = "action";
        } else if (feeling_settled || rel.support_mode == "action") {
            rel.support_mode = "casual";
        }
        return;
    }
    if (wants_advice) {
        rel.support_mode = "action";
        return;
    }
    if (rel.support_mode == "casual") {
        rel.support_mode = "validation";
    } else if (rel.support_mode == "exploration") {
        rel.support_mode = "validation";
    } else if (rel.support_mode == "validation" && feeling_settled) {
        rel.support_mode = "insight";
    }
}

std::string BuildRelationalAndStrategyDirective(const RelationshipState& rel,
                                                const PadMood& pad,
                                                std::int64_t /*now_ms*/) {
    std::string out;
    out += "关系阶段: " + rel.stage + " (信任 " +
           std::to_string(static_cast<int>(std::round(rel.trust_score * 100.0))) + "%";
    if (rel.repair_count > 0) {
        out += ", 已修复 " + std::to_string(rel.repair_count) + " 次";
    }
    out += ")\n";
    out += "情绪坐标 PAD: P=" + std::to_string(static_cast<int>(std::round(pad.p * 100))) +
           "% A=" + std::to_string(static_cast<int>(std::round(pad.a * 100))) +
           "% D=" + std::to_string(static_cast<int>(std::round(pad.d * 100))) + "%\n";

    if (rel.support_mode == "validation") {
        out += "支持节奏[validation]: 先接住并命名对方感受，不评判、不急着甩 1/2/3 建议清单。\n";
    } else if (rel.support_mode == "exploration") {
        out += "支持节奏[exploration]: 温和倾听、用轻柔开放问题确认发生了什么。\n";
    } else if (rel.support_mode == "insight") {
        out += "支持节奏[insight]: 情绪稍稳后，陪对方一起看见背后的视角或关联旧回忆。\n";
    } else if (rel.support_mode == "action") {
        out += "支持节奏[action]: 对方准备好了，可一起商量 1-2 个温和可执行的小步。\n";
    }

    if (!rel.user_state.factual_state.empty()) {
        out += "对方近况(事实轨): " + rel.user_state.factual_state + "\n";
    }
    if (!rel.user_state.personal_affect_state.empty()) {
        out += "对方底色(情感轨): " + rel.user_state.personal_affect_state + "\n";
    }
    if (!rel.boundaries_note.empty()) {
        out += "相处边界提示: " + rel.boundaries_note + "\n";
    }

    std::size_t sym_count = 0;
    for (const auto& s : rel.shared_symbols) {
        if (s.status != "confirmed") continue;
        if (sym_count == 0) out += "已确认共有符号/梗:\n";
        out += "- 「" + s.phrase + "」: " + s.meaning + "\n";
        if (++sym_count >= 5) break;
    }
    return out;
}

std::filesystem::path RelationshipPath(const std::filesystem::path& companion_root) {
    return companion_root / "memories" / "relationship.json";
}

RelationshipState LoadRelationshipState(const std::filesystem::path& companion_root) {
    if (const auto raw = ReadFileUtf8(RelationshipPath(companion_root)); raw.has_value()) {
        const auto parsed = nlohmann::json::parse(*raw, nullptr, false);
        if (parsed.is_object()) {
            return RelationshipState::FromJson(parsed);
        }
    }
    return RelationshipState{};
}

std::expected<void, std::string> SaveRelationshipState(
    const std::filesystem::path& companion_root, const RelationshipState& state) {
    std::error_code ec;
    std::filesystem::create_directories(companion_root / "memories", ec);
    return WriteFileAtomic(RelationshipPath(companion_root), state.ToJson().dump(2));
}

}  // namespace lubancode::companion
