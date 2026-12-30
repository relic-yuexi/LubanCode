#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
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
               ("lubancode_comp_cards_" + label + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

class FakeRipgrepRunner final : public lubancode::tools::IRipgrepRunner {
public:
    bool available = true;
    lubancode::tools::SearchRequest last_request;
    lubancode::tools::SearchPolicy last_policy;
    std::vector<lubancode::tools::RipgrepMatch> matches;

    bool IsAvailable() const override { return available; }

    lubancode::tools::RipgrepRunResult Run(
        const lubancode::tools::SearchRequest& req,
        const lubancode::tools::SearchPolicy& policy) override {
        last_request = req;
        last_policy = policy;
        lubancode::tools::RipgrepRunResult res;
        res.status = matches.empty() ? lubancode::tools::SearchStatus::NoMatches
                                     : lubancode::tools::SearchStatus::Completed;
        res.matches = matches;
        return res;
    }
};

}  // namespace

TEST_CASE("companion_cards: YAML frontmatter and dual-section markdown round-trip") {
    MemoryCard c;
    c.id = "mem-20261229-test-1";
    c.created_at_ms = 1798545600000LL;
    c.updated_at_ms = 1798545605000LL;
    c.kind = "insight";
    c.title = "关于 \"时间\": 回声与记忆";
    c.summary = "摘要：保留原文 + 当时思考";
    c.raw_material = "第一行原话：\"我觉得记忆不用太复杂。\"\n第二行：加点联系就好 🙂";
    c.thought_at_time = "听到这句话很松弛：\n简单本身就是一种克制。";
    c.mood_at_time = "warm";
    c.pad_at_time = {0.42, -0.15, 0.20};
    c.importance = 5;
    c.pinned = true;
    c.tags = {"记忆", "设计"};
    c.keywords_zh = {"原文", "思考"};
    c.keywords_en = {"raw", "reflection"};
    c.supersedes = {"mem-old-1"};
    c.links = {{"mem-other-2", "evolves", "延续了之前的想法"}};
    c.access_timestamps = {1798545600000LL, 1798545605000LL};
    c.source_turn_id = "turn-42";

    const std::string md = SerializeMemoryCardMarkdown(c);
    CHECK(md.find("## 原始材料") != std::string::npos);
    CHECK(md.find("## 当时的思考") != std::string::npos);

    const auto parsed = ParseMemoryCardMarkdown(md);
    REQUIRE(parsed.has_value());
    CHECK(parsed->id == c.id);
    CHECK(parsed->kind == "insight");
    CHECK(parsed->title == c.title);
    CHECK(parsed->summary == c.summary);
    CHECK(parsed->raw_material == c.raw_material);
    CHECK(parsed->thought_at_time == c.thought_at_time);
    CHECK(parsed->mood_at_time == "warm");
    CHECK(parsed->pad_at_time[0] == doctest::Approx(0.42));
    CHECK(parsed->importance == 5);
    CHECK(parsed->pinned);
    CHECK(parsed->tags == c.tags);
    CHECK(parsed->keywords_zh == c.keywords_zh);
    CHECK(parsed->keywords_en == c.keywords_en);
    CHECK(parsed->supersedes == c.supersedes);
    REQUIRE(parsed->links.size() == 1);
    CHECK(parsed->links[0].to == "mem-other-2");
    CHECK(parsed->links[0].rel == "evolves");
    CHECK(parsed->links[0].reason == "延续了之前的想法");
    CHECK(parsed->source_turn_id == "turn-42");
}

