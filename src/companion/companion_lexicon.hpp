// 伴侣中英双语受控词表(engine 层纯库):用于补偿轻量模型直接驱动
// ripgrep (rg) 检索时的跨语种、同义口语与隐喻漂移问题。
//
// 边界纪律:
//   - 不碰 std::cin/cout/cerr/clog,不 include cli/*、app/* 或 lubancore/*。
//   - 全部路径经 platform::Utf8ToPath / PathToUtf8 进出,写盘走 AtomicWriteFile。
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

inline constexpr std::size_t kMaxLexiconTopicEntries = 300;
inline constexpr std::size_t kMaxLexiconPersonalEntries = 200;
inline constexpr std::size_t kMaxGrepMissEntries = 200;
inline constexpr std::int64_t kLexiconPruneIdleMs = 60LL * 24 * 3600 * 1000;
inline constexpr std::int64_t kLexiconMaintainIntervalMs = 7LL * 24 * 3600 * 1000;
inline constexpr int kLexiconMaintainCardThreshold = 20;

struct LexiconEntry {
    std::string id;
    std::string layer = "topic";  // "core" | "topic" | "personal"
    std::string canonical;
    std::vector<std::string> zh;
    std::vector<std::string> en;
    std::vector<std::string> related_tags;
    std::int64_t hit_count = 0;
    std::int64_t last_hit_at_ms = 0;
    std::int64_t created_at_ms = 0;
    std::string origin = "auto";  // "core" | "core+auto" | "auto" | "user" | "study" | "symbol"
    bool pinned = false;

    nlohmann::json ToJson() const;
    static LexiconEntry FromJson(const nlohmann::json& j);
};

struct LexiconStoreData {
    int version = 1;
    std::int64_t last_maintained_at_ms = 0;
    int cards_since_maintenance = 0;
    std::vector<LexiconEntry> entries;

    nlohmann::json ToJson() const;
    static LexiconStoreData FromJson(const nlohmann::json& j);
};

struct GrepMissRecord {
    std::int64_t timestamp_ms = 0;
    std::string query;
    std::vector<std::string> tokens;
    std::string scope;
    std::size_t hit_count = 0;
    bool expanded_used = false;
    std::string model_tier;

    nlohmann::json ToJson() const;
    static GrepMissRecord FromJson(const nlohmann::json& j);
};

struct ExpandedQuery {
    std::vector<std::string> raw_tokens;
    std::vector<std::string> expanded_terms;
    // 单条 Rust regex 析取式(?:t1|t2|...),兼容 BundledRipgrepRunner(禁用 -e)。
    std::string regex_alternation;
    std::vector<std::string> matched_entry_ids;
};

struct LexiconMaintenanceReport {
    int merged_clusters = 0;
    int added_from_misses = 0;
    int added_from_suggestions = 0;
    int pruned_entries = 0;
    std::size_t total_entries = 0;
    bool rolled_back_available = false;

    nlohmann::json ToJson() const;
};

struct LexiconSuggestion {
    std::string canonical;
    std::string layer = "topic";
    std::vector<std::string> zh;
    std::vector<std::string> en;
    std::vector<std::string> related_tags;
    std::string origin = "auto";
};

// 内置 ~90 组 L1 通用中英双语情感/生活/关系/学习/工程/哲学种子词簇。
std::vector<LexiconEntry> BuiltinCoreLexiconEntries();

// 确定性词元提取(去标点、ASCII >= 2 字符小写、CJK 词块与 2..4 字滑窗、停用词过滤)。
std::vector<std::string> ExtractQueryTokens(std::string_view query, std::size_t max_tokens = 12);

// 判断词元是否包含中文/日韩表意字符。
bool ContainsCjkCodepoint(std::string_view text);

// 转义 Rust regex (ripgrep --engine=default) 全部元字符。
std::string EscapeRegexLiteral(std::string_view literal);

// 基于词表做受控查询扩展:原词优先,单簇最多展开 max_zh/max_en,总分支 <= max_terms(默认 12)。
ExpandedQuery ExpandQueryWithLexicon(std::string_view query,
                                     const LexiconStoreData& lexicon,
                                     std::size_t max_terms = 12,
                                     std::size_t max_zh_per_cluster = 3,
                                     std::size_t max_en_per_cluster = 2);

// 判断词条 id 是否安全([A-Za-z0-9_-]{1,96})。
bool IsValidLexiconId(std::string_view id);

// 是否已到定期维护时机(距上次超过 7 天,或期间新增 >= 20 张卡片)。
bool IsLexiconMaintenanceDue(const LexiconStoreData& lexicon, std::int64_t now_ms);

// 词表与零命中日志落盘接口(全部落在 <companion_root>/memories/ 下)。
std::filesystem::path LexiconPath(const std::filesystem::path& companion_root);
std::filesystem::path LexiconPrevPath(const std::filesystem::path& companion_root);
std::filesystem::path GrepMissesPath(const std::filesystem::path& companion_root);

LexiconStoreData LoadLexicon(const std::filesystem::path& companion_root, std::int64_t now_ms);
std::expected<void, std::string> SaveLexicon(const std::filesystem::path& companion_root,
                                             const LexiconStoreData& data);
std::expected<LexiconEntry, std::string> UpsertLexiconEntry(
    const std::filesystem::path& companion_root, LexiconEntry entry, std::int64_t now_ms);
std::expected<bool, std::string> DeleteLexiconEntry(const std::filesystem::path& companion_root,
                                                    std::string_view id);
void RecordLexiconHits(const std::filesystem::path& companion_root,
                       const std::vector<std::string>& entry_ids, std::int64_t now_ms);

std::expected<void, std::string> AppendGrepMiss(const std::filesystem::path& companion_root,
                                                GrepMissRecord record);
std::vector<GrepMissRecord> LoadGrepMisses(const std::filesystem::path& companion_root,
                                           std::size_t limit = 50);

// 定期维护:备份 lexicon.prev.json -> 合并重复标签/canonical -> 从高频零命中(>=2)
// 与外部建议补充 L2/L3(受容量上限保护) -> 修剪非置顶 60 天零命中与过宽停用词。
std::expected<LexiconMaintenanceReport, std::string> MaintainLexicon(
    const std::filesystem::path& companion_root,
    const std::vector<LexiconSuggestion>& suggestions,
    std::int64_t now_ms);

std::expected<LexiconStoreData, std::string> RollbackLexicon(
    const std::filesystem::path& companion_root);

}  // namespace lubancode::companion
