// T12-B/C/D/E(V3-GAP-07,SessionV3 旧设计清理单)compact 域门的接线册:
//   - C 回合关联:TrajectorySessionLedger::OpenMainTurnId 的活动主轮簿
//     (BeginTurn/EndTurn 之间才非空,idle 不伪造 parent);
//   - E hard trim 收口:AfterHardTrim 的 v3 路把损失落到 32/16/8/4 KiB
//     派生预览与 context.tool_previews.reduced 原子提交(原 artifact 不动、
//     调用/结果不拆散),最低档之后降档梯如实收场,重读结果全量文件也被
//     当前档位把住(不绕过最低档失败门槛)。
// 干跑(B)与竞争(C)的运行时面在 test_v3_compact_runtime.cpp;loop 的
// SendOverflow 相在 tests/unit/agent/test_loop.cpp;goal 泵的溢出门在
// tests/unit/app/test_goal_v3_commands.cpp。
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/agent.hpp"
#include "agent/compact.hpp"
#include "agent/tool_trace.hpp"
#include "api/anthropic/client.hpp"
#include "api/types.hpp"
#include "app/commands/session_commands.hpp"
#include "cli/theme.hpp"
#include "hooks/hash.hpp"
#include "runtime/trajectory_session.hpp"
#include "platform/paths.hpp"
#include "tools/path_utils.hpp"
#include "tools/registry.hpp"
#include "trajectory/v3/reader.hpp"
#include "trajectory/v3/result_store.hpp"
#include "trajectory/v3/writer.hpp"
#include "workspace/identity.hpp"

using namespace lubancode;
using lubancode::runtime::TrajectorySessionLedger;
using lubancode::runtime::TrajectoryTurnBridge;

namespace {

// 环境变量门卫:构造置值,析构还原(不漏开关状态给别的册)。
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
                     ("lubancode-v3-compact-gates-" + std::string(tag));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

TrajectorySessionLedger::Options LedgerOptions(const std::filesystem::path& root) {
    TrajectorySessionLedger::Options options;
    options.workspaces_root = root / "workspaces";
    options.workspace_root = root / "ws";
    options.workspace_identity = lubancode::workspace::MakeFallbackIdentity(root / "ws");
    options.launch_cwd = "D:/tmp/ws";
    options.lubancode_version = "0.26.238-test";
    options.v3_system_content = "你是 LubanCode,读写跑都走工具。";
    return options;
}

std::vector<nlohmann::json> ReadLines(const std::filesystem::path& stream) {
    std::vector<nlohmann::json> rows;
    std::ifstream file(stream, std::ios::binary);
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        rows.push_back(nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false));
        REQUIRE_FALSE(rows.back().is_discarded());
    }
    return rows;
}

// ---- 桥口同形的回合材料(与 test_v3_tool_message_preview 同款) ------------

api::Message UserMessage(const std::string& text) {
    api::Message message;
    message.role = api::Role::User;
    message.content.push_back(api::TextBlock{text});
    return message;
}

api::Message AssistantWithRunCommandCall(const std::string& call_id) {
    api::Message message;
    message.role = api::Role::Assistant;
    message.content.push_back(api::TextBlock{"我递归列一下目录。"});
    api::ToolUseBlock call;
    call.id = call_id;
    call.name = "run_command";
    call.input = nlohmann::json{{"command", "rg --files"}};
    message.content.push_back(std::move(call));
    return message;
}

api::Request MakeRequest(const std::string& system, const std::vector<api::Message>& messages) {
    api::Request request;
    request.model = "kimi-k2.6";
    request.system = system;
    request.messages = messages;
    return request;
}

agent::RequestPreparedContext PreparedContext() { return agent::RequestPreparedContext{}; }

api::Usage SampleUsage() {
    api::Usage usage;
    usage.input_tokens = 1180;
    usage.output_tokens = 24;
    return usage;
}

agent::ToolTraceEvent TraceEvent(agent::ToolTraceEventKind kind, const std::string& call_id) {
    agent::ToolTraceEvent event;
    event.kind = kind;
    event.tool_use_id = call_id;
    event.tool_name = "run_command";
    event.execution_id = "exec-" + call_id;
    event.effective_input_sha256 = "aaaa1111aaaa1111aaaa1111aaaa1111aaaa1111aaaa1111aaaa1111aaaa1111";
    event.effective_arguments = nlohmann::json{{"command", "rg --files"}};
    return event;
}

// ReplaceHistory 的落点:一只最小假后端 + Agent。
class StubBackend : public api::Backend {
public:
    std::expected<void, api::Error> send_stream(
        const api::Request&, const std::function<void(const api::StreamEvent&)>&,
        const std::atomic<bool>* = nullptr) override {
        return std::unexpected(api::Error{api::ErrorKind::Api, "stub", 0});
    }
};

// AfterHardTrim 压力相的最小材料包(梯子驱动只用 trajectory + agent)。
lubancode::app::CompactSessionInputs MakePressureInputs(cli::Theme& theme,
                                                        TrajectorySessionLedger& ledger,
                                                        agent::Agent& loop) {
    lubancode::app::CompactSessionInputs in;
    in.theme = &theme;
    in.trajectory = &ledger;
    in.agent = &loop;
    return in;
}

std::string FileSha(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return hooks::Sha256Hex(text);
}

}  // namespace

