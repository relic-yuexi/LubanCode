// 后台子代理结果在主回合步边界(step_index > 0)自动回流与准入阻断保账的单元
// 测试:复现真机"同一回合内调 agent_watch 等完两只后台子代理,却始终收不到
// 结论而误判重派 foreground"的完整路径,并验证前置钩子阻断时不丢待投递结论。
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <expected>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "agent/agent.hpp"
#include "api/backend.hpp"
#include "api/types.hpp"
#include "app/turn_runner.hpp"
#include "cli/context_tracker.hpp"
#include "cli/theme.hpp"
#include "cli/transcript.hpp"
#include "hooks/dispatcher.hpp"
#include "hooks/middleware.hpp"
#include "runtime/id_authority.hpp"
#include "runtime/turn_event_adapter.hpp"
#include "tools/agent_tool.hpp"
#include "tools/agent_watch_tool.hpp"
#include "tools/registry.hpp"
#include "tools/todo_tool.hpp"
#include "tools/tool.hpp"

using namespace lubancode;

namespace {

using ScriptedCall = std::tuple<std::string, std::string, std::string>;

std::vector<api::StreamEvent> BatchScript(const std::vector<ScriptedCall>& calls) {
    std::vector<api::StreamEvent> events;
    events.push_back(api::MessageStart{"msg", "model"});
    for (std::size_t i = 0; i < calls.size(); ++i) {
        events.push_back(api::ToolUseStart{static_cast<int>(i), std::get<0>(calls[i]), std::get<1>(calls[i])});
        events.push_back(api::ToolUseInputDelta{static_cast<int>(i), std::get<2>(calls[i])});
        events.push_back(api::ContentBlockDone{static_cast<int>(i)});
    }
    events.push_back(api::MessageDone{"tool_use", api::Usage{}});
    return events;
}

std::vector<api::StreamEvent> TextScript(const std::string& text) {
    return {
        api::MessageStart{"msg", "model"},
        api::TextDelta{text},
        api::ContentBlockDone{0},
        api::MessageDone{"end_turn", api::Usage{}},
    };
}

class ScriptedBackend : public api::Backend {
public:
    std::vector<std::vector<api::StreamEvent>> scripts;
    std::vector<api::Request> captured_requests;

    std::expected<void, api::Error> send_stream(
        const api::Request& request, const std::function<void(const api::StreamEvent&)>& on_event,
        const std::atomic<bool>* /*cancel*/ = nullptr) override {
        captured_requests.push_back(request);
        const std::size_t idx = captured_requests.size() - 1;
        if (idx >= scripts.size()) {
            return std::unexpected(api::Error{api::ErrorKind::Api, "ScriptedBackend: 脚本耗尽", 0});
        }
        for (const auto& event : scripts[idx]) {
            on_event(event);
        }
        return {};
    }
};

class GatedReplyBackend : public api::Backend {
public:
    GatedReplyBackend(std::string reply, const std::atomic<bool>* release_gate = nullptr)
        : reply_(std::move(reply)), release_gate_(release_gate) {}

    std::expected<void, api::Error> send_stream(
        const api::Request& /*request*/, const std::function<void(const api::StreamEvent&)>& on_event,
        const std::atomic<bool>* /*cancel*/ = nullptr) override {
        if (release_gate_ != nullptr) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!release_gate_->load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        for (const auto& event : TextScript(reply_)) {
            on_event(event);
        }
        return {};
    }

private:
    std::string reply_;
    const std::atomic<bool>* release_gate_ = nullptr;
};

// 同步栅栏工具:先放行后台子代理完成门,再等全部后台子代理进终态后返回,确定性
// 复现"工具执行期间两只后台子代理双双完工,紧接着进入下一步请求边界(step_index > 0)"。
class WaitAllSubagentsSettledTool : public tools::Tool {
public:
    WaitAllSubagentsSettledTool(tools::AgentTool& agent_tool, std::atomic<bool>& release_gate)
        : agent_tool_(agent_tool), release_gate_(release_gate) {}

