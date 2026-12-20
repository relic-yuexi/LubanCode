#include "remote/node_runtime.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <random>
#include <utility>

#include <nlohmann/json.hpp>

#include "platform/atomic_write.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "runtime/secret_resolver.hpp"
#include "trajectory/canonical_json.hpp"

namespace lubancode::remote {
namespace {

std::string DefaultOsName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

std::string DefaultArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
}

std::string RandomHex128() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string out;
    out.reserve(32);
    for (int i = 0; i < 4; ++i) {
        const std::uint32_t v = static_cast<std::uint32_t>(rd());
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(kHex[(v >> shift) & 0x0fU]);
        }
    }
    return out;
}

bool HasNul(std::string_view value) noexcept {
    return value.find('\0') != std::string_view::npos;
}

bool ProjectIsAllowed(const std::vector<std::string>& allowed, std::string_view project_id) {
    if (allowed.empty()) {
        return true;
    }
    return std::find(allowed.begin(), allowed.end(), project_id) != allowed.end();
}

std::string_view ModeName(ResultSyncMode mode) noexcept {
    return mode == ResultSyncMode::Full ? "full" : "preview";
}

std::optional<ResultSyncMode> ParseMode(std::string_view text) noexcept {
    if (text == "preview") return ResultSyncMode::Preview;
    if (text == "full") return ResultSyncMode::Full;
    return std::nullopt;
}

std::string SafeUiSourceId(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ':') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('_');
        }
    }
    if (out.size() > 190) {
        out = platform::Sha256Hex(raw);
    }
    return out;
}

}  // namespace

std::string_view NodeRuntimeErrorCode(NodeRuntimeError error) noexcept {
    switch (error) {
        case NodeRuntimeError::InvalidConfig: return "node_invalid_config";
        case NodeRuntimeError::AlreadyLocked: return "node_state_dir_locked";
        case NodeRuntimeError::NotRecovered: return "node_not_recovered";
        case NodeRuntimeError::NotConnected: return "node_not_connected";
        case NodeRuntimeError::ProjectNotAllowed: return "node_project_not_allowed";
        case NodeRuntimeError::FullResultSyncDisabled: return "full_result_sync_disabled";
        case NodeRuntimeError::WorkerLimitReached: return "node_worker_limit_reached";
        case NodeRuntimeError::SessionNotFound: return "node_session_not_found";
        case NodeRuntimeError::SessionAlreadyExists: return "node_session_already_exists";
        case NodeRuntimeError::StaleConnectionEpoch: return "node_stale_connection_epoch";
        case NodeRuntimeError::CommandConflict: return "node_command_conflict";
        case NodeRuntimeError::ApprovalPolicyFailed: return "node_approval_policy_failed";
        case NodeRuntimeError::ResultSyncFailed: return "node_result_sync_failed";
        case NodeRuntimeError::ResultChunkFailed: return "node_result_chunk_failed";
        case NodeRuntimeError::UiStreamFailed: return "node_ui_stream_failed";
        case NodeRuntimeError::OutboxFailed: return "node_outbox_failed";
        case NodeRuntimeError::ProtocolFailed: return "node_protocol_failed";
        case NodeRuntimeError::TransportFailed: return "node_transport_failed";
        case NodeRuntimeError::IoFailed: return "node_io_failed";
    }
    return "node_invalid_error";
}

NodeRuntime::NodeRuntime(NodeRuntimeOptions options,
                         NodeResultSyncPolicy node_policy,
                         std::unique_ptr<platform::InterProcessFileLock> instance_lock)
    : options_(std::move(options)),
      node_policy_(std::move(node_policy)),
      instance_lock_(std::move(instance_lock)) {
    if (options_.boot_id.empty()) {
        options_.boot_id = "boot-" + RandomHex128();
    }
    if (options_.os.empty()) {
        options_.os = DefaultOsName();
    }
    if (options_.arch.empty()) {
        options_.arch = DefaultArchName();
    }
    if (options_.node_id.empty()) {
        options_.node_id = "node-" + RandomHex128().substr(0, 16);
    }
    identity_.controller_id = std::string(kPendingControllerId);
    identity_.node_id = options_.node_id;
    if (!options_.auth_secret.empty()) {
        identity_.credential_fingerprint = ComputeCredentialFingerprint(options_.auth_secret);
    }
    readiness_ = NodeReadiness{
        true,
        false,
        false,
        NodeHealthState::Recovering,
        0,
        static_cast<std::uint32_t>(options_.config.worker_concurrency_limit),
        0,
        0,
        "recovering",
    };
}

std::expected<std::unique_ptr<NodeRuntime>, NodeRuntimeError> NodeRuntime::Create(
    NodeRuntimeOptions options) {
    if (options.config.state_dir.empty() ||
        options.config.worker_concurrency_limit == 0 ||
        options.result_chunk_max_bytes < kMinResultChunkBytes ||
        options.result_chunk_max_bytes > kMaxResultChunkBytes) {
        return std::unexpected(NodeRuntimeError::InvalidConfig);
    }
    auto policy = options.config.BuildResultSyncPolicy();
    if (!policy) {
        return std::unexpected(NodeRuntimeError::InvalidConfig);
    }
    const auto state_dir = platform::Utf8ToPath(options.config.state_dir);
    std::error_code ec;
    const auto dir_status = std::filesystem::symlink_status(state_dir, ec);
    if (!ec && std::filesystem::exists(dir_status)) {
        if (!platform::RejectReparsePoint(state_dir)) {
            return std::unexpected(NodeRuntimeError::IoFailed);
        }
    }
    if (!platform::CreateSecureDirectory(state_dir)) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }
    const auto lock_path = state_dir / platform::Utf8ToPath(std::string(kNodeLockFileName));
    const auto lock_status = std::filesystem::symlink_status(lock_path, ec);
    if (!ec && std::filesystem::exists(lock_status)) {
        if (!platform::RejectReparsePoint(lock_path)) {
            return std::unexpected(NodeRuntimeError::IoFailed);
        }
    }
    auto lock = std::make_unique<platform::InterProcessFileLock>(lock_path, options.lock_timeout_ms);
    if (!lock->holds()) {
        return std::unexpected(NodeRuntimeError::AlreadyLocked);
    }
    return std::unique_ptr<NodeRuntime>(
        new NodeRuntime(std::move(options), std::move(*policy), std::move(lock)));
}

