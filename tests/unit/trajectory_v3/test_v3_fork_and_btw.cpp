// V3 轨迹层的 /btw 旁路无痕问答与 /fork 按切点时间线分叉单测(Persistent/Btw/Fork 设计单 §四/§五)。
//
// 覆盖:
//   1. BtwRunner + RequestPurpose::SideQuestion:落 btw-turn-* 旁路消息,不调 AdmitMessages,
//      ProjectModelContext 主链零污染,VerifyV3File 哈希链完整,ProjectV3Usage 准确归类 side_question;
//   2. TrajectorySessionLedger::ForkSession:默认切点、--at turn-1、--at -1 精确截齐历史,
//      start_reason="fork" + resume.source.attached 五键指针 + 标题继承/手动标题;
//   3. 忙时无阻塞分叉(switch_active=false / --stay):源场存在未收口的在飞主轮时自动剔除该未完轮;
//   4. 活跃 Goal 分叉契约:源场非终态 Goal 在新场以 Paused 态派生新 goalId(parent_goal_id 指向源),
//      证据翻 NeedsReverification,ProjectGoalLineage 遇 start_reason="fork" 边自动截断不误恢复;
//   5. CreateDetachedForkWorktree / RollbackDetachedForkWorktree:无 chdir 独立建房与回滚。

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "accounting/purpose.hpp"
#include "accounting/usage_projector.hpp"
#include "agent/btw_snapshot.hpp"
#include "agent/loop.hpp"
#include "api/backend.hpp"
#include "api/types.hpp"
#include "app/btw_runner.hpp"
#include "runtime/goal_service.hpp"
#include "runtime/trajectory_session.hpp"
#include "runtime/worktree.hpp"
#include "trajectory/journal.hpp"
#include "trajectory/v3/envelope.hpp"
#include "trajectory/v3/reader.hpp"
#include "trajectory/v3/session_switch.hpp"
#include "trajectory/v3/writer.hpp"
#include "workspace/identity.hpp"

using namespace lubancode;
using lubancode::runtime::TrajectorySessionLedger;
using lubancode::runtime::TrajectoryTurnBridge;

namespace {

struct EnvGuard {
    explicit EnvGuard(const char* name, const char* value) : name_(name) {
#ifdef _WIN32
        _putenv((std::string(name_) + "=" + value).c_str());
#else
        setenv(name_, value, 1);
#endif
    }
    ~EnvGuard() {
#ifdef _WIN32
        _putenv((std::string(name_) + "=").c_str());
#else
        unsetenv(name_);
#endif
    }
    const char* name_;
};

std::filesystem::path FreshRoot(const char* tag) {
    const auto dir = std::filesystem::temp_directory_path() /
                     ("lubancode-v3-fork-btw-" + std::string(tag));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir / "ws", ec);
    return dir;
}

TrajectorySessionLedger::Options LedgerOptions(const std::filesystem::path& root) {
    TrajectorySessionLedger::Options options;
    options.workspaces_root = root / "workspaces";
    options.workspace_root = root / "ws";
    options.workspace_identity = workspace::MakeFallbackIdentity(root / "ws");
    options.launch_cwd = (root / "ws").generic_string();
    options.lubancode_version = "0.28.0-test";
    options.v3_system_content = "你是 LubanCode 测试代理。";
    return options;
}

api::Message UserMsg(const std::string& text) {
    api::Message m;
    m.role = api::Role::User;
    m.content.push_back(api::TextBlock{text});
    return m;
}

api::Message AssistantMsg(const std::string& text) {
    api::Message m;
    m.role = api::Role::Assistant;
    m.content.push_back(api::TextBlock{text});
    return m;
}