    std::string name() const override { return "wait_settled_barrier"; }
    std::string description() const override { return "测试用后台任务收敛栅栏"; }
    nlohmann::json input_schema() const override {
        return nlohmann::json{{"type", "object"}, {"properties", nlohmann::json::object()}};
    }

    Result execute(const nlohmann::json& /*input*/) override {
        release_gate_.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (agent_tool_.HasRunningTasks() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (agent_tool_.HasRunningTasks()) {
            return Result::Error("等待后台子代理收敛超时");
        }
        tools::AgentWatchTool watch(&agent_tool_, 0);
        return watch.execute(nlohmann::json{{"task_ids", nlohmann::json::array({1, 2})}});
    }

private:
    tools::AgentTool& agent_tool_;
    std::atomic<bool>& release_gate_;
};

std::string FlattenUserText(const api::Request& request) {
    std::string all;
    for (const auto& message : request.messages) {
        if (message.role != api::Role::User) {
            continue;
        }
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<api::TextBlock>(&block)) {
                all += text->text;
                all += "\n";
            }
        }
    }
    return all;
}

}  // namespace

TEST_CASE("RunTurn 步间回流:同回合等完两只后台子代理后下一步当场收到完整结论且不重投") {
    ScriptedBackend main_backend;
    tools::ToolRegistry sub_registry;
    ScriptedBackend unused_fg_backend;

    auto agent_tool = std::make_unique<tools::AgentTool>(unused_fg_backend, sub_registry, "/work/dir");
    tools::AgentTool* agent_tool_ptr = agent_tool.get();
    std::atomic<int> detached_seq{0};
    std::atomic<bool> release_subagents{false};
    agent_tool_ptr->SetDetachedBackendFactory([&detached_seq, &release_subagents]() {
        const int n = ++detached_seq;
        tools::DetachedAgentBackend detached;
        detached.backend = std::make_unique<GatedReplyBackend>(
            n == 1 ? "子代理甲的完整结论: LLM 入口在 AgentLoop::Run"
                   : "子代理乙的完整结论: 工具调度在 RunOneTool",
            &release_subagents);
        return detached;
    });

    tools::ToolRegistry main_registry;
    main_registry.Register(std::move(agent_tool));
    main_registry.Register(std::make_unique<WaitAllSubagentsSettledTool>(*agent_tool_ptr, release_subagents));

    agent::AgentProfile main_profile;
    main_profile.request.model = "model";
    main_profile.system_prompt = "system";
    main_profile.runtime.max_steps_per_turn = 8;
    agent::Agent loop(main_backend, main_registry, std::move(main_profile));
    bool base_inbox_polled = false;
    {
        agent::AgentWiring pre_wiring;
        pre_wiring.inbox = [&base_inbox_polled]() -> std::optional<api::Message> {
            base_inbox_polled = true;
            return std::nullopt;
        };
        loop.SetWiring(std::move(pre_wiring));
    }

    main_backend.scripts = {
        BatchScript({
            {"u_ag_1", "agent",
             R"({"title":"主链路摸排","prompt":"查主 Agent LLM 链路","agent_type":"Explore","execution_mode":"background"})"},
            {"u_ag_2", "agent",
             R"({"title":"工具链摸排","prompt":"查工具执行链路","agent_type":"Explore","execution_mode":"background"})"},
        }),
        BatchScript({
            {"u_wait", "wait_settled_barrier", "{}"},
        }),
        TextScript("已汇总甲乙两份结论"),
    };

    std::set<std::string> session_allowed;
    cli::ContextTracker tracker(128000);
    std::vector<cli::TranscriptItem> transcript;
    auto todos = std::make_shared<tools::TodoListState>();
    std::atomic<bool> expanded{false};
    runtime::TurnEventAdapter adapter("t-reflow", runtime::ProcessIdAuthority());

    int midturn_drain_callbacks = 0;
    std::vector<int> callback_seen_ids;

    app::TurnContext ctx;
    ctx.loop = &loop;
    ctx.user_input = "并行摸排两处链路并汇总";
    ctx.auto_confirm = true;
    ctx.always_allowed_tools = &session_allowed;
    ctx.theme = cli::Theme{};
    ctx.context_tracker = &tracker;
    ctx.registry = &main_registry;
    ctx.is_console = false;
    ctx.transcript = &transcript;
    ctx.todo_state = todos;
    ctx.transcript_expanded = &expanded;
    ctx.completion_agent = agent_tool_ptr;
    ctx.before_drain_completions = [&](bool mid_turn) {
        if (mid_turn) {
            ++midturn_drain_callbacks;
            callback_seen_ids = agent_tool_ptr->UndeliveredCompletionTaskIds();
        }
    };
    ctx.silent = true;
    ctx.turn_events = &adapter;

    const app::RunTurnResult result = app::RunTurn(std::move(ctx));
    REQUIRE(result.status == 0);
    REQUIRE(main_backend.captured_requests.size() == 3);

    // 原生接线仍在且回合结束后恢复:base_inbox 在步边界被轮询过。
    CHECK(base_inbox_polled);

    // 第 3 次请求(wait_settled_barrier 返回后的 step_index=2)已携带两份后台子代理结论。
    const std::string step2_text = FlattenUserText(main_backend.captured_requests[2]);
    CHECK(step2_text.find("不可信参考资料") != std::string::npos);
    CHECK(step2_text.find("[后台子代理结果 #1") != std::string::npos);
    CHECK(step2_text.find("子代理甲的完整结论: LLM 入口在 AgentLoop::Run") != std::string::npos);
    CHECK(step2_text.find("[后台子代理结果 #2") != std::string::npos);
    CHECK(step2_text.find("子代理乙的完整结论: 工具调度在 RunOneTool") != std::string::npos);

    // 旁听钩子在 delivered 翻真前触发,能读到 {1, 2}。
    CHECK(midturn_drain_callbacks == 1);
    CHECK(callback_seen_ids == std::vector<int>{1, 2});

    // 投递账已清零:回合结束回到空闲主循环时不会再空起第二轮回流。
    CHECK_FALSE(agent_tool_ptr->HasUndeliveredCompletions());
    CHECK(agent_tool_ptr->DrainCompletionNotices().empty());

    // RunTurn 退出后还原了 loop 的 inbox,再调旧 inbox 不会悬垂解引用局部栈帧。
    base_inbox_polled = false;
    REQUIRE(loop.wiring().inbox != nullptr);
    CHECK_FALSE(loop.wiring().inbox().has_value());
    CHECK(base_inbox_polled);
}

