#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/http_wire.hpp"
#include "remote/result_chunker.hpp"
#include "remote/result_sync.hpp"
#include "remote/ui_stream.hpp"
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

ControlConfig MakeControlConfig(const TempDir& dir, std::uint64_t hb_ms = 5000) {
    ControlConfig cfg;
    cfg.listen_addr = "127.0.0.1:7443";
    cfg.state_dir = lubancode::platform::PathToUtf8(dir.path);
    cfg.heartbeat_interval_ms = hb_ms;
    return cfg;
}

HelloMessage MakeHello(std::string_view controller_id,
                       std::string_view node_id,
                       std::string_view secret,
                       std::string_view boot_id = "boot-1",
                       std::uint32_t limit = 2,
                       std::vector<std::string> projects = {"proj-a"}) {
    HelloMessage h;
    h.protocol_version = kControlProtocolVersion;
    h.program_version = "0.1.0";
    h.boot_id = std::string(boot_id);
    h.os = "linux";
    h.arch = "x86_64";
    h.worker_concurrency_limit = limit;
    h.node_label = "gpu-box-1";
    h.identity = NodeIdentity{
        std::string(controller_id),
        std::string(node_id),
        ComputeCredentialFingerprint(secret),
    };
    h.allowed_projects = std::move(projects);
    return h;
}

}  // namespace

TEST_CASE("control_coordinator: enrollment token stored only as SHA-256 fingerprint and single-use") {
    TempDir dir("coord_enroll");
    auto coord = ControlCoordinator::Create(MakeControlConfig(dir), "ctrl-alpha");
    REQUIRE(coord.has_value());

    const std::int64_t now_ms = 1700000000000LL;
    auto issued = coord->IssueEnrollmentToken(60000, now_ms, 1);
    REQUIRE(issued.has_value());
    CHECK(!issued->raw_token.empty());
    CHECK(issued->token_fingerprint == ComputeCredentialFingerprint(issued->raw_token));

    // Verify persisted state file never stores plaintext enrollment token.
    const auto raw_state = lubancode::platform::ReadBoundedRegularFile(
        dir.path / std::string(kControlStateFileName), kMaxControlStateBytes);
    REQUIRE(raw_state.has_value());
    CHECK(raw_state->find(issued->raw_token) == std::string::npos);
    CHECK(raw_state->find(issued->token_fingerprint) != std::string::npos);

    // Wrong proof secret is rejected.
    auto bad_hello = MakeHello(kPendingControllerId, "node-b", "wrong-secret");
    CHECK(coord->EnrollOrReconnect(bad_hello, "wrong-secret", now_ms).error() ==
          CoordinatorError::InvalidToken);

    // First valid enrollment succeeds and returns controller_id + epoch 1.
    auto hello = MakeHello(kPendingControllerId, "node-b", issued->raw_token);
    auto welcome = coord->EnrollOrReconnect(hello, issued->raw_token, now_ms + 100);
    REQUIRE(welcome.has_value());
    CHECK(welcome->controller_id == "ctrl-alpha");
    CHECK(welcome->node_id == "node-b");
    CHECK(welcome->connection_epoch == 1);

    // Second distinct node cannot reuse a single-use token.
    auto hello_c = MakeHello(kPendingControllerId, "node-c", issued->raw_token);
    CHECK(coord->EnrollOrReconnect(hello_c, issued->raw_token, now_ms + 200).error() ==
          CoordinatorError::TokenExhausted);

    // Concurrent duplicate active connection for node-b is rejected.
    auto dup_hello = MakeHello("ctrl-alpha", "node-b", issued->raw_token, "boot-2");
    CHECK(coord->EnrollOrReconnect(dup_hello, issued->raw_token, now_ms + 300).error() ==
          CoordinatorError::NodeAlreadyConnected);

    // After explicit disconnect, reconnect succeeds and increments connection_epoch.
    REQUIRE(coord->DisconnectNode("node-b", 1, now_ms + 400).has_value());
    auto welcome2 = coord->EnrollOrReconnect(dup_hello, issued->raw_token, now_ms + 500);
    REQUIRE(welcome2.has_value());
    CHECK(welcome2->connection_epoch == 2);

    // Expired enrollment token rejected.
    auto exp_tok = coord->IssueEnrollmentToken(1000, now_ms, 1);
    REQUIRE(exp_tok.has_value());
    auto exp_hello = MakeHello(kPendingControllerId, "node-exp", exp_tok->raw_token);
    CHECK(coord->EnrollOrReconnect(exp_hello, exp_tok->raw_token, now_ms + 1000).error() ==
          CoordinatorError::TokenExpired);
}

