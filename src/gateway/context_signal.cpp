#include "gateway/context_signal.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <utility>

#include <nlohmann/json.hpp>

#include "platform/paths.hpp"
#include "platform/sha256.hpp"

namespace lubancode::gateway {

namespace {

constexpr const char* kTypeSignalIngested = "signal.ingested";

bool IsAsciiSpace(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

std::string TrimAscii(std::string_view text) {
    while (!text.empty() && IsAsciiSpace(text.front())) {
        text.remove_prefix(1);
    }
    while (!text.empty() && IsAsciiSpace(text.back())) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

std::string StripUnsafeControlChars(std::string_view text, bool preserve_newlines) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char ch : text) {
        if (ch == '\0') {
            continue;
        }
        if (ch < 0x20u) {
            if (preserve_newlines && (ch == '\n' || ch == '\t')) {
                out.push_back(static_cast<char>(ch));
            } else if (ch == '\r') {
                continue;
            } else {
                out.push_back(' ');
            }
            continue;
        }
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

std::string TruncateUtf8Safe(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) {
        return std::string(text);
    }
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(text.substr(0, cut));
}

std::string ToLowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char ch : text) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

bool IsValidSourceId(std::string_view id) {
    if (id.empty() || id.size() > kMaxSignalSourceIdBytes) {
        return false;
    }
    for (unsigned char ch : id) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string GetJsonString(const nlohmann::json& json, const char* key) {
    if (!json.is_object() || !json.contains(key) || !json[key].is_string()) {
        return std::string();
    }
    return json[key].get<std::string>();
}

std::int64_t GetJsonInt(const nlohmann::json& json, const char* key) {
    if (!json.is_object() || !json.contains(key) || !json[key].is_number_integer()) {
        return 0;
    }
    return json[key].get<std::int64_t>();
}

std::vector<std::string> GetJsonStringArray(const nlohmann::json& json, const char* key) {
    std::vector<std::string> out;
    if (!json.is_object() || !json.contains(key) || !json[key].is_array()) {
        return out;
    }
    for (const auto& item : json[key]) {
        if (item.is_string()) {
            out.push_back(item.get<std::string>());
        }
    }
    return out;
}

std::string ComputeSignalContentHash(const ContextSignal& signal) {
    std::string canonical;
    canonical.reserve(signal.title.size() + signal.summary.size() + signal.pointer.size() + 3);
    canonical.append(signal.title);
    canonical.push_back('\n');
    canonical.append(signal.summary);
    canonical.push_back('\n');
    canonical.append(signal.pointer);
    return platform::Sha256Hex(canonical);
}

std::string ComputeSignalId(const ContextSignal& signal) {
    std::string seed = ToString(signal.source_kind);
    seed.push_back('|');
    seed.append(signal.source_id);
    seed.push_back('|');
    if (!signal.external_id.empty()) {
        seed.append(signal.external_id);
    } else {
        seed.append(signal.content_sha256);
        seed.push_back('|');
        seed.append(std::to_string(signal.observed_at_ms));
    }
    return "sig-" + platform::Sha256Hex(seed).substr(0, 16);
}

nlohmann::json SignalToJson(const ContextSignal& signal) {
    nlohmann::json j;
    j["type"] = kTypeSignalIngested;
    j["signalId"] = signal.signal_id;
    j["sourceKind"] = ToString(signal.source_kind);
    j["sourceId"] = signal.source_id;
    j["externalId"] = signal.external_id;
    j["title"] = signal.title;
    j["summary"] = signal.summary;
    j["pointer"] = signal.pointer;
    j["tags"] = signal.tags;
    j["sensitivity"] = ToString(signal.sensitivity);
    j["observedAtMs"] = signal.observed_at_ms;
    j["ingestedAtMs"] = signal.ingested_at_ms;
    j["contentSha256"] = signal.content_sha256;
    return j;
}

}  // namespace

std::string ToString(SignalSourceKind kind) {
    switch (kind) {
        case SignalSourceKind::Manual:
            return "manual";
        case SignalSourceKind::LocalFile:
            return "local_file";
        case SignalSourceKind::Calendar:
            return "calendar";
        case SignalSourceKind::Channel:
            return "channel";
        case SignalSourceKind::Memory:
            return "memory";
        case SignalSourceKind::Mcp:
            return "mcp";
        case SignalSourceKind::Webhook:
            return "webhook";
        case SignalSourceKind::Custom:
            return "custom";
    }
    return "custom";
}

bool ParseSignalSourceKind(std::string_view text, SignalSourceKind& out) {
    const std::string lower = ToLowerAscii(TrimAscii(text));
    if (lower == "manual") {
        out = SignalSourceKind::Manual;
        return true;
    }
    if (lower == "local_file" || lower == "localfile") {
        out = SignalSourceKind::LocalFile;
        return true;
    }
    if (lower == "calendar") {
        out = SignalSourceKind::Calendar;
        return true;
    }
    if (lower == "channel") {
        out = SignalSourceKind::Channel;
        return true;
    }
    if (lower == "memory") {
        out = SignalSourceKind::Memory;
        return true;
    }
    if (lower == "mcp") {
        out = SignalSourceKind::Mcp;
        return true;
    }
    if (lower == "webhook") {
        out = SignalSourceKind::Webhook;
        return true;
    }
    if (lower == "custom") {
        out = SignalSourceKind::Custom;
        return true;
    }
    return false;
}

std::string ToString(SignalSensitivity sensitivity) {
    switch (sensitivity) {
        case SignalSensitivity::Public:
            return "public";
        case SignalSensitivity::Internal:
            return "internal";
        case SignalSensitivity::Private:
            return "private";
        case SignalSensitivity::Secret:
            return "secret";
    }
    return "internal";
}

bool ParseSignalSensitivity(std::string_view text, SignalSensitivity& out) {
    const std::string lower = ToLowerAscii(TrimAscii(text));
    if (lower == "public") {
        out = SignalSensitivity::Public;
        return true;
    }
    if (lower == "internal") {
        out = SignalSensitivity::Internal;
        return true;
    }
    if (lower == "private") {
        out = SignalSensitivity::Private;
        return true;
    }
    if (lower == "secret") {
        out = SignalSensitivity::Secret;
        return true;
    }
    return false;
}

bool ValidateAndNormalizeSignal(ContextSignal& signal, std::string* error) {
    signal.source_id = ToLowerAscii(TrimAscii(StripUnsafeControlChars(signal.source_id, false)));
    if (!IsValidSourceId(signal.source_id)) {
        if (error != nullptr) {
            *error = "signal.invalid: source_id must be 1..64 chars of [a-z0-9._-]";
        }
        return false;
    }

    signal.external_id = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(signal.external_id, false)), kMaxSignalExternalIdBytes);
    signal.title = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(signal.title, false)), kMaxSignalTitleBytes);
    signal.summary = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(signal.summary, true)), kMaxSignalSummaryBytes);
    signal.pointer = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(signal.pointer, false)), kMaxSignalPointerBytes);

    if (signal.title.empty() && signal.summary.empty()) {
        if (error != nullptr) {
            *error = "signal.invalid: title and summary cannot both be empty";
        }
        return false;
    }
    if (signal.title.empty()) {
        const auto nl = signal.summary.find('\n');
        const std::string_view first_line =
            (nl == std::string::npos) ? std::string_view(signal.summary)
                                      : std::string_view(signal.summary).substr(0, nl);
        signal.title = TruncateUtf8Safe(first_line, kMaxSignalTitleBytes);
    }

    // 标签去重、转小写、排序并封顶。
    std::set<std::string> deduped;
    for (const auto& raw_tag : signal.tags) {
        std::string tag = ToLowerAscii(TrimAscii(StripUnsafeControlChars(raw_tag, false)));
        tag = TruncateUtf8Safe(tag, kMaxSignalTagBytes);
        if (!tag.empty()) {
            deduped.insert(std::move(tag));
        }
        if (deduped.size() >= kMaxSignalTags) {
            break;
        }
    }
    signal.tags.assign(deduped.begin(), deduped.end());

    signal.content_sha256 = ComputeSignalContentHash(signal);
    if (signal.signal_id.empty()) {
        signal.signal_id = ComputeSignalId(signal);
    } else {
        signal.signal_id = TrimAscii(StripUnsafeControlChars(signal.signal_id, false));
        if (signal.signal_id.empty() || signal.signal_id.size() > 80) {
            if (error != nullptr) {
                *error = "signal.invalid: signal_id length out of bounds";
            }
            return false;
        }
    }
    return true;
}

