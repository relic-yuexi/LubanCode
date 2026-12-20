#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>

#include "platform/paths.hpp"
#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/http_wire.hpp"
#include "remote/node_runtime.hpp"
#include "remote/outbox.hpp"
#include "runtime/secret_resolver.hpp"

namespace {

using namespace lubancode::remote;

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* name) {
        static std::atomic<int> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               lubancode::platform::Utf8ToPath(std::string("lubancode_") + name + "_" +
                                               std::to_string(stamp) + "_" +
                                               std::to_string(++counter));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

NodeRuntimeOptions MakeNodeOptions(const TempDir& dir,
                                   std::string_view secret,
                                   std::size_t concurrency = 2,
                                   bool allow_full = false) {
    NodeRuntimeOptions opts;
    opts.config.control_url = "http://127.0.0.1:7443";
    opts.config.state_dir = lubancode::platform::PathToUtf8(dir.path);
    opts.config.worker_concurrency_limit = concurrency;
    opts.config.allow_full_tool_results = allow_full;
    opts.config.preview_max_bytes = 64;
    opts.config.node_label = "cpu-worker";
    opts.config.policy_version = "node-policy-1";
    opts.node_id = "node-unit";
    opts.auth_secret = std::string(secret);
    opts.allowed_projects = {"proj-shared"};
    opts.project_paths["proj-shared"] = lubancode::platform::PathToUtf8(dir.path / "repo");
    return opts;
}

}  // namespace

TEST_CASE("node_runtime: exclusive state_dir lock and initial Recovering state") {
    TempDir dir("node_lock");
    auto n1 = NodeRuntime::Create(MakeNodeOptions(dir, "tok-secret-1"));
    REQUIRE(n1.has_value());
    CHECK((*n1)->readiness().alive);
    CHECK_FALSE((*n1)->readiness().online);
    CHECK_FALSE((*n1)->readiness().accepting_work);
    CHECK((*n1)->readiness().state == NodeHealthState::Recovering);

    // Second instance on the same state_dir fails cleanly.
    auto n2 = NodeRuntime::Create(MakeNodeOptions(dir, "tok-secret-1"));
    REQUIRE_FALSE(n2.has_value());
    CHECK(n2.error() == NodeRuntimeError::AlreadyLocked);

    // Release first instance -> lock can be acquired again.
    n1->reset();
    auto n3 = NodeRuntime::Create(MakeNodeOptions(dir, "tok-secret-1"));
    REQUIRE(n3.has_value());
}

