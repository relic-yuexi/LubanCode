#include "agent/persistent_stop_gate.hpp"

#include <algorithm>
#include <map>
#include <utility>

#include "agent/agent.hpp"
#include "agent/unattended_guard.hpp"

namespace lubancode::agent {

namespace {

constexpr std::int64_t kPersistentMinRemainingWallMs = 60 * 1000;

bool IsWriteMutationTool(const std::string& name) {
    return name == "write_file" || name == "edit_file";
}

bool IsVerificationTool(const std::string& name) {
    return name == "run_command" || name == "lsp" || name == "background_output";
}

std::string BuildOpenTodosNudgePrompt(const std::vector<std::string>& items, bool chinese) {
    std::string text;
    if (chinese) {
        text = "[Persistent 模式同轮续跑,非用户输入] 当前处于 Persistent(持续实施)模式，"
               "待办清单中仍有未收口事项：\n";
        for (const std::string& item : items) {
            text += "  - " + item + "\n";
        }
        text += "请在同一轮内直接继续调用工具完成并验证上述事项，每完成一项及时用 `todo_write` 更新状态；"
                "若确实遇到无法自解的外部硬阻塞或需用户拍板，请调用 `ask_user` 或更新清单并明确说明阻塞原因。";
    } else {
        text = "[Persistent mode in-turn continuation, host-synthetic] Persistent mode is active and "
               "the todo list still has open items:\n";
        for (const std::string& item : items) {
            text += "  - " + item + "\n";
        }
        text += "Continue executing and verifying the remaining items directly in this turn and update "
                "`todo_write` as you finish each item. Only stop if you hit a hard external blocker or "
                "need user input via `ask_user`.";
    }
    return text;
}

std::string BuildUnverifiedWritesNudgePrompt(bool chinese) {
    if (chinese) {
        return "[Persistent 模式同轮自验提醒,非用户输入] 本轮已修改文件，但尚未运行任何验证动作。"
               "请在收口前执行编译、测试或必要的诊断核验（若验证失败请直接修复）；"
               "若本次改动确无需命令验证或环境不支持验证，请简明说明后结束本轮。";
    }
    return "[Persistent mode in-turn verification reminder, host-synthetic] Files were modified in this "
           "turn without a subsequent verification step. Run build/tests/diagnostics to verify your changes "
           "(and fix any failures) before finishing, or briefly state why verification is not applicable.";
}

}  // namespace

bool HasUnverifiedWritesInSlice(const std::vector<api::Message>& history,
                                std::size_t turn_start_index) {
    bool pending_unverified_write = false;
    const std::size_t start = (std::min)(turn_start_index, history.size());
    std::map<std::string, std::string> tool_name_by_id;
    for (std::size_t i = start; i < history.size(); ++i) {
        const api::Message& msg = history[i];
        for (const auto& block : msg.content) {
            if (const auto* use = std::get_if<api::ToolUseBlock>(&block)) {
                if (!use->id.empty()) {
                    tool_name_by_id[use->id] = use->name;
                }
            } else if (const auto* res = std::get_if<api::ToolResultBlock>(&block)) {
                if (res->is_error) {
                    continue;  // 报错未生效的写盘不算"已改待验";失败的验证命令也不算"已验过"?
                }
                const auto it = tool_name_by_id.find(res->tool_use_id);
                if (it == tool_name_by_id.end()) {
                    continue;
                }
                if (IsWriteMutationTool(it->second)) {
                    pending_unverified_write = true;
                } else if (IsVerificationTool(it->second)) {
                    pending_unverified_write = false;
                }
            }
        }
        // 即使验证命令返回非零退出码(is_error=true,比如单测跑红了),只要跑过验证就不再算
        // "写了连测都没跑";修复与否由模型看到报错结果自己处理。故二次扫验证命令不限 is_error:
        for (const auto& block : msg.content) {
            if (const auto* res = std::get_if<api::ToolResultBlock>(&block)) {
                const auto it = tool_name_by_id.find(res->tool_use_id);
                if (it != tool_name_by_id.end() && IsVerificationTool(it->second)) {
                    pending_unverified_write = false;
                }
            }
        }
    }
    return pending_unverified_write;
}

RoundToolSummary SummarizeRoundTools(const std::vector<api::Message>& history,
                                     std::size_t round_start_index) {
    RoundToolSummary summary;
    const std::size_t start = (std::min)(round_start_index, history.size());
    for (std::size_t i = start; i < history.size(); ++i) {
        const api::Message& msg = history[i];
        if (msg.role != api::Role::Assistant) {
            continue;
        }
        for (const auto& block : msg.content) {
            if (const auto* use = std::get_if<api::ToolUseBlock>(&block)) {
                ++summary.tool_calls;
                if (use->name == "ask_user") {
                    summary.asked_user = true;
                }
            }
        }
    }
    return summary;
}

std::vector<std::string> CollectOpenTodoSummaries(const tools::TodoListState& state,
                                                  std::size_t max_items) {
    std::vector<std::string> out;
    // 先列 in_progress,再列 pending,让模型紧盯手头半截活。
    for (const tools::TodoStatus target :
         {tools::TodoStatus::InProgress, tools::TodoStatus::Pending}) {
        for (const tools::TodoItem& item : state.items) {
            if (item.status != target) {
                continue;
            }
            if (out.size() >= max_items) {
                return out;
            }
            const std::string tag =
                target == tools::TodoStatus::InProgress ? "[in_progress] " : "[pending] ";
            out.push_back(tag + (item.content.empty() ? std::string("(未命名待办)") : item.content));
        }
    }
    return out;
}

PersistentGateVerdict EvaluatePersistentStopGate(const PersistentTurnFacts& facts) {
    PersistentGateVerdict verdict;
    if (facts.cancelled || facts.budget_exhausted ||
        (facts.remaining_wall_ms.has_value() &&
         *facts.remaining_wall_ms < kPersistentMinRemainingWallMs)) {
        verdict.reason = PersistentGateReason::StopCancelledOrBudget;
        return verdict;
    }
    if (facts.asked_user_in_last_round) {
        verdict.reason = PersistentGateReason::StopAskedUser;
        return verdict;
    }
    const int effective_cap = std::clamp(facts.max_nudges, kMinPersistentNudgesPerTurn,
                                         kMaxPersistentNudgesPerTurn);
    if (facts.nudges_used >= effective_cap) {
        verdict.reason = PersistentGateReason::StopMaxNudgesReached;
        return verdict;
    }
    if (facts.last_round_was_persistent_nudge && facts.tool_calls_in_last_round == 0) {
        verdict.reason = PersistentGateReason::StopNoToolProgressAfterNudge;
        return verdict;
    }
    if (!facts.open_todo_summaries.empty()) {
        verdict.should_continue = true;
        verdict.reason = PersistentGateReason::ContinueOpenTodos;
        verdict.nudge_prompt =
            BuildOpenTodosNudgePrompt(facts.open_todo_summaries, facts.chinese);
        return verdict;
    }
    if (facts.unverified_writes_in_turn && !facts.verify_nudge_already_sent) {
        verdict.should_continue = true;
        verdict.reason = PersistentGateReason::ContinueUnverifiedWrites;
        verdict.nudge_prompt = BuildUnverifiedWritesNudgePrompt(facts.chinese);
        return verdict;
    }
    verdict.reason = PersistentGateReason::StopCleanComplete;
    return verdict;
}

bool HasHumanSteerInSlice(const std::vector<api::Message>& history,
                          std::size_t round_start_index) {
    const std::size_t start = (std::min)(round_start_index, history.size());
    for (std::size_t i = start; i < history.size(); ++i) {
        const api::Message& msg = history[i];
        if (msg.role != api::Role::User) {
            continue;
        }
        for (const auto& block : msg.content) {
            if (const auto* text = std::get_if<api::TextBlock>(&block)) {
                if (text->text.rfind("[用户排队消息]", 0) == 0 ||
                    text->text.rfind("[Queued user message]", 0) == 0) {
                    return true;
                }
            }
        }
    }
    return false;
}

ContinuationSource BuildPersistentContinuationSource(PersistentGateOptions options) {
    struct State {
        int nudges_used = 0;
        bool last_round_was_nudge = false;
        bool verify_nudge_sent = false;
        std::size_t last_round_history_start = 0;
    };
    auto state = std::make_shared<State>();
    state->last_round_history_start = options.history_turn_start;

    return [options = std::move(options), state]() -> std::optional<ContinuationBatch> {
        const std::size_t current_history_size =
            options.agent != nullptr ? options.agent->history().size() : 0;

        if (options.primary_continuation) {
            if (auto primary = options.primary_continuation(); primary.has_value()) {
                // 外部续投源接管了下一轮(如用户 Steer 增量):清零"上一轮是催续"的空转标记。
                state->last_round_was_nudge = false;
                state->last_round_history_start = current_history_size;
                return primary;
            }
        }
        if (options.yield_to_external && options.yield_to_external()) {
            return std::nullopt;
        }
        if (options.agent == nullptr) {
            return std::nullopt;
        }

        const auto& history = options.agent->history();
        // §八 场景 3:上一小轮内若有真人 Steer 消息在工具边界注入过,用户刚给了新指令,
        // 清零催续计数与空转标记,预算重新起算。
        // 注意:当上一轮由本守门器注入过一条催续 user 消息时,那条消息本身在
        // last_round_history_start 处;因此扫整个本小轮区间即可识别工具边界的[用户排队消息]。
        if (HasHumanSteerInSlice(history, state->last_round_history_start)) {
            state->nudges_used = 0;
            state->last_round_was_nudge = false;
        }

        const RoundToolSummary round_tools =
            SummarizeRoundTools(history, state->last_round_history_start);

        PersistentTurnFacts facts;
        if (options.wall_budget != nullptr) {
            facts.remaining_wall_ms = options.wall_budget->RemainingMs();
        }
        facts.asked_user_in_last_round = round_tools.asked_user;
        facts.tool_calls_in_last_round = round_tools.tool_calls;
        facts.last_round_was_persistent_nudge = state->last_round_was_nudge;
        facts.nudges_used = state->nudges_used;
        facts.max_nudges = options.max_nudges;
        facts.verify_nudge_already_sent = state->verify_nudge_sent;
        facts.unverified_writes_in_turn =
            HasUnverifiedWritesInSlice(history, options.history_turn_start);
        if (options.todo_state != nullptr) {
            facts.open_todo_summaries = CollectOpenTodoSummaries(*options.todo_state);
        }
        facts.chinese = options.chinese;

        const PersistentGateVerdict verdict = EvaluatePersistentStopGate(facts);
        if (!verdict.should_continue) {
            return std::nullopt;
        }

        const bool was_verify =
            verdict.reason == PersistentGateReason::ContinueUnverifiedWrites;
        const std::size_t prev_round_start = state->last_round_history_start;
        const bool prev_was_nudge = state->last_round_was_nudge;
        ++state->nudges_used;
        state->last_round_was_nudge = true;
        if (was_verify) {
            state->verify_nudge_sent = true;
        }
        state->last_round_history_start = current_history_size;

        if (options.on_nudge) {
            options.on_nudge(state->nudges_used, verdict.reason, verdict.nudge_prompt);
        }

        ContinuationBatch batch;
        batch.input = verdict.nudge_prompt;
        batch.restore = [state, was_verify, prev_round_start, prev_was_nudge]() {
            if (state->nudges_used > 0) {
                --state->nudges_used;
            }
            if (was_verify) {
                state->verify_nudge_sent = false;
            }
            state->last_round_history_start = prev_round_start;
            state->last_round_was_nudge = prev_was_nudge;
        };
        return batch;
    };
}

}  // namespace lubancode::agent
