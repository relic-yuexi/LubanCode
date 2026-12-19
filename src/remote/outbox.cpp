#include "remote/outbox.hpp"

#include <algorithm>
#include <limits>
#include <set>
#include <utility>

#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "platform/wall_clock.hpp"
#include "trajectory/canonical_json.hpp"

namespace lubancode::remote {
namespace {

bool IsValidId(std::string_view value, std::size_t max_len = 128) noexcept {
    if (value.empty() || value.size() > max_len) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char raw) {
        const auto ch = static_cast<unsigned char>(raw);
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ':';
    });
}

bool IsValidResultCode(std::string_view value) noexcept {
    if (value.size() > 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char raw) {
        const auto ch = static_cast<unsigned char>(raw);
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
               ch == '_' || ch == '.' || ch == '-';
    });
}

bool IsLowerHex64(std::string_view value) noexcept {
    if (value.size() != 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

bool HasNul(std::string_view value) noexcept {
    return value.find('\0') != std::string_view::npos;
}

std::int64_t ResolveTimestamp(std::int64_t supplied_ms) noexcept {
    return supplied_ms > 0 ? supplied_ms : platform::WallClockNowMs();
}

std::expected<void, OutboxError> ValidateCommand(const OutboxCommand& cmd) {
    if (!IsValidId(cmd.command_id) || !IsValidId(cmd.target_node_id) ||
        !IsValidId(cmd.session_id) || !IsValidId(cmd.op_type, 64)) {
        return std::unexpected(OutboxError::InvalidCommand);
    }
    if (cmd.payload_json.size() > kMaxOutboxPayloadBytes) {
        return std::unexpected(OutboxError::PayloadTooLarge);
    }
    if (HasNul(cmd.payload_json)) {
        return std::unexpected(OutboxError::ContainsNul);
    }
    if (!platform::IsValidUtf8(cmd.payload_json)) {
        return std::unexpected(OutboxError::InvalidUtf8);
    }
    if (!IsLowerHex64(cmd.payload_sha256)) {
        return std::unexpected(OutboxError::InvalidPayload);
    }
    const auto parsed = nlohmann::json::parse(cmd.payload_json, nullptr, false);
    if (parsed.is_discarded()) {
        return std::unexpected(OutboxError::InvalidPayload);
    }
    if (platform::Sha256Hex(cmd.payload_json) != cmd.payload_sha256) {
        return std::unexpected(OutboxError::InvalidPayload);
    }
    return {};
}

bool SameCommandIdentity(const CommandReceipt& existing, const OutboxCommand& incoming) noexcept {
    return existing.target_node_id == incoming.target_node_id &&
           existing.session_id == incoming.session_id &&
           existing.op_type == incoming.op_type &&
           existing.payload_sha256 == incoming.payload_sha256;
}

bool IsAllowedTransition(CommandState from, CommandState to) noexcept {
    if (from == to) {
        return true;
    }
    if (IsTerminalCommandState(from)) {
        return false;
    }
    switch (from) {
        case CommandState::Pending:
            return to == CommandState::Accepted || to == CommandState::NeedsVerification ||
                   to == CommandState::Completed || to == CommandState::Cancelled;
        case CommandState::Accepted:
            return to == CommandState::NeedsVerification || to == CommandState::Completed ||
                   to == CommandState::Cancelled;
        case CommandState::NeedsVerification:
            return to == CommandState::Accepted || to == CommandState::Completed ||
                   to == CommandState::Cancelled;
        case CommandState::Conflicted:
        case CommandState::Completed:
        case CommandState::Cancelled:
            return false;
    }
    return false;
}

bool ReadUint64(const nlohmann::json& v, std::uint64_t& out) noexcept {
    if (v.is_number_unsigned()) {
        out = v.get<std::uint64_t>();
        return true;
    }
    if (v.is_number_integer()) {
        const auto s = v.get<std::int64_t>();
        if (s < 0) {
            return false;
        }
        out = static_cast<std::uint64_t>(s);
        return true;
    }
    return false;
}

bool ReadInt64(const nlohmann::json& v, std::int64_t& out) noexcept {
    if (v.is_number_integer()) {
        out = v.get<std::int64_t>();
        return true;
    }
    if (v.is_number_unsigned()) {
        const auto u = v.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        out = static_cast<std::int64_t>(u);
        return true;
    }
    return false;
}

bool ReplayJournalLine(const std::string& line, std::uint64_t expected_seq,
                       std::uint64_t& current_epoch,
                       std::map<std::string, CommandReceipt, std::less<>>& entries) {
    if (line.empty() || HasNul(line) || !platform::IsValidUtf8(line)) {
        return false;
    }
    const auto rec = nlohmann::json::parse(line, nullptr, false);
    if (!rec.is_object()) {
        return false;
    }
    if (!rec.contains("schema") || !rec["schema"].is_string() ||
        rec["schema"].get_ref<const std::string&>() != kOutboxJournalSchema ||
        !rec.contains("seq") || !rec.contains("recordType") || !rec["recordType"].is_string() ||
        !rec.contains("epoch") || !rec.contains("timestampMs")) {
        return false;
    }
    std::uint64_t seq = 0;
    std::uint64_t epoch = 0;
    std::int64_t ts = 0;
    if (!ReadUint64(rec["seq"], seq) || seq != expected_seq || !ReadUint64(rec["epoch"], epoch) ||
        !ReadInt64(rec["timestampMs"], ts)) {
        return false;
    }
    if (epoch < current_epoch) {
        return false;
    }
    const auto& type = rec["recordType"].get_ref<const std::string&>();
    if (type == "epoch") {
        if (rec.size() != 5) {
            return false;
        }
        current_epoch = epoch;
        return true;
    }
    if (type == "enqueue") {
        static const std::set<std::string_view> kKeys{
            "schema", "seq", "recordType", "epoch", "timestampMs",
            "commandId", "targetNodeId", "sessionId", "opType", "payloadSha256", "payloadJson"};
        if (rec.size() != kKeys.size()) {
            return false;
        }
        for (auto it = rec.begin(); it != rec.end(); ++it) {
            if (!kKeys.contains(it.key())) {
                return false;
            }
        }
        for (const char* k : {"commandId", "targetNodeId", "sessionId", "opType",
                              "payloadSha256", "payloadJson"}) {
            if (!rec[k].is_string()) {
                return false;
            }
        }
        OutboxCommand cmd{
            rec["commandId"].get<std::string>(),
            rec["targetNodeId"].get<std::string>(),
            rec["sessionId"].get<std::string>(),
            rec["opType"].get<std::string>(),
            rec["payloadSha256"].get<std::string>(),
            rec["payloadJson"].get<std::string>(),
        };
        if (!ValidateCommand(cmd) || entries.contains(cmd.command_id)) {
            return false;
        }
        CommandReceipt receipt;
        receipt.command_id = cmd.command_id;
        receipt.target_node_id = cmd.target_node_id;
        receipt.session_id = cmd.session_id;
        receipt.op_type = cmd.op_type;
        receipt.payload_sha256 = cmd.payload_sha256;
        receipt.state = CommandState::Pending;
        receipt.connection_epoch = epoch;
        receipt.seq = seq;
        receipt.created_at_ms = ts;
        receipt.updated_at_ms = ts;
        receipt.dispatched = false;
        entries.emplace(cmd.command_id, std::move(receipt));
        current_epoch = epoch;
        return true;
    }
    if (type == "dispatch") {
        if (rec.size() != 6 || !rec.contains("commandId") || !rec["commandId"].is_string()) {
            return false;
        }
        const auto it = entries.find(rec["commandId"].get_ref<const std::string&>());
        if (it == entries.end() || IsTerminalCommandState(it->second.state) ||
            it->second.state == CommandState::NeedsVerification) {
            return false;
        }
        it->second.dispatched = true;
        it->second.connection_epoch = epoch;
        it->second.seq = seq;
        it->second.updated_at_ms = ts;
        current_epoch = epoch;
        return true;
    }
    if (type == "transition") {
        static const std::set<std::string_view> kKeys{
            "schema", "seq", "recordType", "epoch", "timestampMs",
            "commandId", "state", "resultCode"};
        if (rec.size() != kKeys.size()) {
            return false;
        }
        for (auto it = rec.begin(); it != rec.end(); ++it) {
            if (!kKeys.contains(it.key())) {
                return false;
            }
        }
        if (!rec["commandId"].is_string() || !rec["state"].is_string() ||
            !rec["resultCode"].is_string()) {
            return false;
        }
        const auto it = entries.find(rec["commandId"].get_ref<const std::string&>());
        const auto next_state = ParseCommandState(rec["state"].get_ref<const std::string&>());
        const auto& code = rec["resultCode"].get_ref<const std::string&>();
        if (it == entries.end() || !next_state.has_value() || !IsValidResultCode(code)) {
            return false;
        }
        if (!IsAllowedTransition(it->second.state, *next_state)) {
            return false;
        }
        it->second.state = *next_state;
        it->second.connection_epoch = epoch;
        it->second.seq = seq;
        it->second.updated_at_ms = ts;
        it->second.result_code = code;
        current_epoch = epoch;
        return true;
    }
    if (type == "conflict") {
        static const std::set<std::string_view> kKeys{
            "schema", "seq", "recordType", "epoch", "timestampMs",
            "commandId", "conflictingPayloadSha256"};
        if (rec.size() != kKeys.size()) {
            return false;
        }
        for (auto it = rec.begin(); it != rec.end(); ++it) {
            if (!kKeys.contains(it.key())) {
                return false;
            }
        }
        if (!rec["commandId"].is_string() || !rec["conflictingPayloadSha256"].is_string() ||
            !IsLowerHex64(rec["conflictingPayloadSha256"].get_ref<const std::string&>())) {
            return false;
        }
        if (!entries.contains(rec["commandId"].get_ref<const std::string&>())) {
            return false;
        }
        current_epoch = epoch;
        return true;
    }
    return false;
}

}  // namespace

std::string_view CommandStateName(CommandState state) noexcept {
    switch (state) {
        case CommandState::Pending: return "pending";
        case CommandState::Accepted: return "accepted";
        case CommandState::Conflicted: return "conflicted";
        case CommandState::NeedsVerification: return "needs_verification";
        case CommandState::Completed: return "completed";
        case CommandState::Cancelled: return "cancelled";
    }
    return "needs_verification";
}

std::optional<CommandState> ParseCommandState(std::string_view name) noexcept {
    if (name == "pending") return CommandState::Pending;
    if (name == "accepted") return CommandState::Accepted;
    if (name == "conflicted") return CommandState::Conflicted;
    if (name == "needs_verification") return CommandState::NeedsVerification;
    if (name == "completed") return CommandState::Completed;
    if (name == "cancelled") return CommandState::Cancelled;
    return std::nullopt;
}

bool IsTerminalCommandState(CommandState state) noexcept {
    return state == CommandState::Completed || state == CommandState::Cancelled ||
           state == CommandState::Conflicted;
}

std::string_view OutboxErrorCode(OutboxError error) noexcept {
    switch (error) {
        case OutboxError::InvalidCommand: return "outbox_invalid_command";
        case OutboxError::InvalidPayload: return "outbox_invalid_payload";
        case OutboxError::InvalidUtf8: return "outbox_invalid_utf8";
        case OutboxError::ContainsNul: return "outbox_contains_nul";
        case OutboxError::PayloadTooLarge: return "outbox_payload_too_large";
        case OutboxError::NotFound: return "outbox_not_found";
        case OutboxError::Conflict: return "outbox_command_conflict";
        case OutboxError::StaleConnectionEpoch: return "outbox_stale_connection_epoch";
        case OutboxError::InvalidTransition: return "outbox_invalid_transition";
        case OutboxError::NeedsVerification: return "outbox_needs_verification";
        case OutboxError::IoFailed: return "outbox_io_failed";
        case OutboxError::CorruptJournal: return "outbox_corrupt_journal";
    }
    return "outbox_invalid_error";
}

std::expected<OutboxCommand, OutboxError> BuildOutboxCommand(
    std::string command_id, std::string target_node_id, std::string session_id,
    std::string op_type, const nlohmann::json& payload) {
    if (!IsValidId(command_id) || !IsValidId(target_node_id) || !IsValidId(session_id) ||
        !IsValidId(op_type, 64)) {
        return std::unexpected(OutboxError::InvalidCommand);
    }
    auto canonical = trajectory::CanonicalJsonDump(payload);
    if (!canonical) {
        return std::unexpected(OutboxError::InvalidPayload);
    }
    if (canonical->size() > kMaxOutboxPayloadBytes) {
        return std::unexpected(OutboxError::PayloadTooLarge);
    }
    if (HasNul(*canonical)) {
        return std::unexpected(OutboxError::ContainsNul);
    }
    if (!platform::IsValidUtf8(*canonical)) {
        return std::unexpected(OutboxError::InvalidUtf8);
    }
    OutboxCommand cmd;
    cmd.command_id = std::move(command_id);
    cmd.target_node_id = std::move(target_node_id);
    cmd.session_id = std::move(session_id);
    cmd.op_type = std::move(op_type);
    cmd.payload_sha256 = platform::Sha256Hex(*canonical);
    cmd.payload_json = std::move(*canonical);
    return cmd;
}

std::expected<PersistentOutbox, OutboxError> PersistentOutbox::Open(
    const std::filesystem::path& journal_path, std::int64_t recovery_now_ms) {
    if (journal_path.empty()) {
        return std::unexpected(OutboxError::IoFailed);
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(journal_path, ec);
    const bool exists = !ec && std::filesystem::exists(status);
    if (exists && !platform::RejectReparsePoint(journal_path)) {
        return std::unexpected(OutboxError::IoFailed);
    }
    const auto parent = journal_path.parent_path();
    if (!parent.empty() && !platform::CreateSecureDirectory(parent)) {
        return std::unexpected(OutboxError::IoFailed);
    }

    PersistentOutbox outbox;
    outbox.path_ = journal_path;

    if (exists) {
        auto content = platform::ReadBoundedRegularFile(platform::FileIoPath(journal_path),
                                                        kMaxOutboxJournalBytes);
        if (!content) {
            return std::unexpected(OutboxError::IoFailed);
        }
        if (!content->empty()) {
            if (content->back() != '\n') {
                return std::unexpected(OutboxError::CorruptJournal);
            }
            std::size_t pos = 0;
            while (pos < content->size()) {
                const std::size_t nl = content->find('\n', pos);
                if (nl == std::string::npos) {
                    return std::unexpected(OutboxError::CorruptJournal);
                }
                std::string line = content->substr(pos, nl - pos);
                if (!ReplayJournalLine(line, outbox.next_seq_, outbox.current_epoch_,
                                       outbox.entries_)) {
                    return std::unexpected(OutboxError::CorruptJournal);
                }
                ++outbox.next_seq_;
                pos = nl + 1;
            }
        }
        auto writer = trajectory::JournalWriter::Open(journal_path,
                                                      trajectory::JournalWriter::OpenMode::Append);
        if (!writer) {
            return std::unexpected(OutboxError::IoFailed);
        }
        outbox.writer_ = std::move(*writer);
    } else {
        auto writer = trajectory::JournalWriter::Open(
            journal_path, trajectory::JournalWriter::OpenMode::CreateNew);
        if (!writer) {
            return std::unexpected(OutboxError::IoFailed);
        }
        outbox.writer_ = std::move(*writer);
    }

    // Crash recovery: any dispatched or Accepted command without a terminal
    // state must transition to NeedsVerification rather than auto-replaying.
    const std::int64_t ts = ResolveTimestamp(recovery_now_ms);
    for (auto& [id, receipt] : outbox.entries_) {
        if (IsTerminalCommandState(receipt.state) ||
            receipt.state == CommandState::NeedsVerification) {
            continue;
        }
        if (receipt.dispatched || receipt.state == CommandState::Accepted) {
            const std::uint64_t seq = outbox.next_seq_;
            nlohmann::json record{
                {"schema", std::string(kOutboxJournalSchema)},
                {"seq", seq},
                {"recordType", "transition"},
                {"epoch", outbox.current_epoch_},
                {"timestampMs", ts},
                {"commandId", id},
                {"state", std::string(CommandStateName(CommandState::NeedsVerification))},
                {"resultCode", "crash_recovery_unconfirmed"},
            };
            if (auto ok = outbox.AppendRecord(record); !ok) {
                return std::unexpected(ok.error());
            }
            receipt.state = CommandState::NeedsVerification;
            receipt.seq = seq;
            receipt.updated_at_ms = ts;
            receipt.result_code = "crash_recovery_unconfirmed";
        }
    }

    return outbox;
}

std::expected<PersistentOutbox, OutboxError> PersistentOutbox::OpenUtf8(
    const std::string& utf8_path, std::int64_t recovery_now_ms) {
    if (utf8_path.empty() || HasNul(utf8_path) || !platform::IsValidUtf8(utf8_path)) {
        return std::unexpected(OutboxError::IoFailed);
    }
    return Open(platform::Utf8ToPath(utf8_path), recovery_now_ms);
}

std::expected<void, OutboxError> PersistentOutbox::AppendRecord(const nlohmann::json& record) {
    if (!writer_.has_value() || writer_->broken()) {
        return std::unexpected(OutboxError::IoFailed);
    }
    auto canonical = trajectory::CanonicalJsonDump(record);
    if (!canonical) {
        return std::unexpected(OutboxError::InvalidPayload);
    }
    if (!writer_->AppendLine(*canonical, trajectory::Durability::PowerLoss)) {
        return std::unexpected(OutboxError::IoFailed);
    }
    ++next_seq_;
    return {};
}

std::expected<CommandReceipt, OutboxError> PersistentOutbox::Enqueue(const OutboxCommand& cmd,
                                                                     std::uint64_t connection_epoch,
                                                                     std::int64_t now_ms) {
    if (!healthy()) {
        return std::unexpected(OutboxError::IoFailed);
    }
    if (connection_epoch < current_epoch_) {
        return std::unexpected(OutboxError::StaleConnectionEpoch);
    }
    if (auto ok = ValidateCommand(cmd); !ok) {
        return std::unexpected(ok.error());
    }

    const std::int64_t ts = ResolveTimestamp(now_ms);
    if (const auto it = entries_.find(cmd.command_id); it != entries_.end()) {
        if (SameCommandIdentity(it->second, cmd)) {
            CommandReceipt dup = it->second;
            dup.deduplicated = true;
            return dup;
        }
        // Same command_id with different target/session/op/payload: record a
        // conflict audit line without overwriting the original ledger entry.
        nlohmann::json audit{
            {"schema", std::string(kOutboxJournalSchema)},
            {"seq", next_seq_},
            {"recordType", "conflict"},
            {"epoch", connection_epoch},
            {"timestampMs", ts},
            {"commandId", cmd.command_id},
            {"conflictingPayloadSha256", cmd.payload_sha256},
        };
        if (auto ok = AppendRecord(audit); !ok) {
            return std::unexpected(ok.error());
        }
        current_epoch_ = connection_epoch;
        CommandReceipt conflicted = it->second;
        conflicted.state = CommandState::Conflicted;
        conflicted.deduplicated = false;
        conflicted.result_code = "payload_mismatch";
        return conflicted;
    }

    const std::uint64_t seq = next_seq_;
    nlohmann::json record{
        {"schema", std::string(kOutboxJournalSchema)},
        {"seq", seq},
        {"recordType", "enqueue"},
        {"epoch", connection_epoch},
        {"timestampMs", ts},
        {"commandId", cmd.command_id},
        {"targetNodeId", cmd.target_node_id},
        {"sessionId", cmd.session_id},
        {"opType", cmd.op_type},
        {"payloadSha256", cmd.payload_sha256},
        {"payloadJson", cmd.payload_json},
    };
    if (auto ok = AppendRecord(record); !ok) {
        return std::unexpected(ok.error());
    }
    current_epoch_ = connection_epoch;

    CommandReceipt receipt;
    receipt.command_id = cmd.command_id;
    receipt.target_node_id = cmd.target_node_id;
    receipt.session_id = cmd.session_id;
    receipt.op_type = cmd.op_type;
    receipt.payload_sha256 = cmd.payload_sha256;
    receipt.state = CommandState::Pending;
    receipt.connection_epoch = connection_epoch;
    receipt.seq = seq;
    receipt.created_at_ms = ts;
    receipt.updated_at_ms = ts;
    receipt.dispatched = false;
    receipt.deduplicated = false;
    entries_.emplace(receipt.command_id, receipt);
    return receipt;
}

std::expected<CommandReceipt, OutboxError> PersistentOutbox::MarkDispatched(
    std::string_view command_id, std::uint64_t connection_epoch, std::int64_t now_ms) {
    if (!healthy()) {
        return std::unexpected(OutboxError::IoFailed);
    }
    if (connection_epoch < current_epoch_) {
        return std::unexpected(OutboxError::StaleConnectionEpoch);
    }
    const auto it = entries_.find(command_id);
    if (it == entries_.end()) {
        return std::unexpected(OutboxError::NotFound);
    }
    if (it->second.state == CommandState::NeedsVerification) {
        return std::unexpected(OutboxError::NeedsVerification);
    }
    if (IsTerminalCommandState(it->second.state)) {
        return std::unexpected(OutboxError::InvalidTransition);
    }

    const std::int64_t ts = ResolveTimestamp(now_ms);
    const std::uint64_t seq = next_seq_;
    nlohmann::json record{
        {"schema", std::string(kOutboxJournalSchema)},
        {"seq", seq},
        {"recordType", "dispatch"},
        {"epoch", connection_epoch},
        {"timestampMs", ts},
        {"commandId", it->second.command_id},
    };
    if (auto ok = AppendRecord(record); !ok) {
        return std::unexpected(ok.error());
    }
    current_epoch_ = connection_epoch;
    it->second.dispatched = true;
    it->second.connection_epoch = connection_epoch;
    it->second.seq = seq;
    it->second.updated_at_ms = ts;
    it->second.deduplicated = false;
    return it->second;
}

std::expected<CommandReceipt, OutboxError> PersistentOutbox::ApplyAck(
    std::string_view command_id, CommandState target_state, std::uint64_t connection_epoch,
    std::string_view result_code, std::int64_t now_ms) {
    if (!healthy()) {
        return std::unexpected(OutboxError::IoFailed);
    }
    if (connection_epoch < current_epoch_) {
        return std::unexpected(OutboxError::StaleConnectionEpoch);
    }
    if (!IsValidResultCode(result_code)) {
        return std::unexpected(OutboxError::InvalidCommand);
    }
    const auto it = entries_.find(command_id);
    if (it == entries_.end()) {
        return std::unexpected(OutboxError::NotFound);
    }
    if (target_state == CommandState::Pending || target_state == CommandState::Conflicted) {
        return std::unexpected(OutboxError::InvalidTransition);
    }
    if (it->second.state == target_state) {
        CommandReceipt dup = it->second;
        dup.deduplicated = true;
        return dup;
    }
    if (!IsAllowedTransition(it->second.state, target_state)) {
        return std::unexpected(OutboxError::InvalidTransition);
    }

    const std::int64_t ts = ResolveTimestamp(now_ms);
    const std::uint64_t seq = next_seq_;
    nlohmann::json record{
        {"schema", std::string(kOutboxJournalSchema)},
        {"seq", seq},
        {"recordType", "transition"},
        {"epoch", connection_epoch},
        {"timestampMs", ts},
        {"commandId", it->second.command_id},
        {"state", std::string(CommandStateName(target_state))},
        {"resultCode", std::string(result_code)},
    };
    if (auto ok = AppendRecord(record); !ok) {
        return std::unexpected(ok.error());
    }
    current_epoch_ = connection_epoch;
    it->second.state = target_state;
    it->second.connection_epoch = connection_epoch;
    it->second.seq = seq;
    it->second.updated_at_ms = ts;
    it->second.result_code = std::string(result_code);
    it->second.deduplicated = false;
    return it->second;
}

std::expected<ReconciliationSummary, OutboxError> PersistentOutbox::BeginReconnect(
    std::uint64_t new_epoch, std::int64_t now_ms) {
    if (!healthy()) {
        return std::unexpected(OutboxError::IoFailed);
    }
    if (new_epoch <= current_epoch_) {
        return std::unexpected(OutboxError::StaleConnectionEpoch);
    }

    const std::int64_t ts = ResolveTimestamp(now_ms);
    nlohmann::json epoch_record{
        {"schema", std::string(kOutboxJournalSchema)},
        {"seq", next_seq_},
        {"recordType", "epoch"},
        {"epoch", new_epoch},
        {"timestampMs", ts},
    };
    if (auto ok = AppendRecord(epoch_record); !ok) {
        return std::unexpected(ok.error());
    }

    ReconciliationSummary summary;
    summary.previous_epoch = current_epoch_;
    summary.new_epoch = new_epoch;
    current_epoch_ = new_epoch;

    for (auto& [id, receipt] : entries_) {
        if (IsTerminalCommandState(receipt.state)) {
            ++summary.unchanged_terminal_count;
            continue;
        }
        if (receipt.state == CommandState::NeedsVerification) {
            summary.needs_verification_ids.push_back(id);
            continue;
        }
        if (receipt.dispatched || receipt.state == CommandState::Accepted) {
            const std::uint64_t seq = next_seq_;
            nlohmann::json transition{
                {"schema", std::string(kOutboxJournalSchema)},
                {"seq", seq},
                {"recordType", "transition"},
                {"epoch", new_epoch},
                {"timestampMs", ts},
                {"commandId", id},
                {"state", std::string(CommandStateName(CommandState::NeedsVerification))},
                {"resultCode", "reconnect_unconfirmed"},
            };
            if (auto ok = AppendRecord(transition); !ok) {
                return std::unexpected(ok.error());
            }
            receipt.state = CommandState::NeedsVerification;
            receipt.connection_epoch = new_epoch;
            receipt.seq = seq;
            receipt.updated_at_ms = ts;
            receipt.result_code = "reconnect_unconfirmed";
            summary.needs_verification_ids.push_back(id);
        } else {
            summary.pending_ids.push_back(id);
        }
    }

    return summary;
}

std::optional<CommandReceipt> PersistentOutbox::Get(std::string_view command_id) const {
    const auto it = entries_.find(command_id);
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<CommandReceipt> PersistentOutbox::ListByState(CommandState state) const {
    std::vector<CommandReceipt> result;
    for (const auto& [id, receipt] : entries_) {
        (void)id;
        if (receipt.state == state) {
            result.push_back(receipt);
        }
    }
    return result;
}

std::expected<void, OutboxError> PersistentOutbox::Close() {
    if (!writer_.has_value()) {
        return {};
    }
    const bool ok = writer_->Close();
    writer_.reset();
    if (!ok) {
        return std::unexpected(OutboxError::IoFailed);
    }
    return {};
}

}  // namespace lubancode::remote
