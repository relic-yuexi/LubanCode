// ContextManager(骨架拆解批四·病六):上下文管理从 Agent 类里拆出的那
// 一只手。Agent 只留身份、皮、历史句柄;这里握着——
//   - 双历史:history_(可持久、可 compact 的真历史)与 request_history_
//     (模型视图,另含每轮动态上下文);
//   - 前缀指纹与 cache epoch(agent/prefix.hpp):追加律逐请求记账;
//   - 无损结构压缩的开关、选项、台账(agent/context_events.hpp)。
//
// 账本规矩全在原主(前缀缓存守恒单、分层压缩单),这里只搬家不改判:
// ReplaceHistory(压缩/重建)显式开新 epoch、清台账;保命索真截了东西先记
// pending_epoch_break_reason,下一份请求的追加律判定用它点名(指纹 diff
// 只能报 old_message_changed,这里的因更准)。
// (T17:可追回 artifact 仓槽位已随 ContextArtifactStore 退役。)

#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "agent/context.hpp"
#include "agent/context_events.hpp"
#include "agent/prefix.hpp"
#include "agent/runtime_profile.hpp"
#include "agent/user_image_store.hpp"
#include "api/types.hpp"

namespace lubancode::agent {

// 历史图片上下文策略与服务端文件引用配置。
struct HistoryImageOptions {
    HistoryImagePolicy policy = HistoryImagePolicy::Recent;
    int recent_turns = kDefaultHistoryImageRecentTurns;
    std::string provider_key;  // 非空时查询 UserImageStore 的 provider 文件 ID 引用
    UserImageStore* image_store = nullptr;  // 空 = DefaultUserImageStore()
};

// 单次 API 请求的图片传输与省略统计(供调试输出、/context 与单测验账)。
struct ImageRequestStats {
    std::size_t cached_images = 0;            // 本地缓存中的唯一图片数
    std::size_t current_attached_images = 0;  // 当前轮用户附上的图片数
    std::size_t transmitted_images = 0;       // 本次请求实际传输的图片数(含 base64 或文件引用)
    std::size_t provider_ref_images = 0;      // 其中通过服务端 file_id/file_uri 复用的图片数
    std::size_t payload_bytes = 0;            // 本次请求实际携带的图片载荷字节数
    std::size_t omitted_history_images = 0;   // 被历史策略省略为文本引用的历史图片数
    std::size_t recovered_history_images = 0; // 因当前轮再次提及而按需恢复的历史图片数
};

// 格式化三行调试统计:
//   Images: X cached / Y attached / Z transmitted
//   Image payload: N KB
//   History images omitted: M
std::string FormatImageDebugStats(const ImageRequestStats& stats);

// 一次请求的工作视图预算(Agent 从运行档案里现折):token 轴口径。
// window_tokens 传有效窗口(0 = 未知,保命索内部落兜底);token_calibration
// 是会话级估算校准系数(loop 每步现取,1.0 = 默认尺)。
struct ContextViewBudget {
    std::size_t window_tokens = 0;
    double token_calibration = 1.0;
    bool preserve_committed_previews = false;
};

// BuildWorkingView 的产物:发上 wire 的那份消息视图 + 这次有没有真丢东西。
struct ContextWorkingView {
    std::vector<api::Message> messages;
    TrimReport trim;  // 有损硬裁的报告(丢轮/截结果),上层须向用户明报
};

class ContextManager {
public:
    // ---- 双历史 -----------------------------------------------------------

    // 可持久、可 compact 的真历史(session/export/compact/记忆抽取都看这本)。
    const std::vector<api::Message>& durable_history() const { return history_; }
    // 模型视图(每轮请求实际拼装的那本,另含动态上下文块)。
    const std::vector<api::Message>& request_history() const { return request_history_; }