std::string BuildSignalDigestForPrompt(const std::vector<ContextSignal>& signals,
                                       SignalSensitivity max_sensitivity,
                                       std::size_t max_bytes) {
    if (max_bytes == 0) {
        return std::string();
    }
    std::string out;
    std::size_t included = 0;
    for (const auto& sig : signals) {
        if (!IsAllowedForEgress(sig.sensitivity, max_sensitivity)) {
            continue;
        }
        std::string block;
        block.append("- [");
        block.append(ToString(sig.source_kind));
        block.push_back('/');
        block.append(sig.source_id);
        block.append("] ");
        block.append(sig.title);
        if (!sig.summary.empty() && sig.summary != sig.title) {
            block.append("\n  ");
            block.append(TruncateUtf8Safe(sig.summary, 300));
        }
        if (!sig.pointer.empty()) {
            block.append("\n  ref: ");
            block.append(sig.pointer);
        }
        block.push_back('\n');

        if (out.size() + block.size() > max_bytes) {
            if (included == 0) {
                return TruncateUtf8Safe(block, max_bytes);
            }
            break;
        }
        out.append(block);
        ++included;
    }
    return out;
}

ContextSignalStore::OpenResult ContextSignalStore::Open(const std::filesystem::path& log_path) {
    Close();
    OpenResult result;
    log_path_ = log_path;
    signals_.clear();
    broken_ = false;

    std::error_code ec;
    if (std::filesystem::exists(log_path_, ec)) {
        std::ifstream stream(log_path_, std::ios::binary);
        if (!stream) {
            result.error = "signal.io_failed: cannot open " + platform::PathToUtf8(log_path_);
            return result;
        }
        std::string line;
        while (std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            ApplyRecord(line, result.replayed_lines, result.corrupt_lines);
        }
    }

    open_ = true;
    result.ok = true;
    return result;
}

