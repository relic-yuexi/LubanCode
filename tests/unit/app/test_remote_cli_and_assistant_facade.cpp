#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "app/assistant_remote_facade.hpp"
#include "app/remote_command.hpp"
#include "app_server/dispatcher.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/experiment_bridge.hpp"
#include "remote/http_wire.hpp"
#include "remote/node_runtime.hpp"
#include "remote/result_chunker.hpp"
#include "remote/result_sync.hpp"
#include "runtime/secret_resolver.hpp"

using namespace lubancode;
using namespace lubancode::app;

namespace {

std::atomic<unsigned long long> g_seq{0};

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const char* tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_seq.fetch_add(1, std::memory_order_relaxed);
        path = std::filesystem::temp_directory_path() /
               platform::Utf8ToPath(std::string("lubancode_remote_cli_test_") + tag + "_" +
                                    std::to_string(stamp) + "_" + std::to_string(seq));
        REQUIRE(platform::CreateSecureDirectory(platform::FileIoPath(path)).has_value());
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void WriteTextFile(const std::filesystem::path& path, const std::string& content) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(platform::FileIoPath(path), std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out << content;
}

nlohmann::json MakeJobReply(std::string_view runner_id,
                            std::string_view job_id,
                            std::string_view job_nonce,
                            std::string_view session_id,
                            std::string_view state,
                            nlohmann::json exit_code = nullptr,
                            bool cancel_requested = false) {
    return nlohmann::json{
        {"ok", true},
        {"runner_id", runner_id},
        {"job",
         {
             {"job_id", job_id},
             {"job_nonce", job_nonce},
             {"session_id", session_id},
             {"state", state},
             {"exit_code", exit_code},
             {"error_code", ""},
             {"cancel_requested", cancel_requested},
         }},
    };
}

}  // namespace

TEST_CASE("remote_command: ParseListenEndpoint validates host and port") {
    const auto ok_v4 = ParseListenEndpoint("127.0.0.1:7443");
    REQUIRE(ok_v4.has_value());
    CHECK(ok_v4->host == "127.0.0.1");
    CHECK(ok_v4->port == 7443);

    const auto ok_lh = ParseListenEndpoint("localhost:8080");
    REQUIRE(ok_lh.has_value());
    CHECK(ok_lh->host == "localhost");
    CHECK(ok_lh->port == 8080);

    CHECK_FALSE(ParseListenEndpoint("").has_value());
    CHECK_FALSE(ParseListenEndpoint("127.0.0.1").has_value());
    CHECK_FALSE(ParseListenEndpoint(":7443").has_value());
    CHECK_FALSE(ParseListenEndpoint("127.0.0.1:0").has_value());
    CHECK_FALSE(ParseListenEndpoint("127.0.0.1:65536").has_value());
    CHECK_FALSE(ParseListenEndpoint("127.0.0.1:abc").has_value());
    CHECK_FALSE(ParseListenEndpoint("127.0.0.1: 80").has_value());
    CHECK_FALSE(ParseListenEndpoint("::1:7443").has_value());
}

TEST_CASE("remote_command: ParseHttpWireRequest handles valid, incomplete, oversized, and malformed") {
    const std::string get_req =
        "GET /api/v1/remote/commands/sse?foo=1&bar=2 HTTP/1.1\r\n"
        "Host: 127.0.0.1:7443\r\n"
        "X-Luban-Node-Id: node-1\r\n\r\n";
    const auto parsed_get = ParseHttpWireRequest(get_req);
    REQUIRE(parsed_get.status == HttpParseStatus::Ok);
    CHECK(parsed_get.request.method == "GET");
    CHECK(parsed_get.request.path == "/api/v1/remote/commands/sse?foo=1&bar=2");
    CHECK(StripHttpQuery(parsed_get.request.path) == "/api/v1/remote/commands/sse");
    CHECK(parsed_get.request.body.empty());
    CHECK(parsed_get.request.headers.size() == 2);

    const std::string post_req =
        "POST /api/v1/remote/heartbeat HTTP/1.1\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 13\r\n\r\n"
        "{\"ok\":true}\r\n";
    const auto parsed_post = ParseHttpWireRequest(post_req);
    REQUIRE(parsed_post.status == HttpParseStatus::Ok);
    CHECK(parsed_post.request.body == "{\"ok\":true}\r\n");

    const std::string partial_body =
        "POST /api/v1/remote/heartbeat HTTP/1.1\r\n"
        "Content-Length: 50\r\n\r\n"
        "short";
    CHECK(ParseHttpWireRequest(partial_body).status == HttpParseStatus::Incomplete);

    const auto too_big_hdr = ParseHttpWireRequest(get_req, /*max_header_bytes=*/16, 1024);
    CHECK(too_big_hdr.status == HttpParseStatus::HeaderTooLarge);

    const std::string big_body_req =
        "POST /api/v1/remote/heartbeat HTTP/1.1\r\n"
        "Content-Length: 100\r\n\r\n";
    const auto too_big_body = ParseHttpWireRequest(big_body_req, 1024, /*max_body_bytes=*/16);
    CHECK(too_big_body.status == HttpParseStatus::BodyTooLarge);

    const std::string traversal =
        "GET /api/../../etc/passwd HTTP/1.1\r\nHost: localhost\r\n\r\n";
    CHECK(ParseHttpWireRequest(traversal).status == HttpParseStatus::Malformed);

    const std::string enc_traversal =
        "GET /api/%2e%2e/secret HTTP/1.1\r\nHost: localhost\r\n\r\n";
    CHECK(ParseHttpWireRequest(enc_traversal).status == HttpParseStatus::Malformed);

    const std::string bad_te =
        "POST /api/v1/remote/heartbeat HTTP/1.1\r\n"
        "Transfer-Encoding: chunked\r\n\r\n";
    CHECK(ParseHttpWireRequest(bad_te).status == HttpParseStatus::Malformed);

    const std::string conflict_cl =
        "POST /api/v1/remote/heartbeat HTTP/1.1\r\n"
        "Content-Length: 2\r\n"
        "Content-Length: 4\r\n\r\nabcd";
    CHECK(ParseHttpWireRequest(conflict_cl).status == HttpParseStatus::Malformed);

    const std::string bad_line = "BROKEN\r\n\r\n";
    CHECK(ParseHttpWireRequest(bad_line).status == HttpParseStatus::Malformed);
}

