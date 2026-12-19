// Thread-safe durable Control-plane coordinator for distributed Node registration,
// liveness evaluation, session binding, idempotent command dispatch, UI stream
// ingestion/catch-up, two-tier chunked full-result assembly, and approval binding
// (docs/architecture/remote-agent-deployment.md §3-§6).
//
// Security invariants:
//   - Enrollment tokens are returned in plaintext once at issuance and persisted
//     strictly as lowercase SHA-256 fingerprints.
//   - Error values are fixed codes and never echo tokens, payloads, or paths.
//   - Liveness timeouts mark a node Offline without cancelling accepted sessions
//     or commands.
//   - Full tool-result reassembly enforces BOTH node allow_full_tool_results AND
//     session ResultSyncMode::Full plus matching policy versions.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "remote/approval_policy.hpp"
#include "remote/control_protocol.hpp"
#include "remote/node_config.hpp"
#include "remote/outbox.hpp"
#include "remote/result_chunker.hpp"
#include "remote/result_sync.hpp"
#include "remote/ui_stream.hpp"

namespace lubancode::remote {

inline constexpr std::string_view kControlStateFileName = "control_state.json";
inline constexpr std::string_view kControlStateSchema = "lubancore.remote.control-state.v1";
inline constexpr std::string_view kPendingControllerId = "unassigned";
inline constexpr std::size_t kMaxControlStateBytes = 64 * 1024 * 1024;
inline constexpr std::size_t kDefaultMaxUiRecordsPerSession = 10000;

enum class CoordinatorError {
    InvalidConfig,
    InvalidIdentity,
    InvalidPayload,
    InvalidToken,
    TokenExpired,
    TokenExhausted,
    Unauthorized,
    ControllerMismatch,
    NodeNotFound,
    NodeAlreadyConnected,
    StaleConnectionEpoch,
    SessionNotFound,
    ProjectNotAllowed,
    FullResultSyncDisabled,
    CommandNotFound,
    CommandConflict,
    InvalidState,
    UiStreamConflict,
    ApprovalNotFound,
    ApprovalPolicyFailed,
    ResultChunkFailed,
    IoFailed,
    CorruptState,
};

std::string_view CoordinatorErrorCode(CoordinatorError error) noexcept;

struct ControlCoordinatorOptions {
    // 0 means default to 3 * max(config.heartbeat_interval_ms, kMinHeartbeatIntervalMs).
    std::uint64_t heartbeat_timeout_ms = 0;
    std::size_t max_ui_records_per_session = kDefaultMaxUiRecordsPerSession;
};

struct EnrollmentTokenRecord {
    std::string token_id;
    std::string token_fingerprint;  // lowercase 64-char SHA-256 hex only
    std::int64_t created_at_ms = 0;
    std::int64_t expires_at_ms = 0;
    std::uint32_t max_uses = 1;
    std::uint32_t uses_count = 0;
    bool revoked = false;

    bool operator==(const EnrollmentTokenRecord&) const = default;
};

struct IssuedEnrollmentToken {
    std::string token_id;
    std::string raw_token;  // returned once; never persisted in plaintext
    std::string token_fingerprint;
    std::int64_t expires_at_ms = 0;
    std::uint32_t max_uses = 1;
};

struct NodeRecord {
    NodeIdentity identity;
    std::string node_label;
    std::vector<std::string> allowed_projects;
    std::uint32_t worker_concurrency_limit = 1;
    std::string os;
    std::string arch;
    std::string program_version;
    std::string boot_id;
    std::string connection_id;
    std::uint64_t connection_epoch = 0;
    NodeReadiness readiness;
    std::int64_t last_contact_ms = 0;
    bool active_connected = false;
    bool allow_full_tool_results = false;
    std::string policy_version{kDefaultNodePolicyVersion};

    bool operator==(const NodeRecord&) const = default;
};

struct SessionBinding {
    std::string node_id;
    std::string project_id;
    std::string project_path;
    std::string session_id;
    ResultSyncMode result_sync_mode = ResultSyncMode::Preview;
    std::string policy_version{kDefaultNodePolicyVersion};
    std::uint64_t session_policy_version = 1;
    std::string status = "opening";
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;

    bool operator==(const SessionBinding&) const = default;
};

struct QueuedCommandRecord {
    std::string command_id;
    std::string node_id;
    std::string session_id;
    std::string operation_type;
    std::string payload_json;
    std::string payload_sha256;
    std::uint64_t connection_epoch = 0;
    CommandState state = CommandState::Pending;
    bool dispatched = false;
    std::string result_code;
    std::string receipt_json;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;