TEST_CASE("control_coordinator: heartbeat epoch fencing and liveness timeout preserve commands") {
    TempDir dir("coord_liveness");
    ControlCoordinatorOptions opts;
    opts.heartbeat_timeout_ms = 5000;
    auto coord = ControlCoordinator::Create(MakeControlConfig(dir, 1000), "ctrl-1", opts);
    REQUIRE(coord.has_value());

    const std::int64_t t0 = 1700001000000LL;
    auto tok = coord->IssueEnrollmentToken(60000, t0, 1);
    REQUIRE(tok.has_value());
    auto w1 = coord->EnrollOrReconnect(MakeHello(kPendingControllerId, "node-1", tok->raw_token),
                                       tok->raw_token, t0);
    REQUIRE(w1.has_value());

    HeartbeatPayload hb;
    hb.controller_id = "ctrl-1";
    hb.node_id = "node-1";
    hb.boot_id = "boot-1";
    hb.connection_epoch = 1;
    hb.seq = 1;
    hb.timestamp_ms = t0 + 1000;
    hb.readiness = NodeReadiness{true, true, true, NodeHealthState::Healthy, 0, 2, 0,
                                 static_cast<std::uint64_t>(t0 + 1000), "ok"};
    REQUIRE(coord->RecordHeartbeat(hb, t0 + 1000).has_value());

    // Queue a session open command (idempotent on same payload, conflict on different).
    auto q1 = coord->QueueOpenSession("cmd-open-1", "node-1", "proj-a", "/work/a", "sess-1",
                                      ResultSyncMode::Preview, "node-policy-1", 1, t0 + 1100);
    REQUIRE(q1.has_value());
    auto q1_dup = coord->QueueOpenSession("cmd-open-1", "node-1", "proj-a", "/work/a", "sess-1",
                                          ResultSyncMode::Preview, "node-policy-1", 1, t0 + 1105);
    REQUIRE(q1_dup.has_value());
    CHECK(q1_dup->payload_sha256 == q1->payload_sha256);
    CHECK(coord->QueueOpenSession("cmd-open-1", "node-1", "proj-a", "/work/DIFFERENT", "sess-1",
                                  ResultSyncMode::Preview, "node-policy-1", 1, t0 + 1106)
              .error() == CoordinatorError::CommandConflict);

    // Timeout marks node Offline without cancelling accepted session or command.
    const auto offline_ids = coord->EvaluateLiveness(t0 + 7000);
    REQUIRE(offline_ids.size() == 1);
    CHECK(offline_ids[0] == "node-1");
    const auto node = coord->GetNode("node-1");
    REQUIRE(node.has_value());
    CHECK_FALSE(node->readiness.online);
    CHECK_FALSE(node->readiness.accepting_work);
    CHECK(node->readiness.state == NodeHealthState::Offline);
    CHECK(node->readiness.reason_code == "heartbeat_timeout");
    REQUIRE(coord->GetSession("node-1", "sess-1").has_value());
    REQUIRE(coord->GetCommand("cmd-open-1").has_value());

    // Reconnect increments epoch to 2; stale epoch 1 heartbeat and poll are rejected.
    auto w2 = coord->EnrollOrReconnect(
        MakeHello("ctrl-1", "node-1", tok->raw_token, "boot-2"), tok->raw_token, t0 + 8000);
    REQUIRE(w2.has_value());
    CHECK(w2->connection_epoch == 2);
    CHECK(coord->RecordHeartbeat(hb, t0 + 8100).error() == CoordinatorError::StaleConnectionEpoch);
    CHECK(coord->PollNodeCommands("node-1", 1).error() == CoordinatorError::StaleConnectionEpoch);

    // Undispatched command is delivered cleanly on epoch 2.
    auto polled = coord->PollNodeCommands("node-1", 2);
    REQUIRE(polled.has_value());
    REQUIRE(polled->size() == 1);
    CHECK(polled->at(0).command_id == "cmd-open-1");
    CHECK(polled->at(0).connection_epoch == 2);
}