std::expected<ReconciliationSummary, NodeRuntimeError> NodeRuntime::Recover(
    std::int64_t now_ms,
    const runtime::SecretRedactor& secrets) {
    const auto state_dir = platform::Utf8ToPath(options_.config.state_dir);
    const auto identity_path = state_dir / platform::Utf8ToPath(std::string(kNodeIdentityFileName));
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::symlink_status(identity_path, ec))) {
        auto loaded_id = LoadNodeIdentity(identity_path);
        if (!loaded_id) {
            return std::unexpected(NodeRuntimeError::ProtocolFailed);
        }
        identity_ = std::move(*loaded_id);
        options_.node_id = identity_.node_id;
    }

    const auto outbox_path = state_dir / platform::Utf8ToPath(std::string(kNodeOutboxFileName));
    auto outbox = PersistentOutbox::Open(outbox_path, now_ms);
    if (!outbox) {
        return std::unexpected(NodeRuntimeError::OutboxFailed);
    }
    outbox_ = std::move(*outbox);
    if (outbox_->current_epoch() > connection_epoch_) {
        connection_epoch_ = outbox_->current_epoch();
    }

    if (auto loaded_state = LoadStateLocked(secrets); !loaded_state) {
        return std::unexpected(loaded_state.error());
    }

    ReconciliationSummary summary;
    summary.previous_epoch = outbox_->current_epoch();
    summary.new_epoch = outbox_->current_epoch();
    for (const auto& rec : outbox_->ListByState(CommandState::NeedsVerification)) {
        summary.needs_verification_ids.push_back(rec.command_id);
    }
    for (const auto& rec : outbox_->ListByState(CommandState::Pending)) {
        summary.pending_ids.push_back(rec.command_id);
    }
    summary.unchanged_terminal_count =
        outbox_->ListByState(CommandState::Completed).size() +
        outbox_->ListByState(CommandState::Cancelled).size() +
        outbox_->ListByState(CommandState::Conflicted).size();

    if (options_.recovery_hook) {
        options_.recovery_hook();
    }

    recovered_ = true;
    RefreshReadiness(now_ms);
    return summary;
}

std::expected<WelcomeMessage, NodeRuntimeError> NodeRuntime::ConnectAndRegister(
    RemoteControlClient& client,
    std::int64_t now_ms) {
    if (!recovered_) {
        return std::unexpected(NodeRuntimeError::NotRecovered);
    }
    if (options_.auth_secret.empty() || now_ms <= 0) {
        return std::unexpected(NodeRuntimeError::InvalidConfig);
    }
    identity_.credential_fingerprint = ComputeCredentialFingerprint(options_.auth_secret);
    if (identity_.controller_id.empty()) {
        identity_.controller_id = std::string(kPendingControllerId);
    }
    if (identity_.node_id.empty()) {
        identity_.node_id = options_.node_id;
    }

    HelloMessage hello;
    hello.protocol_version = kControlProtocolVersion;
    hello.program_version = options_.program_version;
    hello.boot_id = options_.boot_id;
    hello.os = options_.os;
    hello.arch = options_.arch;
    hello.worker_concurrency_limit =
        static_cast<std::uint32_t>(options_.config.worker_concurrency_limit);
    hello.node_label = options_.config.node_label;
    hello.identity = identity_;
    hello.allowed_projects = options_.allowed_projects;

    auto welcome = client.Hello(hello, options_.auth_secret, now_ms);
    if (!welcome) {
        online_ = false;
        RefreshReadiness(now_ms, "connect_failed");
        return std::unexpected(NodeRuntimeError::TransportFailed);
    }
    identity_.controller_id = welcome->controller_id;
    identity_.node_id = welcome->node_id;
    identity_.credential_fingerprint = ComputeCredentialFingerprint(options_.auth_secret);

    const auto identity_path =
        platform::Utf8ToPath(options_.config.state_dir) /
        platform::Utf8ToPath(std::string(kNodeIdentityFileName));
    if (auto saved = SaveNodeIdentity(identity_path, identity_); !saved) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }

    connection_id_ = welcome->connection_id;
    connection_epoch_ = welcome->connection_epoch;
    if (outbox_.has_value() && connection_epoch_ > outbox_->current_epoch()) {
        auto rec = outbox_->BeginReconnect(connection_epoch_, now_ms);
        if (!rec) {
            return std::unexpected(NodeRuntimeError::OutboxFailed);
        }
    }
    online_ = true;
    RefreshReadiness(now_ms);
    return *welcome;
}

void NodeRuntime::Disconnect() {
    online_ = false;
    readiness_.online = false;
    readiness_.accepting_work = false;
    readiness_.state = NodeHealthState::Offline;
    readiness_.reason_code = "disconnected";
}