void ContextSignalStore::Close() {
    if (writer_.has_value()) {
        writer_->Close();
        writer_.reset();
    }
    open_ = false;
}

bool ContextSignalStore::EnsureWriterOpen() {
    if (!open_ || broken_) {
        return false;
    }
    if (writer_.has_value()) {
        return true;
    }
    std::error_code ec;
    if (log_path_.has_parent_path()) {
        std::filesystem::create_directories(log_path_.parent_path(), ec);
    }
    auto opened = trajectory::JournalWriter::Open(log_path_,
                                                  trajectory::JournalWriter::OpenMode::Append);
    if (!opened.has_value()) {
        broken_ = true;
        return false;
    }
    writer_ = std::move(*opened);
    return true;
}

bool ContextSignalStore::AppendLinePowerLoss(const std::string& line) {
    if (!EnsureWriterOpen()) {
        return false;
    }
    if (!writer_->AppendLine(line, trajectory::Durability::PowerLoss)) {
        broken_ = true;
        return false;
    }
    return true;
}

void ContextSignalStore::ApplyRecord(const std::string& line,
                                     std::uint64_t& replayed,
                                     std::uint64_t& corrupt) {
    const nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        ++corrupt;
        return;
    }
    const std::string type = GetJsonString(j, "type");
    if (type != kTypeSignalIngested) {
        // 前向兼容:跳过未知行。
        return;
    }

    ContextSignal sig;
    sig.signal_id = GetJsonString(j, "signalId");
    const std::string kind_text = GetJsonString(j, "sourceKind");
    if (!kind_text.empty()) {
        (void)ParseSignalSourceKind(kind_text, sig.source_kind);
    }
    sig.source_id = GetJsonString(j, "sourceId");
    sig.external_id = GetJsonString(j, "externalId");
    sig.title = GetJsonString(j, "title");
    sig.summary = GetJsonString(j, "summary");
    sig.pointer = GetJsonString(j, "pointer");
    sig.tags = GetJsonStringArray(j, "tags");
    const std::string sens_text = GetJsonString(j, "sensitivity");
    if (!sens_text.empty()) {
        (void)ParseSignalSensitivity(sens_text, sig.sensitivity);
    }
    sig.observed_at_ms = GetJsonInt(j, "observedAtMs");
    sig.ingested_at_ms = GetJsonInt(j, "ingestedAtMs");
    sig.content_sha256 = GetJsonString(j, "contentSha256");

    if (sig.signal_id.empty() || sig.source_id.empty() ||
        (sig.title.empty() && sig.summary.empty())) {
        ++corrupt;
        return;
    }
    if (sig.content_sha256.empty()) {
        sig.content_sha256 = ComputeSignalContentHash(sig);
    }

    signals_[sig.signal_id] = std::move(sig);
    ++replayed;
}

