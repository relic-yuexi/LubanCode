// 统一 Context 信号契约与只追加信号账(signals.jsonl):
//   1) 为个人助理(PA)提供协议中立的窄腰入站面:本地笔记/Obsidian、日历、
//      渠道消息、MCP 连接器、记忆变更、Webhook 与手工随手记都归一化为
//      ContextSignal,内核无需为每个外部 App 编写适配器;
//   2) 在数据模型层内建情境隐私等级(Public/Internal/Private/Secret),
//      提供外发/提示词装配前的敏感度过滤原语;
//   3) 复用 trajectory::JournalWriter(PowerLoss)只追加落盘,支持重启重放、
//      损坏行容错、按 signal_id 去重与内容更新检测。
//
// 分层纪律:纯 engine 层(与 heartbeat / automation_store 同级),零 runtime/
// app/cli 依赖,零标准流输出,路径与 UTF-8 互转一律走 platform::Utf8ToPath
// / platform::PathToUtf8。
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "trajectory/journal.hpp"

namespace lubancode::gateway {

inline constexpr std::size_t kMaxSignalSourceIdBytes = 64;
inline constexpr std::size_t kMaxSignalExternalIdBytes = 128;
inline constexpr std::size_t kMaxSignalTitleBytes = 256;
inline constexpr std::size_t kMaxSignalSummaryBytes = 2048;
inline constexpr std::size_t kMaxSignalPointerBytes = 512;
inline constexpr std::size_t kMaxSignalTags = 16;
inline constexpr std::size_t kMaxSignalTagBytes = 48;

enum class SignalSourceKind {
    Manual,
    LocalFile,
    Calendar,
    Channel,
    Memory,
    Mcp,
    Webhook,
    Custom,
};

std::string ToString(SignalSourceKind kind);
bool ParseSignalSourceKind(std::string_view text, SignalSourceKind& out);

// 情境隐私分级(严格全序):Public < Internal < Private < Secret。
enum class SignalSensitivity : std::uint8_t {
    Public = 0,
    Internal = 1,
    Private = 2,
    Secret = 3,
};

std::string ToString(SignalSensitivity sensitivity);
bool ParseSignalSensitivity(std::string_view text, SignalSensitivity& out);

// 外发/注入边界检查:仅当信号敏感度不超过调用方允许上限时放行。
inline bool IsAllowedForEgress(SignalSensitivity sensitivity,
                               SignalSensitivity max_allowed) {
    return static_cast<std::uint8_t>(sensitivity) <=
           static_cast<std::uint8_t>(max_allowed);
}

struct ContextSignal {
    std::string signal_id;             // 确定性 "sig-" + sha256 前 16 位
    SignalSourceKind source_kind = SignalSourceKind::Manual;
    std::string source_id;             // 适配器或连接器标识,如 "obsidian"
    std::string external_id;           // 可选上游 ID,用于幂等去重与更新覆盖
    std::string title;                 // 结论前置标题(UTF-8 安全截断)
    std::string summary;               // 有界摘要正文(UTF-8 安全截断)
    std::string pointer;               // 来源指针(URI/相对路径/消息引用)
    std::vector<std::string> tags;     // 规范化去重标签(上限 16)
    SignalSensitivity sensitivity = SignalSensitivity::Internal;
    std::int64_t observed_at_ms = 0;   // 事件发生时间(UTC ms)
    std::int64_t ingested_at_ms = 0;   // 入账时间(UTC ms)
    std::string content_sha256;        // title/summary/pointer 的规范化 SHA-256
};

// 校验并归一化 ContextSignal(去首尾空白、剔除控制字符、UTF-8 安全截断、
// 标签去重、重算 content_sha256 与确定性 signal_id)。
// 合法返回 true;非法返回 false 并填充稳定错误码前缀("signal.invalid: ...")。
bool ValidateAndNormalizeSignal(ContextSignal& signal, std::string* error = nullptr);

// 构建面向模型提示词的有界信号摘要(按敏感度上限严格过滤,结论前置)。
// 不会把超过 max_sensitivity 的信号内容拼入返回文本。
std::string BuildSignalDigestForPrompt(const std::vector<ContextSignal>& signals,
                                       SignalSensitivity max_sensitivity,
                                       std::size_t max_bytes = 4096);

class ContextSignalStore {
public:
    struct OpenResult {
        bool ok = false;
        std::string error;
        std::uint64_t replayed_lines = 0;
        std::uint64_t corrupt_lines = 0;
    };

    enum class IngestStatus {
        Added,
        Updated,
        Duplicate,
        Failed,
    };

    struct IngestResult {
        IngestStatus status = IngestStatus::Failed;
        std::string signal_id;
        std::string error;
        std::optional<ContextSignal> stored;

        bool ok() const { return status != IngestStatus::Failed; }
    };

    OpenResult Open(const std::filesystem::path& log_path);
    void Close();

    bool is_open() const { return open_; }
    bool broken() const { return broken_; }
    const std::filesystem::path& path() const { return log_path_; }
    std::size_t size() const { return signals_.size(); }

    // 幂等入站:
    //   - 新 signal_id -> Added;
    //   - 同 signal_id 且 content_sha256 相同 -> Duplicate(不重复写盘);
    //   - 同 signal_id 但内容变化 -> Updated(追加新行覆盖投影)。
    IngestResult Ingest(ContextSignal signal, std::int64_t now_ms);

    std::optional<ContextSignal> Find(std::string_view signal_id) const;

    // 按 observed_at_ms(其次 ingested_at_ms)降序返回最近信号。
    std::vector<ContextSignal> ListRecent(
        std::size_t limit,
        std::optional<SignalSourceKind> source_filter = std::nullopt,
        SignalSensitivity max_sensitivity = SignalSensitivity::Secret) const;

    // 按 ingested_at_ms >= since_ms 增量扫描,供主动巡检与点子生成使用。
    std::vector<ContextSignal> ListSince(
        std::int64_t since_ms,
        std::size_t limit,
        SignalSensitivity max_sensitivity = SignalSensitivity::Internal) const;

private:
    bool EnsureWriterOpen();
    bool AppendLinePowerLoss(const std::string& line);
    void ApplyRecord(const std::string& line, std::uint64_t& replayed, std::uint64_t& corrupt);

    std::filesystem::path log_path_;
    std::optional<trajectory::JournalWriter> writer_;
    bool open_ = false;
    bool broken_ = false;
    std::map<std::string, ContextSignal> signals_;
};

}  // namespace lubancode::gateway
