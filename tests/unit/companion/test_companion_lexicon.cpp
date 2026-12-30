#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "companion/companion_cards.hpp"
#include "companion/companion_cognition.hpp"
#include "companion/companion_lexicon.hpp"

namespace fs = std::filesystem;
using namespace lubancode::companion;

namespace {

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("lubancode_comp_lex_" + label + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct EvalQuery {
    const char* group;  // "direct" | "synonym_zh" | "cross_lingual" | "metaphor_hop"
    const char* query;
    std::vector<std::string> relevant_ids;
};

double ComputeRecallAtK(const std::vector<std::string>& ranked_ids,
                        const std::vector<std::string>& relevant, std::size_t k) {
    if (relevant.empty()) return 0.0;
    std::set<std::string> rel(relevant.begin(), relevant.end());
    std::size_t hit = 0;
    for (std::size_t i = 0; i < ranked_ids.size() && i < k; ++i) {
        if (rel.count(ranked_ids[i]) > 0) ++hit;
    }
    return static_cast<double>(hit) / static_cast<double>(rel.size());
}

double ComputePrecisionAtK(const std::vector<std::string>& ranked_ids,
                           const std::vector<std::string>& relevant, std::size_t k) {
    if (ranked_ids.empty() || k == 0) return 0.0;
    std::set<std::string> rel(relevant.begin(), relevant.end());
    const std::size_t denom = (std::min)(ranked_ids.size(), k);
    std::size_t hit = 0;
    for (std::size_t i = 0; i < denom; ++i) {
        if (rel.count(ranked_ids[i]) > 0) ++hit;
    }
    return static_cast<double>(hit) / static_cast<double>(denom);
}

std::vector<std::string> UniqueTargetsTopK(const CardArchiveResult& res, std::size_t k) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    for (const auto& h : res.hits) {
        if (h.scope != "cards") continue;
        if (seen.insert(h.target_id).second) {
            out.push_back(h.target_id);
            if (out.size() >= k) break;
        }
    }
    return out;
}

std::vector<std::string> UniqueCardHitIdsTopK(const std::vector<CardSearchHit>& hits,
                                              std::size_t k) {
    std::vector<std::string> out;
    for (const auto& h : hits) {
        out.push_back(h.card.id);
        if (out.size() >= k) break;
    }
    return out;
}

}  // namespace

TEST_CASE("companion_lexicon: core seeds, regex escaping, and controlled expansion") {
    const auto core = BuiltinCoreLexiconEntries();
    CHECK(core.size() >= 80);
    for (const auto& e : core) {
        CHECK(IsValidLexiconId(e.id));
        CHECK_FALSE(e.canonical.empty());
        CHECK_FALSE(e.zh.empty());
        CHECK_FALSE(e.en.empty());
        CHECK(e.pinned);
    }

    const std::string escaped = EscapeRegexLiteral("c++ (v2.0)? [a|b]*^$");
    CHECK(escaped.find(R"(\+\+)") != std::string::npos);
    CHECK(escaped.find(R"(\(v2\.0\)\?)") != std::string::npos);
    CHECK(escaped.find(R"(\[a\|b\]\*\^\$)") != std::string::npos);

    const auto tokens = ExtractQueryTokens("最近有点心累, really burnout!");
    CHECK_FALSE(tokens.empty());

    LexiconStoreData data;
    data.entries = core;

    const auto exp_zh = ExpandQueryWithLexicon("心累", data, 12, 3, 2);
    CHECK(exp_zh.expanded_terms.size() <= 12);
    CHECK_FALSE(exp_zh.expanded_terms.empty());
    CHECK(exp_zh.expanded_terms[0] == "心累");  // raw token always first
    CHECK(exp_zh.regex_alternation.rfind("(?:", 0) == 0);
    CHECK(exp_zh.regex_alternation.back() == ')');
    bool has_en_burnout = false;
    bool has_zh_neihao = false;
    for (const auto& t : exp_zh.expanded_terms) {
        if (t == "burnout") has_en_burnout = true;
        if (t == "内耗") has_zh_neihao = true;
    }
    CHECK(has_en_burnout);
    CHECK(has_zh_neihao);
    CHECK_FALSE(exp_zh.matched_entry_ids.empty());

    const auto exp_en = ExpandQueryWithLexicon("insomnia", data, 12, 3, 2);
    bool has_zh_sleep = false;
    for (const auto& t : exp_en.expanded_terms) {
        if (t == "失眠" || t == "熬夜" || t == "晚睡") has_zh_sleep = true;
    }
    CHECK(has_zh_sleep);
}

