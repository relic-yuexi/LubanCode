// 轨迹子代理桥(AR-12 机械拆分:自 trajectory_session.hpp 按桥类边界拆出,
// 类体与合同一字未动)。AgentTool 派工时申请,子 loop 的边界与工具事件落
// 子账;SubagentSpawnFailure 是 SpawnSubagent 的结构化失败(装配层吞
// error() 是子代理空轨迹单第一因查不出的根,失败必须带阶段与稳定码过境)。
// 实现桥与开账装配在 trajectory_session.cpp(TrajectorySessionLedger 的
// 窄工厂),不在此件。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "runtime/trajectory_turn_bridge.hpp"

namespace lubancode::runtime {

// 子代理 v3 mid-turn 压缩请求/结果:经虚接口下沉到 lubancode_runtime 实现,
// 保持 engine -> runtime 零反向静态符号依赖(GCC 单遍链接纪律)。
struct SubagentCompactRequest {
    api::Backend* backend = nullptr;
    std::string model;
    std::string provider;
    std::string wire;
    std::string prompts_dir;
    std::size_t window_tokens = 0;
    std::size_t output_reserve_tokens = 0;
    std::string reason = "pre_send_overflow";
    api::ReasoningConfig reasoning;
};

struct SubagentCompactOutcome {
    bool supported = false;  // false = v2/无 v3 写者,调用方走旧路
    bool applied = false;
    std::vector<api::Message> new_history;
    std::string archive_text;
    std::string terminal_kind;
    std::string reason;
    std::uint64_t tokens_before = 0;
    std::uint64_t tokens_after = 0;
};

// ---------------------------------------------------------------------------
// 子代理轨迹桥:AgentTool 派工时申请,子 loop 的边界与工具事件落子账
// ---------------------------------------------------------------------------

class TrajectorySubagentBridge {
public:
    virtual ~TrajectorySubagentBridge() = default;
    virtual const std::string& run_id() const = 0;
    // 子账自己的会话 id(v3 子卷 sessionId)。v2 子账没有独立 session id,
    // 回落 run_id()(同一父场内逐只唯一)。供子代理请求的 prompt_cache_key
    // 取用:每只子代理一个固定分组,不与主会话或兄弟共用。
    virtual const std::string& session_id() const { return run_id(); }
    virtual TrajectoryTurnBridge& turn_bridge() = 0;
    // v3 子账压缩:开启 allow_closed_step_compaction 压当前单轮的闭合旧步,
    // 提交 compact.applied 后重读链投影返回新 history(账实同步)。v2 桥返回
    // supported=false。
    virtual SubagentCompactOutcome CompactV3(const SubagentCompactRequest& request) {
        (void)request;
        return {};
    }
    // 收口:run terminal + 关柄(§8.3 journal_sha256)。返回子账终态事件
    // 的 event_hash(父账 finished 边界引用它);账已坏给空串,父账如实
    // 标注。
    virtual std::string Finish(bool ok, const std::string& reason) = 0;
};

// ---------------------------------------------------------------------------
// 子代理空轨迹单 P0-A/P0-B:SpawnSubagent 的结构化失败(替代裸字符串——
// 装配层吞 error() 是这次第一因查不出的根,失败必须带阶段与稳定码过境)。
// ---------------------------------------------------------------------------
struct SubagentSpawnFailure {
    // 失败阶段:reserve_stream | recorder_start | run_started。
    std::string stage;
    // 稳定码(trajectory.subagent_stream / trajectory.subagent_recorder /
    // trajectory.subagent_run_started 前缀 + 底层码)。
    std::string error_code;
    // 字段级人话(schema 缺哪个字段、io 细节);不含子 prompt 正文与
    // 敏感绝对路径。
    std::string detail;
    std::string reserved_run_id;  // 已铸出的子 run id(失败前铸了就带上)
    bool retryable = false;      // I/O 类失败可重试;schema/状态机类不可
};

}  // namespace lubancode::runtime
