#include "remote/control_coordinator.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <utility>

#include "platform/atomic_write.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "trajectory/canonical_json.hpp"

namespace lubancode::remote {
namespace {

constexpr std::size_t kMaxEnrollmentTtlMs = 30ULL * 24ULL * 60ULL * 60ULL * 1000ULL;
constexpr std::uint32_t kMaxEnrollmentUses = 1000;

bool IsValidCoordId(std::string_view value, std::size_t max_len = 200) noexcept {
    if (value.empty() || value.size() > max_len) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ':';
    });
}

bool IsLowerHex64(std::string_view value) noexcept {
    if (value.size() != 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

bool HasNul(std::string_view value) noexcept {
    return value.find('\0') != std::string_view::npos;
}

std::string RandomHex256() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; ++i) {
        const std::uint32_t v = static_cast<std::uint32_t>(rd());
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(kHex[(v >> shift) & 0x0fU]);
        }
    }
    return out;
}

std::string ComputeUiRecordDigest(const UiStreamRecord& record) {
    const nlohmann::json canonical{
        {"nodeId", record.node_id},
        {"sessionId", record.session_id},
        {"uiStreamId", record.ui_stream_id},
        {"uiSeq", record.ui_seq},
        {"sourceCursor", record.source_cursor},
        {"sourceId", record.source_id},
        {"policyVersion", record.policy_version},
        {"recordType", record.record_type},
        {"payload", record.payload},
    };
    return platform::Sha256Hex(canonical.dump());
}

std::optional<ToolApprovalClass> ParseToolApprovalClass(std::string_view name) noexcept {
    if (name == "read_only") return ToolApprovalClass::ReadOnly;
    if (name == "file_edit") return ToolApprovalClass::FileEdit;
    if (name == "command") return ToolApprovalClass::Command;
    if (name == "network") return ToolApprovalClass::Network;
    if (name == "external_action") return ToolApprovalClass::ExternalAction;
    if (name == "custom") return ToolApprovalClass::Custom;
    return std::nullopt;
}

std::string_view ResultSyncModeName(ResultSyncMode mode) noexcept {
    return mode == ResultSyncMode::Full ? "full" : "preview";
}

std::optional<ResultSyncMode> ParseResultSyncMode(std::string_view name) noexcept {
    if (name == "preview") return ResultSyncMode::Preview;
    if (name == "full") return ResultSyncMode::Full;
    return std::nullopt;
}

bool ProjectAllowed(const std::vector<std::string>& allowed, std::string_view project_id) {
    if (allowed.empty()) {
        return true;
    }
    return std::find(allowed.begin(), allowed.end(), project_id) != allowed.end();
}

nlohmann::json NodeReadinessToJson(const NodeReadiness& r) {
    return nlohmann::json{
        {"alive", r.alive},
        {"online", r.online},
        {"acceptingWork", r.accepting_work},
        {"state", std::string(NodeHealthStateName(r.state))},
        {"activeWorkers", r.active_workers},
        {"workerConcurrencyLimit", r.worker_concurrency_limit},
        {"activeExperiments", r.active_experiments},
        {"lastContactMs", r.last_contact_ms},
        {"reasonCode", r.reason_code},
    };
}

std::expected<NodeReadiness, CoordinatorError> ParseNodeReadinessJson(const nlohmann::json& j) {
    if (!j.is_object() ||
        !j.contains("alive") || !j["alive"].is_boolean() ||
        !j.contains("online") || !j["online"].is_boolean() ||
        !j.contains("acceptingWork") || !j["acceptingWork"].is_boolean() ||
        !j.contains("state") || !j["state"].is_string() ||
        !j.contains("activeWorkers") || !j["activeWorkers"].is_number_unsigned() ||
        !j.contains("workerConcurrencyLimit") || !j["workerConcurrencyLimit"].is_number_unsigned() ||
        !j.contains("activeExperiments") || !j["activeExperiments"].is_number_unsigned() ||
        !j.contains("lastContactMs") || !j["lastContactMs"].is_number_unsigned() ||
        !j.contains("reasonCode") || !j["reasonCode"].is_string()) {
        return std::unexpected(CoordinatorError::CorruptState);
    }
    const auto state = ParseNodeHealthState(j["state"].get_ref<const std::string&>());
    if (!state.has_value()) {
        return std::unexpected(CoordinatorError::CorruptState);
    }
    NodeReadiness r;
    r.alive = j["alive"].get<bool>();
    r.online = j["online"].get<bool>();
    r.accepting_work = j["acceptingWork"].get<bool>();
    r.state = *state;
    r.active_workers = j["activeWorkers"].get<std::uint32_t>();
    r.worker_concurrency_limit = j["workerConcurrencyLimit"].get<std::uint32_t>();
    r.active_experiments = j["activeExperiments"].get<std::uint32_t>();
    r.last_contact_ms = j["lastContactMs"].get<std::uint64_t>();
    r.reason_code = j["reasonCode"].get<std::string>();
    return r;
}

nlohmann::json AssembledResultToJson(const AssembledToolResult& r) {
    return nlohmann::json{
        {"transferId", r.transfer_id},
        {"sessionId", r.identity.session_id},
        {"toolCallId", r.identity.tool_call_id},
        {"resultId", r.identity.result_id},
        {"operationId", r.identity.operation_id},
        {"turnId", r.identity.turn_id},
        {"persistedEventId", r.identity.persisted_event_id},
        {"policyVersion", r.policy_version},
        {"sessionPolicyVersion", r.session_policy_version},
        {"text", r.text},
        {"totalBytes", r.total_bytes},
        {"originalBytes", r.original_bytes},
        {"redacted", r.redacted},
        {"totalSha256", r.total_sha256},
    };
}

std::expected<AssembledToolResult, CoordinatorError> ParseAssembledResultJson(
    const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected(CoordinatorError::CorruptState);
    }
    for (const char* key : {
             "transferId", "sessionId", "toolCallId", "resultId", "operationId",
             "turnId", "persistedEventId", "policyVersion", "text", "totalSha256"}) {
        if (!j.contains(key) || !j[key].is_string()) {
            return std::unexpected(CoordinatorError::CorruptState);
        }
    }
    if (!j.contains("sessionPolicyVersion") || !j["sessionPolicyVersion"].is_number_unsigned() ||
        !j.contains("totalBytes") || !j["totalBytes"].is_number_unsigned() ||
        !j.contains("originalBytes") || !j["originalBytes"].is_number_unsigned() ||
        !j.contains("redacted") || !j["redacted"].is_boolean()) {
        return std::unexpected(CoordinatorError::CorruptState);
    }
    AssembledToolResult r;
    r.transfer_id = j["transferId"].get<std::string>();
    r.identity.session_id = j["sessionId"].get<std::string>();
    r.identity.tool_call_id = j["toolCallId"].get<std::string>();
    r.identity.result_id = j["resultId"].get<std::string>();
    r.identity.operation_id = j["operationId"].get<std::string>();
    r.identity.turn_id = j["turnId"].get<std::string>();
    r.identity.persisted_event_id = j["persistedEventId"].get<std::string>();
    r.policy_version = j["policyVersion"].get<std::string>();
    r.session_policy_version = j["sessionPolicyVersion"].get<std::uint64_t>();
    r.text = j["text"].get<std::string>();
    r.total_bytes = j["totalBytes"].get<std::size_t>();
    r.original_bytes = j["originalBytes"].get<std::uint64_t>();
    r.redacted = j["redacted"].get<bool>();
    r.total_sha256 = j["totalSha256"].get<std::string>();
    return r;
}

std::uint64_t ResolveTimeoutMs(const ControlConfig& config,
                               const ControlCoordinatorOptions& options) noexcept {
    if (options.heartbeat_timeout_ms > 0) {
        return options.heartbeat_timeout_ms;
    }
    const std::uint64_t interval =
        std::max<std::uint64_t>(config.heartbeat_interval_ms, kMinHeartbeatIntervalMs);
    return interval * 3ULL;
}

}  // namespace

std::string_view CoordinatorErrorCode(CoordinatorError error) noexcept {
    switch (error) {
        case CoordinatorError::InvalidConfig: return "coordinator_invalid_config";
        case CoordinatorError::InvalidIdentity: return "coordinator_invalid_identity";
        case CoordinatorError::InvalidPayload: return "coordinator_invalid_payload";
        case CoordinatorError::InvalidToken: return "coordinator_invalid_token";
        case CoordinatorError::TokenExpired: return "coordinator_token_expired";
        case CoordinatorError::TokenExhausted: return "coordinator_token_exhausted";
        case CoordinatorError::Unauthorized: return "coordinator_unauthorized";
        case CoordinatorError::ControllerMismatch: return "coordinator_controller_mismatch";
        case CoordinatorError::NodeNotFound: return "coordinator_node_not_found";
        case CoordinatorError::NodeAlreadyConnected: return "coordinator_node_already_connected";
        case CoordinatorError::StaleConnectionEpoch: return "coordinator_stale_connection_epoch";
        case CoordinatorError::SessionNotFound: return "coordinator_session_not_found";
        case CoordinatorError::ProjectNotAllowed: return "coordinator_project_not_allowed";
        case CoordinatorError::FullResultSyncDisabled: return "full_result_sync_disabled";
        case CoordinatorError::CommandNotFound: return "coordinator_command_not_found";
        case CoordinatorError::CommandConflict: return "coordinator_command_conflict";
        case CoordinatorError::InvalidState: return "coordinator_invalid_state";
        case CoordinatorError::UiStreamConflict: return "coordinator_ui_stream_conflict";
        case CoordinatorError::ApprovalNotFound: return "coordinator_approval_not_found";
        case CoordinatorError::ApprovalPolicyFailed: return "coordinator_approval_policy_failed";
        case CoordinatorError::ResultChunkFailed: return "coordinator_result_chunk_failed";
        case CoordinatorError::IoFailed: return "coordinator_io_failed";
        case CoordinatorError::CorruptState: return "coordinator_corrupt_state";
    }
    return "coordinator_invalid_error";
}