std::expected<void, NodeRuntimeError> NodeRuntime::SendHeartbeat(
    RemoteControlClient& client,
    std::int64_t now_ms) {
    if (!recovered_) {
        return std::unexpected(NodeRuntimeError::NotRecovered);
    }
    if (!online_ || connection_epoch_ == 0) {
        return std::unexpected(NodeRuntimeError::NotConnected);
    }
    RefreshReadiness(now_ms);
    HeartbeatPayload hb;
    hb.protocol_version = kControlProtocolVersion;
    hb.controller_id = identity_.controller_id;
    hb.node_id = identity_.node_id;
    hb.boot_id = options_.boot_id;
    hb.connection_epoch = connection_epoch_;
    hb.seq = ++heartbeat_seq_;
    hb.timestamp_ms = now_ms;
    hb.readiness = readiness_;

    auto ok = client.Heartbeat(hb, options_.auth_secret, now_ms);
    if (!ok) {
        online_ = false;
        readiness_.online = false;
        readiness_.accepting_work = false;
        readiness_.state = NodeHealthState::Offline;
        readiness_.reason_code = "heartbeat_failed";
        return std::unexpected(NodeRuntimeError::TransportFailed);
    }
    return {};
}

std::expected<ProcessCommandsSummary, NodeRuntimeError> NodeRuntime::PollAndProcessCommands(
    RemoteControlClient& client,
    std::int64_t now_ms,
    const runtime::SecretRedactor& secrets) {
    if (!recovered_) {
        return std::unexpected(NodeRuntimeError::NotRecovered);
    }
    if (!online_ || connection_epoch_ == 0) {
        return std::unexpected(NodeRuntimeError::NotConnected);
    }
    auto commands = client.PollCommands(identity_.node_id, connection_epoch_,
                                        options_.auth_secret, now_ms);
    if (!commands) {
        return std::unexpected(NodeRuntimeError::TransportFailed);
    }
    ProcessCommandsSummary summary;
    for (const auto& cmd : *commands) {
        auto receipt = ProcessSingleCommand(cmd, &client, now_ms, secrets);
        if (!receipt) {
            if (receipt.error() == NodeRuntimeError::StaleConnectionEpoch) {
                continue;
            }
            return std::unexpected(receipt.error());
        }
        if (receipt->state == CommandState::NeedsVerification) {
            summary.needs_verification_ids.push_back(receipt->command_id);
        }
        summary.receipts.push_back(std::move(*receipt));
    }
    RefreshReadiness(now_ms);
    return summary;
}

std::expected<CommandReceipt, NodeRuntimeError> NodeRuntime::ProcessSingleCommand(
    const QueuedCommandRecord& cmd,
    RemoteControlClient* client,
    std::int64_t now_ms,
    const runtime::SecretRedactor& secrets) {
    if (!recovered_ || !outbox_.has_value()) {
        return std::unexpected(NodeRuntimeError::NotRecovered);
    }
    if (cmd.node_id != identity_.node_id) {
        return std::unexpected(NodeRuntimeError::CommandConflict);
    }
    if (cmd.connection_epoch != 0 && cmd.connection_epoch < connection_epoch_) {
        return std::unexpected(NodeRuntimeError::StaleConnectionEpoch);
    }
    if (platform::Sha256Hex(cmd.payload_json) != cmd.payload_sha256) {
        return std::unexpected(NodeRuntimeError::CommandConflict);
    }
    const auto payload = nlohmann::json::parse(cmd.payload_json, nullptr, false);
    if (payload.is_discarded() || !payload.is_object()) {
        return std::unexpected(NodeRuntimeError::CommandConflict);
    }
    auto outbox_cmd = BuildOutboxCommand(
        cmd.command_id, cmd.node_id, cmd.session_id, cmd.operation_type, payload);
    if (!outbox_cmd || outbox_cmd->payload_sha256 != cmd.payload_sha256) {
        return std::unexpected(NodeRuntimeError::CommandConflict);
    }

    const std::uint64_t effective_epoch =
        connection_epoch_ > 0 ? connection_epoch_ : cmd.connection_epoch;
    auto enqueued = outbox_->Enqueue(*outbox_cmd, effective_epoch, now_ms);
    if (!enqueued) {
        if (enqueued.error() == OutboxError::StaleConnectionEpoch) {
            return std::unexpected(NodeRuntimeError::StaleConnectionEpoch);
        }
        return std::unexpected(NodeRuntimeError::OutboxFailed);
    }
    if (enqueued->state == CommandState::Conflicted) {
        if (client != nullptr) {
            (void)client->AckCommand(*enqueued, options_.auth_secret, now_ms);
        }
        return *enqueued;
    }
    if (enqueued->state == CommandState::NeedsVerification) {
        return *enqueued;
    }
    if (enqueued->deduplicated && IsTerminalCommandState(enqueued->state)) {
        if (client != nullptr) {
            (void)client->AckCommand(*enqueued, options_.auth_secret, now_ms);
        }
        return *enqueued;
    }

    auto dispatched = outbox_->MarkDispatched(cmd.command_id, effective_epoch, now_ms);
    if (!dispatched) {
        return std::unexpected(NodeRuntimeError::OutboxFailed);
    }

    CommandState terminal_state = CommandState::Completed;
    auto result_code = ExecuteCommandPayload(
        cmd, payload, client, now_ms, secrets, terminal_state);
    std::string final_code = result_code ? *result_code
                                         : std::string(NodeRuntimeErrorCode(result_code.error()));
    if (!result_code) {
        terminal_state = CommandState::Cancelled;
    }
    auto acked = outbox_->ApplyAck(cmd.command_id, terminal_state, effective_epoch,
                                   final_code, now_ms);
    if (!acked) {
        return std::unexpected(NodeRuntimeError::OutboxFailed);
    }
    RefreshReadiness(now_ms);
    if (client != nullptr) {
        (void)client->AckCommand(*acked, options_.auth_secret, now_ms);
    }
    return *acked;
}

