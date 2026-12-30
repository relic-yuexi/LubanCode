// 伴侣极简卡片盒记忆(Zettelkasten, engine 层纯库):
//   - 单张卡片 = YAML frontmatter + 「## 原始材料」+ 「## 当时的思考」
//   - 6 种有向关联(echoes/evolves/supersedes/contrasts/resolves/inspired_by)与内存反向链接
//   - 随包 ripgrep (rg) 沙箱检索 + 受控双语词表扩展 + 1 跳扩散激活 + 轻量 ACT-R 激活度评分
//
// 边界纪律:不碰 std::cin/cout/cerr/clog、cli/*、app/* 或 lubancore/*。
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "companion/companion_cognition.hpp"
#include "companion/companion_lexicon.hpp"
#include "tools/search_ripgrep.hpp"

namespace lubancode::companion {

struct CardLink {
    std::string to;      // card id | "study:<doc_id>#ch-NN" | "diary:YYYY-MM-DD"
    std::string rel = "echoes";  // echoes | evolves | supersedes | contrasts | resolves | inspired_by
    std::string reason;

    nlohmann::json ToJson() const;
    static CardLink FromJson(const nlohmann::json& j);
};

struct CardBacklink {
    std::string from_id;
    std::string rel;
    std::string reason;

    nlohmann::json ToJson() const;
};

struct MemoryCard {
    std::string id;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    // "episode" | "promise" | "preference" | "insight" | "shared_symbol" | "repair"
    std::string kind = "episode";
    std::string title;
    std::string summary;
    std::string raw_material;
    std::string thought_at_time;
    std::string mood_at_time = "calm";
    std::array<double, 3> pad_at_time{0.15, -0.10, 0.10};
    int importance = 3;  // 1..5
    bool pinned = false;
    std::vector<std::string> tags;
    std::vector<std::string> keywords_zh;
    std::vector<std::string> keywords_en;
    std::vector<std::string> supersedes;
    std::vector<CardLink> links;
    std::vector<std::int64_t> access_timestamps;
    std::string source_turn_id;

    nlohmann::json ToJson(const std::vector<CardBacklink>* backlinks = nullptr) const;
    static MemoryCard FromJson(const nlohmann::json& j);
};

struct ArchiveGrepHit {
    std::string target_id;   // card id | "diary:YYYY-MM-DD" | "study:<doc_id>"
    std::string scope;       // "cards" | "diary" | "study"
    std::string rel_path;    // 相对 companion_root
    long long line_number = 0;
    std::string snippet;
    bool exact_match = false;
    int link_count = 0;

    nlohmann::json ToJson() const;
};

struct CardSearchHit {
    MemoryCard card;
    double score = 0.0;
    std::string match_kind = "exact";  // "exact" | "lexicon" | "spread" | "activation"
    std::string via_card_id;
    std::string via_reason;
    std::vector<CardBacklink> backlinks;

    nlohmann::json ToJson() const;
};

struct CardArchiveResult {
    std::vector<ArchiveGrepHit> hits;
    ExpandedQuery expanded;
    bool used_ripgrep = false;
};

// 校验卡片 id / 关系类型 / 类别。
bool IsValidCardId(std::string_view id);
bool IsValidCardLinkRel(std::string_view rel);
bool IsValidCardKind(std::string_view kind);

// Markdown + YAML frontmatter 双向编解码(稳定可读写)。
std::string SerializeMemoryCardMarkdown(const MemoryCard& card);
std::expected<MemoryCard, std::string> ParseMemoryCardMarkdown(
    std::string_view markdown, std::string_view fallback_id = "");

// ACT-R 基础激活度 + 情绪显著性调制(纯函数)。
double ComputeActRActivation(const std::vector<std::int64_t>& access_timestamps,
                             std::int64_t created_at_ms, std::int64_t now_ms,
                             int importance, bool pinned, double pad_salience);

// 存储与反向链接索引(<companion_root>/memories/cards/YYYY-MM/<id>.md)。
std::filesystem::path CardsDir(const std::filesystem::path& companion_root);
std::expected<MemoryCard, std::string> SaveMemoryCard(
    const std::filesystem::path& companion_root, MemoryCard card, std::int64_t now_ms);
std::expected<MemoryCard, std::string> LoadMemoryCardById(
    const std::filesystem::path& companion_root, std::string_view id);
std::expected<bool, std::string> DeleteMemoryCard(
    const std::filesystem::path& companion_root, std::string_view id);
std::vector<MemoryCard> LoadAllMemoryCards(const std::filesystem::path& companion_root);
std::unordered_map<std::string, std::vector<CardBacklink>> BuildBacklinksMap(
    const std::vector<MemoryCard>& cards);
void TouchCardAccess(const std::filesystem::path& companion_root,
                     const std::vector<std::string>& card_ids, std::int64_t now_ms);

// 无损导入既有 episodes.jsonl 条目(以 nlohmann::json 对象传入,已存在同 id 自动跳过)。
int MigrateLegacyEpisodesJsonIfNeeded(const std::filesystem::path& companion_root,
                                      const std::vector<nlohmann::json>& legacy_episodes,
                                      std::int64_t now_ms);

// 受限目录 ripgrep 归档检索(仅搜 cards / diary / library/notes;缺 rg 时退回进程内 UTF-8 匹配)。
CardArchiveResult GrepCompanionArchive(
    const std::filesystem::path& companion_root, std::string_view query,
    std::string_view scope, const LexiconStoreData& lexicon,
    std::size_t max_hits = 20, tools::IRipgrepRunner* runner_override = nullptr);

// 卡片盒检索 + ACT-R 激活度 + PAD 心境一致性微调 + 1 跳显式关联扩散。
std::vector<CardSearchHit> SearchMemoryCardsWithSpreading(
    const std::filesystem::path& companion_root, std::string_view query,
    const LexiconStoreData& lexicon, const PadMood& current_pad,
    std::int64_t now_ms, std::size_t max_results = 6,
    tools::IRipgrepRunner* runner_override = nullptr);

}  // namespace lubancode::companion