TEST_CASE("remote_command: FormatHttpWireResponse formats cleanly and drops CRLF header injection") {
    remote::HttpWireResponse resp;
    resp.status = 200;
    resp.content_type = "application/json; charset=utf-8";
    resp.headers.emplace_back("X-Safe", "ok");
    resp.headers.emplace_back("X-Bad", "inject\r\nSet-Cookie: evil=1");
    resp.headers.emplace_back("Content-Length", "99999");
    resp.body = "{\"ok\":true}";

    const std::string wire = FormatHttpWireResponse(resp);
    CHECK(wire.find("HTTP/1.1 200 OK\r\n") == 0);
    CHECK(wire.find("Content-Length: 11\r\n") != std::string::npos);
    CHECK(wire.find("Connection: close\r\n") != std::string::npos);
    CHECK(wire.find("X-Safe: ok\r\n") != std::string::npos);
    CHECK(wire.find("Set-Cookie") == std::string::npos);
    CHECK(wire.find("99999") == std::string::npos);
    CHECK(wire.ends_with("\r\n\r\n{\"ok\":true}"));
}

TEST_CASE("remote_command: control token-create, status, nodes and node status leak zero secrets") {
    TempDir tmp("cli");
    const auto state_dir = tmp.path / "ctrl_state";
    const auto ctrl_toml = tmp.path / "control.toml";
    WriteTextFile(
        ctrl_toml,
        "[control]\n"
        "listen_addr = \"127.0.0.1:7443\"\n"
        "state_dir = \"" + platform::PathToUtf8(state_dir) + "\"\n"
        "heartbeat_interval_ms = 5000\n");

    const auto help = ExecuteControlCliSubcommand({"--help"});
    CHECK(help.exit_code == 0);
    CHECK(help.stdout_text.find("token-create") != std::string::npos);

    const auto token_res = ExecuteControlCliSubcommand(
        {"token-create", "--config", platform::PathToUtf8(ctrl_toml), "--ttl-ms", "60000", "--max-uses", "2"});
    REQUIRE(token_res.exit_code == 0);
    const auto token_json = nlohmann::json::parse(token_res.stdout_text);
    const std::string raw_token = token_json.at("token").get<std::string>();
    const std::string fp = token_json.at("fingerprint").get<std::string>();
    CHECK(raw_token.size() > 16);
    CHECK(fp.size() == 64);

    const auto status_res = ExecuteControlCliSubcommand(
        {"status", "--config", platform::PathToUtf8(ctrl_toml)});
    REQUIRE(status_res.exit_code == 0);
    CHECK(status_res.stdout_text.find(raw_token) == std::string::npos);
    CHECK(status_res.stdout_text.find(fp) == std::string::npos);
    const auto status_json = nlohmann::json::parse(status_res.stdout_text);
    CHECK(status_json.at("nodeCount") == 0);
    CHECK(status_json.at("sessionCount") == 0);
    CHECK(status_json.at("healthy") == true);

    const auto nodes_res = ExecuteControlCliSubcommand(
        {"nodes", "--config", platform::PathToUtf8(ctrl_toml)});
    REQUIRE(nodes_res.exit_code == 0);
    CHECK(nodes_res.stdout_text.find(raw_token) == std::string::npos);
    CHECK(nodes_res.stdout_text.find(fp) == std::string::npos);
    const auto nodes_json = nlohmann::json::parse(nodes_res.stdout_text);
    CHECK(nodes_json.is_array());
    CHECK(nodes_json.empty());

    const auto node_toml = tmp.path / "node.toml";
    const auto node_state = tmp.path / "node_state";
    WriteTextFile(
        node_toml,
        "[node]\n"
        "control_url = \"http://127.0.0.1:7443\"\n"
        "credential_env = \"LUBAN_NODE_TEST_TOKEN\"\n"
        "state_dir = \"" + platform::PathToUtf8(node_state) + "\"\n"
        "node_label = \"worker-a\"\n");

    const auto node_help = ExecuteNodeCliSubcommand({"--help"});
    CHECK(node_help.exit_code == 0);
    CHECK(node_help.stdout_text.find("serve") != std::string::npos);

    const auto node_status = ExecuteNodeCliSubcommand(
        {"status", "--config", platform::PathToUtf8(node_toml)});
    REQUIRE(node_status.exit_code == 0);
    const auto node_status_json = nlohmann::json::parse(node_status.stdout_text);
    CHECK(node_status_json.at("nodeLabel") == "worker-a");
    CHECK(node_status_json.at("enrolled") == false);
    CHECK(node_status_json.at("allowFullToolResults") == false);
}