std::expected<std::string, NodeRuntimeError> NodeRuntime::ExecuteCommandPayload(
    const QueuedCommandRecord& cmd,
    const nlohmann::json& payload,
    RemoteControlClient* client,
    std::int64_t now_ms,
    const runtime::SecretRedactor& secrets,
    CommandState& out_terminal_state) {
    out_terminal_state = CommandState::Completed;

    if (cmd.operation_type == "session.open") {
        const std::string project_id = payload.value("projectId", std::string{});
        const std::string project_path = payload.value("projectPath", std::string{});
        const std::string session_id = payload.value("sessionId", std::string{});
        const auto mode = ParseMode(payload.value("resultSyncMode", std::string{"preview"}));
        const std::string policy_ver =
            payload.value("policyVersion", std::string(options_.config.policy_version));
        const std::uint64_t session_policy_ver =
            payload.value("sessionPolicyVersion", std::uint64_t{1});

        if (project_id.empty() || project_path.empty() || session_id.empty() ||
            !mode.has_value() || session_policy_ver == 0) {
            return std::unexpected(NodeRuntimeError::InvalidConfig);
        }
        if (!ProjectIsAllowed(options_.allowed_projects, project_id)) {
            return std::unexpected(NodeRuntimeError::ProjectNotAllowed);
        }
        if (*mode == ResultSyncMode::Full && !node_policy_.allow_full_tool_results()) {
            return std::unexpected(NodeRuntimeError::FullResultSyncDisabled);
        }
        if (sessions_.contains(session_id)) {
            return std::string("ok");
        }
        if (CountActiveSessionsLocked() >= options_.config.worker_concurrency_limit) {
            return std::unexpected(NodeRuntimeError::WorkerLimitReached);
        }

        std::string resolved_path = project_path;
        if (const auto pit = options_.project_paths.find(project_id);
            pit != options_.project_paths.end()) {
            resolved_path = pit->second;
        }

        UiStreamOpenOptions ui_opts;
        ui_opts.ledger_path = UiStreamPathFor(session_id);
        ui_opts.node_id = identity_.node_id;
        ui_opts.session_id = session_id;
        ui_opts.policy_version = node_policy_.version();
        auto ledger = UiStreamLedger::Open(ui_opts, secrets);
        if (!ledger) {
            return std::unexpected(NodeRuntimeError::UiStreamFailed);
        }
        auto appended = ledger->Append(
            UiStreamAppendInput{
                SafeUiSourceId(cmd.command_id + ":open"),
                std::nullopt,
                "session_status",
                nlohmann::json{
                    {"status", "active"},
                    {"projectId", project_id},
                    {"projectPath", resolved_path},
                    {"resultSyncMode", std::string(ModeName(*mode))},
                },
            },
            secrets);
        if (!appended) {
            return std::unexpected(NodeRuntimeError::UiStreamFailed);
        }

        NodeSessionState st;
        st.session_id = session_id;
        st.project_id = project_id;
        st.project_path = resolved_path;
        st.result_sync_mode = *mode;
        st.policy_version = policy_ver;
        st.session_policy_version = session_policy_ver;
        st.status = "active";
        st.acked_ui_seq = 0;

        sessions_.emplace(session_id, std::move(st));
        ui_ledgers_.emplace(session_id, std::move(*ledger));
        if (auto saved = SaveStateLocked(); !saved) {
            return std::unexpected(saved.error());
        }
        return std::string("ok");
    }

    if (cmd.operation_type == "turn.submit") {
        const std::string session_id = payload.value("sessionId", std::string{});
        const std::string turn_id = payload.value("turnId", std::string{});
        const std::string prompt = payload.value("prompt", std::string{});
        const auto sit = sessions_.find(session_id);
        const auto lit = ui_ledgers_.find(session_id);
        if (sit == sessions_.end() || lit == ui_ledgers_.end()) {
            return std::unexpected(NodeRuntimeError::SessionNotFound);
        }
        const NodeSessionState& session = sit->second;
        UiStreamLedger& ledger = lit->second;

        auto user_rec = ledger.Append(
            UiStreamAppendInput{
                SafeUiSourceId(cmd.command_id + ":user"),
                std::nullopt,
                "user_message",
                nlohmann::json{{"turnId", turn_id}, {"text", prompt}},
            },
            secrets);
        if (!user_rec) {
            return std::unexpected(NodeRuntimeError::UiStreamFailed);
        }

        TurnExecutionResult exec_result;
        if (options_.turn_executor) {
            TurnExecutionRequest req{
                session.session_id,
                session.project_id,
                session.project_path,
                turn_id,
                cmd.command_id,
                prompt,
            };
            auto res = options_.turn_executor(req);
            if (!res) {
                return std::unexpected(NodeRuntimeError::TransportFailed);
            }
            exec_result = std::move(*res);
        } else {
            exec_result.assistant_text = "echo: " + prompt;
        }

        const SessionResultSyncPolicy preview_policy{
            session.session_id,
            ResultSyncMode::Preview,
            session.session_policy_version,
        };
        for (const auto& out : exec_result.tool_outputs) {
            const ResultSyncIdentity id{
                session.session_id,
                out.tool_call_id,
                out.result_id,
                cmd.command_id,
                turn_id,
                out.persisted_event_id,
            };
            SavedToolResultRecord rec;
            rec.identity = id;
            rec.kind = out.kind;
            rec.available = out.available;
            rec.capture_complete = out.capture_complete;
            rec.text = out.text;
            rec.original_bytes = out.original_bytes;
            if (auto saved_rec = RecordSavedResultLocked(rec); !saved_rec) {
                return std::unexpected(saved_rec.error());
            }

            SavedToolResult view;
            view.kind = out.kind;
            view.available = out.available;
            view.capture_complete = out.capture_complete;
            view.text = out.text;
            view.original_bytes = out.original_bytes;

            auto frozen = ProjectSavedToolResult(node_policy_, preview_policy, id, view, secrets);
            if (!frozen) {
                return std::unexpected(NodeRuntimeError::ResultSyncFailed);
            }
            auto json_payload = frozen->ForTransmission(node_policy_, preview_policy, secrets);
            if (!json_payload) {
                return std::unexpected(NodeRuntimeError::ResultSyncFailed);
            }
            auto preview_rec = ledger.Append(
                UiStreamAppendInput{
                    SafeUiSourceId(cmd.command_id + ":tool:" + out.tool_call_id + ":" + out.result_id),
                    std::nullopt,
                    "tool_result_preview",
                    std::move(*json_payload),
                },
                secrets);
            if (!preview_rec) {
                return std::unexpected(NodeRuntimeError::UiStreamFailed);
            }
        }

        auto asst_rec = ledger.Append(
            UiStreamAppendInput{
                SafeUiSourceId(cmd.command_id + ":asst"),
                std::nullopt,
                "assistant_message",
                nlohmann::json{{"turnId", turn_id}, {"text", exec_result.assistant_text}},
            },
            secrets);
        if (!asst_rec) {
            return std::unexpected(NodeRuntimeError::UiStreamFailed);
        }
        if (auto saved = SaveStateLocked(); !saved) {
            return std::unexpected(saved.error());
        }
        return std::string("ok");
    }

    if (cmd.operation_type == "turn.cancel") {
        const std::string session_id = payload.value("sessionId", std::string{});
        const std::string turn_id = payload.value("turnId", std::string{});
        const auto lit = ui_ledgers_.find(session_id);
        if (lit == ui_ledgers_.end()) {
            return std::unexpected(NodeRuntimeError::SessionNotFound);
        }
        if (options_.cancel_executor) {
            auto cancelled = options_.cancel_executor(session_id, turn_id);
            if (!cancelled) {
                return std::unexpected(NodeRuntimeError::TransportFailed);
            }
        }
        (void)lit->second.Append(
            UiStreamAppendInput{
                SafeUiSourceId(cmd.command_id + ":cancel"),
                std::nullopt,
                "session_status",
                nlohmann::json{{"status", "cancelled"}, {"turnId", turn_id}},
            },
            secrets);
        out_terminal_state = CommandState::Cancelled;
        return std::string("cancelled");
    }

    if (cmd.operation_type == "approval.decision") {
        auto reply = ParseApprovalReplyJson(payload);
        if (!reply) {
            return std::unexpected(NodeRuntimeError::ApprovalPolicyFailed);
        }
        const auto ait = approvals_.find(reply->request_id);
        if (ait == approvals_.end()) {
            return std::unexpected(NodeRuntimeError::ApprovalPolicyFailed);
        }
        if (auto verified = VerifyApprovalReply(ait->second.material, *reply, now_ms); !verified) {
            out_terminal_state = CommandState::Cancelled;
            return std::string(ApprovalPolicyErrorCode(verified.error()));
        }
        ait->second.resolved = true;
        ait->second.reply = *reply;
        if (const auto lit = ui_ledgers_.find(reply->session_id); lit != ui_ledgers_.end()) {
            (void)lit->second.Append(
                UiStreamAppendInput{
                    SafeUiSourceId(cmd.command_id + ":decision"),
                    std::nullopt,
                    "approval_decision",
                    nlohmann::json{
                        {"requestId", reply->request_id},
                        {"sessionId", reply->session_id},
                        {"argumentsSha256", reply->arguments_sha256},
                        {"policyVersion", reply->policy_version},
                        {"decision", reply->decision},
                        {"decidedBy", reply->decided_by},
                    },
                },
                secrets);
        }
        if (auto saved = SaveStateLocked(); !saved) {
            return std::unexpected(saved.error());
        }
        return std::string("ok");
    }

    if (cmd.operation_type == "result.read_full") {
        const std::string session_id = payload.value("sessionId", std::string{});
        const std::string tool_call_id = payload.value("toolCallId", std::string{});
        const std::string result_id = payload.value("resultId", std::string{});
        const auto sit = sessions_.find(session_id);
        if (sit == sessions_.end()) {
            return std::unexpected(NodeRuntimeError::SessionNotFound);
        }
        const NodeSessionState& session = sit->second;
        if (!node_policy_.allow_full_tool_results() ||
            session.result_sync_mode != ResultSyncMode::Full) {
            return std::unexpected(NodeRuntimeError::FullResultSyncDisabled);
        }
        const auto rit = saved_results_.find(SavedResultKey(session_id, tool_call_id, result_id));
        if (rit == saved_results_.end()) {
            return std::unexpected(NodeRuntimeError::ResultChunkFailed);
        }
        const SessionResultSyncPolicy session_policy{
            session.session_id,
            session.result_sync_mode,
            session.session_policy_version,
        };
        SavedToolResult view;
        view.kind = rit->second.kind;
        view.available = rit->second.available;
        view.capture_complete = rit->second.capture_complete;
        view.text = rit->second.text;
        view.original_bytes = rit->second.original_bytes;

        ResultChunkOptions chunk_opts;
        chunk_opts.chunk_max_bytes = options_.result_chunk_max_bytes;
        auto reader = ChunkReader::Create(
            node_policy_, session_policy, rit->second.identity, view, secrets, chunk_opts);
        if (!reader) {
            if (reader.error() == ResultChunkError::FullSyncDisabled) {
                return std::unexpected(NodeRuntimeError::FullResultSyncDisabled);
            }
            return std::unexpected(NodeRuntimeError::ResultChunkFailed);
        }
        if (client == nullptr) {
            return std::unexpected(NodeRuntimeError::NotConnected);
        }
        while (reader->has_next()) {
            auto chunk = reader->NextChunk(node_policy_, session_policy, secrets);
            if (!chunk) {
                return std::unexpected(NodeRuntimeError::ResultChunkFailed);
            }
            auto pushed = client->PushResultChunk(
                identity_.node_id, *chunk,
                node_policy_.allow_full_tool_results(),
                node_policy_.version(),
                options_.auth_secret, now_ms);
            if (!pushed) {
                return std::unexpected(NodeRuntimeError::TransportFailed);
            }
        }
        return std::string("ok");
    }

    return std::unexpected(NodeRuntimeError::InvalidConfig);
}

