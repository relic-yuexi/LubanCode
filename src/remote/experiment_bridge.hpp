// Node-side bridge to a detached `luban-runner` process
// (docs/architecture/remote-agent-deployment.md §9).
//
// Design invariants:
//   - Communicates via RunnerRpcTransport (or the built-in local mailbox
//     transport matching src/job_runner/client.cpp's wire protocol) without
//     depending on src/job_runner/* headers or libraries.
//   - Pins expected `runner_id` on every ledger load, Runner info check, and RPC.
//   - Persists `DispatchedUnconfirmed` BEFORE sending `job.start`; lost receipts
//     transition to `NeedsVerification` on recovery and never auto-replay.
//   - Passes environment variable references only (no secret values) and never
//     auto-injects CUDA_VISIBLE_DEVICES or tracks GPU quotas.
//   - Enforces per-session ownership even when multiple sessions share one
//     project directory.
//   - Never marks a job `cancelled` without Runner exit evidence.
//   - Disables full log sync with `runner.full_log_sync_disabled`.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace lubancode::remote {

inline constexpr std::uint32_t kExperimentLedgerSchemaVersion = 1;
inline constexpr std::size_t kMaxExperimentLedgerBytes = 32 * 1024 * 1024;
inline constexpr std::size_t kMaxExperimentRequestBytes = 64 * 1024;
inline constexpr int kDefaultRunnerMailboxTimeoutMs = 5000;

enum class ExperimentDispatchState {
    PendingIntent,
    DispatchedUnconfirmed,
    Confirmed,
    NeedsVerification,
    Completed,
};

std::string_view ExperimentDispatchStateName(ExperimentDispatchState state) noexcept;
std::optional<ExperimentDispatchState> ParseExperimentDispatchState(
    std::string_view name) noexcept;

enum class ExperimentBridgeError {
    InvalidConfig,
    InvalidIdentity,
    IdempotencyConflict,
    RunnerMismatch,
    RunnerUnavailable,
    Busy,
    RetentionLimit,
    JobNotOwned,
    JobIndeterminate,
    FullLogSyncDisabled,
    IoFailed,
    CorruptLedger,
    TransportError,
};

std::string_view ExperimentBridgeErrorCode(ExperimentBridgeError error) noexcept;

// Experiment launch specification. `env` carries environment variable reference
// names only (never `KEY=VALUE` secrets). GPU device selection variables such
// as CUDA_VISIBLE_DEVICES are never auto-injected.
struct ExperimentJobSpec {
    std::string executable;
    std::vector<std::string> args;
    std::string cwd;
    std::vector<std::string> env;
    std::uint64_t timeout_ms = 0;
    std::string description;

    bool operator==(const ExperimentJobSpec&) const = default;
};

// Returns deterministic canonical JSON (sorted keys and sorted unique env refs)
// for idempotency hashing and conflict detection.
std::expected<nlohmann::json, ExperimentBridgeError> CanonicalExperimentSpecJson(
    const ExperimentJobSpec& spec);

// Computes lowercase 64-char SHA-256 hex digest of CanonicalExperimentSpecJson.
std::expected<std::string, ExperimentBridgeError> ComputeExperimentSpecSha256(
    const ExperimentJobSpec& spec);

// Builds the exact job_runner wire spec object: {"argv", "cwd", "env_refs"}.
std::expected<nlohmann::json, ExperimentBridgeError> BuildRunnerWireSpecJson(
    const ExperimentJobSpec& spec);

struct ExperimentJobRecord {
    std::string session_id;
    std::string project_id;
    std::string client_job_id;
    std::string spec_sha256;
    std::string runner_id;
    std::string job_id;
    std::string job_nonce;
    std::string state = "starting";  // starting|running|succeeded|failed|cancelled|indeterminate|needs_verification
    ExperimentDispatchState dispatch_state = ExperimentDispatchState::PendingIntent;
    std::optional<int> exit_code;
    std::string error_code;
    bool cancel_requested = false;
    bool cancel_delivered = false;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;

    bool operator==(const ExperimentJobRecord&) const = default;
};

struct RunnerInfo {
    std::string runner_id;
    std::string boot_id;
    std::size_t active_jobs = 0;
    nlohmann::json capabilities = nlohmann::json::object();
};

struct ExperimentReconcileSummary {
    std::vector<std::string> needs_verification_keys;
    std::vector<std::string> reattached_job_ids;
    std::vector<std::string> completed_job_ids;
    std::vector<std::string> unreachable_job_ids;
};

using RunnerRpcTransport = std::function<std::expected<nlohmann::json, ExperimentBridgeError>(
    const std::string& expected_runner_id,
    const nlohmann::json& request_body)>;

