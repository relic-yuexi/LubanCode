// Execution-node runtime managing exclusive state-dir lock, crash-recovery
// reconciliation, active Control registration, heartbeats, outbox-backed
// idempotent command execution, two-tier result projection/chunking, UI stream
// ledgers, and minimal-material approval requests
// (docs/architecture/remote-agent-deployment.md §3-§6).
//
// Invariants:
//   - Only one NodeRuntime instance may hold <state_dir>/node.lock at a time.
//   - Starts in Recovering (alive=true, online=false, accepting_work=false).
//   - Never auto-replays commands marked NeedsVerification on recovery/reconnect.
//   - Multiple sessions may share the exact same project_path / cwd concurrently
//     up to NodeConfig.worker_concurrency_limit.
//   - Full tool results require BOTH NodeConfig.allow_full_tool_results AND
//     SessionResultSyncPolicy.mode == Full; violations return
//     full_result_sync_disabled and never silently downgrade.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "platform/secure_file.hpp"
#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/control_protocol.hpp"
#include "remote/http_wire.hpp"
#include "remote/node_config.hpp"
#include "remote/outbox.hpp"
#include "remote/result_chunker.hpp"
#include "remote/result_sync.hpp"
#include "remote/ui_stream.hpp"

namespace lubancode::runtime {
class SecretRedactor;
}

namespace lubancode::remote {

inline constexpr std::string_view kNodeLockFileName = "node.lock";
inline constexpr std::string_view kNodeIdentityFileName = "identity.json";
inline constexpr std::string_view kNodeOutboxFileName = "outbox.jsonl";
inline constexpr std::string_view kNodeStateFileName = "node_state.json";
inline constexpr std::string_view kNodeStateSchema = "lubancore.remote.node-state.v1";
inline constexpr std::size_t kMaxNodeStateBytes = 16 * 1024 * 1024;
inline constexpr std::size_t kMaxSavedToolResults = 256;

enum class NodeRuntimeError {
    InvalidConfig,
    AlreadyLocked,
    NotRecovered,
    NotConnected,
    ProjectNotAllowed,
    FullResultSyncDisabled,
    WorkerLimitReached,
    SessionNotFound,
    SessionAlreadyExists,
    StaleConnectionEpoch,
    CommandConflict,
    ApprovalPolicyFailed,
    ResultSyncFailed,
    ResultChunkFailed,
    UiStreamFailed,
    OutboxFailed,
    ProtocolFailed,
    TransportFailed,
    IoFailed,
};

std::string_view NodeRuntimeErrorCode(NodeRuntimeError error) noexcept;

struct ExecutedToolOutput {
    std::string tool_call_id;
    std::string result_id;
    std::string persisted_event_id;
    ResultContentKind kind = ResultContentKind::Text;
    bool available = true;
    bool capture_complete = true;
    std::string text;
    std::optional<std::uint64_t> original_bytes;
};

struct TurnExecutionRequest {
    std::string session_id;
    std::string project_id;
    std::string project_path;
    std::string turn_id;
    std::string operation_id;
    std::string prompt;
};

struct TurnExecutionResult {
    std::string assistant_text;
    std::vector<ExecutedToolOutput> tool_outputs;
};

struct NodeRuntimeOptions {
    NodeConfig config;
    std::string node_id;
    std::string program_version = "0.1.0";
    std::string boot_id;
    std::string os;
    std::string arch;
    std::vector<std::string> allowed_projects;
    std::map<std::string, std::string> project_paths;
    std::string auth_secret;  // resolved from credential_env/file; never persisted
    std::function<void()> recovery_hook;
    std::function<std::expected<TurnExecutionResult, std::string>(
        const TurnExecutionRequest&)> turn_executor;
    std::function<std::expected<void, std::string>(
        std::string_view session_id, std::string_view turn_id)> cancel_executor;
    std::function<std::uint32_t()> active_experiments_provider;
    std::size_t result_chunk_max_bytes = kDefaultResultChunkBytes;
    int lock_timeout_ms = 0;
};

struct NodeSessionState {
    std::string session_id;
    std::string project_id;
    std::string project_path;
    ResultSyncMode result_sync_mode = ResultSyncMode::Preview;
    std::string policy_version{kDefaultNodePolicyVersion};
    std::uint64_t session_policy_version = 1;
    std::string status = "active";
    std::uint64_t acked_ui_seq = 0;
};

struct ProcessCommandsSummary {
    std::vector<CommandReceipt> receipts;
    std::vector<std::string> needs_verification_ids;
};

class NodeRuntime {
public:
    NodeRuntime(const NodeRuntime&) = delete;
    NodeRuntime& operator=(const NodeRuntime&) = delete;
    NodeRuntime(NodeRuntime&&) = delete;
    NodeRuntime& operator=(NodeRuntime&&) = delete;
    ~NodeRuntime() = default;

    // Acquires <state_dir>/node.lock exclusively and initializes in Recovering state.
    static std::expected<std::unique_ptr<NodeRuntime>, NodeRuntimeError> Create(
        NodeRuntimeOptions options);