void AppendClosedTurn(TrajectorySessionLedger& ledger, const std::string& turn_id,
                      const std::string& user_text, const std::string& assistant_text,
                      std::vector<api::Message>& running_history) {
    auto bridge = ledger.NewTurnBridge(TrajectoryTurnBridge::Identity{"anthropic", "anthropic", "terminal"});
    REQUIRE(bridge != nullptr);
    bridge->BeginTurn(turn_id, "external_user");
    const api::Message u = UserMsg(user_text);
    bridge->RecordInput(u);
    running_history.push_back(u);

    api::Request req;
    req.model = "claude-sonnet-4-6";
    req.system = "你是 LubanCode 测试代理。";
    req.messages = running_history;
    const std::string req_id = bridge->OnRequestPrepared(req, agent::RequestPreparedContext{});
    REQUIRE_FALSE(req_id.empty());
    bridge->OnRequestSent(req_id);
    api::Usage usage;
    usage.input_tokens = 200;
    usage.output_tokens = 40;
    bridge->OnUsageRecorded(req_id, usage, /*reported_by_provider=*/true,
                            "resp-" + turn_id, 0, true, false);
    const api::Message a = AssistantMsg(assistant_text);
    REQUIRE(bridge->OnOutputCompleted(req_id, a, "end_turn", "resp-" + turn_id));
    running_history.push_back(a);
    bridge->EndTurn(/*succeeded=*/true, /*cancelled=*/false, std::string());
}

class BtwReplyBackend final : public api::Backend {
public:
    std::expected<void, api::Error> send_stream(
        const api::Request&,
        const std::function<void(const api::StreamEvent&)>& on_event,
        const std::atomic<bool>*) override {
        on_event(api::MessageStart{"resp-btw-1", "claude-sonnet-4-6"});
        on_event(api::TextDelta{"这是旁路无痕解答,不会进主上下文。"});
        on_event(api::ContentBlockDone{0});
        api::MessageDone done;
        done.stop_reason = "end_turn";
        done.usage.input_tokens = 500;
        done.usage.cache_read_tokens = 480;
        done.usage.output_tokens = 28;
        on_event(done);
        return {};
    }
};

}  // namespace