// Creates a local mailbox transport implementing the exact wire protocol in
// src/job_runner/client.cpp without including src/job_runner/* headers.
// Reads and verifies identity.json (never modifying it) and endpoint.json,
// writes a request envelope under requests/, polls responses/, validates
// runner_id/request_id, and cleans up request/response files.
RunnerRpcTransport MakeLocalMailboxRunnerTransport(
    std::filesystem::path runner_state_root,
    int timeout_ms = kDefaultRunnerMailboxTimeoutMs);

// Durable Node-side ledger and RPC bridge for detached Runner experiments.
// Single-owner (non-copyable, movable), matching PersistentOutbox conventions.
class ExperimentJobBridge {
public:
    ExperimentJobBridge(const ExperimentJobBridge&) = delete;
    ExperimentJobBridge& operator=(const ExperimentJobBridge&) = delete;
    ExperimentJobBridge(ExperimentJobBridge&&) noexcept = default;
    ExperimentJobBridge& operator=(ExperimentJobBridge&&) noexcept = default;
    ~ExperimentJobBridge() = default;

    // Opens or creates `<node_state_dir>/experiments_ledger.json`, pinned to
    // `pinned_runner_id` (32 lowercase hex chars). Rejects symlinked paths and
    // ledgers belonging to a different runner_id.
    static std::expected<ExperimentJobBridge, ExperimentBridgeError> Open(
        std::filesystem::path node_state_dir,
        std::string pinned_runner_id,
        RunnerRpcTransport transport,
        std::size_t max_jobs = 1024);

    // Sends `runner.info` and verifies the returned `runner_id` matches the
    // pinned identity.
    std::expected<RunnerInfo, ExperimentBridgeError> QueryRunnerInfo();

    // Idempotently dispatches `job.start` keyed by `(session_id, client_job_id)`.
    // Persists `DispatchedUnconfirmed` before calling `transport`; never
    // re-sends `job.start` for an existing unconfirmed or needs_verification entry.
    std::expected<ExperimentJobRecord, ExperimentBridgeError> StartJob(
        std::string_view session_id,
        std::string_view project_id,
        std::string_view client_job_id,
        const ExperimentJobSpec& spec,
        std::int64_t now_ms = 0);

    // Retrieves a session-owned job, refreshing via `job.get` when confirmed
    // and non-terminal.
    std::expected<ExperimentJobRecord, ExperimentBridgeError> GetJob(
        std::string_view session_id,
        std::string_view job_id,
        std::int64_t now_ms = 0);

    // Lists all ledger records belonging strictly to `session_id`.
    std::vector<ExperimentJobRecord> ListSessionJobs(std::string_view session_id) const;

    // Requests cancellation of a session-owned job. Persists `cancel_requested`
    // before sending `job.cancel` and only transitions `state` to `"cancelled"`
    // when the Runner supplies exit evidence.
    std::expected<ExperimentJobRecord, ExperimentBridgeError> CancelJob(
        std::string_view session_id,
        std::string_view job_id,
        std::int64_t now_ms = 0);

    // Full log sync is intentionally disabled on the remote bridge boundary.
    std::expected<std::string, ExperimentBridgeError> ReadFullJobLogs(
        std::string_view session_id,
        std::string_view job_id) const;

    // Reconciles the ledger after Node or Worker restart:
    // - `DispatchedUnconfirmed` -> `NeedsVerification` (zero duplicate job.start).
    // - Non-terminal `Confirmed` jobs are refreshed via `job.get` to re-attach
    //   surviving Runner jobs.
    std::expected<ExperimentReconcileSummary, ExperimentBridgeError> ReconcileOnNodeRecovery(
        std::int64_t now_ms = 0);

    // Number of confirmed non-terminal (`starting`/`running`) experiments, for
    // Node heartbeat `active_experiments`.
    std::size_t ActiveJobCount() const noexcept;

    const std::string& pinned_runner_id() const noexcept { return pinned_runner_id_; }
    const std::filesystem::path& ledger_path() const noexcept { return ledger_path_; }
    std::size_t size() const noexcept { return records_.size(); }

private:
    ExperimentJobBridge() = default;

    std::expected<void, ExperimentBridgeError> SaveLedger() const;
    std::string* FindKeyByJobId(std::string_view job_id) noexcept;
    const std::string* FindKeyByJobId(std::string_view job_id) const noexcept;
    std::expected<void, ExperimentBridgeError> ApplyRunnerJobSnapshot(
        ExperimentJobRecord& record,
        const nlohmann::json& reply,
        bool expect_existing_identity,
        std::int64_t now_ms);

    std::filesystem::path node_state_dir_;
    std::filesystem::path ledger_path_;
    std::string pinned_runner_id_;
    RunnerRpcTransport transport_;
    std::size_t max_jobs_ = 1024;
    std::map<std::string, ExperimentJobRecord, std::less<>> records_;
};

}  // namespace lubancode::remote