    // Reloads persistent identity, reconciles outbox (marking dispatched non-terminal
    // entries as NeedsVerification without replaying), reopens session UI streams,
    // invokes recovery_hook, and transitions to Healthy/Busy/Degraded.
    std::expected<ReconciliationSummary, NodeRuntimeError> Recover(
        std::int64_t now_ms,
        const runtime::SecretRedactor& secrets);

    std::expected<WelcomeMessage, NodeRuntimeError> ConnectAndRegister(
        RemoteControlClient& client,
        std::int64_t now_ms);

    void Disconnect();

    std::expected<void, NodeRuntimeError> SendHeartbeat(
        RemoteControlClient& client,
        std::int64_t now_ms);

    std::expected<ProcessCommandsSummary, NodeRuntimeError> PollAndProcessCommands(
        RemoteControlClient& client,
        std::int64_t now_ms,
        const runtime::SecretRedactor& secrets);

    std::expected<CommandReceipt, NodeRuntimeError> ProcessSingleCommand(
        const QueuedCommandRecord& cmd,
        RemoteControlClient* client,
        std::int64_t now_ms,
        const runtime::SecretRedactor& secrets);

    std::expected<ApprovalDecisionMaterial, NodeRuntimeError> SubmitApprovalMaterial(
        RemoteControlClient& client,
        const ApprovalMaterialPolicy& policy,
        const ApprovalRequestInput& input,
        const runtime::SecretRedactor& secrets,
        std::int64_t now_ms);

    // Pushes unacknowledged UI stream records for all sessions to Control.
    // Returns the number of newly acknowledged records.
    std::expected<std::size_t, NodeRuntimeError> FlushUiStreams(
        RemoteControlClient& client,
        std::int64_t now_ms);

    std::expected<void, NodeRuntimeError> CloseSession(
        std::string_view session_id,
        std::int64_t now_ms,
        const runtime::SecretRedactor& secrets);

    std::expected<UiStreamPage, NodeRuntimeError> ReadLocalUiStream(
        std::string_view session_id,
        std::uint64_t after_ui_seq,
        std::size_t max_records = kDefaultUiStreamPageLimit) const;

    const NodeIdentity& identity() const noexcept { return identity_; }
    const NodeReadiness& readiness() const noexcept { return readiness_; }
    std::uint64_t connection_epoch() const noexcept { return connection_epoch_; }
    const std::string& connection_id() const noexcept { return connection_id_; }
    bool is_recovered() const noexcept { return recovered_; }
    bool is_online() const noexcept { return online_; }
    std::size_t active_session_count() const;
    std::optional<NodeSessionState> GetSession(std::string_view session_id) const;
    std::vector<CommandReceipt> ListOutboxByState(CommandState state) const;
    std::optional<CommandReceipt> GetOutboxCommand(std::string_view command_id) const;
    std::optional<ApprovalReply> GetApprovalDecision(std::string_view request_id) const;

private:
    struct SavedToolResultRecord {
        ResultSyncIdentity identity;
        ResultContentKind kind = ResultContentKind::Text;
        bool available = true;
        bool capture_complete = true;
        std::string text;
        std::optional<std::uint64_t> original_bytes;
    };

    struct LocalApprovalRecord {
        ApprovalDecisionMaterial material;
        bool resolved = false;
        std::optional<ApprovalReply> reply;
    };

    NodeRuntime(NodeRuntimeOptions options,
                NodeResultSyncPolicy node_policy,
                std::unique_ptr<platform::InterProcessFileLock> instance_lock);

    void RefreshReadiness(std::int64_t now_ms = 0, std::string_view reason_override = {});
    std::expected<void, NodeRuntimeError> SaveStateLocked() const;
    std::expected<void, NodeRuntimeError> LoadStateLocked(
        const runtime::SecretRedactor& secrets);
    std::filesystem::path UiStreamPathFor(std::string_view session_id) const;
    std::expected<std::string, NodeRuntimeError> ExecuteCommandPayload(
        const QueuedCommandRecord& cmd,
        const nlohmann::json& payload,
        RemoteControlClient* client,
        std::int64_t now_ms,
        const runtime::SecretRedactor& secrets,
        CommandState& out_terminal_state);
    std::expected<void, NodeRuntimeError> RecordSavedResultLocked(
        const SavedToolResultRecord& rec);
    std::size_t CountActiveSessionsLocked() const;
    static std::string SavedResultKey(std::string_view session_id,
                                      std::string_view tool_call_id,
                                      std::string_view result_id);

    NodeRuntimeOptions options_;
    NodeResultSyncPolicy node_policy_;
    std::unique_ptr<platform::InterProcessFileLock> instance_lock_;

    NodeIdentity identity_;
    NodeReadiness readiness_;
    std::uint64_t connection_epoch_ = 0;
    std::string connection_id_;
    std::uint64_t heartbeat_seq_ = 0;
    bool recovered_ = false;
    bool online_ = false;

    std::optional<PersistentOutbox> outbox_;
    std::map<std::string, NodeSessionState, std::less<>> sessions_;
    std::map<std::string, UiStreamLedger, std::less<>> ui_ledgers_;
    std::map<std::string, LocalApprovalRecord, std::less<>> approvals_;
    std::map<std::string, SavedToolResultRecord, std::less<>> saved_results_;
    std::vector<std::string> saved_result_order_;
};

}  // namespace lubancode::remote
