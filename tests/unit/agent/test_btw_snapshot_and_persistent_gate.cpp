// /btw 前缀快照与 Persistent 同轮防早停守门器单测(Persistent/Btw/Fork 设计单 §三/§四)。

#include <doctest/doctest.h>

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "agent/agent.hpp"
#include "agent/btw_snapshot.hpp"
#include "agent/persistent_stop_gate.hpp"
#include "agent/prompt_assembler.hpp"
#include "agent/turn_harness.hpp"
#include "api/backend.hpp"
#include "api/types.hpp"
#include "tools/registry.hpp"
#include "tools/todo_tool.hpp"

using namespace lubancode;

namespace {

api::Message MakeUserText(std::string text) {
    api::Message msg;
    msg.role = api::Role::User;
    msg.content.push_back(api::TextBlock{std::move(text)});
    return msg;
}

api::Message MakeAssistantText(std::string text) {
    api::Message msg;
    msg.role = api::Role::Assistant;
    msg.content.push_back(api::TextBlock{std::move(text)});
    return msg;
}

api::Message MakeAssistantToolUse(std::string id, std::string name,
                                  nlohmann::json input = nlohmann::json::object()) {
    api::Message msg;
    msg.role = api::Role::Assistant;
    msg.content.push_back(api::ToolUseBlock{std::move(id), std::move(name), std::move(input)});
    return msg;
}

api::Message MakeUserToolResult(std::string id, std::string content = "ok", bool is_error = false) {
    api::Message msg;
    msg.role = api::Role::User;
    api::ToolResultBlock tr;
    tr.tool_use_id = std::move(id);
    tr.content = std::move(content);
    tr.is_error = is_error;
    msg.content.push_back(std::move(tr));
    return msg;
}

}  // namespace

TEST_CASE("ClosedPrefixMessageCount: 截齐尾部悬空 tool_use 保证三家 wire 合法") {
    std::vector<api::Message> history;
    CHECK(agent::ClosedPrefixMessageCount(history) == 0);

    history.push_back(MakeUserText("第一步做什么?"));
    history.push_back(MakeAssistantText("先读文件。"));
    CHECK(agent::ClosedPrefixMessageCount(history) == 2);

    // 悬空 tool_use:回退到它之前的闭合边界 2。
    history.push_back(MakeAssistantToolUse("call-1", "read_file", {{"path", "a.cpp"}}));
    CHECK(agent::ClosedPrefixMessageCount(history) == 2);

    // 配齐 tool_result:推进到 4。
    history.push_back(MakeUserToolResult("call-1", "int main() {}"));
    CHECK(agent::ClosedPrefixMessageCount(history) == 4);

    // 一次发两枚 tool_use,只回了第一枚:仍回退到 4。
    api::Message dual;
    dual.role = api::Role::Assistant;
    dual.content.push_back(api::ToolUseBlock{"call-2", "read_file", {{"path", "b.cpp"}}});
    dual.content.push_back(api::ToolUseBlock{"call-3", "read_file", {{"path", "c.cpp"}}});
    history.push_back(std::move(dual));
    history.push_back(MakeUserToolResult("call-2", "ok"));
    CHECK(agent::ClosedPrefixMessageCount(history) == 4);

    history.push_back(MakeUserToolResult("call-3", "ok"));
    CHECK(agent::ClosedPrefixMessageCount(history) == 7);
}

TEST_CASE("BuildBtwRequestFromBase: 保持 system/tools/prompt_cache_key 并按三家 wire 追加旁路提问") {
    api::Request base;
    base.model = "claude-sonnet-4-6";
    base.system = "宿主系统指令";
    base.prompt_cache_key = "lubancode-sess-1";
    base.tools.push_back(api::ToolDefinition{"read_file", "read", nlohmann::json::object()});
    base.messages.push_back(MakeUserText("修这个 bug"));
    base.messages.push_back(MakeAssistantToolUse("call-1", "read_file"));
    base.messages.push_back(MakeUserToolResult("call-1", "content"));
    // 故意挂一条未闭合悬空 tool_use 验自动截齐。
    base.messages.push_back(MakeAssistantToolUse("call-2", "edit_file"));

    // anthropic:末条闭合消息是含 ToolResultBlock 的 User,追加到同一 User 容器保严格交替。
    const api::Request anth = agent::BuildBtwRequestFromBase(base, "anthropic", "这个函数复杂度多少?");
    CHECK(anth.system == "宿主系统指令");
    CHECK(anth.prompt_cache_key == "lubancode-sess-1");
    CHECK(anth.tools.size() == 1);
    REQUIRE(anth.messages.size() == 3);
    REQUIRE(anth.messages.back().role == api::Role::User);
    REQUIRE(anth.messages.back().content.size() == 2);
    const auto* anth_tail = std::get_if<api::TextBlock>(&anth.messages.back().content.back());
    REQUIRE(anth_tail != nullptr);
    CHECK(anth_tail->text.find("这个函数复杂度多少?") != std::string::npos);

    // chat / responses:末条含 ToolResultBlock 时另起一条独立 Role::User 消息。
    const api::Request chat = agent::BuildBtwRequestFromBase(base, "chat", "顺便问下返回值");
    REQUIRE(chat.messages.size() == 4);
    CHECK(chat.messages.back().role == api::Role::User);
    const auto* chat_tail = std::get_if<api::TextBlock>(&chat.messages.back().content.back());
    REQUIRE(chat_tail != nullptr);
    CHECK(chat_tail->text.find("顺便问下返回值") != std::string::npos);

    const api::Request resp = agent::BuildBtwRequestFromBase(base, "responses", "顺便问下异常安全性");
    REQUIRE(resp.messages.size() == 4);
    CHECK(resp.messages.back().role == api::Role::User);
}

