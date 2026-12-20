// /goal 命令处理器实现(纯排版与 gate;状态机调用在 interactive_session)。

#include "app/commands/goal_commands.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <utility>

#include <nlohmann/json.hpp>

#include "api/usage_totals.hpp"
#include "app/hook_runtime.hpp"
#include "cli/console_input.hpp"
#include "cli/i18n.hpp"
#include "cli/slash_commands.hpp"
#include "cli/terminal_frame.hpp"  // frame::*(TUI 排版批 4:/goal 渲染段)
#include "cli/terminal_port.hpp"
#include "cli/theme.hpp"
#include "hooks/dispatcher.hpp"
#include "hooks/hash.hpp"
#include "platform/console.hpp"  // GetScreenInfo:/goal 的框宽同一把尺
#include "platform/paths.hpp"
#include "tools/agent_tool.hpp"

#include <cstdlib>
#include <vector>

#include "platform/paths.hpp"

namespace lubancode::app {

bool GoalsDisabledByEnv() {
    const auto value = lubancode::platform::GetEnvVar("LUBANCODE_DISABLE_GOALS");
    if (!value.has_value() || value->empty()) return false;
    return *value == "1" || *value == "true" || *value == "TRUE" || *value == "yes";
}

lubancode::runtime::goal::GoalCoordinator::Options GoalOptionsFromConfig(
    bool features_goals, const lubancode::config::GoalsConfig& goals) {
    lubancode::runtime::goal::GoalCoordinator::Options options;
    // env 总闸只关功能不改存档;features.goals 是正门。
    options.goals_enabled = features_goals && !GoalsDisabledByEnv();
    options.default_max_elapsed_ms = goals.max_elapsed_ms;
    options.default_max_iterations = goals.max_iterations;
    options.default_max_no_progress_iterations = goals.max_no_progress_iterations;
    options.default_max_same_blocker_iterations = goals.max_same_blocker_iterations;
    options.default_max_consecutive_provider_failures = goals.max_consecutive_provider_failures;
    return options;
}

// 错误码 → 一句人话(稳定码原样带出,人话只做引导)。
std::string DescribeGoalErrorCode(const std::string& code, const std::string& message) {
    if (code == lubancode::runtime::goal::kErrGoalAlreadyActive) {
        return "已有一只活动目标。要改用 /goal edit,不用了 /goal clear;两只并行请另开会话。";
    }
    if (code == lubancode::runtime::goal::kErrGoalTerminal) {
        return "目标已收账(" + message + ");Achieved 后要再跑,新建一只目标。";
    }
    if (code == lubancode::runtime::goal::kErrGoalRevisionConflict) {
        return "目标已被改过(revision 冲突):重看 /goal status 再操作。";
    }
    if (code == lubancode::runtime::goal::kErrGoalBusy) {
        return "目标正在跑;这个命令等安全边界再生效(先 /goal pause)。";
    }
    if (code == lubancode::runtime::goal::kErrGoalBudgetExhausted) {
        return "预算已尽(" + message + ")";
    }
    if (code == lubancode::runtime::goal::kErrGoalObjectiveEmpty) {
        return "objective 不能为空。写清做什么、拿什么验、何时停。";
    }
    if (code == lubancode::runtime::goal::kErrGoalObjectiveTooLong) {
        return "objective 超过 4000 字符上限。长说明写进文件(如 docs/goal.md),目标里引用它。";
    }
    if (code == lubancode::runtime::goal::kErrGoalInvalidTransition) {
        return "状态转换不合法(查 /goal status 的当前态;terminal 不复活)。";
    }
    if (code == lubancode::runtime::goal::kErrGoalCandidateInvalid) {
        return "候选不合合同(" + message + ");快照没动,查齐字段再来。";
    }
    if (code == lubancode::runtime::goal::kErrGoalProjectionGap) {
        return "goal 账有缺口(" + message + ");按 §4.55 不猜,自动续排停,查档或 /goal clear 重立。";
    }
    if (code == lubancode::runtime::goal::kErrGoalIntentAlreadyClaimed) {
        return "工作项已被别的写者认领(" + message + ");恢复核验归下一批,不盲重放。";
    }
    if (code == lubancode::runtime::goal::kErrGoalIntentConflict) {
        return "意图提交冲突(" + message + ")。";
    }
    if (code == lubancode::runtime::goal::kErrGoalNotWaiting) {
        return "不在等待态(" + message + ");迟到交付只留审计,不拉起新轮。";
    }
    if (code == lubancode::runtime::goal::kErrGoalBudgetNotRaised) {
        return "预算已尽,resume 须显式加预算:" + message;
    }
    if (code == lubancode::runtime::goal::kErrGoalReservationRejected) {
        return "预算预留被拒(" + message + ");并发子任务共用余额,不是各花整份。";
    }
    return message.empty() ? code : message;
}

namespace {

// 状态中文名(排版用;机器判断仍认稳定字符串)。
std::string GoalStateLabel(const std::string& state) {
    if (state == "preparing") return "拟合同";
    if (state == "active") return "待续轮";
    if (state == "running") return "执行中";
    if (state == "evaluating") return "验收中";
    if (state == "pausing") return "暂停中(等安全边界)";
    if (state == "paused") return "已暂停";
    if (state == "awaiting_approval") return "等审批";
    if (state == "awaiting_user") return "等用户";
    if (state == "blocked") return "受阻";
    if (state == "achieved") return "已达标";
    if (state == "budget_exhausted") return "预算尽";
    if (state == "suspended_by_policy") return "策略挂起";
    if (state == "failed") return "失败";
    if (state == "cleared") return "已清除";
    return state;
}

}  // namespace

GoalCommandOutcome FormatGoalStatus(const lubancode::runtime::goal::GoalCoordinator& coordinator,
                                    std::int64_t now_ms) {
    GoalCommandOutcome out;
    const nlohmann::json status = coordinator.Status(now_ms);
    out.payload = status;
    if (!status.value("has_goal", false)) {
        out.ok = true;
        out.lines.push_back(status.value("goals_enabled", false)
                                ? "当前会话没有目标。用 /goal <objective> 立一只(写明终点与验证法)。"
                                : "当前会话没有目标;goals 功能未开启(features.goals = true 才可用)。");
        return out;
    }
    const nlohmann::json& goal = status.at("goal");
    const std::string id = goal.value("id", std::string());
    const std::string state = status.value("state_label", std::string());
    const int revision = goal.value("revision", 1);
    const int iteration = goal.at("counters").value("iterations_started", 0);

    out.ok = true;
    std::string head = id + " · " + GoalStateLabel(state) + " · r" + std::to_string(revision);
    if (iteration > 0) head += " · iter " + std::to_string(iteration);
    out.lines.push_back(head);

    const std::string objective = goal.value("objective", std::string());
    if (objective.size() > 80) {
        out.lines.push_back("目标: " + objective.substr(0, 80) + "…");
    } else {
        out.lines.push_back("目标: " + objective);
    }
    const nlohmann::json& checkpoint = goal.at("checkpoint");
    if (checkpoint.value("summary", std::string()).empty()) {
        out.lines.push_back("当前: (还没有检查点)");
    } else {
        out.lines.push_back("当前: " + checkpoint.value("summary", std::string()));
        const std::string next = checkpoint.value("next_action", std::string());
        if (!next.empty()) out.lines.push_back("下一步: " + next);
    }
    if (status.contains("last_decision")) {
        out.lines.push_back("判定: " + status.value("last_decision", std::string()));
    }
    const int no_progress = status.value("no_progress_streak", 0);
    const int same_blocker = status.value("same_blocker_streak", 0);
    out.lines.push_back("防空转: 无进展连击 " + std::to_string(no_progress) +
                        " · 同 blocker 连击 " + std::to_string(same_blocker));
    if (status.contains("spent")) {
        const nlohmann::json& spent = status.at("spent");
        std::string line = "预算: iter " + std::to_string(spent.value("iterations", 0));
        if (spent.contains("iterations_limit")) {
            line += "/" + std::to_string(spent.value("iterations_limit", 0));
        }
        if (spent.contains("elapsed_ms")) {
            const std::int64_t secs = spent.value("elapsed_ms", std::int64_t{0}) / 1000;
            line += " · 用时 " + std::to_string(secs / 60) + "m" + std::to_string(secs % 60) + "s";
        }
        if (spent.contains("usage")) {
            const nlohmann::json& usage = spent.at("usage");
            if (usage.value("usage_reported", false)) {
                const auto total = usage.value("tokens_overflow", false)
                                       ? std::nullopt
                                       : api::usage_observation::CheckedAdd(
                                             usage.value("input_tokens", std::int64_t{0}),
                                             usage.value("output_tokens", std::int64_t{0}));
                if (total) {
                    line += " · token " + std::to_string(*total) + " reported";
                } else {
                    line += " · token 未知（溢出）";
                }
            } else {
                line += " · token 未报告";
            }
        }
        out.lines.push_back(line);
    }
    if (status.value("pause_requested", false)) {
        out.lines.push_back("(pause 已请求,正在跑的轮在下一安全边界收口)");
    }
    return out;
}

std::vector<std::string> BuildGoalClearConfirmLines(const lubancode::runtime::goal::GoalTask& task) {
    std::vector<std::string> lines;
    lines.push_back("将要清除目标 " + task.id + "(r" + std::to_string(task.revision) + ")");
    std::string preview = task.objective;
    if (preview.size() > 60) preview = preview.substr(0, 60) + "…";
    lines.push_back("目标: " + preview);
    lines.push_back("已跑 " + std::to_string(task.counters.iterations_started) + " 轮;审计账保留在会话存档。");
    lines.push_back("clear 不撤销已改过的文件;要回滚请用 git/undo 工具。");
    lines.push_back("确认清除? (y/N)");
    return lines;
}

// ---- v3 路线(轨迹 v3 §4.67 G1)---------------------------------------------

namespace {

// lifecycle 中文名(§4.67.3 十一态;排版用,机器判断仍认稳定串)。
std::string GoalLifecycleLabel(const std::string& lifecycle) {
    if (lifecycle == "preparing") return "拟合同";
    if (lifecycle == "active") return "活动中";
    if (lifecycle == "waiting") return "等后台";
    if (lifecycle == "paused") return "已暂停";
    if (lifecycle == "awaiting_user") return "等用户";
    if (lifecycle == "blocked") return "受阻";
    if (lifecycle == "budget_exhausted") return "预算尽";
    if (lifecycle == "suspended_by_policy") return "策略挂起";
    if (lifecycle == "achieved") return "已达标";
    if (lifecycle == "cleared") return "已清除";
    if (lifecycle == "failed") return "失败";
    return lifecycle;
}

std::string GoalPhaseLabel(const std::string& phase) {
    if (phase == "idle") return "闲";
    if (phase == "queued") return "已排队";
    if (phase == "running") return "执行中";
    if (phase == "evaluating") return "验收中";
    return phase;
}

}  // namespace

// ---- 跨壳统一状态投影(§4.67 G3):三处同一折法 ------------------------------

std::string GoalV3LifecycleCode(lubancode::runtime::goal::GoalLifecycle lifecycle,
                                lubancode::runtime::goal::GoalPhase phase) {
    namespace goalns = lubancode::runtime::goal;
    using L = goalns::GoalLifecycle;
    switch (lifecycle) {
        case L::Preparing:
        case L::Active:
            return phase == goalns::GoalPhase::Evaluating ? "eval" : "run";
        case L::Waiting:
            return "wait";
        case L::Paused:
        case L::AwaitingUser:
        case L::SuspendedByPolicy:
            return "pause";
        case L::Blocked:
            return "blocked";
        case L::Achieved:
            return "done";
        case L::BudgetExhausted:
            return "budget";
        case L::Failed:
        case L::Cleared:
            return "x";
    }
    return "x";
}

std::string BuildGoalV3HeadLine(const lubancode::runtime::goal::GoalStateSnapshot& snapshot) {
    namespace goalns = lubancode::runtime::goal;
    std::string line = snapshot.goal_id + " · " +
                       GoalV3LifecycleCode(snapshot.lifecycle, snapshot.phase) + " · r" +
                       std::to_string(snapshot.state_revision) + " c" +
                       std::to_string(snapshot.contract_revision);
    if (snapshot.counters.iterations_started > 0) {
        line += " · iter " + std::to_string(snapshot.counters.iterations_started);
    }
    return line;
}

namespace {

std::string PreviewText(const std::string& text, std::size_t max) {
    return text.size() > max ? text.substr(0, max) + "…" : text;
}

}  // namespace

GoalCommandOutcome FormatGoalV3Status(
    const lubancode::runtime::goal::GoalLineageProjection& lineage) {
    namespace goalns = lubancode::runtime::goal;
    GoalCommandOutcome out;
    const goalns::GoalProjection& projection = lineage.projection;
    if (!lineage.found || projection.gap == goalns::GoalProjectionGap::NoGoal) {
        out.ok = true;
        out.lines.push_back("当前会话没有目标。用 /goal <objective> 立一只(写明终点与验证法)。");
        if (!lineage.detail.empty()) {
            out.lines.push_back("(来源链: " + lineage.detail + ")");
        }
        return out;
    }
    if (projection.gap != goalns::GoalProjectionGap::None) {
        // 缺口如实报(§4.55 状态损坏):七档各带码与人话,不猜、不自动续排。
        out.ok = false;
        out.error_code = goalns::kErrGoalProjectionGap;
        out.lines.push_back("goal 状态缺口[" + goalns::ToString(projection.gap) + "]: " +
                            projection.gap_detail);
        out.lines.push_back("按 §4.55 不从摘要猜目标;自动续排停,可查档修复或 /goal clear 重立。");
        out.payload["gap"] = goalns::ToString(projection.gap);
        out.payload["gapDetail"] = projection.gap_detail;
        return out;
    }
    const goalns::GoalStateSnapshot& snapshot = projection.snapshot;
    out.ok = true;
    // 首行 = 跨壳统一投影(§4.67 G3):状态栏/resume 通知与此同一只
    // BuildGoalV3HeadLine;中文态名补在第二段(人话,机器认短码)。
    std::string head = BuildGoalV3HeadLine(snapshot);
    head += " · " + GoalLifecycleLabel(goalns::ToString(snapshot.lifecycle)) + "·" +
            GoalPhaseLabel(goalns::ToString(snapshot.phase));
    out.lines.push_back(head);
    if (projection.session_id != snapshot.session_id) {
        out.lines.push_back("(head 在来源卷 " + projection.session_id + ";本卷接管中)");
    }
    if (!snapshot.parent_goal_id.empty()) {
        out.lines.push_back("(fork 自 " + snapshot.parent_goal_id + ";费用/预算独立累计)");
    }
    out.lines.push_back("目标: " + PreviewText(snapshot.objective, 80));
    if (!snapshot.stop_reason.empty()) {
        out.lines.push_back("停因: " + snapshot.stop_reason);
    }
    if (snapshot.stop_requested) {
        out.lines.push_back("(停止意图在账:Esc/pause 先行,显式 resume 后才续排)");
    }
    if (!snapshot.blocker_key.empty()) {
        out.lines.push_back("受阻键: " + snapshot.blocker_key);
    }
    if (!snapshot.pending_question.empty()) {
        out.lines.push_back("待答: " + snapshot.pending_question);
    }
    if (snapshot.iteration_id.has_value() && !snapshot.iteration_id->empty()) {
        out.lines.push_back("当前轮: " + *snapshot.iteration_id);
    }
    // 待续工作项(§4.67.4 恢复补投影的读面):
    const goalns::GoalWorkView work = goalns::EvaluateGoalWork(snapshot, /*writer_epoch=*/"");
    if (work.has_intent) {
        std::string line = "待续: " + work.intent.work_item_id;
        if (work.intent.claimed) {
            line += "(已认领,写者 " + work.intent.writer_epoch + ")";
        } else if (work.claimable) {
            line += "(未认领,泵在安全边界取走)";
        } else {
            line += "(" + work.reason + ")";
        }
        out.lines.push_back(line);
    }
    // 后台等待与巡检(§4.67.7 G3):等待只盖相关 taskRefs;巡检次数入
    // 快照,重启不归零;到上限停排但真实完成仍可唤醒。
    if (snapshot.lifecycle == goalns::GoalLifecycle::Waiting) {
        std::string line = "等待: " + std::to_string(snapshot.wait_task_refs.size()) + " 项后台任务";
        for (const auto& ref : snapshot.wait_task_refs) {
            line += " " + ref;
        }
        if (snapshot.wait_plan.next_due_ms > 0) {
            line += ";巡检 " + std::to_string(snapshot.wait_plan.polls_done) + "/" +
                    std::to_string(snapshot.wait_plan.max_polls);
        } else {
            line += ";巡检到上限,等真实完成通知";
        }
        out.lines.push_back(line);
    }
    std::string progress = "防空转: 无进展连击 " + std::to_string(snapshot.counters.no_progress_streak) +
                           " · 同 blocker 连击 " +
                           std::to_string(snapshot.counters.same_blocker_streak);
    out.lines.push_back(progress);
    {
        std::string line = "预算: iter " + std::to_string(snapshot.usage.request_count) + " 请求";
        if (snapshot.budget.max_iterations.has_value()) {
            line += "/" + std::to_string(*snapshot.budget.max_iterations) + " 轮上限";
        }
        if (snapshot.usage.usage_reported) {
            const auto total = snapshot.usage.tokens_overflow
                                   ? std::nullopt
                                   : api::usage_observation::CheckedAdd(snapshot.usage.input_tokens,
                                                                        snapshot.usage.output_tokens);
            if (total) {
                line += " · token " + std::to_string(*total) + " reported";
            } else {
                line += " · token 未知（溢出）";
            }
        } else {
            line += " · token 未报告";
        }
        if (snapshot.budget.max_elapsed_ms.has_value()) {
            const std::int64_t secs = snapshot.active_elapsed_ms / 1000;
            line += " · active " + std::to_string(secs / 60) + "m" + std::to_string(secs % 60) +
                    "s/" + std::to_string(*snapshot.budget.max_elapsed_ms / 60000) + "m";
        }
        out.lines.push_back(line);
    }
    out.payload = snapshot.ToJson();
    out.payload["appliedEventId"] = projection.applied_event_id;
    return out;
}

std::vector<std::string> BuildGoalV3ClearConfirmLines(
    const lubancode::runtime::goal::GoalStateSnapshot& snapshot) {
    std::vector<std::string> lines;
    lines.push_back("将要清除目标 " + snapshot.goal_id + "(r" +
                    std::to_string(snapshot.state_revision) + " c" +
                    std::to_string(snapshot.contract_revision) + ")");
    lines.push_back("目标: " + PreviewText(snapshot.objective, 60));
    lines.push_back("已跑 " + std::to_string(snapshot.counters.iterations_started) +
                    " 轮;快照与 applied 审计账保留在会话存档。");
    lines.push_back("clear 不撤销已改过的文件;要回滚请用 git/undo 工具。");
    lines.push_back("确认清除? (y/N)");
    return lines;
}

// ---- /goal 会话接线(终端接线收尾单自大类搬出;原文随行,输出走 TerminalPort) ----

namespace {

namespace frame = lubancode::cli::frame;

// TUI 排版批 4(/goal 全族)的公共小件。渲染段只调 cli::frame::* 三助手
//(约定见 docs/development/tui_style.md)。本文件文案是硬编码中文(不走
// i18n 表),"不新增文案"按批 2 裁量读作:既有句子原样进 frame,一字不添
// 不改;句内冒号按 SentenceField 拆两列(批 1 裁量)。

int GoalFrameWidth() {
    if (const auto info = lubancode::platform::GetScreenInfo()) {
        return info->width;
    }
    return 0;
}

void EmitFrameLines(const std::vector<std::string>& lines) {
    for (const std::string& line : lines) {
        lubancode::cli::TermOut() << line << "\n";
    }
}

std::string TrimAscii(std::string value) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), not_space));
    value.erase(std::find_if(value.rbegin(), value.rend(), not_space).base(), value.end());
    return value;
}