TEST_CASE("assistant_remote_facade: node lifecycle, two-tier result/read_full, approval material, and experiments") {
    TempDir tmp("facade");
    std::int64_t clock_ms = 1700000000000LL;
    std::vector<std::pair<std::string, nlohmann::json>> events;

    AssistantRemoteFacade::Options opts;
    opts.state_dir = tmp.path / "remote_control";
    opts.known_secrets = {"SUPER_SECRET_VALUE_42"};
    opts.now_ms = [&clock_ms]() { return clock_ms; };
    opts.event_sink = [&events](const std::string& method, const nlohmann::json& params) {
        events.emplace_back(method, params);
    };

    auto created = AssistantRemoteFacade::Create(opts);
    REQUIRE(created.has_value());
    auto facade = *created;

    // 1. Unconfigured experiment/list and experiment/logs
    {
        AssistantRemoteFacade::RpcError err;
        const auto exp_list = facade->HandleExperimentList(nlohmann::json::object(), err);
        CHECK(err.code == 0);
        CHECK(exp_list.at("jobs").empty());
        CHECK(exp_list.at("configured") == false);

        const auto exp_logs = facade->HandleExperimentLogs(
            nlohmann::json{{"sessionId", "s1"}, {"jobId", "j1"}}, err);
        CHECK(err.code != 0);
        CHECK(err.error_code == "runner.full_log_sync_disabled");
    }

    // 2. Enroll -> Register -> List -> Heartbeat
    AssistantRemoteFacade::RpcError err;
    const auto token = facade->HandleNodeEnrollToken(
        nlohmann::json{{"ttlMs", 60000}, {"maxUses", 1}}, err);
    REQUIRE(err.code == 0);
    const std::string raw_token = token.at("token").get<std::string>();
    const std::string fp = token.at("fingerprint").get<std::string>();

    const auto reg = facade->HandleNodeRegister(
        nlohmann::json{
            {"nodeId", "node-1"},
            {"label", "GPU Box"},
            {"proofSecret", raw_token},
            {"workerConcurrencyLimit", 4},
        },
        err);
    REQUIRE(err.code == 0);
    CHECK(reg.at("nodeId") == "node-1");
    CHECK(reg.dump().find(raw_token) == std::string::npos);
    const std::uint64_t epoch = reg.at("connectionEpoch").get<std::uint64_t>();
    const std::uint64_t seq_after_reg = reg.at("uiSeq").get<std::uint64_t>();
    CHECK(seq_after_reg == 1);

    const auto list_res = facade->HandleNodeList(nlohmann::json::object(), err);
    REQUIRE(err.code == 0);
    CHECK(list_res.at("replace") == true);
    REQUIRE(list_res.at("nodes").size() == 1);
    CHECK(list_res.at("nodes")[0].at("nodeId") == "node-1");
    CHECK(list_res.dump().find(raw_token) == std::string::npos);
    CHECK(list_res.dump().find(fp) == std::string::npos);

    clock_ms += 1000;
    const auto hb = facade->HandleNodeHeartbeat(
        nlohmann::json{
            {"nodeId", "node-1"},
            {"connectionEpoch", epoch},
            {"seq", 1},
            {"state", "Online/Ready"},
            {"alive", true},
            {"online", true},
            {"activeWorkers", 1},
            {"workerConcurrencyLimit", 4},
            {"activeExperiments", 0},
            {"reasonCode", "ready"},
        },
        err);
    REQUIRE(err.code == 0);
    CHECK(hb.at("state") == "Online/Ready");
    CHECK(hb.at("acceptingWork") == true);
    CHECK(hb.at("uiSeq").get<std::uint64_t>() > seq_after_reg);

    nlohmann::json status = nlohmann::json::object();
    facade->AugmentStatus(status);
    REQUIRE(status.contains("nodes"));
    CHECK(status.at("nodes").size() == 1);
    CHECK(status.at("uiSeq").get<std::uint64_t>() == hb.at("uiSeq").get<std::uint64_t>());

    // 3. result/read_full enforces two-tier policy
    {
        AssistantRemoteFacade::RpcError deny_err;
        (void)facade->HandleResultReadFull(
            nlohmann::json{{"sessionId", "sess-full"}, {"toolCallId", "tc-1"}, {"resultId", "r-1"}},
            deny_err);
        CHECK(deny_err.code != 0);
        CHECK(deny_err.error_code == "full_result_sync_disabled");

        // QueueOpenSession rejects Full while node allow_full_tool_results is false.
        const auto open_denied = facade->coordinator().QueueOpenSession(
            "cmd-open-denied", "node-1", "proj-1", "/srv/proj", "sess-denied",
            remote::ResultSyncMode::Full, "node-policy-1", 1, clock_ms);
        REQUIRE_FALSE(open_denied.has_value());
        CHECK(open_denied.error() == remote::CoordinatorError::FullResultSyncDisabled);

        // Open a Preview session while node is false -> denied.
        REQUIRE(facade->coordinator().QueueOpenSession(
            "cmd-open-preview", "node-1", "proj-1", "/srv/proj", "sess-preview",
            remote::ResultSyncMode::Preview, "node-policy-1", 1, clock_ms).has_value());

        // Enable Node allow_full_tool_results: Preview session is STILL denied.
        REQUIRE(facade->coordinator().SetNodeResultSyncPolicy(
            "node-1", true, "node-policy-1").has_value());
        AssistantRemoteFacade::RpcError deny_preview_err;
        (void)facade->HandleResultReadFull(
            nlohmann::json{{"sessionId", "sess-preview"}, {"toolCallId", "tc-1"}, {"resultId", "r-1"}},
            deny_preview_err);
        CHECK(deny_preview_err.code != 0);
        CHECK(deny_preview_err.error_code == "full_result_sync_disabled");

        // Now open Full session with BOTH tiers authorized and ingest a full chunked result.
        REQUIRE(facade->coordinator().QueueOpenSession(
            "cmd-open-full", "node-1", "proj-1", "/srv/proj", "sess-full",
            remote::ResultSyncMode::Full, "node-policy-1", 1, clock_ms).has_value());
        auto node_policy = remote::ParseNodeResultSyncPolicy(
            nlohmann::json{{"allow_full_tool_results", true}}, "node-policy-1");
        REQUIRE(node_policy.has_value());
        const remote::SessionResultSyncPolicy session_policy{
            "sess-full", remote::ResultSyncMode::Full, 1};
        const remote::ResultSyncIdentity rid{
            "sess-full", "tc-1", "r-1", "op-1", "turn-1", "evt-1"};
        const std::string full_text = "full-result-payload-utf8-ok";
        const remote::SavedToolResult saved{
            remote::ResultContentKind::Text, true, true, full_text, full_text.size()};
        runtime::SecretRedactor redactor;
        remote::ResultChunkOptions chunk_opts;
        chunk_opts.chunk_max_bytes = 8;
        auto reader = remote::ChunkReader::Create(
            *node_policy, session_policy, rid, saved, redactor, chunk_opts);
        REQUIRE(reader.has_value());
        while (reader->has_next()) {
            auto chunk = reader->NextChunk(*node_policy, session_policy, redactor);
            REQUIRE(chunk.has_value());
            REQUIRE(facade->coordinator().IngestResultChunk(
                "node-1", *chunk, true, "node-policy-1").has_value());
        }

        AssistantRemoteFacade::RpcError ok_err;
        const auto full_res = facade->HandleResultReadFull(
            nlohmann::json{{"sessionId", "sess-full"}, {"toolCallId", "tc-1"}, {"resultId", "r-1"}},
            ok_err);
        REQUIRE(ok_err.code == 0);
        CHECK(full_res.at("mode") == "full");
        CHECK(full_res.at("truncated") == false);
        CHECK(full_res.at("text") == full_text);

        const auto chunked_res = facade->HandleResultReadFull(
            nlohmann::json{
                {"sessionId", "sess-full"},
                {"toolCallId", "tc-1"},
                {"resultId", "r-1"},
                {"chunked", true},
                {"chunkMaxBytes", 8},
            },
            ok_err);
        REQUIRE(ok_err.code == 0);
        CHECK(chunked_res.at("mode") == "full");
        REQUIRE(chunked_res.contains("chunks"));
        CHECK(chunked_res.at("chunks").size() >= 2);

        // Revoking node allow_full_tool_results denies the Full session immediately.
        REQUIRE(facade->coordinator().SetNodeResultSyncPolicy(
            "node-1", false, "node-policy-1").has_value());
        AssistantRemoteFacade::RpcError revoke_err;
        (void)facade->HandleResultReadFull(
            nlohmann::json{{"sessionId", "sess-full"}, {"toolCallId", "tc-1"}, {"resultId", "r-1"}},
            revoke_err);
        CHECK(revoke_err.code != 0);
        CHECK(revoke_err.error_code == "full_result_sync_disabled");
    }

    // 4. approval/extract_material enforces whitelist, redaction, and local fallback
    {
        AssistantRemoteFacade::RpcError mat_err;
        const auto cmd_mat = facade->HandleApprovalExtractMaterial(
            nlohmann::json{
                {"requestId", "req-cmd-1"},
                {"sessionId", "sess-1"},
                {"toolName", "run_shell"},
                {"toolClass", "Command"},
                {"rawArgumentsJson", "{\"cmd\":\"ls\",\"secret\":\"SUPER_SECRET_VALUE_42\"}"},
                {"summaryFields",
                 {
                     {"executable", "/bin/ls"},
                     {"command_summary", "ls dir=SUPER_SECRET_VALUE_42"},
                     {"cwd", "/tmp"},
                     {"apiKey", "drop-secret"},
                     {"unlisted", "drop-me"},
                 }},
            },
            mat_err);
        REQUIRE(mat_err.code == 0);
        CHECK(cmd_mat.at("requiresLocalFallback") == false);
        CHECK(cmd_mat.at("redacted") == true);
        CHECK(cmd_mat.at("summaryFields").contains("executable"));
        CHECK_FALSE(cmd_mat.at("summaryFields").contains("apiKey"));
        CHECK_FALSE(cmd_mat.at("summaryFields").contains("unlisted"));
        CHECK(cmd_mat.dump().find("SUPER_SECRET_VALUE_42") == std::string::npos);

        const auto ext_mat = facade->HandleApprovalExtractMaterial(
            nlohmann::json{
                {"requestId", "req-ext-1"},
                {"sessionId", "sess-1"},
                {"toolName", "post_webhook"},
                {"toolClass", "ExternalAction"},
                {"rawArgumentsJson", "{\"url\":\"https://example.com\"}"},
                {"summaryFields", {{"action", "post"}, {"target", "example.com"}}},
            },
            mat_err);
        REQUIRE(mat_err.code == 0);
        CHECK(ext_mat.at("requiresLocalFallback") == true);
        CHECK(ext_mat.at("summaryFields").empty());
    }

    // 5. Configured mock runner lifecycle via facade + Dispatcher
    {
        constexpr const char* kRunnerId = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        constexpr const char* kJobId = "33333333333333333333333333333331";
        constexpr const char* kJobNonce = "44444444444444444444444444444441";
        int cancel_calls = 0;

        AssistantRemoteFacade::Options runner_opts;
        runner_opts.state_dir = tmp.path / "remote_with_runner";
        runner_opts.runner_state_root = tmp.path / "runner_mailbox";
        runner_opts.runner_id = kRunnerId;
        runner_opts.now_ms = [&clock_ms]() { return clock_ms; };
        runner_opts.event_sink = [&events](const std::string& method, const nlohmann::json& params) {
            events.emplace_back(method, params);
        };
        runner_opts.runner_transport = [&](const std::string& expected_id,
                                           const nlohmann::json& req)
            -> std::expected<nlohmann::json, remote::ExperimentBridgeError> {
            const std::string method = req.value("method", "");
            if (method == "job.start") {
                return MakeJobReply(expected_id, kJobId, kJobNonce, "sess-exp", "running");
            }
            if (method == "job.get") {
                return MakeJobReply(expected_id, kJobId, kJobNonce, "sess-exp", "running");
            }
            if (method == "job.cancel") {
                ++cancel_calls;
                return MakeJobReply(expected_id, kJobId, kJobNonce, "sess-exp", "cancelled", 130, true);
            }
            return std::unexpected(remote::ExperimentBridgeError::TransportError);
        };

        auto runner_facade_res = AssistantRemoteFacade::Create(runner_opts);
        REQUIRE(runner_facade_res.has_value());
        auto runner_facade = *runner_facade_res;
        CHECK(runner_facade->runner_configured());

        app_server::Dispatcher dispatcher;
        RegisterAssistantRemoteMethods(dispatcher, runner_facade);

        app_server::DispatchContext ctx;
        app_server::IncomingRequest init_req{1, "initialize", nlohmann::json::object()};
        (void)dispatcher.HandleRequest(init_req, ctx);
        app_server::IncomingNotification init_note{"initialized", nlohmann::json::object()};
        (void)dispatcher.HandleNotification(init_note, ctx);

        app_server::IncomingRequest start_req{
            2,
            "experiment/start",
            nlohmann::json{
                {"sessionId", "sess-exp"},
                {"projectId", "proj-1"},
                {"clientJobId", "cj-1"},
                {"executable", "/usr/bin/python3"},
                {"args", nlohmann::json::array({"train.py"})},
                {"cwd", "/srv/proj"},
            },
        };
        const auto start_out = dispatcher.HandleRequest(start_req, ctx);
        REQUIRE(start_out.outbound.size() == 1);
        const auto start_json = nlohmann::json::parse(start_out.outbound[0]);
        REQUIRE(start_json.contains("result"));
        CHECK(start_json.at("result").at("jobId") == kJobId);
        CHECK(start_json.at("result").at("fullLogDisabled") == true);

        AssistantRemoteFacade::RpcError rerr;
        const auto exp_list = runner_facade->HandleExperimentList(nlohmann::json::object(), rerr);
        REQUIRE(rerr.code == 0);
        CHECK(exp_list.at("configured") == true);
        CHECK(exp_list.at("jobs").size() == 1);

        const auto cancelled = runner_facade->HandleExperimentCancel(
            nlohmann::json{{"sessionId", "sess-exp"}, {"jobId", kJobId}}, rerr);
        REQUIRE(rerr.code == 0);
        CHECK(cancelled.at("state") == "cancelled");
        CHECK(cancel_calls == 1);

        bool saw_node_status = false;
        bool saw_exp_event = false;
        bool saw_job_event = false;
        for (const auto& [m, p] : events) {
            (void)p;
            if (m == "node/status") saw_node_status = true;
            if (m == "experiment/event") saw_exp_event = true;
            if (m == "assistant/job/event") saw_job_event = true;
        }
        CHECK(saw_node_status);
        CHECK(saw_exp_event);
        CHECK(saw_job_event);
    }
}