TEST_CASE("EvaluatePersistentStopGate: 七条判定铁律全覆盖") {
    // 规则 7:普通问答(无未完 todo、无未验证写入) -> 零催续直接放行。
    {
        agent::PersistentTurnFacts facts;
        facts.tool_calls_in_last_round = 0;
        const auto v = agent::EvaluatePersistentStopGate(facts);
        CHECK_FALSE(v.should_continue);
        CHECK(v.reason == agent::PersistentGateReason::StopCleanComplete);
    }

    // 规则 5:todo_write 仍有未完成项 -> 拦截续跑并点名剩余项。
    {
        agent::PersistentTurnFacts facts;
        facts.tool_calls_in_last_round = 2;
        facts.open_todo_summaries = {"[in_progress] 补齐单测", "[pending] 跑 ctest"};
        const auto v = agent::EvaluatePersistentStopGate(facts);
        CHECK(v.should_continue);
        CHECK(v.reason == agent::PersistentGateReason::ContinueOpenTodos);
        CHECK(v.nudge_prompt.find("补齐单测") != std::string::npos);
    }

    // 规则 6:写文件后尚未验证 -> 催续一次;verify_nudge_already_sent=true 后不再重催。
    {
        agent::PersistentTurnFacts facts;
        facts.tool_calls_in_last_round = 1;
        facts.unverified_writes_in_turn = true;
        const auto first = agent::EvaluatePersistentStopGate(facts);
        CHECK(first.should_continue);
        CHECK(first.reason == agent::PersistentGateReason::ContinueUnverifiedWrites);

        facts.verify_nudge_already_sent = true;
        const auto second = agent::EvaluatePersistentStopGate(facts);
        CHECK_FALSE(second.should_continue);
        CHECK(second.reason == agent::PersistentGateReason::StopCleanComplete);
    }

    // 规则 4:零进展即时熔断(上一轮刚催续过,本轮 0 工具调用即 end_turn -> 立即停,即使仍有 todo)。
    {
        agent::PersistentTurnFacts facts;
        facts.last_round_was_persistent_nudge = true;
        facts.tool_calls_in_last_round = 0;
        facts.open_todo_summaries = {"[in_progress] 卡住的任务"};
        const auto v = agent::EvaluatePersistentStopGate(facts);
        CHECK_FALSE(v.should_continue);
        CHECK(v.reason == agent::PersistentGateReason::StopNoToolProgressAfterNudge);
    }

    // 规则 2:末轮调过 ask_user -> 立即交回用户,绝不催续。
    {
        agent::PersistentTurnFacts facts;
        facts.asked_user_in_last_round = true;
        facts.tool_calls_in_last_round = 1;
        facts.open_todo_summaries = {"[in_progress] 等用户拍板"};
        const auto v = agent::EvaluatePersistentStopGate(facts);
        CHECK_FALSE(v.should_continue);
        CHECK(v.reason == agent::PersistentGateReason::StopAskedUser);
    }

    // 规则 3:达到同轮 max_nudges 上限 -> 放行停轮。
    {
        agent::PersistentTurnFacts facts;
        facts.nudges_used = 4;
        facts.max_nudges = 4;
        facts.tool_calls_in_last_round = 3;
        facts.open_todo_summaries = {"[pending] 还有活"};
        const auto v = agent::EvaluatePersistentStopGate(facts);
        CHECK_FALSE(v.should_continue);
        CHECK(v.reason == agent::PersistentGateReason::StopMaxNudgesReached);
    }

    // 规则 1:取消 / 预算耗尽 / 墙钟余量 < 60s -> 立即放行停轮。
    {
        agent::PersistentTurnFacts facts;
        facts.open_todo_summaries = {"[in_progress] 还有活"};
        facts.remaining_wall_ms = 45000;
        const auto v = agent::EvaluatePersistentStopGate(facts);
        CHECK_FALSE(v.should_continue);
        CHECK(v.reason == agent::PersistentGateReason::StopCancelledOrBudget);
    }
}