TEST_CASE("companion_lexicon: persistence, miss absorption, pruning, and rollback") {
    TempDir tmp("maintain");
    const std::int64_t t0 = 1798000000000LL;
    const std::int64_t old_ts = t0 - kLexiconPruneIdleMs - 86400000LL;

    auto initial = LoadLexicon(tmp.path, t0);
    const std::size_t base_count = initial.entries.size();
    CHECK(base_count >= 80);

    // Add duplicate canonical entry + stale non-pinned entry + pinned personal entry.
    LexiconEntry dup;
    dup.id = "topic-dup-coffee";
    dup.layer = "topic";
    dup.canonical = "coffee_tea";
    dup.zh = {"冰萃"};
    dup.en = {"cold-brew"};
    dup.pinned = false;
    dup.created_at_ms = t0;
    REQUIRE(UpsertLexiconEntry(tmp.path, dup, t0).has_value());

    LexiconEntry stale;
    stale.id = "topic-stale-xyz";
    stale.layer = "topic";
    stale.canonical = "rare_stale_topic";
    stale.zh = {"过时冷词"};
    stale.en = {"obsolete-xyz"};
    stale.pinned = false;
    stale.hit_count = 0;
    stale.created_at_ms = old_ts;
    REQUIRE(UpsertLexiconEntry(tmp.path, stale, old_ts).has_value());

    LexiconEntry pinned_p;
    pinned_p.id = "personal-tea-ritual";
    pinned_p.layer = "personal";
    pinned_p.canonical = "tea_ritual";
    pinned_p.zh = {"乌龙小酌"};
    pinned_p.en = {"oolong-ritual"};
    pinned_p.pinned = true;
    pinned_p.created_at_ms = old_ts;
    REQUIRE(UpsertLexiconEntry(tmp.path, pinned_p, old_ts).has_value());

    // Record >= 2 zero-hit misses for a recurring term.
    GrepMissRecord m1{t0, "山海经", {"山海经"}, "cards", 0, false, "light"};
    GrepMissRecord m2{t0 + 1000, "山海经", {"山海经"}, "cards", 0, false, "light"};
    REQUIRE(AppendGrepMiss(tmp.path, m1).has_value());
    REQUIRE(AppendGrepMiss(tmp.path, m2).has_value());
    CHECK(LoadGrepMisses(tmp.path, 10).size() == 2);

    LexiconSuggestion sugg;
    sugg.canonical = "quantum_note";
    sugg.layer = "topic";
    sugg.zh = {"量子随想"};
    sugg.en = {"quantum"};

    const auto report = MaintainLexicon(tmp.path, {sugg}, t0);
    REQUIRE(report.has_value());
    CHECK(report->merged_clusters >= 1);
    CHECK(report->added_from_misses >= 1);
    CHECK(report->added_from_suggestions >= 1);
    CHECK(report->pruned_entries >= 1);
    CHECK(report->rolled_back_available);

    const auto after = LoadLexicon(tmp.path, t0);
    bool saw_stale = false;
    bool saw_pinned = false;
    bool saw_miss = false;
    bool saw_quantum = false;
    for (const auto& e : after.entries) {
        if (e.id == "topic-stale-xyz") saw_stale = true;
        if (e.id == "personal-tea-ritual") saw_pinned = true;
        if (e.canonical == "山海经" ||
            std::find(e.zh.begin(), e.zh.end(), "山海经") != e.zh.end()) {
            saw_miss = true;
        }
        if (e.canonical == "quantum_note") saw_quantum = true;
    }
    CHECK_FALSE(saw_stale);
    CHECK(saw_pinned);
    CHECK(saw_miss);
    CHECK(saw_quantum);

    // Rollback restores pre-maintenance state (stale entry reappears).
    const auto rolled = RollbackLexicon(tmp.path);
    REQUIRE(rolled.has_value());
    bool stale_restored = false;
    for (const auto& e : rolled->entries) {
        if (e.id == "topic-stale-xyz") stale_restored = true;
    }
    CHECK(stale_restored);
}

