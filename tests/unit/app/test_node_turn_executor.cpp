#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <expected>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/backend.hpp"
#include "api/types.hpp"
#include "app/node_turn_executor.hpp"
#include "app/remote_command.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/http_wire.hpp"
#include "remote/node_runtime.hpp"
#include "runtime/secret_resolver.hpp"

using namespace lubancode;

namespace {

std::atomic<unsigned long long> g_temp_seq{0};

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const char* tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_temp_seq.fetch_add(1, std::memory_order_relaxed);
        path = std::filesystem::temp_directory_path() /
               platform::Utf8ToPath(std::string("lubancode_node_exec_") + tag + "_" +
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

struct BackendRecorder {
    std::mutex mutex;
    std::deque<std::vector<api::StreamEvent>> scripts;
    std::vector<api::Request> requests;

    void Push(std::vector<api::StreamEvent> script) {
        std::lock_guard<std::mutex> lock(mutex);
        scripts.push_back(std::move(script));
    }
};

class ScriptedBackend final : public api::Backend {
public:
    explicit ScriptedBackend(std::shared_ptr<BackendRecorder> rec) : rec_(std::move(rec)) {}

    std::expected<void, api::Error> send_stream(
        const api::Request& request,
        const std::function<void(const api::StreamEvent&)>& on_event,
        const std::atomic<bool>* /*cancel*/ = nullptr) override {
        std::vector<api::StreamEvent> script;
        {
            std::lock_guard<std::mutex> lock(rec_->mutex);
            rec_->requests.push_back(request);
            if (rec_->scripts.empty()) {
                return std::unexpected(api::Error{api::ErrorKind::Api, "no_script_remaining"});
            }
            script = std::move(rec_->scripts.front());
            rec_->scripts.pop_front();
        }
        for (const auto& ev : script) {
            on_event(ev);
        }
        return {};
    }

private:
    std::shared_ptr<BackendRecorder> rec_;
};

bool RequestMentionsText(const api::Request& req, std::string_view needle) {
    for (const auto& msg : req.messages) {
        for (const auto& block : msg.content) {
            if (const auto* tb = std::get_if<api::TextBlock>(&block)) {
                if (tb->text.find(needle) != std::string::npos) {
                    return true;
                }
            }
        }
    }
    return false;
}

class BlockingCancelBackend final : public api::Backend {
public:
    BlockingCancelBackend(std::shared_ptr<std::promise<void>> entered,
                          std::shared_ptr<std::atomic<bool>> saw_cancel)
        : entered_(std::move(entered)), saw_cancel_(std::move(saw_cancel)) {}

    std::expected<void, api::Error> send_stream(
        const api::Request& /*request*/,
        const std::function<void(const api::StreamEvent&)>& /*on_event*/,
        const std::atomic<bool>* cancel = nullptr) override {
        if (entered_) {
            entered_->set_value();
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
                if (saw_cancel_) {
                    saw_cancel_->store(true, std::memory_order_release);
                }
                return std::unexpected(api::Error{api::ErrorKind::Cancelled, "cancelled"});
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return std::unexpected(api::Error{api::ErrorKind::Api, "cancel_timeout"});
    }

private:
    std::shared_ptr<std::promise<void>> entered_;
    std::shared_ptr<std::atomic<bool>> saw_cancel_;
};

}  // namespace

TEST_CASE("node_turn_executor: multi-tool real turn wired into NodeRuntime and ControlCoordinator") {
    TempDir ctrl_dir("ctrl_multitool");
    TempDir node_dir("node_multitool");
    TempDir project_dir("proj_multitool");

    auto recorder = std::make_shared<BackendRecorder>();
    recorder->Push(MakeToolCallScript(
        "tc-write", "write_file",
        nlohmann::json{{"path", "note.txt"}, {"content", "hello-node"}}.dump()));
    recorder->Push(MakeToolCallScript(
        "tc-read", "read_file",
        nlohmann::json{{"path", "note.txt"}}.dump()));
    recorder->Push(MakeToolCallScript(
        "tc-cmd", "run_command",
        nlohmann::json{{"command", "echo remote-ok"}}.dump()));
    recorder->Push(MakeTextScript("done-all-tools"));

    app::NodeAgentTurnExecutor::Options exec_opts;
    exec_opts.state_dir = node_dir.path / "exec_state";
    exec_opts.allow_unattended_tools = true;
    exec_opts.backend_factory = [recorder]() -> std::unique_ptr<api::Backend> {
        return std::make_unique<ScriptedBackend>(recorder);
    };
    auto executor = std::make_shared<app::NodeAgentTurnExecutor>(std::move(exec_opts));

    remote::ControlConfig ctrl_cfg;
    ctrl_cfg.state_dir = platform::PathToUtf8(ctrl_dir.path);
    ctrl_cfg.heartbeat_interval_ms = 5000;
    auto coord = remote::ControlCoordinator::Create(ctrl_cfg, "ctrl-real-turn");
    REQUIRE(coord.has_value());

    const std::int64_t t0 = 1700030000000LL;
    auto tok = coord->IssueEnrollmentToken(60000, t0, 1);
    REQUIRE(tok.has_value());

    remote::ControlHttpRouterOptions r_opts;
    r_opts.clock_ms = [t0] { return t0; };
    r_opts.node_secret_lookup = [&](std::string_view nid) -> std::optional<std::string> {
        if (nid == "node-real") return tok->raw_token;
        return std::nullopt;
    };
    remote::ControlHttpRouter router(*coord, r_opts);
    remote::InMemoryControlClient client(router);

    const std::string project_path = platform::PathToUtf8(project_dir.path);
    remote::NodeRuntimeOptions n_opts;
    n_opts.config.control_url = "http://127.0.0.1:7443";
    n_opts.config.state_dir = platform::PathToUtf8(node_dir.path / "node_state");
    n_opts.config.worker_concurrency_limit = 2;
    n_opts.config.preview_max_bytes = 512;
    n_opts.config.policy_version = "node-policy-1";
    n_opts.node_id = "node-real";
    n_opts.auth_secret = tok->raw_token;
    n_opts.allowed_projects = {"proj-real"};
    n_opts.project_paths["proj-real"] = project_path;
    n_opts.turn_executor = [executor](const remote::TurnExecutionRequest& req) {
        return executor->ExecuteTurn(req);
    };
    n_opts.cancel_executor = [executor](std::string_view sid, std::string_view tid) {
        return executor->CancelTurn(sid, tid);
    };

    auto rt = remote::NodeRuntime::Create(std::move(n_opts));
    REQUIRE(rt.has_value());
    runtime::SecretRedactor secrets;
    REQUIRE((*rt)->Recover(t0, secrets).has_value());
    REQUIRE((*rt)->ConnectAndRegister(client, t0).has_value());

    REQUIRE(coord->QueueOpenSession("open-1", "node-real", "proj-real", project_path, "sess-1",
                                    remote::ResultSyncMode::Preview, "node-policy-1", 1, t0)
                .has_value());
    REQUIRE(coord->QueueSubmitTurn("cmd-turn-1", "node-real", "sess-1", "turn-1",
                                   "write, read, and echo", t0)
                .has_value());

    auto processed = (*rt)->PollAndProcessCommands(client, t0, secrets);
    REQUIRE(processed.has_value());
    REQUIRE((*rt)->FlushUiStreams(client, t0).has_value());

    const auto written_path = project_dir.path / "note.txt";
    REQUIRE(std::filesystem::exists(written_path));
    CHECK(ReadTextFile(written_path) == "hello-node");

    auto stream = coord->ReadSessionUiStream("node-real", "sess-1", "", 0);
    REQUIRE(stream.has_value());

    int tool_preview_count = 0;
    bool saw_read_content = false;
    bool saw_cmd_output = false;
    bool saw_assistant_final = false;
    for (const auto& rec : stream->records) {
        if (rec.record_type == "tool_result_preview") {
            ++tool_preview_count;
            const std::string text = rec.payload.value("text", std::string{});
            if (text.find("hello-node") != std::string::npos) {
                saw_read_content = true;
            }
            if (text.find("remote-ok") != std::string::npos) {
                saw_cmd_output = true;
            }
        } else if (rec.record_type == "assistant_message") {
            if (rec.payload.value("text", std::string{}) == "done-all-tools") {
                saw_assistant_final = true;
            }
        }
    }
    CHECK(tool_preview_count == 3);
    CHECK(saw_read_content);
    CHECK(saw_cmd_output);
    CHECK(saw_assistant_final);
}

TEST_CASE("node_turn_executor: multi-turn history persists and resumes across executor restart") {
    TempDir state_dir("resume_state");
    TempDir project_dir("resume_proj");

    std::string traj_id_turn1;
    {
        auto rec1 = std::make_shared<BackendRecorder>();
        rec1->Push(MakeTextScript("noted-alpha"));

        app::NodeAgentTurnExecutor::Options opts1;
        opts1.state_dir = state_dir.path;
        opts1.allow_unattended_tools = true;
        opts1.backend_factory = [rec1]() -> std::unique_ptr<api::Backend> {
            return std::make_unique<ScriptedBackend>(rec1);
        };
        app::NodeAgentTurnExecutor exec1(std::move(opts1));

        remote::TurnExecutionRequest req1{
            "sess-resume",
            "proj-r",
            platform::PathToUtf8(project_dir.path),
            "turn-1",
            "op-1",
            "remember-alpha",
        };
        auto res1 = exec1.ExecuteTurn(req1);
        REQUIRE(res1.has_value());
        CHECK(res1->assistant_text == "noted-alpha");
        auto tid = exec1.GetTrajectorySessionId("sess-resume");
        REQUIRE(tid.has_value());
        CHECK_FALSE(tid->empty());
        traj_id_turn1 = *tid;
    }

    auto rec2 = std::make_shared<BackendRecorder>();
    rec2->Push(MakeTextScript("recalled-alpha"));

    app::NodeAgentTurnExecutor::Options opts2;
    opts2.state_dir = state_dir.path;
    opts2.allow_unattended_tools = true;
    opts2.backend_factory = [rec2]() -> std::unique_ptr<api::Backend> {
        return std::make_unique<ScriptedBackend>(rec2);
    };
    app::NodeAgentTurnExecutor exec2(std::move(opts2));

    const auto persisted_before_turn2 = exec2.GetTrajectorySessionId("sess-resume");
    REQUIRE(persisted_before_turn2.has_value());
    CHECK(*persisted_before_turn2 == traj_id_turn1);

    remote::TurnExecutionRequest req2{
        "sess-resume",
        "proj-r",
        platform::PathToUtf8(project_dir.path),
        "turn-2",
        "op-2",
        "what-was-it",
    };
    auto res2 = exec2.ExecuteTurn(req2);
    REQUIRE(res2.has_value());
    CHECK(res2->assistant_text == "recalled-alpha");

    const auto traj_id_turn2 = exec2.GetTrajectorySessionId("sess-resume");
    REQUIRE(traj_id_turn2.has_value());
    CHECK(*traj_id_turn2 == traj_id_turn1);

    std::lock_guard<std::mutex> lock(rec2->mutex);
    REQUIRE(rec2->requests.size() == 1);
    CHECK(RequestMentionsText(rec2->requests[0], "remember-alpha"));
    CHECK(RequestMentionsText(rec2->requests[0], "noted-alpha"));
    CHECK(RequestMentionsText(rec2->requests[0], "what-was-it"));
}

TEST_CASE("node_turn_executor: concurrent sessions isolate relative paths without chdir") {
    TempDir state_dir("iso_state");
    TempDir proj_a("iso_a");
    TempDir proj_b("iso_b");

    const auto orig_cwd = std::filesystem::current_path();

    auto rec_a = std::make_shared<BackendRecorder>();
    rec_a->Push(MakeToolCallScript(
        "tc-a", "write_file",
        nlohmann::json{{"path", "hello.txt"}, {"content", "from-a"}}.dump()));
    rec_a->Push(MakeTextScript("done-a"));

    auto rec_b = std::make_shared<BackendRecorder>();
    rec_b->Push(MakeToolCallScript(
        "tc-b", "write_file",
        nlohmann::json{{"path", "hello.txt"}, {"content", "from-b"}}.dump()));
    rec_b->Push(MakeTextScript("done-b"));

    std::mutex factory_mutex;
    int factory_calls = 0;
    app::NodeAgentTurnExecutor::Options opts;
    opts.state_dir = state_dir.path;
    opts.allow_unattended_tools = true;
    opts.backend_factory = [&]() -> std::unique_ptr<api::Backend> {
        std::lock_guard<std::mutex> lock(factory_mutex);
        const int idx = factory_calls++;
        return std::make_unique<ScriptedBackend>(idx == 0 ? rec_a : rec_b);
    };
    app::NodeAgentTurnExecutor exec(std::move(opts));

    std::expected<remote::TurnExecutionResult, std::string> res_a;
    std::expected<remote::TurnExecutionResult, std::string> res_b;
    std::thread t_a([&] {
        res_a = exec.ExecuteTurn(remote::TurnExecutionRequest{
            "sess-a", "proj-a", platform::PathToUtf8(proj_a.path), "t-a", "op-a", "write a"});
    });
    std::thread t_b([&] {
        res_b = exec.ExecuteTurn(remote::TurnExecutionRequest{
            "sess-b", "proj-b", platform::PathToUtf8(proj_b.path), "t-b", "op-b", "write b"});
    });
    t_a.join();
    t_b.join();

    REQUIRE(res_a.has_value());
    REQUIRE(res_b.has_value());
    CHECK(exec.live_session_count() == 2);
    CHECK(std::filesystem::current_path() == orig_cwd);

    REQUIRE(std::filesystem::exists(proj_a.path / "hello.txt"));
    REQUIRE(std::filesystem::exists(proj_b.path / "hello.txt"));
    const std::string content_a = ReadTextFile(proj_a.path / "hello.txt");
    const std::string content_b = ReadTextFile(proj_b.path / "hello.txt");
    CHECK(((content_a == "from-a" && content_b == "from-b") ||
           (content_a == "from-b" && content_b == "from-a")));
}

TEST_CASE("node_turn_executor: approval_handler allow/deny and fail-closed default") {
    TempDir state_dir("approval_state");
    TempDir project_dir("approval_proj");

    auto recorder = std::make_shared<BackendRecorder>();
    recorder->Push(MakeToolCallScript(
        "tc-deny-write", "write_file",
        nlohmann::json{{"path", "blocked.txt"}, {"content", "nope"}}.dump()));
    recorder->Push(MakeTextScript("after-deny"));
    recorder->Push(MakeToolCallScript(
        "tc-allow-cmd", "run_command",
        nlohmann::json{{"command", "echo approved-run"}}.dump()));
    recorder->Push(MakeTextScript("after-allow"));

    std::vector<tools::ApprovalClass> seen_classes;
    std::vector<std::string> seen_names;
    app::NodeAgentTurnExecutor::Options opts;
    opts.state_dir = state_dir.path;
    opts.allow_unattended_tools = false;
    opts.backend_factory = [recorder]() -> std::unique_ptr<api::Backend> {
        return std::make_unique<ScriptedBackend>(recorder);
    };
    opts.approval_handler = [&](const std::string& /*sid*/,
                                const std::string& /*tool_use_id*/,
                                const std::string& tool_name,
                                tools::ApprovalClass approval_class,
                                const nlohmann::json& /*input*/,
                                std::string& out_denial_text) -> bool {
        seen_names.push_back(tool_name);
        seen_classes.push_back(approval_class);
        if (tool_name == "write_file") {
            out_denial_text = "policy-blocked";
            return false;
        }
        return true;
    };
    app::NodeAgentTurnExecutor exec(std::move(opts));

    auto denied_res = exec.ExecuteTurn(remote::TurnExecutionRequest{
        "sess-ap", "proj-ap", platform::PathToUtf8(project_dir.path), "t-1", "op-1", "try write"});
    REQUIRE(denied_res.has_value());
    CHECK_FALSE(std::filesystem::exists(project_dir.path / "blocked.txt"));
    REQUIRE(denied_res->tool_outputs.size() == 1);
    CHECK(denied_res->tool_outputs[0].text.find("policy-blocked") != std::string::npos);

    auto allowed_res = exec.ExecuteTurn(remote::TurnExecutionRequest{
        "sess-ap", "proj-ap", platform::PathToUtf8(project_dir.path), "t-2", "op-2", "run cmd"});
    REQUIRE(allowed_res.has_value());
    REQUIRE(allowed_res->tool_outputs.size() == 1);
    CHECK(allowed_res->tool_outputs[0].text.find("approved-run") != std::string::npos);

    REQUIRE(seen_classes.size() == 2);
    CHECK(seen_names[0] == "write_file");
    CHECK(seen_classes[0] == tools::ApprovalClass::FileEdit);
    CHECK(seen_names[1] == "run_command");
    CHECK(seen_classes[1] == tools::ApprovalClass::Command);

    // Without an approval_handler, unattended tools must fail closed.
    TempDir state_dir2("approval_closed_state");
    auto rec_closed = std::make_shared<BackendRecorder>();
    rec_closed->Push(MakeToolCallScript(
        "tc-closed", "write_file",
        nlohmann::json{{"path", "closed.txt"}, {"content", "secret"}}.dump()));
    rec_closed->Push(MakeTextScript("denied-default"));

    app::NodeAgentTurnExecutor::Options closed_opts;
    closed_opts.state_dir = state_dir2.path;
    closed_opts.allow_unattended_tools = false;
    closed_opts.backend_factory = [rec_closed]() -> std::unique_ptr<api::Backend> {
        return std::make_unique<ScriptedBackend>(rec_closed);
    };
    app::NodeAgentTurnExecutor closed_exec(std::move(closed_opts));
    auto closed_res = closed_exec.ExecuteTurn(remote::TurnExecutionRequest{
        "sess-closed", "proj-c", platform::PathToUtf8(project_dir.path), "t-c", "op-c", "write"});
    REQUIRE(closed_res.has_value());
    CHECK_FALSE(std::filesystem::exists(project_dir.path / "closed.txt"));
}

TEST_CASE("node_turn_executor: CancelTurn cancels an active turn") {
    TempDir state_dir("cancel_state");
    TempDir project_dir("cancel_proj");

    auto entered = std::make_shared<std::promise<void>>();
    auto entered_future = entered->get_future();
    auto saw_cancel = std::make_shared<std::atomic<bool>>(false);

    app::NodeAgentTurnExecutor::Options opts;
    opts.state_dir = state_dir.path;
    opts.allow_unattended_tools = true;
    opts.backend_factory = [entered, saw_cancel]() -> std::unique_ptr<api::Backend> {
        return std::make_unique<BlockingCancelBackend>(entered, saw_cancel);
    };
    app::NodeAgentTurnExecutor exec(std::move(opts));

    std::expected<remote::TurnExecutionResult, std::string> turn_res;
    std::thread worker([&] {
        turn_res = exec.ExecuteTurn(remote::TurnExecutionRequest{
            "sess-cancel", "proj-x", platform::PathToUtf8(project_dir.path),
            "turn-cancel", "op-cancel", "wait forever"});
    });

    REQUIRE(entered_future.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    auto cancel_res = exec.CancelTurn("sess-cancel", "turn-cancel");
    CHECK(cancel_res.has_value());
    worker.join();

    CHECK(saw_cancel->load(std::memory_order_acquire));
    REQUIRE_FALSE(turn_res.has_value());
    CHECK(turn_res.error() == "cancelled");
}

TEST_CASE("node_runtime: GetApprovalDecision returns verified approval reply") {
    TempDir ctrl_dir("ap_dec_ctrl");
    TempDir node_dir("ap_dec_node");

    remote::ControlConfig ctrl_cfg;
    ctrl_cfg.state_dir = platform::PathToUtf8(ctrl_dir.path);
    ctrl_cfg.heartbeat_interval_ms = 5000;
    auto coord = remote::ControlCoordinator::Create(ctrl_cfg, "ctrl-ap-dec");
    REQUIRE(coord.has_value());

    const std::int64_t t0 = 1700040000000LL;
    auto tok = coord->IssueEnrollmentToken(60000, t0, 1);
    REQUIRE(tok.has_value());

    remote::ControlHttpRouterOptions r_opts;
    r_opts.clock_ms = [t0] { return t0; };
    r_opts.node_secret_lookup = [&](std::string_view nid) -> std::optional<std::string> {
        if (nid == "node-ap") return tok->raw_token;
        return std::nullopt;
    };
    remote::ControlHttpRouter router(*coord, r_opts);
    remote::InMemoryControlClient client(router);

    remote::NodeRuntimeOptions n_opts;
    n_opts.config.control_url = "http://127.0.0.1:7443";
    n_opts.config.state_dir = platform::PathToUtf8(node_dir.path);
    n_opts.config.policy_version = "node-policy-1";
    n_opts.node_id = "node-ap";
    n_opts.auth_secret = tok->raw_token;

    auto rt = remote::NodeRuntime::Create(std::move(n_opts));
    REQUIRE(rt.has_value());
    runtime::SecretRedactor secrets;
    REQUIRE((*rt)->Recover(t0, secrets).has_value());
    REQUIRE((*rt)->ConnectAndRegister(client, t0).has_value());

    const auto policy = remote::ApprovalMaterialPolicy::DefaultConservative("node-policy-1");
    remote::ApprovalRequestInput input;
    input.request_id = "apr-unit-1";
    input.session_id = "sess-ap";
    input.tool_name = "write_file";
    input.tool_class = remote::ToolApprovalClass::FileEdit;
    input.raw_arguments_json = R"({"content":"hi","path":"a.txt"})";
    input.created_at_ms = t0;
    input.summary_fields = {{"operation", "write_file"}, {"path", "a.txt"}};

    auto mat = (*rt)->SubmitApprovalMaterial(client, policy, input, secrets, t0);
    REQUIRE(mat.has_value());
    CHECK_FALSE((*rt)->GetApprovalDecision("apr-unit-1").has_value());

    remote::ApprovalReply reply;
    reply.request_id = mat->request_id;
    reply.session_id = mat->session_id;
    reply.arguments_sha256 = mat->arguments_sha256;
    reply.policy_version = mat->policy_version;
    reply.decision = "approve";
    reply.decided_at_ms = t0 + 100;
    reply.decided_by = "admin-1";

    REQUIRE(coord->QueueApprovalDecision("cmd-ap-1", "node-ap", reply, t0 + 100).has_value());
    REQUIRE((*rt)->PollAndProcessCommands(client, t0 + 200, secrets).has_value());

    auto stored = (*rt)->GetApprovalDecision("apr-unit-1");
    REQUIRE(stored.has_value());
    CHECK(stored->decision == "approve");
    CHECK(stored->decided_by == "admin-1");
    CHECK(stored->arguments_sha256 == mat->arguments_sha256);
}

TEST_CASE("remote_command: node serve usage and flag validation") {
    const auto help = app::ExecuteNodeCliSubcommand({"--help"});
    CHECK(help.exit_code == 0);
    CHECK(help.stdout_text.find("--project") != std::string::npos);
    CHECK(help.stdout_text.find("--allow-unattended-tools") != std::string::npos);
    CHECK(help.stdout_text.find("--approval-timeout-ms") != std::string::npos);

    const auto bad_proj = app::ExecuteNodeCliSubcommand(
        {"serve", "--config", "/tmp/unused.toml", "--project", "p1=relative/path"});
    CHECK(bad_proj.exit_code != 0);
    CHECK(bad_proj.stderr_text.find("invalid_project_mapping") != std::string::npos);

    const auto bad_timeout = app::ExecuteNodeCliSubcommand(
        {"serve", "--config", "/tmp/unused.toml", "--approval-timeout-ms", "0"});
    CHECK(bad_timeout.exit_code != 0);
    CHECK(bad_timeout.stderr_text.find("invalid_approval_timeout_ms") != std::string::npos);
}