TEST_CASE("HasUnverifiedWritesInSlice 与 HasHumanSteerInSlice: 历史切片事实提取") {
    std::vector<api::Message> history;
    history.push_back(MakeUserText("改代码并跑测试"));
    history.push_back(MakeAssistantToolUse("c1", "edit_file", {{"path", "x.cpp"}}));
    history.push_back(MakeUserToolResult("c1", "edited"));
    CHECK(agent::HasUnverifiedWritesInSlice(history, 0));

    // run_command 成功后写后未验清零。
    history.push_back(MakeAssistantToolUse("c2", "run_command", {{"command", "ctest"}}));
    history.push_back(MakeUserToolResult("c2", "100% tests passed"));
    CHECK_FALSE(agent::HasUnverifiedWritesInSlice(history, 0));

    // 再次写入又变回未验证。
    history.push_back(MakeAssistantToolUse("c3", "write_file", {{"path", "y.cpp"}}));
    history.push_back(MakeUserToolResult("c3", "written"));
    CHECK(agent::HasUnverifiedWritesInSlice(history, 0));

    // 真人排队消息识别。
    CHECK_FALSE(agent::HasHumanSteerInSlice(history, 0));
    history.push_back(MakeUserText("[用户排队消息]\n顺便把 z.cpp 也改了"));
    CHECK(agent::HasHumanSteerInSlice(history, 5));
}

TEST_CASE("DriveTurn + BuildPersistentContinuationSource: 同轮推进完未结 todo 后正常收口") {
    auto todo_state = std::make_shared<tools::TodoListState>();
    tools::ToolRegistry registry;
    registry.Register(std::make_unique<tools::TodoWriteTool>(todo_state));

    // 第 1 小轮:建两条 todo(一条 completed,一条 in_progress)后就偷懒 end_turn;
    // 第 2 小轮(被 PersistentStopGate 催续):把第二条标 completed 后 end_turn。
    struct LazyThenFinishBackend final : api::Backend {
        int call_count = 0;
        std::expected<void, api::Error> send_stream(
            const api::Request&,
            const std::function<void(const api::StreamEvent&)>& on_event,
            const std::atomic<bool>*) override {
            ++call_count;
            on_event(api::MessageStart{"msg-" + std::to_string(call_count), "mock-model"});
            if (call_count == 1) {
                on_event(api::ToolUseStart{0, "tu-1", "todo_write"});
                on_event(api::ToolUseInputDelta{
                    0, R"({"items":[{"content":"写实现","status":"completed"},{"content":"补验证","status":"in_progress"}]})"});
                on_event(api::ContentBlockDone{0});
                api::MessageDone done;
                done.stop_reason = "tool_use";
                on_event(done);
                return {};
            }
            if (call_count == 2) {
                on_event(api::TextDelta{"我已经写完第一部分了,先停一下。"});
                on_event(api::ContentBlockDone{0});
                api::MessageDone done;
                done.stop_reason = "end_turn";
                on_event(done);
                return {};
            }
            if (call_count == 3) {
                on_event(api::ToolUseStart{0, "tu-2", "todo_write"});
                on_event(api::ToolUseInputDelta{
                    0, R"({"items":[{"content":"写实现","status":"completed"},{"content":"补验证","status":"completed"}]})"});
                on_event(api::ContentBlockDone{0});
                api::MessageDone done;
                done.stop_reason = "tool_use";
                on_event(done);
                return {};
            }
            on_event(api::TextDelta{"全部待办均已完成。"});
            on_event(api::ContentBlockDone{0});
            api::MessageDone done;
            done.stop_reason = "end_turn";
            on_event(done);
            return {};
        }
    } backend;

    agent::AgentProfile profile;
    profile.request.model = "mock-model";
    profile.system_prompt = agent::ModeInstructionSegment(/*plan_mode=*/false, /*persistent_mode=*/true);
    CHECK(profile.system_prompt.find("Persistent") != std::string::npos);

    agent::Agent loop(backend, registry, std::move(profile));
    int nudges_fired = 0;

    agent::PersistentGateOptions gate_opts;
    gate_opts.agent = &loop;
    gate_opts.todo_state = todo_state;
    gate_opts.history_turn_start = 0;
    gate_opts.max_nudges = 4;
    gate_opts.on_nudge = [&nudges_fired](int idx, agent::PersistentGateReason reason,
                                         const std::string& prompt) {
        ++nudges_fired;
        CHECK(idx == 1);
        CHECK(reason == agent::PersistentGateReason::ContinueOpenTodos);
        CHECK(!prompt.empty());
    };

    agent::DriveOptions drive_opts;
    drive_opts.continuation = agent::BuildPersistentContinuationSource(std::move(gate_opts));

    agent::TurnWiring wiring;
    const agent::DriveReport report =
        agent::DriveTurn(loop, wiring, MakeUserText("请一次做完整个任务"), drive_opts);
    CHECK(report.ok);
    CHECK_FALSE(report.cancelled);
    CHECK(nudges_fired == 1);
    CHECK(backend.call_count == 4);
    CHECK(agent::CollectOpenTodoSummaries(*todo_state).empty());
}
