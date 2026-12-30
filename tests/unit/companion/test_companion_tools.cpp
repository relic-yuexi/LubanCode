#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "companion/companion_cards.hpp"
#include "companion/companion_lexicon.hpp"
#include "companion/companion_tools.hpp"

namespace fs = std::filesystem;
using namespace lubancode::companion;

namespace {

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& label) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("lubancode_comp_tools_" + label + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void WriteTextFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
}

}  // namespace

TEST_CASE("companion_tools: registry isolation and read-only metadata") {
    TempDir tmp("reg");
    const auto disabled = BuildCompanionToolRegistry(tmp.path, false);
    REQUIRE(disabled != nullptr);
    CHECK(disabled->Find("memory_grep") == nullptr);
    CHECK(disabled->Find("memory_open") == nullptr);

    const auto enabled = BuildCompanionToolRegistry(tmp.path, true);
    REQUIRE(enabled != nullptr);
    auto* grep_tool = enabled->Find("memory_grep");
    auto* open_tool = enabled->Find("memory_open");
    REQUIRE(grep_tool != nullptr);
    REQUIRE(open_tool != nullptr);
    CHECK_FALSE(grep_tool->needs_confirm());
    CHECK_FALSE(open_tool->needs_confirm());
    CHECK(grep_tool->approval_class() == lubancode::tools::ApprovalClass::None);
    CHECK(open_tool->approval_class() == lubancode::tools::ApprovalClass::None);
    CHECK(grep_tool->effect_class() == lubancode::tools::EffectClass::ReadOnlyLocal);
    CHECK(open_tool->effect_class() == lubancode::tools::EffectClass::ReadOnlyLocal);
}

TEST_CASE("companion_tools: memory_grep records hits/misses and memory_open enforces path jail") {
    TempDir tmp("exec");
    const std::int64_t now = 1798545600000LL;

    MemoryCard c;
    c.id = "card-alpha";
    c.title = "晨间手冲记忆";
    c.raw_material = "早上泡了耶加雪菲手冲咖啡。";
    c.thought_at_time = "香气让人一下子醒过来。";
    c.links = {{"diary:2026-12-29", "echoes", "写进当日日记"}};
    REQUIRE(SaveMemoryCard(tmp.path, c, now).has_value());
    WriteTextFile(tmp.path / "diary" / "2026-12-29.md", "# 2026-12-29 日记\n\n今天喝到了很好喝的咖啡。");
    WriteTextFile(tmp.path / "library" / "notes" / "doc-1" / "reflections.md", "关于手冲水温与耐心的感悟。");
    WriteTextFile(tmp.path / "secret.txt", "TOP_SECRET_OUTSIDE_ARCHIVE");

    const auto reg = BuildCompanionToolRegistry(tmp.path, true, nullptr, [now]() { return now; });
    auto* grep_tool = reg->Find("memory_grep");
    auto* open_tool = reg->Find("memory_open");
    REQUIRE(grep_tool != nullptr);
    REQUIRE(open_tool != nullptr);

    // Cross-lingual query finds card via lexicon and never exposes secret.txt.
    const auto hit_res = grep_tool->execute({{"pattern", "pour-over"}, {"scope", "all"}});
    CHECK_FALSE(hit_res.is_error);
    CHECK(hit_res.content.find("card-alpha") != std::string::npos);
    CHECK(hit_res.content.find("TOP_SECRET") == std::string::npos);

    // Invalid scope rejected.
    const auto bad_scope = grep_tool->execute({{"pattern", "咖啡"}, {"scope", "../../etc"}});
    CHECK(bad_scope.is_error);

    // Zero-hit recorded in grep_misses.jsonl.
    const auto miss_res = grep_tool->execute({{"pattern", "不存在的量子恐龙xyz"}, {"scope", "cards"}});
    CHECK_FALSE(miss_res.is_error);
    CHECK_FALSE(LoadGrepMisses(tmp.path, 10).empty());

    // Valid memory_open targets.
    const auto open_card = open_tool->execute({{"id", "card-alpha"}});
    CHECK_FALSE(open_card.is_error);
    CHECK(open_card.content.find("耶加雪菲") != std::string::npos);
    CHECK(open_card.content.find("香气让人一下子醒过来") != std::string::npos);

    const auto open_diary = open_tool->execute({{"id", "diary:2026-12-29"}});
    CHECK_FALSE(open_diary.is_error);
    CHECK(open_diary.content.find("很好喝的咖啡") != std::string::npos);

    const auto open_study = open_tool->execute({{"id", "study:doc-1"}});
    CHECK_FALSE(open_study.is_error);
    CHECK(open_study.content.find("水温与耐心") != std::string::npos);

    // Path traversal & invalid IDs strictly rejected.
    CHECK(open_tool->execute({{"id", "../secret"}}).is_error);
    CHECK(open_tool->execute({{"id", "diary:../secret"}}).is_error);
    CHECK(open_tool->execute({{"id", "study:../../etc"}}).is_error);
    CHECK(open_tool->execute({{"id", "/etc/passwd"}}).is_error);
    CHECK(open_tool->execute({{"id", "card/with/slash"}}).is_error);
}
