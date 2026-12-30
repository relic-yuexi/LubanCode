#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "companion/companion_store.hpp"

namespace fs = std::filesystem;
using namespace lubancode::companion;

namespace {

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("lubancode_companion_store_" + label + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void WriteText(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << text;
}

}  // namespace

TEST_CASE("companion_store: id/date validation and quiet hours wrap-around") {
    CHECK(IsValidCompanionId("default"));
    CHECK(IsValidCompanionId("lin_xi-01"));
    CHECK_FALSE(IsValidCompanionId(""));
    CHECK_FALSE(IsValidCompanionId("../escape"));
    CHECK_FALSE(IsValidCompanionId("a/b"));

    CHECK(IsValidDateKey("2026-12-29"));
    CHECK_FALSE(IsValidDateKey("../secret"));
    CHECK_FALSE(IsValidDateKey("2026-13-01"));
    CHECK_FALSE(IsValidDateKey("2026/12/29"));

    CHECK(IsInQuietHours(23, 23, 8));
    CHECK(IsInQuietHours(3, 23, 8));
    CHECK_FALSE(IsInQuietHours(8, 23, 8));
    CHECK_FALSE(IsInQuietHours(15, 23, 8));
    CHECK(IsInQuietHours(13, 12, 14));
    CHECK_FALSE(IsInQuietHours(15, 12, 14));
    CHECK_FALSE(IsInQuietHours(3, 9, 9));
}

TEST_CASE("companion_store: idempotent seeding preserves user edits and bumps revision") {
    TempDir tmp("seed");
    const std::int64_t t0 = 1798500000000LL;
    CompanionStore store(tmp.path, "default");
    auto snap1 = store.LoadSnapshot(t0);
    REQUIRE(snap1.has_value());
    CHECK(snap1->persona.name == "林汐");
    CHECK(snap1->persona.revision == 1);
    CHECK_FALSE(snap1->persona.onboarding_completed);
    CHECK(snap1->soul_md.find("林汐") != std::string::npos);

    auto updated = store.UpdatePersonaAndSoul(
        {{"name", "小雨"},
         {"soulMd", "# 自定义灵魂\n保持冷静与好奇。"},
         {"worldviewMd", "# 自定义三观\n尊重事实，珍惜记忆。"},
         {"onboardingCompleted", true},
         {"backgroundModel", {{"enabled", true}, {"provider", "fast"}, {"model", "mini"}}}},
        t0 + 1000);
    REQUIRE(updated.has_value());
    CHECK(updated->persona.name == "小雨");
    CHECK(updated->persona.revision == 2);
    CHECK(updated->persona.onboarding_completed);
    CHECK(updated->persona.background_model.enabled);
    CHECK(updated->persona.background_model.provider == "fast");

    // Re-seeding must never overwrite user edits.
    REQUIRE(store.EnsureSeeded(t0 + 2000).has_value());
    auto snap2 = store.LoadSnapshot(t0 + 3000);
    REQUIRE(snap2.has_value());
    CHECK(snap2->persona.name == "小雨");
    CHECK(snap2->soul_md.find("自定义灵魂") != std::string::npos);
    CHECK(snap2->persona.revision == 2);
    CHECK(snap2->persona.onboarding_completed);

    // Legacy persona.json without onboardingCompleted infers state cleanly.
    const auto legacy_fresh =
        CompanionPersona::FromJson({{"id", "default"}, {"revision", 1}, {"threadId", ""}}, "default");
    CHECK_FALSE(legacy_fresh.onboarding_completed);
    const auto legacy_rev =
        CompanionPersona::FromJson({{"id", "default"}, {"revision", 2}, {"threadId", ""}}, "default");
    CHECK(legacy_rev.onboarding_completed);
    const auto legacy_thread = CompanionPersona::FromJson(
        {{"id", "default"}, {"revision", 1}, {"threadId", "t-123"}}, "default");
    CHECK(legacy_thread.onboarding_completed);
}

TEST_CASE("companion_store: memories, milestones, diary traversal guard, and bounded turn context") {
    TempDir tmp("memory");
    const std::int64_t t0 = 1798500000000LL;
    CompanionStore store(tmp.path, "default");

    EpisodeMemory e1;
    e1.kind = "preference";
    e1.summary = "用户喜欢深夜听雨声和喝乌龙茶";
    e1.tags = {"茶", "雨声"};
    e1.importance = 4;
    auto r1 = store.UpsertEpisode(e1, t0);
    REQUIRE(r1.has_value());

    EpisodeMemory e2;
    e2.kind = "episode";
    e2.summary = "我们聊过量子纠缠与观测者的哲学问题";
    e2.tags = {"物理"};
    e2.importance = 3;
    auto r2 = store.UpsertEpisode(e2, t0 + 10);
    REQUIRE(r2.has_value());

    auto ranked = store.ListEpisodes("乌龙茶", 10);
    REQUIRE(ranked.has_value());
    REQUIRE_FALSE(ranked->empty());
    CHECK(ranked->front().id == r1->id);

    Milestone ms;
    ms.title = "第一次长谈";
    ms.date = "2026-12-29";
    ms.note = "决定了要好好一起成长";
    REQUIRE(store.UpsertMilestone(ms, t0).has_value());

    REQUIRE_FALSE(store.ReadDiary("../persona").has_value());
    REQUIRE_FALSE(store.WriteDiary("2026-99-01", "bad").has_value());
    REQUIRE(store.WriteDiary("2026-12-29", "# 2026-12-29 日记\n\n今晚雨声很轻。").has_value());
    auto diaries = store.ListDiaries();
    REQUIRE(diaries.has_value());
    REQUIRE(diaries->size() == 1);
    CHECK(diaries->front().date == "2026-12-29");

    auto ctx = store.BuildTurnContext("想喝乌龙茶了", t0 + 50, 6144);
    REQUIRE(ctx.has_value());
    CHECK(ctx->size() <= 6144);
    CHECK(ctx->find("乌龙茶") != std::string::npos);
    CHECK(ctx->find("第一次长谈") != std::string::npos);
    CHECK(ctx->find("今晚雨声很轻") != std::string::npos);
}

TEST_CASE("companion_store: HTML stripping, UTF-8 chunking, dedup, file/dir ingestion, and digestion") {
    std::string title;
    const std::string readable = StripHtmlToReadableText(
        "<html><head><title>数字生命笔记</title><style>body{color:red}</style></head>"
        "<body><h1>第一章</h1><script>alert(1)</script><p>记忆 &amp; 时间</p></body></html>",
        &title);
    CHECK(title == "数字生命笔记");
    CHECK(readable.find("alert(1)") == std::string::npos);
    CHECK(readable.find("color:red") == std::string::npos);
    CHECK(readable.find("记忆 & 时间") != std::string::npos);

    const std::string long_zh = [&] {
        std::string s;
        for (int i = 0; i < 600; ++i) s += "记忆";
        return s;
    }();
    const auto chunks = SplitIntoChapters(long_zh, 600, 50);
    CHECK(chunks.size() >= 2);
    // Ensure UTF-8 truncation never leaves invalid trailing continuation byte.
    const std::string trunc = TruncateUtf8("你好世界测试", 7);
    CHECK(trunc == "你好");

    TempDir tmp("study");
    CompanionStore store(tmp.path, "default");
    const std::int64_t t0 = 1798500000000LL;

    auto a1 = store.AddStudyText("时间简史选段", "text", "pasted", "# 第一章\n\n时间之箭。", t0);
    REQUIRE(a1.has_value());
    CHECK_FALSE(a1->deduplicated);
    auto a2 = store.AddStudyText("重复标题", "text", "pasted", "# 第一章\n\n时间之箭。", t0 + 10);
    REQUIRE(a2.has_value());
    CHECK(a2->deduplicated);
    CHECK(a2->doc.doc_id == a1->doc.doc_id);

    auto dig = store.RecordChapterDigestion(a1->doc.doc_id, 1, "第一章", "- 时间不可逆",
                                            "我也珍惜不可逆的每一段对话。", "全篇关于时间。",
                                            t0 + 20);
    REQUIRE(dig.has_value());
    CHECK(dig->status == "completed");
    auto detail = store.ReadStudyDetail(a1->doc.doc_id);
    REQUIRE(detail.has_value());
    CHECK(detail->facts_md.find("时间不可逆") != std::string::npos);
    CHECK(detail->reflections_md.find("不可逆") != std::string::npos);
    CHECK(detail->summary_md == "全篇关于时间。");

    // Binary file must be rejected; directory scan skips node_modules.
    const fs::path bin_file = tmp.path / "bad.txt";
    {
        std::ofstream out(bin_file, std::ios::binary);
        const char bytes[] = {'a', '\0', 'b'};
        out.write(bytes, sizeof(bytes));
    }
    CHECK_FALSE(store.AddStudyFromFile(bin_file.string(), std::nullopt, t0).has_value());

    const fs::path notes_dir = tmp.path / "notes";
    WriteText(notes_dir / "ch1.md", "# 标题一\n\n可读笔记");
    WriteText(notes_dir / "node_modules" / "skip.md", "不应被收入");
    auto dir_res = store.AddStudyFromDirectory(notes_dir.string(), "笔记集", t0 + 30);
    REQUIRE(dir_res.has_value());
    auto ch1 = store.ReadStudyChapter(dir_res->doc.doc_id, 1);
    REQUIRE(ch1.has_value());
    CHECK(ch1->find("可读笔记") != std::string::npos);
    CHECK(ch1->find("不应被收入") == std::string::npos);
}