TEST_CASE("BtwRunner + V3 SideQuestion: 落 btw-turn-* 旁路账、主上下文零污染、Token 归类 side_question") {
    EnvGuard v3_on("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    const auto root = FreshRoot("btw-side-question");
    auto opened = TrajectorySessionLedger::Open(LedgerOptions(root));
    REQUIRE(opened.has_value());
    TrajectorySessionLedger& ledger = *opened;

    std::vector<api::Message> history;
    AppendClosedTurn(ledger, "turn-1", "帮我重构解析器", "好的,已梳理出入口。", history);

    api::Request base;
    base.model = "claude-sonnet-4-6";
    base.system = "你是 LubanCode 测试代理。";
    base.messages = history;

    app::BtwRunner runner;
    app::BtwRunner::Inputs inputs;
    inputs.backend = std::make_unique<BtwReplyBackend>();
    inputs.wire_request = agent::BuildBtwRequestFromBase(base, "anthropic", "顺便问下 C++23 std::expected 头文件是什么?");
    inputs.question = "顺便问下 C++23 std::expected 头文件是什么?";
    inputs.model = "claude-sonnet-4-6";
    inputs.provider = "anthropic";
    inputs.trajectory_wire = "anthropic";
    inputs.trajectory = &ledger;

    const auto started = runner.Start(std::move(inputs));
    REQUIRE(started.has_value());
    CHECK(*started == "btw-1");

    std::optional<app::BtwRunner::Outcome> outcome;
    for (int i = 0; i < 200 && !outcome.has_value(); ++i) {
        outcome = runner.TakeFinished();
        if (!outcome.has_value()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    REQUIRE(outcome.has_value());
    CHECK(outcome->ok);
    CHECK(outcome->cache_hit);
    CHECK(outcome->answer == "这是旁路无痕解答,不会进主上下文。");

    const auto stream_path = trajectory::v3::FindV3SessionStream(ledger.session_dir());
    REQUIRE(stream_path.has_value());
    const auto verified = trajectory::v3::VerifyV3File(*stream_path);
    CHECK_MESSAGE(verified.ok, (verified.error_code + " " + verified.message));

    const auto v3_ledger = trajectory::v3::ReadV3Ledger(*stream_path);
    REQUIRE(v3_ledger.has_value());

    // 主会话上下文链只含 turn-1 的两条消息(user + assistant),绝不含 btw-turn-* 消息!
    const auto model_ctx = trajectory::v3::ProjectModelContext(*v3_ledger);
    CHECK(model_ctx.inputs.size() == 2);

    // V3 账上落了 purpose=side_question 的 system(无 turnId) + user/assistant(turnId=btw-turn-1) 共 3 条消息。
    int side_question_system = 0;
    int side_question_turn_msgs = 0;
    for (const auto& msg : v3_ledger->messages) {
        if (msg.purpose == trajectory::v3::MessagePurpose::SideQuestion) {
            if (msg.message.value("role", std::string()) == "system") {
                ++side_question_system;
                CHECK_FALSE(msg.turn_id.has_value());
            } else {
                ++side_question_turn_msgs;
                REQUIRE(msg.turn_id.has_value());
                CHECK(msg.turn_id->rfind("btw-turn-", 0) == 0);
            }
        }
    }
    CHECK(side_question_system == 1);
    CHECK(side_question_turn_msgs == 2);

    // Token 核算投影将旁路消耗准确归入 RequestPurpose::SideQuestion。
    const auto usage_proj = accounting::ProjectV3Usage(
        *v3_ledger, accounting::V3UsageProjectorContext{false, "main_session"});
    REQUIRE(usage_proj.ok);
    bool saw_side_question_sample = false;
    for (const auto& sample : usage_proj.samples) {
        if (sample.purpose == accounting::RequestPurpose::SideQuestion) {
            saw_side_question_sample = true;
            REQUIRE(sample.usage.has_value());
            CHECK(sample.usage->input_tokens == 500);
            CHECK(sample.usage->output_tokens == 28);
        }
    }
    CHECK(saw_side_question_sample);
}

TEST_CASE("ForkSession: 按切点精确分叉、剔除在飞未完轮、Paused 派生 Goal 并阻断跨 fork 自动恢复链") {
    EnvGuard v3_on("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    const auto root = FreshRoot("fork-cutpoint-and-goal");
    auto opened = TrajectorySessionLedger::Open(LedgerOptions(root));
    REQUIRE(opened.has_value());
    TrajectorySessionLedger& ledger = *opened;

    const std::string source_id = ledger.session_id();
    ledger.RecordTitleChanged("主线架构改造", "");

    std::vector<api::Message> history;
    AppendClosedTurn(ledger, "turn-1", "第一轮:梳理接口", "第一轮答复", history);
    AppendClosedTurn(ledger, "turn-2", "第二轮:落地状态机", "第二轮答复", history);

    // 在 turn-2 与 turn-3 之间挂一枚活跃(非终态)V3 Goal 并附带一条 fresh=true 证据:
    //   - 切到 turn-2(--at -1)时切点包含该活跃 Goal -> 派生 Paused Goal;
    //   - 切到 turn-1(--at turn-1)时切点早于该 Goal -> 无本场 Goal,且 ProjectGoalLineage 遇 fork 边断链!
    std::string source_goal_id;
    {
        runtime::goal::GoalService goal_svc(ledger.v3_main_writer(), {ledger.session_dir()});
        runtime::goal::GoalStateSnapshot draft;
        draft.objective = "完成全部重构且测试全绿";
        draft.lifecycle = runtime::goal::GoalLifecycle::Active;
        runtime::goal::GoalEvidenceRef ev;
        ev.id = "ev-1";
        ev.kind = "command_exit";
        ev.source = runtime::goal::GoalEvidenceSource::ToolAction;
        ev.source_ref = "act-1";
        ev.session_id = source_id;
        ev.run_id = "run-1";
        ev.content_sha256 = std::string(64, 'a');
        ev.fresh = true;
        draft.evidence_refs.push_back(std::move(ev));
        const auto created = goal_svc.CreateGoal(std::move(draft), nlohmann::json{});
        REQUIRE_MESSAGE(created.ok, (created.error_code + " " + created.error_message));
        REQUIRE(goal_svc.current() != nullptr);
        source_goal_id = goal_svc.current()->goal_id;
    }

    AppendClosedTurn(ledger, "turn-3", "第三轮:尝试激进写法", "第三轮答复", history);

    // 模拟忙时 turn-4 已开始但尚未收口:测试 --stay 无阻塞分叉自动剔除 turn-4!
    auto inflight_bridge =
        ledger.NewTurnBridge(TrajectoryTurnBridge::Identity{"anthropic", "anthropic", "terminal"});
    REQUIRE(inflight_bridge != nullptr);
    inflight_bridge->BeginTurn("turn-4", "external_user");
    inflight_bridge->RecordInput(UserMsg("第四轮正在跑一半..."));

    // 1) --stay + --at -1(相对于 3 个已收口轮回退 1 轮 -> 切到 turn-2,保留 2 轮 = 4 条消息)。
    trajectory::SessionManager::ForkRequest stay_req;
    stay_req.cut_turn_spec = "-1";
    stay_req.switch_active = false;
    const auto stay_fork = ledger.ForkSession(stay_req);
    REQUIRE_MESSAGE(stay_fork.outcome.ok(),
                    (stay_fork.outcome.error_code + ": " + stay_fork.outcome.message));
    CHECK_FALSE(stay_fork.outcome.active_switched);
    CHECK(ledger.session_id() == source_id);  // 源场句柄毫发无损
    CHECK(stay_fork.outcome.cut_turn_id == "turn-2");
    CHECK(stay_fork.outcome.turns_kept == 2);
    CHECK(stay_fork.history.size() == 4);
    CHECK(stay_fork.outcome.effective_title == "主线架构改造 (fork)");
    CHECK_FALSE(stay_fork.forked_goal_id.empty());

    // 核验派生新场的 V3 文件完整性、Paused Goal 契约与 ProjectGoalLineage 断链。
    const std::filesystem::path forked_dir =
        ledger.session_dir().parent_path() / stay_fork.outcome.new_session_id;
    const auto forked_stream = trajectory::v3::FindV3SessionStream(forked_dir);
    REQUIRE(forked_stream.has_value());
    const auto verified = trajectory::v3::VerifyV3File(*forked_stream);
    CHECK_MESSAGE(verified.ok, (verified.error_code + " " + verified.message));

    const auto forked_v3 = trajectory::v3::ReadV3Ledger(*forked_stream);
    REQUIRE(forked_v3.has_value());
    const auto forked_goal = runtime::goal::ProjectGoalState(*forked_v3, forked_dir);
    REQUIRE(forked_goal.has_goal);
    CHECK(forked_goal.snapshot.session_id == stay_fork.outcome.new_session_id);
    CHECK(forked_goal.snapshot.session_id != source_id);
    CHECK(forked_goal.snapshot.lifecycle == runtime::goal::GoalLifecycle::Paused);
    CHECK(forked_goal.snapshot.parent_goal_id == source_goal_id);
    REQUIRE(forked_goal.snapshot.evidence_refs.size() == 1);
    CHECK_FALSE(forked_goal.snapshot.evidence_refs[0].fresh);

    // ProjectGoalLineage 必须识别新场自身已派生 Paused Goal(且若无本场 Goal 也绝不跨 start_reason="fork" 偷拉源场 Active Goal)。
    const auto lineage = runtime::goal::ProjectGoalLineage(forked_dir);
    CHECK(lineage.found);
    CHECK(lineage.projection.snapshot.goal_id == stay_fork.forked_goal_id);
    CHECK(lineage.projection.snapshot.lifecycle == runtime::goal::GoalLifecycle::Paused);

    // 收尾源场的在飞 turn-4,再测显式 --at turn-1(切点早于 Goal 创建时刻!) + switch_active=true 切换当前活动会话:
    // 顺带验证切到 turn-1 时新场无本场 Goal,且 ProjectGoalLineage 遇 start_reason="fork" 绝不向上偷拉源场 Active Goal!
    inflight_bridge->EndTurn(/*succeeded=*/false, /*cancelled=*/true, "cancelled");

    trajectory::SessionManager::ForkRequest switch_req;
    switch_req.cut_turn_spec = "turn-1";
    switch_req.title_override = "从第一轮重来";
    switch_req.switch_active = true;
    const auto switched = ledger.ForkSession(switch_req);
    REQUIRE_MESSAGE(switched.outcome.ok(),
                    (switched.outcome.error_code + ": " + switched.outcome.message));
    CHECK(switched.outcome.active_switched);
    CHECK(ledger.session_id() == switched.outcome.new_session_id);
    CHECK(switched.outcome.cut_turn_id == "turn-1");
    CHECK(switched.outcome.turns_kept == 1);
    CHECK(switched.history.size() == 2);
    CHECK(switched.outcome.effective_title == "从第一轮重来");
    CHECK(switched.forked_goal_id.empty());
    CHECK_FALSE(runtime::goal::ProjectGoalLineage(ledger.session_dir()).found);
}

TEST_CASE("CreateDetachedForkWorktree: 无 chdir 独立建房与失败回滚") {
    const auto before_cwd = std::filesystem::current_path();
    const auto fake_repo = FreshRoot("fork-worktree");

    std::vector<std::vector<std::string>> seen_git_args;
    const cli::GitRunner fake_git = [&](const cli::GitCommand& cmd) -> cli::GitCommandResult {
        seen_git_args.push_back(cmd.args);
        if (!cmd.args.empty() && cmd.args[0] == "rev-parse" && cmd.args.size() >= 2 &&
            cmd.args[1] == "--git-common-dir") {
            return {0, (fake_repo / ".git").generic_string() + "\n", ""};
        }
        if (!cmd.args.empty() && cmd.args[0] == "rev-parse" && cmd.args.size() >= 2 &&
            cmd.args[1] == "--show-toplevel") {
            return {0, fake_repo.generic_string() + "\n", ""};
        }
        if (!cmd.args.empty() && cmd.args[0] == "rev-parse") {
            return {0, "0123456789abcdef0123456789abcdef01234567\n", ""};
        }
        if (!cmd.args.empty() && cmd.args[0] == "symbolic-ref") {
            return {0, "main\n", ""};
        }
        if (!cmd.args.empty() && cmd.args[0] == "status") {
            return {0, " M README.md\n", ""};  // 模拟源工作区有未提交修改 -> source_dirty=true
        }
        if (!cmd.args.empty() && cmd.args[0] == "worktree" && cmd.args.size() >= 2 &&
            cmd.args[1] == "add") {
            std::error_code ec;
            std::filesystem::create_directories(cmd.args.end()[-2], ec);
            return {0, "", ""};
        }
        return {0, "", ""};
    };

    const cli::ForkWorktree wt = cli::CreateDetachedForkWorktree(fake_repo, fake_git);
    CHECK_MESSAGE(wt.ok, wt.error);
    CHECK(wt.source_dirty);
    CHECK(wt.name.rfind("fork-", 0) == 0);
    CHECK(wt.branch.rfind("worktree/fork-", 0) == 0);
    // 铁律:绝不改变当前进程的工作目录!
    CHECK(std::filesystem::current_path() == before_cwd);

    cli::RollbackDetachedForkWorktree(wt, fake_git);
    CHECK(std::filesystem::current_path() == before_cwd);
}
