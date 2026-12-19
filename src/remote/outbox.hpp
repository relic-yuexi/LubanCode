// Persistent append-only command outbox, idempotent command_id ACK ledger, and
// reconnect reconciliation state machine
// (docs/architecture/remote-agent-deployment.md §5).
//
// Invariants:
//   - Reuses trajectory::JournalWriter with Durability::PowerLoss so every
//     state change is flushed and synced before in-memory state updates.
//   - Same command_id + same target/session/op/payload_sha256 returns the
//     original receipt (deduplicated = true) without re-appending.
//   - Same command_id + different target/session/op/payload_sha256 records a
//     conflict audit line and returns a receipt with CommandState::Conflicted,
//     leaving the original command's state untouched.
//   - Commands from a stale connection_epoch (< current_epoch) are rejected.
//   - On crash recovery (Open) or reconnect (BeginReconnect), any command that
//     was dispatched (or Accepted) without reaching a terminal state is marked
//     NeedsVerification and is never auto-replayed.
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

#include "trajectory/journal.hpp"

namespace lubancode::remote {

inline constexpr std::string_view kOutboxJournalSchema = "lubancore.remote.outbox.v1";
inline constexpr std::size_t kMaxOutboxPayloadBytes = 1024 * 1024;
inline constexpr std::size_t kMaxOutboxJournalBytes = 64 * 1024 * 1024;

enum class CommandState {
    Pending,
    Accepted,
    Conflicted,
    NeedsVerification,
    Completed,
    Cancelled,
};

std::string_view CommandStateName(CommandState state) noexcept;
std::optional<CommandState> ParseCommandState(std::string_view name) noexcept;
bool IsTerminalCommandState(CommandState state) noexcept;

enum class OutboxError {
    InvalidCommand,
    InvalidPayload,
    InvalidUtf8,
    ContainsNul,
    PayloadTooLarge,
    NotFound,
    Conflict,
    StaleConnectionEpoch,
    InvalidTransition,
    NeedsVerification,
    IoFailed,
    CorruptJournal,
};

std::string_view OutboxErrorCode(OutboxError error) noexcept;

struct OutboxCommand {
    std::string command_id;
    std::string target_node_id;
    std::string session_id;
    std::string op_type;
    std::string payload_sha256;  // lowercase 64-char SHA-256 hex of payload_json
    std::string payload_json;    // canonical JSON string (validated UTF-8, no NUL)

    bool operator==(const OutboxCommand&) const = default;
};

// Canonicalizes payload, checks UTF-8/NUL/size bounds, and computes SHA-256.
std::expected<OutboxCommand, OutboxError> BuildOutboxCommand(
    std::string command_id, std::string target_node_id, std::string session_id,
    std::string op_type, const nlohmann::json& payload);

struct CommandReceipt {
    std::string command_id;
    std::string target_node_id;
    std::string session_id;
    std::string op_type;
    std::string payload_sha256;
    CommandState state = CommandState::Pending;
    std::uint64_t connection_epoch = 0;
    std::uint64_t seq = 0;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    bool dispatched = false;
    bool deduplicated = false;
    std::string result_code;

    bool operator==(const CommandReceipt&) const = default;
};

struct ReconciliationSummary {
    std::uint64_t previous_epoch = 0;
    std::uint64_t new_epoch = 0;
    std::vector<std::string> needs_verification_ids;
    std::vector<std::string> pending_ids;
    std::size_t unchanged_terminal_count = 0;
};

class PersistentOutbox {
public:
    PersistentOutbox(const PersistentOutbox&) = delete;
    PersistentOutbox& operator=(const PersistentOutbox&) = delete;
    PersistentOutbox(PersistentOutbox&&) noexcept = default;
    PersistentOutbox& operator=(PersistentOutbox&&) noexcept = default;
    ~PersistentOutbox() = default;

    // Opens or creates an append-only JSONL outbox journal. On recovery, any
    // previously dispatched or Accepted command without a terminal state is
    // persisted as NeedsVerification before Open returns.
    static std::expected<PersistentOutbox, OutboxError> Open(
        const std::filesystem::path& journal_path, std::int64_t recovery_now_ms = 0);
    static std::expected<PersistentOutbox, OutboxError> OpenUtf8(
        const std::string& utf8_path, std::int64_t recovery_now_ms = 0);

    std::expected<CommandReceipt, OutboxError> Enqueue(const OutboxCommand& cmd,
                                                       std::uint64_t connection_epoch,
                                                       std::int64_t now_ms = 0);

    std::expected<CommandReceipt, OutboxError> MarkDispatched(std::string_view command_id,
                                                              std::uint64_t connection_epoch,
                                                              std::int64_t now_ms = 0);

    std::expected<CommandReceipt, OutboxError> ApplyAck(std::string_view command_id,
                                                        CommandState target_state,
                                                        std::uint64_t connection_epoch,
                                                        std::string_view result_code = "",
                                                        std::int64_t now_ms = 0);

    // Advances connection epoch, fencing out older connections, and marks any
    // dispatched-without-terminal commands as NeedsVerification.
    std::expected<ReconciliationSummary, OutboxError> BeginReconnect(std::uint64_t new_epoch,
                                                                     std::int64_t now_ms = 0);

    std::optional<CommandReceipt> Get(std::string_view command_id) const;
    std::vector<CommandReceipt> ListByState(CommandState state) const;
    std::uint64_t current_epoch() const noexcept { return current_epoch_; }
    std::size_t size() const noexcept { return entries_.size(); }
    std::uint64_t last_seq() const noexcept { return next_seq_ - 1; }
    bool healthy() const noexcept { return writer_.has_value() && !writer_->broken(); }

    std::expected<void, OutboxError> Close();

private:
    PersistentOutbox() = default;

    std::expected<void, OutboxError> AppendRecord(const nlohmann::json& record);

    std::filesystem::path path_;
    std::optional<trajectory::JournalWriter> writer_;
    std::map<std::string, CommandReceipt, std::less<>> entries_;
    std::uint64_t next_seq_ = 1;
    std::uint64_t current_epoch_ = 0;
};

}  // namespace lubancode::remote
