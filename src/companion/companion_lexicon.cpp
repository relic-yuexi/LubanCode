#include "companion/companion_lexicon.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <fstream>
#include <map>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "platform/atomic_write.hpp"
#include "platform/text_encoding.hpp"

namespace lubancode::companion {
namespace {

std::atomic<std::uint64_t> g_lex_seq{1};

std::string Trim(std::string_view sv) {
    std::size_t s = 0;
    while (s < sv.size() && std::isspace(static_cast<unsigned char>(sv[s])) != 0) ++s;
    std::size_t e = sv.size();
    while (e > s && std::isspace(static_cast<unsigned char>(sv[e - 1])) != 0) --e;
    return std::string(sv.substr(s, e - s));
}

std::string ToLowerAscii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        out.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? (c - 'A' + 'a') : c));
    }
    return out;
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
    if (!res.has_value()) {
        return std::unexpected(res.error().message);
    }
    return {};
}

std::string ReadJsonString(const nlohmann::json& j, const char* key,
                           const std::string& fallback = "") {
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return fallback;
    return j[key].get<std::string>();
}

std::int64_t ReadJsonInt64(const nlohmann::json& j, const char* key, std::int64_t fallback = 0) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_number_integer()) return fallback;
    return j[key].get<std::int64_t>();
}

bool ReadJsonBool(const nlohmann::json& j, const char* key, bool fallback = false) {
    if (!j.is_object() || !j.contains(key) || !j[key].is_boolean()) return fallback;
    return j[key].get<bool>();
}

std::vector<std::string> ReadJsonStringVec(const nlohmann::json& j, const char* key) {
    std::vector<std::string> out;
    if (!j.is_object() || !j.contains(key) || !j[key].is_array()) return out;
    for (const auto& item : j[key]) {
        if (item.is_string()) {
            std::string val = Trim(item.get<std::string>());
            if (!val.empty()) out.push_back(std::move(val));
        }
    }
    return out;
}

void DedupeAppend(std::vector<std::string>& dst, const std::vector<std::string>& src,
                  std::size_t max_items = 24) {
    std::unordered_set<std::string> seen;
    for (const auto& s : dst) seen.insert(ToLowerAscii(s));
    for (const auto& raw : src) {
        if (dst.size() >= max_items) break;
        const std::string t = Trim(raw);
        if (t.empty()) continue;
        const std::string key = ToLowerAscii(t);
        if (seen.insert(key).second) {
            dst.push_back(t);
        }
    }
}

bool IsStopword(std::string_view token) {
    static const std::unordered_set<std::string_view> kStops = {
        "the", "and", "for", "that", "this", "with", "from", "your", "have", "are", "was",
        "were", "will", "would", "could", "should", "about", "what", "when", "where", "how",
        "why", "who", "you", "not", "but", "all", "can", "had", "her", "his", "our", "out",
        "day", "get", "has", "him", "its", "may", "now", "see", "way", "just", "like", "very",
        "much", "some", "also", "been", "into", "more", "than", "then", "they", "them", "been",
        "我们", "你们", "他们", "自己", "东西", "感觉", "今天", "昨天", "明天", "这个", "那个",
        "什么", "怎么", "为什么", "因为", "所以", "但是", "还是", "觉得", "可以", "应该",
        "已经", "就是", "一下", "一个", "有点", "一些", "没有", "不是", "真的", "最近",
        "刚才", "时候", "事情", "知道", "如果", "而且", "不过", "虽然", "可能", "还有",
        "这里", "那里", "这样", "那样", "比较", "非常", "特别", "一直", "还是", "正在",
    };
    return kStops.count(token) > 0;
}

bool IsBroadNoiseTerm(std::string_view term) {
    const std::string lower = ToLowerAscii(Trim(term));
    if (lower.empty()) return true;
    if (!ContainsCjkCodepoint(lower) && lower.size() <= 2) return true;
    return IsStopword(lower);
}

std::string MakeSafeSlug(std::string_view raw) {
    std::string out;
    out.reserve(32);
    for (unsigned char c : raw) {
        if (std::isalnum(c) != 0) {
            out.push_back(static_cast<char>(std::tolower(c)));
        } else if ((c == '_' || c == '-' || c == ' ') && !out.empty() && out.back() != '-') {
            out.push_back('-');
        }
        if (out.size() >= 32) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    if (out.empty()) out = "term";
    return out;
}

std::size_t Utf8CharLen(unsigned char lead) {
    if ((lead & 0x80) == 0) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

bool IsCjkLeadByte(std::string_view sv, std::size_t pos) {
    const unsigned char c0 = static_cast<unsigned char>(sv[pos]);
    if (c0 >= 0xE4 && c0 <= 0xE9 && pos + 2 < sv.size()) return true;
    if (c0 == 0xE3 && pos + 2 < sv.size()) {
        const unsigned char c1 = static_cast<unsigned char>(sv[pos + 1]);
        if (c1 >= 0x90 && c1 <= 0xBF) return true;  // CJK Ext A / kana
    }
    return false;
}

bool IsTermBoundaryMatch(std::string_view token, std::string_view candidate) {
    if (token.empty() || candidate.empty()) return false;
    const std::string t = ToLowerAscii(token);
    const std::string c = ToLowerAscii(candidate);
    if (t == c) return true;
    if (ContainsCjkCodepoint(t) && ContainsCjkCodepoint(c)) {
        // 允许 >= 2 字符的中文子串命中(如「推石头」匹配「推石头上山」)。
        if (t.size() >= 6 && c.find(t) != std::string::npos) return true;
        if (c.size() >= 6 && t.find(c) != std::string::npos) return true;
    }
    return false;
}

LexiconEntry CoreEntry(const char* id, const char* canonical,
                       std::initializer_list<const char*> zh,
                       std::initializer_list<const char*> en,
                       std::initializer_list<const char*> tags) {
    LexiconEntry e;
    e.id = id;
    e.layer = "core";
    e.canonical = canonical;
    for (const char* s : zh) e.zh.emplace_back(s);
    for (const char* s : en) e.en.emplace_back(s);
    for (const char* s : tags) e.related_tags.emplace_back(s);
    e.origin = "core";
    e.pinned = true;
    return e;
}

}  // namespace

bool IsValidLexiconId(std::string_view id) {
    if (id.empty() || id.size() > 96) return false;
    for (unsigned char c : id) {
        if (std::isalnum(c) == 0 && c != '_' && c != '-') return false;
    }
    return true;
}

bool ContainsCjkCodepoint(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        if (IsCjkLeadByte(text, i)) return true;
        i += Utf8CharLen(static_cast<unsigned char>(text[i]));
    }
    return false;
}