TEST_CASE("control_coordinator: UI stream dedup, conflict detection, history_gap, and restart") {
    TempDir dir("coord_ui_restart");
    ControlCoordinatorOptions opts;
    opts.max_ui_records_per_session = 2;
    auto coord = ControlCoordinator::Create(MakeControlConfig(dir), "ctrl-persist", opts);
    REQUIRE(coord.has_value());

    const std::int64_t t0 = 1700002000000LL;
    auto tok = coord->IssueEnrollmentToken(60000, t0, 1);
    REQUIRE(tok.has_value());
    REQUIRE(coord->EnrollOrReconnect(
        MakeHello(kPendingControllerId, "node-b", tok->raw_token), tok->raw_token, t0).has_value());

    lubancode::runtime::SecretRedactor secrets;
    UiStreamOpenOptions ui_opts;
    ui_opts.ledger_path = dir.path / "local_node_ui.jsonl";
    ui_opts.node_id = "node-b";
    ui_opts.session_id = "sess-1";
    ui_opts.policy_version = "node-policy-1";
    auto ledger = UiStreamLedger::Open(ui_opts, secrets);
    REQUIRE(ledger.has_value());

    auto r1 = ledger->Append({"src-1", std::nullopt, "user_message", {{"text", "m1"}}}, secrets);
    auto r2 = ledger->Append({"src-2", std::nullopt, "assistant_message", {{"text", "m2"}}}, secrets);
    auto r3 = ledger->Append({"src-3", std::nullopt, "assistant_message", {{"text", "m3"}}}, secrets);
    REQUIRE(r1.has_value());
    REQUIRE(r2.has_value());
    REQUIRE(r3.has_value());

    auto ack1 = coord->IngestUiStreamBatch("node-b", "sess-1", ledger->ui_stream_id(),
                                           {*r1, *r2, *r3});
    REQUIRE(ack1.has_value());
    CHECK(ack1->acked_ui_seq == 3);
    CHECK(ack1->duplicate_count == 0);

    // Re-ingest duplicate record.
    auto ack_dup = coord->IngestUiStreamBatch("node-b", "sess-1", ledger->ui_stream_id(), {*r2});
    REQUIRE(ack_dup.has_value());
    CHECK(ack_dup->duplicate_count == 1);

    // Conflicting content at same ui_seq with valid digest is rejected as UiStreamConflict.
    auto ledger2 = UiStreamLedger::Open(
        {dir.path / "alt_ui.jsonl", "node-b", "sess-1", "node-policy-1", 0}, secrets);
    REQUIRE(ledger2.has_value());
    REQUIRE(ledger2->ui_stream_id() == ledger->ui_stream_id());
    auto x1 = ledger2->Append({"alt-1", std::nullopt, "user_message", {{"text", "m1"}}}, secrets);
    auto x2 = ledger2->Append({"alt-2", std::nullopt, "assistant_message", {{"text", "DIFF"}}}, secrets);
    REQUIRE(x1.has_value());
    REQUIRE(x2.has_value());
    CHECK(coord->IngestUiStreamBatch("node-b", "sess-1", ledger->ui_stream_id(), {*x2}).error() ==
          CoordinatorError::UiStreamConflict);

    // Tampered record whose digest no longer matches its payload is rejected as InvalidPayload.
    UiStreamRecord bad_digest = *r2;
    bad_digest.payload = nlohmann::json{{"text", "tampered"}};
    CHECK(coord->IngestUiStreamBatch("node-b", "sess-1", ledger->ui_stream_id(), {bad_digest})
              .error() == CoordinatorError::InvalidPayload);

    // Because max_ui_records_per_session = 2, seq 1 was trimmed -> after_ui_seq=0 reports gap.
    auto page = coord->ReadSessionUiStream("node-b", "sess-1", ledger->ui_stream_id(), 0);
    REQUIRE(page.has_value());
    CHECK(page->history_gap);
    CHECK(page->earliest_available_ui_seq == 2);
    REQUIRE(page->records.size() == 2);
    CHECK(page->records[0].ui_seq == 2);
    CHECK(page->records[1].ui_seq == 3);

    // Restart ControlCoordinator from state_dir and verify state survived.
    auto reopened = ControlCoordinator::Open(MakeControlConfig(dir), opts);
    REQUIRE(reopened.has_value());
    CHECK(reopened->controller_id() == "ctrl-persist");
    auto page2 = reopened->ReadSessionUiStream("node-b", "sess-1", ledger->ui_stream_id(), 0);
    REQUIRE(page2.has_value());
    CHECK(page2->history_gap);
    REQUIRE(page2->records.size() == 2);
}