std::expected<ApprovalDecisionMaterial, NodeRuntimeError> NodeRuntime::SubmitApprovalMaterial(
    RemoteControlClient& client,
    const ApprovalMaterialPolicy& policy,
    const ApprovalRequestInput& input,
    const runtime::SecretRedactor& secrets,
    std::int64_t now_ms) {
    if (!recovered_) {
        return std::unexpected(NodeRuntimeError::NotRecovered);
    }
    auto material = ExtractApprovalDecisionMaterial(policy, input, secrets);
    if (!material) {
        return std::unexpected(NodeRuntimeError::ApprovalPolicyFailed);
    }
    approvals_[material->request_id] = LocalApprovalRecord{*material, false, std::nullopt};
    if (const auto lit = ui_ledgers_.find(material->session_id); lit != ui_ledgers_.end()) {
        auto appended = lit->second.Append(
            UiStreamAppendInput{
                SafeUiSourceId(material->request_id + ":req"),
                std::nullopt,
                "approval_request",
                material->ToJson(),
            },
            secrets);
        if (!appended) {
            return std::unexpected(NodeRuntimeError::UiStreamFailed);
        }
    }
    if (auto saved = SaveStateLocked(); !saved) {
        return std::unexpected(saved.error());
    }
    if (auto pushed = client.PushApprovalMaterial(
            identity_.node_id, *material, options_.auth_secret, now_ms);
        !pushed) {
        return std::unexpected(NodeRuntimeError::TransportFailed);
    }
    return *material;
}

