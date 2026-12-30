// Persistent 模式同轮防早停守门器(Persistent/Btw/Fork 设计单 §三)。
//
// 定位:"这一轮先别停"——住在 TurnHarness::DriveTurn 的续投循环内(此时
// TurnInputListener、ESC 取消链、SteeringQueue 与墙钟看门狗全部在线,仍属
// 同一枚 canonical turn-N)。
//
// 七条判定铁律(纯函数 EvaluatePersistentStopGate,零 IO 可单测):
//   1. 取消/预算耗尽/墙钟临近(<60s) -> 立即放行停轮;
//   2. 末轮调用过 ask_user 或用户显式拒绝审批 -> 立即放行停轮;
//   3. 同轮催续次数已达 max_nudges_per_turn(默认 4,范围 1..10) -> 放行停轮;
//   4. 零进展即时熔断:上一轮刚催续过,而紧随其后的这一轮 0 工具调用直接
//      end_turn -> 立即放行停轮(绝不与模型二次斗嘴);
//   5. todo_write 清单仍有 in_progress / pending 项 -> 拦截续跑;
//   6. 本轮(自 history_turn_start 起)有写文件动作且其后未跑过验证工具
//      (run_command / lsp),且本轮尚未因"写后未验"催过 -> 拦截续跑一次;
//   7. 其余情形(如普通问答或已全部验完收账) -> 放行停轮(零额外请求)。
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "agent/turn_harness.hpp"
#include "api/types.hpp"
#include "tools/todo_tool.hpp"

namespace lubancode::agent {

class Agent;
class WallClockBudget;

inline constexpr int kDefaultMaxPersistentNudgesPerTurn = 4;
inline constexpr int kMinPersistentNudgesPerTurn = 1;
inline constexpr int kMaxPersistentNudgesPerTurn = 10;

enum class PersistentGateReason {
    StopCancelledOrBudget,
    StopAskedUser,
    StopMaxNudgesReached,
    StopNoToolProgressAfterNudge,
    ContinueOpenTodos,
    ContinueUnverifiedWrites,
    StopCleanComplete,
};

struct PersistentTurnFacts {
    bool cancelled = false;
    bool budget_exhausted = false;
    std::optional<std::int64_t> remaining_wall_ms;
    bool asked_user_in_last_round = false;
    std::size_t tool_calls_in_last_round = 0;
    bool last_round_was_persistent_nudge = false;
    int nudges_used = 0;
    int max_nudges = kDefaultMaxPersistentNudgesPerTurn;
    bool verify_nudge_already_sent = false;
    bool unverified_writes_in_turn = false;
    std::vector<std::string> open_todo_summaries;
    bool chinese = true;
};

struct PersistentGateVerdict {
    bool should_continue = false;
    PersistentGateReason reason = PersistentGateReason::StopCleanComplete;
    std::string nudge_prompt;  // should_continue==true 时非空,带[Persistent...]宿主合成前缀
};

// 纯函数:扫 history[turn_start_index..] 统计本轮是否有写文件动作后尚未跑过验证动作。
bool HasUnverifiedWritesInSlice(const std::vector<api::Message>& history,
                                std::size_t turn_start_index);

// 纯函数:统计 history[round_start_index..] 这一小轮内的工具调用数及是否调过 ask_user。
struct RoundToolSummary {
    std::size_t tool_calls = 0;
    bool asked_user = false;
};
RoundToolSummary SummarizeRoundTools(const std::vector<api::Message>& history,
                                     std::size_t round_start_index);

// 纯函数:检测 history[round_start_index..] 是否注入过真人排队消息(Steer),
// 若有则本轮催续计数重起算(§八 场景 3)。
bool HasHumanSteerInSlice(const std::vector<api::Message>& history,
                          std::size_t round_start_index);

// 纯函数:收集 TodoListState 中未完成(in_progress 优先,其次 pending)的条目短摘要。
std::vector<std::string> CollectOpenTodoSummaries(const tools::TodoListState& state,
                                                  std::size_t max_items = 6);

// 纯函数守门裁决。
PersistentGateVerdict EvaluatePersistentStopGate(const PersistentTurnFacts& facts);

// 组装进 DriveOptions::continuation 的 Persistent 续投源配置。
struct PersistentGateOptions {
    const Agent* agent = nullptr;
    std::shared_ptr<tools::TodoListState> todo_state;
    const WallClockBudget* wall_budget = nullptr;
    std::size_t history_turn_start = 0;
    int max_nudges = kDefaultMaxPersistentNudgesPerTurn;
    bool chinese = true;
    // 可选外部优先续投源(若已存在 one-shot verify 等续投源则先问它)。
    ContinuationSource primary_continuation;
    // 可选外部短路谓词(例如主会话 SteeringQueue 已有用户排队项或 ESC 立即送置位时让路)。
    std::function<bool()> yield_to_external;
    // 每次触发同轮续跑时的回执通知(打印轻量状态提示/落 V3 SessionRuntime 消息账)。
    std::function<void(int nudge_index, PersistentGateReason reason, const std::string& prompt)> on_nudge;
};

ContinuationSource BuildPersistentContinuationSource(PersistentGateOptions options);

}  // namespace lubancode::agent