TEST_CASE("assistant_remote_facade: live TCP loopback HTTP server, turn/start, stream, approvals, and result/read_full") {
    TempDir tmp("live_http");
    const std::int64_t t0 = 1700050000000LL;
    const std::string secret_text = "LIVE_FULL_SECRET_99";

    std::mutex events_mutex;
    std::vector<std::pair<std::string, nlohmann::json>> events;
    std::mutex secret_mutex;
    std::string live_node_secret;

    AssistantRemoteFacade::Options opts;
    opts.state_dir = tmp.path / "ctrl";
    opts.default_project_path = platform::PathToUtf8(tmp.path / "default_proj");
    opts.known_secrets = {secret_text};
    opts.now_ms = [t0]() { return t0; };
    opts.node_secret_lookup = [&](std::string_view node_id) -> std::optional<std::string> {
        std::lock_guard<std::mutex> lock(secret_mutex);
        if (node_id == "node-live" && !live_node_secret.empty()) {
            return live_node_secret;
        }
        return std::nullopt;
    };
    opts.event_sink = [&](const std::string& method, const nlohmann::json& params) {
        std::lock_guard<std::mutex> lock(events_mutex);
        events.emplace_back(method, params);
    };

    auto created = AssistantRemoteFacade::Create(opts);
    REQUIRE(created.has_value());
    auto facade = *created;

    auto port = facade->StartControlHttpServer("127.0.0.1:0");
    REQUIRE(port.has_value());
    CHECK(*port > 0);
    const std::string listen_url = facade->control_listen_url();
    CHECK(listen_url == "http://127.0.0.1:" + std::to_string(*port));

    nlohmann::json status = nlohmann::json::object();
    facade->AugmentStatus(status);
    CHECK(status.at("controlListenUrl") == listen_url);
    CHECK(status.at("defaultProjectPath") == opts.default_project_path);

    AssistantRemoteFacade::RpcError err;
    const auto tok = facade->HandleNodeEnrollToken(
        nlohmann::json{{"ttlMs", 60000}, {"maxUses", 1}}, err);
    REQUIRE(err.code == 0);
    const std::string raw_token = tok.at("token").get<std::string>();
    {
        std::lock_guard<std::mutex> lock(secret_mutex);
        live_node_secret = raw_token;
    }

    runtime::SecretRedactor secrets;
    runtime::SecretValue secret_val{std::string(secret_text)};
    secrets.Register(secret_val);

    remote::NodeRuntimeOptions node_opts;
    node_opts.config.control_url = listen_url;
    node_opts.config.state_dir = platform::PathToUtf8(tmp.path / "node");
    node_opts.config.worker_concurrency_limit = 2;
    node_opts.config.allow_full_tool_results = true;
    node_opts.config.preview_max_bytes = 64;
    node_opts.config.node_label = "live-worker";
    node_opts.config.policy_version = "node-policy-1";
    node_opts.node_id = "node-live";
    node_opts.auth_secret = raw_token;
    node_opts.allowed_projects = {"proj-live"};
    node_opts.project_paths["proj-live"] = platform::PathToUtf8(tmp.path / "repo");
    const std::string long_padding(200, 'X');
    node_opts.turn_executor = [secret_text, long_padding](const remote::TurnExecutionRequest& req)
        -> std::expected<remote::TurnExecutionResult, std::string> {
        remote::TurnExecutionResult out;
        out.assistant_text = "live-reply:" + req.prompt;
        remote::ExecutedToolOutput tool;
        tool.tool_call_id = "tc-live-1";
        tool.result_id = "res-live-1";
        tool.persisted_event_id = "ev-live-1";
        tool.text = "head-" + secret_text + "-" + long_padding;
        tool.original_bytes = tool.text.size();
        out.tool_outputs.push_back(std::move(tool));
        return out;
    };

    auto node_res = remote::NodeRuntime::Create(std::move(node_opts));
    REQUIRE(node_res.has_value());
    auto node = std::move(*node_res);
    REQUIRE(node->Recover(t0, secrets).has_value());

    remote::HttpControlClient http_client(listen_url);
    REQUIRE(node->ConnectAndRegister(http_client, t0).has_value());
    REQUIRE(node->SendHeartbeat(http_client, t0).has_value());

    // Authorize full tool result sync on node before opening a full session.
    REQUIRE(facade->coordinator().SetNodeResultSyncPolicy(
        "node-live", true, "node-policy-1").has_value());

    // Start a turn via RPC; auto-opens session and queues session.open + turn.submit.
    const auto turn_res = facade->HandleRemoteTurnStart(
        nlohmann::json{
            {"nodeId", "node-live"},
            {"sessionId", "sess-live"},
            {"projectId", "proj-live"},
            {"resultSyncMode", "full"},
            {"prompt", "inspect-gpu"},
        },
        err);
    REQUIRE(err.code == 0);
    CHECK(turn_res.at("sessionId") == "sess-live");
    CHECK(turn_res.at("resultSyncMode") == "full");
    CHECK(turn_res.contains("commandId"));
    CHECK(turn_res.contains("turnId"));

    // Reading the stream before the node flushes returns an empty page instead of failing.
    const auto empty_stream = facade->HandleRemoteStreamRead(
        nlohmann::json{{"nodeId", "node-live"}, {"sessionId", "sess-live"}}, err);
    REQUIRE(err.code == 0);
    CHECK(empty_stream.at("records").empty());

    const auto sessions_res = facade->HandleRemoteSessionList(
        nlohmann::json{{"nodeId", "node-live"}}, err);
    REQUIRE(err.code == 0);
    REQUIRE(sessions_res.at("sessions").size() == 1);
    CHECK(sessions_res.at("sessions")[0].at("sessionId") == "sess-live");

    // Node polls commands and flushes UI stream over live HTTP.
    auto polled = node->PollAndProcessCommands(http_client, t0, secrets);
    REQUIRE(polled.has_value());
    CHECK(polled->receipts.size() == 2);
    auto flushed = node->FlushUiStreams(http_client, t0);
    REQUIRE(flushed.has_value());
    CHECK(*flushed >= 3);

    const auto stream_res = facade->HandleRemoteStreamRead(
        nlohmann::json{{"nodeId", "node-live"}, {"sessionId", "sess-live"}}, err);
    REQUIRE(err.code == 0);
    bool saw_assistant_msg = false;
    bool saw_preview_truncated = false;
    for (const auto& rec : stream_res.at("records")) {
        const std::string rtype = rec.value("recordType", "");
        if (rtype == "assistant_message" &&
            rec.at("payload").value("text", "") == "live-reply:inspect-gpu") {
            saw_assistant_msg = true;
        }
        if (rtype == "tool_result_preview") {
            CHECK(rec.dump().find(secret_text) == std::string::npos);
            saw_preview_truncated = rec.at("payload").value("truncated", false);
        }
    }
    CHECK(saw_assistant_msg);
    CHECK(saw_preview_truncated);

    // Minimal-material approval round-trip over HTTP.
    const auto appr_policy = remote::ApprovalMaterialPolicy::DefaultConservative("approval-policy-1");
    remote::ApprovalRequestInput appr_in;
    appr_in.request_id = "req-live-1";
    appr_in.session_id = "sess-live";
    appr_in.tool_name = "run_shell";
    appr_in.tool_class = remote::ToolApprovalClass::Command;
    appr_in.raw_arguments_json = R"({"cmd":"echo ok","token":")" + secret_text + R"("})";
    appr_in.created_at_ms = t0;
    appr_in.summary_fields = {
        {"executable", "/bin/echo"},
        {"command_summary", "echo token=" + secret_text},
        {"cwd", "/tmp"},
        {"apiKey", "drop-me"},
    };
    REQUIRE(node->SubmitApprovalMaterial(
        http_client, appr_policy, appr_in, secrets, t0).has_value());

    const auto appr_list = facade->HandleRemoteApprovalList(
        nlohmann::json{{"nodeId", "node-live"}}, err);
    REQUIRE(err.code == 0);
    REQUIRE(appr_list.at("approvals").size() == 1);
    CHECK(appr_list.at("approvals")[0].at("resolved") == false);
    CHECK(appr_list.dump().find(secret_text) == std::string::npos);
    CHECK_FALSE(appr_list.at("approvals")[0].at("material").at("summaryFields").contains("apiKey"));

    const auto appr_resp = facade->HandleRemoteApprovalRespond(
        nlohmann::json{
            {"nodeId", "node-live"},
            {"requestId", "req-live-1"},
            {"decision", "approve"},
            {"decidedBy", "unit-tester"},
        },
        err);
    REQUIRE(err.code == 0);
    CHECK(appr_resp.at("ok") == true);
    CHECK(appr_resp.at("decision") == "approve");

    const auto appr_list_after = facade->HandleRemoteApprovalList(
        nlohmann::json{{"nodeId", "node-live"}}, err);
    REQUIRE(err.code == 0);
    CHECK(appr_list_after.at("approvals").empty());

    auto appr_poll = node->PollAndProcessCommands(http_client, t0, secrets);
    REQUIRE(appr_poll.has_value());
    CHECK(appr_poll->receipts.size() == 1);
    CHECK(appr_poll->receipts[0].op_type == "approval.decision");

    // Full tool result demand-fetch via requestIfMissing + waitMs with background pump.
    std::atomic<bool> stop_pump{false};
    std::thread pump([&]() {
        while (!stop_pump.load(std::memory_order_acquire)) {
            (void)node->PollAndProcessCommands(http_client, t0, secrets);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    });

    const auto full_res = facade->HandleResultReadFull(
        nlohmann::json{
            {"nodeId", "node-live"},
            {"sessionId", "sess-live"},
            {"toolCallId", "tc-live-1"},
            {"resultId", "res-live-1"},
            {"requestIfMissing", true},
            {"waitMs", 2000},
        },
        err);
    stop_pump.store(true, std::memory_order_release);
    pump.join();

    REQUIRE(err.code == 0);
    CHECK(full_res.at("mode") == "full");
    CHECK(full_res.at("truncated") == false);
    CHECK(full_res.at("redacted") == true);
    const std::string full_text = full_res.at("text").get<std::string>();
    CHECK(full_text.find(secret_text) == std::string::npos);
    CHECK(full_text.find(long_padding) != std::string::npos);

    // Check pushed events emitted over embedded HTTP server & approval response.
    bool saw_node_status_asst = false;
    bool saw_ui_event = false;
    bool saw_appr_requested = false;
    bool saw_appr_resolved = false;
    bool saw_result_ready = false;
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        for (const auto& [m, p] : events) {
            if (m == "assistant/node/status") saw_node_status_asst = true;
            if (m == "remote/ui_event" && p.value("sessionId", "") == "sess-live") {
                saw_ui_event = true;
            }
            if (m == "remote/approval_requested" && p.value("nodeId", "") == "node-live") {
                saw_appr_requested = true;
            }
            if (m == "remote/approval_resolved" && p.value("nodeId", "") == "node-live") {
                saw_appr_resolved = true;
            }
            if (m == "remote/result_ready" && p.value("resultId", "") == "res-live-1") {
                saw_result_ready = true;
            }
        }
    }
    CHECK(saw_node_status_asst);
    CHECK(saw_ui_event);
    CHECK(saw_appr_requested);
    CHECK(saw_appr_resolved);
    CHECK(saw_result_ready);

    facade->StopControlHttpServer();
    CHECK(facade->control_listen_url().empty());
    CHECK(facade->actual_control_port() == 0);
}