std::expected<std::size_t, NodeRuntimeError> NodeRuntime::FlushUiStreams(
    RemoteControlClient& client,
    std::int64_t now_ms) {
    if (!recovered_) {
        return std::unexpected(NodeRuntimeError::NotRecovered);
    }
    if (!online_) {
        return std::unexpected(NodeRuntimeError::NotConnected);
    }
    std::size_t total_pushed = 0;
    for (auto& [session_id, session] : sessions_) {
        const auto lit = ui_ledgers_.find(session_id);
        if (lit == ui_ledgers_.end()) {
            continue;
        }
        UiStreamLedger& ledger = lit->second;
        while (ledger.last_ui_seq() > session.acked_ui_seq) {
            const UiStreamPage page =
                ledger.ListAfter(session.acked_ui_seq, kDefaultUiStreamPageLimit);
            if (page.records.empty()) {
                break;
            }
            // Group contiguous records sharing the same ui_stream_id generation.
            std::size_t idx = 0;
            while (idx < page.records.size()) {
                const std::string& stream_id = page.records[idx].ui_stream_id;
                std::vector<UiStreamRecord> batch;
                while (idx < page.records.size() &&
                       page.records[idx].ui_stream_id == stream_id) {
                    batch.push_back(page.records[idx]);
                    ++idx;
                }
                auto ack = client.PushUiStream(
                    identity_.node_id, session_id, stream_id, batch,
                    options_.auth_secret, now_ms);
                if (!ack) {
                    return std::unexpected(NodeRuntimeError::TransportFailed);
                }
                const std::uint64_t batch_end = batch.back().ui_seq;
                const std::uint64_t next_acked = std::max(ack->acked_ui_seq, session.acked_ui_seq);
                if (next_acked > session.acked_ui_seq) {
                    total_pushed += static_cast<std::size_t>(
                        std::min<std::uint64_t>(next_acked, batch_end) - session.acked_ui_seq);
                    session.acked_ui_seq = next_acked;
                }
                if (auto saved = SaveStateLocked(); !saved) {
                    return std::unexpected(saved.error());
                }
            }
            if (!page.has_more) {
                break;
            }
        }
    }
    return total_pushed;
}

std::expected<void, NodeRuntimeError> NodeRuntime::CloseSession(
    std::string_view session_id,
    std::int64_t now_ms,
    const runtime::SecretRedactor& secrets) {
    const auto sit = sessions_.find(session_id);
    if (sit == sessions_.end()) {
        return std::unexpected(NodeRuntimeError::SessionNotFound);
    }
    sit->second.status = "closed";
    if (const auto lit = ui_ledgers_.find(session_id); lit != ui_ledgers_.end()) {
        (void)lit->second.Append(
            UiStreamAppendInput{
                SafeUiSourceId(std::string(session_id) + ":closed"),
                std::nullopt,
                "session_status",
                nlohmann::json{{"status", "closed"}},
            },
            secrets);
    }
    RefreshReadiness(now_ms);
    return SaveStateLocked();
}

std::expected<UiStreamPage, NodeRuntimeError> NodeRuntime::ReadLocalUiStream(
    std::string_view session_id,
    std::uint64_t after_ui_seq,
    std::size_t max_records) const {
    const auto lit = ui_ledgers_.find(session_id);
    if (lit == ui_ledgers_.end()) {
        return std::unexpected(NodeRuntimeError::SessionNotFound);
    }
    return lit->second.ListAfter(after_ui_seq, max_records);
}

std::size_t NodeRuntime::active_session_count() const {
    return CountActiveSessionsLocked();
}