    // 一轮用户输入落双账:durable 是真输入,request_view 是带动态上下文的
    // 请求视图版(两本可以差一个尾部 TextBlock)。
    void PushUserTurn(api::Message durable, api::Message request_view);
    // 一条消息原样落双账(assistant 回复、tool_result 批、续跑标记)。
    void PushMessage(api::Message message);
    // 撤回刚推进的末条消息(双账同撤;失败与恢复单 P1-A/FA-01)。
    void PopMessageBack();
    // 轮次边界的来信注入(inbox):按 InjectIncomingMessage 的规矩进双账。
    void InjectIncoming(api::Message incoming);
    // 双账末条各追加一块(步数将尽提醒那类"随 history 留住"的尾部注入)。
    void AppendToLast(const api::ContentBlock& block);
    // mid-turn compact 后把本轮动态上下文补在请求视图末条尾部。
    void AppendToLastRequest(const api::ContentBlock& block);

    // /compact 之后的整本换史:显式开新 cache epoch(history_compacted)、
    // 清上一份请求指纹与结构压缩台账、翻 sticky 视图。
    void ReplaceHistory(std::vector<api::Message> new_history);

    // ---- 工作视图(压缩 + 裁剪 + 历史图片策略 + sticky)---------------------

    void set_structural_compression_enabled(bool enabled) { structural_compression_enabled_ = enabled; }
    void set_structural_options(const StructuralCompressionOptions& options) { structural_options_ = options; }
    const StructuralCompressionOptions& structural_options() const { return structural_options_; }

    void set_history_image_options(HistoryImageOptions options) {
        history_image_options_ = std::move(options);
    }
    const HistoryImageOptions& history_image_options() const { return history_image_options_; }
    const ImageRequestStats& last_image_stats() const { return last_image_stats_; }

    // 最近一次请求的结构压缩账(/context 与诊断用)。
    const StructuralCompressionStats& structural_stats() const { return structural_stats_; }
    // 决策台账只读口(/context 诊断用)。
    const ResultViewMemo& result_view_memo() const { return result_view_memo_; }

    // 拼下一份请求的工作视图:无损结构压缩(首次定形,epoch 内不追改)
    // -> 单条巨肥工具结果的保命索 -> 历史图片保留与按需恢复策略。
    ContextWorkingView BuildWorkingView(const ContextViewBudget& budget);

    std::vector<api::Message> BuildPressureDryRunView() const;

    // ---- 前缀账(agent/prefix.hpp)-----------------------------------------

    // 当前 cache epoch:1 起,每次断前缀 +1。epoch 断不是失败,是给
    // "命中跌了"点名的那根梁。
    int cache_epoch() const { return cache_epoch_; }

    // loop 先知道的断因(hard trim 真丢了东西)先记着;下一份请求入账时
    // 由它点名——指纹 diff 只能报 old_message_changed,这里的因更准。已记
    // 未报期间不覆盖(第一个因优先)。
    void NotePendingEpochBreak(std::string reason) {
        if (pending_epoch_break_reason_.empty()) {
            pending_epoch_break_reason_ = std::move(reason);
        }
    }

