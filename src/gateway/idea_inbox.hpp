// 主动点子收件箱(Idea Inbox)与渐进式披露状态账(ideas.jsonl):
//   1) 把被动 ContextSignal 转化为用户可一键确认/暂缓/忽略的轻量点子卡
//      (IdeaCard),支持结论前置展示("前 30% 看懂核心")与渐进式披露提示
//      (disclosure_hint);
//   2) 严格防骚扰:基于 dedupe_key 抑制重复提议(已接受、已忽略或仍在有效
//      暂缓期的同类点子不会反复打扰用户);
//   3) 状态变更带 expectedRevision(CAS,照 AutomationStore 先例),写入走
//      trajectory::JournalWriter(PowerLoss),纯追加、可重放、坏行跳过。
//
// 分层纪律:纯 engine 层(与 context_signal / heartbeat / automation_store
// 同级),零 runtime/app/cli 依赖,零标准流输出。
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "gateway/context_signal.hpp"
#include "trajectory/journal.hpp"

namespace lubancode::gateway {

inline constexpr std::size_t kMaxIdeaTitleBytes = 160;
inline constexpr std::size_t kMaxIdeaSummaryBytes = 640;
inline constexpr std::size_t kMaxIdeaPromptBytes = 4096;
inline constexpr std::size_t kMaxIdeaDisclosureHintBytes = 256;
inline constexpr std::size_t kMaxIdeaReasonBytes = 256;
inline constexpr std::size_t kMaxIdeaDedupeKeyBytes = 160;
inline constexpr std::size_t kMaxIdeaSourceSignals = 8;

enum class IdeaStatus {
    Pending,
    Accepted,
    Dismissed,
    Snoozed,
    Expired,
};

std::string ToString(IdeaStatus status);
bool ParseIdeaStatus(std::string_view text, IdeaStatus& out);

enum class IdeaTriggerKind {
    Schedule,
    Calendar,
    SignalEvent,
    TaskFollowup,
    ProgressiveDisclosure,
};

std::string ToString(IdeaTriggerKind kind);
bool ParseIdeaTriggerKind(std::string_view text, IdeaTriggerKind& out);

enum class IdeaRiskLevel {
    ReadOnly,        // 只读研究、核算、草稿,低阻力确认即可执行
    ExternalAction,  // 涉及外发消息、订座、改外部系统,须显式审批
    Sensitive,       // 涉及健康/财务/私密关系,须最小信息披露确认
};

std::string ToString(IdeaRiskLevel level);
bool ParseIdeaRiskLevel(std::string_view text, IdeaRiskLevel& out);

struct IdeaCard {
    std::string idea_id;                        // "idea-" + sha256(dedupe_key) 前 16 位
    std::string title;                          // 一句话核心结论/建议
    std::string summary;                        // 为什么此刻值得做(1~2 句)
    std::string proposed_prompt;                // 用户准奏后交给执行器的任务提示词
    std::string disclosure_hint;                // 可选渐进式披露引导
    IdeaTriggerKind trigger_kind = IdeaTriggerKind::SignalEvent;
    IdeaRiskLevel risk_level = IdeaRiskLevel::ReadOnly;
    SignalSensitivity sensitivity = SignalSensitivity::Internal;
    std::vector<std::string> source_signal_ids; // 追溯来源 ContextSignal(上限 8)
    std::string dedupe_key;                     // 防重复打扰键
    IdeaStatus status = IdeaStatus::Pending;
    std::uint64_t revision = 1;                 // 乐观并发 CAS 版本号
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    std::int64_t expires_at_ms = 0;             // 0 = 不过期
    std::int64_t snooze_until_ms = 0;           // 仅 Snoozed 态有意义
    std::string accepted_job_id;                // 关联 AutomationJob 或 Session/Task ID
    std::string decision_reason;
};

// 校验并归一化 IdeaCard(去控制字符、UTF-8 安全截断、来源 ID 去重排序、
// 生成默认 dedupe_key 与确定性 idea_id)。
bool ValidateAndNormalizeIdea(IdeaCard& idea, std::string* error = nullptr);

// 生成面向 IM / Web 通知的结论前置预览文本("前 30% 看懂核心")。
std::string FormatIdeaPreviewCard(const IdeaCard& idea);

class IdeaInboxStore {
public:
    struct OpenResult {
        bool ok = false;
        std::string error;
        std::uint64_t replayed_lines = 0;
        std::uint64_t corrupt_lines = 0;
    };

    enum class MutationStatus {
        Ok,
        Suppressed,        // Propose 命中 dedupe_key,抑制重复打扰
        NotFound,          // idea_id 不存在
        RevisionConflict,  // expected_revision 不匹配(含 0)
        InvalidState,      // 当前状态不允许该转移
        InvalidInput,      // 字段校验失败
        IoError,           // 账本未开/损坏/写盘失败
    };

    struct MutationResult {
        MutationStatus status = MutationStatus::IoError;
        std::string idea_id;
        std::string error;
        std::optional<IdeaCard> card;

        bool ok() const { return status == MutationStatus::Ok; }
    };

    OpenResult Open(const std::filesystem::path& log_path);
    void Close();

    bool is_open() const { return open_; }
    bool broken() const { return broken_; }
    const std::filesystem::path& path() const { return log_path_; }
    std::size_t size() const { return ideas_.size(); }

    // 提出一条新点子卡。若同 dedupe_key 已存在(Pending/Accepted/Dismissed/Snoozed),
    // 返回 Suppressed 防止重复打扰;若此前已 Expired,允许重新提出。
    MutationResult Propose(IdeaCard idea, std::int64_t now_ms);

    // 用户准奏(Pending/Snoozed -> Accepted),绑定目标任务或会话引用。
    MutationResult Accept(std::string_view idea_id,
                          std::uint64_t expected_revision,
                          std::string accepted_job_id,
                          std::int64_t now_ms,
                          std::string reason = {});

    // 用户忽略(Pending/Snoozed -> Dismissed),保留 dedupe_key 抑制再推。
    MutationResult Dismiss(std::string_view idea_id,
                           std::uint64_t expected_revision,
                           std::int64_t now_ms,
                           std::string reason = {});

    // 用户暂缓(Pending/Snoozed -> Snoozed),要求 until_ms > now_ms。
    MutationResult Snooze(std::string_view idea_id,
                          std::uint64_t expected_revision,
                          std::int64_t until_ms,
                          std::int64_t now_ms,
                          std::string reason = {});

    // 将已过期(expires_at_ms > 0 && now_ms >= expires_at_ms)的 Pending/Snoozed
    // 点子标记为 Expired,返回本次过期条数。
    std::size_t ExpireDue(std::int64_t now_ms);

    std::optional<IdeaCard> Find(std::string_view idea_id) const;

    // 返回当前应当展示给用户的点子(Pending + 已到期的 Snoozed,且未过期),
    // 按 updated_at_ms 降序排列。
    std::vector<IdeaCard> ListVisible(std::int64_t now_ms, std::size_t limit = 20) const;

    std::vector<IdeaCard> ListByStatus(IdeaStatus status, std::size_t limit = 50) const;

private:
    bool EnsureWriterOpen();
    bool AppendLinePowerLoss(const std::string& line);
    void ApplyRecord(const std::string& line, std::uint64_t& replayed, std::uint64_t& corrupt);

    std::filesystem::path log_path_;
    std::optional<trajectory::JournalWriter> writer_;
    bool open_ = false;
    bool broken_ = false;
    std::map<std::string, IdeaCard> ideas_;
    std::map<std::string, std::string> dedupe_to_id_;
};

}  // namespace lubancode::gateway