TEST_CASE("node_runtime: recovery marks dispatched outbox entry NeedsVerification without replay") {
    TempDir dir("node_recover");
    const std::int64_t t0 = 1700010000000LL;
    {
        auto outbox = PersistentOutbox::Open(dir.path / std::string(kNodeOutboxFileName), t0);
        REQUIRE(outbox.has_value());
        auto cmd = BuildOutboxCommand("cmd-inflight", "node-unit", "sess-1", "turn.submit",
                                      nlohmann::json{{"sessionId", "sess-1"},
                                                     {"turnId", "t-1"},
                                                     {"prompt", "hi"}});
        REQUIRE(cmd.has_value());
        REQUIRE(outbox->Enqueue(*cmd, 1, t0).has_value());
        REQUIRE(outbox->MarkDispatched("cmd-inflight", 1, t0 + 10).has_value());
    }

    bool hook_called = false;
    int exec_count = 0;
    auto opts = MakeNodeOptions(dir, "tok-secret-1");
    opts.recovery_hook = [&] { hook_called = true; };
    opts.turn_executor = [&](const TurnExecutionRequest&) -> std::expected<TurnExecutionResult, std::string> {
        ++exec_count;
        return TurnExecutionResult{"done", {}};
    };

    auto rt = NodeRuntime::Create(std::move(opts));
    REQUIRE(rt.has_value());
    lubancode::runtime::SecretRedactor secrets;
    auto summary = (*rt)->Recover(t0 + 100, secrets);
    REQUIRE(summary.has_value());
    CHECK(hook_called);
    CHECK(exec_count == 0);
    REQUIRE(summary->needs_verification_ids.size() == 1);
    CHECK(summary->needs_verification_ids[0] == "cmd-inflight");
    CHECK((*rt)->readiness().state == NodeHealthState::Healthy);

    // Re-receiving the same NeedsVerification command must NOT auto-replay.
    auto cmd = BuildOutboxCommand("cmd-inflight", "node-unit", "sess-1", "turn.submit",
                                  nlohmann::json{{"sessionId", "sess-1"},
                                                 {"turnId", "t-1"},
                                                 {"prompt", "hi"}});
    REQUIRE(cmd.has_value());
    QueuedCommandRecord qrec;
    qrec.command_id = cmd->command_id;
    qrec.node_id = cmd->target_node_id;
    qrec.session_id = cmd->session_id;
    qrec.operation_type = cmd->op_type;
    qrec.payload_json = cmd->payload_json;
    qrec.payload_sha256 = cmd->payload_sha256;
    qrec.connection_epoch = 1;
    auto res = (*rt)->ProcessSingleCommand(qrec, nullptr, t0 + 200, secrets);
    REQUIRE(res.has_value());
    CHECK(res->state == CommandState::NeedsVerification);
    CHECK(exec_count == 0);
}

