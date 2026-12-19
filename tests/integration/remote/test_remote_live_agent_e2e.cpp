// End-to-end live TCP loopback integration test covering:
//   AssistantRemoteFacade (embedded Control HTTP server)
//     <-> remote::HttpControlClient (libcurl HTTP + HMAC-SHA256)
//     <-> remote::NodeRuntime (outbox, UiStream, minimal approval, result chunker)
//     <-> app::NodeAgentTurnExecutor (real AgentLoop, write_file/read_file/run_command,
//         remote approval callback polling strictly approval.decision, V3 persistence).
//
// Boundary rule: never #include <lubancore/*.hpp>.
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/backend.hpp"
#include "api/types.hpp"
#include "app/assistant_remote_facade.hpp"
#include "app/node_turn_executor.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "remote/approval_policy.hpp"
#include "remote/http_wire.hpp"
#include "remote/node_runtime.hpp"
#include "runtime/secret_resolver.hpp"
#include "trajectory/canonical_json.hpp"

using namespace lubancode;

namespace {

std::atomic<unsigned long long> g_live_e2e_seq{0};

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const char* tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_live_e2e_seq.fetch_add(1, std::memory_order_relaxed);
        path = std::filesystem::temp_directory_path() /
               platform::Utf8ToPath(std::string("lubancode_live_agent_e2e_") + tag + "_" +
                                    std::to_string(stamp) + "_" + std::to_string(seq));
        REQUIRE(platform::CreateSecureDirectory(platform::FileIoPath(path)).has_value());
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string ReadTextFile(const std::filesystem::path& path) {
    std::ifstream in(platform::FileIoPath(path), std::ios::binary);
    REQUIRE(in.good());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<api::StreamEvent> MakeToolCallScript(const std::string& id,
                                                 const std::string& name,
                                                 const std::string& args_json) {
    return {
        api::MessageStart{"msg-tool", "scripted"},
        api::ToolUseStart{0, id, name},
        api::ToolUseInputDelta{0, args_json},
        api::ContentBlockDone{0},
        api::MessageDone{"tool_use", api::Usage{}},
    };
}

std::vector<api::StreamEvent> MakeTextScript(const std::string& text) {
    return {
        api::MessageStart{"msg-text", "scripted"},
        api::TextDelta{text},
        api::ContentBlockDone{0},
        api::MessageDone{"end_turn", api::Usage{}},
    };
}

struct ScriptQueue {
    std::mutex mutex;
    std::deque<std::vector<api::StreamEvent>> scripts;

    void Push(std::vector<api::StreamEvent> script) {
        std::lock_guard<std::mutex> lock(mutex);
        scripts.push_back(std::move(script));
    }
};

class ScriptedBackend final : public api::Backend {
public:
    explicit ScriptedBackend(std::shared_ptr<ScriptQueue> queue) : queue_(std::move(queue)) {}

    std::expected<void, api::Error> send_stream(
        const api::Request& /*request*/,
        const std::function<void(const api::StreamEvent&)>& on_event,
        const std::atomic<bool>* /*cancel*/ = nullptr) override {
        std::vector<api::StreamEvent> script;
        {
            std::lock_guard<std::mutex> lock(queue_->mutex);
            if (queue_->scripts.empty()) {
                return std::unexpected(api::Error{api::ErrorKind::Api, "no_script_remaining"});
            }
            script = std::move(queue_->scripts.front());
            queue_->scripts.pop_front();
        }
        for (const auto& ev : script) {
            on_event(ev);
        }
        return {};
    }

private:
    std::shared_ptr<ScriptQueue> queue_;
};

remote::ToolApprovalClass MapApprovalClass(tools::ApprovalClass cls) {
    switch (cls) {
        case tools::ApprovalClass::FileEdit:
        case tools::ApprovalClass::FileDestructive:
            return remote::ToolApprovalClass::FileEdit;
        case tools::ApprovalClass::Command:
            return remote::ToolApprovalClass::Command;
        case tools::ApprovalClass::External:
            return remote::ToolApprovalClass::ExternalAction;
        case tools::ApprovalClass::None:
            return remote::ToolApprovalClass::Custom;
    }
    return remote::ToolApprovalClass::Custom;
}

}  // namespace

TEST_CASE("integration.remote: live TCP HTTP Assistant facade + NodeRuntime + NodeAgentTurnExecutor") {
    TempDir tmp("full");
    TempDir project_dir("proj");
    const std::string project_path = platform::PathToUtf8(project_dir.path);
    const std::string secret_text = "sk-live-agent-secret-424242";
    const std::string long_padding(240, 'Z');
    const std::int64_t t0 = 1700040000000LL;

    std::mutex events_mutex;
    std::vector<std::pair<std::string, nlohmann::json>> events;

    app::AssistantRemoteFacade::Options facade_opts;
    facade_opts.state_dir = tmp.path / "ctrl";
    facade_opts.default_project_path = project_path;
    facade_opts.known_secrets = {secret_text};
    facade_opts.now_ms = [t0]() { return t0; };
    facade_opts.event_sink = [&](const std::string& method, const nlohmann::json& params) {
        std::lock_guard<std::mutex> lock(events_mutex);
        events.emplace_back(method, params);
    };

    auto created = app::AssistantRemoteFacade::Create(std::move(facade_opts));
    REQUIRE(created.has_value());
    auto facade = *created;

    auto bound_port = facade->StartControlHttpServer("127.0.0.1:0");
    REQUIRE(bound_port.has_value());
    const std::string listen_url = facade->control_listen_url();
    REQUIRE(!listen_url.empty());

    app::AssistantRemoteFacade::RpcError err;
    const auto tok = facade->HandleNodeEnrollToken(
        nlohmann::json{{"ttlMs", 60000}, {"maxUses", 1}}, err);
    REQUIRE(err.code == 0);
    const std::string raw_token = tok.at("token").get<std::string>();

    runtime::SecretRedactor secrets;
    {
        runtime::SecretValue secret_val{std::string(secret_text)};
        secrets.Register(secret_val);
    }

    // Real HTTP client shared across node polling & approval callback (each call opens a socket).
    remote::HttpControlClient http_client(listen_url);
    auto runtime_slot = std::make_shared<remote::NodeRuntime*>(nullptr);

    auto scripts = std::make_shared<ScriptQueue>();
    scripts->Push(MakeToolCallScript(
        "tc-write", "write_file",
        nlohmann::json{
            {"path", "output.txt"},
            {"content", "head " + secret_text + "\n" + long_padding},
        }
            .dump()));
    scripts->Push(MakeToolCallScript(
        "tc-read", "read_file",
        nlohmann::json{{"path", "output.txt"}}.dump()));
    scripts->Push(MakeToolCallScript(
        "tc-cmd", "run_command",
        nlohmann::json{{"command", "echo live-node-ok"}}.dump()));
    scripts->Push(MakeTextScript("live-agent-complete"));

    app::NodeAgentTurnExecutor::Options exec_opts;
    exec_opts.state_dir = tmp.path / "exec";
    exec_opts.allow_unattended_tools = false;
    exec_opts.backend_factory = [scripts]() -> std::unique_ptr<api::Backend> {
        return std::make_unique<ScriptedBackend>(scripts);
    };
    exec_opts.approval_handler =
        [runtime_slot, &http_client, &secrets, raw_token, t0](
            const std::string& session_id,
            const std::string& tool_use_id,
            const std::string& tool_name,
            tools::ApprovalClass approval_class,
            const nlohmann::json& input,
            std::string& out_denial_text) -> bool {
        remote::NodeRuntime* rt = runtime_slot ? *runtime_slot : nullptr;
        if (rt == nullptr) {
            out_denial_text = "node_runtime_missing";
            return false;
        }
        const auto mapped = MapApprovalClass(approval_class);
        remote::ApprovalRequestInput ap_in;
        ap_in.request_id = "apr-" + tool_use_id;
        ap_in.session_id = session_id;
        ap_in.tool_name = tool_name;
        ap_in.tool_class = mapped;
        auto canonical = trajectory::CanonicalJsonDump(input);
        ap_in.raw_arguments_json = canonical ? *canonical : input.dump();
        ap_in.created_at_ms = t0;
        ap_in.expires_at_ms = t0 + 60000;
        if (mapped == remote::ToolApprovalClass::FileEdit) {
            ap_in.summary_fields = {
                {"path", input.value("path", std::string{})},
                {"operation", "write"},
                {"summary", "write output.txt"},
            };
        } else if (mapped == remote::ToolApprovalClass::Command) {
            ap_in.summary_fields = {
                {"executable", "echo"},
                {"command_summary", input.value("command", std::string{})},
                {"cwd", "."},
            };
        }
        const auto policy = remote::ApprovalMaterialPolicy::DefaultConservative("node-policy-1");
        auto mat = rt->SubmitApprovalMaterial(http_client, policy, ap_in, secrets, t0);
        if (!mat || mat->requires_local_fallback) {
            out_denial_text = "approval_submit_failed";
            return false;
        }
        (void)rt->FlushUiStreams(http_client, t0);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto cmds = http_client.PollCommands(
                    rt->identity().node_id, rt->connection_epoch(), raw_token, t0, 256);
                cmds.has_value()) {
                for (const auto& cmd : *cmds) {
                    if (cmd.operation_type == "approval.decision") {
                        (void)rt->ProcessSingleCommand(cmd, &http_client, t0, secrets);
                    }
                }
            }
            if (const auto reply = rt->GetApprovalDecision(ap_in.request_id);
                reply.has_value()) {
                if (reply->decision == "approve") {
                    return true;
                }
                out_denial_text = "denied_by_remote_ui";
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        out_denial_text = "approval_timeout";
        return false;
    };
    auto executor = std::make_shared<app::NodeAgentTurnExecutor>(std::move(exec_opts));

    remote::NodeRuntimeOptions node_opts;
    node_opts.config.control_url = listen_url;
    node_opts.config.state_dir = platform::PathToUtf8(tmp.path / "node");
    node_opts.config.worker_concurrency_limit = 2;
    node_opts.config.allow_full_tool_results = true;
    node_opts.config.preview_max_bytes = 64;
    node_opts.config.node_label = "live-agent-node";
    node_opts.config.policy_version = "node-policy-1";
    node_opts.node_id = "node-agent-e2e";
    node_opts.auth_secret = raw_token;
    node_opts.allowed_projects = {"proj-agent"};
    node_opts.project_paths["proj-agent"] = project_path;
    node_opts.turn_executor = [executor](const remote::TurnExecutionRequest& req) {
        return executor->ExecuteTurn(req);
    };
    node_opts.cancel_executor = [executor](std::string_view sid, std::string_view tid) {
        return executor->CancelTurn(sid, tid);
    };

    auto node_res = remote::NodeRuntime::Create(std::move(node_opts));
    REQUIRE(node_res.has_value());
    auto node = std::move(*node_res);
    *runtime_slot = node.get();

    REQUIRE(node->Recover(t0, secrets).has_value());
    REQUIRE(node->ConnectAndRegister(http_client, t0).has_value());
    REQUIRE(node->SendHeartbeat(http_client, t0).has_value());
    REQUIRE(facade->coordinator().SetNodeResultSyncPolicy(
        "node-agent-e2e", true, "node-policy-1").has_value());

    const auto turn_start = facade->HandleRemoteTurnStart(
        nlohmann::json{
            {"nodeId", "node-agent-e2e"},
            {"sessionId", "sess-agent-live"},
            {"projectId", "proj-agent"},
            {"resultSyncMode", "full"},
            {"prompt", "create output, read it, and echo"},
        },
        err);
    REQUIRE(err.code == 0);
    CHECK(turn_start.at("sessionId") == "sess-agent-live");

    // Run node polling in the background while the facade approves write_file and run_command.
    std::atomic<bool> stop_node{false};
    std::atomic<bool> poll_failed{false};
    std::thread node_thread([&]() {
        while (!stop_node.load(std::memory_order_acquire)) {
            auto polled = node->PollAndProcessCommands(http_client, t0, secrets);
            if (!polled) {
                poll_failed.store(true, std::memory_order_release);
            }
            (void)node->FlushUiStreams(http_client, t0);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    struct JoinGuard {
        std::atomic<bool>& stop;
        std::thread& thread;
        ~JoinGuard() {
            stop.store(true, std::memory_order_release);
            if (thread.joinable()) {
                thread.join();
            }
        }
    } join_guard{stop_node, node_thread};

    int approved_count = 0;
    const auto approve_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (approved_count < 2 && std::chrono::steady_clock::now() < approve_deadline) {
        app::AssistantRemoteFacade::RpcError list_err;
        const auto pending = facade->HandleRemoteApprovalList(
            nlohmann::json{{"nodeId", "node-agent-e2e"}}, list_err);
        if (list_err.code == 0 && pending.contains("approvals")) {
            for (const auto& item : pending.at("approvals")) {
                if (item.value("resolved", true)) {
                    continue;
                }
                CHECK(item.dump().find(secret_text) == std::string::npos);
                const std::string req_id = item.at("material").at("requestId").get<std::string>();
                app::AssistantRemoteFacade::RpcError resp_err;
                const auto resp = facade->HandleRemoteApprovalRespond(
                    nlohmann::json{
                        {"nodeId", "node-agent-e2e"},
                        {"requestId", req_id},
                        {"decision", "approve"},
                        {"decidedBy", "live-e2e"},
                    },
                    resp_err);
                INFO("approval requestId=", req_id, " error_code=", resp_err.error_code,
                     " msg=", resp_err.message, " item=", item.dump());
                REQUIRE(resp_err.code == 0);
                CHECK(resp.at("ok") == true);
                ++approved_count;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(approved_count == 2);

    // Wait until the final assistant message arrives over the live UI stream.
    bool saw_assistant_final = false;
    std::string read_tool_call_id;
    std::string read_result_id;
    const auto stream_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!saw_assistant_final && std::chrono::steady_clock::now() < stream_deadline) {
        app::AssistantRemoteFacade::RpcError stream_err;
        const auto stream = facade->HandleRemoteStreamRead(
            nlohmann::json{{"nodeId", "node-agent-e2e"}, {"sessionId", "sess-agent-live"}},
            stream_err);
        if (stream_err.code == 0) {
            for (const auto& rec : stream.at("records")) {
                CHECK(rec.dump().find(secret_text) == std::string::npos);
                const std::string rtype = rec.value("recordType", "");
                if (rtype == "assistant_message" &&
                    rec.at("payload").value("text", "") == "live-agent-complete") {
                    saw_assistant_final = true;
                }
                if (rtype == "tool_result_preview") {
                    const auto& p = rec.at("payload");
                    if (p.value("toolCallId", "") == "tc-read") {
                        read_tool_call_id = p.value("toolCallId", "");
                        read_result_id = p.value("resultId", "");
                    }
                }
            }
        }
        if (!saw_assistant_final) {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    }
    REQUIRE(saw_assistant_final);
    REQUIRE(!read_tool_call_id.empty());
    REQUIRE(!read_result_id.empty());

    // Confirm real write_file tool wrote to the project dir on disk.
    const auto output_file = project_dir.path / "output.txt";
    REQUIRE(std::filesystem::exists(output_file));
    CHECK(ReadTextFile(output_file) == "head " + secret_text + "\n" + long_padding);

    // Demand-fetch the full redacted tool output from the live node over chunked HTTP.
    const auto full_res = facade->HandleResultReadFull(
        nlohmann::json{
            {"nodeId", "node-agent-e2e"},
            {"sessionId", "sess-agent-live"},
            {"toolCallId", read_tool_call_id},
            {"resultId", read_result_id},
            {"requestIfMissing", true},
            {"waitMs", 3000},
        },
        err);
    stop_node.store(true, std::memory_order_release);
    node_thread.join();
    *runtime_slot = nullptr;

    CHECK_FALSE(poll_failed.load(std::memory_order_acquire));
    REQUIRE(err.code == 0);
    CHECK(full_res.at("mode") == "full");
    CHECK(full_res.at("truncated") == false);
    CHECK(full_res.at("redacted") == true);
    const std::string full_text = full_res.at("text").get<std::string>();
    CHECK(full_text.find(secret_text) == std::string::npos);
    CHECK(full_text.find(long_padding) != std::string::npos);

    bool saw_approval_req = false;
    bool saw_approval_res = false;
    bool saw_result_ready = false;
    bool saw_ui_event = false;
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        for (const auto& [m, p] : events) {
            if (m == "remote/approval_requested" && p.value("nodeId", "") == "node-agent-e2e") {
                saw_approval_req = true;
            }
            if (m == "remote/approval_resolved" && p.value("nodeId", "") == "node-agent-e2e") {
                saw_approval_res = true;
            }
            if (m == "remote/result_ready" && p.value("resultId", "") == read_result_id) {
                saw_result_ready = true;
            }
            if (m == "remote/ui_event" && p.value("sessionId", "") == "sess-agent-live") {
                saw_ui_event = true;
            }
        }
    }
    CHECK(saw_approval_req);
    CHECK(saw_approval_res);
    CHECK(saw_result_ready);
    CHECK(saw_ui_event);

    facade->StopControlHttpServer();
    CHECK(facade->actual_control_port() == 0);
}