nlohmann::json QueuedCommandRecord::ToJson() const {
    return nlohmann::json{
        {"commandId", command_id},
        {"nodeId", node_id},
        {"sessionId", session_id},
        {"operationType", operation_type},
        {"payloadJson", payload_json},
        {"payloadSha256", payload_sha256},
        {"connectionEpoch", connection_epoch},
        {"state", std::string(CommandStateName(state))},
        {"dispatched", dispatched},
        {"resultCode", result_code},
        {"receiptJson", receipt_json},
        {"createdAtMs", created_at_ms},
        {"updatedAtMs", updated_at_ms},
    };
}

std::expected<QueuedCommandRecord, CoordinatorError> QueuedCommandRecord::FromJson(
    const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    for (const char* key : {"commandId", "nodeId", "sessionId", "operationType",
                            "payloadJson", "payloadSha256", "state", "resultCode",
                            "receiptJson"}) {
        if (!json.contains(key) || !json[key].is_string()) {
            return std::unexpected(CoordinatorError::InvalidPayload);
        }
    }
    if (!json.contains("connectionEpoch") || !json["connectionEpoch"].is_number_unsigned() ||
        !json.contains("dispatched") || !json["dispatched"].is_boolean() ||
        !json.contains("createdAtMs") || !json["createdAtMs"].is_number_integer() ||
        !json.contains("updatedAtMs") || !json["updatedAtMs"].is_number_integer()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    const auto state = ParseCommandState(json["state"].get_ref<const std::string&>());
    if (!state.has_value()) {
        return std::unexpected(CoordinatorError::InvalidState);
    }
    QueuedCommandRecord rec;
    rec.command_id = json["commandId"].get<std::string>();
    rec.node_id = json["nodeId"].get<std::string>();
    rec.session_id = json["sessionId"].get<std::string>();
    rec.operation_type = json["operationType"].get<std::string>();
    rec.payload_json = json["payloadJson"].get<std::string>();
    rec.payload_sha256 = json["payloadSha256"].get<std::string>();
    rec.connection_epoch = json["connectionEpoch"].get<std::uint64_t>();
    rec.state = *state;
    rec.dispatched = json["dispatched"].get<bool>();
    rec.result_code = json["resultCode"].get<std::string>();
    rec.receipt_json = json["receiptJson"].get<std::string>();
    rec.created_at_ms = json["createdAtMs"].get<std::int64_t>();
    rec.updated_at_ms = json["updatedAtMs"].get<std::int64_t>();
    if (!IsValidCoordId(rec.command_id) || !IsValidCoordId(rec.node_id) ||
        !IsValidCoordId(rec.session_id) || !IsValidCoordId(rec.operation_type) ||
        !IsLowerHex64(rec.payload_sha256)) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    if (platform::Sha256Hex(rec.payload_json) != rec.payload_sha256) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    return rec;
}

std::expected<UiStreamRecord, CoordinatorError> ParseUiStreamRecordJson(const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    for (const char* key : {"nodeId", "sessionId", "uiStreamId", "sourceId",
                            "policyVersion", "recordType", "recordSha256"}) {
        if (!json.contains(key) || !json[key].is_string()) {
            return std::unexpected(CoordinatorError::InvalidPayload);
        }
    }
    if (!json.contains("uiSeq") || !json["uiSeq"].is_number_unsigned() ||
        !json.contains("sourceCursor") || !json["sourceCursor"].is_number_unsigned() ||
        !json.contains("payload") || !json["payload"].is_object()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    UiStreamRecord rec;
    rec.node_id = json["nodeId"].get<std::string>();
    rec.session_id = json["sessionId"].get<std::string>();
    rec.ui_stream_id = json["uiStreamId"].get<std::string>();
    rec.ui_seq = json["uiSeq"].get<std::uint64_t>();
    rec.source_cursor = json["sourceCursor"].get<std::uint64_t>();
    rec.source_id = json["sourceId"].get<std::string>();
    rec.policy_version = json["policyVersion"].get<std::string>();
    rec.record_type = json["recordType"].get<std::string>();
    rec.payload = json["payload"];
    rec.record_sha256 = json["recordSha256"].get<std::string>();
    if (!IsValidCoordId(rec.node_id) || !IsValidCoordId(rec.session_id) ||
        !IsValidCoordId(rec.ui_stream_id) || rec.ui_seq == 0 ||
        !IsValidCoordId(rec.source_id) || !IsValidCoordId(rec.policy_version) ||
        !IsAllowedUiRecordType(rec.record_type) || !IsLowerHex64(rec.record_sha256)) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    if (ComputeUiRecordDigest(rec) != rec.record_sha256) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    return rec;
}

std::expected<ApprovalDecisionMaterial, CoordinatorError> ParseApprovalDecisionMaterialJson(
    const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    for (const char* key : {"requestId", "sessionId", "toolName", "toolClass",
                            "argumentsSha256", "policyVersion", "fallbackReason"}) {
        if (!json.contains(key) || !json[key].is_string()) {
            return std::unexpected(CoordinatorError::InvalidPayload);
        }
    }
    if (!json.contains("expiresAtMs") || !json["expiresAtMs"].is_number_integer() ||
        !json.contains("summaryFields") || !json["summaryFields"].is_object() ||
        !json.contains("truncated") || !json["truncated"].is_boolean() ||
        !json.contains("redacted") || !json["redacted"].is_boolean() ||
        !json.contains("requiresLocalFallback") || !json["requiresLocalFallback"].is_boolean()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    const auto cls = ParseToolApprovalClass(json["toolClass"].get_ref<const std::string&>());
    if (!cls.has_value()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    ApprovalDecisionMaterial m;
    m.request_id = json["requestId"].get<std::string>();
    m.session_id = json["sessionId"].get<std::string>();
    m.tool_name = json["toolName"].get<std::string>();
    m.tool_class = *cls;
    m.arguments_sha256 = json["argumentsSha256"].get<std::string>();
    m.policy_version = json["policyVersion"].get<std::string>();
    m.expires_at_ms = json["expiresAtMs"].get<std::int64_t>();
    m.truncated = json["truncated"].get<bool>();
    m.redacted = json["redacted"].get<bool>();
    m.requires_local_fallback = json["requiresLocalFallback"].get<bool>();
    m.fallback_reason = json["fallbackReason"].get<std::string>();
    for (auto it = json["summaryFields"].begin(); it != json["summaryFields"].end(); ++it) {
        if (!it.value().is_string()) {
            return std::unexpected(CoordinatorError::InvalidPayload);
        }
        m.summary_fields.emplace(it.key(), it.value().get<std::string>());
    }
    if (!IsValidCoordId(m.request_id) || !IsValidCoordId(m.session_id) ||
        !IsValidCoordId(m.tool_name) || !IsValidCoordId(m.policy_version) ||
        !IsLowerHex64(m.arguments_sha256) || m.expires_at_ms <= 0) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    if (m.requires_local_fallback && !m.summary_fields.empty()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    return m;
}

nlohmann::json ApprovalReplyToJson(const ApprovalReply& reply) {
    return nlohmann::json{
        {"requestId", reply.request_id},
        {"sessionId", reply.session_id},
        {"argumentsSha256", reply.arguments_sha256},
        {"policyVersion", reply.policy_version},
        {"decision", reply.decision},
        {"decidedAtMs", reply.decided_at_ms},
        {"decidedBy", reply.decided_by},
    };
}

std::expected<ApprovalReply, CoordinatorError> ParseApprovalReplyJson(const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    for (const char* key : {"requestId", "sessionId", "argumentsSha256",
                            "policyVersion", "decision", "decidedBy"}) {
        if (!json.contains(key) || !json[key].is_string()) {
            return std::unexpected(CoordinatorError::InvalidPayload);
        }
    }
    if (!json.contains("decidedAtMs") || !json["decidedAtMs"].is_number_integer()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    ApprovalReply reply;
    reply.request_id = json["requestId"].get<std::string>();
    reply.session_id = json["sessionId"].get<std::string>();
    reply.arguments_sha256 = json["argumentsSha256"].get<std::string>();
    reply.policy_version = json["policyVersion"].get<std::string>();
    reply.decision = json["decision"].get<std::string>();
    reply.decided_at_ms = json["decidedAtMs"].get<std::int64_t>();
    reply.decided_by = json["decidedBy"].get<std::string>();
    return reply;
}

nlohmann::json CommandReceiptToJson(const CommandReceipt& r) {
    return nlohmann::json{
        {"commandId", r.command_id},
        {"targetNodeId", r.target_node_id},
        {"sessionId", r.session_id},
        {"opType", r.op_type},
        {"payloadSha256", r.payload_sha256},
        {"state", std::string(CommandStateName(r.state))},
        {"connectionEpoch", r.connection_epoch},
        {"seq", r.seq},
        {"createdAtMs", r.created_at_ms},
        {"updatedAtMs", r.updated_at_ms},
        {"dispatched", r.dispatched},
        {"deduplicated", r.deduplicated},
        {"resultCode", r.result_code},
    };
}

std::expected<CommandReceipt, CoordinatorError> ParseCommandReceiptJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    for (const char* key : {"commandId", "targetNodeId", "sessionId", "opType",
                            "payloadSha256", "state", "resultCode"}) {
        if (!j.contains(key) || !j[key].is_string()) {
            return std::unexpected(CoordinatorError::InvalidPayload);
        }
    }
    if (!j.contains("connectionEpoch") || !j["connectionEpoch"].is_number_unsigned() ||
        !j.contains("seq") || !j["seq"].is_number_unsigned() ||
        !j.contains("createdAtMs") || !j["createdAtMs"].is_number_integer() ||
        !j.contains("updatedAtMs") || !j["updatedAtMs"].is_number_integer() ||
        !j.contains("dispatched") || !j["dispatched"].is_boolean() ||
        !j.contains("deduplicated") || !j["deduplicated"].is_boolean()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    const auto state = ParseCommandState(j["state"].get_ref<const std::string&>());
    if (!state.has_value()) {
        return std::unexpected(CoordinatorError::InvalidState);
    }
    CommandReceipt r;
    r.command_id = j["commandId"].get<std::string>();
    r.target_node_id = j["targetNodeId"].get<std::string>();
    r.session_id = j["sessionId"].get<std::string>();
    r.op_type = j["opType"].get<std::string>();
    r.payload_sha256 = j["payloadSha256"].get<std::string>();
    r.state = *state;
    r.connection_epoch = j["connectionEpoch"].get<std::uint64_t>();
    r.seq = j["seq"].get<std::uint64_t>();
    r.created_at_ms = j["createdAtMs"].get<std::int64_t>();
    r.updated_at_ms = j["updatedAtMs"].get<std::int64_t>();
    r.dispatched = j["dispatched"].get<bool>();
    r.deduplicated = j["deduplicated"].get<bool>();
    r.result_code = j["resultCode"].get<std::string>();
    if (!IsValidCoordId(r.command_id) || !IsValidCoordId(r.target_node_id) ||
        !IsValidCoordId(r.session_id) || !IsValidCoordId(r.op_type) ||
        !IsLowerHex64(r.payload_sha256)) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    return r;
}

ControlCoordinator::ControlCoordinator(ControlConfig config,
                                       std::string controller_id,
                                       std::uint64_t heartbeat_timeout_ms,
                                       std::size_t max_ui_records_per_session)
    : config_(std::move(config)),
      controller_id_(std::move(controller_id)),
      heartbeat_timeout_ms_(heartbeat_timeout_ms),
      max_ui_records_per_session_(max_ui_records_per_session) {}

std::expected<ControlCoordinator, CoordinatorError> ControlCoordinator::Create(
    const ControlConfig& config,
    std::string controller_id,
    ControlCoordinatorOptions options) {
    if (config.heartbeat_interval_ms == 0 || options.max_ui_records_per_session == 0) {
        return std::unexpected(CoordinatorError::InvalidConfig);
    }
    if (controller_id.empty()) {
        controller_id = "ctrl-" + RandomHex256().substr(0, 16);
    }
    if (!IsValidCoordId(controller_id, 128) || controller_id == kPendingControllerId) {
        return std::unexpected(CoordinatorError::InvalidIdentity);
    }
    ControlCoordinator coord(config, std::move(controller_id),
                             ResolveTimeoutMs(config, options),
                             options.max_ui_records_per_session);
    if (!coord.config_.state_dir.empty()) {
        auto saved = coord.SaveLocked();
        if (!saved) {
            return std::unexpected(saved.error());
        }
    }
    return coord;
}

std::expected<ControlCoordinator, CoordinatorError> ControlCoordinator::Open(
    const ControlConfig& config,
    ControlCoordinatorOptions options) {
    if (config.state_dir.empty() || config.heartbeat_interval_ms == 0 ||
        options.max_ui_records_per_session == 0) {
        return std::unexpected(CoordinatorError::InvalidConfig);
    }
    ControlCoordinator coord(config, "",
                             ResolveTimeoutMs(config, options),
                             options.max_ui_records_per_session);
    auto loaded = coord.LoadLocked();
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    return coord;
}

std::string ControlCoordinator::controller_id() const {
    std::lock_guard<std::mutex> lock(*mutex_);
    return controller_id_;
}

std::expected<IssuedEnrollmentToken, CoordinatorError> ControlCoordinator::IssueEnrollmentToken(
    std::int64_t ttl_ms,
    std::int64_t now_ms,
    std::uint32_t max_uses) {
    if (ttl_ms <= 0 || static_cast<std::uint64_t>(ttl_ms) > kMaxEnrollmentTtlMs ||
        now_ms <= 0 || max_uses == 0 || max_uses > kMaxEnrollmentUses) {
        return std::unexpected(CoordinatorError::InvalidConfig);
    }
    if (now_ms > std::numeric_limits<std::int64_t>::max() - ttl_ms) {
        return std::unexpected(CoordinatorError::InvalidConfig);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    const std::string token_id = "enr-" + std::to_string(++next_token_seq_);
    const std::string raw_token = "luban_enr_" + RandomHex256();
    const std::string fp = ComputeCredentialFingerprint(raw_token);

    EnrollmentTokenRecord rec;
    rec.token_id = token_id;
    rec.token_fingerprint = fp;
    rec.created_at_ms = now_ms;
    rec.expires_at_ms = now_ms + ttl_ms;
    rec.max_uses = max_uses;
    rec.uses_count = 0;
    rec.revoked = false;
    tokens_[token_id] = rec;

    if (auto saved = SaveLocked(); !saved) {
        tokens_.erase(token_id);
        return std::unexpected(saved.error());
    }
    return IssuedEnrollmentToken{token_id, raw_token, fp, rec.expires_at_ms, max_uses};
}

std::expected<void, CoordinatorError> ControlCoordinator::RevokeEnrollmentToken(
    std::string_view token_id) {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = tokens_.find(token_id);
    if (it == tokens_.end()) {
        return std::unexpected(CoordinatorError::InvalidToken);
    }
    it->second.revoked = true;
    return SaveLocked();
}

std::expected<WelcomeMessage, CoordinatorError> ControlCoordinator::EnrollOrReconnect(
    const HelloMessage& hello,
    std::string_view proof_secret,
    std::int64_t now_ms) {
    if (now_ms <= 0 || proof_secret.empty() || HasNul(proof_secret)) {
        return std::unexpected(CoordinatorError::Unauthorized);
    }
    if (auto valid = BuildHelloPayload(hello); !valid) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    const std::string proof_fp = ComputeCredentialFingerprint(proof_secret);
    if (!ConstantTimeEqual(hello.identity.credential_fingerprint, proof_fp)) {
        return std::unexpected(CoordinatorError::Unauthorized);
    }

    std::lock_guard<std::mutex> lock(*mutex_);
    const auto node_it = nodes_.find(hello.identity.node_id);
    if (node_it == nodes_.end()) {
        if (hello.identity.controller_id != kPendingControllerId &&
            hello.identity.controller_id != controller_id_) {
            return std::unexpected(CoordinatorError::ControllerMismatch);
        }
        auto matched = tokens_.end();
        for (auto it = tokens_.begin(); it != tokens_.end(); ++it) {
            if (ConstantTimeEqual(it->second.token_fingerprint, proof_fp)) {
                matched = it;
                break;
            }
        }
        if (matched == tokens_.end() || matched->second.revoked) {
            return std::unexpected(CoordinatorError::InvalidToken);
        }
        if (now_ms >= matched->second.expires_at_ms) {
            return std::unexpected(CoordinatorError::TokenExpired);
        }
        if (matched->second.uses_count >= matched->second.max_uses) {
            return std::unexpected(CoordinatorError::TokenExhausted);
        }

        const std::uint64_t conn_epoch = 1;
        const std::string conn_id = "conn-" + std::to_string(++next_conn_seq_);
        NodeRecord rec;
        rec.identity = NodeIdentity{controller_id_, hello.identity.node_id, proof_fp};
        rec.node_label = hello.node_label;
        rec.allowed_projects = hello.allowed_projects;
        rec.worker_concurrency_limit = hello.worker_concurrency_limit;
        rec.os = hello.os;
        rec.arch = hello.arch;
        rec.program_version = hello.program_version;
        rec.boot_id = hello.boot_id;
        rec.connection_id = conn_id;
        rec.connection_epoch = conn_epoch;
        rec.last_contact_ms = now_ms;
        rec.active_connected = true;
        rec.readiness = NodeReadiness{
            true,
            true,
            false,
            NodeHealthState::Recovering,
            0,
            hello.worker_concurrency_limit,
            0,
            static_cast<std::uint64_t>(now_ms),
            "awaiting_heartbeat",
        };
        matched->second.uses_count += 1;
        nodes_.emplace(rec.identity.node_id, rec);

        if (auto saved = SaveLocked(); !saved) {
            matched->second.uses_count -= 1;
            nodes_.erase(rec.identity.node_id);
            return std::unexpected(saved.error());
        }
        return WelcomeMessage{
            kControlProtocolVersion,
            controller_id_,
            rec.identity.node_id,
            conn_id,
            conn_epoch,
            config_.heartbeat_interval_ms,
            0,
        };
    }

    NodeRecord& existing = node_it->second;
    if (hello.identity.controller_id != controller_id_) {
        return std::unexpected(CoordinatorError::ControllerMismatch);
    }
    if (!ConstantTimeEqual(existing.identity.credential_fingerprint, proof_fp)) {
        return std::unexpected(CoordinatorError::Unauthorized);
    }
    if (existing.active_connected) {
        const bool timed_out =
            now_ms > existing.last_contact_ms &&
            static_cast<std::uint64_t>(now_ms - existing.last_contact_ms) > heartbeat_timeout_ms_;
        if (!timed_out) {
            return std::unexpected(CoordinatorError::NodeAlreadyConnected);
        }
    }

    const NodeRecord backup = existing;
    const std::string conn_id = "conn-" + std::to_string(++next_conn_seq_);
    existing.node_label = hello.node_label;
    existing.allowed_projects = hello.allowed_projects;
    existing.worker_concurrency_limit = hello.worker_concurrency_limit;
    existing.os = hello.os;
    existing.arch = hello.arch;
    existing.program_version = hello.program_version;
    existing.boot_id = hello.boot_id;
    existing.connection_id = conn_id;
    existing.connection_epoch += 1;
    existing.last_contact_ms = now_ms;
    existing.active_connected = true;
    existing.readiness.alive = true;
    existing.readiness.online = true;
    existing.readiness.accepting_work = false;
    existing.readiness.state = NodeHealthState::Recovering;
    existing.readiness.worker_concurrency_limit = hello.worker_concurrency_limit;
    existing.readiness.last_contact_ms = static_cast<std::uint64_t>(now_ms);
    existing.readiness.reason_code = "awaiting_heartbeat";

    std::uint64_t resume_cursor = 0;
    for (const auto& [k, stream] : ui_streams_) {
        (void)k;
        if (stream.node_id == existing.identity.node_id && stream.acked_ui_seq > resume_cursor) {
            resume_cursor = stream.acked_ui_seq;
        }
    }

    if (auto saved = SaveLocked(); !saved) {
        existing = backup;
        return std::unexpected(saved.error());
    }
    return WelcomeMessage{
        kControlProtocolVersion,
        controller_id_,
        existing.identity.node_id,
        conn_id,
        existing.connection_epoch,
        config_.heartbeat_interval_ms,
        resume_cursor,
    };
}

std::expected<void, CoordinatorError> ControlCoordinator::DisconnectNode(
    std::string_view node_id,
    std::uint64_t connection_epoch,
    std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = nodes_.find(node_id);
    if (it == nodes_.end()) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    if (connection_epoch != it->second.connection_epoch) {
        return std::unexpected(CoordinatorError::StaleConnectionEpoch);
    }
    it->second.active_connected = false;
    it->second.readiness.online = false;
    it->second.readiness.accepting_work = false;
    it->second.readiness.state = NodeHealthState::Offline;
    if (now_ms > 0) {
        it->second.readiness.last_contact_ms = static_cast<std::uint64_t>(now_ms);
    }
    it->second.readiness.reason_code = "disconnected";
    return SaveLocked();
}

std::expected<void, CoordinatorError> ControlCoordinator::SetNodeResultSyncPolicy(
    std::string_view node_id,
    bool allow_full_tool_results,
    std::string policy_version) {
    if (!IsValidCoordId(policy_version)) {
        return std::unexpected(CoordinatorError::InvalidIdentity);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = nodes_.find(node_id);
    if (it == nodes_.end()) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    it->second.allow_full_tool_results = allow_full_tool_results;
    it->second.policy_version = std::move(policy_version);
    return SaveLocked();
}

std::expected<void, CoordinatorError> ControlCoordinator::RecordHeartbeat(
    const HeartbeatPayload& heartbeat,
    std::int64_t now_ms) {
    if (now_ms <= 0) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    if (auto valid = BuildHeartbeatPayload(heartbeat); !valid) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    if (heartbeat.controller_id != controller_id_) {
        return std::unexpected(CoordinatorError::ControllerMismatch);
    }
    const auto it = nodes_.find(heartbeat.node_id);
    if (it == nodes_.end()) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    if (heartbeat.connection_epoch != it->second.connection_epoch) {
        return std::unexpected(CoordinatorError::StaleConnectionEpoch);
    }
    if (!it->second.active_connected) {
        return std::unexpected(CoordinatorError::InvalidState);
    }
    it->second.last_contact_ms = now_ms;
    it->second.readiness = heartbeat.readiness;
    it->second.readiness.last_contact_ms = static_cast<std::uint64_t>(now_ms);
    if (heartbeat.readiness.worker_concurrency_limit > 0) {
        it->second.worker_concurrency_limit = heartbeat.readiness.worker_concurrency_limit;
    }
    return SaveLocked();
}

std::vector<std::string> ControlCoordinator::EvaluateLiveness(std::int64_t now_ms) {
    std::vector<std::string> transitioned;
    std::lock_guard<std::mutex> lock(*mutex_);
    for (auto& [node_id, node] : nodes_) {
        if (!node.active_connected && !node.readiness.online) {
            continue;
        }
        if (now_ms > node.last_contact_ms &&
            static_cast<std::uint64_t>(now_ms - node.last_contact_ms) > heartbeat_timeout_ms_) {
            node.active_connected = false;
            node.readiness.online = false;
            node.readiness.accepting_work = false;
            node.readiness.state = NodeHealthState::Offline;
            node.readiness.reason_code = "heartbeat_timeout";
            transitioned.push_back(node_id);
        }
    }
    if (!transitioned.empty()) {
        (void)SaveLocked();
    }
    return transitioned;
}

std::expected<QueuedCommandRecord, CoordinatorError> ControlCoordinator::QueueCommandLocked(
    std::string command_id,
    std::string node_id,
    std::string session_id,
    std::string operation_type,
    const nlohmann::json& payload,
    std::int64_t now_ms) {
    if (!IsValidCoordId(command_id) || !IsValidCoordId(node_id) ||
        !IsValidCoordId(session_id) || !IsValidCoordId(operation_type) || now_ms < 0) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    auto canonical = trajectory::CanonicalJsonDump(payload);
    if (!canonical || canonical->size() > kMaxOutboxPayloadBytes) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    const std::string sha = platform::Sha256Hex(*canonical);

    if (const auto it = commands_.find(command_id); it != commands_.end()) {
        if (it->second.node_id == node_id &&
            it->second.session_id == session_id &&
            it->second.operation_type == operation_type &&
            it->second.payload_sha256 == sha) {
            return it->second;
        }
        return std::unexpected(CoordinatorError::CommandConflict);
    }

    QueuedCommandRecord rec;
    rec.command_id = std::move(command_id);
    rec.node_id = std::move(node_id);
    rec.session_id = std::move(session_id);
    rec.operation_type = std::move(operation_type);
    rec.payload_json = std::move(*canonical);
    rec.payload_sha256 = sha;
    rec.connection_epoch = 0;  // bound on dispatch so queued commands survive reconnect
    rec.state = CommandState::Pending;
    rec.dispatched = false;
    rec.created_at_ms = now_ms;
    rec.updated_at_ms = now_ms;
    ++next_cmd_seq_;
    commands_.emplace(rec.command_id, rec);
    command_order_.push_back(rec.command_id);

    if (auto saved = SaveLocked(); !saved) {
        commands_.erase(rec.command_id);
        command_order_.pop_back();
        return std::unexpected(saved.error());
    }
    return rec;
}

std::expected<QueuedCommandRecord, CoordinatorError> ControlCoordinator::QueueOpenSession(
    std::string command_id,
    std::string node_id,
    std::string project_id,
    std::string project_path,
    std::string session_id,
    ResultSyncMode result_sync_mode,
    std::string policy_version,
    std::uint64_t session_policy_version,
    std::int64_t now_ms) {
    if (!IsValidCoordId(project_id) || !IsValidCoordId(session_id) ||
        !IsValidCoordId(policy_version) || session_policy_version == 0 ||
        project_path.empty() || HasNul(project_path) || !platform::IsValidUtf8(project_path)) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto node_it = nodes_.find(node_id);
    if (node_it == nodes_.end()) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    if (!ProjectAllowed(node_it->second.allowed_projects, project_id)) {
        return std::unexpected(CoordinatorError::ProjectNotAllowed);
    }
    if (result_sync_mode == ResultSyncMode::Full && !node_it->second.allow_full_tool_results) {
        return std::unexpected(CoordinatorError::FullResultSyncDisabled);
    }

    const nlohmann::json payload{
        {"projectId", project_id},
        {"projectPath", project_path},
        {"sessionId", session_id},
        {"resultSyncMode", std::string(ResultSyncModeName(result_sync_mode))},
        {"policyVersion", policy_version},
        {"sessionPolicyVersion", session_policy_version},
    };
    auto queued = QueueCommandLocked(std::move(command_id), node_id, session_id,
                                     "session.open", payload, now_ms);
    if (!queued) {
        return std::unexpected(queued.error());
    }
    const std::string skey = SessionKey(node_id, session_id);
    if (!sessions_.contains(skey)) {
        SessionBinding binding;
        binding.node_id = std::move(node_id);
        binding.project_id = std::move(project_id);
        binding.project_path = std::move(project_path);
        binding.session_id = std::move(session_id);
        binding.result_sync_mode = result_sync_mode;
        binding.policy_version = std::move(policy_version);
        binding.session_policy_version = session_policy_version;
        binding.status = "opening";
        binding.created_at_ms = now_ms;
        binding.updated_at_ms = now_ms;
        sessions_.emplace(skey, std::move(binding));
        if (auto saved = SaveLocked(); !saved) {
            return std::unexpected(saved.error());
        }
    }
    return queued;
}

std::expected<QueuedCommandRecord, CoordinatorError> ControlCoordinator::QueueSubmitTurn(
    std::string command_id,
    std::string node_id,
    std::string session_id,
    std::string turn_id,
    std::string prompt,
    std::int64_t now_ms) {
    if (!IsValidCoordId(turn_id) || HasNul(prompt) || !platform::IsValidUtf8(prompt)) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    if (!nodes_.contains(node_id)) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    if (!sessions_.contains(SessionKey(node_id, session_id))) {
        return std::unexpected(CoordinatorError::SessionNotFound);
    }
    const nlohmann::json payload{
        {"sessionId", session_id},
        {"turnId", turn_id},
        {"prompt", prompt},
    };
    return QueueCommandLocked(std::move(command_id), std::move(node_id), std::move(session_id),
                              "turn.submit", payload, now_ms);
}

std::expected<QueuedCommandRecord, CoordinatorError> ControlCoordinator::QueueCancelTurn(
    std::string command_id,
    std::string node_id,
    std::string session_id,
    std::string turn_id,
    std::int64_t now_ms) {
    if (!IsValidCoordId(turn_id)) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    if (!nodes_.contains(node_id)) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    if (!sessions_.contains(SessionKey(node_id, session_id))) {
        return std::unexpected(CoordinatorError::SessionNotFound);
    }
    const nlohmann::json payload{
        {"sessionId", session_id},
        {"turnId", turn_id},
    };
    return QueueCommandLocked(std::move(command_id), std::move(node_id), std::move(session_id),
                              "turn.cancel", payload, now_ms);
}

std::expected<QueuedCommandRecord, CoordinatorError> ControlCoordinator::QueueApprovalDecision(
    std::string command_id,
    std::string node_id,
    const ApprovalReply& reply,
    std::int64_t now_ms) {
    std::lock_guard<std::mutex> lock(*mutex_);
    if (!nodes_.contains(node_id)) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    const auto akey = ApprovalKey(node_id, reply.request_id);
    const auto ait = approvals_.find(akey);
    if (ait == approvals_.end()) {
        return std::unexpected(CoordinatorError::ApprovalNotFound);
    }
    if (auto verified = VerifyApprovalReply(ait->second.material, reply, now_ms); !verified) {
        return std::unexpected(CoordinatorError::ApprovalPolicyFailed);
    }
    auto queued = QueueCommandLocked(std::move(command_id), node_id, reply.session_id,
                                     "approval.decision", ApprovalReplyToJson(reply), now_ms);
    if (!queued) {
        return std::unexpected(queued.error());
    }
    ait->second.decision = reply;
    if (auto saved = SaveLocked(); !saved) {
        return std::unexpected(saved.error());
    }
    return queued;
}

std::expected<QueuedCommandRecord, CoordinatorError> ControlCoordinator::QueueRequestFullResult(
    std::string command_id,
    std::string node_id,
    std::string session_id,
    const ResultSyncIdentity& identity,
    std::int64_t now_ms) {
    if (identity.session_id != session_id || !IsValidCoordId(identity.tool_call_id) ||
        !IsValidCoordId(identity.result_id) || !IsValidCoordId(identity.operation_id) ||
        !IsValidCoordId(identity.turn_id) || !IsValidCoordId(identity.persisted_event_id)) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto node_it = nodes_.find(node_id);
    if (node_it == nodes_.end()) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    const auto sit = sessions_.find(SessionKey(node_id, session_id));
    if (sit == sessions_.end()) {
        return std::unexpected(CoordinatorError::SessionNotFound);
    }
    if (!node_it->second.allow_full_tool_results ||
        sit->second.result_sync_mode != ResultSyncMode::Full) {
        return std::unexpected(CoordinatorError::FullResultSyncDisabled);
    }
    const nlohmann::json payload{
        {"sessionId", identity.session_id},
        {"toolCallId", identity.tool_call_id},
        {"resultId", identity.result_id},
        {"operationId", identity.operation_id},
        {"turnId", identity.turn_id},
        {"persistedEventId", identity.persisted_event_id},
    };
    return QueueCommandLocked(std::move(command_id), std::move(node_id), std::move(session_id),
                              "result.read_full", payload, now_ms);
}

std::expected<std::vector<QueuedCommandRecord>, CoordinatorError>
ControlCoordinator::PollNodeCommands(
    std::string_view node_id,
    std::uint64_t connection_epoch,
    std::size_t max_items) {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto node_it = nodes_.find(node_id);
    if (node_it == nodes_.end()) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    if (connection_epoch != node_it->second.connection_epoch) {
        return std::unexpected(CoordinatorError::StaleConnectionEpoch);
    }
    std::vector<QueuedCommandRecord> out;
    bool mutated = false;
    for (const auto& cmd_id : command_order_) {
        if (out.size() >= max_items) {
            break;
        }
        auto it = commands_.find(cmd_id);
        if (it == commands_.end()) {
            continue;
        }
        QueuedCommandRecord& cmd = it->second;
        if (cmd.node_id != node_id || IsTerminalCommandState(cmd.state)) {
            continue;
        }
        if (cmd.state == CommandState::Pending && !cmd.dispatched) {
            cmd.connection_epoch = connection_epoch;
            cmd.dispatched = true;
            mutated = true;
            out.push_back(cmd);
        } else if (cmd.connection_epoch == connection_epoch &&
                   cmd.state == CommandState::Pending) {
            out.push_back(cmd);
        }
    }
    if (mutated) {
        if (auto saved = SaveLocked(); !saved) {
            return std::unexpected(saved.error());
        }
    }
    return out;
}

std::expected<QueuedCommandRecord, CoordinatorError> ControlCoordinator::AckCommandReceipt(
    const CommandReceipt& receipt) {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = commands_.find(receipt.command_id);
    if (it == commands_.end()) {
        return std::unexpected(CoordinatorError::CommandNotFound);
    }
    QueuedCommandRecord& cmd = it->second;
    if (cmd.node_id != receipt.target_node_id ||
        cmd.session_id != receipt.session_id ||
        cmd.operation_type != receipt.op_type ||
        cmd.payload_sha256 != receipt.payload_sha256) {
        return std::unexpected(CoordinatorError::CommandConflict);
    }
    const auto node_it = nodes_.find(cmd.node_id);
    if (node_it != nodes_.end() && receipt.connection_epoch < node_it->second.connection_epoch) {
        return std::unexpected(CoordinatorError::StaleConnectionEpoch);
    }
    if (cmd.connection_epoch != 0 && receipt.connection_epoch < cmd.connection_epoch) {
        return std::unexpected(CoordinatorError::StaleConnectionEpoch);
    }
    if (IsTerminalCommandState(cmd.state)) {
        if (cmd.state == receipt.state && cmd.result_code == receipt.result_code) {
            return cmd;
        }
        return std::unexpected(CoordinatorError::CommandConflict);
    }
    cmd.state = receipt.state;
    cmd.dispatched = true;
    cmd.result_code = receipt.result_code;
    cmd.receipt_json = CommandReceiptToJson(receipt).dump();
    cmd.updated_at_ms = receipt.updated_at_ms;

    if (cmd.operation_type == "session.open") {
        const auto sit = sessions_.find(SessionKey(cmd.node_id, cmd.session_id));
        if (sit != sessions_.end()) {
            if (receipt.state == CommandState::Completed && receipt.result_code == "ok") {
                sit->second.status = "active";
            } else if (IsTerminalCommandState(receipt.state)) {
                sit->second.status = "failed";
            }
            sit->second.updated_at_ms = receipt.updated_at_ms;
        }
    }

    if (auto saved = SaveLocked(); !saved) {
        return std::unexpected(saved.error());
    }
    return cmd;
}

std::expected<UiStreamAck, CoordinatorError> ControlCoordinator::IngestUiStreamBatch(
    std::string_view node_id,
    std::string_view session_id,
    std::string_view ui_stream_id,
    const std::vector<UiStreamRecord>& records) {
    if (!IsValidCoordId(node_id) || !IsValidCoordId(session_id) || !IsValidCoordId(ui_stream_id)) {
        return std::unexpected(CoordinatorError::InvalidIdentity);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    if (!nodes_.contains(node_id)) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }

    const std::string key = StreamKey(node_id, session_id, ui_stream_id);
    const auto existing_it = ui_streams_.find(key);

    // Pre-validate every record before mutating so conflict rejection is atomic.
    std::size_t dup_count = 0;
    for (const auto& rec : records) {
        if (rec.node_id != node_id || rec.session_id != session_id ||
            rec.ui_stream_id != ui_stream_id || rec.ui_seq == 0 ||
            !IsAllowedUiRecordType(rec.record_type) || !IsLowerHex64(rec.record_sha256) ||
            ComputeUiRecordDigest(rec) != rec.record_sha256) {
            return std::unexpected(CoordinatorError::InvalidPayload);
        }
        if (existing_it != ui_streams_.end()) {
            const auto& stream = existing_it->second;
            if (rec.ui_seq < stream.retained_from_ui_seq) {
                ++dup_count;
                continue;
            }
            if (const auto rit = stream.records.find(rec.ui_seq); rit != stream.records.end()) {
                if (rit->second == rec) {
                    ++dup_count;
                } else {
                    return std::unexpected(CoordinatorError::UiStreamConflict);
                }
            }
        }
    }

    UiStreamState& stream = ui_streams_[key];
    if (stream.ui_stream_id.empty()) {
        stream.node_id = std::string(node_id);
        stream.session_id = std::string(session_id);
        stream.ui_stream_id = std::string(ui_stream_id);
        stream.retained_from_ui_seq = 1;
        stream.acked_ui_seq = 0;
    }
    latest_stream_by_session_[SessionKey(node_id, session_id)] = std::string(ui_stream_id);

    for (const auto& rec : records) {
        if (rec.ui_seq < stream.retained_from_ui_seq) {
            continue;
        }
        if (const auto rit = stream.records.find(rec.ui_seq); rit != stream.records.end()) {
            if (!(rit->second == rec)) {
                return std::unexpected(CoordinatorError::UiStreamConflict);
            }
            continue;
        }
        stream.records.emplace(rec.ui_seq, rec);
    }

    // Advance contiguous acked_ui_seq before trimming old records.
    while (stream.records.contains(stream.acked_ui_seq + 1)) {
        ++stream.acked_ui_seq;
    }

    while (stream.records.size() > max_ui_records_per_session_) {
        stream.records.erase(stream.records.begin());
        if (!stream.records.empty()) {
            stream.retained_from_ui_seq =
                std::max(stream.retained_from_ui_seq, stream.records.begin()->first);
        }
    }

    if (auto saved = SaveLocked(); !saved) {
        return std::unexpected(saved.error());
    }
    return UiStreamAck{stream.ui_stream_id, stream.acked_ui_seq, dup_count};
}

std::expected<UiStreamReadResult, CoordinatorError> ControlCoordinator::ReadSessionUiStream(
    std::string_view node_id,
    std::string_view session_id,
    std::string_view ui_stream_id,
    std::uint64_t after_ui_seq,
    std::size_t max_records) const {
    const std::size_t limit = std::min(max_records, kMaxUiStreamPageLimit);
    std::lock_guard<std::mutex> lock(*mutex_);
    if (!nodes_.contains(node_id)) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    std::string resolved_stream(ui_stream_id);
    if (resolved_stream.empty()) {
        const auto lit = latest_stream_by_session_.find(SessionKey(node_id, session_id));
        if (lit == latest_stream_by_session_.end()) {
            UiStreamReadResult empty;
            empty.node_id = std::string(node_id);
            empty.session_id = std::string(session_id);
            return empty;
        }
        resolved_stream = lit->second;
    }
    const auto sit = ui_streams_.find(StreamKey(node_id, session_id, resolved_stream));
    UiStreamReadResult res;
    res.node_id = std::string(node_id);
    res.session_id = std::string(session_id);
    res.ui_stream_id = resolved_stream;
    if (sit == ui_streams_.end()) {
        return res;
    }
    const UiStreamState& stream = sit->second;
    const std::uint64_t earliest = stream.records.empty()
                                       ? stream.retained_from_ui_seq
                                       : std::max(stream.retained_from_ui_seq,
                                                  stream.records.begin()->first);
    res.earliest_available_ui_seq = earliest;
    res.last_ui_seq = stream.acked_ui_seq;
    if (earliest > 1 && after_ui_seq < earliest - 1) {
        res.history_gap = true;
    }
    for (auto it = stream.records.upper_bound(after_ui_seq);
         it != stream.records.end() && res.records.size() < limit;
         ++it) {
        res.records.push_back(it->second);
    }
    return res;
}

std::expected<std::optional<AssembledToolResult>, CoordinatorError>
ControlCoordinator::IngestResultChunk(
    std::string_view node_id,
    const ResultChunk& chunk,
    bool node_allow_full,
    std::string_view policy_version) {
    std::lock_guard<std::mutex> lock(*mutex_);
    if (!nodes_.contains(node_id)) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    const auto sit = sessions_.find(SessionKey(node_id, chunk.identity.session_id));
    if (sit == sessions_.end()) {
        return std::unexpected(CoordinatorError::SessionNotFound);
    }
    const SessionBinding& session = sit->second;
    if (!node_allow_full || session.result_sync_mode != ResultSyncMode::Full) {
        return std::unexpected(CoordinatorError::FullResultSyncDisabled);
    }
    if (policy_version.empty() || policy_version != session.policy_version) {
        return std::unexpected(CoordinatorError::ResultChunkFailed);
    }
    auto node_policy = ParseNodeResultSyncPolicy(
        nlohmann::json{{"allow_full_tool_results", node_allow_full}},
        std::string(policy_version));
    if (!node_policy) {
        return std::unexpected(CoordinatorError::ResultChunkFailed);
    }
    const SessionResultSyncPolicy session_policy{
        session.session_id,
        session.result_sync_mode,
        session.session_policy_version,
    };

    const std::string rkey = ReassemblerKey(node_id, chunk.transfer_id);
    auto rit = reassemblers_.find(rkey);
    if (rit == reassemblers_.end()) {
        auto created = ChunkReassembler::Create(
            chunk.identity, std::string(policy_version), session.session_policy_version);
        if (!created) {
            return std::unexpected(CoordinatorError::ResultChunkFailed);
        }
        rit = reassemblers_.emplace(rkey, std::move(*created)).first;
    }

    if (auto accepted = rit->second.AcceptChunk(chunk, *node_policy, session_policy); !accepted) {
        if (accepted.error() == ResultChunkError::FullSyncDisabled) {
            return std::unexpected(CoordinatorError::FullResultSyncDisabled);
        }
        return std::unexpected(CoordinatorError::ResultChunkFailed);
    }
    if (!rit->second.is_complete()) {
        return std::optional<AssembledToolResult>{std::nullopt};
    }
    auto finalized = rit->second.Finalize();
    if (!finalized) {
        return std::unexpected(CoordinatorError::ResultChunkFailed);
    }
    const std::string out_key = ResultKey(
        node_id, finalized->identity.session_id,
        finalized->identity.tool_call_id, finalized->identity.result_id);
    assembled_results_[out_key] = *finalized;
    reassemblers_.erase(rit);

    if (auto saved = SaveLocked(); !saved) {
        return std::unexpected(saved.error());
    }
    return std::optional<AssembledToolResult>{std::move(*finalized)};
}

std::optional<AssembledToolResult> ControlCoordinator::GetFullToolResult(
    std::string_view node_id,
    std::string_view session_id,
    std::string_view tool_call_id,
    std::string_view result_id) const {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = assembled_results_.find(
        ResultKey(node_id, session_id, tool_call_id, result_id));
    if (it == assembled_results_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::expected<void, CoordinatorError> ControlCoordinator::RecordPendingApproval(
    std::string_view node_id,
    const ApprovalDecisionMaterial& material,
    std::int64_t now_ms) {
    if (!IsValidCoordId(node_id) || !IsValidCoordId(material.request_id) ||
        !IsValidCoordId(material.session_id) || !IsValidCoordId(material.tool_name) ||
        !IsValidCoordId(material.policy_version) || !IsLowerHex64(material.arguments_sha256) ||
        material.expires_at_ms <= 0) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    if (material.requires_local_fallback && !material.summary_fields.empty()) {
        return std::unexpected(CoordinatorError::InvalidPayload);
    }
    std::lock_guard<std::mutex> lock(*mutex_);
    if (!nodes_.contains(node_id)) {
        return std::unexpected(CoordinatorError::NodeNotFound);
    }
    const std::string key = ApprovalKey(node_id, material.request_id);
    if (const auto it = approvals_.find(key); it != approvals_.end()) {
        if (it->second.material.session_id == material.session_id &&
            it->second.material.arguments_sha256 == material.arguments_sha256 &&
            it->second.material.policy_version == material.policy_version) {
            return {};
        }
        return std::unexpected(CoordinatorError::CommandConflict);
    }
    PendingApprovalEntry entry;
    entry.node_id = std::string(node_id);
    entry.material = material;
    entry.recorded_at_ms = now_ms;
    approvals_.emplace(key, std::move(entry));
    return SaveLocked();
}

std::vector<PendingApprovalEntry> ControlCoordinator::ListPendingApprovals(
    std::string_view node_id_filter) const {
    std::lock_guard<std::mutex> lock(*mutex_);
    std::vector<PendingApprovalEntry> out;
    for (const auto& [k, entry] : approvals_) {
        (void)k;
        if (entry.decision.has_value()) {
            continue;
        }
        if (!node_id_filter.empty() && entry.node_id != node_id_filter) {
            continue;
        }
        out.push_back(entry);
    }
    return out;
}

std::optional<PendingApprovalEntry> ControlCoordinator::GetApproval(
    std::string_view node_id,
    std::string_view request_id) const {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = approvals_.find(ApprovalKey(node_id, request_id));
    if (it == approvals_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<NodeRecord> ControlCoordinator::ListNodes() const {
    std::lock_guard<std::mutex> lock(*mutex_);
    std::vector<NodeRecord> out;
    out.reserve(nodes_.size());
    for (const auto& [k, node] : nodes_) {
        (void)k;
        out.push_back(node);
    }
    return out;
}

std::optional<NodeRecord> ControlCoordinator::GetNode(std::string_view node_id) const {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = nodes_.find(node_id);
    if (it == nodes_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<SessionBinding> ControlCoordinator::ListSessions(
    std::string_view node_id_filter) const {
    std::lock_guard<std::mutex> lock(*mutex_);
    std::vector<SessionBinding> out;
    for (const auto& [k, session] : sessions_) {
        (void)k;
        if (!node_id_filter.empty() && session.node_id != node_id_filter) {
            continue;
        }
        out.push_back(session);
    }
    return out;
}

std::optional<SessionBinding> ControlCoordinator::GetSession(
    std::string_view node_id,
    std::string_view session_id) const {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = sessions_.find(SessionKey(node_id, session_id));
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<QueuedCommandRecord> ControlCoordinator::GetCommand(
    std::string_view command_id) const {
    std::lock_guard<std::mutex> lock(*mutex_);
    const auto it = commands_.find(command_id);
    if (it == commands_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::expected<void, CoordinatorError> ControlCoordinator::Save() const {
    std::lock_guard<std::mutex> lock(*mutex_);
    return SaveLocked();
}

std::expected<void, CoordinatorError> ControlCoordinator::SaveLocked() const {
    if (config_.state_dir.empty()) {
        return {};
    }
    const auto dir = platform::Utf8ToPath(config_.state_dir);
    std::error_code ec;
    const auto dir_status = std::filesystem::symlink_status(dir, ec);
    if (!ec && std::filesystem::exists(dir_status)) {
        if (!platform::RejectReparsePoint(dir)) {
            return std::unexpected(CoordinatorError::IoFailed);
        }
    }
    if (!platform::CreateSecureDirectory(dir)) {
        return std::unexpected(CoordinatorError::IoFailed);
    }
    const auto state_path = dir / platform::Utf8ToPath(std::string(kControlStateFileName));
    const auto file_status = std::filesystem::symlink_status(state_path, ec);
    if (!ec && std::filesystem::exists(file_status)) {
        if (!platform::RejectReparsePoint(state_path)) {
            return std::unexpected(CoordinatorError::IoFailed);
        }
    }

    nlohmann::json tokens_arr = nlohmann::json::array();
    for (const auto& [k, t] : tokens_) {
        (void)k;
        tokens_arr.push_back({
            {"tokenId", t.token_id},
            {"tokenFingerprint", t.token_fingerprint},
            {"createdAtMs", t.created_at_ms},
            {"expiresAtMs", t.expires_at_ms},
            {"maxUses", t.max_uses},
            {"usesCount", t.uses_count},
            {"revoked", t.revoked},
        });
    }

    nlohmann::json nodes_arr = nlohmann::json::array();
    for (const auto& [k, n] : nodes_) {
        (void)k;
        nodes_arr.push_back({
            {"controllerId", n.identity.controller_id},
            {"nodeId", n.identity.node_id},
            {"credentialFingerprint", n.identity.credential_fingerprint},
            {"nodeLabel", n.node_label},
            {"allowedProjects", n.allowed_projects},
            {"workerConcurrencyLimit", n.worker_concurrency_limit},
            {"os", n.os},
            {"arch", n.arch},
            {"programVersion", n.program_version},
            {"bootId", n.boot_id},
            {"connectionId", n.connection_id},
            {"connectionEpoch", n.connection_epoch},
            {"readiness", NodeReadinessToJson(n.readiness)},
            {"lastContactMs", n.last_contact_ms},
            {"activeConnected", n.active_connected},
            {"allowFullToolResults", n.allow_full_tool_results},
            {"policyVersion", n.policy_version},
        });
    }

    nlohmann::json sessions_arr = nlohmann::json::array();
    for (const auto& [k, s] : sessions_) {
        (void)k;
        sessions_arr.push_back({
            {"nodeId", s.node_id},
            {"projectId", s.project_id},
            {"projectPath", s.project_path},
            {"sessionId", s.session_id},
            {"resultSyncMode", std::string(ResultSyncModeName(s.result_sync_mode))},
            {"policyVersion", s.policy_version},
            {"sessionPolicyVersion", s.session_policy_version},
            {"status", s.status},
            {"createdAtMs", s.created_at_ms},
            {"updatedAtMs", s.updated_at_ms},
        });
    }

    nlohmann::json commands_arr = nlohmann::json::array();
    for (const auto& cmd_id : command_order_) {
        if (const auto it = commands_.find(cmd_id); it != commands_.end()) {
            commands_arr.push_back(it->second.ToJson());
        }
    }

    nlohmann::json streams_arr = nlohmann::json::array();
    for (const auto& [k, st] : ui_streams_) {
        (void)k;
        nlohmann::json recs = nlohmann::json::array();
        for (const auto& [seq, rec] : st.records) {
            (void)seq;
            recs.push_back(rec.ToJson());
        }
        streams_arr.push_back({
            {"nodeId", st.node_id},
            {"sessionId", st.session_id},
            {"uiStreamId", st.ui_stream_id},
            {"retainedFromUiSeq", st.retained_from_ui_seq},
            {"ackedUiSeq", st.acked_ui_seq},
            {"records", std::move(recs)},
        });
    }

    nlohmann::json results_arr = nlohmann::json::array();
    for (const auto& [k, res] : assembled_results_) {
        (void)k;
        results_arr.push_back({
            {"nodeKey", k},
            {"result", AssembledResultToJson(res)},
        });
    }

    nlohmann::json approvals_arr = nlohmann::json::array();
    for (const auto& [k, ap] : approvals_) {
        (void)k;
        nlohmann::json obj{
            {"nodeId", ap.node_id},
            {"material", ap.material.ToJson()},
            {"recordedAtMs", ap.recorded_at_ms},
            {"decision", ap.decision.has_value()
                             ? ApprovalReplyToJson(*ap.decision)
                             : nlohmann::json(nullptr)},
        };
        approvals_arr.push_back(std::move(obj));
    }

    const nlohmann::json root{
        {"schema", std::string(kControlStateSchema)},
        {"controllerId", controller_id_},
        {"nextConnSeq", next_conn_seq_},
        {"nextTokenSeq", next_token_seq_},
        {"nextCmdSeq", next_cmd_seq_},
        {"tokens", std::move(tokens_arr)},
        {"nodes", std::move(nodes_arr)},
        {"sessions", std::move(sessions_arr)},
        {"commands", std::move(commands_arr)},
        {"uiStreams", std::move(streams_arr)},
        {"assembledResults", std::move(results_arr)},
        {"approvals", std::move(approvals_arr)},
    };
    auto dumped = trajectory::CanonicalJsonDump(root);
    if (!dumped || dumped->size() > kMaxControlStateBytes) {
        return std::unexpected(CoordinatorError::IoFailed);
    }
    auto written = platform::AtomicWriteFile(
        state_path, *dumped, platform::WriteDurability::ProcessCrashDurability);
    if (!written) {
        return std::unexpected(CoordinatorError::IoFailed);
    }
    return {};
}

std::expected<void, CoordinatorError> ControlCoordinator::LoadLocked() {
    const auto dir = platform::Utf8ToPath(config_.state_dir);
    if (!platform::RejectReparsePoint(dir)) {
        return std::unexpected(CoordinatorError::IoFailed);
    }
    const auto state_path = dir / platform::Utf8ToPath(std::string(kControlStateFileName));
    if (!platform::RejectReparsePoint(state_path)) {
        return std::unexpected(CoordinatorError::IoFailed);
    }
    auto bytes = platform::ReadBoundedRegularFile(
        platform::FileIoPath(state_path), kMaxControlStateBytes);
    if (!bytes) {
        return std::unexpected(CoordinatorError::IoFailed);
    }
    if (HasNul(*bytes) || !platform::IsValidUtf8(*bytes)) {
        return std::unexpected(CoordinatorError::CorruptState);
    }
    const auto root = nlohmann::json::parse(*bytes, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        !root.contains("schema") || !root["schema"].is_string() ||
        root["schema"].get_ref<const std::string&>() != kControlStateSchema ||
        !root.contains("controllerId") || !root["controllerId"].is_string()) {
        return std::unexpected(CoordinatorError::CorruptState);
    }
    controller_id_ = root["controllerId"].get<std::string>();
    if (!IsValidCoordId(controller_id_, 128) || controller_id_ == kPendingControllerId) {
        return std::unexpected(CoordinatorError::CorruptState);
    }
    next_conn_seq_ = root.value("nextConnSeq", std::uint64_t{0});
    next_token_seq_ = root.value("nextTokenSeq", std::uint64_t{0});
    next_cmd_seq_ = root.value("nextCmdSeq", std::uint64_t{0});

    if (root.contains("tokens") && root["tokens"].is_array()) {
        for (const auto& j : root["tokens"]) {
            if (!j.is_object() || !j.contains("tokenId") || !j.contains("tokenFingerprint") ||
                !j["tokenId"].is_string() || !j["tokenFingerprint"].is_string()) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            EnrollmentTokenRecord t;
            t.token_id = j["tokenId"].get<std::string>();
            t.token_fingerprint = j["tokenFingerprint"].get<std::string>();
            if (!IsLowerHex64(t.token_fingerprint)) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            t.created_at_ms = j.value("createdAtMs", std::int64_t{0});
            t.expires_at_ms = j.value("expiresAtMs", std::int64_t{0});
            t.max_uses = j.value("maxUses", std::uint32_t{1});
            t.uses_count = j.value("usesCount", std::uint32_t{0});
            t.revoked = j.value("revoked", false);
            tokens_[t.token_id] = std::move(t);
        }
    }

    if (root.contains("nodes") && root["nodes"].is_array()) {
        for (const auto& j : root["nodes"]) {
            if (!j.is_object() || !j.contains("readiness")) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            auto r = ParseNodeReadinessJson(j["readiness"]);
            if (!r) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            NodeRecord n;
            n.identity.controller_id = j.value("controllerId", std::string{});
            n.identity.node_id = j.value("nodeId", std::string{});
            n.identity.credential_fingerprint = j.value("credentialFingerprint", std::string{});
            if (!ValidateNodeIdentity(n.identity)) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            n.node_label = j.value("nodeLabel", std::string{});
            if (j.contains("allowedProjects") && j["allowedProjects"].is_array()) {
                for (const auto& p : j["allowedProjects"]) {
                    if (!p.is_string()) {
                        return std::unexpected(CoordinatorError::CorruptState);
                    }
                    n.allowed_projects.push_back(p.get<std::string>());
                }
            }
            n.worker_concurrency_limit = j.value("workerConcurrencyLimit", std::uint32_t{1});
            n.os = j.value("os", std::string{});
            n.arch = j.value("arch", std::string{});
            n.program_version = j.value("programVersion", std::string{});
            n.boot_id = j.value("bootId", std::string{});
            n.connection_id = j.value("connectionId", std::string{});
            n.connection_epoch = j.value("connectionEpoch", std::uint64_t{0});
            n.readiness = std::move(*r);
            n.last_contact_ms = j.value("lastContactMs", std::int64_t{0});
            n.active_connected = j.value("activeConnected", false);
            n.allow_full_tool_results = j.value("allowFullToolResults", false);
            n.policy_version = j.value("policyVersion", std::string(kDefaultNodePolicyVersion));
            // On Control restart, active in-memory links no longer exist until reconnect.
            n.active_connected = false;
            n.readiness.online = false;
            n.readiness.accepting_work = false;
            n.readiness.state = NodeHealthState::Offline;
            n.readiness.reason_code = "controller_restarted";
            nodes_[n.identity.node_id] = std::move(n);
        }
    }

    if (root.contains("sessions") && root["sessions"].is_array()) {
        for (const auto& j : root["sessions"]) {
            if (!j.is_object()) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            const auto mode = ParseResultSyncMode(j.value("resultSyncMode", std::string{"preview"}));
            if (!mode.has_value()) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            SessionBinding s;
            s.node_id = j.value("nodeId", std::string{});
            s.project_id = j.value("projectId", std::string{});
            s.project_path = j.value("projectPath", std::string{});
            s.session_id = j.value("sessionId", std::string{});
            s.result_sync_mode = *mode;
            s.policy_version = j.value("policyVersion", std::string(kDefaultNodePolicyVersion));
            s.session_policy_version = j.value("sessionPolicyVersion", std::uint64_t{1});
            s.status = j.value("status", std::string{"opening"});
            s.created_at_ms = j.value("createdAtMs", std::int64_t{0});
            s.updated_at_ms = j.value("updatedAtMs", std::int64_t{0});
            sessions_[SessionKey(s.node_id, s.session_id)] = std::move(s);
        }
    }

    if (root.contains("commands") && root["commands"].is_array()) {
        for (const auto& j : root["commands"]) {
            auto cmd = QueuedCommandRecord::FromJson(j);
            if (!cmd) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            command_order_.push_back(cmd->command_id);
            commands_[cmd->command_id] = std::move(*cmd);
        }
    }

    if (root.contains("uiStreams") && root["uiStreams"].is_array()) {
        for (const auto& j : root["uiStreams"]) {
            if (!j.is_object() || !j.contains("records") || !j["records"].is_array()) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            UiStreamState st;
            st.node_id = j.value("nodeId", std::string{});
            st.session_id = j.value("sessionId", std::string{});
            st.ui_stream_id = j.value("uiStreamId", std::string{});
            st.retained_from_ui_seq = j.value("retainedFromUiSeq", std::uint64_t{1});
            st.acked_ui_seq = j.value("ackedUiSeq", std::uint64_t{0});
            for (const auto& rj : j["records"]) {
                auto rec = ParseUiStreamRecordJson(rj);
                if (!rec) {
                    return std::unexpected(CoordinatorError::CorruptState);
                }
                st.records[rec->ui_seq] = std::move(*rec);
            }
            latest_stream_by_session_[SessionKey(st.node_id, st.session_id)] = st.ui_stream_id;
            ui_streams_[StreamKey(st.node_id, st.session_id, st.ui_stream_id)] = std::move(st);
        }
    }

    if (root.contains("assembledResults") && root["assembledResults"].is_array()) {
        for (const auto& j : root["assembledResults"]) {
            if (!j.is_object() || !j.contains("nodeKey") || !j["nodeKey"].is_string() ||
                !j.contains("result")) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            auto res = ParseAssembledResultJson(j["result"]);
            if (!res) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            assembled_results_[j["nodeKey"].get<std::string>()] = std::move(*res);
        }
    }

    if (root.contains("approvals") && root["approvals"].is_array()) {
        for (const auto& j : root["approvals"]) {
            if (!j.is_object() || !j.contains("nodeId") || !j["nodeId"].is_string() ||
                !j.contains("material")) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            auto m = ParseApprovalDecisionMaterialJson(j["material"]);
            if (!m) {
                return std::unexpected(CoordinatorError::CorruptState);
            }
            PendingApprovalEntry entry;
            entry.node_id = j["nodeId"].get<std::string>();
            entry.material = std::move(*m);
            entry.recorded_at_ms = j.value("recordedAtMs", std::int64_t{0});
            if (j.contains("decision") && !j["decision"].is_null()) {
                auto rep = ParseApprovalReplyJson(j["decision"]);
                if (!rep) {
                    return std::unexpected(CoordinatorError::CorruptState);
                }
                entry.decision = std::move(*rep);
            }
            approvals_[ApprovalKey(entry.node_id, entry.material.request_id)] = std::move(entry);
        }
    }
    return {};
}

std::string ControlCoordinator::SessionKey(std::string_view node_id, std::string_view session_id) {
    return std::string(node_id) + "|" + std::string(session_id);
}

std::string ControlCoordinator::StreamKey(std::string_view node_id,
                                          std::string_view session_id,
                                          std::string_view ui_stream_id) {
    return std::string(node_id) + "|" + std::string(session_id) + "|" + std::string(ui_stream_id);
}

std::string ControlCoordinator::ApprovalKey(std::string_view node_id, std::string_view request_id) {
    return std::string(node_id) + "|" + std::string(request_id);
}

std::string ControlCoordinator::ResultKey(std::string_view node_id,
                                          std::string_view session_id,
                                          std::string_view tool_call_id,
                                          std::string_view result_id) {
    return std::string(node_id) + "|" + std::string(session_id) + "|" +
           std::string(tool_call_id) + "|" + std::string(result_id);
}

std::string ControlCoordinator::ReassemblerKey(std::string_view node_id,
                                               std::string_view transfer_id) {
    return std::string(node_id) + "|" + std::string(transfer_id);
}

}  // namespace lubancode::remote
