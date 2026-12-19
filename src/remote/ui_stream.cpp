#include "remote/ui_stream.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#include "platform/paths.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "privacy/secret_scan.hpp"
#include "runtime/secret_resolver.hpp"

namespace lubancode::remote {
namespace {

constexpr const char* kUiStreamSchema = "lubancore.ui-stream.jsonl.v1";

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

bool IsForbiddenPayloadKey(std::string_view key) {
    static constexpr std::string_view kForbidden[] = {
        "system",        "system_prompt", "systemPrompt",
        "reasoning",     "thinking",      "signature",
        "tool_args",     "toolArgs",      "raw",
        "model_request", "modelRequest",  "line_json",
        "lineJson",      "line_hash",     "lineHash",
        "env",           "credentials",   "private_key",
        "privateKey",
    };
    return std::any_of(std::begin(kForbidden), std::end(kForbidden),
                       [key](std::string_view item) { return item == key; });
}

bool HasForbiddenKeysRecursive(const nlohmann::json& value) {
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (IsForbiddenPayloadKey(it.key())) {
                return true;
            }
            if (HasForbiddenKeysRecursive(it.value())) {
                return true;
            }
        }
    } else if (value.is_array()) {
        for (const auto& item : value) {
            if (HasForbiddenKeysRecursive(item)) {
                return true;
            }
        }
    }
    return false;
}

std::string RedactTextConservative(std::string_view text, const runtime::SecretRedactor& secrets) {
    const auto hits = privacy::ScanSecrets(text);
    if (std::any_of(hits.begin(), hits.end(), [](const privacy::SecretHit& hit) {
            return hit.kind == privacy::SecretKind::PrivateKey;
        })) {
        return "[REDACTED:private_key]";
    }
    const std::string known_redacted = secrets.Redact(text);
    if (!hits.empty() && known_redacted != text) {
        return "[REDACTED]";
    }
    return hits.empty() ? known_redacted : privacy::RedactSecrets(text);
}

std::expected<nlohmann::json, UiStreamError> SanitizePayloadRecursive(
    const nlohmann::json& value, const runtime::SecretRedactor& secrets) {
    if (value.is_string()) {
        const std::string& raw = value.get_ref<const std::string&>();
        if (!platform::IsValidUtf8(raw)) {
            return std::unexpected(UiStreamError::InvalidUtf8);
        }
        if (HasBinaryControls(raw)) {
            return std::unexpected(UiStreamError::InvalidPayload);
        }
        std::string redacted = RedactTextConservative(raw, secrets);
        if (!platform::IsValidUtf8(redacted)) {
            return std::unexpected(UiStreamError::InvalidUtf8);
        }
        return nlohmann::json(std::move(redacted));
    }
    if (value.is_object()) {
        nlohmann::json out = nlohmann::json::object();
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!platform::IsValidUtf8(it.key()) || HasBinaryControls(it.key())) {
                return std::unexpected(UiStreamError::InvalidPayload);
            }
            if (SensitiveIdentity(it.key(), secrets)) {
                return std::unexpected(UiStreamError::SensitiveIdentity);
            }
            auto child = SanitizePayloadRecursive(it.value(), secrets);
            if (!child) {
                return std::unexpected(child.error());
            }
            out[it.key()] = std::move(*child);
        }
        return out;
    }
    if (value.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : value) {
            auto child = SanitizePayloadRecursive(item, secrets);
            if (!child) {
                return std::unexpected(child.error());
            }
            out.push_back(std::move(*child));
        }
        return out;
    }
    return value;
}

bool JsonStrEq(const nlohmann::json& value, std::string_view expected) noexcept {
    return value.is_string() && value.get_ref<const std::string&>() == expected;
}

std::string DigestEnvelope(const nlohmann::json& body) {
    return platform::Sha256Hex(body.dump());
}

nlohmann::json MakeEnvelopeLine(nlohmann::json body) {
    const std::string sha = DigestEnvelope(body);
    return nlohmann::json{
        {"schema", kUiStreamSchema},
        {"body", std::move(body)},
        {"sha256", sha},
    };
}

}  // namespace