std::optional<NodeSessionState> NodeRuntime::GetSession(std::string_view session_id) const {
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<CommandReceipt> NodeRuntime::ListOutboxByState(CommandState state) const {
    if (!outbox_.has_value()) {
        return {};
    }
    return outbox_->ListByState(state);
}

std::optional<CommandReceipt> NodeRuntime::GetOutboxCommand(std::string_view command_id) const {
    if (!outbox_.has_value()) {
        return std::nullopt;
    }
    return outbox_->Get(command_id);
}

std::optional<ApprovalReply> NodeRuntime::GetApprovalDecision(std::string_view request_id) const {
    const auto it = approvals_.find(request_id);
    if (it == approvals_.end()) {
        return std::nullopt;
    }
    return it->second.reply;
}

void NodeRuntime::RefreshReadiness(std::int64_t now_ms, std::string_view reason_override) {
    const auto active = static_cast<std::uint32_t>(CountActiveSessionsLocked());
    const auto limit = static_cast<std::uint32_t>(options_.config.worker_concurrency_limit);
    const std::uint32_t experiments = options_.active_experiments_provider
                                          ? options_.active_experiments_provider()
                                          : 0;
    readiness_.alive = true;
    readiness_.online = online_;
    readiness_.active_workers = active;
    readiness_.worker_concurrency_limit = limit;
    readiness_.active_experiments = experiments;
    if (now_ms > 0) {
        readiness_.last_contact_ms = static_cast<std::uint64_t>(now_ms);
    }
    if (!recovered_) {
        readiness_.state = NodeHealthState::Recovering;
        readiness_.accepting_work = false;
        readiness_.reason_code = reason_override.empty() ? "recovering" : std::string(reason_override);
        return;
    }
    if (!outbox_.has_value() || !outbox_->healthy()) {
        readiness_.state = NodeHealthState::Degraded;
        readiness_.accepting_work = false;
        readiness_.reason_code =
            reason_override.empty() ? "outbox_unhealthy" : std::string(reason_override);
        return;
    }
    if (active >= limit) {
        readiness_.state = NodeHealthState::Busy;
        readiness_.accepting_work = false;
        readiness_.reason_code =
            reason_override.empty() ? "worker_limit_reached" : std::string(reason_override);
        return;
    }
    readiness_.state = NodeHealthState::Healthy;
    readiness_.accepting_work = online_;
    readiness_.reason_code =
        reason_override.empty() ? (online_ ? "ok" : "awaiting_connection")
                                : std::string(reason_override);
}

std::expected<void, NodeRuntimeError> NodeRuntime::SaveStateLocked() const {
    const auto state_dir = platform::Utf8ToPath(options_.config.state_dir);
    const auto state_path = state_dir / platform::Utf8ToPath(std::string(kNodeStateFileName));
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::symlink_status(state_path, ec))) {
        if (!platform::RejectReparsePoint(state_path)) {
            return std::unexpected(NodeRuntimeError::IoFailed);
        }
    }

    nlohmann::json sessions_arr = nlohmann::json::array();
    for (const auto& [k, s] : sessions_) {
        (void)k;
        sessions_arr.push_back({
            {"sessionId", s.session_id},
            {"projectId", s.project_id},
            {"projectPath", s.project_path},
            {"resultSyncMode", std::string(ModeName(s.result_sync_mode))},
            {"policyVersion", s.policy_version},
            {"sessionPolicyVersion", s.session_policy_version},
            {"status", s.status},
            {"ackedUiSeq", s.acked_ui_seq},
        });
    }

    nlohmann::json approvals_arr = nlohmann::json::array();
    for (const auto& [k, a] : approvals_) {
        (void)k;
        nlohmann::json entry{
            {"material", a.material.ToJson()},
            {"resolved", a.resolved},
        };
        if (a.reply.has_value()) {
            entry["reply"] = ApprovalReplyToJson(*a.reply);
        }
        approvals_arr.push_back(std::move(entry));
    }

    nlohmann::json results_arr = nlohmann::json::array();
    for (const auto& rkey : saved_result_order_) {
        const auto it = saved_results_.find(rkey);
        if (it == saved_results_.end()) {
            continue;
        }
        const auto& r = it->second;
        results_arr.push_back({
            {"sessionId", r.identity.session_id},
            {"toolCallId", r.identity.tool_call_id},
            {"resultId", r.identity.result_id},
            {"operationId", r.identity.operation_id},
            {"turnId", r.identity.turn_id},
            {"persistedEventId", r.identity.persisted_event_id},
            {"kind", r.kind == ResultContentKind::Text ? "text" : "binary"},
            {"available", r.available},
            {"captureComplete", r.capture_complete},
            {"text", r.text},
            {"originalBytes", r.original_bytes.has_value()
                                  ? nlohmann::json(*r.original_bytes)
                                  : nlohmann::json(nullptr)},
        });
    }

    const nlohmann::json root{
        {"schema", std::string(kNodeStateSchema)},
        {"sessions", std::move(sessions_arr)},
        {"approvals", std::move(approvals_arr)},
        {"savedResults", std::move(results_arr)},
    };
    auto dumped = trajectory::CanonicalJsonDump(root);
    if (!dumped || dumped->size() > kMaxNodeStateBytes) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }
    auto written = platform::AtomicWriteFile(
        state_path, *dumped, platform::WriteDurability::ProcessCrashDurability);
    if (!written) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }
    return {};
}

