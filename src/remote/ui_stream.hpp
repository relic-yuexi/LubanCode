// Dedicated UI message stream ledger for remote node-to-control sync.
//
// Keeps an append-only, allowlisted, redacted UI record sequence separate from
// the raw V3 session log: internal source_cursor advances across skipped tool
// facts without leaving gaps in monotonic ui_seq. Ordinary restarts resume the
// active ui_stream_id; policy/filter rebuilds call StartNewGeneration to open a
// new ui_stream_id without overwriting any prior ui_seq entry.
//
// Each JSONL line carries its own independent record SHA-256 for corruption
// detection on load; it does not claim to be a V3 lineHash chain.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace lubancode::runtime {
class SecretRedactor;
}

namespace lubancode::remote {

inline constexpr std::size_t kMaxUiRecordPayloadBytes = 1024 * 1024;
inline constexpr std::size_t kMaxUiStreamLineBytes = 2 * 1024 * 1024;
inline constexpr std::size_t kDefaultUiStreamPageLimit = 100;
inline constexpr std::size_t kMaxUiStreamPageLimit = 1000;

enum class UiStreamError {
    InvalidIdentity,
    SensitiveIdentity,
    InvalidRecordType,
    InvalidPayload,
    PayloadTooLarge,
    InvalidUtf8,
    InvalidSourceCursor,
    Conflict,
    IoError,
    CorruptedTail,
    CorruptedStore,
    UnknownStream,
    NotInitialized,
};

std::string_view UiStreamErrorCode(UiStreamError error);

// Returns true iff record_type is in the remote UI stream allowlist.
bool IsAllowedUiRecordType(std::string_view record_type);

struct UiStreamRecord {
    std::string node_id;
    std::string session_id;
    std::string ui_stream_id;
    std::uint64_t ui_seq = 0;
    std::uint64_t source_cursor = 0;
    std::string source_id;
    std::string policy_version;
    std::string record_type;
    nlohmann::json payload;
    std::string record_sha256;

    bool operator==(const UiStreamRecord&) const = default;
    nlohmann::json ToJson() const;
};

struct UiStreamGeneration {
    std::string ui_stream_id;
    std::uint64_t generation = 0;
    std::string policy_version;
    std::string previous_ui_stream_id;
    std::uint64_t start_after_ui_seq = 0;

    bool operator==(const UiStreamGeneration&) const = default;
};

struct UiStreamAppendInput {
    std::string source_id;
    std::optional<std::uint64_t> source_cursor;
    std::string record_type;
    nlohmann::json payload;
};

struct UiStreamPage {
    std::string node_id;
    std::string session_id;
    std::string ui_stream_id;
    std::string policy_version;
    std::vector<UiStreamRecord> records;
    bool history_gap = false;
    std::uint64_t earliest_available_ui_seq = 0;
    std::uint64_t last_ui_seq = 0;
    bool has_more = false;
};

struct UiStreamOpenOptions {
    std::filesystem::path ledger_path;
    std::string node_id;
    std::string session_id;
    std::string policy_version;
    // Optional retention floor for reporting history_gap when older records
    // have been pruned externally. 0 means no gap unless stored records start > 1.
    std::uint64_t retained_from_ui_seq = 0;
};

class UiStreamLedger {
public:
    // Opens an existing append-only JSONL ledger or creates a new one.
    // On reopen, verifies every line digest and detects truncated/corrupted tails.
    // Restores ui_stream_id, generation, policy_version, source_cursor, and ui_seq.
    static std::expected<UiStreamLedger, UiStreamError> Open(
        const UiStreamOpenOptions& options,
        const runtime::SecretRedactor& secrets);

    const std::string& node_id() const { return node_id_; }
    const std::string& session_id() const { return session_id_; }
    const std::string& ui_stream_id() const { return current_stream_id_; }
    const std::string& policy_version() const { return current_policy_version_; }
    std::uint64_t generation() const { return generation_; }
    std::uint64_t last_ui_seq() const { return last_ui_seq_; }
    std::uint64_t source_cursor() const { return source_cursor_; }
    std::size_t record_count() const { return records_.size(); }
    const std::vector<UiStreamGeneration>& generations() const { return generations_; }

    // Advances the internal source cursor across skipped facts (for example,
    // filtered tool internals) without consuming any ui_seq numbers.
    std::expected<std::uint64_t, UiStreamError> AdvanceSourceCursor(std::uint64_t new_cursor);

    // Starts a new ui_stream_id generation on policy/filter rebuild.
    // Never overwrites any prior record or reuses any prior ui_seq value.
    std::expected<UiStreamGeneration, UiStreamError> StartNewGeneration(
        std::string new_policy_version,
        const runtime::SecretRedactor& secrets);

    // Validates allowlisted record_type and payload fields, redacts secrets,
    // deduplicates deterministically by source_id, assigns the next monotonic
    // ui_seq, appends durably to JSONL, and returns the persisted record.
    std::expected<UiStreamRecord, UiStreamError> Append(
        const UiStreamAppendInput& input,
        const runtime::SecretRedactor& secrets);

    // Queries records with ui_seq > after_ui_seq across the ledger (preserving
    // generation transitions in sequence order), bounded by max_records.
    // Sets history_gap when after_ui_seq falls before the earliest available record.
    UiStreamPage ListAfter(
        std::uint64_t after_ui_seq,
        std::size_t max_records = kDefaultUiStreamPageLimit) const;

    // Queries records belonging strictly to a specific ui_stream_id generation.
    std::expected<UiStreamPage, UiStreamError> ListAfterForStream(
        std::string_view ui_stream_id,
        std::uint64_t after_ui_seq,
        std::size_t max_records = kDefaultUiStreamPageLimit) const;

private:
    UiStreamLedger() = default;

    std::expected<void, UiStreamError> AppendLine(const nlohmann::json& line_obj);
    static std::string ComputeRecordDigest(const UiStreamRecord& record);
    static std::string MakeStreamId(
        std::string_view node_id,
        std::string_view session_id,
        std::uint64_t generation);

    std::filesystem::path ledger_path_;
    std::string node_id_;
    std::string session_id_;
    std::string current_stream_id_;
    std::string current_policy_version_;
    std::uint64_t generation_ = 0;
    std::uint64_t last_ui_seq_ = 0;
    std::uint64_t source_cursor_ = 0;
    std::uint64_t retained_from_ui_seq_ = 0;
    std::vector<UiStreamGeneration> generations_;
    std::vector<UiStreamRecord> records_;
    std::unordered_map<std::string, std::size_t> source_id_index_;
    std::set<std::string> known_stream_ids_;
};

}  // namespace lubancode::remote