std::string_view UiStreamErrorCode(UiStreamError error) {
    switch (error) {
        case UiStreamError::InvalidIdentity: return "ui_stream_invalid_identity";
        case UiStreamError::SensitiveIdentity: return "ui_stream_sensitive_identity";
        case UiStreamError::InvalidRecordType: return "ui_stream_invalid_record_type";
        case UiStreamError::InvalidPayload: return "ui_stream_invalid_payload";
        case UiStreamError::PayloadTooLarge: return "ui_stream_payload_too_large";
        case UiStreamError::InvalidUtf8: return "ui_stream_invalid_utf8";
        case UiStreamError::InvalidSourceCursor: return "ui_stream_invalid_source_cursor";
        case UiStreamError::Conflict: return "ui_stream_conflict";
        case UiStreamError::IoError: return "ui_stream_io_error";
        case UiStreamError::CorruptedTail: return "ui_stream_corrupted_tail";
        case UiStreamError::CorruptedStore: return "ui_stream_corrupted_store";
        case UiStreamError::UnknownStream: return "ui_stream_unknown_stream";
        case UiStreamError::NotInitialized: return "ui_stream_not_initialized";
    }
    return "ui_stream_invalid_error";
}

bool IsAllowedUiRecordType(std::string_view record_type) {
    static constexpr std::string_view kAllowed[] = {
        "user_message",
        "assistant_message",
        "tool_card",
        "tool_result_preview",
        "tool_result_chunk",
        "approval_request",
        "approval_decision",
        "session_status",
        "experiment_status",
        "usage_snapshot",
        "error",
        "stream_generation",
    };
    return std::any_of(std::begin(kAllowed), std::end(kAllowed),
                       [record_type](std::string_view item) { return item == record_type; });
}

nlohmann::json UiStreamRecord::ToJson() const {
    return nlohmann::json{
        {"nodeId", node_id},
        {"sessionId", session_id},
        {"uiStreamId", ui_stream_id},
        {"uiSeq", ui_seq},
        {"sourceCursor", source_cursor},
        {"sourceId", source_id},
        {"policyVersion", policy_version},
        {"recordType", record_type},
        {"payload", payload},
        {"recordSha256", record_sha256},
    };
}

