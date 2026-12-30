#include "companion/companion_tools.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>

#include "companion/companion_cards.hpp"
#include "companion/companion_lexicon.hpp"
#include "platform/text_encoding.hpp"

namespace lubancode::companion {
namespace {

std::int64_t SystemNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool IsStrictDateKey(std::string_view date) {
    if (date.size() != 10) return false;
    for (std::size_t i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            if (date[i] != '-') return false;
        } else if (std::isdigit(static_cast<unsigned char>(date[i])) == 0) {
            return false;
        }
    }
    return true;
}

std::optional<std::string> ReadFileUtf8(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) return std::nullopt;
    return ss.str();
}

bool IsInsideDirectory(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    std::error_code ec;
    const auto canon_root = std::filesystem::weakly_canonical(root, ec);
    if (ec) return false;
    const auto canon_cand = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) return false;
    auto rit = canon_root.begin();
    auto cit = canon_cand.begin();
    for (; rit != canon_root.end(); ++rit, ++cit) {
        if (cit == canon_cand.end() || *rit != *cit) return false;
    }
    return true;
}

std::string TruncateText(std::string_view s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) return std::string(s);
    std::size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) --end;
    return std::string(s.substr(0, end)) + "\n...(内容过长已截断)";
}

}  // namespace

CompanionMemoryGrepTool::CompanionMemoryGrepTool(std::filesystem::path companion_root,
                                                 tools::IRipgrepRunner* runner_override,
                                                 ClockFn now_ms)
    : companion_root_(std::move(companion_root)),
      runner_override_(runner_override),
      now_ms_(now_ms ? std::move(now_ms) : ClockFn(SystemNowMs)) {}

std::string CompanionMemoryGrepTool::description() const {
    return "在你自己的记忆卡片盒、日记和研读笔记中只读检索（自动经中英双语词表做受控扩展）。"
           "不会访问用户的任何代码仓库或系统文件。";
}

nlohmann::json CompanionMemoryGrepTool::input_schema() const {
    return nlohmann::json{
        {"type", "object"},
        {"properties",
         {{"pattern",
           {{"type", "string"},
            {"description", "简短关键词或概念（中文或英文，避免输入整句）"}}},
          {"scope",
           {{"type", "string"},
            {"enum", {"all", "cards", "diary", "study"}},
            {"description", "检索范围，默认 all"}}},
          {"limit",
           {{"type", "integer"}, {"minimum", 1}, {"maximum", 30}}}}},
        {"required", {"pattern"}},
    };
}

tools::Tool::Result CompanionMemoryGrepTool::execute(const nlohmann::json& input) {
    if (!input.is_object() || !input.contains("pattern") || !input["pattern"].is_string()) {
        return Result::Error("memory_grep requires string field 'pattern'");
    }
    const std::string pattern = input["pattern"].get<std::string>();
    std::string scope = "all";
    if (input.contains("scope") && input["scope"].is_string()) {
        const std::string req_scope = input["scope"].get<std::string>();
        if (req_scope == "all" || req_scope == "cards" || req_scope == "diary" || req_scope == "study") {
            scope = req_scope;
        } else {
            return Result::Error("invalid scope: must be all|cards|diary|study");
        }
    }
    std::size_t limit = 15;
    if (input.contains("limit") && input["limit"].is_number_integer()) {
        limit = static_cast<std::size_t>(std::clamp<std::int64_t>(input["limit"].get<std::int64_t>(), 1, 30));
    }

    const std::int64_t now = now_ms_();
    const LexiconStoreData lexicon = LoadLexicon(companion_root_, now);
    auto archive = GrepCompanionArchive(companion_root_, pattern, scope, lexicon, limit, runner_override_);

    if (!archive.expanded.matched_entry_ids.empty() && !archive.hits.empty()) {
        RecordLexiconHits(companion_root_, archive.expanded.matched_entry_ids, now);
    }
    if (archive.hits.empty() && !archive.expanded.raw_tokens.empty()) {
        GrepMissRecord miss;
        miss.timestamp_ms = now;
        miss.query = pattern;
        miss.tokens = archive.expanded.raw_tokens;
        miss.scope = scope;
        miss.hit_count = 0;
        miss.expanded_used = archive.expanded.expanded_terms.size() > archive.expanded.raw_tokens.size();
        (void)AppendGrepMiss(companion_root_, std::move(miss));
    }

    const auto cards = LoadAllMemoryCards(companion_root_);
    const auto backlinks = BuildBacklinksMap(cards);
    std::unordered_map<std::string, int> link_counts;
    for (const auto& c : cards) {
        int n = static_cast<int>(c.links.size());
        if (auto it = backlinks.find(c.id); it != backlinks.end()) n += static_cast<int>(it->second.size());
        link_counts[c.id] = n;
    }

    std::ostringstream ss;
    if (archive.hits.empty()) {
        ss << "未找到与「" << platform::SanitizeExternalText(pattern) << "」相关的记忆/日记/笔记。";
        if (!archive.expanded.expanded_terms.empty()) {
            ss << "\n（已尝试词元: ";
            for (std::size_t i = 0; i < archive.expanded.expanded_terms.size(); ++i) {
                if (i > 0) ss << ", ";
                ss << archive.expanded.expanded_terms[i];
            }
            ss << "）";
        }
        return Result::Text(ss.str());
    }
    ss << "命中 " << archive.hits.size() << " 条（可再用 memory_open 查看完整原文与当时的思考）:\n";
    for (const auto& h : archive.hits) {
        const int lc = (h.scope == "cards" && link_counts.count(h.target_id) > 0) ? link_counts[h.target_id] : 0;
        ss << "- [" << h.target_id << "] (" << h.scope
           << (lc > 0 ? (", 关联:" + std::to_string(lc)) : "") << ") "
           << h.snippet << "\n";
    }
    return Result::Text(ss.str());
}