ContextSignalStore::IngestResult ContextSignalStore::Ingest(ContextSignal signal,
                                                            std::int64_t now_ms) {
    IngestResult result;
    if (!open_) {
        result.error = "signal.store_closed: store is not open";
        return result;
    }
    if (broken_) {
        result.error = "signal.store_broken: ledger write previously failed";
        return result;
    }
    if (signal.observed_at_ms <= 0) {
        signal.observed_at_ms = now_ms;
    }
    signal.ingested_at_ms = now_ms;

    if (!ValidateAndNormalizeSignal(signal, &result.error)) {
        return result;
    }

    const auto existing_it = signals_.find(signal.signal_id);
    if (existing_it != signals_.end()) {
        if (existing_it->second.content_sha256 == signal.content_sha256) {
            result.status = IngestStatus::Duplicate;
            result.signal_id = existing_it->second.signal_id;
            result.stored = existing_it->second;
            return result;
        }
        if (!AppendLinePowerLoss(SignalToJson(signal).dump())) {
            result.error = "signal.io_failed: append failed";
            return result;
        }
        result.status = IngestStatus::Updated;
        result.signal_id = signal.signal_id;
        signals_[signal.signal_id] = signal;
        result.stored = std::move(signal);
        return result;
    }

    if (!AppendLinePowerLoss(SignalToJson(signal).dump())) {
        result.error = "signal.io_failed: append failed";
        return result;
    }
    result.status = IngestStatus::Added;
    result.signal_id = signal.signal_id;
    signals_[signal.signal_id] = signal;
    result.stored = std::move(signal);
    return result;
}

std::optional<ContextSignal> ContextSignalStore::Find(std::string_view signal_id) const {
    const auto it = signals_.find(std::string(signal_id));
    if (it == signals_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<ContextSignal> ContextSignalStore::ListRecent(
    std::size_t limit,
    std::optional<SignalSourceKind> source_filter,
    SignalSensitivity max_sensitivity) const {
    std::vector<ContextSignal> items;
    if (limit == 0) {
        return items;
    }
    items.reserve(signals_.size());
    for (const auto& [_, sig] : signals_) {
        if (source_filter.has_value() && sig.source_kind != *source_filter) {
            continue;
        }
        if (!IsAllowedForEgress(sig.sensitivity, max_sensitivity)) {
            continue;
        }
        items.push_back(sig);
    }
    std::sort(items.begin(), items.end(), [](const ContextSignal& a, const ContextSignal& b) {
        if (a.observed_at_ms != b.observed_at_ms) {
            return a.observed_at_ms > b.observed_at_ms;
        }
        if (a.ingested_at_ms != b.ingested_at_ms) {
            return a.ingested_at_ms > b.ingested_at_ms;
        }
        return a.signal_id < b.signal_id;
    });
    if (items.size() > limit) {
        items.resize(limit);
    }
    return items;
}

std::vector<ContextSignal> ContextSignalStore::ListSince(
    std::int64_t since_ms,
    std::size_t limit,
    SignalSensitivity max_sensitivity) const {
    std::vector<ContextSignal> items;
    if (limit == 0) {
        return items;
    }
    for (const auto& [_, sig] : signals_) {
        if (sig.ingested_at_ms < since_ms) {
            continue;
        }
        if (!IsAllowedForEgress(sig.sensitivity, max_sensitivity)) {
            continue;
        }
        items.push_back(sig);
    }
    std::sort(items.begin(), items.end(), [](const ContextSignal& a, const ContextSignal& b) {
        if (a.ingested_at_ms != b.ingested_at_ms) {
            return a.ingested_at_ms < b.ingested_at_ms;
        }
        return a.signal_id < b.signal_id;
    });
    if (items.size() > limit) {
        items.resize(limit);
    }
    return items;
}

}  // namespace lubancode::gateway