std::expected<void, NodeRuntimeError> NodeRuntime::LoadStateLocked(
    const runtime::SecretRedactor& secrets) {
    const auto state_path =
        platform::Utf8ToPath(options_.config.state_dir) /
        platform::Utf8ToPath(std::string(kNodeStateFileName));
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::symlink_status(state_path, ec))) {
        return {};
    }
    if (!platform::RejectReparsePoint(state_path)) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }
    auto bytes = platform::ReadBoundedRegularFile(
        platform::FileIoPath(state_path), kMaxNodeStateBytes);
    if (!bytes) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }
    if (HasNul(*bytes) || !platform::IsValidUtf8(*bytes)) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }
    const auto root = nlohmann::json::parse(*bytes, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        root.value("schema", std::string{}) != kNodeStateSchema) {
        return std::unexpected(NodeRuntimeError::IoFailed);
    }

    if (root.contains("sessions") && root["sessions"].is_array()) {
        for (const auto& j : root["sessions"]) {
            if (!j.is_object()) {
                return std::unexpected(NodeRuntimeError::IoFailed);
            }
            const auto mode = ParseMode(j.value("resultSyncMode", std::string{"preview"}));
            if (!mode.has_value()) {
                return std::unexpected(NodeRuntimeError::IoFailed);
            }
            NodeSessionState st;
            st.session_id = j.value("sessionId", std::string{});
            st.project_id = j.value("projectId", std::string{});
            st.project_path = j.value("projectPath", std::string{});
            st.result_sync_mode = *mode;
            st.policy_version = j.value("policyVersion", std::string(kDefaultNodePolicyVersion));
            st.session_policy_version = j.value("sessionPolicyVersion", std::uint64_t{1});
            st.status = j.value("status", std::string{"active"});
            st.acked_ui_seq = j.value("ackedUiSeq", std::uint64_t{0});

            UiStreamOpenOptions ui_opts;
            ui_opts.ledger_path = UiStreamPathFor(st.session_id);
            ui_opts.node_id = identity_.node_id;
            ui_opts.session_id = st.session_id;
            ui_opts.policy_version = node_policy_.version();
            auto ledger = UiStreamLedger::Open(ui_opts, secrets);
            if (!ledger) {
                return std::unexpected(NodeRuntimeError::UiStreamFailed);
            }
            ui_ledgers_.emplace(st.session_id, std::move(*ledger));
            sessions_.emplace(st.session_id, std::move(st));
        }
    }

    if (root.contains("approvals") && root["approvals"].is_array()) {
        for (const auto& j : root["approvals"]) {
            if (!j.is_object() || !j.contains("material")) {
                return std::unexpected(NodeRuntimeError::IoFailed);
            }
            auto m = ParseApprovalDecisionMaterialJson(j["material"]);
            if (!m) {
                return std::unexpected(NodeRuntimeError::ApprovalPolicyFailed);
            }
            std::optional<ApprovalReply> reply;
            if (j.contains("reply") && !j["reply"].is_null()) {
                auto parsed_reply = ParseApprovalReplyJson(j["reply"]);
                if (!parsed_reply) {
                    return std::unexpected(NodeRuntimeError::ApprovalPolicyFailed);
                }
                reply = std::move(*parsed_reply);
            }
            approvals_[m->request_id] = LocalApprovalRecord{
                std::move(*m), j.value("resolved", false), std::move(reply)};
        }
    }

    if (root.contains("savedResults") && root["savedResults"].is_array()) {
        for (const auto& j : root["savedResults"]) {
            if (!j.is_object()) {
                return std::unexpected(NodeRuntimeError::IoFailed);
            }
            SavedToolResultRecord rec;
            rec.identity.session_id = j.value("sessionId", std::string{});
            rec.identity.tool_call_id = j.value("toolCallId", std::string{});
            rec.identity.result_id = j.value("resultId", std::string{});
            rec.identity.operation_id = j.value("operationId", std::string{});
            rec.identity.turn_id = j.value("turnId", std::string{});
            rec.identity.persisted_event_id = j.value("persistedEventId", std::string{});
            rec.kind = j.value("kind", std::string{"text"}) == "binary"
                           ? ResultContentKind::Binary
                           : ResultContentKind::Text;
            rec.available = j.value("available", true);
            rec.capture_complete = j.value("captureComplete", true);
            rec.text = j.value("text", std::string{});
            if (j.contains("originalBytes") && j["originalBytes"].is_number_unsigned()) {
                rec.original_bytes = j["originalBytes"].get<std::uint64_t>();
            }
            const std::string rkey = SavedResultKey(
                rec.identity.session_id, rec.identity.tool_call_id, rec.identity.result_id);
            saved_results_[rkey] = std::move(rec);
            saved_result_order_.push_back(rkey);
        }
    }
    return {};
}

std::filesystem::path NodeRuntime::UiStreamPathFor(std::string_view session_id) const {
    const std::string file_name = platform::Sha256Hex(session_id).substr(0, 24) + ".jsonl";
    return platform::Utf8ToPath(options_.config.state_dir) /
           platform::Utf8ToPath("ui_streams") /
           platform::Utf8ToPath(file_name);
}

std::expected<void, NodeRuntimeError> NodeRuntime::RecordSavedResultLocked(
    const SavedToolResultRecord& rec) {
    const std::string key = SavedResultKey(
        rec.identity.session_id, rec.identity.tool_call_id, rec.identity.result_id);
    if (!saved_results_.contains(key)) {
        saved_result_order_.push_back(key);
    }
    saved_results_[key] = rec;
    while (saved_result_order_.size() > kMaxSavedToolResults) {
        saved_results_.erase(saved_result_order_.front());
        saved_result_order_.erase(saved_result_order_.begin());
    }
    return {};
}

std::size_t NodeRuntime::CountActiveSessionsLocked() const {
    std::size_t count = 0;
    for (const auto& [k, s] : sessions_) {
        (void)k;
        if (s.status == "active") {
            ++count;
        }
    }
    return count;
}

std::string NodeRuntime::SavedResultKey(std::string_view session_id,
                                        std::string_view tool_call_id,
                                        std::string_view result_id) {
    return std::string(session_id) + "|" + std::string(tool_call_id) + "|" + std::string(result_id);
}

}  // namespace lubancode::remote