std::string UiStreamLedger::ComputeRecordDigest(const UiStreamRecord& record) {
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

std::string UiStreamLedger::MakeStreamId(
    std::string_view node_id,
    std::string_view session_id,
    std::uint64_t generation) {
    std::string seed;
    seed.reserve(node_id.size() + session_id.size() + 32);
    seed.append(node_id);
    seed.push_back('|');
    seed.append(session_id);
    seed.push_back('|');
    seed.append(std::to_string(generation));
    return "uis-" + platform::Sha256Hex(seed).substr(0, 16) + "-g" + std::to_string(generation);
}

std::expected<void, UiStreamError> UiStreamLedger::AppendLine(const nlohmann::json& line_obj) {
    const std::string line = line_obj.dump();
    if (line.size() > kMaxUiStreamLineBytes) {
        return std::unexpected(UiStreamError::PayloadTooLarge);
    }
    const auto io_path = platform::FileIoPath(ledger_path_);
    if (io_path.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(io_path.parent_path(), ec);
        if (ec) {
            return std::unexpected(UiStreamError::IoError);
        }
    }
    std::ofstream out(io_path, std::ios::app | std::ios::binary);
    if (!out.is_open()) {
        return std::unexpected(UiStreamError::IoError);
    }
    out.write(line.data(), static_cast<std::streamsize>(line.size()));
    out.put('\n');
    out.flush();
    if (!out.good()) {
        return std::unexpected(UiStreamError::IoError);
    }
    return {};
}

std::expected<UiStreamLedger, UiStreamError> UiStreamLedger::Open(
    const UiStreamOpenOptions& options,
    const runtime::SecretRedactor& secrets) {
    if (options.ledger_path.empty()) {
        return std::unexpected(UiStreamError::IoError);
    }
    if (!ValidIdentity(options.node_id) ||
        !ValidIdentity(options.session_id) ||
        !ValidIdentity(options.policy_version)) {
        return std::unexpected(UiStreamError::InvalidIdentity);
    }
    if (SensitiveIdentity(options.node_id, secrets) ||
        SensitiveIdentity(options.session_id, secrets) ||
        SensitiveIdentity(options.policy_version, secrets)) {
        return std::unexpected(UiStreamError::SensitiveIdentity);
    }

    UiStreamLedger ledger;
    ledger.ledger_path_ = options.ledger_path;
    ledger.node_id_ = options.node_id;
    ledger.session_id_ = options.session_id;
    ledger.retained_from_ui_seq_ = options.retained_from_ui_seq;

    const auto io_path = platform::FileIoPath(options.ledger_path);
    std::error_code exists_ec;
    const bool exists = std::filesystem::exists(io_path, exists_ec);
    if (exists_ec) {
        return std::unexpected(UiStreamError::IoError);
    }

    if (exists) {
        std::ifstream in(io_path, std::ios::binary);
        if (!in.is_open()) {
            return std::unexpected(UiStreamError::IoError);
        }
        std::string contents((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (in.bad()) {
            return std::unexpected(UiStreamError::IoError);
        }

        if (!contents.empty()) {
            // Every committed JSONL entry must end with '\n'. A non-newline tail
            // indicates a truncated or partially written record.
            if (contents.back() != '\n') {
                return std::unexpected(UiStreamError::CorruptedTail);
            }

            std::vector<std::string_view> lines;
            std::size_t pos = 0;
            while (pos < contents.size()) {
                const std::size_t nl = contents.find('\n', pos);
                if (nl == std::string::npos) {
                    return std::unexpected(UiStreamError::CorruptedTail);
                }
                std::string_view line(contents.data() + pos, nl - pos);
                if (!line.empty() && line.back() == '\r') {
                    line.remove_suffix(1);
                }
                if (line.empty()) {
                    const bool is_last = (nl + 1 == contents.size());
                    return std::unexpected(is_last ? UiStreamError::CorruptedTail
                                                   : UiStreamError::CorruptedStore);
                }
                lines.push_back(line);
                pos = nl + 1;
            }

            for (std::size_t i = 0; i < lines.size(); ++i) {
                const bool is_last = (i + 1 == lines.size());
                const auto bad_line = [is_last] {
                    return std::unexpected(is_last ? UiStreamError::CorruptedTail
                                                   : UiStreamError::CorruptedStore);
                };
                if (lines[i].size() > kMaxUiStreamLineBytes) {
                    return bad_line();
                }
                const auto env = nlohmann::json::parse(lines[i], nullptr, false);
                if (!env.is_object() || env.size() != 3 ||
                    !env.contains("schema") || !JsonStrEq(env["schema"], kUiStreamSchema) ||
                    !env.contains("body") || !env["body"].is_object() ||
                    !env.contains("sha256") || !env["sha256"].is_string()) {
                    return bad_line();
                }
                const auto& body = env["body"];
                if (DigestEnvelope(body) != env["sha256"].get_ref<const std::string&>()) {
                    return bad_line();
                }
                if (!body.contains("kind") || !body["kind"].is_string()) {
                    return bad_line();
                }
                const std::string& kind = body["kind"].get_ref<const std::string&>();
                if (kind == "generation") {
                    if (!body.contains("nodeId") || !JsonStrEq(body["nodeId"], ledger.node_id_) ||
                        !body.contains("sessionId") || !JsonStrEq(body["sessionId"], ledger.session_id_) ||
                        !body.contains("uiStreamId") || !body["uiStreamId"].is_string() ||
                        !body.contains("generation") || !body["generation"].is_number_unsigned() ||
                        !body.contains("policyVersion") || !body["policyVersion"].is_string() ||
                        !body.contains("previousUiStreamId") || !body["previousUiStreamId"].is_string() ||
                        !body.contains("startAfterUiSeq") || !body["startAfterUiSeq"].is_number_unsigned()) {
                        return bad_line();
                    }
                    UiStreamGeneration gen;
                    gen.ui_stream_id = body["uiStreamId"].get<std::string>();
                    gen.generation = body["generation"].get<std::uint64_t>();
                    gen.policy_version = body["policyVersion"].get<std::string>();
                    gen.previous_ui_stream_id = body["previousUiStreamId"].get<std::string>();
                    gen.start_after_ui_seq = body["startAfterUiSeq"].get<std::uint64_t>();
                    if (!ValidIdentity(gen.ui_stream_id) || !ValidIdentity(gen.policy_version) ||
                        gen.generation != ledger.generation_ + 1 ||
                        gen.start_after_ui_seq != ledger.last_ui_seq_ ||
                        gen.previous_ui_stream_id != ledger.current_stream_id_ ||
                        ledger.known_stream_ids_.contains(gen.ui_stream_id)) {
                        return bad_line();
                    }
                    ledger.generation_ = gen.generation;
                    ledger.current_stream_id_ = gen.ui_stream_id;
                    ledger.current_policy_version_ = gen.policy_version;
                    ledger.known_stream_ids_.insert(gen.ui_stream_id);
                    ledger.generations_.push_back(std::move(gen));
                } else if (kind == "cursor") {
                    if (!body.contains("nodeId") || !JsonStrEq(body["nodeId"], ledger.node_id_) ||
                        !body.contains("sessionId") || !JsonStrEq(body["sessionId"], ledger.session_id_) ||
                        !body.contains("sourceCursor") || !body["sourceCursor"].is_number_unsigned()) {
                        return bad_line();
                    }
                    const std::uint64_t cursor = body["sourceCursor"].get<std::uint64_t>();
                    if (cursor < ledger.source_cursor_) {
                        return bad_line();
                    }
                    ledger.source_cursor_ = cursor;
                } else if (kind == "record") {
                    if (!body.contains("nodeId") || !JsonStrEq(body["nodeId"], ledger.node_id_) ||
                        !body.contains("sessionId") || !JsonStrEq(body["sessionId"], ledger.session_id_) ||
                        !body.contains("uiStreamId") || !JsonStrEq(body["uiStreamId"], ledger.current_stream_id_) ||
                        !body.contains("uiSeq") || !body["uiSeq"].is_number_unsigned() ||
                        !body.contains("sourceCursor") || !body["sourceCursor"].is_number_unsigned() ||
                        !body.contains("sourceId") || !body["sourceId"].is_string() ||
                        !body.contains("policyVersion") || !body["policyVersion"].is_string() ||
                        !body.contains("recordType") || !body["recordType"].is_string() ||
                        !body.contains("payload") || !body["payload"].is_object() ||
                        !body.contains("recordSha256") || !body["recordSha256"].is_string()) {
                        return bad_line();
                    }
                    UiStreamRecord rec;
                    rec.node_id = body["nodeId"].get<std::string>();
                    rec.session_id = body["sessionId"].get<std::string>();
                    rec.ui_stream_id = body["uiStreamId"].get<std::string>();
                    rec.ui_seq = body["uiSeq"].get<std::uint64_t>();
                    rec.source_cursor = body["sourceCursor"].get<std::uint64_t>();
                    rec.source_id = body["sourceId"].get<std::string>();
                    rec.policy_version = body["policyVersion"].get<std::string>();
                    rec.record_type = body["recordType"].get<std::string>();
                    rec.payload = body["payload"];
                    rec.record_sha256 = body["recordSha256"].get<std::string>();
                    if (ledger.generation_ == 0 ||
                        rec.ui_seq == 0 ||
                        rec.ui_seq <= ledger.last_ui_seq_ ||
                        rec.source_cursor < ledger.source_cursor_ ||
                        !ValidIdentity(rec.source_id) ||
                        !ValidIdentity(rec.policy_version) ||
                        !IsAllowedUiRecordType(rec.record_type) ||
                        HasForbiddenKeysRecursive(rec.payload) ||
                        rec.policy_version != ledger.current_policy_version_ ||
                        ledger.source_id_index_.contains(rec.source_id) ||
                        ComputeRecordDigest(rec) != rec.record_sha256) {
                        return bad_line();
                    }
                    ledger.last_ui_seq_ = rec.ui_seq;
                    ledger.source_cursor_ = rec.source_cursor;
                    ledger.source_id_index_.emplace(rec.source_id, ledger.records_.size());
                    ledger.records_.push_back(std::move(rec));
                } else {
                    return bad_line();
                }
            }
        }
    }

    if (ledger.generation_ == 0) {
        auto gen = ledger.StartNewGeneration(options.policy_version, secrets);
        if (!gen) {
            return std::unexpected(gen.error());
        }
    }
    return ledger;
}

std::expected<std::uint64_t, UiStreamError> UiStreamLedger::AdvanceSourceCursor(
    std::uint64_t new_cursor) {
    if (generation_ == 0) {
        return std::unexpected(UiStreamError::NotInitialized);
    }
    if (new_cursor < source_cursor_) {
        return std::unexpected(UiStreamError::InvalidSourceCursor);
    }
    if (new_cursor == source_cursor_) {
        return source_cursor_;
    }
    const nlohmann::json body{
        {"kind", "cursor"},
        {"nodeId", node_id_},
        {"sessionId", session_id_},
        {"sourceCursor", new_cursor},
    };
    auto written = AppendLine(MakeEnvelopeLine(body));
    if (!written) {
        return std::unexpected(written.error());
    }
    source_cursor_ = new_cursor;
    return source_cursor_;
}

std::expected<UiStreamGeneration, UiStreamError> UiStreamLedger::StartNewGeneration(
    std::string new_policy_version,
    const runtime::SecretRedactor& secrets) {
    if (!ValidIdentity(new_policy_version)) {
        return std::unexpected(UiStreamError::InvalidIdentity);
    }
    if (SensitiveIdentity(new_policy_version, secrets)) {
        return std::unexpected(UiStreamError::SensitiveIdentity);
    }
    const std::uint64_t next_gen = generation_ + 1;
    UiStreamGeneration gen;
    gen.ui_stream_id = MakeStreamId(node_id_, session_id_, next_gen);
    gen.generation = next_gen;
    gen.policy_version = std::move(new_policy_version);
    gen.previous_ui_stream_id = current_stream_id_;
    gen.start_after_ui_seq = last_ui_seq_;

    const nlohmann::json body{
        {"kind", "generation"},
        {"nodeId", node_id_},
        {"sessionId", session_id_},
        {"uiStreamId", gen.ui_stream_id},
        {"generation", gen.generation},
        {"policyVersion", gen.policy_version},
        {"previousUiStreamId", gen.previous_ui_stream_id},
        {"startAfterUiSeq", gen.start_after_ui_seq},
    };
    auto written = AppendLine(MakeEnvelopeLine(body));
    if (!written) {
        return std::unexpected(written.error());
    }
    generation_ = gen.generation;
    current_stream_id_ = gen.ui_stream_id;
    current_policy_version_ = gen.policy_version;
    known_stream_ids_.insert(gen.ui_stream_id);
    generations_.push_back(gen);
    return gen;
}

std::expected<UiStreamRecord, UiStreamError> UiStreamLedger::Append(
    const UiStreamAppendInput& input,
    const runtime::SecretRedactor& secrets) {
    if (generation_ == 0) {
        return std::unexpected(UiStreamError::NotInitialized);
    }
    if (!ValidIdentity(input.source_id)) {
        return std::unexpected(UiStreamError::InvalidIdentity);
    }
    if (SensitiveIdentity(input.source_id, secrets)) {
        return std::unexpected(UiStreamError::SensitiveIdentity);
    }
    if (!IsAllowedUiRecordType(input.record_type)) {
        return std::unexpected(UiStreamError::InvalidRecordType);
    }
    if (!input.payload.is_object()) {
        return std::unexpected(UiStreamError::InvalidPayload);
    }
    if (HasForbiddenKeysRecursive(input.payload)) {
        return std::unexpected(UiStreamError::InvalidPayload);
    }
    auto sanitized = SanitizePayloadRecursive(input.payload, secrets);
    if (!sanitized) {
        return std::unexpected(sanitized.error());
    }
    if (sanitized->dump().size() > kMaxUiRecordPayloadBytes) {
        return std::unexpected(UiStreamError::PayloadTooLarge);
    }

    if (const auto it = source_id_index_.find(input.source_id); it != source_id_index_.end()) {
        const UiStreamRecord& existing = records_[it->second];
        if (existing.record_type == input.record_type &&
            existing.payload == *sanitized) {
            return existing;
        }
        return std::unexpected(UiStreamError::Conflict);
    }

    const std::uint64_t next_cursor = input.source_cursor.value_or(source_cursor_);
    if (next_cursor < source_cursor_) {
        return std::unexpected(UiStreamError::InvalidSourceCursor);
    }

    UiStreamRecord rec;
    rec.node_id = node_id_;
    rec.session_id = session_id_;
    rec.ui_stream_id = current_stream_id_;
    rec.ui_seq = last_ui_seq_ + 1;
    rec.source_cursor = next_cursor;
    rec.source_id = input.source_id;
    rec.policy_version = current_policy_version_;
    rec.record_type = input.record_type;
    rec.payload = std::move(*sanitized);
    rec.record_sha256 = ComputeRecordDigest(rec);

    nlohmann::json body = rec.ToJson();
    body["kind"] = "record";
    auto written = AppendLine(MakeEnvelopeLine(std::move(body)));
    if (!written) {
        return std::unexpected(written.error());
    }
    last_ui_seq_ = rec.ui_seq;
    source_cursor_ = rec.source_cursor;
    source_id_index_.emplace(rec.source_id, records_.size());
    records_.push_back(rec);
    return rec;
}

UiStreamPage UiStreamLedger::ListAfter(
    std::uint64_t after_ui_seq,
    std::size_t max_records) const {
    const std::size_t limit = std::min(max_records, kMaxUiStreamPageLimit);
    UiStreamPage page;
    page.node_id = node_id_;
    page.session_id = session_id_;
    page.ui_stream_id = current_stream_id_;
    page.policy_version = current_policy_version_;
    page.last_ui_seq = last_ui_seq_;

    if (!records_.empty()) {
        page.earliest_available_ui_seq = records_.front().ui_seq;
        const std::uint64_t effective_floor = std::max(page.earliest_available_ui_seq, retained_from_ui_seq_);
        if (effective_floor > 1 && after_ui_seq < effective_floor - 1) {
            page.history_gap = true;
            page.earliest_available_ui_seq = effective_floor;
        }
    } else if (retained_from_ui_seq_ > 1 && after_ui_seq < retained_from_ui_seq_ - 1) {
        page.history_gap = true;
        page.earliest_available_ui_seq = retained_from_ui_seq_;
    }

    if (limit == 0) {
        page.has_more = std::any_of(records_.begin(), records_.end(),
                                    [after_ui_seq](const UiStreamRecord& rec) {
                                        return rec.ui_seq > after_ui_seq;
                                    });
        return page;
    }

    for (const auto& rec : records_) {
        if (rec.ui_seq <= after_ui_seq) {
            continue;
        }
        if (page.records.size() >= limit) {
            page.has_more = true;
            break;
        }
        page.records.push_back(rec);
    }
    return page;
}

std::expected<UiStreamPage, UiStreamError> UiStreamLedger::ListAfterForStream(
    std::string_view ui_stream_id,
    std::uint64_t after_ui_seq,
    std::size_t max_records) const {
    if (!known_stream_ids_.contains(std::string(ui_stream_id))) {
        return std::unexpected(UiStreamError::UnknownStream);
    }
    const std::size_t limit = std::min(max_records, kMaxUiStreamPageLimit);
    UiStreamPage page;
    page.node_id = node_id_;
    page.session_id = session_id_;
    page.ui_stream_id = std::string(ui_stream_id);
    for (const auto& gen : generations_) {
        if (gen.ui_stream_id == ui_stream_id) {
            page.policy_version = gen.policy_version;
            break;
        }
    }
    page.last_ui_seq = last_ui_seq_;

    for (const auto& rec : records_) {
        if (rec.ui_stream_id != ui_stream_id) {
            continue;
        }
        if (page.earliest_available_ui_seq == 0) {
            page.earliest_available_ui_seq = rec.ui_seq;
        }
        if (rec.ui_seq <= after_ui_seq) {
            continue;
        }
        if (limit == 0 || page.records.size() >= limit) {
            page.has_more = true;
            break;
        }
        page.records.push_back(rec);
    }
    return page;
}

}  // namespace lubancode::remote
