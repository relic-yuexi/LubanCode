#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "platform/atomic_write.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "remote/experiment_bridge.hpp"

namespace {

using namespace lubancode::remote;
using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr const char* kRunnerIdA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr const char* kRunnerIdB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr const char* kBootId = "11111111111111111111111111111111";
constexpr const char* kAuthToken = "22222222222222222222222222222222";
constexpr const char* kJobId1 = "33333333333333333333333333333331";
constexpr const char* kJobId2 = "33333333333333333333333333333332";
constexpr const char* kJobNonce1 = "44444444444444444444444444444441";
constexpr const char* kJobNonce2 = "44444444444444444444444444444442";

std::atomic<unsigned long long> g_temp_seq{0};

struct TempDir {
    fs::path path;

    explicit TempDir(const char* name) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto seq = g_temp_seq.fetch_add(1, std::memory_order_relaxed);
        path = fs::temp_directory_path() /
               lubancode::platform::Utf8ToPath(std::string("lubancode_") + name + "_" +
                                               std::to_string(stamp) + "_" + std::to_string(seq));
        REQUIRE(lubancode::platform::CreateSecureDirectory(lubancode::platform::FileIoPath(path))
                    .has_value());
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

ExperimentJobSpec MakeSpec(std::string executable = "/usr/bin/python3",
                           std::vector<std::string> args = {"train.py"},
                           std::string cwd = "/srv/shared-project",
                           std::vector<std::string> env = {"HF_TOKEN", "WANDB_KEY"}) {
    ExperimentJobSpec spec;
    spec.executable = std::move(executable);
    spec.args = std::move(args);
    spec.cwd = std::move(cwd);
    spec.env = std::move(env);
    spec.timeout_ms = 0;
    spec.description = "unit test experiment";
    return spec;
}

Json MakeJobReply(std::string_view runner_id,
                  std::string_view job_id,
                  std::string_view job_nonce,
                  std::string_view session_id,
                  std::string_view state,
                  Json exit_code = nullptr,
                  bool cancel_requested = false,
                  std::optional<bool> cancel_delivered = std::nullopt,
                  std::string_view error_code = "") {
    Json job{
        {"job_id", job_id},
        {"job_nonce", job_nonce},
        {"session_id", session_id},
        {"state", state},
        {"exit_code", exit_code},
        {"error_code", error_code},
        {"cancel_requested", cancel_requested},
    };
    if (cancel_delivered.has_value()) {
        job["cancel_delivered"] = *cancel_delivered;
    }
    return Json{
        {"ok", true},
        {"runner_id", runner_id},
        {"job", std::move(job)},
    };
}

std::string ReadFileText(const fs::path& path) {
    std::ifstream in(lubancode::platform::FileIoPath(path), std::ios::binary);
    REQUIRE(in.good());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

TEST_CASE("experiment_bridge: canonical spec hashing, wire payload, and no CUDA injection") {
    const auto spec_a = MakeSpec("/usr/bin/python3", {"run.py"}, "/srv/proj", {"B_VAR", "A_VAR"});
    const auto spec_b = MakeSpec("/usr/bin/python3", {"run.py"}, "/srv/proj", {"A_VAR", "B_VAR"});

    const auto sha_a = ComputeExperimentSpecSha256(spec_a);
    const auto sha_b = ComputeExperimentSpecSha256(spec_b);
    REQUIRE(sha_a.has_value());
    REQUIRE(sha_b.has_value());
    CHECK(*sha_a == *sha_b);
    CHECK(sha_a->size() == 64);

    const auto wire = BuildRunnerWireSpecJson(spec_a);
    REQUIRE(wire.has_value());
    CHECK(wire->size() == 3);
    CHECK((*wire)["argv"] == Json::array({"/usr/bin/python3", "run.py"}));
    CHECK((*wire)["cwd"] == "/srv/proj");
    CHECK((*wire)["env_refs"] == Json::array({"A_VAR", "B_VAR"}));
    CHECK(wire->dump().find("CUDA_VISIBLE_DEVICES") == std::string::npos);

    // Reject relative paths, secret values in env, duplicate env refs, and NUL.
    auto bad_rel = spec_a;
    bad_rel.executable = "python3";
    CHECK(ComputeExperimentSpecSha256(bad_rel).error() == ExperimentBridgeError::InvalidConfig);

    auto bad_secret_val = spec_a;
    bad_secret_val.env = {"API_KEY=literal-secret"};
    CHECK(ComputeExperimentSpecSha256(bad_secret_val).error() ==
          ExperimentBridgeError::InvalidConfig);

    auto bad_dup = spec_a;
    bad_dup.env = {"DUP", "DUP"};
    CHECK(ComputeExperimentSpecSha256(bad_dup).error() == ExperimentBridgeError::InvalidConfig);

    auto bad_nul = spec_a;
    bad_nul.args.push_back(std::string("a\0b", 3));
    CHECK(ComputeExperimentSpecSha256(bad_nul).error() == ExperimentBridgeError::InvalidConfig);
}

TEST_CASE("experiment_bridge: QueryRunnerInfo enforces pinned runner_id") {
    TempDir dir("exp_info");
    std::string reply_runner = kRunnerIdA;

    auto bridge = ExperimentJobBridge::Open(
        dir.path,
        kRunnerIdA,
        [&](const std::string& expected, const Json& body)
            -> std::expected<Json, ExperimentBridgeError> {
            CHECK(expected == kRunnerIdA);
            CHECK(body.at("method") == "runner.info");
            return Json{
                {"ok", true},
                {"runner_id", reply_runner},
                {"boot_id", kBootId},
                {"active_jobs", 2},
                {"capabilities", {{"gpu_management", false}}},
            };
        });
    REQUIRE(bridge.has_value());

    const auto ok = bridge->QueryRunnerInfo();
    REQUIRE(ok.has_value());
    CHECK(ok->runner_id == kRunnerIdA);
    CHECK(ok->boot_id == kBootId);
    CHECK(ok->active_jobs == 2);

    reply_runner = kRunnerIdB;
    const auto mismatch = bridge->QueryRunnerInfo();
    REQUIRE(!mismatch.has_value());
    CHECK(mismatch.error() == ExperimentBridgeError::RunnerMismatch);
}

TEST_CASE("experiment_bridge: StartJob idempotency, conflict detection, and no CUDA injection") {
    TempDir dir("exp_idem");
    int start_calls = 0;
    Json last_request;

    auto bridge = ExperimentJobBridge::Open(
        dir.path,
        kRunnerIdA,
        [&](const std::string&, const Json& body) -> std::expected<Json, ExperimentBridgeError> {
            if (body.at("method") == "job.start") {
                ++start_calls;
                last_request = body;
                return MakeJobReply(kRunnerIdA, kJobId1, kJobNonce1,
                                    body.at("session_id").get<std::string>(), "running");
            }
            return std::unexpected(ExperimentBridgeError::TransportError);
        });
    REQUIRE(bridge.has_value());

    const auto spec = MakeSpec();
    const auto first = bridge->StartJob("sess-1", "proj-a", "client-1", spec, 100);
    REQUIRE(first.has_value());
    CHECK(start_calls == 1);
    CHECK(first->job_id == kJobId1);
    CHECK(first->dispatch_state == ExperimentDispatchState::Confirmed);
    CHECK(first->state == "running");
    CHECK(bridge->ActiveJobCount() == 1);
    CHECK(last_request.at("spec").dump().find("CUDA_VISIBLE_DEVICES") == std::string::npos);

    // Same key and equivalent spec (reordered env refs) returns existing record without RPC.
    auto reordered = spec;
    reordered.env = {"WANDB_KEY", "HF_TOKEN"};
    const auto dup = bridge->StartJob("sess-1", "proj-a", "client-1", reordered, 101);
    REQUIRE(dup.has_value());
    CHECK(start_calls == 1);
    CHECK(dup->job_id == kJobId1);

    // Same key with different spec conflicts.
    auto different = spec;
    different.args = {"eval.py"};
    const auto conflict = bridge->StartJob("sess-1", "proj-a", "client-1", different, 102);
    REQUIRE(!conflict.has_value());
    CHECK(conflict.error() == ExperimentBridgeError::IdempotencyConflict);
    CHECK(start_calls == 1);

    // Same key with different project_id conflicts.
    const auto proj_conflict = bridge->StartJob("sess-1", "proj-other", "client-1", spec, 103);
    REQUIRE(!proj_conflict.has_value());
    CHECK(proj_conflict.error() == ExperimentBridgeError::IdempotencyConflict);
    CHECK(start_calls == 1);
}

TEST_CASE("experiment_bridge: lost receipt transitions DispatchedUnconfirmed to NeedsVerification without replay") {
    TempDir dir("exp_lost_receipt");
    int start_calls = 0;

    auto transport = [&](const std::string&, const Json& body)
        -> std::expected<Json, ExperimentBridgeError> {
        if (body.at("method") == "job.start") {
            ++start_calls;
            return std::unexpected(ExperimentBridgeError::TransportError);
        }
        return std::unexpected(ExperimentBridgeError::TransportError);
    };

    const auto spec = MakeSpec();
    {
        auto bridge = ExperimentJobBridge::Open(dir.path, kRunnerIdA, transport);
        REQUIRE(bridge.has_value());

        const auto started = bridge->StartJob("sess-1", "proj-a", "client-lost", spec, 200);
        REQUIRE(!started.has_value());
        CHECK(started.error() == ExperimentBridgeError::TransportError);
        CHECK(start_calls == 1);

        // Retrying immediately does NOT re-send job.start.
        const auto retry = bridge->StartJob("sess-1", "proj-a", "client-lost", spec, 201);
        REQUIRE(retry.has_value());
        CHECK(start_calls == 1);
        CHECK(retry->dispatch_state == ExperimentDispatchState::DispatchedUnconfirmed);

        // Verify DispatchedUnconfirmed is persisted on disk.
        const Json disk = Json::parse(ReadFileText(bridge->ledger_path()));
        REQUIRE(disk["records"].size() == 1);
        const auto& rec = disk["records"].begin().value();
        CHECK(rec["dispatch_state"] == "dispatched_unconfirmed");
    }

    // Simulate Node restart: Open + ReconcileOnNodeRecovery transitions to NeedsVerification.
    auto reopened = ExperimentJobBridge::Open(dir.path, kRunnerIdA, transport);
    REQUIRE(reopened.has_value());
    const auto summary = reopened->ReconcileOnNodeRecovery(300);
    REQUIRE(summary.has_value());
    CHECK(start_calls == 1);
    REQUIRE(summary->needs_verification_keys.size() == 1);
    CHECK(summary->needs_verification_keys[0] == "client-lost");

    const auto jobs = reopened->ListSessionJobs("sess-1");
    REQUIRE(jobs.size() == 1);
    CHECK(jobs[0].dispatch_state == ExperimentDispatchState::NeedsVerification);
    CHECK(jobs[0].state == "needs_verification");
    CHECK(reopened->ActiveJobCount() == 0);

    // Calling StartJob again after recovery still never replays job.start.
    const auto after_recovery = reopened->StartJob("sess-1", "proj-a", "client-lost", spec, 301);
    REQUIRE(after_recovery.has_value());
    CHECK(start_calls == 1);
    CHECK(after_recovery->dispatch_state == ExperimentDispatchState::NeedsVerification);
}

TEST_CASE("experiment_bridge: restart re-attaches active job and rejects runner mismatch") {
    TempDir dir("exp_restart");
    int start_calls = 0;
    int get_calls = 0;
    std::string runner_job_state = "running";
    Json runner_exit = nullptr;

    auto transport = [&](const std::string&, const Json& body)
        -> std::expected<Json, ExperimentBridgeError> {
        const auto method = body.at("method").get<std::string>();
        if (method == "job.start") {
            ++start_calls;
            return MakeJobReply(kRunnerIdA, kJobId1, kJobNonce1, "sess-1", "running");
        }
        if (method == "job.get") {
            ++get_calls;
            return MakeJobReply(kRunnerIdA, kJobId1, kJobNonce1, "sess-1",
                                runner_job_state, runner_exit);
        }
        return std::unexpected(ExperimentBridgeError::TransportError);
    };

    {
        auto bridge = ExperimentJobBridge::Open(dir.path, kRunnerIdA, transport);
        REQUIRE(bridge.has_value());
        const auto started = bridge->StartJob("sess-1", "proj-a", "client-1", MakeSpec(), 100);
        REQUIRE(started.has_value());
        CHECK(bridge->ActiveJobCount() == 1);
    }

    // Opening with a different pinned runner_id fails closed.
    const auto wrong_runner = ExperimentJobBridge::Open(dir.path, kRunnerIdB, transport);
    REQUIRE(!wrong_runner.has_value());
    CHECK(wrong_runner.error() == ExperimentBridgeError::RunnerMismatch);

    // Reopen with original pinned runner_id and reconcile.
    auto reopened = ExperimentJobBridge::Open(dir.path, kRunnerIdA, transport);
    REQUIRE(reopened.has_value());
    const auto summary = reopened->ReconcileOnNodeRecovery(200);
    REQUIRE(summary.has_value());
    CHECK(start_calls == 1);
    CHECK(get_calls == 1);
    REQUIRE(summary->reattached_job_ids.size() == 1);
    CHECK(summary->reattached_job_ids[0] == kJobId1);
    CHECK(reopened->ActiveJobCount() == 1);

    // Runner later completes the job.
    runner_job_state = "succeeded";
    runner_exit = 0;
    const auto finished = reopened->GetJob("sess-1", kJobId1, 300);
    REQUIRE(finished.has_value());
    CHECK(finished->state == "succeeded");
    CHECK(finished->exit_code == 0);
    CHECK(finished->dispatch_state == ExperimentDispatchState::Completed);
    CHECK(reopened->ActiveJobCount() == 0);
}

TEST_CASE("experiment_bridge: CancelJob requires exit evidence before marking cancelled") {
    TempDir dir("exp_cancel");
    int stage = 0;

    auto bridge = ExperimentJobBridge::Open(
        dir.path,
        kRunnerIdA,
        [&](const std::string&, const Json& body) -> std::expected<Json, ExperimentBridgeError> {
            const auto method = body.at("method").get<std::string>();
            if (method == "job.start") {
                return MakeJobReply(kRunnerIdA, kJobId1, kJobNonce1, "sess-1", "running");
            }
            if (method == "job.cancel") {
                if (stage == 0) {
                    // Accepted cancellation, but process has not exited yet.
                    return MakeJobReply(kRunnerIdA, kJobId1, kJobNonce1, "sess-1",
                                        "running", nullptr, true, false);
                }
                // Runner claims cancelled without exit_code evidence.
                return MakeJobReply(kRunnerIdA, kJobId1, kJobNonce1, "sess-1",
                                    "cancelled", nullptr, true, false);
            }
            if (method == "job.get") {
                return MakeJobReply(kRunnerIdA, kJobId1, kJobNonce1, "sess-1",
                                    "cancelled", -15, true, true);
            }
            return std::unexpected(ExperimentBridgeError::TransportError);
        });
    REQUIRE(bridge.has_value());

    const auto started = bridge->StartJob("sess-1", "proj-a", "c-1", MakeSpec(), 100);
    REQUIRE(started.has_value());

    // Wrong session cannot cancel.
    const auto forbidden = bridge->CancelJob("sess-2", kJobId1, 110);
    REQUIRE(!forbidden.has_value());
    CHECK(forbidden.error() == ExperimentBridgeError::JobNotOwned);

    // Stage 0: still running -> not cancelled.
    const auto pending = bridge->CancelJob("sess-1", kJobId1, 120);
    REQUIRE(pending.has_value());
    CHECK(pending->cancel_requested);
    CHECK(pending->state == "running");
    CHECK(pending->dispatch_state == ExperimentDispatchState::Confirmed);

    // Stage 1: cancelled without exit evidence -> still not marked cancelled.
    stage = 1;
    const auto no_evidence = bridge->CancelJob("sess-1", kJobId1, 130);
    REQUIRE(no_evidence.has_value());
    CHECK(no_evidence->cancel_requested);
    CHECK(no_evidence->state != "cancelled");
    CHECK(no_evidence->dispatch_state == ExperimentDispatchState::Confirmed);

    // Subsequent job.get supplies exit_code + cancel_delivered -> cancelled.
    const auto confirmed = bridge->GetJob("sess-1", kJobId1, 140);
    REQUIRE(confirmed.has_value());
    CHECK(confirmed->state == "cancelled");
    CHECK(confirmed->cancel_delivered);
    CHECK(confirmed->exit_code == -15);
    CHECK(confirmed->dispatch_state == ExperimentDispatchState::Completed);
    CHECK(bridge->ActiveJobCount() == 0);
}

TEST_CASE("experiment_bridge: ReadFullJobLogs is disabled with stable error code") {
    TempDir dir("exp_logs");
    auto bridge = ExperimentJobBridge::Open(
        dir.path,
        kRunnerIdA,
        [](const std::string&, const Json&) -> std::expected<Json, ExperimentBridgeError> {
            return std::unexpected(ExperimentBridgeError::TransportError);
        });
    REQUIRE(bridge.has_value());

    const auto res = bridge->ReadFullJobLogs("sess-1", kJobId1);
    REQUIRE(!res.has_value());
    CHECK(res.error() == ExperimentBridgeError::FullLogSyncDisabled);
    CHECK(ExperimentBridgeErrorCode(res.error()) == "runner.full_log_sync_disabled");
}

TEST_CASE("experiment_bridge: isolates multi-session ownership on a shared project directory") {
    TempDir dir("exp_multisession");
    int next_job = 0;

    auto bridge = ExperimentJobBridge::Open(
        dir.path,
        kRunnerIdA,
        [&](const std::string&, const Json& body) -> std::expected<Json, ExperimentBridgeError> {
            if (body.at("method") == "job.start") {
                const bool first = (next_job++ == 0);
                return MakeJobReply(kRunnerIdA,
                                    first ? kJobId1 : kJobId2,
                                    first ? kJobNonce1 : kJobNonce2,
                                    body.at("session_id").get<std::string>(),
                                    "running");
            }
            if (body.at("method") == "job.get") {
                return MakeJobReply(kRunnerIdA,
                                    body.at("job_id").get<std::string>(),
                                    body.at("job_nonce").get<std::string>(),
                                    body.at("session_id").get<std::string>(),
                                    "running");
            }
            return std::unexpected(ExperimentBridgeError::TransportError);
        });
    REQUIRE(bridge.has_value());

    const auto shared_spec = MakeSpec("/usr/bin/python3", {"train.py"}, "/srv/shared-project");
    // Same project_id, same cwd, and even the same client_job_id across sessions.
    const auto j1 = bridge->StartJob("sess-1", "shared-proj", "run-1", shared_spec, 100);
    const auto j2 = bridge->StartJob("sess-2", "shared-proj", "run-1", shared_spec, 101);
    REQUIRE(j1.has_value());
    REQUIRE(j2.has_value());
    CHECK(j1->job_id == kJobId1);
    CHECK(j2->job_id == kJobId2);
    CHECK(bridge->ActiveJobCount() == 2);

    const auto s1_jobs = bridge->ListSessionJobs("sess-1");
    const auto s2_jobs = bridge->ListSessionJobs("sess-2");
    REQUIRE(s1_jobs.size() == 1);
    REQUIRE(s2_jobs.size() == 1);
    CHECK(s1_jobs[0].job_id == kJobId1);
    CHECK(s2_jobs[0].job_id == kJobId2);

    CHECK(bridge->GetJob("sess-2", kJobId1).error() == ExperimentBridgeError::JobNotOwned);
    CHECK(bridge->GetJob("sess-1", kJobId2).error() == ExperimentBridgeError::JobNotOwned);
    CHECK(bridge->CancelJob("sess-2", kJobId1).error() == ExperimentBridgeError::JobNotOwned);
}

TEST_CASE("experiment_bridge: local mailbox transport round-trip and identity checks") {
    TempDir runner_dir("exp_mailbox_runner");
    TempDir node_dir("exp_mailbox_node");

    REQUIRE(lubancode::platform::CreateSecureDirectory(
                lubancode::platform::FileIoPath(runner_dir.path / "requests"))
                .has_value());
    REQUIRE(lubancode::platform::CreateSecureDirectory(
                lubancode::platform::FileIoPath(runner_dir.path / "responses"))
                .has_value());

    const Json identity{
        {"schemaVersion", 1},
        {"runner_id", kRunnerIdA},
        {"auth_token", kAuthToken},
    };
    const std::string identity_bytes = identity.dump();
    REQUIRE(lubancode::platform::WriteNewSecureFile(
                lubancode::platform::FileIoPath(runner_dir.path / "identity.json"), identity_bytes)
                .has_value());
    const Json endpoint{
        {"schemaVersion", 1},
        {"runner_id", kRunnerIdA},
        {"boot_id", kBootId},
    };
    REQUIRE(lubancode::platform::WriteNewSecureFile(
                lubancode::platform::FileIoPath(runner_dir.path / "endpoint.json"), endpoint.dump())
                .has_value());

    // Wrong expected_runner_id is rejected without modifying identity.json or writing requests.
    auto wrong_transport = MakeLocalMailboxRunnerTransport(runner_dir.path, 500);
    const auto wrong_res = wrong_transport(kRunnerIdB, Json{{"method", "runner.info"}});
    REQUIRE(!wrong_res.has_value());
    CHECK(wrong_res.error() == ExperimentBridgeError::RunnerMismatch);
    CHECK(ReadFileText(runner_dir.path / "identity.json") == identity_bytes);

    std::atomic<bool> stop{false};
    std::atomic<bool> saw_valid_request{false};
    std::thread responder([&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!stop.load() && std::chrono::steady_clock::now() < deadline) {
            std::error_code ec;
            for (const auto& entry :
                 fs::directory_iterator(lubancode::platform::FileIoPath(runner_dir.path / "requests"),
                                        ec)) {
                const std::string filename = lubancode::platform::PathToUtf8(entry.path().filename());
                if (filename.size() != 37 || filename.substr(32) != ".json") {
                    continue;
                }
                const Json env = Json::parse(ReadFileText(entry.path()));
                const bool valid = env.value("schemaVersion", 0) == 1 &&
                                   env.value("runner_id", "") == kRunnerIdA &&
                                   env.value("boot_id", "") == kBootId &&
                                   env.value("auth_token", "") == kAuthToken &&
                                   env.contains("expires_at_ms") &&
                                   env.at("body").value("method", "") == "runner.info";
                saw_valid_request.store(valid);
                const Json resp{
                    {"ok", true},
                    {"runner_id", kRunnerIdA},
                    {"boot_id", kBootId},
                    {"request_id", env.at("request_id")},
                    {"active_jobs", 1},
                    {"capabilities", {{"gpu_management", false}}},
                };
                const fs::path resp_tmp = lubancode::platform::FileIoPath(
                    runner_dir.path / "responses" / (filename + ".tmp"));
                const fs::path resp_final =
                    lubancode::platform::FileIoPath(runner_dir.path / "responses" / filename);
                (void)lubancode::platform::WriteNewSecureFile(resp_tmp, resp.dump());
                std::error_code rename_ec;
                fs::rename(resp_tmp, resp_final, rename_ec);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    auto bridge = ExperimentJobBridge::Open(
        node_dir.path,
        kRunnerIdA,
        MakeLocalMailboxRunnerTransport(runner_dir.path, 2000));
    REQUIRE(bridge.has_value());
    const auto info = bridge->QueryRunnerInfo();
    stop.store(true);
    responder.join();

    REQUIRE(info.has_value());
    CHECK(saw_valid_request.load());
    CHECK(info->runner_id == kRunnerIdA);
    CHECK(info->boot_id == kBootId);
    CHECK(info->active_jobs == 1);
    CHECK(ReadFileText(runner_dir.path / "identity.json") == identity_bytes);
    CHECK(fs::is_empty(runner_dir.path / "requests"));
    CHECK(fs::is_empty(runner_dir.path / "responses"));
}

TEST_CASE("experiment_bridge: rejects corrupt ledger and symlinked paths") {
    TempDir dir("exp_corrupt");
    REQUIRE(lubancode::platform::AtomicWriteFile(dir.path / "experiments_ledger.json",
                                                 "{not valid json")
                .has_value());

    const auto corrupt = ExperimentJobBridge::Open(
        dir.path,
        kRunnerIdA,
        [](const std::string&, const Json&) -> std::expected<Json, ExperimentBridgeError> {
            return std::unexpected(ExperimentBridgeError::TransportError);
        });
    REQUIRE(!corrupt.has_value());
    CHECK(corrupt.error() == ExperimentBridgeError::CorruptLedger);

#if !defined(_WIN32)
    TempDir link_dir("exp_symlink");
    const fs::path target = link_dir.path / "real_ledger.json";
    REQUIRE(lubancode::platform::AtomicWriteFile(target, "{}").has_value());
    fs::create_symlink(target, link_dir.path / "experiments_ledger.json");

    const auto linked = ExperimentJobBridge::Open(
        link_dir.path,
        kRunnerIdA,
        [](const std::string&, const Json&) -> std::expected<Json, ExperimentBridgeError> {
            return std::unexpected(ExperimentBridgeError::TransportError);
        });
    REQUIRE(!linked.has_value());
    CHECK(linked.error() == ExperimentBridgeError::IoFailed);
#endif
}
