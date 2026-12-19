// Bounded, redacted, UTF-8-aligned chunked transfer for opted-in full tool results.
//
// Enforces BOTH Node allow_full_tool_results AND explicit Session ResultSyncMode::Full
// plus matching policy_version / session_policy_version on creation AND on every
// subsequent chunk read and reassembly step. Redacts the full UTF-8 input BEFORE
// computing chunk boundaries so no secret or UTF-8 codepoint is ever split across
// chunks. Provides per-chunk and overall SHA-256 digests and deterministic transfer
// metadata.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "remote/result_sync.hpp"

namespace lubancode::runtime {
class SecretRedactor;
}

namespace lubancode::remote {

inline constexpr std::size_t kMinResultChunkBytes = 4;  // Fits any single UTF-8 scalar value.
inline constexpr std::size_t kDefaultResultChunkBytes = 64 * 1024;
inline constexpr std::size_t kMaxResultChunkBytes = 512 * 1024;
inline constexpr std::size_t kMaxChunkedResultTotalBytes = kMaxResultInputBytes;

enum class ResultChunkError {
    InvalidOptions,
    InvalidIdentity,
    SensitiveIdentity,
    InvalidSource,
    ResultMissing,
    ResultIncomplete,
    ResultNotText,
    ResultTooLarge,
    InvalidUtf8,
    FullSyncDisabled,
    SessionMismatch,
    PolicyChanged,
    RedactionChanged,
    ChunkIndexOutOfRange,
    TransferMismatch,
    OutOfOrder,
    DuplicateChunk,
    DigestMismatch,
    IncompleteTransfer,
    InvalidChunkRecord,
};

std::string_view ResultChunkErrorCode(ResultChunkError error);

struct ResultChunkOptions {
    std::size_t chunk_max_bytes = kDefaultResultChunkBytes;
    std::size_t max_total_bytes = kMaxChunkedResultTotalBytes;
};

struct ResultChunk {
    std::string transfer_id;
    ResultSyncIdentity identity;
    std::string policy_version;
    std::uint64_t session_policy_version = 0;
    std::size_t chunk_index = 0;
    std::size_t total_chunks = 0;
    std::size_t byte_offset = 0;
    std::size_t total_bytes = 0;
    std::uint64_t original_bytes = 0;
    bool redacted = false;
    std::string chunk_sha256;
    std::string total_sha256;
    std::string data;

    bool operator==(const ResultChunk&) const = default;
    nlohmann::json ToJson() const;
    static std::expected<ResultChunk, ResultChunkError> FromJson(const nlohmann::json& json);
};

struct AssembledToolResult {
    std::string transfer_id;
    ResultSyncIdentity identity;
    std::string policy_version;
    std::uint64_t session_policy_version = 0;
    std::string text;
    std::size_t total_bytes = 0;
    std::uint64_t original_bytes = 0;
    bool redacted = false;
    std::string total_sha256;

    bool operator==(const AssembledToolResult&) const = default;
};

class ChunkReader {
public:
    // Validates both authorization gates, identity, UTF-8, capture completeness,
    // size caps, and redacts the full text BEFORE computing chunk boundaries.
    static std::expected<ChunkReader, ResultChunkError> Create(
        const NodeResultSyncPolicy& node_policy,
        const SessionResultSyncPolicy& session_policy,
        const ResultSyncIdentity& identity,
        const SavedToolResult& saved_result,
        const runtime::SecretRedactor& known_secrets,
        const ResultChunkOptions& options = {});

    const std::string& transfer_id() const { return transfer_id_; }
    const ResultSyncIdentity& identity() const { return identity_; }
    const std::string& policy_version() const { return policy_version_; }
    std::uint64_t session_policy_version() const { return session_policy_version_; }
    std::size_t total_chunks() const { return ranges_.size(); }
    std::size_t total_bytes() const { return redacted_text_.size(); }
    std::uint64_t original_bytes() const { return original_bytes_; }
    bool redacted() const { return redacted_; }
    const std::string& total_sha256() const { return total_sha256_; }

    // Reads a single chunk after re-checking current Node/Session full-sync
    // authorization, matching policy versions, and secret redaction state.
    std::expected<ResultChunk, ResultChunkError> ReadChunk(
        std::size_t chunk_index,
        const NodeResultSyncPolicy& current_node_policy,
        const SessionResultSyncPolicy& current_session_policy,
        const runtime::SecretRedactor& current_secrets) const;

    // Convenience sequential reader; advances internal cursor only on success.
    std::expected<ResultChunk, ResultChunkError> NextChunk(
        const NodeResultSyncPolicy& current_node_policy,
        const SessionResultSyncPolicy& current_session_policy,
        const runtime::SecretRedactor& current_secrets);

    bool has_next() const { return next_index_ < ranges_.size(); }

private:
    ChunkReader() = default;

    std::string transfer_id_;
    ResultSyncIdentity identity_;
    std::string policy_version_;
    std::uint64_t session_policy_version_ = 0;
    std::string redacted_text_;
    std::uint64_t original_bytes_ = 0;
    bool redacted_ = false;
    std::string total_sha256_;
    std::vector<std::pair<std::size_t, std::size_t>> ranges_;
    std::size_t next_index_ = 0;
};

class ChunkReassembler {
public:
    static std::expected<ChunkReassembler, ResultChunkError> Create(
        const ResultSyncIdentity& expected_identity,
        std::string expected_policy_version,
        std::uint64_t expected_session_policy_version,
        std::size_t max_total_bytes = kMaxChunkedResultTotalBytes);

    // Accepts the next strictly in-order chunk after verifying active Node/Session
    // full-sync authorization, matching policy versions, transfer consistency,
    // uniqueness/ordering, UTF-8 validity, bounded total size, and chunk SHA-256.
    std::expected<void, ResultChunkError> AcceptChunk(
        const ResultChunk& chunk,
        const NodeResultSyncPolicy& current_node_policy,
        const SessionResultSyncPolicy& current_session_policy);

    bool is_complete() const { return started_ && next_index_ == total_chunks_; }
    std::size_t received_chunks() const { return next_index_; }
    std::size_t total_chunks() const { return total_chunks_; }
    std::size_t assembled_bytes() const { return assembled_.size(); }

    // Verifies completeness, exact total byte count, UTF-8 validity, and exact
    // overall SHA-256 before returning the assembled full result.
    std::expected<AssembledToolResult, ResultChunkError> Finalize() const;

private:
    ChunkReassembler() = default;

    ResultSyncIdentity expected_identity_;
    std::string expected_policy_version_;
    std::uint64_t expected_session_policy_version_ = 0;
    std::size_t max_total_bytes_ = kMaxChunkedResultTotalBytes;

    bool started_ = false;
    std::string transfer_id_;
    std::size_t total_chunks_ = 0;
    std::size_t total_bytes_ = 0;
    std::uint64_t original_bytes_ = 0;
    bool redacted_ = false;
    std::string total_sha256_;
    std::size_t next_index_ = 0;
    std::string assembled_;
};

}  // namespace lubancode::remote