TEST_CASE("RunTurn 准入阻断保账:PreUser 阻断本轮时不消费待投递的后台子代理结论") {
    ScriptedBackend main_backend;
    tools::ToolRegistry sub_registry;
    ScriptedBackend unused_fg_backend;

    tools::AgentTool agent_tool(unused_fg_backend, sub_registry, "/work/dir");
    agent_tool.SetDetachedBackendFactory([]() {
        tools::DetachedAgentBackend detached;
        detached.backend = std::make_unique<GatedReplyBackend>("不可丢失的后台结论正文");
        return detached;
    });

    const tools::Tool::Result launched = agent_tool.execute(
        nlohmann::json{{"title", "后台探针"}, {"prompt", "查"}, {"execution_mode", "background"}});
    REQUIRE_FALSE(launched.is_error);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (agent_tool.HasRunningTasks() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE_FALSE(agent_tool.HasRunningTasks());
    REQUIRE(agent_tool.HasUndeliveredCompletions());

    // 配一只 PreUser 拒绝中间件:本轮在准入口被拦下,模型零请求。
    hooks::middleware::MiddlewarePool pool;
    hooks::middleware::MiddlewareDefinition deny_def;
    deny_def.point = hooks::middleware::HookPoint::PreUser;
    deny_def.name = "test.block_user";
    deny_def.layer = hooks::middleware::SourceLayer::Builtin;
    deny_def.source_label = "builtin";
    deny_def.implementation_ref = "builtin.test.block_user";
    deny_def.builtin = [](const hooks::middleware::InvocationCtx&, const nlohmann::json&,
                          hooks::middleware::NextCall&) {
        return hooks::middleware::HandlerReturn::Denied("blocked_for_test", "测试阻断本轮");
    };
    pool.AddDefinition(std::move(deny_def));
    auto published = pool.Publish();
    REQUIRE(published.has_value());
    hooks::HookDispatcher blocking_dispatcher;
    blocking_dispatcher.SetMiddleware(
        std::make_shared<hooks::middleware::MiddlewareDispatcher>(std::move(*published)));

    tools::ToolRegistry main_registry;
    agent::AgentProfile loop_profile;
    loop_profile.request.model = "model";
    loop_profile.system_prompt = "system";
    loop_profile.runtime.max_steps_per_turn = 4;
    agent::Agent loop(main_backend, main_registry, std::move(loop_profile));
    std::set<std::string> session_allowed;
    cli::ContextTracker tracker(128000);
    std::vector<cli::TranscriptItem> transcript;
    auto todos = std::make_shared<tools::TodoListState>();
    std::atomic<bool> expanded{false};
    runtime::TurnEventAdapter adapter("t-blocked", runtime::ProcessIdAuthority());

    bool drain_callback_fired = false;
    {
        app::TurnContext blocked_ctx;
        blocked_ctx.loop = &loop;
        blocked_ctx.user_input = "被拦截的输入";
        blocked_ctx.auto_confirm = true;
        blocked_ctx.always_allowed_tools = &session_allowed;
        blocked_ctx.theme = cli::Theme{};
        blocked_ctx.context_tracker = &tracker;
        blocked_ctx.registry = &main_registry;
        blocked_ctx.hook_dispatcher = &blocking_dispatcher;
        blocked_ctx.is_console = false;
        blocked_ctx.transcript = &transcript;
        blocked_ctx.todo_state = todos;
        blocked_ctx.transcript_expanded = &expanded;
        blocked_ctx.completion_agent = &agent_tool;
        blocked_ctx.before_drain_completions = [&](bool) { drain_callback_fired = true; };
        blocked_ctx.silent = true;
        blocked_ctx.turn_events = &adapter;

        const app::RunTurnResult blocked_res = app::RunTurn(std::move(blocked_ctx));
        CHECK(blocked_res.status == 0);
        CHECK(main_backend.captured_requests.empty());
        CHECK_FALSE(drain_callback_fired);
    }

    // 关键断言:阻断轮没有偷走后台子代理的完成通知,下一轮正常请求仍能完整收到。
    REQUIRE(agent_tool.HasUndeliveredCompletions());

    main_backend.scripts = {TextScript("收到后台结论")};
    runtime::TurnEventAdapter next_adapter("t-pass", runtime::ProcessIdAuthority());
    app::TurnContext pass_ctx;
    pass_ctx.loop = &loop;
    pass_ctx.user_input = "放行的下一轮输入";
    pass_ctx.auto_confirm = true;
    pass_ctx.always_allowed_tools = &session_allowed;
    pass_ctx.theme = cli::Theme{};
    pass_ctx.context_tracker = &tracker;
    pass_ctx.registry = &main_registry;
    pass_ctx.is_console = false;
    pass_ctx.transcript = &transcript;
    pass_ctx.todo_state = todos;
    pass_ctx.transcript_expanded = &expanded;
    pass_ctx.completion_agent = &agent_tool;
    pass_ctx.before_drain_completions = [&](bool mid_turn) {
        CHECK_FALSE(mid_turn);
        drain_callback_fired = true;
    };
    pass_ctx.silent = true;
    pass_ctx.turn_events = &next_adapter;

    const app::RunTurnResult pass_res = app::RunTurn(std::move(pass_ctx));
    REQUIRE(pass_res.status == 0);
    REQUIRE(main_backend.captured_requests.size() == 1);
    CHECK(drain_callback_fired);
    CHECK_FALSE(agent_tool.HasUndeliveredCompletions());
    const std::string pass_text = FlattenUserText(main_backend.captured_requests[0]);
    CHECK(pass_text.find("不可丢失的后台结论正文") != std::string::npos);
}