CompanionMemoryOpenTool::CompanionMemoryOpenTool(std::filesystem::path companion_root,
                                                 ClockFn now_ms)
    : companion_root_(std::move(companion_root)),
      now_ms_(now_ms ? std::move(now_ms) : ClockFn(SystemNowMs)) {}

std::string CompanionMemoryOpenTool::description() const {
    return "按 ID 打开一张完整的记忆卡片（含原始材料、当时的思考与正反向关联），"
           "或打开日记（diary:YYYY-MM-DD）与研读笔记（study:<doc_id>）。";
}

nlohmann::json CompanionMemoryOpenTool::input_schema() const {
    return nlohmann::json{
        {"type", "object"},
        {"properties",
         {{"id",
           {{"type", "string"},
            {"description", "卡片 id，或 diary:YYYY-MM-DD，或 study:<doc_id>"}}}}},
        {"required", {"id"}},
    };
}

tools::Tool::Result CompanionMemoryOpenTool::execute(const nlohmann::json& input) {
    if (!input.is_object() || !input.contains("id") || !input["id"].is_string()) {
        return Result::Error("memory_open requires string field 'id'");
    }
    const std::string target = input["id"].get<std::string>();
    const std::int64_t now = now_ms_();

    if (target.rfind("diary:", 0) == 0) {
        const std::string date = target.substr(6);
        if (!IsStrictDateKey(date)) {
            return Result::Error("invalid diary date key: expected diary:YYYY-MM-DD");
        }
        const auto path = companion_root_ / "diary" / (date + ".md");
        if (!IsInsideDirectory(companion_root_ / "diary", path)) {
            return Result::Error("access denied outside companion diary");
        }
        auto raw = ReadFileUtf8(path);
        if (!raw.has_value()) return Result::Error("diary not found: " + date);
        return Result::Text("# 日记 " + date + "\n\n" + TruncateText(*raw, 6000));
    }

    if (target.rfind("study:", 0) == 0) {
        std::string doc_id = target.substr(6);
        const auto hash = doc_id.find('#');
        if (hash != std::string::npos) doc_id = doc_id.substr(0, hash);
        if (!IsValidCardId(doc_id)) {
            return Result::Error("invalid study doc id");
        }
        const auto notes_dir = companion_root_ / "library" / "notes" / doc_id;
        if (!IsInsideDirectory(companion_root_ / "library" / "notes", notes_dir)) {
            return Result::Error("access denied outside companion study notes");
        }
        const auto facts = ReadFileUtf8(notes_dir / "facts.md").value_or("");
        const auto refl = ReadFileUtf8(notes_dir / "reflections.md").value_or("");
        const auto sum = ReadFileUtf8(notes_dir / "summary.md").value_or("");
        if (facts.empty() && refl.empty() && sum.empty()) {
            return Result::Error("study notes not found: " + doc_id);
        }
        std::ostringstream ss;
        ss << "# 研读笔记: " << doc_id << "\n";
        if (!sum.empty()) ss << "\n## 全篇总结\n" << TruncateText(sum, 2000) << "\n";
        if (!refl.empty()) ss << "\n## 我的感悟\n" << TruncateText(refl, 2500) << "\n";
        if (!facts.empty()) ss << "\n## 客观笔记\n" << TruncateText(facts, 2000) << "\n";
        return Result::Text(ss.str());
    }

    if (!IsValidCardId(target)) {
        return Result::Error("invalid memory card id");
    }
    auto card = LoadMemoryCardById(companion_root_, target);
    if (!card.has_value()) {
        return Result::Error(card.error());
    }
    TouchCardAccess(companion_root_, {card->id}, now);
    const auto all_cards = LoadAllMemoryCards(companion_root_);
    const auto backlinks = BuildBacklinksMap(all_cards);

    std::ostringstream ss;
    ss << "# 记忆卡片 [" << card->id << "] " << card->title << "\n";
    ss << "- 类型: " << card->kind << " | 重要性: " << card->importance
       << " | 当时情绪: " << card->mood_at_time << "\n";
    if (!card->tags.empty()) {
        ss << "- 标签: ";
        for (std::size_t i = 0; i < card->tags.size(); ++i) {
            if (i > 0) ss << ", ";
            ss << card->tags[i];
        }
        ss << "\n";
    }
    ss << "\n## 原始材料\n" << card->raw_material << "\n";
    ss << "\n## 当时的思考\n" << card->thought_at_time << "\n";
    if (!card->links.empty()) {
        ss << "\n## 关联出去\n";
        for (const auto& l : card->links) {
            ss << "- -> [" << l.to << "] (" << l.rel << ") " << l.reason << "\n";
        }
    }
    if (auto it = backlinks.find(card->id); it != backlinks.end() && !it->second.empty()) {
        ss << "\n## 被以下记忆关联\n";
        for (const auto& bl : it->second) {
            ss << "- <- [" << bl.from_id << "] (" << bl.rel << ") " << bl.reason << "\n";
        }
    }
    return Result::Text(TruncateText(ss.str(), 6000));
}

std::unique_ptr<tools::ToolRegistry> BuildCompanionToolRegistry(
    const std::filesystem::path& companion_root, bool memory_tools_enabled,
    tools::IRipgrepRunner* runner_override,
    std::function<std::int64_t()> now_ms) {
    auto reg = std::make_unique<tools::ToolRegistry>();
    if (!memory_tools_enabled) {
        return reg;
    }
    reg->Register(std::make_unique<CompanionMemoryGrepTool>(companion_root, runner_override, now_ms));
    reg->Register(std::make_unique<CompanionMemoryOpenTool>(companion_root, now_ms));
    return reg;
}

}  // namespace lubancode::companion