TEST_CASE("control_coordinator: two-tier full result chunk reassembly and router auth") {
    TempDir dir("coord_chunk_http");
    auto coord = ControlCoordinator::Create(MakeControlConfig(dir), "ctrl-http");
    REQUIRE(coord.has_value());

    const std::int64_t t0 = 1700003000000LL;
    auto tok = coord->IssueEnrollmentToken(60000, t0, 1);
    REQUIRE(tok.has_value());
    REQUIRE(coord->EnrollOrReconnect(
        MakeHello(kPendingControllerId, "node-b", tok->raw_token), tok->raw_token, t0).has_value());

    // Node full policy off -> QueueOpenSession(Full) rejected with full_result_sync_disabled.
    CHECK(coord->QueueOpenSession("c1", "node-b", "proj-a", "/work/a", "sess-full",
                                  ResultSyncMode::Full, "node-policy-1", 1, t0)
              .error() == CoordinatorError::FullResultSyncDisabled);

    REQUIRE(coord->SetNodeResultSyncPolicy("node-b", true, "node-policy-1").has_value());
    REQUIRE(coord->QueueOpenSession("c2", "node-b", "proj-a", "/work/a", "sess-full",
                                    ResultSyncMode::Full, "node-policy-1", 1, t0).has_value());

    auto node_policy = ParseNodeResultSyncPolicy(
        nlohmann::json{{"allow_full_tool_results", true}}, "node-policy-1");
    REQUIRE(node_policy.has_value());
    SessionResultSyncPolicy session_policy{"sess-full", ResultSyncMode::Full, 1};
    ResultSyncIdentity id{"sess-full", "tc-1", "res-1", "op-1", "turn-1", "ev-1"};
    SavedToolResult saved{ResultContentKind::Text, true, true, "abcdefghij", 10};
    lubancode::runtime::SecretRedactor secrets;
    auto reader = ChunkReader::Create(*node_policy, session_policy, id, saved, secrets,
                                      ResultChunkOptions{4, kMaxChunkedResultTotalBytes});
    REQUIRE(reader.has_value());

    auto c0 = reader->NextChunk(*node_policy, session_policy, secrets);
    auto c1 = reader->NextChunk(*node_policy, session_policy, secrets);
    auto c2 = reader->NextChunk(*node_policy, session_policy, secrets);
    REQUIRE(c0.has_value());
    REQUIRE(c1.has_value());
    REQUIRE(c2.has_value());

    // Reject when node_allow_full is false at ingestion time.
    CHECK(coord->IngestResultChunk("node-b", *c0, false, "node-policy-1").error() ==
          CoordinatorError::FullResultSyncDisabled);

    auto r0 = coord->IngestResultChunk("node-b", *c0, true, "node-policy-1");
    auto r1 = coord->IngestResultChunk("node-b", *c1, true, "node-policy-1");
    auto r2 = coord->IngestResultChunk("node-b", *c2, true, "node-policy-1");
    REQUIRE(r0.has_value());
    REQUIRE(r1.has_value());
    REQUIRE(r2.has_value());
    CHECK_FALSE(r0->has_value());
    CHECK_FALSE(r1->has_value());
    REQUIRE(r2->has_value());
    CHECK((*r2)->text == "abcdefghij");

    // Verify router rejects unauthenticated requests and allows /healthz without secrets.
    ControlHttpRouterOptions router_opts;
    router_opts.clock_ms = [t0] { return t0; };
    ControlHttpRouter router(*coord, router_opts);

    const auto health = router.Handle({"GET", "/healthz", {}, ""});
    CHECK(health.status == 200);
    const auto unauth = router.Handle({"POST", "/api/v1/remote/heartbeat", {}, "{}"});
    CHECK(unauth.status == 401);
    CHECK(unauth.body.find(tok->raw_token) == std::string::npos);
}