frame::Field SentenceField(const std::string& sentence,
                           frame::FieldAccent accent = frame::FieldAccent::None) {
    const std::size_t colon = sentence.find(':');
    if (colon == std::string::npos) {
        return frame::Field{"", sentence, accent};
    }
    return frame::Field{TrimAscii(sentence.substr(0, colon)), TrimAscii(sentence.substr(colon + 1)),
                        accent};
}

// 一组"既有人话行"进键值对框:首行作 frame 标题(状态头/确认头),其余按
// 句内冒号拆两列。状态读面(FormatGoalStatus/FormatGoalV3Status 的 lines)
// 与 clear 二次确认共用这一只。
void PrintGoalHeadedLines(const lubancode::cli::Theme& theme, const std::vector<std::string>& lines) {
    if (lines.empty()) {
        return;
    }
    if (lines.size() == 1) {
        std::vector<frame::Field> fields{SentenceField(lines[0])};
        EmitFrameLines(frame::RenderKeyValues({}, fields, theme, frame::Light(), GoalFrameWidth()));
        return;
    }
    std::vector<frame::Field> fields;
    for (std::size_t i = 1; i < lines.size(); ++i) {
        fields.push_back(SentenceField(lines[i]));
    }
    EmitFrameLines(
        frame::RenderKeyValues(lines.front(), fields, theme, frame::Light(), GoalFrameWidth()));
}