    bool operator==(const QueuedCommandRecord&) const = default;
    nlohmann::json ToJson() const;
    static std::expected<QueuedCommandRecord, CoordinatorError> FromJson(const nlohmann::json& json);
};

struct UiStreamAck {
    std::string ui_stream_id;
    std::uint64_t acked_ui_seq = 0;
    std::size_t duplicate_count = 0;

    bool operator==(const UiStreamAck&) const = default;
};

struct UiStreamReadResult {
    std::string node_id;
    std::string session_id;
    std::string ui_stream_id;
    std::vector<UiStreamRecord> records;
    bool history_gap = false;
    std::uint64_t earliest_available_ui_seq = 0;
    std::uint64_t last_ui_seq = 0;
};

struct PendingApprovalEntry {
    std::string node_id;
    ApprovalDecisionMaterial material;
    std::optional<ApprovalReply> decision;
    std::int64_t recorded_at_ms = 0;
};

// JSON round-trip helpers shared by Control persistence, HTTP wire, and Node runtime.
std::expected<UiStreamRecord, CoordinatorError> ParseUiStreamRecordJson(const nlohmann::json& json);
std::expected<ApprovalDecisionMaterial, CoordinatorError> ParseApprovalDecisionMaterialJson(
    const nlohmann::json& json);
nlohmann::json ApprovalReplyToJson(const ApprovalReply& reply);
std::expected<ApprovalReply, CoordinatorError> ParseApprovalReplyJson(const nlohmann::json& json);
nlohmann::json CommandReceiptToJson(const CommandReceipt& receipt);
std::expected<CommandReceipt, CoordinatorError> ParseCommandReceiptJson(const nlohmann::json& json);

class ControlCoordinator {
public:
    static std::expected<ControlCoordinator, CoordinatorError> Create(
        const ControlConfig& config,
        std::string controller_id = {},
        ControlCoordinatorOptions options = {});

    static std::expected<ControlCoordinator, CoordinatorError> Open(
        const ControlConfig& config,
        ControlCoordinatorOptions options = {});

    std::string controller_id() const;
    std::uint64_t heartbeat_interval_ms() const noexcept { return config_.heartbeat_interval_ms; }
    std::uint64_t heartbeat_timeout_ms() const noexcept { return heartbeat_timeout_ms_; }

    std::expected<IssuedEnrollmentToken, CoordinatorError> IssueEnrollmentToken(
        std::int64_t ttl_ms,
        std::int64_t now_ms,
        std::uint32_t max_uses = 1);

    std::expected<void, CoordinatorError> RevokeEnrollmentToken(std::string_view token_id);

    std::expected<WelcomeMessage, CoordinatorError> EnrollOrReconnect(
        const HelloMessage& hello,
        std::string_view proof_secret,
        std::int64_t now_ms);

    std::expected<void, CoordinatorError> DisconnectNode(
        std::string_view node_id,
        std::uint64_t connection_epoch,
        std::int64_t now_ms);

    std::expected<void, CoordinatorError> SetNodeResultSyncPolicy(
        std::string_view node_id,
        bool allow_full_tool_results,
        std::string policy_version);

    std::expected<void, CoordinatorError> RecordHeartbeat(
        const HeartbeatPayload& heartbeat,
        std::int64_t now_ms);

    // Marks nodes exceeding heartbeat_timeout_ms as Offline without cancelling
    // accepted sessions or commands. Returns the node IDs transitioned Offline.
    std::vector<std::string> EvaluateLiveness(std::int64_t now_ms);

    std::expected<QueuedCommandRecord, CoordinatorError> QueueOpenSession(
        std::string command_id,
        std::string node_id,
        std::string project_id,
        std::string project_path,
        std::string session_id,
        ResultSyncMode result_sync_mode,
        std::string policy_version,
        std::uint64_t session_policy_version,
        std::int64_t now_ms);

    std::expected<QueuedCommandRecord, CoordinatorError> QueueSubmitTurn(
        std::string command_id,
        std::string node_id,
        std::string session_id,
        std::string turn_id,
        std::string prompt,
        std::int64_t now_ms);

    std::expected<QueuedCommandRecord, CoordinatorError> QueueCancelTurn(
        std::string command_id,
        std::string node_id,
        std::string session_id,
        std::string turn_id,
        std::int64_t now_ms);

    std::expected<QueuedCommandRecord, CoordinatorError> QueueApprovalDecision(
        std::string command_id,
        std::string node_id,
        const ApprovalReply& reply,
        std::int64_t now_ms);

    std::expected<QueuedCommandRecord, CoordinatorError> QueueRequestFullResult(
        std::string command_id,
        std::string node_id,
        std::string session_id,
        const ResultSyncIdentity& identity,
        std::int64_t now_ms);