std::string EscapeRegexLiteral(std::string_view literal) {
    std::string out;
    out.reserve(literal.size() + 8);
    for (char ch : literal) {
        switch (ch) {
            case '\\':
            case '.':
            case '+':
            case '*':
            case '?':
            case '(':
            case ')':
            case '[':
            case ']':
            case '{':
            case '}':
            case '|':
            case '^':
            case '$':
                out.push_back('\\');
                out.push_back(ch);
                break;
            case '\n':
            case '\r':
            case '\0':
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

nlohmann::json LexiconEntry::ToJson() const {
    return nlohmann::json{
        {"id", id},
        {"layer", layer},
        {"canonical", canonical},
        {"zh", zh},
        {"en", en},
        {"relatedTags", related_tags},
        {"hitCount", hit_count},
        {"lastHitAtMs", last_hit_at_ms},
        {"createdAtMs", created_at_ms},
        {"origin", origin},
        {"pinned", pinned},
    };
}

LexiconEntry LexiconEntry::FromJson(const nlohmann::json& j) {
    LexiconEntry e;
    e.id = ReadJsonString(j, "id");
    e.layer = ReadJsonString(j, "layer", "topic");
    if (e.layer != "core" && e.layer != "topic" && e.layer != "personal") {
        e.layer = "topic";
    }
    e.canonical = ReadJsonString(j, "canonical");
    e.zh = ReadJsonStringVec(j, "zh");
    e.en = ReadJsonStringVec(j, "en");
    e.related_tags = ReadJsonStringVec(j, "relatedTags");
    e.hit_count = ReadJsonInt64(j, "hitCount", 0);
    e.last_hit_at_ms = ReadJsonInt64(j, "lastHitAtMs", 0);
    e.created_at_ms = ReadJsonInt64(j, "createdAtMs", 0);
    e.origin = ReadJsonString(j, "origin", "auto");
    e.pinned = ReadJsonBool(j, "pinned", false);
    return e;
}

nlohmann::json LexiconStoreData::ToJson() const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : entries) arr.push_back(e.ToJson());
    return nlohmann::json{
        {"version", version},
        {"lastMaintainedAtMs", last_maintained_at_ms},
        {"cardsSinceMaintenance", cards_since_maintenance},
        {"entries", std::move(arr)},
    };
}

LexiconStoreData LexiconStoreData::FromJson(const nlohmann::json& j) {
    LexiconStoreData d;
    if (!j.is_object()) return d;
    d.version = static_cast<int>(ReadJsonInt64(j, "version", 1));
    d.last_maintained_at_ms = ReadJsonInt64(j, "lastMaintainedAtMs", 0);
    d.cards_since_maintenance = static_cast<int>(ReadJsonInt64(j, "cardsSinceMaintenance", 0));
    if (j.contains("entries") && j["entries"].is_array()) {
        for (const auto& item : j["entries"]) {
            if (!item.is_object()) continue;
            auto e = LexiconEntry::FromJson(item);
            if (!e.id.empty() && IsValidLexiconId(e.id)) {
                d.entries.push_back(std::move(e));
            }
        }
    }
    return d;
}

nlohmann::json GrepMissRecord::ToJson() const {
    return nlohmann::json{
        {"timestampMs", timestamp_ms},
        {"query", query},
        {"tokens", tokens},
        {"scope", scope},
        {"hitCount", hit_count},
        {"expandedUsed", expanded_used},
        {"modelTier", model_tier},
    };
}

GrepMissRecord GrepMissRecord::FromJson(const nlohmann::json& j) {
    GrepMissRecord r;
    r.timestamp_ms = ReadJsonInt64(j, "timestampMs", 0);
    r.query = ReadJsonString(j, "query");
    r.tokens = ReadJsonStringVec(j, "tokens");
    r.scope = ReadJsonString(j, "scope", "all");
    r.hit_count = static_cast<std::size_t>((std::max)(std::int64_t{0}, ReadJsonInt64(j, "hitCount", 0)));
    r.expanded_used = ReadJsonBool(j, "expandedUsed", false);
    r.model_tier = ReadJsonString(j, "modelTier");
    return r;
}

nlohmann::json LexiconMaintenanceReport::ToJson() const {
    return nlohmann::json{
        {"mergedClusters", merged_clusters},
        {"addedFromMisses", added_from_misses},
        {"addedFromSuggestions", added_from_suggestions},
        {"prunedEntries", pruned_entries},
        {"totalEntries", total_entries},
        {"rolledBackAvailable", rolled_back_available},
    };
}

std::vector<LexiconEntry> BuiltinCoreLexiconEntries() {
    // 90 组 L1 双语通用概念种子:情绪/心境、关系/沟通、生活/作息、学习/哲学/工程。
    return {
        // --- 情绪与心理状态 (26) ---
        CoreEntry("core-burnout", "burnout_exhaustion", {"内耗", "倦怠", "心累", "卷不动", "掏空", "推石头"}, {"burnout", "exhaustion", "drained", "overwhelmed"}, {"情绪", "工作压力"}),
        CoreEntry("core-anxiety", "anxiety_worry", {"焦虑", "担心", "紧张", "不安", "发慌", "心慌"}, {"anxiety", "anxious", "worry", "nervous", "uneasy"}, {"情绪"}),
        CoreEntry("core-sadness", "sadness_grief", {"难过", "伤心", "失落", "低落", "委屈", "想哭"}, {"sad", "sadness", "grief", "down", "hurt"}, {"情绪"}),
        CoreEntry("core-loneliness", "loneliness", {"孤独", "寂寞", "孤单", "没人懂", "冷清"}, {"lonely", "loneliness", "isolated", "solitude"}, {"情绪", "关系"}),
        CoreEntry("core-anger", "anger_frustration", {"生气", "愤怒", "火大", "恼火", "烦躁", "崩溃"}, {"angry", "frustrated", "irritated", "annoyed"}, {"情绪"}),
        CoreEntry("core-calm", "calm_peace", {"平静", "安心", "踏实", "松弛", "安静", "宁静"}, {"calm", "peaceful", "serene", "relaxed", "grounded"}, {"情绪"}),
        CoreEntry("core-joy", "joy_happiness", {"开心", "高兴", "快乐", "满足", "雀跃", "好心情"}, {"happy", "joy", "delighted", "cheerful", "glad"}, {"情绪"}),
        CoreEntry("core-gratitude", "gratitude", {"感激", "谢谢", "感谢", "珍惜", "庆幸"}, {"grateful", "gratitude", "thankful", "appreciate"}, {"情绪", "关系"}),
        CoreEntry("core-guilt", "guilt_shame", {"内疚", "愧疚", "自责", "抱歉", "后悔"}, {"guilt", "guilty", "regret", "shame", "remorse"}, {"情绪"}),
        CoreEntry("core-imposter", "imposter_doubt", {"自我怀疑", "配得感", "冒名顶替", "不行", "没底气"}, {"imposter syndrome", "self-doubt", "inadequate", "insecure"}, {"情绪", "成长"}),
        CoreEntry("core-rumination", "rumination", {"反刍", "胡思乱想", "钻牛角尖", "放不下", "耿耿于怀"}, {"rumination", "overthinking", "obsessing"}, {"情绪"}),
        CoreEntry("core-stress", "stress_pressure", {"压力", "压抑", "喘不过气", "负荷", "紧绷"}, {"stress", "pressure", "overwhelmed", "tension"}, {"情绪", "工作"}),
        CoreEntry("core-hope", "hope_optimism", {"希望", "期待", "盼头", "憧憬", "向往"}, {"hope", "hopeful", "optimism", "looking forward"}, {"情绪"}),
        CoreEntry("core-boredom", "boredom_numb", {"无聊", "空虚", "麻木", "没劲", "提不起劲"}, {"bored", "boredom", "empty", "numb", "unmotivated"}, {"情绪"}),
        CoreEntry("core-fear", "fear_dread", {"害怕", "恐惧", "畏缩", "发怵", "不敢"}, {"fear", "afraid", "scared", "dread"}, {"情绪"}),
        CoreEntry("core-proud", "pride_accomplished", {"成就感", "骄傲", "自豪", "顺利", "搞定"}, {"proud", "pride", "accomplished", "milestone"}, {"成长"}),
        CoreEntry("core-relief", "relief", {"松了口气", "释然", "轻松", "解脱", "终于"}, {"relief", "relieved", "closure", "unburdened"}, {"情绪"}),
        CoreEntry("core-nostalgia", "nostalgia", {"怀念", "想念", "旧时光", "回忆", "往事"}, {"nostalgia", "nostalgic", "miss", "reminisce"}, {"记忆"}),
        CoreEntry("core-confusion", "confusion", {"迷茫", "困惑", "混乱", "看不清", "不知道"}, {"confused", "confusion", "lost", "uncertain"}, {"思考"}),
        CoreEntry("core-curiosity", "curiosity", {"好奇", "想了解", "有趣", "琢磨", "探索"}, {"curious", "curiosity", "intrigued", "explore"}, {"学习"}),
        CoreEntry("core-empathy", "empathy_comfort", {"共情", "理解", "接住", "安慰", "倾听", "陪伴"}, {"empathy", "validation", "comfort", "support", "heard"}, {"关系"}),
        CoreEntry("core-tired", "fatigue_tired", {"累", "疲惫", "困", "乏力", "没电", "精力耗尽"}, {"tired", "fatigue", "sleepy", "exhausted"}, {"作息"}),
        CoreEntry("core-overwhelmed", "overwhelmed_load", {"忙不过来", "撑不住", "太多事", "崩溃边缘"}, {"overwhelmed", "swamped", "overloaded"}, {"工作"}),
        CoreEntry("core-excited", "excitement", {"兴奋", "激动", "迫不及待", "热血", "期待"}, {"excited", "thrilled", "enthusiastic"}, {"情绪"}),
        CoreEntry("core-hesitation", "hesitation", {"犹豫", "纠结", "左右为难", "拿不准"}, {"hesitant", "torn", "indecisive", "dilemma"}, {"决策"}),
        CoreEntry("core-healing", "healing_recovery", {"治愈", "缓过来", "恢复", "疗愈", "好转"}, {"healing", "recovery", "restorative", "better"}, {"情绪"}),

        // --- 关系与沟通 (22) ---
        CoreEntry("core-promise", "promise_commitment", {"承诺", "约定", "答应", "说好", "拉钩"}, {"promise", "commitment", "deal", "agreement"}, {"关系", "承诺"}),
        CoreEntry("core-boundary", "boundary", {"边界", "分寸", "距离", "打扰", "留白"}, {"boundary", "boundaries", "space", "respect"}, {"关系"}),
        CoreEntry("core-trust", "trust_safety", {"信任", "安全感", "放心", "靠得住", "真诚"}, {"trust", "safety", "reliable", "sincere"}, {"关系"}),
        CoreEntry("core-apology", "repair_apology", {"道歉", "对不起", "误会", "修复", "说错话", "和好"}, {"apology", "sorry", "repair", "misunderstanding", "reconcile"}, {"修复"}),
        CoreEntry("core-recognition", "seen_recognition", {"被看见", "认可", "肯定", "懂我", "重视"}, {"recognized", "seen", "acknowledged", "validated"}, {"关系"}),
        CoreEntry("core-conflict", "conflict_argument", {"吵架", "分歧", "争论", "冲突", "不和"}, {"conflict", "argument", "disagreement", "tension"}, {"关系"}),
        CoreEntry("core-family", "family", {"家人", "父母", "爸妈", "回家", "亲戚"}, {"family", "parents", "home", "relatives"}, {"生活"}),
        CoreEntry("core-friends", "friendship", {"朋友", "聚会", "社交", "室友", "发小"}, {"friend", "friends", "friendship", "social"}, {"生活"}),
        CoreEntry("core-colleague", "workplace_people", {"同事", "老板", "领导", "团队", "甲方", "上司"}, {"colleague", "boss", "manager", "team", "stakeholder"}, {"工作"}),
        CoreEntry("core-communication", "communication", {"沟通", "倾诉", "吐槽", "聊聊", "表达"}, {"communicate", "talk", "vent", "express", "listen"}, {"沟通"}),
        CoreEntry("core-honesty", "honesty_authenticity", {"坦诚", "真实", "不迎合", "直说", "敷衍"}, {"honest", "authentic", "candid", "sycophancy"}, {"三观"}),
        CoreEntry("core-nickname", "nickname_inside_joke", {"昵称", "外号", "专属", "梗", "暗号", "仪式"}, {"nickname", "inside joke", "ritual", "shared symbol"}, {"私密词源"}),
        CoreEntry("core-anniversary", "milestone_anniversary", {"纪念日", "里程碑", "周年", "生日", "重要日子"}, {"anniversary", "milestone", "birthday", "special day"}, {"里程碑"}),
        CoreEntry("core-attachment", "attachment", {"依恋", "依赖", "粘人", "独立", "牵挂"}, {"attachment", "bond", "independence", "closeness"}, {"关系"}),
        CoreEntry("core-advice", "advice_solution", {"建议", "办法", "方案", "怎么办", "求助"}, {"advice", "solution", "suggestion", "help"}, {"沟通"}),
        CoreEntry("core-feedback", "feedback_critique", {"批评", "反馈", "被打回", "驳回", "返工", "修改"}, {"feedback", "rejected", "revision", "critique"}, {"工作"}),
        CoreEntry("core-praise", "praise_encouragement", {"夸奖", "鼓励", "支持", "加油", "欣赏"}, {"praise", "encouragement", "support", "admire"}, {"关系"}),
        CoreEntry("core-privacy", "privacy_secret", {"隐私", "秘密", "心事", "不想说", "保密"}, {"privacy", "secret", "confide", "personal"}, {"边界"}),
        CoreEntry("core-silence", "silence_quiet", {"沉默", "不说话", "冷战", "安静陪着", "发呆"}, {"silence", "quiet", "pause", "stillness"}, {"关系"}),
        CoreEntry("core-goodbye", "farewell_night", {"晚安", "再见", "先睡了", "拜拜", "晚点聊"}, {"goodnight", "goodbye", "sleep", "farewell"}, {"作息"}),
        CoreEntry("core-greeting", "greeting_morning", {"早安", "早上好", "上午好", "中午好", "问候"}, {"good morning", "hello", "greeting", "check-in"}, {"作息"}),
        CoreEntry("core-shared_activity", "shared_activity", {"一起看", "共读", "散步", "聊天", "陪伴"}, {"together", "co-read", "walk", "companionship"}, {"关系"}),

        // --- 生活习惯、日常与兴趣 (22) ---
        CoreEntry("core-sleep", "sleep_insomnia", {"熬夜", "晚睡", "失眠", "睡不着", "早起", "赖床"}, {"sleep", "insomnia", "late night", "stay up", "rest"}, {"作息"}),
        CoreEntry("core-coffee", "coffee_tea", {"咖啡", "手冲", "拿铁", "美式", "喝茶", "奶茶"}, {"coffee", "pour-over", "latte", "tea", "cafe"}, {"喜好"}),
        CoreEntry("core-food", "food_cooking", {"吃饭", "晚饭", "午饭", "早餐", "做饭", "好吃", "外卖"}, {"food", "meal", "dinner", "cooking", "lunch"}, {"生活"}),
        CoreEntry("core-exercise", "exercise_fitness", {"运动", "跑步", "健身", "散步", "瑜伽", "拉伸"}, {"exercise", "running", "workout", "walk", "fitness"}, {"健康"}),
        CoreEntry("core-health", "health_illness", {"生病", "感冒", "发烧", "头疼", "身体", "看医生"}, {"health", "sick", "cold", "headache", "doctor"}, {"健康"}),
        CoreEntry("core-weather", "weather_season", {"下雨", "雨夜", "晴天", "下雪", "刮风", "换季"}, {"rain", "weather", "sunny", "snow", "season"}, {"环境"}),
        CoreEntry("core-music", "music_song", {"音乐", "听歌", "旋律", "唱片", "演唱会", "歌单"}, {"music", "song", "playlist", "album", "concert"}, {"兴趣"}),
        CoreEntry("core-movie", "movie_film", {"电影", "剧集", "动画", "番剧", "观后感", "剧情"}, {"movie", "film", "anime", "series", "cinema"}, {"兴趣"}),
        CoreEntry("core-reading", "reading_books", {"读书", "看书", "书籍", "书架", "摘录", "书评", "笔记"}, {"reading", "book", "bookshelf", "notes", "excerpt"}, {"学习"}),
        CoreEntry("core-writing", "writing_diary", {"日记", "写作", "记录", "随笔", "复盘", "总结"}, {"diary", "journal", "writing", "reflection", "summary"}, {"日记"}),
        CoreEntry("core-travel", "travel_trip", {"旅行", "旅游", "出差", "周末去哪", "机票", "风景"}, {"travel", "trip", "vacation", "journey", "scenery"}, {"生活"}),
        CoreEntry("core-home", "home_room", {"家里", "房间", "书桌", "阳台", "打扫", "搬家"}, {"home", "room", "desk", "balcony", "moving"}, {"生活"}),
        CoreEntry("core-pet", "pet_animal", {"猫", "狗", "宠物", "小动物", "遛狗"}, {"cat", "dog", "pet", "animal"}, {"生活"}),
        CoreEntry("core-money", "finance_money", {"工资", "预算", "花钱", "攒钱", "房租", "理财"}, {"salary", "budget", "money", "rent", "savings"}, {"生活"}),
        CoreEntry("core-habit", "habit_routine", {"习惯", "日常", "打卡", "计划", "安排", "作息"}, {"habit", "routine", "plan", "schedule"}, {"作息"}),
        CoreEntry("core-weekend", "weekend_holiday", {"周末", "放假", "假期", "节日", "休息日"}, {"weekend", "holiday", "vacation", "day off"}, {"作息"}),
        CoreEntry("core-overtime", "overtime_deadline", {"加班", "通宵", "ddl", "截止", "赶进度", "开会"}, {"overtime", "deadline", "crunch", "meeting"}, {"工作"}),
        CoreEntry("core-hobby", "hobby_art", {"画画", "摄影", "游戏", "手工", "乐器", "收藏"}, {"painting", "photography", "gaming", "craft", "hobby"}, {"兴趣"}),
        CoreEntry("core-morning", "morning_coffee_ritual", {"清晨", "早起", "早餐", "晨光"}, {"morning", "sunrise", "breakfast"}, {"作息"}),
        CoreEntry("core-night", "midnight_late", {"深夜", "半夜", "凌晨", "夜里", "夜晚"}, {"midnight", "late night", "night"}, {"作息"}),
        CoreEntry("core-goal", "goal_dream", {"目标", "梦想", "方向", "未来", "愿望", "打算"}, {"goal", "dream", "future", "plan", "aspiration"}, {"成长"}),
        CoreEntry("core-decision", "choice_career", {"选择", "辞职", "跳槽", "面试", "offer", "转型"}, {"decision", "career", "resign", "interview", "transition"}, {"决策"}),

        // --- 认知、哲学、科学与工程 (20) ---
        CoreEntry("core-philosophy", "philosophy_meaning", {"哲学", "意义", "存在主义", "荒谬", "西西弗斯", "自由"}, {"philosophy", "meaning", "existentialism", "absurd", "Sisyphus"}, {"哲学"}),
        CoreEntry("core-worldview", "worldview_values", {"三观", "价值观", "原则", "信念", "底线", "视角"}, {"worldview", "values", "principles", "beliefs"}, {"三观"}),
        CoreEntry("core-psychology", "psychology_emotion", {"心理学", "依恋理论", "情绪价值", "潜意识", "认知"}, {"psychology", "attachment", "cognitive", "affect"}, {"学习"}),
        CoreEntry("core-sociology", "sociology", {"社会学", "拟剧论", "符号互动", "社会渗透", "人际关系"}, {"sociology", "dramaturgy", "symbolic interactionism", "social"}, {"学习"}),
        CoreEntry("core-memory", "memory_cognition", {"记忆", "遗忘曲线", "卡片盒", "联想", "回忆"}, {"memory", "forgetting curve", "Zettelkasten", "recall"}, {"学习"}),
        CoreEntry("core-ai", "ai_agent", {"人工智能", "大模型", "智能体", "伴侣", "数字生命"}, {"AI", "LLM", "agent", "companion", "digital life"}, {"技术"}),
        CoreEntry("core-architecture", "software_architecture", {"架构", "设计模式", "接口", "模块", "解耦", "重构"}, {"architecture", "design", "module", "refactor", "decoupling"}, {"技术"}),
        CoreEntry("core-coding", "programming_debug", {"写代码", "编程", "调试", "报错", "构建", "测试"}, {"coding", "programming", "debug", "build", "test", "bug"}, {"技术"}),
        CoreEntry("core-search", "search_retrieval", {"搜索", "检索", "词表", "向量", "同义词"}, {"search", "grep", "ripgrep", "retrieval", "lexicon", "embedding"}, {"技术"}),
        CoreEntry("core-research", "research_paper", {"论文", "研究", "实验", "猜想", "评测", "数据"}, {"paper", "research", "experiment", "hypothesis", "benchmark"}, {"学习"}),
        CoreEntry("core-math", "math_model", {"数学", "模型", "公式", "概率", "动力学", "函数"}, {"math", "model", "formula", "probability", "dynamics"}, {"学习"}),
        CoreEntry("core-art", "aesthetics_beauty", {"审美", "美感", "诗歌", "文学", "温柔", "意境"}, {"aesthetics", "beauty", "poetry", "literature"}, {"兴趣"}),
        CoreEntry("core-time", "time_growth", {"时间", "成长", "变化", "进步", "坚持", "积累"}, {"time", "growth", "change", "progress", "consistency"}, {"成长"}),
        CoreEntry("core-focus", "focus_flow", {"专注", "心流", "分心", "拖延", "效率"}, {"focus", "flow", "distraction", "procrastination"}, {"习惯"}),
        CoreEntry("core-creativity", "creativity_idea", {"灵感", "创意", "想法", "脑洞", "创作"}, {"inspiration", "idea", "creativity", "creation"}, {"兴趣"}),
        CoreEntry("core-ethics", "ethics_responsibility", {"伦理", "责任", "健康关系", "边界感", "理性"}, {"ethics", "responsibility", "wellbeing", "healthy"}, {"三观"}),
        CoreEntry("core-language", "language_bilingual", {"中文", "英文", "翻译", "表达", "词源", "语感"}, {"Chinese", "English", "translation", "bilingual", "etymology"}, {"学习"}),
        CoreEntry("core-product", "product_ux", {"产品", "体验", "简洁", "界面", "用户"}, {"product", "UX", "design", "minimalist", "interface"}, {"技术"}),
        CoreEntry("core-system", "systems_thinking", {"系统", "反馈", "稳态", "循环", "涌现"}, {"system", "feedback", "homeostasis", "emergence"}, {"思考"}),
        CoreEntry("core-contradiction", "paradox_dialectic", {"矛盾", "张力", "辩证", "两难", "反差"}, {"paradox", "tension", "dialectic", "contrast"}, {"思考"}),
    };
}

std::vector<std::string> ExtractQueryTokens(std::string_view query, std::size_t max_tokens) {
    std::vector<std::string> tokens;
    std::unordered_set<std::string> seen;
    auto push_token = [&](std::string_view raw) {
        if (tokens.size() >= max_tokens) return;
        std::string t = ToLowerAscii(Trim(raw));
        if (t.empty() || IsStopword(t)) return;
        if (!ContainsCjkCodepoint(t) && t.size() < 2) return;
        if (seen.insert(t).second) tokens.push_back(std::move(t));
    };

    std::size_t i = 0;
    while (i < query.size() && tokens.size() < max_tokens) {
        const unsigned char c = static_cast<unsigned char>(query[i]);
        if (std::isalnum(c) != 0 || c == '_' || c == '-') {
            const std::size_t start = i;
            while (i < query.size()) {
                const unsigned char nc = static_cast<unsigned char>(query[i]);
                if (std::isalnum(nc) != 0 || nc == '_' || nc == '-') {
                    ++i;
                } else {
                    break;
                }
            }
            push_token(query.substr(start, i - start));
            continue;
        }
        if (IsCjkLeadByte(query, i)) {
            std::vector<std::pair<std::size_t, std::size_t>> chars;
            while (i < query.size() && IsCjkLeadByte(query, i)) {
                const std::size_t len = Utf8CharLen(static_cast<unsigned char>(query[i]));
                chars.emplace_back(i, len);
                i += len;
            }
            if (chars.size() == 1) {
                continue;
            }
            if (chars.size() <= 4) {
                const std::size_t start = chars.front().first;
                const std::size_t end = chars.back().first + chars.back().second;
                push_token(query.substr(start, end - start));
            }
            // 同时抽出 2 字和 3 字滑窗便于词表与 grep 命中口语短语。
            for (std::size_t k = 0; k + 2 <= chars.size() && tokens.size() < max_tokens; ++k) {
                const std::size_t s = chars[k].first;
                const std::size_t e = chars[k + 1].first + chars[k + 1].second;
                push_token(query.substr(s, e - s));
            }
            for (std::size_t k = 0; k + 3 <= chars.size() && tokens.size() < max_tokens; ++k) {
                const std::size_t s = chars[k].first;
                const std::size_t e = chars[k + 2].first + chars[k + 2].second;
                push_token(query.substr(s, e - s));
            }
            continue;
        }
        i += Utf8CharLen(c);
    }
    return tokens;
}

ExpandedQuery ExpandQueryWithLexicon(std::string_view query,
                                     const LexiconStoreData& lexicon,
                                     std::size_t max_terms,
                                     std::size_t max_zh_per_cluster,
                                     std::size_t max_en_per_cluster) {
    ExpandedQuery res;
    if (max_terms == 0) return res;
    res.raw_tokens = ExtractQueryTokens(query, (std::min)(max_terms, std::size_t{8}));
    std::unordered_set<std::string> seen;

    auto add_term = [&](std::string_view term) {
        if (res.expanded_terms.size() >= max_terms) return;
        const std::string t = Trim(term);
        if (t.empty()) return;
        const std::string key = ToLowerAscii(t);
        if (seen.insert(key).second) {
            res.expanded_terms.push_back(t);
        }
    };

    // 1. 原词优先占位(保证精确命中总能进来)。
    for (const auto& tok : res.raw_tokens) {
        add_term(tok);
    }

    // 2. 命中双语词簇后受控展开(单簇最多 max_zh + max_en 词)。
    std::unordered_set<std::string> matched_ids;
    for (const auto& tok : res.raw_tokens) {
        if (res.expanded_terms.size() >= max_terms) break;
        for (const auto& entry : lexicon.entries) {
            bool hit = false;
            for (const auto& z : entry.zh) {
                if (IsTermBoundaryMatch(tok, z)) {
                    hit = true;
                    break;
                }
            }
            if (!hit) {
                for (const auto& en : entry.en) {
                    if (IsTermBoundaryMatch(tok, en)) {
                        hit = true;
                        break;
                    }
                }
            }
            if (!hit) continue;
            if (matched_ids.insert(entry.id).second) {
                res.matched_entry_ids.push_back(entry.id);
            }
            std::size_t zh_added = 0;
            for (const auto& z : entry.zh) {
                if (zh_added >= max_zh_per_cluster || res.expanded_terms.size() >= max_terms) break;
                const std::string key = ToLowerAscii(Trim(z));
                if (!key.empty() && seen.count(key) == 0) {
                    add_term(z);
                    ++zh_added;
                }
            }
            std::size_t en_added = 0;
            for (const auto& en : entry.en) {
                if (en_added >= max_en_per_cluster || res.expanded_terms.size() >= max_terms) break;
                const std::string key = ToLowerAscii(Trim(en));
                if (!key.empty() && seen.count(key) == 0) {
                    add_term(en);
                    ++en_added;
                }
            }
        }
    }

    if (!res.expanded_terms.empty()) {
        res.regex_alternation = "(?:";
        for (std::size_t i = 0; i < res.expanded_terms.size(); ++i) {
            if (i > 0) res.regex_alternation.push_back('|');
            res.regex_alternation += EscapeRegexLiteral(res.expanded_terms[i]);
        }
        res.regex_alternation.push_back(')');
    }
    return res;
}

bool IsLexiconMaintenanceDue(const LexiconStoreData& lexicon, std::int64_t now_ms) {
    if (lexicon.cards_since_maintenance >= kLexiconMaintainCardThreshold) return true;
    if (lexicon.last_maintained_at_ms > 0 &&
        now_ms - lexicon.last_maintained_at_ms >= kLexiconMaintainIntervalMs) {
        return true;
    }
    return false;
}

std::filesystem::path LexiconPath(const std::filesystem::path& companion_root) {
    return companion_root / "memories" / "lexicon.json";
}

std::filesystem::path LexiconPrevPath(const std::filesystem::path& companion_root) {
    return companion_root / "memories" / "lexicon.prev.json";
}

std::filesystem::path GrepMissesPath(const std::filesystem::path& companion_root) {
    return companion_root / "memories" / "grep_misses.jsonl";
}

LexiconStoreData LoadLexicon(const std::filesystem::path& companion_root, std::int64_t now_ms) {
    const auto path = LexiconPath(companion_root);
    if (const auto raw = ReadFileUtf8(path); raw.has_value()) {
        const auto parsed = nlohmann::json::parse(*raw, nullptr, false);
        if (parsed.is_object()) {
            LexiconStoreData data = LexiconStoreData::FromJson(parsed);
            if (!data.entries.empty()) {
                return data;
            }
        }
    }
    LexiconStoreData seeded;
    seeded.version = 1;
    seeded.last_maintained_at_ms = now_ms;
    seeded.entries = BuiltinCoreLexiconEntries();
    for (auto& e : seeded.entries) e.created_at_ms = now_ms;
    (void)SaveLexicon(companion_root, seeded);
    return seeded;
}

std::expected<void, std::string> SaveLexicon(const std::filesystem::path& companion_root,
                                             const LexiconStoreData& data) {
    std::error_code ec;
    std::filesystem::create_directories(companion_root / "memories", ec);
    return WriteFileAtomic(LexiconPath(companion_root), data.ToJson().dump(2));
}

std::expected<LexiconEntry, std::string> UpsertLexiconEntry(
    const std::filesystem::path& companion_root, LexiconEntry entry, std::int64_t now_ms) {
    LexiconStoreData data = LoadLexicon(companion_root, now_ms);
    entry.canonical = Trim(entry.canonical);
    if (entry.canonical.empty() && !entry.zh.empty()) entry.canonical = entry.zh.front();
    if (entry.canonical.empty() && !entry.en.empty()) entry.canonical = entry.en.front();
    if (entry.canonical.empty()) {
        return std::unexpected("lexicon entry requires canonical, zh, or en term");
    }
    if (entry.layer != "core" && entry.layer != "topic" && entry.layer != "personal") {
        entry.layer = "personal";
    }
    if (entry.id.empty()) {
        const std::uint64_t seq = g_lex_seq.fetch_add(1, std::memory_order_relaxed);
        entry.id = "lex-" + MakeSafeSlug(entry.canonical) + "-" + std::to_string(seq);
    }
    if (!IsValidLexiconId(entry.id)) {
        return std::unexpected("invalid lexicon entry id");
    }
    if (entry.created_at_ms == 0) entry.created_at_ms = now_ms;

    std::vector<std::string> clean_zh;
    DedupeAppend(clean_zh, entry.zh, 16);
    entry.zh = std::move(clean_zh);
    std::vector<std::string> clean_en;
    DedupeAppend(clean_en, entry.en, 16);
    entry.en = std::move(clean_en);
    std::vector<std::string> clean_tags;
    DedupeAppend(clean_tags, entry.related_tags, 12);
    entry.related_tags = std::move(clean_tags);

    bool found = false;
    for (auto& existing : data.entries) {
        if (existing.id == entry.id) {
            entry.hit_count = (std::max)(entry.hit_count, existing.hit_count);
            entry.last_hit_at_ms = (std::max)(entry.last_hit_at_ms, existing.last_hit_at_ms);
            existing = entry;
            found = true;
            break;
        }
    }
    if (!found) {
        data.entries.push_back(entry);
    }
    if (auto w = SaveLexicon(companion_root, data); !w) {
        return std::unexpected(w.error());
    }
    return entry;
}

std::expected<bool, std::string> DeleteLexiconEntry(const std::filesystem::path& companion_root,
                                                    std::string_view id) {
    if (!IsValidLexiconId(id)) return std::unexpected("invalid lexicon entry id");
    LexiconStoreData data = LoadLexicon(companion_root, 0);
    const std::size_t before = data.entries.size();
    data.entries.erase(std::remove_if(data.entries.begin(), data.entries.end(),
                                      [id](const LexiconEntry& e) { return e.id == id; }),
                       data.entries.end());
    if (data.entries.size() == before) return false;
    if (auto w = SaveLexicon(companion_root, data); !w) return std::unexpected(w.error());
    return true;
}

void RecordLexiconHits(const std::filesystem::path& companion_root,
                       const std::vector<std::string>& entry_ids, std::int64_t now_ms) {
    if (entry_ids.empty()) return;
    std::unordered_set<std::string> hit_set(entry_ids.begin(), entry_ids.end());
    LexiconStoreData data = LoadLexicon(companion_root, now_ms);
    bool changed = false;
    for (auto& e : data.entries) {
        if (hit_set.count(e.id) > 0) {
            ++e.hit_count;
            e.last_hit_at_ms = now_ms;
            changed = true;
        }
    }
    if (changed) {
        (void)SaveLexicon(companion_root, data);
    }
}

std::expected<void, std::string> AppendGrepMiss(const std::filesystem::path& companion_root,
                                                GrepMissRecord record) {
    std::error_code ec;
    std::filesystem::create_directories(companion_root / "memories", ec);
    record.query = platform::SanitizeExternalText(Trim(record.query));
    if (record.query.size() > 160) record.query.resize(160);
    std::vector<GrepMissRecord> records = LoadGrepMisses(companion_root, kMaxGrepMissEntries);
    std::reverse(records.begin(), records.end());
    records.push_back(std::move(record));
    if (records.size() > kMaxGrepMissEntries) {
        records.erase(records.begin(),
                      records.begin() + static_cast<std::ptrdiff_t>(records.size() - kMaxGrepMissEntries));
    }
    std::string out;
    for (const auto& r : records) {
        out += r.ToJson().dump();
        out.push_back('\n');
    }
    return WriteFileAtomic(GrepMissesPath(companion_root), out);
}

std::vector<GrepMissRecord> LoadGrepMisses(const std::filesystem::path& companion_root,
                                           std::size_t limit) {
    std::vector<GrepMissRecord> out;
    const auto raw = ReadFileUtf8(GrepMissesPath(companion_root));
    if (!raw.has_value()) return out;
    std::istringstream ss(*raw);
    std::string line;
    while (std::getline(ss, line)) {
        line = Trim(line);
        if (line.empty()) continue;
        const auto parsed = nlohmann::json::parse(line, nullptr, false);
        if (parsed.is_object()) {
            out.push_back(GrepMissRecord::FromJson(parsed));
        }
    }
    std::reverse(out.begin(), out.end());
    if (limit > 0 && out.size() > limit) out.resize(limit);
    return out;
}

std::expected<LexiconMaintenanceReport, std::string> MaintainLexicon(
    const std::filesystem::path& companion_root,
    const std::vector<LexiconSuggestion>& suggestions,
    std::int64_t now_ms) {
    LexiconMaintenanceReport report;
    LexiconStoreData data = LoadLexicon(companion_root, now_ms);

    // 1. 保留回滚快照 lexicon.prev.json。
    if (auto backup = WriteFileAtomic(LexiconPrevPath(companion_root), data.ToJson().dump(2));
        !backup) {
        return std::unexpected(backup.error());
    }
    report.rolled_back_available = true;

    // 2. 合并 canonical 相同的重复词簇。
    std::unordered_map<std::string, std::size_t> canonical_idx;
    std::vector<LexiconEntry> merged;
    merged.reserve(data.entries.size());
    for (auto& e : data.entries) {
        const std::string ckey = ToLowerAscii(Trim(e.canonical));
        if (!ckey.empty() && canonical_idx.count(ckey) > 0) {
            auto& dst = merged[canonical_idx[ckey]];
            DedupeAppend(dst.zh, e.zh, 16);
            DedupeAppend(dst.en, e.en, 16);
            DedupeAppend(dst.related_tags, e.related_tags, 12);
            dst.hit_count += e.hit_count;
            dst.last_hit_at_ms = (std::max)(dst.last_hit_at_ms, e.last_hit_at_ms);
            dst.pinned = dst.pinned || e.pinned;
            if (dst.origin == "core" && e.origin != "core") dst.origin = "core+auto";
            ++report.merged_clusters;
        } else {
            if (!ckey.empty()) canonical_idx[ckey] = merged.size();
            merged.push_back(std::move(e));
        }
    }
    data.entries = std::move(merged);

    auto count_layer = [&](std::string_view layer) {
        std::size_t n = 0;
        for (const auto& e : data.entries) {
            if (e.layer == layer) ++n;
        }
        return n;
    };

    auto term_exists = [&](std::string_view term) {
        const std::string key = ToLowerAscii(Trim(term));
        if (key.empty()) return true;
        for (const auto& e : data.entries) {
            for (const auto& z : e.zh) {
                if (ToLowerAscii(z) == key) return true;
            }
            for (const auto& en : e.en) {
                if (ToLowerAscii(en) == key) return true;
            }
        }
        return false;
    };

    // 3. 吸收外部建议(来自书架笔记、卡片聚合或后台模型建议)。
    for (const auto& s : suggestions) {
        const std::string ckey = ToLowerAscii(Trim(s.canonical));
        if (ckey.empty() || (s.zh.empty() && s.en.empty())) continue;
        std::vector<std::string> filt_zh;
        std::vector<std::string> filt_en;
        for (const auto& z : s.zh) {
            if (!IsBroadNoiseTerm(z)) filt_zh.push_back(z);
        }
        for (const auto& en : s.en) {
            if (!IsBroadNoiseTerm(en)) filt_en.push_back(en);
        }
        if (filt_zh.empty() && filt_en.empty()) continue;

        bool merged_into_existing = false;
        for (auto& e : data.entries) {
            if (ToLowerAscii(e.canonical) == ckey) {
                const std::size_t before = e.zh.size() + e.en.size();
                DedupeAppend(e.zh, filt_zh, 16);
                DedupeAppend(e.en, filt_en, 16);
                DedupeAppend(e.related_tags, s.related_tags, 12);
                if (e.zh.size() + e.en.size() > before) {
                    if (e.origin == "core") e.origin = "core+auto";
                    ++report.added_from_suggestions;
                }
                merged_into_existing = true;
                break;
            }
        }
        if (!merged_into_existing) {
            const std::string layer = (s.layer == "personal") ? "personal" : "topic";
            const std::size_t cap =
                layer == "personal" ? kMaxLexiconPersonalEntries : kMaxLexiconTopicEntries;
            if (count_layer(layer) >= cap) continue;
            LexiconEntry ne;
            ne.id = "lex-" + MakeSafeSlug(s.canonical) + "-" +
                    std::to_string(g_lex_seq.fetch_add(1, std::memory_order_relaxed));
            ne.layer = layer;
            ne.canonical = Trim(s.canonical);
            ne.zh = std::move(filt_zh);
            ne.en = std::move(filt_en);
            ne.related_tags = s.related_tags;
            ne.created_at_ms = now_ms;
            ne.origin = s.origin.empty() ? "auto" : s.origin;
            data.entries.push_back(std::move(ne));
            ++report.added_from_suggestions;
        }
    }

    // 4. 从高频零命中日志(>= 2 次)补录候选词条,便于下次维护或手动补充双语别名。
    const auto misses = LoadGrepMisses(companion_root, kMaxGrepMissEntries);
    std::map<std::string, int> miss_freq;
    for (const auto& m : misses) {
        if (m.hit_count > 0) continue;
        for (const auto& tok : m.tokens) {
            if (!IsBroadNoiseTerm(tok)) {
                ++miss_freq[ToLowerAscii(tok)];
            }
        }
    }
    for (const auto& [tok, freq] : miss_freq) {
        if (freq < 2) continue;
        if (term_exists(tok)) continue;
        if (count_layer("topic") >= kMaxLexiconTopicEntries) break;
        LexiconEntry ne;
        ne.id = "lex-miss-" + MakeSafeSlug(tok) + "-" +
                std::to_string(g_lex_seq.fetch_add(1, std::memory_order_relaxed));
        ne.layer = "topic";
        ne.canonical = tok;
        if (ContainsCjkCodepoint(tok)) {
            ne.zh.push_back(tok);
        } else {
            ne.en.push_back(tok);
        }
        ne.created_at_ms = now_ms;
        ne.origin = "miss_auto";
        data.entries.push_back(std::move(ne));
        ++report.added_from_misses;
    }

    // 5. 修剪非置顶的过宽噪声词与 60 天零命中旧词条。
    std::vector<LexiconEntry> kept;
    kept.reserve(data.entries.size());
    for (auto& e : data.entries) {
        if (e.pinned || e.layer == "core") {
            kept.push_back(std::move(e));
            continue;
        }
        e.zh.erase(std::remove_if(e.zh.begin(), e.zh.end(),
                                  [](const std::string& t) { return IsBroadNoiseTerm(t); }),
                   e.zh.end());
        e.en.erase(std::remove_if(e.en.begin(), e.en.end(),
                                  [](const std::string& t) { return IsBroadNoiseTerm(t); }),
                   e.en.end());
        const bool empty_terms = e.zh.empty() && e.en.empty();
        const std::int64_t ref_ts = e.last_hit_at_ms > 0 ? e.last_hit_at_ms : e.created_at_ms;
        const bool stale_zero_hit = (e.hit_count == 0 && ref_ts > 0 && now_ms - ref_ts > kLexiconPruneIdleMs);
        if (empty_terms || stale_zero_hit) {
            ++report.pruned_entries;
            continue;
        }
        kept.push_back(std::move(e));
    }
    data.entries = std::move(kept);
    data.last_maintained_at_ms = now_ms;
    data.cards_since_maintenance = 0;

    if (auto w = SaveLexicon(companion_root, data); !w) {
        return std::unexpected(w.error());
    }
    report.total_entries = data.entries.size();
    return report;
}

std::expected<LexiconStoreData, std::string> RollbackLexicon(
    const std::filesystem::path& companion_root) {
    const auto prev_raw = ReadFileUtf8(LexiconPrevPath(companion_root));
    if (!prev_raw.has_value()) {
        return std::unexpected("no previous lexicon snapshot available for rollback");
    }
    const auto parsed = nlohmann::json::parse(*prev_raw, nullptr, false);
    if (!parsed.is_object()) {
        return std::unexpected("previous lexicon snapshot is corrupted");
    }
    LexiconStoreData restored = LexiconStoreData::FromJson(parsed);
    if (auto w = SaveLexicon(companion_root, restored); !w) {
        return std::unexpected(w.error());
    }
    return restored;
}

}  // namespace lubancode::companion