TEST_CASE("companion_lexicon: H1-H3 deterministic offline retrieval benchmark (42 queries)") {
    TempDir tmp("bench");
    const std::int64_t now = 1798545600000LL;
    LexiconStoreData empty_lex;
    LexiconStoreData full_lex = LoadLexicon(tmp.path, now);

    // Seed 24 bilingual/ZH/EN Zettelkasten cards with explicit 1-hop semantic links.
    auto add = [&](const char* id, const char* kind, const char* title, const char* raw,
                   const char* thought, std::vector<std::string> zh, std::vector<std::string> en,
                   std::vector<CardLink> links = {}) {
        MemoryCard c;
        c.id = id;
        c.kind = kind;
        c.title = title;
        c.summary = title;
        c.raw_material = raw;
        c.thought_at_time = thought;
        c.keywords_zh = std::move(zh);
        c.keywords_en = std::move(en);
        c.links = std::move(links);
        c.importance = 4;
        REQUIRE(SaveMemoryCard(tmp.path, std::move(c), now).has_value());
    };

    add("c-burnout", "episode", "职场内耗复盘", "这周项目反复改需求，感觉被掏空了。",
        "其实问题在于没有留出恢复边界。", {"内耗", "倦怠"}, {"burnout"},
        {{"c-sisyphus", "echoes", "重复劳动联想到西西弗斯"}});
    add("c-sisyphus", "insight", "加缪与荒谬笔记", "西西弗斯推石上山，仍要在过程里保持清醒。",
        "我喜欢这种不逃避也不悲观的态度。", {"存在主义", "荒谬"}, {"existentialism"});
    add("c-sleep", "episode", "失眠夜谈", "昨晚熬夜到三点，睁眼看着天花板。",
        "睡不着的时候越催自己越清醒。", {"熬夜", "失眠"}, {"insomnia"},
        {{"c-tea", "resolves", "约定深夜喝温茶慢下来"}});
    add("c-tea", "promise", "晚间热茶约定", "说好十一点后不看手机，泡一杯热茶。",
        "这是一个温柔的停顿仪式。", {"热茶", "约定"}, {"tea"});
    add("c-procrast", "episode", "拖延与分心", "明明截止快到了还是迟迟不想动笔。",
        "拖延往往藏着害怕做不好的张力。", {"拖延", "分心"}, {"procrastination"},
        {{"c-imposter", "inspired_by", "害怕出错源于配得感不足"}});
    add("c-imposter", "insight", "自我怀疑拆解", "总觉得自己配不上现在的赞美。",
        "承认不确定并不会削弱能力。", {"自我怀疑", "配得感"}, {"self-doubt"});
    add("c-lonely", "episode", "雨夜孤独感", "搬到新城市后偶尔觉得冷清。",
        "被看见往往从坦诚说出孤单开始。", {"孤独", "冷清"}, {"loneliness"});
    add("c-boundary", "promise", "相处边界约定", "我们答应彼此留白，不用秒回。",
        "尊重空间反而让信任更稳固。", {"边界", "留白"}, {"boundaries"});
    add("c-coffee", "preference", "手冲偏好", "早起喜欢喝浅烘手冲咖啡。",
        "酸香能唤醒早晨的专注感。", {"手冲", "咖啡"}, {"pour-over"});
    add("c-debug", "episode", "MSVC 宏冲突调试", "Windows 下 windows.h min/max 导致报错。",
        "把 cpr 头文件挪后并加 NOMINMAX 很稳。", {"调试", "报错"}, {"debugging"});
    add("c-joy", "episode", "发版成功开心时刻", "所有平台构建全绿，终于松了口气。",
        "踏实感比一瞬间的兴奋更持久。", {"开心", "成就感"}, {"accomplished"});
    add("c-anxiety", "episode", "截止前焦虑", "明天要演示，心里一直发慌。",
        "拆成小步后会踏实很多。", {"焦虑", "发慌"}, {"anxiety"});
    add("c-gratitude", "episode", "感谢耐心倾听", "谢谢你一直记得我的小习惯。",
        "温柔的记忆本身就是礼物。", {"感激", "珍惜"}, {"gratitude"});
    add("c-repair", "repair", "误会修复记录", "之前说错话让彼此有点卡壳，后来坦诚和好。",
        "修复比不犯错更建立信任。", {"道歉", "和好"}, {"reconcile"});
    add("c-reading", "insight", "卡片盒阅读法", "书架摘录要保留原始材料和当时思考。",
        "这样半年后再翻看才会有真实回声。", {"读书", "卡片盒"}, {"Zettelkasten"});
    add("c-music", "preference", "晚间纯音乐歌单", "写代码时喜欢听安静的钢琴旋律。",
        "没有歌词更不容易被打断。", {"音乐", "歌单"}, {"music"});
    add("c-rain", "episode", "晴天与雨夜", "下雨时最适合坐在阳台听声音。",
        "环境声像轻轻盖上的毯子。", {"下雨", "雨夜"}, {"rain"});
    add("c-run", "episode", "晨跑记录", "早上跑步三公里，回来精力恢复了。",
        "身体动起来能冲散不少内耗。", {"跑步", "运动"}, {"running"});
    add("c-cat", "preference", "小动物喜好", "路过楼下总喜欢停下来摸摸小猫。",
        "柔软的互动很治愈。", {"猫", "宠物"}, {"cat"});
    add("c-career", "episode", "职业转型纠结", "在留在原团队还是看新机会间左右为难。",
        "把底线列出来会更清晰。", {"转型", "犹豫"}, {"career"});
    add("c-arch", "insight", "模块解耦心得", "引擎层不该反向依赖界面层。",
        "边界干净才能长期演进。", {"架构", "解耦"}, {"architecture"});
    add("c-diary", "episode", "灯下写日记", "今晚复盘了白天的见闻和收获。",
        "把零散想法写下来就会安定。", {"日记", "复盘"}, {"journal"});
    add("c-silence", "episode", "安静陪伴", "今晚不想说太多，只要有人安静陪着。",
        "留白也是一种高质量陪伴。", {"沉默", "陪伴"}, {"silence"});
    add("c-focus", "insight", "专注心流体验", "关掉通知两小时进入深度专注。",
        "连续时间是稀缺资源。", {"专注", "心流"}, {"flow"});

    const std::vector<EvalQuery> queries = {
        // Direct (10)
        {"direct", "职场内耗", {"c-burnout"}},
        {"direct", "热茶约定", {"c-tea"}},
        {"direct", "手冲咖啡", {"c-coffee"}},
        {"direct", "NOMINMAX", {"c-debug"}},
        {"direct", "纯音乐歌单", {"c-music"}},
        {"direct", "卡片盒", {"c-reading"}},
        {"direct", "晨跑", {"c-run"}},
        {"direct", "边界约定", {"c-boundary"}},
        {"direct", "阳台", {"c-rain"}},
        {"direct", "灯下写日记", {"c-diary"}},

        // Synonym ZH drift (12) — query words absent verbatim from target card
        {"synonym_zh", "心累", {"c-burnout"}},
        {"synonym_zh", "卷不动", {"c-burnout"}},
        {"synonym_zh", "睡不着", {"c-sleep"}},
        {"synonym_zh", "孤单", {"c-lonely"}},
        {"synonym_zh", "雀跃", {"c-joy"}},
        {"synonym_zh", "心慌", {"c-anxiety"}},
        {"synonym_zh", "修复", {"c-repair"}},
        {"synonym_zh", "书评", {"c-reading"}},
        {"synonym_zh", "听歌", {"c-music"}},
        {"synonym_zh", "健身", {"c-run"}},
        {"synonym_zh", "辞职", {"c-career"}},
        {"synonym_zh", "重构", {"c-arch"}},

        // Cross-lingual ZH <-> EN (12)
        {"cross_lingual", "drained", {"c-burnout"}},
        {"cross_lingual", "late night", {"c-sleep"}},
        {"cross_lingual", "isolated", {"c-lonely"}},
        {"cross_lingual", "respect", {"c-boundary"}},
        {"cross_lingual", "latte", {"c-coffee"}},
        {"cross_lingual", "bug", {"c-debug"}},
        {"cross_lingual", "relieved", {"c-joy"}},
        {"cross_lingual", "uneasy", {"c-anxiety"}},
        {"cross_lingual", "appreciate", {"c-gratitude"}},
        {"cross_lingual", "playlist", {"c-music"}},
        {"cross_lingual", "workout", {"c-run"}},
        {"cross_lingual", "refactor", {"c-arch"}},

        // Metaphor & 1-hop linked (8)
        {"metaphor_hop", "推石头", {"c-burnout", "c-sisyphus"}},
        {"metaphor_hop", "burnout", {"c-burnout", "c-sisyphus"}},
        {"metaphor_hop", "insomnia", {"c-sleep", "c-tea"}},
        {"metaphor_hop", "procrastination", {"c-procrast", "c-imposter"}},
        {"metaphor_hop", "掏空", {"c-burnout", "c-sisyphus"}},
        {"metaphor_hop", "赖床", {"c-sleep", "c-tea"}},
        {"metaphor_hop", "分心", {"c-procrast", "c-imposter"}},
        {"metaphor_hop", "西西弗斯", {"c-sisyphus"}},
    };
    REQUIRE(queries.size() == 42);

    struct GroupStats {
        double r_raw = 0.0, p_raw = 0.0;
        double r_lex = 0.0, p_lex = 0.0;
        double r_spread = 0.0, p_spread = 0.0;
        int n = 0;
    };
    std::map<std::string, GroupStats> stats;
    GroupStats all;

    for (const auto& q : queries) {
        const auto raw_res = GrepCompanionArchive(tmp.path, q.query, "cards", empty_lex, 25);
        const auto lex_res = GrepCompanionArchive(tmp.path, q.query, "cards", full_lex, 25);
        const auto spr_res =
            SearchMemoryCardsWithSpreading(tmp.path, q.query, full_lex, PadMood{}, now, 5);

        const auto ids_raw = UniqueTargetsTopK(raw_res, 5);
        const auto ids_lex = UniqueTargetsTopK(lex_res, 5);
        const auto ids_spr = UniqueCardHitIdsTopK(spr_res, 5);

        const double rr = ComputeRecallAtK(ids_raw, q.relevant_ids, 5);
        const double pr = ComputePrecisionAtK(ids_raw, q.relevant_ids, 5);
        const double rl = ComputeRecallAtK(ids_lex, q.relevant_ids, 5);
        const double pl = ComputePrecisionAtK(ids_lex, q.relevant_ids, 5);
        const double rs = ComputeRecallAtK(ids_spr, q.relevant_ids, 5);
        const double ps = ComputePrecisionAtK(ids_spr, q.relevant_ids, 5);

        auto& g = stats[q.group];
        g.r_raw += rr; g.p_raw += pr;
        g.r_lex += rl; g.p_lex += pl;
        g.r_spread += rs; g.p_spread += ps;
        g.n += 1;

        all.r_raw += rr; all.p_raw += pr;
        all.r_lex += rl; all.p_lex += pl;
        all.r_spread += rs; all.p_spread += ps;
        all.n += 1;
    }

    const double all_rr = all.r_raw / all.n;
    const double all_pr = all.p_raw / all.n;
    const double all_rl = all.r_lex / all.n;
    const double all_pl = all.p_lex / all.n;
    const double all_rs = all.r_spread / all.n;
    const double all_ps = all.p_spread / all.n;

    MESSAGE("BENCH_ALL raw R@5=" << all_rr << " P@5=" << all_pr
            << " | lex R@5=" << all_rl << " P@5=" << all_pl
            << " | spread R@5=" << all_rs << " P@5=" << all_ps);
    for (const auto& [name, g] : stats) {
        MESSAGE("BENCH_" << name << " n=" << g.n
                << " raw R@5=" << (g.r_raw / g.n)
                << " lex R@5=" << (g.r_lex / g.n)
                << " spread R@5=" << (g.r_spread / g.n)
                << " | spread P@5=" << (g.p_spread / g.n));
    }

    // H1: Controlled bilingual lexicon boosts overall & Chinese colloquial Recall@5 over raw grep.
    CHECK(all_rl > all_rr + 0.30);
    CHECK((stats["synonym_zh"].r_lex / stats["synonym_zh"].n) >
          (stats["synonym_zh"].r_raw / stats["synonym_zh"].n) + 0.50);

    // H2: Bilingual lexicon dramatically improves cross-lingual ZH<->EN Recall@5.
    CHECK((stats["cross_lingual"].r_lex / stats["cross_lingual"].n) >
          (stats["cross_lingual"].r_raw / stats["cross_lingual"].n) + 0.50);

    // H3: 1-hop spreading boosts metaphor/multi-hop Recall@5 over lexicon-only grep.
    const double mh_raw = stats["metaphor_hop"].r_raw / stats["metaphor_hop"].n;
    const double mh_lex = stats["metaphor_hop"].r_lex / stats["metaphor_hop"].n;
    const double mh_spr = stats["metaphor_hop"].r_spread / stats["metaphor_hop"].n;
    CHECK(mh_spr > mh_lex);
    CHECK(mh_spr > mh_raw + 0.40);

    // Precision@5 sanity guard (controlled expansion avoids noise explosion).
    // Note: 34 queries have 1 target and 8 have 2 targets, so spread P@5 ceiling is 10/42 ≈ 0.238.
    CHECK(all_pl >= 0.40);
    CHECK(all_ps >= 0.20);
}