// 反馈/错误通知:全部行进键值对框(无标题;错误/Error 走 error 语义色)。
void PrintGoalNotice(const lubancode::cli::Theme& theme, std::initializer_list<std::string> sentences,
                     frame::FieldAccent accent = frame::FieldAccent::None) {
    std::vector<frame::Field> fields;
    for (const std::string& sentence : sentences) {
        fields.push_back(SentenceField(sentence, accent));
    }
    EmitFrameLines(frame::RenderKeyValues({}, fields, theme, frame::Light(), GoalFrameWidth()));
}

}  // namespace

lubancode::app::CommandFlow HandleGoalCommand(const lubancode::cli::ParsedGoalCommand& goal,
                                               const GoalWiring& wiring) {
    // §4.67 G1 分派:v3 卷上的会话(goal_service 非空)七动作全走 GoalService
    // 的持久路;v2 场照旧走 v1 coordinator(旧档读路,一字不动)。
    if (wiring.goal_service != nullptr) {
        return HandleGoalCommandV3(goal, wiring);
    }
    const lubancode::cli::Theme& theme = *wiring.theme;
    lubancode::runtime::goal::GoalCoordinator& coordinator = *wiring.coordinator;
    const auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }();
    const std::string workspace_root = lubancode::platform::CurrentDirUtf8();

    using Action = lubancode::cli::GoalCommandAction;
    if (goal.action == Action::View || goal.action == Action::Status) {
        // 查账纯本地输出,不发模型(单子"状态查询不发模型")。首行(状态头)
        // 进 frame 标题,其余按句内冒号拆键值对(批 4)。
        const auto outcome = lubancode::app::FormatGoalStatus(coordinator, now_ms);
        PrintGoalHeadedLines(theme, outcome.lines);
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Create) {
        const auto result = coordinator.Create(goal.objective, workspace_root, workspace_root, now_ms);
        if (!result.ok) {
            if (result.error_code == lubancode::runtime::goal::kErrGoalStoreUnavailable) {
                PrintGoalNotice(theme,
                                {lubancode::app::DescribeGoalErrorCode(result.error_code,
                                                                       result.error_message),
                                 "开启:配置文件里 [features] goals = true(环境变量 "
                                 "LUBANCODE_DISABLE_GOALS=1 是总闸)"},
                                frame::FieldAccent::Error);
            } else {
                PrintGoalNotice(theme,
                                {lubancode::app::DescribeGoalErrorCode(result.error_code,
                                                                       result.error_message)},
                                frame::FieldAccent::Error);
            }
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalNotice(theme, {"目标已立: " + result.payload.value("goal_id", std::string()) +
                                    "(状态 " + result.payload.value("state", std::string()) +
                                    ")。首轮将先拟合同(做什么/不动什么/拿什么验/何时停),合同冻结后才开始排轮。"});
        EmitGoalHook(wiring, lubancode::hooks::HookEvent::GoalCreated,
                     nlohmann::json{{"goal_id", result.payload.value("goal_id", std::string())},
                                    {"objective_preview", goal.objective.substr(0, 120)}},
                     /*match_value=*/result.payload.value("state", std::string()));
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Edit) {
        const auto* task = coordinator.task();
        const int expected = task != nullptr ? task->revision : 0;
        const auto result = coordinator.Edit(goal.objective, expected, now_ms);
        if (!result.ok) {
            PrintGoalNotice(theme, {lubancode::app::DescribeGoalErrorCode(result.error_code,
                                                                          result.error_message)},
                            frame::FieldAccent::Error);
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalNotice(theme, {"目标已改(revision " + std::to_string(result.payload.value("revision", 0)) +
                                ");合同重拟,防空转连击清零,用量账保留。"});
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Pause) {
        const auto result = coordinator.Pause(now_ms);
        if (!result.ok) {
            PrintGoalNotice(theme, {lubancode::app::DescribeGoalErrorCode(result.error_code,
                                                                          result.error_message)},
                            frame::FieldAccent::Error);
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalNotice(theme, {result.payload.value("immediate", true)
                                    ? "目标已暂停;checkpoint/预算/防空转账都留着。"
                                    : "pause 已请求;正在跑的轮在下一安全边界收口。"});
        EmitGoalHook(wiring, lubancode::hooks::HookEvent::GoalPaused,
                     nlohmann::json{{"goal_id", coordinator.task() != nullptr
                                                     ? coordinator.task()->id
                                                     : std::string()},
                                    {"immediate", result.payload.value("immediate", true)}},
                     /*match_value=*/"user");
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Resume) {
        const auto* task = coordinator.task();
        const int expected = task != nullptr ? task->revision : 0;
        const auto result = coordinator.Resume(expected, now_ms);
        if (!result.ok) {
            PrintGoalNotice(theme, {lubancode::app::DescribeGoalErrorCode(result.error_code,
                                                                          result.error_message)},
                            frame::FieldAccent::Error);
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalNotice(theme, {"目标已续(从最后 checkpoint 起,不重放旧 iteration)。"});
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Clear) {
        const auto* task = coordinator.task();
        if (task == nullptr) {
            PrintGoalNotice(theme, {"当前会话没有目标。"});
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalHeadedLines(theme, lubancode::app::BuildGoalClearConfirmLines(*task));
        const std::optional<std::string> answer = lubancode::cli::ReadLine("y/N", theme, true);
        if (!answer.has_value() || !(*answer == "y" || *answer == "Y" || *answer == "yes")) {
            PrintGoalNotice(theme, {"未清除,目标照旧。"});
            return lubancode::app::CommandFlow::Continue;
        }
        const auto result = coordinator.Clear(now_ms);
        if (!result.ok) {
            PrintGoalNotice(theme, {lubancode::app::DescribeGoalErrorCode(result.error_code,
                                                                          result.error_message)},
                            frame::FieldAccent::Error);
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalNotice(theme, {"目标已清除;审计账保留在会话存档,已改文件不撤销。"});
        return lubancode::app::CommandFlow::Continue;
    }
    return lubancode::app::CommandFlow::Continue;
}

// v3 路线七动作(轨迹 v3 §4.67 G1):全走 GoalService——快照 + state.goal.
// applied。状态读面是 lineage 投影(/goal 显示与 resume 恢复共这一口);
// 命令只在安全边界改账,CAS 由 expected_state_revision 把关。
lubancode::app::CommandFlow HandleGoalCommandV3(const lubancode::cli::ParsedGoalCommand& goal,
                                                const GoalWiring& wiring) {
    namespace goalns = lubancode::runtime::goal;
    // feature 正门与 v1 同源(features.goals + env 总闸):关了只读存档不
    // 动账(v1 的 SuspendedByPolicy 落点归 G3 policy 面)。
    if (!wiring.goals_enabled) {
        if (goal.action == lubancode::cli::GoalCommandAction::View ||
            goal.action == lubancode::cli::GoalCommandAction::Status) {
            PrintGoalNotice(*wiring.theme,
                            {"当前会话没有目标;goals 功能未开启(features.goals = true 才可用)。"});
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalNotice(*wiring.theme,
                        {"goals 功能未开启(features.goals = true 才可用;环境变量 "
                         "LUBANCODE_DISABLE_GOALS=1 是总闸)。"});
        return lubancode::app::CommandFlow::Continue;
    }
    const lubancode::cli::Theme& theme = *wiring.theme;
    goalns::GoalService& service = *wiring.goal_service;
    // applied 的 causeRef 合同是 §3.1 合法引用(同会话 string 行号或跨会话
    // 五键)或空;slash 命令的账面事件族未发行,没有可指的行——不带。
    const nlohmann::json command_cause = nlohmann::json();

    const auto fail_with = [&](const goalns::GoalServiceResult& result) {
        PrintGoalNotice(theme, {lubancode::app::DescribeGoalErrorCode(result.error_code,
                                                                      result.error_message)},
                        frame::FieldAccent::Error);
        return lubancode::app::CommandFlow::Continue;
    };

    using Action = lubancode::cli::GoalCommandAction;
    if (goal.action == Action::View || goal.action == Action::Status) {
        // 查账纯本地输出,不发模型(§4.67.2 status 行"只显示,不添模型消息");
        // 读面 = lineage 投影(与 resume 恢复同一口),缺口如实报。首行(跨壳
        // 统一投影头)进 frame 标题,其余按句内冒号拆键值对(批 4)。
        if (!wiring.project_goal) {
            PrintGoalNotice(theme, {"v3 goal 投影口没接线。"}, frame::FieldAccent::Error);
            return lubancode::app::CommandFlow::Continue;
        }
        const auto outcome = lubancode::app::FormatGoalV3Status(wiring.project_goal());
        PrintGoalHeadedLines(theme, outcome.lines);
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Create) {
        goalns::GoalStateSnapshot draft;
        draft.objective = goal.objective;
        draft.workspace_root = lubancode::platform::CurrentDirUtf8();
        draft.workspace_identity = draft.workspace_root;
        draft.contract.objective = goal.objective;  // 底稿;真 preflight/冻结归 G2
        if (wiring.goals_config != nullptr) {
            draft.budget.max_elapsed_ms = wiring.goals_config->max_elapsed_ms;
            draft.budget.max_iterations = wiring.goals_config->max_iterations;
            draft.budget.max_no_progress_iterations =
                wiring.goals_config->max_no_progress_iterations;
            draft.budget.max_same_blocker_iterations =
                wiring.goals_config->max_same_blocker_iterations;
            draft.budget.max_consecutive_provider_failures =
                wiring.goals_config->max_consecutive_provider_failures;
        }
        // §4.67.4 接纳:初始快照与首轮调度意图同一笔提交——wi-1 对着
        // contractRevision 1,predecessor 空、ordinal 1。
        goalns::GoalPendingIntent first_intent;
        first_intent.work_item_id = "wi-1";
        first_intent.contract_revision = 1;
        first_intent.continuation_ordinal = 1;
        draft.pending_intent = first_intent.ToJson();
        const auto result = service.CreateGoal(std::move(draft), command_cause);
        if (!result.ok) return fail_with(result);
        PrintGoalNotice(theme,
                        {"目标已立: " + result.payload.value("goalId", std::string()) + "(r" +
                            std::to_string(result.payload.value("stateRevision", 0)) +
                            ",拟合同;快照已落 state/goals/)。"
                            "首轮工作项 wi-1 已随快照提交,泵在下一安全边界认领开轮。"});
        EmitGoalHook(wiring, lubancode::hooks::HookEvent::GoalCreated,
                     nlohmann::json{{"goal_id", result.payload.value("goalId", std::string())},
                                    {"objective_preview", goal.objective.substr(0, 120)}},
                     /*match_value=*/"preparing");
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Edit) {
        const goalns::GoalStateSnapshot* current = service.current();
        if (current == nullptr) {
            PrintGoalNotice(theme, {"当前会话没有目标。"});
            return lubancode::app::CommandFlow::Continue;
        }
        goalns::GoalContract contract = current->contract;
        contract.objective = goal.objective;  // 其余条款沿旧合同;验收范围大改归 G2 判词
        const auto result = service.AmendContract(contract, current->state_revision,
                                                  current->contract_revision, command_cause);
        if (!result.ok) return fail_with(result);
        // AmendContract 已把随旧合同作废的意图清空;这里按新 contractRevision
        // 重拟首轮工作项(§4.67.4:改版后目标要能按新合同继续运转)——泵在
        // 下一安全边界认领开轮,preparing 取轮即转 active,无需用户 resume。
        const goalns::GoalStateSnapshot* amended = service.current();
        if (amended != nullptr &&
            (!amended->pending_intent.is_object() || amended->pending_intent.empty())) {
            goalns::GoalPendingIntent fresh;
            fresh.work_item_id =
                amended->goal_id + "/wi-c" + std::to_string(amended->contract_revision);
            fresh.contract_revision = amended->contract_revision;
            fresh.predecessor_iteration_id = amended->iteration_id.value_or(std::string());
            fresh.continuation_ordinal = 1;
            const auto queued = service.SetPendingIntent(fresh, amended->state_revision,
                                                         command_cause);
            if (queued.ok) {
                PrintGoalNotice(theme, {"目标已改(c" +
                                            std::to_string(result.payload.value("contractRevision", 0)) +
                                            ");旧证据全翻 stale 待重判,防空转连击清零,用量账保留。新工作项 " +
                                            fresh.work_item_id + " 已按新合同排下,泵下一拍开轮。"});
                return lubancode::app::CommandFlow::Continue;
            }
            // 意图补排失败如实报:目标停在 preparing 且无待续意图,显式
            // /goal resume 可重补(见 resume 分支)。
            PrintGoalNotice(theme, {"目标已改(c" +
                                        std::to_string(result.payload.value("contractRevision", 0)) +
                                        ")但新工作项排队失败(" + queued.error_code + ": " +
                                        queued.error_message + ");用 /goal resume 重排。"},
                            frame::FieldAccent::Error);
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalNotice(theme, {"目标已改(c" +
                                    std::to_string(result.payload.value("contractRevision", 0)) +
                                    ");旧证据全翻 stale 待重判,防空转连击清零,用量账保留。"});
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Pause) {
        const goalns::GoalStateSnapshot* current = service.current();
        if (current == nullptr) {
            PrintGoalNotice(theme, {"当前会话没有目标。"});
            return lubancode::app::CommandFlow::Continue;
        }
        if (current->lifecycle == goalns::GoalLifecycle::Paused) {
            PrintGoalNotice(theme, {"目标已是暂停态(停因: " + current->stop_reason + ")。"});
            return lubancode::app::CommandFlow::Continue;
        }
        goalns::GoalTransitionCandidate candidate;
        candidate.goal_id = current->goal_id;
        candidate.expected_state_revision = current->state_revision;
        candidate.to_lifecycle = goalns::GoalLifecycle::Paused;
        candidate.to_phase = goalns::GoalPhase::Idle;
        candidate.stop_reason = "user_pause";
        const auto result = service.ApplyTransition(candidate);
        if (!result.ok) return fail_with(result);
        PrintGoalNotice(theme, {"目标已暂停(r" +
                                    std::to_string(result.payload.value("stateRevision", 0)) +
                                    ");快照/预算/防空转账都留着,待续工作项不再被泵取。"});
        EmitGoalHook(wiring, lubancode::hooks::HookEvent::GoalPaused,
                     nlohmann::json{{"goal_id", current->goal_id}, {"immediate", true}},
                     /*match_value=*/"user");
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Resume) {
        const goalns::GoalStateSnapshot* current = service.current();
        if (current == nullptr) {
            PrintGoalNotice(theme, {"当前会话没有目标。"});
            return lubancode::app::CommandFlow::Continue;
        }
        if (current->lifecycle == goalns::GoalLifecycle::Active ||
            current->lifecycle == goalns::GoalLifecycle::Preparing) {
            // 未停且"有班可上"(意图可认领,或他写者在途)才无需恢复;意图
            // 空/滞留旧账(edit 两笔提交间崩溃、pause 拍掉在途相位后的认领
            // 残账)落到下面的补排段——不留"目标未停却无班可上"的死锁。
            const goalns::GoalWorkView work =
                goalns::EvaluateGoalWork(*current, /*writer_epoch=*/"");
            if (work.claimable || (work.has_intent && work.claimed_by_other)) {
                PrintGoalNotice(theme, {"目标未停(" + std::string(goalns::ToString(current->lifecycle)) +
                                        "),无需恢复。"});
                return lubancode::app::CommandFlow::Continue;
            }
        }
        // waiting 的恢复走 ResolveWaiting(§4.67.3 waiting -> active 出口):
        // 收口位等待(iteration 在途、工作项已认领)恢复 phase=running,泵的
        // ResumeV3Closeout 下一拍把截走的验收接上——不开新轮、不重放副作用;
        // 排队/间歇等待恢复 idle 后由补排段接管。不走 ApplyTransition(resolve
        // 已转 active,waitTaskRefs/巡检账一并清,事实行 reason=user_resume
        // 如实留档)。
        if (current->lifecycle == goalns::GoalLifecycle::Waiting) {
            const auto resolved = service.ResolveWaiting("command:goal:resume",
                                                          current->state_revision,
                                                          command_cause, "user_resume");
            if (!resolved.ok) return fail_with(resolved);
            current = service.current();
            if (current != nullptr && current->phase == goalns::GoalPhase::Running) {
                PrintGoalNotice(theme, {"等待解除(用户 resume;r" +
                                            std::to_string(
                                                resolved.payload.value("stateRevision", 0)) +
                                            ");在途轮收口续跑,不重开新轮。"});
                return lubancode::app::CommandFlow::Continue;  // 收口位:泵续跑,无新班可排
            }
            PrintGoalNotice(theme, {"等待解除(用户 resume;r" +
                                        std::to_string(resolved.payload.value("stateRevision", 0)) +
                                        ")"});
        }
        // §4.67.2 resume 行 + G3:budget_exhausted 须显式加预算后才可恢复
        //("/goal resume iterations=30 tokens=200000"),不悄悄放宽;旧
        // 费用保留。其余停态直接复核转回。
        if (current->lifecycle == goalns::GoalLifecycle::BudgetExhausted) {
            if (!goal.has_budget_addition()) {
                goalns::GoalServiceResult refused;
                refused.error_code = goalns::kErrGoalBudgetNotRaised;
                PrintGoalNotice(theme,
                                {lubancode::app::DescribeGoalErrorCode(
                                    refused.error_code,
                                    "用 /goal resume iterations=<N> [tokens=<N>] [elapsed_min=<N>] 抬帽后恢复")},
                                frame::FieldAccent::Error);
                return lubancode::app::CommandFlow::Continue;
            }
            goalns::GoalBudgetAddition addition;
            addition.iterations = goal.budget_iterations;
            addition.total_tokens = goal.budget_tokens;
            addition.elapsed_ms = goal.budget_elapsed_ms;
            const auto added =
                service.AddBudget(addition, current->state_revision, command_cause);
            if (!added.ok) return fail_with(added);
            std::string raised = "预算已抬(";
            if (added.payload.contains("maxIterations")) {
                raised += std::to_string(added.payload.at("maxIterations").get<std::int64_t>()) +
                          " 轮";
            }
            if (added.payload.contains("maxTotalTokens")) {
                if (raised.back() != '(') raised += " · ";
                raised += std::to_string(added.payload.at("maxTotalTokens").get<std::int64_t>()) +
                          " token";
            }
            if (added.payload.contains("maxElapsedMs")) {
                if (raised.back() != '(') raised += " · ";
                raised += std::to_string(added.payload.at("maxElapsedMs").get<std::int64_t>() /
                                         60000) +
                          " 分钟";
            }
            raised += ")";
            PrintGoalNotice(theme, {raised + ";旧费用保留。"});
            current = service.current();  // AddBudget 已提交,拿新 revision
        }
        // 仍停在停态(preparing 不是停态,但同样要转 active 才算恢复;
        // waiting 上面已走 ResolveWaiting 解除,不重复转)。回执可能由补排
        // 段续一句,收进一条消息末尾一次进框。
        std::string message;
        if (current->lifecycle != goalns::GoalLifecycle::Active) {
            goalns::GoalTransitionCandidate candidate;
            candidate.goal_id = current->goal_id;
            candidate.expected_state_revision = current->state_revision;
            candidate.to_lifecycle = goalns::GoalLifecycle::Active;
            candidate.to_phase = goalns::GoalPhase::Idle;
            // §4.67.2 resume 行:重新核对停因与预算才续排。停因这里清;
            // budget_exhausted 的复核在上一段(先 AddBudget 再转)。
            candidate.stop_reason.clear();
            const auto result = service.ApplyTransition(candidate);
            if (!result.ok) return fail_with(result);
            message = "目标已续(从快照 r" +
                      std::to_string(result.payload.value("stateRevision", 0)) +
                      ";待续工作项沿原 id 回泵,不重放旧 iteration)。";
        } else {
            message = "目标续排(r" + std::to_string(current->state_revision) + ")。";
        }
        // 补排段(§4.67.2"可推进才续排"——用户点了 resume 就是明确续跑):
        // 相位回到 idle 且没有可认领的工作项时,排一枚新工作项。覆盖三种
        // 滞留:意图空(收口被停/Esc 截走没排下续跑)、认领残账(pause 拍
        // 掉在途相位后 claimed 意图滞留——用户显式续跑即作废重排,服务面
        // 允许覆写已认领意图)、edit 两笔提交间崩溃留下的空账。相位在
        // queued(接管面)/running(在途)/evaluating(评估中)时不补——
        // 那些路有各自的消费口。predecessor 取最后 iteration,ordinal 1。
        const goalns::GoalStateSnapshot* resumed = service.current();
        if (resumed != nullptr && resumed->phase == goalns::GoalPhase::Idle) {
            const goalns::GoalWorkView view =
                goalns::EvaluateGoalWork(*resumed, /*writer_epoch=*/"");
            if (!view.claimable) {
                goalns::GoalPendingIntent fresh;
                fresh.work_item_id =
                    resumed->goal_id + "/wi-r" + std::to_string(resumed->state_revision);
                fresh.contract_revision = resumed->contract_revision;
                fresh.predecessor_iteration_id = resumed->iteration_id.value_or(std::string());
                fresh.continuation_ordinal = 1;
                const auto queued = service.SetPendingIntent(fresh, resumed->state_revision,
                                                             command_cause);
                if (queued.ok) {
                    message += " 新工作项 " + fresh.work_item_id + " 已排。";
                }
            }
        }
        PrintGoalNotice(theme, {message});
        return lubancode::app::CommandFlow::Continue;
    }

    if (goal.action == Action::Clear) {
        const goalns::GoalStateSnapshot* current = service.current();
        if (current == nullptr) {
            PrintGoalNotice(theme, {"当前会话没有目标。"});
            return lubancode::app::CommandFlow::Continue;
        }
        if (goalns::IsLifecycleTerminal(current->lifecycle)) {
            PrintGoalNotice(theme, {"目标已收账(" + std::string(goalns::ToString(current->lifecycle)) +
                                    "),不再动。"});
            return lubancode::app::CommandFlow::Continue;
        }
        PrintGoalHeadedLines(theme, lubancode::app::BuildGoalV3ClearConfirmLines(*current));
        const std::optional<std::string> answer = lubancode::cli::ReadLine("y/N", theme, true);
        if (!answer.has_value() || !(*answer == "y" || *answer == "Y" || *answer == "yes")) {
            PrintGoalNotice(theme, {"未清除,目标照旧。"});
            return lubancode::app::CommandFlow::Continue;
        }
        goalns::GoalTransitionCandidate candidate;
        candidate.goal_id = current->goal_id;
        candidate.expected_state_revision = current->state_revision;
        candidate.to_lifecycle = goalns::GoalLifecycle::Cleared;
        candidate.to_phase = goalns::GoalPhase::Idle;
        candidate.stop_reason = "user_clear";
        const auto result = service.ApplyTransition(candidate);
        if (!result.ok) return fail_with(result);
        PrintGoalNotice(theme, {"目标已清除;快照与 applied 审计账保留,已改文件不撤销。"});
        return lubancode::app::CommandFlow::Continue;
    }
    return lubancode::app::CommandFlow::Continue;
}

void EmitGoalHook(const GoalWiring& /*wiring*/, lubancode::hooks::HookEvent event,
                  nlohmann::json fields, const std::string& match_value) {
    // additionalContext(OutputCapabilities 已在 events.hpp 定死:没有
    // permission_decision、can_block 恒 false——Hook 不可直接写 Achieved,
    // GoalCompleted 失败不把 Achieved 改回 Active)。goal_id/revision 由
    // 调用方塞进 fields,这里只管空定义表早退。
    lubancode::hooks::HookDispatcher* dispatcher = lubancode::app::HookRuntime();
    if (dispatcher == nullptr || dispatcher->Empty() || !dispatcher->HasHandlersFor(event)) {
        return;
    }
    lubancode::hooks::HookPayload payload;
    payload.event = event;
    payload.fields = std::move(fields);
    payload.match_value = match_value;
    dispatcher->Emit(event, payload);
}

std::string BuildGoalLoopStatusSegment(lubancode::runtime::goal::GoalCoordinator* goal,
                                       lubancode::runtime::loop::LoopScheduler* loop);

// v3 版(§4.67 G3"跨壳统一状态显示")。实现见下;上面这只前向声明给
// 三参重载共用 loop 段折法。
std::string BuildGoalV3StatusSegmentText(const lubancode::runtime::goal::GoalStateSnapshot* goal_v3) {
    if (goal_v3 == nullptr) return std::string();
    // 短码/版本号与 /goal status、resume 通知同一投影(GoalV3LifecycleCode)。
    std::string part = "goal " + GoalV3LifecycleCode(goal_v3->lifecycle, goal_v3->phase);
    if (goal_v3->counters.iterations_started > 0) {
        part += "·iter" + std::to_string(goal_v3->counters.iterations_started);
    }
    if (goal_v3->state_revision > 1) {
        part += "·r" + std::to_string(goal_v3->state_revision);
    }
    return part;
}

std::string BuildGoalLoopStatusSegment(const lubancode::runtime::goal::GoalStateSnapshot* goal_v3,
                                       lubancode::runtime::goal::GoalCoordinator* goal,
                                       lubancode::runtime::loop::LoopScheduler* loop) {
    // v3 快照在场吃 v3(v3 会话里 v1 coordinator 没有活动 goal,双算无门);
    // 没有回落 v1 老折法。
    const std::string goal_part = BuildGoalV3StatusSegmentText(goal_v3);
    std::string loop_part;
    if (loop != nullptr) {
        // 即调即值:漏了调用括号会让三处用值处拿 lambda 本体比大小,
        // 三平台编译全红(#49 全腿验证抓的)。
        const auto now_ms = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
        }();
        int active = 0;
        std::int64_t next_due = 0;
        bool has_next = false;
        for (const auto& view : loop->Snapshot(now_ms)) {
            if (lubancode::runtime::loop::IsLoopTerminal(view.task.state) ||
                view.task.state == lubancode::runtime::loop::LoopTaskState::Paused) {
                continue;
            }
            ++active;
            if (!has_next || view.task.next_due_at_ms < next_due) {
                next_due = view.task.next_due_at_ms;
                has_next = true;
            }
        }
        if (active > 0) {
            loop_part = "loop×" + std::to_string(active);
            if (has_next && next_due > now_ms) {
                const std::int64_t secs = (next_due - now_ms) / 1000;
                if (secs < 60) {
                    loop_part += " next " + std::to_string(secs) + "s";
                } else if (secs < 3600) {
                    loop_part += " next " + std::to_string(secs / 60) + "m";
                } else {
                    loop_part += " next " + std::to_string(secs / 3600) + "h";
                }
            }
        }
    }
    if (goal_part.empty() && loop_part.empty()) {
        return std::string();
    }
    if (goal_part.empty()) return loop_part;
    if (loop_part.empty()) return goal_part;
    return goal_part + " · " + loop_part;
}

std::string BuildGoalLoopStatusSegment(lubancode::runtime::goal::GoalCoordinator* goal,
                                       lubancode::runtime::loop::LoopScheduler* loop) {
    // 只是 GoalState 的显示投影):
    //   run=Running/Preparing/Active·Pausing  eval=Evaluating
    //   pause=Paused/AwaitingApproval/AwaitingUser/SuspendedByPolicy
    //   blocked=Blocked  done=Achieved  budget=BudgetExhausted  x=Failed/Cleared
    // loop 只数非终态非 Paused 的活任务;next 给最近一拍还差多少(已到点/
    // 没有排程时省略)。
    const auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }();
    std::string goal_part;
    if (goal != nullptr && goal->task() != nullptr) {
        using GS = lubancode::runtime::goal::GoalState;
        const auto* task = goal->task();
        const char* code = "x";
        switch (task->state) {
            case GS::Preparing:
            case GS::Active:
            case GS::Running:
            case GS::Pausing:
                code = "run";
                break;
            case GS::Evaluating:
                code = "eval";
                break;
            case GS::Paused:
            case GS::AwaitingApproval:
            case GS::AwaitingUser:
            case GS::SuspendedByPolicy:
                code = "pause";
                break;
            case GS::Blocked:
                code = "blocked";
                break;
            case GS::Achieved:
                code = "done";
                break;
            case GS::BudgetExhausted:
                code = "budget";
                break;
            case GS::Failed:
            case GS::Cleared:
                code = "x";
                break;
        }
        goal_part = std::string("goal ") + code;
        if (task->counters.iterations_started > 0) {
            goal_part += "·iter" + std::to_string(task->counters.iterations_started);
        }
        if (task->revision > 1) {
            goal_part += "·r" + std::to_string(task->revision);
        }
    }
    std::string loop_part;
    if (loop != nullptr) {
        int active = 0;
        std::int64_t next_due = 0;
        bool has_next = false;
        for (const auto& view : loop->Snapshot(now_ms)) {
            if (lubancode::runtime::loop::IsLoopTerminal(view.task.state) ||
                view.task.state == lubancode::runtime::loop::LoopTaskState::Paused) {
                continue;
            }
            ++active;
            if (!has_next || view.task.next_due_at_ms < next_due) {
                next_due = view.task.next_due_at_ms;
                has_next = true;
            }
        }
        if (active > 0) {
            loop_part = "loop×" + std::to_string(active);
            if (has_next && next_due > now_ms) {
                const std::int64_t secs = (next_due - now_ms) / 1000;
                if (secs < 60) {
                    loop_part += " next " + std::to_string(secs) + "s";
                } else if (secs < 3600) {
                    loop_part += " next " + std::to_string(secs / 60) + "m";
                } else {
                    loop_part += " next " + std::to_string(secs / 3600) + "h";
                }
            }
        }
    }
    if (goal_part.empty() && loop_part.empty()) {
        return std::string();
    }
    if (goal_part.empty()) {
        return loop_part;
    }
    if (loop_part.empty()) {
        return goal_part;
    }
    return goal_part + " · " + loop_part;
}

void NoteSubagentCompletionForGoal(const GoalWiring& wiring) {
    // 子代理完成事件喂 goal 的证据/进度账(goal 单合流项)。没有活跃 goal
    // 或没有待回流完成,零影响。
    if (wiring.coordinator == nullptr || wiring.agent_tool == nullptr) {
        return;
    }
    lubancode::runtime::goal::GoalCoordinator& coordinator = *wiring.coordinator;
    const auto* task = coordinator.task();
    if (task == nullptr || lubancode::runtime::goal::IsGoalTerminal(task->state)) {
        return;  // terminal 后迟到的子代理结果:只留审计,不喂账(单子)
    }
    const std::vector<int> ids = wiring.agent_tool->UndeliveredCompletionTaskIds();
    if (ids.empty()) {
        return;
    }
    const auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }();
    const std::string iteration_id =
        task->id + "/iter-" + std::to_string(task->counters.iterations_started);
    int evidence_seq = static_cast<int>(coordinator.evidence_count());
    for (const int subagent_id : ids) {
        const auto detail = wiring.agent_tool->TaskDetail(subagent_id);
        if (!detail.has_value()) {
            continue;  // 台账里没有了:跳过不误伤
        }
        // usage 归 goal(单子:"子代理由该 iteration 派生,其 usage 归 goal")。
        lubancode::runtime::goal::GoalUsage sub_usage;
        sub_usage.input_tokens = detail->input_tokens;
        sub_usage.output_tokens = detail->output_tokens;
        sub_usage.cache_read_tokens = detail->cache_read_tokens;
        sub_usage.cache_creation_tokens = detail->cache_creation_tokens;
        sub_usage.request_count = detail->steps_used;
        sub_usage.usage_reported = detail->usage_reported;
        coordinator.AddUsage(sub_usage);
        // 结果折二级证据:producer 标 subagent,facts 带子任务 id 与 agent
        // 类型;content 锚用结果正文的 hash(有结果才立;空结果不立证据,
        // 免得查表里堆空壳)。单子:仅"子代理说通过了"仍是二级证据——
        // HardGateAchieved 只认 fresh 的一级证据,criterion 拿它顶数会在
        // 查表时露馅(goal_id 对得上,fresh 对得上,但 checkpoint 引用与
        // evaluator 判词另有一致性检查)。
        if (detail->result.empty()) {
            continue;
        }
        lubancode::runtime::goal::GoalEvidence evidence;
        evidence.id = "ev-" + std::to_string(++evidence_seq);
        evidence.kind = lubancode::runtime::goal::EvidenceKind::ToolResult;
        evidence.goal_id = task->id;
        evidence.iteration_id = iteration_id;
        evidence.tool_use_id = "subagent-" + std::to_string(subagent_id);
        evidence.producer = "subagent:" + detail->agent_type;
        evidence.facts["subagent_task_id"] = subagent_id;
        evidence.facts["agent_type"] = detail->agent_type;
        evidence.facts["title"] = detail->title;
        evidence.facts["steps_used"] = detail->steps_used;
        evidence.facts["tool_call_count"] = detail->tool_calls.size();
        // 终态枚举翻稳定串(翻不出的给数字兜底,不冒充)。
        switch (detail->state) {
            case lubancode::tools::AgentTaskState::Running:
                evidence.facts["state"] = "running";
                break;
            case lubancode::tools::AgentTaskState::Done:
                evidence.facts["state"] = "done";
                break;
            case lubancode::tools::AgentTaskState::Failed:
                evidence.facts["state"] = "failed";
                break;
            case lubancode::tools::AgentTaskState::Cancelled:
                evidence.facts["state"] = "cancelled";
                break;
            case lubancode::tools::AgentTaskState::BudgetExhausted:
                evidence.facts["state"] = "budget_exhausted";
                break;
            // 活态两枚不该出现在采证现场(终态采证);保持不写 facts["state"],
            // 与改前无 case 时一致。
            case lubancode::tools::AgentTaskState::WaitingChildren:
            case lubancode::tools::AgentTaskState::Completing:
                break;
        }
        evidence.content_sha256 = lubancode::hooks::Sha256Hex(detail->result);
        evidence.observed_at_ms = now_ms;
        evidence.fresh = true;
        // 证据直接进账(v1 运行面,内存账;goal_evidence_v1 落盘行已随
        // §4.67.6 收敛删除,持久证据账归 v3 goal 快照的 evidenceRefs)。
        coordinator.RecordEvidence(evidence);
        // 白名单顺手补(checkpoint 工具可引用它)。
        if (wiring.checkpoint_state != nullptr &&
            wiring.checkpoint_state->iteration_id == iteration_id) {
            wiring.checkpoint_state->valid_evidence_ids.push_back(evidence.id);
        }
    }
}

// 命令分派注册制(会话终章):/goal 的分派位。二级纯解析在 cli 层,业务
// 在这(状态机唯一写口是 GoalCoordinator;装配 ensure 与材料包走 goal
// 域窄 context 的回调)。
CommandFlow HandleSlashGoal(const GoalCommandContext& dispatch, const lubancode::cli::ParsedSlashCommand& parsed) {
    const lubancode::cli::ParsedGoalCommand goal = lubancode::cli::ParseGoalCommand(parsed.args);
    if (goal.action == lubancode::cli::GoalCommandAction::Invalid) {
        if (goal.bad_word.empty()) {
            PrintGoalNotice(*dispatch.theme,
                            {"用法: /goal <objective> | status | edit <objective> | pause | resume | clear"},
                            frame::FieldAccent::Error);
        } else {
            PrintGoalNotice(*dispatch.theme,
                            {"子命令或参数不对: " + goal.bad_word +
                                 "。正文以子命令词开头时用 /goal -- <正文>"},
                            frame::FieldAccent::Error);
        }
        return CommandFlow::Continue;
    }
    dispatch.ensure_goal_coordinator();
    return lubancode::app::HandleGoalCommand(goal, dispatch.make_goal_wiring());
}


}  // namespace lubancode::app