TEST_CASE("node_runtime: shared project sessions, concurrency cap, preview redaction, and full rejection") {
    TempDir ctrl_dir("node_ctrl_shared");
    TempDir node_dir("node_shared");
    ControlConfig ctrl_cfg;
    ctrl_cfg.state_dir = lubancode::platform::PathToUtf8(ctrl_dir.path);
    ctrl_cfg.heartbeat_interval_ms = 5000;
    auto coord = ControlCoordinator::Create(ctrl_cfg, "ctrl-node-test");
    REQUIRE(coord.has_value());

    const std::int64_t t0 = 1700020000000LL;
    auto tok = coord->IssueEnrollmentToken(60000, t0, 1);
    REQUIRE(tok.has_value());

    ControlHttpRouterOptions r_opts;
    r_opts.clock_ms = [t0] { return t0; };
    r_opts.node_secret_lookup = [&](std::string_view nid) -> std::optional<std::string> {
        if (nid == "node-unit") return tok->raw_token;
        return std::nullopt;
    };
    ControlHttpRouter router(*coord, r_opts);
    InMemoryControlClient client(router);

    lubancode::runtime::SecretRedactor secrets;
    lubancode::runtime::SecretValue secret_val(std::string("SUPER_SECRET_TOKEN_XYZ"));
    secrets.Register(secret_val);

    auto opts = MakeNodeOptions(node_dir, tok->raw_token, 2, /*allow_full=*/false);
    opts.turn_executor = [](const TurnExecutionRequest& req)
        -> std::expected<TurnExecutionResult, std::string> {
        TurnExecutionResult out;
        out.assistant_text = "ok:" + req.prompt;
        ExecutedToolOutput tool;
        tool.tool_call_id = "tc-1";
        tool.result_id = "res-1";
        tool.persisted_event_id = "ev-1";
        tool.text = "prefix-" + std::string("SUPER_SECRET_TOKEN_XYZ") + "-" + std::string(120, 'Z');
        tool.original_bytes = tool.text.size();
        out.tool_outputs.push_back(std::move(tool));
        return out;
    };

    auto rt = NodeRuntime::Create(std::move(opts));
    REQUIRE(rt.has_value());
    REQUIRE((*rt)->Recover(t0, secrets).has_value());
    REQUIRE((*rt)->ConnectAndRegister(client, t0).has_value());
    REQUIRE((*rt)->SendHeartbeat(client, t0).has_value());

    // Open two concurrent sessions on the exact same project path.
    const std::string shared_path = lubancode::platform::PathToUtf8(node_dir.path / "repo");
    REQUIRE(coord->QueueOpenSession("open-1", "node-unit", "proj-shared", shared_path, "sess-1",
                                    ResultSyncMode::Preview, "node-policy-1", 1, t0).has_value());
    REQUIRE(coord->QueueOpenSession("open-2", "node-unit", "proj-shared", shared_path, "sess-2",
                                    ResultSyncMode::Preview, "node-policy-1", 1, t0).has_value());
    auto p1 = (*rt)->PollAndProcessCommands(client, t0, secrets);
    REQUIRE(p1.has_value());
    CHECK((*rt)->active_session_count() == 2);
    CHECK((*rt)->readiness().state == NodeHealthState::Busy);
    CHECK_FALSE((*rt)->readiness().accepting_work);

    // Third session hits worker_concurrency_limit.
    REQUIRE(coord->QueueOpenSession("open-3", "node-unit", "proj-shared", shared_path, "sess-3",
                                    ResultSyncMode::Preview, "node-policy-1", 1, t0).has_value());
    auto p2 = (*rt)->PollAndProcessCommands(client, t0, secrets);
    REQUIRE(p2.has_value());
    REQUIRE(p2->receipts.size() == 1);
    CHECK(p2->receipts[0].state == CommandState::Cancelled);
    CHECK(p2->receipts[0].result_code == "node_worker_limit_reached");

    // Node rejects direct session.open(full) without silently downgrading.
    auto bad_full = BuildOutboxCommand(
        "open-full-direct", "node-unit", "sess-full", "session.open",
        nlohmann::json{{"projectId", "proj-shared"},
                       {"projectPath", shared_path},
                       {"sessionId", "sess-full"},
                       {"resultSyncMode", "full"},
                       {"policyVersion", "node-policy-1"},
                       {"sessionPolicyVersion", 1}});
    REQUIRE(bad_full.has_value());
    QueuedCommandRecord qfull;
    qfull.command_id = bad_full->command_id;
    qfull.node_id = bad_full->target_node_id;
    qfull.session_id = bad_full->session_id;
    qfull.operation_type = bad_full->op_type;
    qfull.payload_json = bad_full->payload_json;
    qfull.payload_sha256 = bad_full->payload_sha256;
    qfull.connection_epoch = (*rt)->connection_epoch();
    auto full_receipt = (*rt)->ProcessSingleCommand(qfull, nullptr, t0, secrets);
    REQUIRE(full_receipt.has_value());
    CHECK(full_receipt->state == CommandState::Cancelled);
    CHECK(full_receipt->result_code == "full_result_sync_disabled");

    // Run a turn and confirm preview is redacted BEFORE truncation to 64 bytes.
    REQUIRE(coord->QueueSubmitTurn("turn-1", "node-unit", "sess-1", "t-1", "inspect", t0).has_value());
    auto p3 = (*rt)->PollAndProcessCommands(client, t0, secrets);
    REQUIRE(p3.has_value());
    REQUIRE((*rt)->FlushUiStreams(client, t0).has_value());

    auto stream = coord->ReadSessionUiStream("node-unit", "sess-1", "", 0);
    REQUIRE(stream.has_value());
    bool saw_preview = false;
    for (const auto& rec : stream->records) {
        if (rec.record_type == "tool_result_preview") {
            saw_preview = true;
            const std::string text = rec.payload["text"].get<std::string>();
            CHECK(text.size() <= 64);
            CHECK(text.find("SUPER_SECRET_TOKEN_XYZ") == std::string::npos);
            CHECK(text.find("[REDACTED]") != std::string::npos);
            CHECK(rec.payload["truncated"].get<bool>());
            CHECK(rec.payload["redacted"].get<bool>());
        }
    }
    CHECK(saw_preview);
}