    std::expected<std::vector<QueuedCommandRecord>, CoordinatorError> PollNodeCommands(
        std::string_view node_id,
        std::uint64_t connection_epoch,
        std::size_t max_items = 32);

    std::expected<QueuedCommandRecord, CoordinatorError> AckCommandReceipt(
        const CommandReceipt& receipt);

    std::expected<UiStreamAck, CoordinatorError> IngestUiStreamBatch(
        std::string_view node_id,
        std::string_view session_id,
        std::string_view ui_stream_id,
        const std::vector<UiStreamRecord>& records);

    std::expected<UiStreamReadResult, CoordinatorError> ReadSessionUiStream(
        std::string_view node_id,
        std::string_view session_id,
        std::string_view ui_stream_id,
        std::uint64_t after_ui_seq,
        std::size_t max_records = kDefaultUiStreamPageLimit) const;

    std::expected<std::optional<AssembledToolResult>, CoordinatorError> IngestResultChunk(
        std::string_view node_id,
        const ResultChunk& chunk,
        bool node_allow_full,
        std::string_view policy_version);

    std::optional<AssembledToolResult> GetFullToolResult(
        std::string_view node_id,
        std::string_view session_id,
        std::string_view tool_call_id,
        std::string_view result_id) const;

    std::expected<void, CoordinatorError> RecordPendingApproval(
        std::string_view node_id,
        const ApprovalDecisionMaterial& material,
        std::int64_t now_ms);

    std::vector<PendingApprovalEntry> ListPendingApprovals(
        std::string_view node_id_filter = {}) const;
    std::optional<PendingApprovalEntry> GetApproval(
        std::string_view node_id,
        std::string_view request_id) const;

    std::vector<NodeRecord> ListNodes() const;
    std::optional<NodeRecord> GetNode(std::string_view node_id) const;
    std::vector<SessionBinding> ListSessions(std::string_view node_id_filter = {}) const;
    std::optional<SessionBinding> GetSession(std::string_view node_id,
                                             std::string_view session_id) const;
    std::optional<QueuedCommandRecord> GetCommand(std::string_view command_id) const;

    std::expected<void, CoordinatorError> Save() const;

private:
    struct UiStreamState {
        std::string node_id;
        std::string session_id;
        std::string ui_stream_id;
        std::uint64_t retained_from_ui_seq = 1;
        std::uint64_t acked_ui_seq = 0;
        std::map<std::uint64_t, UiStreamRecord> records;
    };

    ControlCoordinator(ControlConfig config,
                       std::string controller_id,
                       std::uint64_t heartbeat_timeout_ms,
                       std::size_t max_ui_records_per_session);

    std::expected<QueuedCommandRecord, CoordinatorError> QueueCommandLocked(
        std::string command_id,
        std::string node_id,
        std::string session_id,
        std::string operation_type,
        const nlohmann::json& payload,
        std::int64_t now_ms);

    std::expected<void, CoordinatorError> SaveLocked() const;
    std::expected<void, CoordinatorError> LoadLocked();

    static std::string SessionKey(std::string_view node_id, std::string_view session_id);
    static std::string StreamKey(std::string_view node_id,
                                 std::string_view session_id,
                                 std::string_view ui_stream_id);
    static std::string ApprovalKey(std::string_view node_id, std::string_view request_id);
    static std::string ResultKey(std::string_view node_id,
                                 std::string_view session_id,
                                 std::string_view tool_call_id,
                                 std::string_view result_id);
    static std::string ReassemblerKey(std::string_view node_id, std::string_view transfer_id);

    ControlConfig config_;
    std::string controller_id_;
    std::uint64_t heartbeat_timeout_ms_ = 0;
    std::size_t max_ui_records_per_session_ = kDefaultMaxUiRecordsPerSession;

    mutable std::unique_ptr<std::mutex> mutex_ = std::make_unique<std::mutex>();
    std::uint64_t next_conn_seq_ = 0;
    std::uint64_t next_token_seq_ = 0;
    std::uint64_t next_cmd_seq_ = 0;
    std::map<std::string, EnrollmentTokenRecord, std::less<>> tokens_;
    std::map<std::string, NodeRecord, std::less<>> nodes_;
    std::map<std::string, SessionBinding, std::less<>> sessions_;
    std::map<std::string, QueuedCommandRecord, std::less<>> commands_;
    std::vector<std::string> command_order_;
    std::map<std::string, UiStreamState, std::less<>> ui_streams_;
    std::map<std::string, std::string, std::less<>> latest_stream_by_session_;
    std::map<std::string, ChunkReassembler, std::less<>> reassemblers_;
    std::map<std::string, AssembledToolResult, std::less<>> assembled_results_;
    std::map<std::string, PendingApprovalEntry, std::less<>> approvals_;
};

}  // namespace lubancode::remote