// ---------------------------------------------------------------------------
// T12-C:活动主轮簿——BeginTurn 后 OpenMainTurnId 给真号,EndTurn 后
// nullopt(粘账分得清在跑与收口);v2 场 nullopt。idle 手动压缩的
// parentTurnId 按"无活动主轮"落 null(接线层只认这只簿,不再从链上猜)。
// ---------------------------------------------------------------------------
TEST_CASE("T12-C OpenMainTurnId:在跑给真号,收口给 nullopt,v2 给 nullopt") {
    EnvGuard guard("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    const auto root = FreshRoot("open-main-turn");
    auto ledger = TrajectorySessionLedger::Open(LedgerOptions(root));
    REQUIRE(ledger.has_value());

    CHECK_FALSE(ledger->OpenMainTurnId().has_value());  // 没开过轮
    {
        auto bridge = ledger->NewTurnBridge({"moonshot", "openai-chat-completions", "terminal"});
        REQUIRE(bridge != nullptr);
        bridge->BeginTurn("turn-open-1", "external_user");
        const auto open = ledger->OpenMainTurnId();
        REQUIRE(open.has_value());
        CHECK(*open == "turn-open-1");
        bridge->EndTurn(/*ok=*/true, /*cancelled=*/false, "");
    }
    // 收口后:粘账(active_main_turn_id)还在,但"在跑"为假——idle 压缩
    // 不许拿它伪造 parent。
    CHECK_FALSE(ledger->OpenMainTurnId().has_value());
    CHECK(ledger->CloseSession("exit").error_code.empty());
}

// ---------------------------------------------------------------------------
// T12-E:AfterHardTrim 的 v3 收口——32/16/8/4 KiB 派生预览 + context
// 提交;原 artifact 不动;调不出原档的收场如实报错;梯尽(已在 4 KiB)
// 如实收场;重读全量文件按当前档把住。
// ---------------------------------------------------------------------------
TEST_CASE("T12-E hard trim 收口:降档提交换链,原 artifact 不动,梯尽如实") {
    EnvGuard guard("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    const auto root = FreshRoot("hard-trim");
    auto ledger = TrajectorySessionLedger::Open(LedgerOptions(root));
    REQUIRE(ledger.has_value());
    const std::filesystem::path stream =
        ledger->session_dir() / platform::Utf8ToPath(platform::PathToUtf8(
                                                    ledger->session_dir().filename()) + ".jsonl");
    auto* writer = ledger->v3_main_writer();
    REQUIRE(writer != nullptr);

    // 一轮巨肥工具结果:链上 tool 消息吃 32 KiB 预览,原文归 artifacts。
    const std::string fat = "HEAD-recursive-listing-begin\n" + std::string(300 * 1024, 'x') +
                            "\nTAIL-recursive-listing-end";
    std::string tool_message_id;
    {
        auto bridge = ledger->NewTurnBridge({"moonshot", "openai-chat-completions", "terminal"});
        REQUIRE(bridge != nullptr);
        bridge->BeginTurn("turn-1", "external_user");
        bridge->RecordInput(UserMessage("列出全部文件"));
        const std::string request_id = bridge->OnRequestPrepared(
            MakeRequest("SYSTEM-PREVIEW", {UserMessage("列出全部文件")}), PreparedContext());
        REQUIRE_FALSE(request_id.empty());
        bridge->OnRequestSent(request_id);
        bridge->OnUsageRecorded(request_id, SampleUsage(), /*reported_by_provider=*/true, "resp-1",
                               0, true, false);
        REQUIRE(bridge->OnOutputCompleted(request_id, AssistantWithRunCommandCall("call_fat"),
                                          "tool_calls", "resp-1"));
        bridge->OnToolTrace(TraceEvent(agent::ToolTraceEventKind::Scheduled, "call_fat"));
        agent::ToolTraceEvent started =
            TraceEvent(agent::ToolTraceEventKind::ExecutionStarted, "call_fat");
        started.outcome = agent::ToolOutcome::Succeeded;
        bridge->OnToolTrace(started);
        agent::ToolTraceEvent finished =
            TraceEvent(agent::ToolTraceEventKind::ExecutionFinished, "call_fat");
        finished.outcome = agent::ToolOutcome::Succeeded;
        finished.duration_ms = 42;
        finished.details = nlohmann::json{{"exit_code", 0}};
        bridge->OnToolTrace(finished);
        api::Message results;
        results.role = api::Role::User;
        api::ToolResultBlock result;
        result.tool_use_id = "call_fat";
        result.content = fat;
        results.content.push_back(result);
        const auto receipt = bridge->RewriteToolResultsForHistory(results);
        REQUIRE(receipt.status == lubancode::runtime::ToolResultsCommitReceipt::Status::Committed);
        bridge->OnToolResultsCommitted("batch-1", results);
        bridge->EndTurn(/*ok=*/true, /*cancelled=*/false, "");
        tool_message_id = writer->context().chain.back().message_ref;
    }
    REQUIRE(writer->context().preview_budget_bytes == 32768);

    // 原 artifact 的指纹(降档前后必须逐字节不动)。
    std::string artifact_sha;
    {
        auto opened = trajectory::v3::ReadV3Ledger(stream);
        REQUIRE(opened.has_value());
        const auto projection = trajectory::v3::ExpandResultPreview(
            *opened, ledger->session_dir(), tool_message_id);
        for (const auto& ref : projection.result_refs) {
            if (ref.value("kind", std::string()) != "result_metadata") {
                artifact_sha = FileSha(ledger->session_dir() /
                                       tools::Utf8ToPath(ref.value("path", std::string())));
            }
        }
        REQUIRE_FALSE(artifact_sha.empty());
    }

    StubBackend backend;
    tools::ToolRegistry registry;
    agent::Agent loop(backend, registry,
                      agent::AgentProfile{.request{.model = "test-model"}, .system_prompt = "sys"});
    cli::Theme theme;
    lubancode::app::CompactSessionInputs in = MakePressureInputs(theme, *ledger, loop);

    const auto trim_pressure = [&]() {
        agent::ContextPressure pressure;
        pressure.phase = agent::ContextPressure::Phase::AfterHardTrim;
        pressure.hard_truncated_results = true;
        pressure.window_tokens = 32768;
        lubancode::app::HandleContextPressure(pressure, in);
    };

    // 第一刀:32 → 16 KiB,派生预览换链,context.tool_previews.reduced 落账。
    trim_pressure();
    CHECK(writer->context().preview_budget_bytes == 16384);
    {
        auto rows = ReadLines(stream);
        int reduced = 0;
        for (const auto& row : rows) {
            if (row.value("kind", "") == "context.tool_previews.reduced") {
                ++reduced;
                CHECK(row["payload"]["oldPreviewBudget"] == 32768);
                CHECK(row["payload"]["newPreviewBudget"] == 16384);
                CHECK(row["payload"]["replacementRefs"].size() == 1);
            }
            if (row.value("messageId", "") ==
                writer->context().chain.back().message_ref) {
                // 派生消息:同 turn/step/action,sourceToolMessageRef 指原消息。
                CHECK(row.value("origin", "") == "context_runtime");
                CHECK(row.value("sourceToolMessageRef", "") == tool_message_id);
                CHECK(row["message"].value("role", "") == "tool");
            }
        }
        CHECK(reduced == 1);
    }
    // 链上换的是派生消息(原消息仍在档);投影(= ReplaceHistory 换进 loop
    // 的那份)的 tool 正文 ≤ 16 KiB。
    CHECK(writer->context().chain.back().message_ref != tool_message_id);
    {
        const auto projected = ledger->ProjectV3ContextHistory();
        REQUIRE(projected.has_value());
        bool found_short = false;
        for (const auto& message : *projected) {
            for (const auto& block : message.content) {
                if (const auto* text = std::get_if<api::ToolResultBlock>(&block)) {
                    found_short = true;
                    CHECK(text->content.size() <= 16384);
                }
            }
        }
        CHECK(found_short);
    }
    // 原 artifact 逐字节未动。
    {
        auto reopened = trajectory::v3::ReadV3Ledger(stream);
        REQUIRE(reopened.has_value());
        const auto projection = trajectory::v3::ExpandResultPreview(
            *reopened, ledger->session_dir(), tool_message_id);
        for (const auto& ref : projection.result_refs) {
            if (ref.value("kind", std::string()) != "result_metadata") {
                CHECK(FileSha(ledger->session_dir() /
                              tools::Utf8ToPath(ref.value("path", std::string()))) == artifact_sha);
            }
        }
    }

    // 第二、三刀:16 → 8 → 4 KiB。
    trim_pressure();
    CHECK(writer->context().preview_budget_bytes == 8192);
    trim_pressure();
    CHECK(writer->context().preview_budget_bytes == 4096);
    // 第四刀:已在最低档——降档梯如实收场,不再提交,不再降。
    trim_pressure();
    CHECK(writer->context().preview_budget_bytes == 4096);
    {
        auto rows = ReadLines(stream);
        int reduced = 0;
        for (const auto& row : rows) {
            if (row.value("kind", "") == "context.tool_previews.reduced") {
                ++reduced;
            }
        }
        CHECK(reduced == 3);
    }

    // 重读结果全量文件不能绕过当前(最低)档:新一轮巨肥结果的 tool 消息
    // 按当前 4 KiB 档出预览,原文不进上下文。
    {
        auto bridge = ledger->NewTurnBridge({"moonshot", "openai-chat-completions", "terminal"});
        REQUIRE(bridge != nullptr);
        bridge->BeginTurn("turn-2", "external_user");
        bridge->RecordInput(UserMessage("再读一遍全量"));
        const std::string request_id = bridge->OnRequestPrepared(
            MakeRequest("SYSTEM-PREVIEW", {UserMessage("再读一遍全量")}), PreparedContext());
        REQUIRE_FALSE(request_id.empty());
        bridge->OnRequestSent(request_id);
        bridge->OnUsageRecorded(request_id, SampleUsage(), /*reported_by_provider=*/true, "resp-2",
                               0, true, false);
        REQUIRE(bridge->OnOutputCompleted(request_id, AssistantWithRunCommandCall("call_reread"),
                                          "tool_calls", "resp-2"));
        bridge->OnToolTrace(TraceEvent(agent::ToolTraceEventKind::Scheduled, "call_reread"));
        agent::ToolTraceEvent started =
            TraceEvent(agent::ToolTraceEventKind::ExecutionStarted, "call_reread");
        started.outcome = agent::ToolOutcome::Succeeded;
        bridge->OnToolTrace(started);
        agent::ToolTraceEvent finished =
            TraceEvent(agent::ToolTraceEventKind::ExecutionFinished, "call_reread");
        finished.outcome = agent::ToolOutcome::Succeeded;
        finished.duration_ms = 7;
        finished.details = nlohmann::json{{"exit_code", 0}};
        bridge->OnToolTrace(finished);
        api::Message results;
        results.role = api::Role::User;
        api::ToolResultBlock result;
        result.tool_use_id = "call_reread";
        result.content = fat;
        results.content.push_back(result);
        const auto receipt = bridge->RewriteToolResultsForHistory(results);
        REQUIRE(receipt.status == lubancode::runtime::ToolResultsCommitReceipt::Status::Committed);
        bridge->OnToolResultsCommitted("batch-2", results);
        bridge->EndTurn(/*ok=*/true, /*cancelled=*/false, "");
    }
    {
        auto reloaded = trajectory::v3::ReadV3Ledger(stream);
        REQUIRE(reloaded.has_value());
        const auto* reread_line = reloaded->FindMessage(writer->context().chain.back().message_ref);
        REQUIRE(reread_line != nullptr);
        REQUIRE(reread_line->message.value("role", std::string()) == "tool");
        const auto content_it = reread_line->message.find("content");
        REQUIRE(content_it != reread_line->message.end());
        CHECK(content_it->get_ref<const std::string&>().size() <= 4096);
        // 中段原文不进上下文:头尾标记在,填充长串不在。
        const std::string& text = content_it->get_ref<const std::string&>();
        CHECK(text.find("HEAD-recursive-listing-begin") != std::string::npos);
        CHECK(text.find("TAIL-recursive-listing-end") != std::string::npos);
        CHECK(text.find(std::string(4096, 'x')) == std::string::npos);
    }
    CHECK(trajectory::v3::VerifyV3File(stream).ok);
    CHECK(ledger->CloseSession("exit").error_code.empty());
}

// ---------------------------------------------------------------------------
// T12-E 的最低档失败门槛:预览生成器在极小档上装不下必要来源时如实报
// preview_unrepresentable,不静默放行(§4.38/§4.17)。
// ---------------------------------------------------------------------------
TEST_CASE("T12-E 最低档失败门槛:装不下必要来源明报,不硬塞") {
    trajectory::v3::PreviewRequest request;
    request.max_preview_bytes = 50;  // 连说明区都装不下的档(极小档)
    trajectory::v3::PreviewChannel channel;
    channel.channel = "combined";
    channel.display_path = "artifacts/res-000001.combined.txt";
    channel.text = std::string(4096, 'z');
    channel.output_bytes = 4096;
    request.channels.push_back(std::move(channel));
    const auto preview = trajectory::v3::BuildToolPreview(request);
    CHECK(preview.preview_unrepresentable);
    CHECK(preview.text.size() <= 50);
}

TEST_CASE("OCA4MM 回归:v3 compact 单条纯文本出网、剥离 extra_body thinking,失败触发滞回防死循环") {
    EnvGuard guard("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    const auto root = FreshRoot("oca4mm-compact");
    auto ledger = TrajectorySessionLedger::Open(LedgerOptions(root));
    REQUIRE(ledger.has_value());

    // 复刻带签名思考 + 工具调用/结果的历史轮,保证压缩有净收益。
    {
        auto bridge = ledger->NewTurnBridge({"kiro", "anthropic-messages", "terminal"});
        REQUIRE(bridge != nullptr);
        bridge->BeginTurn("turn-1", "external_user");
        const std::string big_question(4000, 'q');
        bridge->RecordInput(UserMessage(big_question));
        const std::string req1 = bridge->OnRequestPrepared(
            MakeRequest("SYSTEM", {UserMessage(big_question)}), PreparedContext());
        REQUIRE_FALSE(req1.empty());
        bridge->OnRequestSent(req1);
        bridge->OnUsageRecorded(req1, SampleUsage(), true, "resp-1", 0, true, false);

        api::Message assistant_call;
        assistant_call.role = api::Role::Assistant;
        assistant_call.content.push_back(
            api::ThinkingBlock{"深度推理内容", std::string(16584, 's'), nlohmann::json()});
        assistant_call.content.push_back(api::TextBlock{"我先查日志"});
        assistant_call.content.push_back(
            api::ToolUseBlock{"toolu_oca4mm", "run_command", nlohmann::json{{"command", "ls"}}});
        REQUIRE(bridge->OnOutputCompleted(req1, assistant_call, "tool_calls", "resp-1"));

        bridge->OnToolTrace(TraceEvent(agent::ToolTraceEventKind::Scheduled, "toolu_oca4mm"));
        auto started = TraceEvent(agent::ToolTraceEventKind::ExecutionStarted, "toolu_oca4mm");
        started.outcome = agent::ToolOutcome::Succeeded;
        bridge->OnToolTrace(started);
        auto finished = TraceEvent(agent::ToolTraceEventKind::ExecutionFinished, "toolu_oca4mm");
        finished.outcome = agent::ToolOutcome::Succeeded;
        bridge->OnToolTrace(finished);

        api::Message results;
        results.role = api::Role::User;
        api::ToolResultBlock result;
        result.tool_use_id = "toolu_oca4mm";
        result.content = std::string(6000, 'o');
        results.content.push_back(result);
        REQUIRE(bridge->RewriteToolResultsForHistory(results).status ==
                lubancode::runtime::ToolResultsCommitReceipt::Status::Committed);
        bridge->OnToolResultsCommitted("batch-oca4mm", results);

        const std::string req2 = bridge->OnRequestPrepared(
            MakeRequest("SYSTEM", {UserMessage(big_question), assistant_call, results}),
            PreparedContext());
        REQUIRE_FALSE(req2.empty());
        bridge->OnRequestSent(req2);
        bridge->OnUsageRecorded(req2, SampleUsage(), true, "resp-2", 0, true, false);
        api::Message final_msg;
        final_msg.role = api::Role::Assistant;
        final_msg.content.push_back(api::TextBlock{std::string(2000, 'a')});
        REQUIRE(bridge->OnOutputCompleted(req2, final_msg, "end_turn", "resp-2"));
        bridge->EndTurn(/*ok=*/true, /*cancelled=*/false, "");
    }

    class CapturingAnthropicCompactBackend : public api::Backend {
    public:
        bool fail_empty = false;
        int calls = 0;
        std::vector<nlohmann::json> wire_bodies;
        nlohmann::json provider_extra_body{
            {"output_config", {{"effort", "medium"}}},
            {"thinking", {{"type", "adaptive"}}},
            {"provider_tag", "kiro"}};

        std::expected<void, api::Error> send_stream(
            const api::Request& request,
            const std::function<void(const api::StreamEvent&)>& on_event,
            const std::atomic<bool>* = nullptr) override {
            ++calls;
            wire_bodies.push_back(api::anthropic::BuildRequestJson(
                request, /*native_web_search=*/false, provider_extra_body));
            if (fail_empty) {
                return std::unexpected(api::Error{
                    api::ErrorKind::Api, "Upstream returned an empty response. Please retry.", 502});
            }
            const std::string summary =
                "# 交接摘要\n- 已完成日志检查并定位压缩请求协议差异。\n```json\n"
                "{\"goal\":\"修复自动压缩\",\"constraints\":[],\"open_items\":[],"
                "\"next_action\":\"提交补丁\"}\n```\n";
            on_event(api::MessageStart{"msg-compact", request.model});
            on_event(api::TextDelta{summary});
            on_event(api::ContentBlockDone{0});
            api::Usage usage;
            usage.input_tokens = 320;
            usage.output_tokens = 48;
            on_event(api::MessageDone{"end_turn", usage});
            return {};
        }
    };

    CapturingAnthropicCompactBackend compact_backend;
    tools::ToolRegistry registry;
    agent::AgentProfile agent_profile;
    agent_profile.provider = "kiro";
    agent_profile.request.model = "claude-sonnet-5.5";
    agent_profile.system_prompt = "sys";
    agent_profile.runtime.context_window_tokens = 256000;
    agent_profile.runtime.max_output_tokens = 128000;
    agent_profile.runtime.max_output_tokens_source = agent::OutputBudgetSource::ModelCatalog;
    agent::Agent loop(compact_backend, registry, agent_profile);
    auto initial_history = ledger->ProjectV3ContextHistory();
    REQUIRE(initial_history.has_value());
    loop.ReplaceHistory(std::move(*initial_history));

    cli::Theme theme;
    lubancode::app::CompactHysteresis hysteresis;
    int compact_epoch = 0;
    std::string last_compact_line;
    lubancode::app::CompactSessionInputs in = MakePressureInputs(theme, *ledger, loop);
    in.hysteresis = &hysteresis;
    in.session_compact_epoch = &compact_epoch;
    in.last_compact_line = &last_compact_line;
    in.trajectory_wire = "anthropic-messages";
    in.normal_backend = &compact_backend;
    const std::string current_model = "claude-sonnet-5.5";
    in.current_model = &current_model;
    in.build_compact_options = []() {
        agent::CompactOptions opts;
        opts.budget.window_tokens = 256000;
        opts.budget.output_reserve_tokens = 4096;
        opts.budget.protocol_headroom_tokens = 2048;
        return opts;
    };
    in.route_compact = [&compact_backend]() {
        lubancode::app::ModelRouterService::Routed routed;
        routed.backend = &compact_backend;
        routed.route.provider = "kiro";
        routed.route.model = "claude-sonnet-5.5";
        routed.route.effort = "medium";
        return routed;
    };
    in.record_usage = [](agent::ModelRole, const agent::ModelRoute&,
                         const agent::BackgroundCallAccounting&) {};

    // 1. 模拟上游失败一次:滞回账置位,紧跟的同轮第二次 pre_send_overflow 不再重复发压缩请求。
    compact_backend.fail_empty = true;
    CHECK_FALSE(lubancode::app::TryRunCompact(/*midturn=*/true, in));
    CHECK(compact_backend.calls == 1);
    CHECK(hysteresis.armed);
    CHECK_FALSE(lubancode::app::TryRunCompact(/*midturn=*/true, in));
    CHECK(compact_backend.calls == 1);

    // 2. 解除滞回后重试成功:出网 wire 仅含单条 user 纯文本消息,无 tool_use/tool_result,
    //    且 extra_body 的 thinking / output_config.effort 已被剥离。
    hysteresis = lubancode::app::CompactHysteresis{};
    compact_backend.fail_empty = false;
    REQUIRE(lubancode::app::TryRunCompact(/*midturn=*/true, in));
    REQUIRE(compact_backend.wire_bodies.size() == 2);
    const nlohmann::json& sent_body = compact_backend.wire_bodies.back();
    CHECK_FALSE(sent_body.contains("tools"));
    CHECK_FALSE(sent_body.contains("thinking"));
    CHECK_FALSE(sent_body.contains("output_config"));
    CHECK(sent_body.value("provider_tag", std::string()) == "kiro");
    REQUIRE(sent_body.contains("messages"));
    REQUIRE(sent_body["messages"].is_array());
    REQUIRE(sent_body["messages"].size() == 1);
    CHECK(sent_body["messages"][0].at("role") == "user");
    const std::string body_dump = sent_body["messages"].dump();
    CHECK(body_dump.find("\"tool_use\"") == std::string::npos);
    CHECK(body_dump.find("\"tool_result\"") == std::string::npos);
    CHECK(body_dump.find("toolu_oca4mm") != std::string::npos);
    CHECK(ledger->CloseSession("exit").error_code.empty());
}

TEST_CASE("Fork 缓存复用回归:同 provider+model 前缀压缩保留 tools/system/原生签名消息与会话 effort,对齐缓存断点并支持 tool_use 降级") {
    class StubRunCommandTool : public tools::Tool {
    public:
        std::string name() const override { return "run_command"; }
        std::string description() const override { return "Run a shell command"; }
        nlohmann::json input_schema() const override {
            return nlohmann::json{
                {"type", "object"},
                {"properties", {{"command", {{"type", "string"}}}}},
                {"required", nlohmann::json::array({"command"})}};
        }
        Result execute(const nlohmann::json&) override { return Result::Text("ok"); }
    };

    EnvGuard guard("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    const auto root = FreshRoot("fork-cache-compact");
    auto ledger = TrajectorySessionLedger::Open(LedgerOptions(root));
    REQUIRE(ledger.has_value());

    const std::string big_question(4000, 'q');
    api::Message assistant_call;
    assistant_call.role = api::Role::Assistant;
    assistant_call.content.push_back(
        api::ThinkingBlock{"第一拍思考", std::string(2048, 's'), nlohmann::json()});
    assistant_call.content.push_back(api::TextBlock{"我先查日志"});
    assistant_call.content.push_back(
        api::ToolUseBlock{"toolu_fork_1", "run_command", nlohmann::json{{"command", "ls"}}});

    api::Message results;
    results.role = api::Role::User;
    {
        api::ToolResultBlock result;
        result.tool_use_id = "toolu_fork_1";
        result.content = std::string(6000, 'o');
        results.content.push_back(result);
    }

    api::Message final_msg;
    final_msg.role = api::Role::Assistant;
    final_msg.content.push_back(
        api::ThinkingBlock{"第二拍收尾思考", std::string(1024, 't'), nlohmann::json()});
    final_msg.content.push_back(api::TextBlock{std::string(2000, 'a')});

    {
        auto bridge = ledger->NewTurnBridge({"kiro", "anthropic-messages", "terminal"});
        REQUIRE(bridge != nullptr);
        bridge->BeginTurn("turn-1", "external_user");
        bridge->RecordInput(UserMessage(big_question));
        const std::string req1 = bridge->OnRequestPrepared(
            MakeRequest("SYSTEM", {UserMessage(big_question)}), PreparedContext());
        REQUIRE_FALSE(req1.empty());
        bridge->OnRequestSent(req1);
        bridge->OnUsageRecorded(req1, SampleUsage(), true, "resp-1", 0, true, false);
        REQUIRE(bridge->OnOutputCompleted(req1, assistant_call, "tool_calls", "resp-1"));

        bridge->OnToolTrace(TraceEvent(agent::ToolTraceEventKind::Scheduled, "toolu_fork_1"));
        auto started = TraceEvent(agent::ToolTraceEventKind::ExecutionStarted, "toolu_fork_1");
        started.outcome = agent::ToolOutcome::Succeeded;
        bridge->OnToolTrace(started);
        auto finished = TraceEvent(agent::ToolTraceEventKind::ExecutionFinished, "toolu_fork_1");
        finished.outcome = agent::ToolOutcome::Succeeded;
        bridge->OnToolTrace(finished);

        REQUIRE(bridge->RewriteToolResultsForHistory(results).status ==
                lubancode::runtime::ToolResultsCommitReceipt::Status::Committed);
        bridge->OnToolResultsCommitted("batch-fork-1", results);

        const std::string req2 = bridge->OnRequestPrepared(
            MakeRequest("SYSTEM", {UserMessage(big_question), assistant_call, results}),
            PreparedContext());
        REQUIRE_FALSE(req2.empty());
        bridge->OnRequestSent(req2);
        bridge->OnUsageRecorded(req2, SampleUsage(), true, "resp-2", 0, true, false);
        REQUIRE(bridge->OnOutputCompleted(req2, final_msg, "end_turn", "resp-2"));
        bridge->EndTurn(/*ok=*/true, /*cancelled=*/false, "");
    }

    class ForkCachingAnthropicBackend : public api::Backend {
    public:
        bool emit_unexpected_tool_use_once = false;
        int calls = 0;
        std::vector<nlohmann::json> wire_bodies;

        std::string SerializeForDiagnostics(const api::Request& request) const override {
            return api::anthropic::BuildRequestJson(
                       request, /*native_web_search=*/false, nlohmann::json::object(),
                       /*wire_map=*/nullptr, /*prompt_caching=*/true)
                .dump();
        }

        std::expected<void, api::Error> send_stream(
            const api::Request& request,
            const std::function<void(const api::StreamEvent&)>& on_event,
            const std::atomic<bool>* = nullptr) override {
            ++calls;
            wire_bodies.push_back(api::anthropic::BuildRequestJson(
                request, /*native_web_search=*/false, nlohmann::json::object(),
                /*wire_map=*/nullptr, /*prompt_caching=*/true));
            if (emit_unexpected_tool_use_once) {
                emit_unexpected_tool_use_once = false;
                on_event(api::MessageStart{"msg-bad-tool", request.model});
                on_event(api::ToolUseStart{0, "toolu_bad", "run_command"});
                on_event(api::ToolUseInputDelta{0, "{\"command\":\"pwd\"}"});
                on_event(api::ContentBlockDone{0});
                api::Usage usage;
                usage.input_tokens = 10;
                usage.output_tokens = 12;
                on_event(api::MessageDone{"tool_use", usage});
                return {};
            }
            const std::string summary =
                "# 交接摘要\n已完成日志排查并复用主会话前缀缓存完成压缩。\n```json\n"
                "{\"goal\":\"复用前缀缓存\",\"constraints\":[],\"open_items\":[],"
                "\"next_action\":\"继续执行后续任务\"}\n```\n";
            on_event(api::MessageStart{"msg-compact", request.model});
            on_event(api::TextDelta{summary});
            on_event(api::ContentBlockDone{0});
            api::Usage usage;
            usage.input_tokens = 50;
            usage.cache_read_tokens = 3800;
            usage.output_tokens = 64;
            on_event(api::MessageDone{"end_turn", usage});
            return {};
        }
    };

    api::ReasoningConfig sonnet55_reasoning;
    sonnet55_reasoning.supports_effort = true;
    sonnet55_reasoning.supports_toggle = true;
    sonnet55_reasoning.supported_efforts = {"low", "medium", "high", "xhigh", "max", "none"};
    sonnet55_reasoning.wire_dialect = "effort";
    sonnet55_reasoning.dialect.toggle = "thinking_type";
    sonnet55_reasoning.dialect.toggle_on = "adaptive";
    sonnet55_reasoning.dialect.toggle_off = "omit";
    sonnet55_reasoning.dialect.effort_path = "output_config.effort";

    ForkCachingAnthropicBackend backend;
    tools::ToolRegistry registry;
    registry.Register(std::make_unique<StubRunCommandTool>());
    agent::AgentProfile agent_profile;
    agent_profile.provider = "kiro";
    agent_profile.request.model = "claude-sonnet-5.5";
    agent_profile.request.reasoning_effort = "medium";
    agent_profile.request.reasoning = sonnet55_reasoning;
    agent_profile.system_prompt = "SYSTEM_MAIN_PROMPT";
    agent_profile.runtime.context_window_tokens = 1000000;
    agent_profile.runtime.max_output_tokens = 128000;
    agent_profile.runtime.max_output_tokens_source = agent::OutputBudgetSource::ModelCatalog;
    agent::Agent loop(backend, registry, agent_profile);

    // 模拟真实在线会话:request_history_ 带首轮动态上下文块,工具使用真实 provider id。
    api::Message durable_u1 = UserMessage(big_question);
    api::Message request_u1 = durable_u1;
    request_u1.content.push_back(api::TextBlock{"<dynamic_turn_context>memo</dynamic_turn_context>"});
    loop.context().PushUserTurn(durable_u1, request_u1);
    loop.context().PushMessage(assistant_call);
    loop.context().PushMessage(results);
    loop.context().PushMessage(final_msg);

    // 构造上一拍(req2:发出 results 时的主请求)的真实 wire JSON 作前缀缓存基准对照。
    const api::Request prev_main_req =
        loop.BuildForkedPrefixRequest(/*prefix_durable_messages=*/3);
    const nlohmann::json prev_main_body = api::anthropic::BuildRequestJson(
        prev_main_req, /*native_web_search=*/false, nlohmann::json::object(),
        /*wire_map=*/nullptr, /*prompt_caching=*/true);

    cli::Theme theme;
    lubancode::app::CompactHysteresis hysteresis;
    int compact_epoch = 0;
    std::string last_compact_line;
    lubancode::app::CompactSessionInputs in = MakePressureInputs(theme, *ledger, loop);
    in.hysteresis = &hysteresis;
    in.session_compact_epoch = &compact_epoch;
    in.last_compact_line = &last_compact_line;
    in.trajectory_wire = "anthropic-messages";
    in.normal_backend = &backend;
    const std::string current_model = "claude-sonnet-5.5";
    in.current_model = &current_model;
    in.build_compact_options = []() {
        agent::CompactOptions opts;
        opts.budget.window_tokens = 1000000;
        opts.budget.output_reserve_tokens = 4096;
        opts.budget.protocol_headroom_tokens = 2048;
        return opts;
    };
    in.route_compact = [&backend, &sonnet55_reasoning]() {
        lubancode::app::ModelRouterService::Routed routed;
        routed.backend = &backend;
        routed.route.provider = "kiro";
        routed.route.model = "claude-sonnet-5.5";
        routed.route.fell_back_to_normal = true;
        routed.route.source = "回落到 normal(当前会话)";
        routed.reasoning = sonnet55_reasoning;
        return routed;
    };
    agent::BackgroundCallAccounting recorded_accounting;
    in.record_usage = [&recorded_accounting](agent::ModelRole, const agent::ModelRoute&,
                                             const agent::BackgroundCallAccounting& acc) {
        recorded_accounting = acc;
    };

    lubancode::app::RunCompactCommand("", in);
    REQUIRE(backend.calls == 1);
    REQUIRE(backend.wire_bodies.size() == 1);
    const nlohmann::json& fork_body = backend.wire_bodies.front();

    // 1. thinking 与 output_config.effort 与主会话完全一致(medium,绝不省略回落 high)。
    REQUIRE(fork_body.contains("thinking"));
    CHECK(fork_body["thinking"] == nlohmann::json{{"type", "adaptive"}});
    REQUIRE(fork_body.contains("output_config"));
    CHECK(fork_body["output_config"] == nlohmann::json{{"effort", "medium"}});
    // 思考激活且大窗口时,compact 输出预算自动抬升至 16384 防思考挤爆摘要正文。
    CHECK(fork_body.at("max_tokens") == 16384);

    // 2. tools 与 system(含 cache_control 断点)与上一拍主请求逐字节一致。
    REQUIRE(fork_body.contains("tools"));
    CHECK(fork_body["tools"] == prev_main_body["tools"]);
    CHECK(fork_body["system"] == prev_main_body["system"]);

    // 3. messages 前缀保留原生签名思考块、动态上下文块与 tool_use/tool_result,
    //    且 messages[2](上一拍尾部 tool_result)的 cache_control 断点精确对齐。
    REQUIRE(fork_body.contains("messages"));
    REQUIRE(fork_body["messages"].size() == 5);
    CHECK(fork_body["messages"][2] == prev_main_body["messages"][2]);
    CHECK(fork_body["messages"][2]["content"][0].contains("cache_control"));
    CHECK(fork_body["messages"][1]["content"][0].at("type") == "thinking");
    CHECK(fork_body["messages"][1]["content"][0].at("signature") == std::string(2048, 's'));
    CHECK(fork_body["messages"][3]["content"][0].at("type") == "thinking");
    CHECK(fork_body["messages"][3]["content"][0].at("signature") == std::string(1024, 't'));
    CHECK(fork_body["messages"][4].at("role") == "user");
    CHECK(fork_body["messages"][4]["content"][0].at("text").get<std::string>().find(
              "<compact_handoff_request>") != std::string::npos);
    CHECK(recorded_accounting.usage.cache_read_tokens == 3800);
    CHECK(compact_epoch == 1);

    // 4. 账本记录 Fork 视图名 compact-forked-live-prefix-v1。
    const auto read_ledger = trajectory::v3::ReadV3Ledger(ledger->v3_main_writer()->path());
    REQUIRE(read_ledger.has_value());
    bool saw_fork_material_view = false;
    for (const auto& ev : read_ledger->events) {
        if (ev.kind == trajectory::v3::EventKindV3::ModelRequestPrepared && ev.compact_id) {
            if (ev.payload.value("materialView", std::string()) ==
                "compact-forked-live-prefix-v1") {
                saw_fork_material_view = true;
            }
        }
    }
    CHECK(saw_fork_material_view);

    // 5. 模型若违背纯文本禁令意外返回 tool_use,自动降级回无工具纯文本投影(且带 low 档)完成压缩。
    {
        auto bridge = ledger->NewTurnBridge({"kiro", "anthropic-messages", "terminal"});
        REQUIRE(bridge != nullptr);
        bridge->BeginTurn("turn-2", "external_user");
        const std::string q2(4000, 'r');
        api::Message u2 = UserMessage(q2);
        bridge->RecordInput(u2);
        const std::string req3 =
            bridge->OnRequestPrepared(MakeRequest("SYSTEM", {u2}), PreparedContext());
        REQUIRE_FALSE(req3.empty());
        bridge->OnRequestSent(req3);
        bridge->OnUsageRecorded(req3, SampleUsage(), true, "resp-3", 0, true, false);
        api::Message a2;
        a2.role = api::Role::Assistant;
        a2.content.push_back(
            api::ThinkingBlock{"续轮思考", std::string(512, 'u'), nlohmann::json()});
        a2.content.push_back(api::TextBlock{std::string(3000, 'b')});
        REQUIRE(bridge->OnOutputCompleted(req3, a2, "end_turn", "resp-3"));
        bridge->EndTurn(/*ok=*/true, /*cancelled=*/false, "");
        loop.context().PushUserTurn(u2, u2);
        loop.context().PushMessage(a2);
    }
    backend.calls = 0;
    backend.wire_bodies.clear();
    backend.emit_unexpected_tool_use_once = true;
    lubancode::app::RunCompactCommand("", in);
    REQUIRE(backend.calls == 2);
    REQUIRE(backend.wire_bodies.size() == 2);
    CHECK(backend.wire_bodies[0].contains("tools"));
    CHECK_FALSE(backend.wire_bodies[1].contains("tools"));
    CHECK(backend.wire_bodies[1]["output_config"] == nlohmann::json{{"effort", "low"}});
    CHECK(compact_epoch == 2);
    CHECK(ledger->CloseSession("exit").error_code.empty());
}

TEST_CASE("纯文本投影思考档位回归:跨模型 adaptive-only 路由未配 effort 时显式发 low,不省略回落 high") {
    EnvGuard guard("LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS", "1");
    const auto root = FreshRoot("adaptive-low-compact");
    auto ledger = TrajectorySessionLedger::Open(LedgerOptions(root));
    REQUIRE(ledger.has_value());

    {
        auto bridge = ledger->NewTurnBridge({"kiro", "anthropic-messages", "terminal"});
        REQUIRE(bridge != nullptr);
        bridge->BeginTurn("turn-1", "external_user");
        const std::string q(4000, 'x');
        bridge->RecordInput(UserMessage(q));
        const std::string req1 =
            bridge->OnRequestPrepared(MakeRequest("SYSTEM", {UserMessage(q)}), PreparedContext());
        REQUIRE_FALSE(req1.empty());
        bridge->OnRequestSent(req1);
        bridge->OnUsageRecorded(req1, SampleUsage(), true, "resp-1", 0, true, false);
        api::Message reply;
        reply.role = api::Role::Assistant;
        reply.content.push_back(api::TextBlock{std::string(3000, 'y')});
        REQUIRE(bridge->OnOutputCompleted(req1, reply, "end_turn", "resp-1"));
        bridge->EndTurn(/*ok=*/true, /*cancelled=*/false, "");
    }

    class CapturingAdaptiveCheapBackend : public api::Backend {
    public:
        std::vector<nlohmann::json> wire_bodies;
        std::expected<void, api::Error> send_stream(
            const api::Request& request,
            const std::function<void(const api::StreamEvent&)>& on_event,
            const std::atomic<bool>* = nullptr) override {
            wire_bodies.push_back(api::anthropic::BuildRequestJson(
                request, /*native_web_search=*/false, nlohmann::json::object()));
            const std::string summary =
                "# 交接摘要\n跨模型 cheap 压缩完成。\n```json\n"
                "{\"goal\":\"验证 low 档\",\"constraints\":[],\"open_items\":[],"
                "\"next_action\":\"继续\"}\n```\n";
            on_event(api::MessageStart{"msg-cheap", request.model});
            on_event(api::TextDelta{summary});
            on_event(api::ContentBlockDone{0});
            api::Usage usage;
            usage.input_tokens = 200;
            usage.output_tokens = 40;
            on_event(api::MessageDone{"end_turn", usage});
            return {};
        }
    };

    api::ReasoningConfig haiku55_reasoning;
    haiku55_reasoning.supports_effort = true;
    haiku55_reasoning.supports_toggle = true;
    haiku55_reasoning.supported_efforts = {"low", "medium", "high", "max", "none"};
    haiku55_reasoning.wire_dialect = "effort";
    haiku55_reasoning.dialect.toggle = "thinking_type";
    haiku55_reasoning.dialect.toggle_on = "adaptive";
    haiku55_reasoning.dialect.toggle_off = "omit";
    haiku55_reasoning.dialect.effort_path = "output_config.effort";

    CapturingAdaptiveCheapBackend main_backend;
    CapturingAdaptiveCheapBackend cheap_backend;
    tools::ToolRegistry registry;
    agent::AgentProfile agent_profile;
    agent_profile.provider = "kiro";
    agent_profile.request.model = "claude-sonnet-5.5";
    agent_profile.system_prompt = "sys";
    agent_profile.runtime.context_window_tokens = 1000000;
    agent::Agent loop(main_backend, registry, agent_profile);
    auto initial_history = ledger->ProjectV3ContextHistory();
    REQUIRE(initial_history.has_value());
    loop.ReplaceHistory(std::move(*initial_history));

    cli::Theme theme;
    lubancode::app::CompactHysteresis hysteresis;
    int compact_epoch = 0;
    std::string last_compact_line;
    lubancode::app::CompactSessionInputs in = MakePressureInputs(theme, *ledger, loop);
    in.hysteresis = &hysteresis;
    in.session_compact_epoch = &compact_epoch;
    in.last_compact_line = &last_compact_line;
    in.trajectory_wire = "anthropic-messages";
    in.normal_backend = &main_backend;
    const std::string current_model = "claude-sonnet-5.5";
    in.current_model = &current_model;
    in.build_compact_options = []() {
        agent::CompactOptions opts;
        opts.budget.window_tokens = 1000000;
        opts.budget.output_reserve_tokens = 4096;
        opts.budget.protocol_headroom_tokens = 2048;
        return opts;
    };
    in.route_compact = [&cheap_backend, &haiku55_reasoning]() {
        lubancode::app::ModelRouterService::Routed routed;
        routed.backend = &cheap_backend;
        routed.route.provider = "kiro";
        routed.route.model = "claude-haiku-5.5";
        routed.route.source = "user_config";
        routed.reasoning = haiku55_reasoning;
        return routed;
    };
    in.record_usage = [](agent::ModelRole, const agent::ModelRoute&,
                         const agent::BackgroundCallAccounting&) {};

    lubancode::app::RunCompactCommand("", in);
    REQUIRE(cheap_backend.wire_bodies.size() == 1);
    const nlohmann::json& sent = cheap_backend.wire_bodies.front();
    CHECK_FALSE(sent.contains("tools"));
    REQUIRE(sent.contains("messages"));
    CHECK(sent["messages"].size() == 1);
    REQUIRE(sent.contains("thinking"));
    CHECK(sent["thinking"] == nlohmann::json{{"type", "adaptive"}});
    REQUIRE(sent.contains("output_config"));
    CHECK(sent["output_config"] == nlohmann::json{{"effort", "low"}});
    CHECK(compact_epoch == 1);
    CHECK(ledger->CloseSession("exit").error_code.empty());
}
