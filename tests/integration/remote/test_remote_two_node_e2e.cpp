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
#include "remote/result_sync.hpp"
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

}  // namespace

TEST_CASE("remote_two_node_e2e: full 6-step two-machine distributed lifecycle") {
    TempDir ctrl_dir("e2e_ctrl");
    TempDir node_dir("e2e_node");
    const std::string shared_repo = lubancode::platform::PathToUtf8(node_dir.path / "shared_repo");
    std::filesystem::create_directories(lubancode::platform::Utf8ToPath(shared_repo));

    std::int64_t now_ms = 1700100000000LL;
    ControlConfig ctrl_cfg;
    ctrl_cfg.listen_addr = "127.0.0.1:7443";
    ctrl_cfg.state_dir = lubancode::platform::PathToUtf8(ctrl_dir.path);
    ctrl_cfg.heartbeat_interval_ms = 2000;
    ControlCoordinatorOptions coord_opts;
    coord_opts.heartbeat_timeout_ms = 6000;

    auto coord = ControlCoordinator::Create(ctrl_cfg, "ctrl-machine-a", coord_opts);
    REQUIRE(coord.has_value());
    auto issued = coord->IssueEnrollmentToken(600000, now_ms, 1);
    REQUIRE(issued.has_value());
    const std::string node_secret = issued->raw_token;

    ControlHttpRouterOptions router_opts;
    router_opts.clock_ms = [&] { return now_ms; };
    router_opts.node_secret_lookup = [&](std::string_view nid) -> std::optional<std::string> {
        if (nid == "node-machine-b") return node_secret;
        return std::nullopt;
    };
    ControlHttpRouter router(*coord, router_opts);
    InMemoryControlClient link(router);

    lubancode::runtime::SecretRedactor secrets;
    lubancode::runtime::SecretValue api_key(std::string("sk-live-secret-99999"));
    secrets.Register(api_key);

    auto make_node_opts = [&]() {
        NodeRuntimeOptions opts;
        opts.config.control_url = "http://127.0.0.1:7443";
        opts.config.state_dir = lubancode::platform::PathToUtf8(node_dir.path);
        opts.config.worker_concurrency_limit = 2;
        opts.config.allow_full_tool_results = true;
        opts.config.preview_max_bytes = 96;
        opts.config.node_label = "gpu-node-b";
        opts.config.policy_version = "node-policy-1";
        opts.node_id = "node-machine-b";
        opts.auth_secret = node_secret;
        opts.allowed_projects = {"proj-exp"};
        opts.project_paths["proj-exp"] = shared_repo;
        opts.result_chunk_max_bytes = 16;
        opts.turn_executor = [](const TurnExecutionRequest& req)
            -> std::expected<TurnExecutionResult, std::string> {
            TurnExecutionResult out;
            out.assistant_text = "ran on " + req.project_path + " for " + req.session_id;
            ExecutedToolOutput tool;
            tool.tool_call_id = "tc-" + req.turn_id;
            tool.result_id = "res-" + req.turn_id;
            tool.persisted_event_id = "ev-" + req.turn_id;
            tool.text = "LINE1-OK sk-live-secret-99999 " + std::string(60, 'A') + " END-FULL";
            tool.original_bytes = tool.text.size();
            out.tool_outputs.push_back(std::move(tool));
            return out;
        };
        return opts;
    };

    // --- Step 1: Node B enrolls on Control A -------------------------------
    auto node_b = NodeRuntime::Create(make_node_opts());
    REQUIRE(node_b.has_value());
    REQUIRE((*node_b)->Recover(now_ms, secrets).has_value());
    auto welcome1 = (*node_b)->ConnectAndRegister(link, now_ms);
    REQUIRE(welcome1.has_value());
    CHECK(welcome1->controller_id == "ctrl-machine-a");
    CHECK(welcome1->connection_epoch == 1);
    REQUIRE((*node_b)->SendHeartbeat(link, now_ms).has_value());

    const auto nodes = coord->ListNodes();
    REQUIRE(nodes.size() == 1);
    CHECK(nodes[0].identity.node_id == "node-machine-b");
    CHECK(nodes[0].readiness.online);
    CHECK(nodes[0].readiness.accepting_work);
    REQUIRE(coord->SetNodeResultSyncPolicy("node-machine-b", true, "node-policy-1").has_value());

    // --- Step 2: Open 2 concurrent sessions sharing the exact same dir -----
    REQUIRE(coord->QueueOpenSession("cmd-open-s1", "node-machine-b", "proj-exp", shared_repo,
                                    "sess-1", ResultSyncMode::Preview, "node-policy-1", 1, now_ms)
                .has_value());
    REQUIRE(coord->QueueOpenSession("cmd-open-s2", "node-machine-b", "proj-exp", shared_repo,
                                    "sess-2", ResultSyncMode::Full, "node-policy-1", 1, now_ms)
                .has_value());
    auto open_res = (*node_b)->PollAndProcessCommands(link, now_ms, secrets);
    REQUIRE(open_res.has_value());
    CHECK((*node_b)->active_session_count() == 2);
    CHECK(coord->GetSession("node-machine-b", "sess-1")->status == "active");
    CHECK(coord->GetSession("node-machine-b", "sess-2")->status == "active");

    // --- Step 3: Execute turns + minimal-material remote approval ----------
    REQUIRE(coord->QueueSubmitTurn("cmd-turn-1", "node-machine-b", "sess-1", "t1",
                                   "run baseline", now_ms).has_value());
    REQUIRE(coord->QueueSubmitTurn("cmd-turn-2", "node-machine-b", "sess-2", "t2",
                                   "run full eval", now_ms).has_value());
    REQUIRE((*node_b)->PollAndProcessCommands(link, now_ms, secrets).has_value());

    // Request full tool result ONLY on sess-2 (Full) and verify preview-only on sess-1.
    ResultSyncIdentity s1_id{"sess-1", "tc-t1", "res-t1", "cmd-turn-1", "t1", "ev-t1"};
    CHECK(coord->QueueRequestFullResult("cmd-full-denied", "node-machine-b", "sess-1",
                                        s1_id, now_ms).error() ==
          CoordinatorError::FullResultSyncDisabled);
    ResultSyncIdentity s2_id{"sess-2", "tc-t2", "res-t2", "cmd-turn-2", "t2", "ev-t2"};
    REQUIRE(coord->QueueRequestFullResult("cmd-full-ok", "node-machine-b", "sess-2",
                                          s2_id, now_ms).has_value());
    REQUIRE((*node_b)->PollAndProcessCommands(link, now_ms, secrets).has_value());
    const auto full_res = coord->GetFullToolResult("node-machine-b", "sess-2", "tc-t2", "res-t2");
    REQUIRE(full_res.has_value());
    CHECK(full_res->text.find("END-FULL") != std::string::npos);
    CHECK(full_res->text.find("sk-live-secret-99999") == std::string::npos);
    CHECK(full_res->redacted);

    // Submit approval material (no raw args exposed).
    const auto policy = ApprovalMaterialPolicy::DefaultConservative("node-policy-1");
    ApprovalRequestInput ap_in;
    ap_in.request_id = "req-cmd-1";
    ap_in.session_id = "sess-1";
    ap_in.tool_name = "run_shell";
    ap_in.tool_class = ToolApprovalClass::Command;
    ap_in.raw_arguments_json = R"({"cmd":"echo hi","token":"sk-live-secret-99999"})";
    ap_in.created_at_ms = now_ms;
    ap_in.summary_fields = {{"executable", "echo"}, {"command_summary", "echo hi"}};
    auto mat = (*node_b)->SubmitApprovalMaterial(link, policy, ap_in, secrets, now_ms);
    REQUIRE(mat.has_value());
    CHECK_FALSE(mat->requires_local_fallback);

    // Reject tampered digest reply and expired reply on Control.
    ApprovalReply bad_digest{mat->request_id, "sess-1", std::string(64, '0'),
                             "node-policy-1", "approve", now_ms + 100, "admin"};
    CHECK(coord->QueueApprovalDecision("cmd-ap-bad", "node-machine-b", bad_digest, now_ms + 100)
              .error() == CoordinatorError::ApprovalPolicyFailed);
    ApprovalReply expired_reply{mat->request_id, "sess-1", mat->arguments_sha256,
                                "node-policy-1", "approve", mat->expires_at_ms + 1, "admin"};
    CHECK(coord->QueueApprovalDecision("cmd-ap-exp", "node-machine-b", expired_reply,
                                       mat->expires_at_ms + 1)
              .error() == CoordinatorError::ApprovalPolicyFailed);

    // Valid remote approval passes digest/expiry checks and executes on Node B.
    ApprovalReply good_reply{mat->request_id, "sess-1", mat->arguments_sha256,
                             "node-policy-1", "allow_once", now_ms + 200, "admin"};
    REQUIRE(coord->QueueApprovalDecision("cmd-ap-good", "node-machine-b", good_reply, now_ms + 200)
                .has_value());
    REQUIRE((*node_b)->PollAndProcessCommands(link, now_ms + 200, secrets).has_value());

    // --- Step 4: UI disconnect and uiSeq catch-up --------------------------
    REQUIRE((*node_b)->FlushUiStreams(link, now_ms + 250).has_value());
    auto initial_page = coord->ReadSessionUiStream("node-machine-b", "sess-1", "", 0);
    REQUIRE(initial_page.has_value());
    REQUIRE(initial_page->last_ui_seq >= 4);
    const std::uint64_t ui_cursor = initial_page->last_ui_seq;

    // Submit another turn while UI viewer is disconnected, then catch up from ui_cursor.
    REQUIRE(coord->QueueSubmitTurn("cmd-turn-3", "node-machine-b", "sess-1", "t3",
                                   "after disconnect", now_ms + 300).has_value());
    REQUIRE((*node_b)->PollAndProcessCommands(link, now_ms + 300, secrets).has_value());
    REQUIRE((*node_b)->FlushUiStreams(link, now_ms + 350).has_value());
    auto catchup = coord->ReadSessionUiStream("node-machine-b", "sess-1", "", ui_cursor);
    REQUIRE(catchup.has_value());
    CHECK_FALSE(catchup->history_gap);
    REQUIRE(catchup->records.size() >= 2);
    CHECK(catchup->records.front().ui_seq == ui_cursor + 1);

    // --- Step 5: Cut A/B network -> timeout without killing sessions -------
    link.SetDisconnected(true);
    CHECK_FALSE((*node_b)->SendHeartbeat(link, now_ms + 1000).has_value());
    now_ms += 10000;
    const auto offline = coord->EvaluateLiveness(now_ms);
    REQUIRE(offline.size() == 1);
    CHECK(offline[0] == "node-machine-b");
    CHECK(coord->GetNode("node-machine-b")->readiness.state == NodeHealthState::Offline);
    CHECK(coord->GetSession("node-machine-b", "sess-1")->status == "active");
    CHECK((*node_b)->active_session_count() == 2);

    // Restore network and reconnect -> epoch advances cleanly.
    link.SetDisconnected(false);
    auto welcome2 = (*node_b)->ConnectAndRegister(link, now_ms);
    REQUIRE(welcome2.has_value());
    CHECK(welcome2->connection_epoch == 2);
    REQUIRE((*node_b)->SendHeartbeat(link, now_ms).has_value());

    // --- Step 6: Restart Control and Node; verify durable state & dedup ----
    node_b->reset();
    auto coord_restarted = ControlCoordinator::Open(ctrl_cfg, coord_opts);
    REQUIRE(coord_restarted.has_value());
    CHECK(coord_restarted->controller_id() == "ctrl-machine-a");
    CHECK(coord_restarted->GetSession("node-machine-b", "sess-1")->status == "active");
    CHECK(coord_restarted->GetCommand("cmd-turn-3")->state == CommandState::Completed);
    REQUIRE(coord_restarted->GetFullToolResult("node-machine-b", "sess-2", "tc-t2", "res-t2")
                .has_value());

    // Verify idempotency across Control restart.
    auto dup_cmd = coord_restarted->QueueSubmitTurn(
        "cmd-turn-3", "node-machine-b", "sess-1", "t3", "after disconnect", now_ms);
    REQUIRE(dup_cmd.has_value());
    CHECK(dup_cmd->state == CommandState::Completed);

    // Restart Node B and verify identity, sessions, and outbox survive intact.
    ControlHttpRouter router2(*coord_restarted, router_opts);
    InMemoryControlClient link2(router2);
    auto node_b2 = NodeRuntime::Create(make_node_opts());
    REQUIRE(node_b2.has_value());
    auto rec_summary = (*node_b2)->Recover(now_ms + 500, secrets);
    REQUIRE(rec_summary.has_value());
    CHECK((*node_b2)->identity().controller_id == "ctrl-machine-a");
    CHECK((*node_b2)->active_session_count() == 2);
    CHECK((*node_b2)->GetOutboxCommand("cmd-turn-3")->state == CommandState::Completed);
    CHECK(rec_summary->needs_verification_ids.empty());
    auto welcome3 = (*node_b2)->ConnectAndRegister(link2, now_ms + 500);
    REQUIRE(welcome3.has_value());
    CHECK(welcome3->connection_epoch == 3);
}
