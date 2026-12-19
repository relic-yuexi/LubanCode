#include "remote/result_chunker.hpp"

#include <algorithm>
#include <utility>

#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "privacy/secret_scan.hpp"
#include "runtime/secret_resolver.hpp"

namespace lubancode::remote {
namespace {

bool ValidIdentity(std::string_view value) {
    if (value.empty() || value.size() > 200) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
               (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ':';
    });
}

bool SensitiveIdentity(std::string_view value, const runtime::SecretRedactor& secrets) {
    return secrets.Redact(value) != value || !privacy::ScanSecrets(value).empty();
}

bool HasBinaryControls(std::string_view text) {
    return std::any_of(text.begin(), text.end(), [](unsigned char ch) {
        return (ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t') || ch == 0x7f;
    });
}

bool IsLowerHex64(std::string_view value) {
    if (value.size() != 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

std::string RedactFullText(std::string_view text, const runtime::SecretRedactor& secrets) {
    const auto hits = privacy::ScanSecrets(text);
    if (std::any_of(hits.begin(), hits.end(), [](const privacy::SecretHit& hit) {
            return hit.kind == privacy::SecretKind::PrivateKey;
        })) {
        return "[REDACTED:private_key]";
    }
    const std::string known_redacted = secrets.Redact(text);
    if (hits.empty()) {
        return known_redacted;
    }
    if (known_redacted == text) {
        return privacy::RedactSecrets(text);
    }
    const bool clean_hit_boundaries = std::all_of(hits.begin(), hits.end(), [&](const privacy::SecretHit& hit) {
        const std::string_view span = text.substr(hit.offset, hit.length);
        const std::string redacted_span = secrets.Redact(span);
        return redacted_span == span || redacted_span == "[REDACTED]";
    });
    const std::string pattern_then_known = secrets.Redact(privacy::RedactSecrets(text));
    const std::string known_then_pattern = privacy::RedactSecrets(known_redacted);
    if (!clean_hit_boundaries || !privacy::ScanSecrets(known_then_pattern).empty() ||
        secrets.Redact(known_then_pattern) != known_then_pattern ||
        !privacy::ScanSecrets(pattern_then_known).empty()) {
        return "[REDACTED]";
    }
    return known_then_pattern;
}

std::expected<void, ResultChunkError> CheckFullAuthorization(
    const NodeResultSyncPolicy& node_policy,
    const SessionResultSyncPolicy& session_policy,
    const ResultSyncIdentity& expected_identity,
    std::string_view expected_policy_version,
    std::uint64_t expected_session_policy_version) {
    if (session_policy.session_id != expected_identity.session_id) {
        return std::unexpected(ResultChunkError::SessionMismatch);
    }
    if (!node_policy.allow_full_tool_results() ||
        session_policy.mode != ResultSyncMode::Full) {
        return std::unexpected(ResultChunkError::FullSyncDisabled);
    }
    if (session_policy.version == 0 ||
        node_policy.version() != expected_policy_version ||
        session_policy.version != expected_session_policy_version) {
        return std::unexpected(ResultChunkError::PolicyChanged);
    }
    return {};
}

std::string ComputeTransferId(
    const ResultSyncIdentity& identity,
    std::string_view policy_version,
    std::uint64_t session_policy_version,
    std::string_view total_sha256,
    std::size_t chunk_max_bytes) {
    const nlohmann::json seed{
        {"sessionId", identity.session_id},
        {"toolCallId", identity.tool_call_id},
        {"resultId", identity.result_id},
        {"operationId", identity.operation_id},
        {"turnId", identity.turn_id},
        {"persistedEventId", identity.persisted_event_id},
        {"policyVersion", policy_version},
        {"sessionPolicyVersion", session_policy_version},
        {"totalSha256", total_sha256},
        {"chunkMaxBytes", chunk_max_bytes},
    };
    return "xfr-" + platform::Sha256Hex(seed.dump()).substr(0, 24);
}

std::vector<std::pair<std::size_t, std::size_t>> BuildUtf8ChunkRanges(
    std::string_view text, std::size_t chunk_max_bytes) {
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    if (text.empty()) {
        ranges.emplace_back(0, 0);
        return ranges;
    }
    std::size_t offset = 0;
    while (offset < text.size()) {
        const std::size_t remaining = text.size() - offset;
        if (remaining <= chunk_max_bytes) {
            ranges.emplace_back(offset, remaining);
            break;
        }
        const std::string_view tail = text.substr(offset);
        std::size_t len = platform::Utf8PrefixBoundary(tail, chunk_max_bytes);
        if (len == 0) {
            // Guaranteed unreachable when chunk_max_bytes >= 4 and text is valid UTF-8,
            // but guard defensively to avoid an infinite loop.
            break;
        }
        ranges.emplace_back(offset, len);
        offset += len;
    }
    return ranges;
}

}  // namespace

std::string_view ResultChunkErrorCode(ResultChunkError error) {
    switch (error) {
        case ResultChunkError::InvalidOptions: return "result_chunk_invalid_options";
        case ResultChunkError::InvalidIdentity: return "result_sync_invalid_identity";
        case ResultChunkError::SensitiveIdentity: return "result_sync_sensitive_identity";
        case ResultChunkError::InvalidSource: return "result_sync_invalid_source";
        case ResultChunkError::ResultMissing: return "result_unavailable";
        case ResultChunkError::ResultIncomplete: return "result_capture_incomplete";
        case ResultChunkError::ResultNotText: return "result_not_text";
        case ResultChunkError::ResultTooLarge: return "result_too_large";
        case ResultChunkError::InvalidUtf8: return "result_invalid_utf8";
        case ResultChunkError::FullSyncDisabled: return "full_result_sync_disabled";
        case ResultChunkError::SessionMismatch: return "result_sync_session_mismatch";
        case ResultChunkError::PolicyChanged: return "result_sync_policy_changed";
        case ResultChunkError::RedactionChanged: return "result_sync_redaction_changed";
        case ResultChunkError::ChunkIndexOutOfRange: return "result_chunk_index_out_of_range";
        case ResultChunkError::TransferMismatch: return "result_chunk_transfer_mismatch";
        case ResultChunkError::OutOfOrder: return "result_chunk_out_of_order";
        case ResultChunkError::DuplicateChunk: return "result_chunk_duplicate";
        case ResultChunkError::DigestMismatch: return "result_chunk_digest_mismatch";
        case ResultChunkError::IncompleteTransfer: return "result_chunk_incomplete_transfer";
        case ResultChunkError::InvalidChunkRecord: return "result_chunk_invalid_record";
    }
    return "result_chunk_invalid_error";
}

nlohmann::json ResultChunk::ToJson() const {
    return nlohmann::json{
        {"transferId", transfer_id},
        {"sessionId", identity.session_id},
        {"toolCallId", identity.tool_call_id},
        {"resultId", identity.result_id},
        {"operationId", identity.operation_id},
        {"turnId", identity.turn_id},
        {"persistedEventId", identity.persisted_event_id},
        {"policyVersion", policy_version},
        {"sessionPolicyVersion", session_policy_version},
        {"chunkIndex", chunk_index},
        {"totalChunks", total_chunks},
        {"byteOffset", byte_offset},
        {"totalBytes", total_bytes},
        {"originalBytes", original_bytes},
        {"redacted", redacted},
        {"chunkSha256", chunk_sha256},
        {"totalSha256", total_sha256},
        {"data", data},
    };
}

std::expected<ResultChunk, ResultChunkError> ResultChunk::FromJson(const nlohmann::json& json) {
    const auto bad = [] { return std::unexpected(ResultChunkError::InvalidChunkRecord); };
    if (!json.is_object() || json.size() != 18) {
        return bad();
    }
    for (const char* key : {
             "transferId", "sessionId", "toolCallId", "resultId", "operationId",
             "turnId", "persistedEventId", "policyVersion", "chunkSha256",
             "totalSha256", "data"}) {
        if (!json.contains(key) || !json[key].is_string()) {
            return bad();
        }
    }
    for (const char* key : {
             "sessionPolicyVersion", "chunkIndex", "totalChunks",
             "byteOffset", "totalBytes", "originalBytes"}) {
        if (!json.contains(key) || !json[key].is_number_unsigned()) {
            return bad();
        }
    }
    if (!json.contains("redacted") || !json["redacted"].is_boolean()) {
        return bad();
    }
    ResultChunk chunk;
    chunk.transfer_id = json["transferId"].get<std::string>();
    chunk.identity.session_id = json["sessionId"].get<std::string>();
    chunk.identity.tool_call_id = json["toolCallId"].get<std::string>();
    chunk.identity.result_id = json["resultId"].get<std::string>();
    chunk.identity.operation_id = json["operationId"].get<std::string>();
    chunk.identity.turn_id = json["turnId"].get<std::string>();
    chunk.identity.persisted_event_id = json["persistedEventId"].get<std::string>();
    chunk.policy_version = json["policyVersion"].get<std::string>();
    chunk.session_policy_version = json["sessionPolicyVersion"].get<std::uint64_t>();
    chunk.chunk_index = json["chunkIndex"].get<std::size_t>();
    chunk.total_chunks = json["totalChunks"].get<std::size_t>();
    chunk.byte_offset = json["byteOffset"].get<std::size_t>();
    chunk.total_bytes = json["totalBytes"].get<std::size_t>();
    chunk.original_bytes = json["originalBytes"].get<std::uint64_t>();
    chunk.redacted = json["redacted"].get<bool>();
    chunk.chunk_sha256 = json["chunkSha256"].get<std::string>();
    chunk.total_sha256 = json["totalSha256"].get<std::string>();
    chunk.data = json["data"].get<std::string>();
    return chunk;
}

std::expected<ChunkReader, ResultChunkError> ChunkReader::Create(
    const NodeResultSyncPolicy& node_policy,
    const SessionResultSyncPolicy& session_policy,
    const ResultSyncIdentity& identity,
    const SavedToolResult& saved_result,
    const runtime::SecretRedactor& known_secrets,
    const ResultChunkOptions& options) {
    if (options.chunk_max_bytes < kMinResultChunkBytes ||
        options.chunk_max_bytes > kMaxResultChunkBytes ||
        options.max_total_bytes == 0 ||
        options.max_total_bytes > kMaxChunkedResultTotalBytes) {
        return std::unexpected(ResultChunkError::InvalidOptions);
    }
    if (session_policy.session_id != identity.session_id) {
        return std::unexpected(ResultChunkError::SessionMismatch);
    }
    if (session_policy.version == 0 ||
        (session_policy.mode != ResultSyncMode::Preview && session_policy.mode != ResultSyncMode::Full)) {
        return std::unexpected(ResultChunkError::InvalidOptions);
    }
    if (!node_policy.allow_full_tool_results() ||
        session_policy.mode != ResultSyncMode::Full) {
        return std::unexpected(ResultChunkError::FullSyncDisabled);
    }
    for (const std::string* value : {
             &identity.session_id, &identity.tool_call_id, &identity.result_id,
             &identity.operation_id, &identity.turn_id, &identity.persisted_event_id,
             &node_policy.version()}) {
        if (!ValidIdentity(*value)) {
            return std::unexpected(ResultChunkError::InvalidIdentity);
        }
        if (SensitiveIdentity(*value, known_secrets)) {
            return std::unexpected(ResultChunkError::SensitiveIdentity);
        }
    }
    if (!saved_result.available) {
        return std::unexpected(ResultChunkError::ResultMissing);
    }
    if (saved_result.kind != ResultContentKind::Text) {
        return std::unexpected(ResultChunkError::ResultNotText);
    }
    if (!saved_result.capture_complete) {
        return std::unexpected(ResultChunkError::ResultIncomplete);
    }
    if (saved_result.text.size() > options.max_total_bytes) {
        return std::unexpected(ResultChunkError::ResultTooLarge);
    }
    if (saved_result.original_bytes.has_value() &&
        *saved_result.original_bytes != saved_result.text.size()) {
        return std::unexpected(ResultChunkError::InvalidSource);
    }
    const std::string raw_text(saved_result.text);
    if (!platform::IsValidUtf8(raw_text)) {
        return std::unexpected(ResultChunkError::InvalidUtf8);
    }
    if (HasBinaryControls(raw_text)) {
        return std::unexpected(ResultChunkError::ResultNotText);
    }

    // Redact the ENTIRE input before computing chunk boundaries so no secret
    // or multi-byte UTF-8 scalar value can ever be cut mid-way.
    std::string redacted = RedactFullText(raw_text, known_secrets);
    if (!platform::IsValidUtf8(redacted)) {
        return std::unexpected(ResultChunkError::InvalidUtf8);
    }
    if (redacted.size() > options.max_total_bytes) {
        return std::unexpected(ResultChunkError::ResultTooLarge);
    }

    auto ranges = BuildUtf8ChunkRanges(redacted, options.chunk_max_bytes);
    if (ranges.empty()) {
        return std::unexpected(ResultChunkError::InvalidUtf8);
    }

    ChunkReader reader;
    reader.identity_ = identity;
    reader.policy_version_ = node_policy.version();
    reader.session_policy_version_ = session_policy.version;
    reader.original_bytes_ = raw_text.size();
    reader.redacted_ = (redacted != raw_text);
    reader.total_sha256_ = platform::Sha256Hex(redacted);
    reader.transfer_id_ = ComputeTransferId(
        identity, reader.policy_version_, reader.session_policy_version_,
        reader.total_sha256_, options.chunk_max_bytes);
    reader.redacted_text_ = std::move(redacted);
    reader.ranges_ = std::move(ranges);
    return reader;
}

std::expected<ResultChunk, ResultChunkError> ChunkReader::ReadChunk(
    std::size_t chunk_index,
    const NodeResultSyncPolicy& current_node_policy,
    const SessionResultSyncPolicy& current_session_policy,
    const runtime::SecretRedactor& current_secrets) const {
    auto auth = CheckFullAuthorization(
        current_node_policy, current_session_policy,
        identity_, policy_version_, session_policy_version_);
    if (!auth) {
        return std::unexpected(auth.error());
    }
    for (const std::string* value : {
             &identity_.session_id, &identity_.tool_call_id, &identity_.result_id,
             &identity_.operation_id, &identity_.turn_id, &identity_.persisted_event_id,
             &policy_version_}) {
        if (SensitiveIdentity(*value, current_secrets)) {
            return std::unexpected(ResultChunkError::SensitiveIdentity);
        }
    }
    if (RedactFullText(redacted_text_, current_secrets) != redacted_text_) {
        return std::unexpected(ResultChunkError::RedactionChanged);
    }
    if (chunk_index >= ranges_.size()) {
        return std::unexpected(ResultChunkError::ChunkIndexOutOfRange);
    }
    const auto [offset, len] = ranges_[chunk_index];
    ResultChunk chunk;
    chunk.transfer_id = transfer_id_;
    chunk.identity = identity_;
    chunk.policy_version = policy_version_;
    chunk.session_policy_version = session_policy_version_;
    chunk.chunk_index = chunk_index;
    chunk.total_chunks = ranges_.size();
    chunk.byte_offset = offset;
    chunk.total_bytes = redacted_text_.size();
    chunk.original_bytes = original_bytes_;
    chunk.redacted = redacted_;
    chunk.data = redacted_text_.substr(offset, len);
    chunk.chunk_sha256 = platform::Sha256Hex(chunk.data);
    chunk.total_sha256 = total_sha256_;
    return chunk;
}

std::expected<ResultChunk, ResultChunkError> ChunkReader::NextChunk(
    const NodeResultSyncPolicy& current_node_policy,
    const SessionResultSyncPolicy& current_session_policy,
    const runtime::SecretRedactor& current_secrets) {
    auto chunk = ReadChunk(next_index_, current_node_policy, current_session_policy, current_secrets);
    if (!chunk) {
        return std::unexpected(chunk.error());
    }
    ++next_index_;
    return chunk;
}

std::expected<ChunkReassembler, ResultChunkError> ChunkReassembler::Create(
    const ResultSyncIdentity& expected_identity,
    std::string expected_policy_version,
    std::uint64_t expected_session_policy_version,
    std::size_t max_total_bytes) {
    if (expected_session_policy_version == 0 ||
        max_total_bytes == 0 ||
        max_total_bytes > kMaxChunkedResultTotalBytes) {
        return std::unexpected(ResultChunkError::InvalidOptions);
    }
    for (const std::string* value : std::initializer_list<const std::string*>{
             &expected_identity.session_id, &expected_identity.tool_call_id,
             &expected_identity.result_id, &expected_identity.operation_id,
             &expected_identity.turn_id, &expected_identity.persisted_event_id,
             &expected_policy_version}) {
        if (!ValidIdentity(*value)) {
            return std::unexpected(ResultChunkError::InvalidIdentity);
        }
    }
    ChunkReassembler reassembler;
    reassembler.expected_identity_ = expected_identity;
    reassembler.expected_policy_version_ = std::move(expected_policy_version);
    reassembler.expected_session_policy_version_ = expected_session_policy_version;
    reassembler.max_total_bytes_ = max_total_bytes;
    return reassembler;
}

std::expected<void, ResultChunkError> ChunkReassembler::AcceptChunk(
    const ResultChunk& chunk,
    const NodeResultSyncPolicy& current_node_policy,
    const SessionResultSyncPolicy& current_session_policy) {
    auto auth = CheckFullAuthorization(
        current_node_policy, current_session_policy,
        expected_identity_, expected_policy_version_, expected_session_policy_version_);
    if (!auth) {
        return std::unexpected(auth.error());
    }
    if (chunk.identity != expected_identity_) {
        return std::unexpected(ResultChunkError::SessionMismatch);
    }
    if (chunk.policy_version != expected_policy_version_ ||
        chunk.session_policy_version != expected_session_policy_version_) {
        return std::unexpected(ResultChunkError::PolicyChanged);
    }
    if (!ValidIdentity(chunk.transfer_id) ||
        chunk.total_chunks == 0 ||
        chunk.total_bytes > max_total_bytes_ ||
        !IsLowerHex64(chunk.chunk_sha256) ||
        !IsLowerHex64(chunk.total_sha256)) {
        return std::unexpected(ResultChunkError::InvalidChunkRecord);
    }
    if (!platform::IsValidUtf8(chunk.data)) {
        return std::unexpected(ResultChunkError::InvalidUtf8);
    }
    if (HasBinaryControls(chunk.data)) {
        return std::unexpected(ResultChunkError::ResultNotText);
    }
    if (platform::Sha256Hex(chunk.data) != chunk.chunk_sha256) {
        return std::unexpected(ResultChunkError::DigestMismatch);
    }

    if (!started_) {
        if (chunk.chunk_index != 0) {
            return std::unexpected(ResultChunkError::OutOfOrder);
        }
        if (chunk.byte_offset != 0) {
            return std::unexpected(ResultChunkError::TransferMismatch);
        }
        if (chunk.data.size() > chunk.total_bytes) {
            return std::unexpected(ResultChunkError::ResultTooLarge);
        }
        started_ = true;
        transfer_id_ = chunk.transfer_id;
        total_chunks_ = chunk.total_chunks;
        total_bytes_ = chunk.total_bytes;
        original_bytes_ = chunk.original_bytes;
        redacted_ = chunk.redacted;
        total_sha256_ = chunk.total_sha256;
        assembled_.reserve(total_bytes_);
    } else {
        if (chunk.transfer_id != transfer_id_ ||
            chunk.total_chunks != total_chunks_ ||
            chunk.total_bytes != total_bytes_ ||
            chunk.original_bytes != original_bytes_ ||
            chunk.redacted != redacted_ ||
            chunk.total_sha256 != total_sha256_) {
            return std::unexpected(ResultChunkError::TransferMismatch);
        }
        if (chunk.chunk_index < next_index_) {
            return std::unexpected(ResultChunkError::DuplicateChunk);
        }
        if (chunk.chunk_index > next_index_) {
            return std::unexpected(ResultChunkError::OutOfOrder);
        }
        if (chunk.byte_offset != assembled_.size()) {
            return std::unexpected(ResultChunkError::TransferMismatch);
        }
    }

    if (assembled_.size() > total_bytes_ ||
        chunk.data.size() > total_bytes_ - assembled_.size() ||
        chunk.data.size() > max_total_bytes_ - assembled_.size()) {
        return std::unexpected(ResultChunkError::ResultTooLarge);
    }
    if (chunk.chunk_index + 1 == total_chunks_ &&
        assembled_.size() + chunk.data.size() != total_bytes_) {
        return std::unexpected(ResultChunkError::TransferMismatch);
    }

    assembled_.append(chunk.data);
    ++next_index_;
    return {};
}

std::expected<AssembledToolResult, ResultChunkError> ChunkReassembler::Finalize() const {
    if (!is_complete()) {
        return std::unexpected(ResultChunkError::IncompleteTransfer);
    }
    if (assembled_.size() != total_bytes_) {
        return std::unexpected(ResultChunkError::TransferMismatch);
    }
    if (!platform::IsValidUtf8(assembled_)) {
        return std::unexpected(ResultChunkError::InvalidUtf8);
    }
    if (platform::Sha256Hex(assembled_) != total_sha256_) {
        return std::unexpected(ResultChunkError::DigestMismatch);
    }
    AssembledToolResult result;
    result.transfer_id = transfer_id_;
    result.identity = expected_identity_;
    result.policy_version = expected_policy_version_;
    result.session_policy_version = expected_session_policy_version_;
    result.text = assembled_;
    result.total_bytes = total_bytes_;
    result.original_bytes = original_bytes_;
    result.redacted = redacted_;
    result.total_sha256 = total_sha256_;
    return result;
}

}  // namespace lubancode::remote