    // 一份实际要发的请求入账:与上一份比追加律。断了开新 epoch 并点名
    // 断因——loop 自己知道的因(compact/hard trim)优先,没有就按指纹
    // diff 点名(model/system/tools/旧消息)。返回这份请求的判定,随
    // UsageReport 交出去。
    //
    // wire_dump(问题 9 诊断模式,LUBANCODE_DEBUG_PREFIX 打开时由 loop
    // 拿 backend 序列化好递进来):非空调用时与上一份序列化文本量公共
    // 前缀字节数,记进 account.wire_common_prefix_bytes 并留存这份文本供
    // 下一次比较;传 nullptr(默认,常态)完全不序列化、不存文本,字段
    // 留 -1(不可得),不冒充 0。
    struct PrefixAccount {
        bool append_only = true;
        std::string break_reason;  // 没断是空串
        // 诊断行用的细节(不带正文,只带位置与 hash;见 loop.cpp 的
        // LUBANCODE_DEBUG_PREFIX 输出)。had_previous=false 表示这是本
        // epoch 首份请求,无从比较(天然算追加,不打诊断行)。
        bool had_previous = false;
        std::size_t old_message_changed_at = 0;  // 违反追加律的第一条旧消息下标
        std::size_t appended_messages = 0;       // 尾部新添的消息条数
        std::string system_hash;                 // 指纹 hash 原样(loop 截前 8 位打日志)
        std::string tools_hash;
        // ---- 每请求缓存诊断账(问题 9):本地前缀视角,只留 hash 与长度 ----
        int cache_epoch = 1;  // 记账后的 epoch(断了就是新号)
        // 稳定消息前缀:与上一份请求逐条相等的那段开头消息。没有上一份
        // (首请求)或一条都不共享时 stable_prefix_messages=0、prefix_hash
        // 为空。total_messages 是本次请求的消息总数。
        std::string prefix_hash;             // 稳定前缀的合成指纹(空 = 无稳定前缀)
        std::size_t stable_prefix_messages = 0;
        std::size_t total_messages = 0;
        // wire 序列化公共前缀字节(-1 = 诊断模式没开/backend 不提供)。
        std::int64_t wire_common_prefix_bytes = -1;
    };
    PrefixAccount AccountRequest(const api::Request& request, const std::string* wire_dump = nullptr);

private:
    std::vector<api::Message> history_;          // 可持久、可 compact 的真历史
    std::vector<api::Message> request_history_;  // 模型视图;另含每轮动态上下文
    // 前缀记账:上一份实际发出的请求指纹(没有 = 本 turn 第一份请求,无从
    // 比较,天然算追加)、cache epoch 序号、loop 自己先知道的断因(compact/
    // hard trim,报出后即清)。
    std::optional<PrefixFingerprint> last_prefix_;
    int cache_epoch_ = 1;
    std::string pending_epoch_break_reason_;
    // 诊断模式(LUBANCODE_DEBUG_PREFIX)才留:上一份请求的 wire 序列化
    // 文本,只为量下一次的公共前缀字节。常态度(不开诊断)永远是空,
    // 不为对账常年序列化全份请求、揣着几 MB 文本跑。
    std::string last_wire_dump_;
    // 结构压缩"首次定形"的决策台账(tool_use_id -> 决策),epoch 内跨请求
    // 钉死;ReplaceHistory(开新 epoch)时清空。
    ResultViewMemo result_view_memo_;
    bool structural_compression_enabled_ = true;  // 无损结构压缩(工作视图)
    StructuralCompressionOptions structural_options_{};
    StructuralCompressionStats structural_stats_{};  // 最近一次请求的压缩账(观测用)
    // 保命索截断的钉子账(V3-REAL-01):每枚结果的裁剪形状随首次采用的档位
    // 快照固定,epoch 内普通追加请求不重裁——系数变化追改旧预览正是缓存
    // 前缀持续分叉的病理;窗口真装不下时硬闸重裁并覆写定形(B1-5)。换形状
    // 的正路:ReplaceHistory(正式 context 提交:compact/显式降档)清账。
    TruncationMemo truncation_memo_;
    // 截断通报的已报名单(V3-REAL-02):按结果身份+预览版本去重——
    // id -> 上次通报的形状指纹。同一枚同形状重复采用不重报;同 epoch 新来
    // 的另一枚巨型结果首次截断、已采用结果经硬闸降档换了形状,都必须报,
    // 不许被"报过一次"吞掉。ReplaceHistory 开新 epoch 时一并清空,压缩后
    // 热区里若还留着超线原文,重新通报。
    std::map<std::string, std::string> announced_result_shapes_;
    HistoryImageOptions history_image_options_{};
    ImageRequestStats last_image_stats_{};
    std::map<std::string, std::string> last_image_projection_modes_;

    void ApplyHistoryImagePolicy(std::vector<api::Message>& messages, std::size_t window_tokens,
                                 ImageRequestStats* stats_out,
                                 std::map<std::string, std::string>* committed_modes,
                                 std::string* epoch_break_out) const;
};

}  // namespace lubancode::agent