TEST_CASE("companion_cards: ACT-R activation, storage, backlinks, touch cap, and migration") {
    TempDir tmp("store");
    const std::int64_t now = 1798545600000LL;
    const std::int64_t week_ago = now - 7LL * 24 * 3600 * 1000;

    const double recent_act = ComputeActRActivation({now - 3600000LL}, now - 3600000LL, now, 4, false, 0.2);
    const double old_act = ComputeActRActivation({week_ago}, week_ago, now, 2, false, 0.1);
    const double pinned_act = ComputeActRActivation({week_ago}, week_ago, now, 2, true, 0.1);
    const double salient_act = ComputeActRActivation({week_ago}, week_ago, now, 2, false, 0.9);
    CHECK(recent_act > old_act);
    CHECK(pinned_act > old_act);
    CHECK(salient_act > old_act);

    MemoryCard a;
    a.id = "card-a";
    a.title = "卡片 A";
    a.raw_material = "原文 A";
    a.thought_at_time = "思考 A";
    REQUIRE(SaveMemoryCard(tmp.path, a, now).has_value());

    MemoryCard b;
    b.id = "card-b";
    b.title = "卡片 B";
    b.raw_material = "原文 B";
    b.thought_at_time = "思考 B";
    b.links = {{"card-a", "echoes", "呼应了 A"}};
    REQUIRE(SaveMemoryCard(tmp.path, b, now).has_value());

    const auto all = LoadAllMemoryCards(tmp.path);
    REQUIRE(all.size() == 2);
    const auto backlinks = BuildBacklinksMap(all);
    REQUIRE(backlinks.count("card-a") == 1);
    CHECK(backlinks.at("card-a")[0].from_id == "card-b");

    for (int i = 0; i < 20; ++i) {
        TouchCardAccess(tmp.path, {"card-a"}, now + i * 1000);
    }
    const auto loaded_a = LoadMemoryCardById(tmp.path, "card-a");
    REQUIRE(loaded_a.has_value());
    CHECK(loaded_a->access_timestamps.size() <= 16);

    // Legacy migration is idempotent.
    std::vector<nlohmann::json> legacy = {
        {{"id", "ep-1"}, {"kind", "preference"}, {"summary", "喜欢清茶"}, {"importance", 4}},
    };
    CHECK(MigrateLegacyEpisodesJsonIfNeeded(tmp.path, legacy, now) == 1);
    CHECK(MigrateLegacyEpisodesJsonIfNeeded(tmp.path, legacy, now) == 0);
    CHECK(LoadMemoryCardById(tmp.path, "ep-1").has_value());

    CHECK(DeleteMemoryCard(tmp.path, "card-b").value_or(false));
    CHECK_FALSE(LoadMemoryCardById(tmp.path, "card-b").has_value());
}

TEST_CASE("companion_cards: GrepCompanionArchive ripgrep policy and 1-hop spreading/supersedes") {
    TempDir tmp("grep");
    const std::int64_t now = 1798545600000LL;
    LexiconStoreData lex = LoadLexicon(tmp.path, now);

    MemoryCard old_c;
    old_c.id = "card-old";
    old_c.title = "旧的咖啡偏好";
    old_c.raw_material = "以前喜欢拿铁咖啡";
    old_c.thought_at_time = "记录当时的口味";
    REQUIRE(SaveMemoryCard(tmp.path, old_c, now - 86400000LL).has_value());

    MemoryCard new_c;
    new_c.id = "card-new";
    new_c.title = "新的咖啡偏好";
    new_c.raw_material = "现在改喝浅烘手冲咖啡";
    new_c.thought_at_time = "口味变清爽了";
    new_c.supersedes = {"card-old"};
    new_c.links = {{"card-origin", "inspired_by", "受到那次晨间散步启发"}};
    REQUIRE(SaveMemoryCard(tmp.path, new_c, now).has_value());

    MemoryCard origin;
    origin.id = "card-origin";
    origin.title = "晨间小馆";
    origin.raw_material = "路边发现一家安静的小店";
    origin.thought_at_time = "下次还要再去";
    REQUIRE(SaveMemoryCard(tmp.path, origin, now - 10000).has_value());

    // Verify mock IRipgrepRunner receives safe policy and single (?:...) pattern.
    FakeRipgrepRunner fake;
    const auto fake_file = CardsDir(tmp.path) / "2026-12" / "card-new.md";
    fake.matches.push_back({fake_file.string(), 6, "现在改喝浅烘手冲咖啡"});
    const auto archive = GrepCompanionArchive(tmp.path, "咖啡", "all", lex, 10, &fake);
    CHECK(archive.used_ripgrep);
    CHECK_FALSE(fake.last_policy.respect_ignore_files);
    CHECK_FALSE(fake.last_policy.include_hidden);
    CHECK_FALSE(fake.last_policy.follow_symlinks);
    CHECK_FALSE(fake.last_policy.search_binary);
    CHECK(fake.last_request.pattern.rfind("(?:", 0) == 0);
    CHECK_FALSE(fake.last_request.fixed_strings);
    CHECK(fake.last_request.ignore_case);
    REQUIRE_FALSE(archive.hits.empty());
    CHECK(archive.hits[0].target_id == "card-new");

    // Verify 1-hop spreading reaches card-origin and demotes superseded card-old below card-new.
    const auto hits =
        SearchMemoryCardsWithSpreading(tmp.path, "咖啡", lex, PadMood{}, now, 6);
    REQUIRE(hits.size() >= 3);
    int idx_new = -1, idx_old = -1, idx_origin = -1;
    std::string origin_reason;
    for (int i = 0; i < static_cast<int>(hits.size()); ++i) {
        if (hits[i].card.id == "card-new") idx_new = i;
        if (hits[i].card.id == "card-old") idx_old = i;
        if (hits[i].card.id == "card-origin") {
            idx_origin = i;
            origin_reason = hits[i].via_reason;
        }
    }
    CHECK(idx_new >= 0);
    CHECK(idx_old >= 0);
    CHECK(idx_new < idx_old);
    CHECK(idx_origin >= 0);
    CHECK(origin_reason.find("启发") != std::string::npos);
}
