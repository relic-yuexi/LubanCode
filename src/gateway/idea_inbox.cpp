#include "gateway/idea_inbox.hpp"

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

constexpr const char* kTypeIdeaProposed = "idea.proposed";
constexpr const char* kTypeIdeaTransitioned = "idea.transitioned";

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

std::uint64_t GetJsonUint(const nlohmann::json& json, const char* key) {
    const std::int64_t val = GetJsonInt(json, key);
    return val > 0 ? static_cast<std::uint64_t>(val) : 0;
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

std::string ComputeDefaultDedupeKey(const IdeaCard& idea) {
    std::string seed = ToString(idea.trigger_kind);
    seed.push_back('|');
    seed.append(ToLowerAscii(idea.title));
    for (const auto& sid : idea.source_signal_ids) {
        seed.push_back('|');
        seed.append(sid);
    }
    return "dk-" + platform::Sha256Hex(seed).substr(0, 24);
}

std::string ComputeIdeaId(std::string_view dedupe_key) {
    return "idea-" + platform::Sha256Hex(dedupe_key).substr(0, 16);
}

nlohmann::json IdeaProposedToJson(const IdeaCard& idea) {
    nlohmann::json j;
    j["type"] = kTypeIdeaProposed;
    j["ideaId"] = idea.idea_id;
    j["title"] = idea.title;
    j["summary"] = idea.summary;
    j["proposedPrompt"] = idea.proposed_prompt;
    j["disclosureHint"] = idea.disclosure_hint;
    j["triggerKind"] = ToString(idea.trigger_kind);
    j["riskLevel"] = ToString(idea.risk_level);
    j["sensitivity"] = ToString(idea.sensitivity);
    j["sourceSignalIds"] = idea.source_signal_ids;
    j["dedupeKey"] = idea.dedupe_key;
    j["status"] = ToString(idea.status);
    j["revision"] = idea.revision;
    j["createdAtMs"] = idea.created_at_ms;
    j["updatedAtMs"] = idea.updated_at_ms;
    j["expiresAtMs"] = idea.expires_at_ms;
    j["snoozeUntilMs"] = idea.snooze_until_ms;
    j["acceptedJobId"] = idea.accepted_job_id;
    j["decisionReason"] = idea.decision_reason;
    return j;
}

nlohmann::json IdeaTransitionToJson(const IdeaCard& idea) {
    nlohmann::json j;
    j["type"] = kTypeIdeaTransitioned;
    j["ideaId"] = idea.idea_id;
    j["status"] = ToString(idea.status);
    j["revision"] = idea.revision;
    j["updatedAtMs"] = idea.updated_at_ms;
    j["snoozeUntilMs"] = idea.snooze_until_ms;
    j["acceptedJobId"] = idea.accepted_job_id;
    j["decisionReason"] = idea.decision_reason;
    return j;
}

bool IsActionableStatus(IdeaStatus status) {
    return status == IdeaStatus::Pending || status == IdeaStatus::Snoozed;
}

bool IsExpiredAt(const IdeaCard& idea, std::int64_t now_ms) {
    return idea.expires_at_ms > 0 && now_ms >= idea.expires_at_ms;
}

}  // namespace

std::string ToString(IdeaStatus status) {
    switch (status) {
        case IdeaStatus::Pending:
            return "pending";
        case IdeaStatus::Accepted:
            return "accepted";
        case IdeaStatus::Dismissed:
            return "dismissed";
        case IdeaStatus::Snoozed:
            return "snoozed";
        case IdeaStatus::Expired:
            return "expired";
    }
    return "pending";
}

bool ParseIdeaStatus(std::string_view text, IdeaStatus& out) {
    const std::string lower = ToLowerAscii(TrimAscii(text));
    if (lower == "pending") {
        out = IdeaStatus::Pending;
        return true;
    }
    if (lower == "accepted") {
        out = IdeaStatus::Accepted;
        return true;
    }
    if (lower == "dismissed") {
        out = IdeaStatus::Dismissed;
        return true;
    }
    if (lower == "snoozed") {
        out = IdeaStatus::Snoozed;
        return true;
    }
    if (lower == "expired") {
        out = IdeaStatus::Expired;
        return true;
    }
    return false;
}

std::string ToString(IdeaTriggerKind kind) {
    switch (kind) {
        case IdeaTriggerKind::Schedule:
            return "schedule";
        case IdeaTriggerKind::Calendar:
            return "calendar";
        case IdeaTriggerKind::SignalEvent:
            return "signal_event";
        case IdeaTriggerKind::TaskFollowup:
            return "task_followup";
        case IdeaTriggerKind::ProgressiveDisclosure:
            return "progressive_disclosure";
    }
    return "signal_event";
}

bool ParseIdeaTriggerKind(std::string_view text, IdeaTriggerKind& out) {
    const std::string lower = ToLowerAscii(TrimAscii(text));
    if (lower == "schedule") {
        out = IdeaTriggerKind::Schedule;
        return true;
    }
    if (lower == "calendar") {
        out = IdeaTriggerKind::Calendar;
        return true;
    }
    if (lower == "signal_event" || lower == "signalevent") {
        out = IdeaTriggerKind::SignalEvent;
        return true;
    }
    if (lower == "task_followup" || lower == "taskfollowup") {
        out = IdeaTriggerKind::TaskFollowup;
        return true;
    }
    if (lower == "progressive_disclosure" || lower == "progressivedisclosure") {
        out = IdeaTriggerKind::ProgressiveDisclosure;
        return true;
    }
    return false;
}

std::string ToString(IdeaRiskLevel level) {
    switch (level) {
        case IdeaRiskLevel::ReadOnly:
            return "read_only";
        case IdeaRiskLevel::ExternalAction:
            return "external_action";
        case IdeaRiskLevel::Sensitive:
            return "sensitive";
    }
    return "read_only";
}

bool ParseIdeaRiskLevel(std::string_view text, IdeaRiskLevel& out) {
    const std::string lower = ToLowerAscii(TrimAscii(text));
    if (lower == "read_only" || lower == "readonly") {
        out = IdeaRiskLevel::ReadOnly;
        return true;
    }
    if (lower == "external_action" || lower == "externalaction") {
        out = IdeaRiskLevel::ExternalAction;
        return true;
    }
    if (lower == "sensitive") {
        out = IdeaRiskLevel::Sensitive;
        return true;
    }
    return false;
}

bool ValidateAndNormalizeIdea(IdeaCard& idea, std::string* error) {
    idea.title = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(idea.title, false)), kMaxIdeaTitleBytes);
    idea.summary = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(idea.summary, true)), kMaxIdeaSummaryBytes);
    idea.proposed_prompt = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(idea.proposed_prompt, true)), kMaxIdeaPromptBytes);
    idea.disclosure_hint = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(idea.disclosure_hint, false)), kMaxIdeaDisclosureHintBytes);
    idea.decision_reason = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(idea.decision_reason, false)), kMaxIdeaReasonBytes);

    if (idea.title.empty()) {
        if (error != nullptr) {
            *error = "idea.invalid: title cannot be empty";
        }
        return false;
    }
    if (idea.proposed_prompt.empty()) {
        if (error != nullptr) {
            *error = "idea.invalid: proposed_prompt cannot be empty";
        }
        return false;
    }

    std::set<std::string> deduped_signals;
    for (const auto& raw_sid : idea.source_signal_ids) {
        std::string sid = TrimAscii(StripUnsafeControlChars(raw_sid, false));
        if (!sid.empty()) {
            deduped_signals.insert(std::move(sid));
        }
        if (deduped_signals.size() >= kMaxIdeaSourceSignals) {
            break;
        }
    }
    idea.source_signal_ids.assign(deduped_signals.begin(), deduped_signals.end());

    idea.dedupe_key = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(idea.dedupe_key, false)), kMaxIdeaDedupeKeyBytes);
    if (idea.dedupe_key.empty()) {
        idea.dedupe_key = ComputeDefaultDedupeKey(idea);
    }

    if (idea.idea_id.empty()) {
        idea.idea_id = ComputeIdeaId(idea.dedupe_key);
    } else {
        idea.idea_id = TrimAscii(StripUnsafeControlChars(idea.idea_id, false));
        if (idea.idea_id.empty() || idea.idea_id.size() > 80) {
            if (error != nullptr) {
                *error = "idea.invalid: idea_id length out of bounds";
            }
            return false;
        }
    }
    return true;
}

std::string FormatIdeaPreviewCard(const IdeaCard& idea) {
    std::string out;
    out.append(idea.title);
    if (!idea.summary.empty()) {
        out.append("\n");
        out.append(idea.summary);
    }
    if (idea.risk_level == IdeaRiskLevel::ExternalAction) {
        out.append("\n[需确认外部操作]");
    } else if (idea.risk_level == IdeaRiskLevel::Sensitive) {
        out.append("\n[涉及私密信息，将最小化披露]");
    }
    if (!idea.disclosure_hint.empty()) {
        out.append("\n提示：");
        out.append(idea.disclosure_hint);
    }
    return out;
}

IdeaInboxStore::OpenResult IdeaInboxStore::Open(const std::filesystem::path& log_path) {
    Close();
    OpenResult result;
    log_path_ = log_path;
    ideas_.clear();
    dedupe_to_id_.clear();
    broken_ = false;

    std::error_code ec;
    if (std::filesystem::exists(log_path_, ec)) {
        std::ifstream stream(log_path_, std::ios::binary);
        if (!stream) {
            result.error = "idea.io_failed: cannot open " + platform::PathToUtf8(log_path_);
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

void IdeaInboxStore::Close() {
    if (writer_.has_value()) {
        writer_->Close();
        writer_.reset();
    }
    open_ = false;
}

bool IdeaInboxStore::EnsureWriterOpen() {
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

bool IdeaInboxStore::AppendLinePowerLoss(const std::string& line) {
    if (!EnsureWriterOpen()) {
        return false;
    }
    if (!writer_->AppendLine(line, trajectory::Durability::PowerLoss)) {
        broken_ = true;
        return false;
    }
    return true;
}

void IdeaInboxStore::ApplyRecord(const std::string& line,
                                 std::uint64_t& replayed,
                                 std::uint64_t& corrupt) {
    const nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        ++corrupt;
        return;
    }
    const std::string type = GetJsonString(j, "type");
    if (type == kTypeIdeaProposed) {
        IdeaCard card;
        card.idea_id = GetJsonString(j, "ideaId");
        card.title = GetJsonString(j, "title");
        card.summary = GetJsonString(j, "summary");
        card.proposed_prompt = GetJsonString(j, "proposedPrompt");
        card.disclosure_hint = GetJsonString(j, "disclosureHint");
        const std::string trigger_text = GetJsonString(j, "triggerKind");
        if (!trigger_text.empty()) {
            (void)ParseIdeaTriggerKind(trigger_text, card.trigger_kind);
        }
        const std::string risk_text = GetJsonString(j, "riskLevel");
        if (!risk_text.empty()) {
            (void)ParseIdeaRiskLevel(risk_text, card.risk_level);
        }
        const std::string sens_text = GetJsonString(j, "sensitivity");
        if (!sens_text.empty()) {
            (void)ParseSignalSensitivity(sens_text, card.sensitivity);
        }
        card.source_signal_ids = GetJsonStringArray(j, "sourceSignalIds");
        card.dedupe_key = GetJsonString(j, "dedupeKey");
        const std::string status_text = GetJsonString(j, "status");
        if (!status_text.empty()) {
            (void)ParseIdeaStatus(status_text, card.status);
        }
        card.revision = std::max<std::uint64_t>(1, GetJsonUint(j, "revision"));
        card.created_at_ms = GetJsonInt(j, "createdAtMs");
        card.updated_at_ms = GetJsonInt(j, "updatedAtMs");
        card.expires_at_ms = GetJsonInt(j, "expiresAtMs");
        card.snooze_until_ms = GetJsonInt(j, "snoozeUntilMs");
        card.accepted_job_id = GetJsonString(j, "acceptedJobId");
        card.decision_reason = GetJsonString(j, "decisionReason");

        if (card.idea_id.empty() || card.title.empty() || card.dedupe_key.empty()) {
            ++corrupt;
            return;
        }
        dedupe_to_id_[card.dedupe_key] = card.idea_id;
        ideas_[card.idea_id] = std::move(card);
        ++replayed;
        return;
    }

    if (type == kTypeIdeaTransitioned) {
        const std::string idea_id = GetJsonString(j, "ideaId");
        auto it = ideas_.find(idea_id);
        if (it == ideas_.end()) {
            ++corrupt;
            return;
        }
        const std::string status_text = GetJsonString(j, "status");
        IdeaStatus next_status = it->second.status;
        if (!status_text.empty() && !ParseIdeaStatus(status_text, next_status)) {
            ++corrupt;
            return;
        }
        it->second.status = next_status;
        it->second.revision = std::max<std::uint64_t>(
            it->second.revision + 1, GetJsonUint(j, "revision"));
        it->second.updated_at_ms = GetJsonInt(j, "updatedAtMs");
        it->second.snooze_until_ms = GetJsonInt(j, "snoozeUntilMs");
        it->second.accepted_job_id = GetJsonString(j, "acceptedJobId");
        it->second.decision_reason = GetJsonString(j, "decisionReason");
        ++replayed;
        return;
    }
    // 未知类型前向兼容跳过。
}

IdeaInboxStore::MutationResult IdeaInboxStore::Propose(IdeaCard idea, std::int64_t now_ms) {
    MutationResult result;
    if (!open_ || broken_) {
        result.status = MutationStatus::IoError;
        result.error = broken_ ? "idea.store_broken: ledger write previously failed"
                               : "idea.store_closed: store is not open";
        return result;
    }

    idea.status = IdeaStatus::Pending;
    idea.revision = 1;
    idea.created_at_ms = now_ms;
    idea.updated_at_ms = now_ms;
    idea.snooze_until_ms = 0;
    idea.accepted_job_id.clear();

    if (!ValidateAndNormalizeIdea(idea, &result.error)) {
        result.status = MutationStatus::InvalidInput;
        return result;
    }

    const auto dedupe_it = dedupe_to_id_.find(idea.dedupe_key);
    if (dedupe_it != dedupe_to_id_.end()) {
        const auto existing_it = ideas_.find(dedupe_it->second);
        if (existing_it != ideas_.end() && existing_it->second.status != IdeaStatus::Expired) {
            result.status = MutationStatus::Suppressed;
            result.idea_id = existing_it->second.idea_id;
            result.card = existing_it->second;
            return result;
        }
    }

    if (!AppendLinePowerLoss(IdeaProposedToJson(idea).dump())) {
        result.status = MutationStatus::IoError;
        result.error = "idea.io_failed: append failed";
        return result;
    }

    dedupe_to_id_[idea.dedupe_key] = idea.idea_id;
    result.status = MutationStatus::Ok;
    result.idea_id = idea.idea_id;
    ideas_[idea.idea_id] = idea;
    result.card = std::move(idea);
    return result;
}

IdeaInboxStore::MutationResult IdeaInboxStore::Accept(std::string_view idea_id,
                                                      std::uint64_t expected_revision,
                                                      std::string accepted_job_id,
                                                      std::int64_t now_ms,
                                                      std::string reason) {
    MutationResult result;
    if (!open_ || broken_) {
        result.status = MutationStatus::IoError;
        result.error = "idea.io_failed: store unavailable";
        return result;
    }
    if (expected_revision == 0) {
        result.status = MutationStatus::RevisionConflict;
        result.error = "idea.revision_conflict: expected_revision must be explicit (> 0)";
        return result;
    }
    auto it = ideas_.find(std::string(idea_id));
    if (it == ideas_.end()) {
        result.status = MutationStatus::NotFound;
        result.error = "idea.not_found: " + std::string(idea_id);
        return result;
    }
    if (it->second.revision != expected_revision) {
        result.status = MutationStatus::RevisionConflict;
        result.idea_id = it->second.idea_id;
        result.error = "idea.revision_conflict: revision mismatch";
        return result;
    }
    if (!IsActionableStatus(it->second.status) || IsExpiredAt(it->second, now_ms)) {
        result.status = MutationStatus::InvalidState;
        result.idea_id = it->second.idea_id;
        result.error = "idea.invalid_state: cannot accept idea in current state";
        return result;
    }

    IdeaCard next = it->second;
    next.status = IdeaStatus::Accepted;
    next.revision += 1;
    next.updated_at_ms = now_ms;
    next.snooze_until_ms = 0;
    next.accepted_job_id = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(accepted_job_id, false)), 128);
    next.decision_reason = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(reason, false)), kMaxIdeaReasonBytes);

    if (!AppendLinePowerLoss(IdeaTransitionToJson(next).dump())) {
        result.status = MutationStatus::IoError;
        result.error = "idea.io_failed: append failed";
        return result;
    }

    it->second = next;
    result.status = MutationStatus::Ok;
    result.idea_id = next.idea_id;
    result.card = std::move(next);
    return result;
}

IdeaInboxStore::MutationResult IdeaInboxStore::Dismiss(std::string_view idea_id,
                                                       std::uint64_t expected_revision,
                                                       std::int64_t now_ms,
                                                       std::string reason) {
    MutationResult result;
    if (!open_ || broken_) {
        result.status = MutationStatus::IoError;
        result.error = "idea.io_failed: store unavailable";
        return result;
    }
    if (expected_revision == 0) {
        result.status = MutationStatus::RevisionConflict;
        result.error = "idea.revision_conflict: expected_revision must be explicit (> 0)";
        return result;
    }
    auto it = ideas_.find(std::string(idea_id));
    if (it == ideas_.end()) {
        result.status = MutationStatus::NotFound;
        result.error = "idea.not_found: " + std::string(idea_id);
        return result;
    }
    if (it->second.revision != expected_revision) {
        result.status = MutationStatus::RevisionConflict;
        result.idea_id = it->second.idea_id;
        result.error = "idea.revision_conflict: revision mismatch";
        return result;
    }
    if (!IsActionableStatus(it->second.status)) {
        result.status = MutationStatus::InvalidState;
        result.idea_id = it->second.idea_id;
        result.error = "idea.invalid_state: cannot dismiss idea in current state";
        return result;
    }

    IdeaCard next = it->second;
    next.status = IdeaStatus::Dismissed;
    next.revision += 1;
    next.updated_at_ms = now_ms;
    next.snooze_until_ms = 0;
    next.decision_reason = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(reason, false)), kMaxIdeaReasonBytes);

    if (!AppendLinePowerLoss(IdeaTransitionToJson(next).dump())) {
        result.status = MutationStatus::IoError;
        result.error = "idea.io_failed: append failed";
        return result;
    }

    it->second = next;
    result.status = MutationStatus::Ok;
    result.idea_id = next.idea_id;
    result.card = std::move(next);
    return result;
}

IdeaInboxStore::MutationResult IdeaInboxStore::Snooze(std::string_view idea_id,
                                                      std::uint64_t expected_revision,
                                                      std::int64_t until_ms,
                                                      std::int64_t now_ms,
                                                      std::string reason) {
    MutationResult result;
    if (!open_ || broken_) {
        result.status = MutationStatus::IoError;
        result.error = "idea.io_failed: store unavailable";
        return result;
    }
    if (until_ms <= now_ms) {
        result.status = MutationStatus::InvalidInput;
        result.error = "idea.invalid: snooze until_ms must be greater than now_ms";
        return result;
    }
    if (expected_revision == 0) {
        result.status = MutationStatus::RevisionConflict;
        result.error = "idea.revision_conflict: expected_revision must be explicit (> 0)";
        return result;
    }
    auto it = ideas_.find(std::string(idea_id));
    if (it == ideas_.end()) {
        result.status = MutationStatus::NotFound;
        result.error = "idea.not_found: " + std::string(idea_id);
        return result;
    }
    if (it->second.revision != expected_revision) {
        result.status = MutationStatus::RevisionConflict;
        result.idea_id = it->second.idea_id;
        result.error = "idea.revision_conflict: revision mismatch";
        return result;
    }
    if (!IsActionableStatus(it->second.status) || IsExpiredAt(it->second, now_ms)) {
        result.status = MutationStatus::InvalidState;
        result.idea_id = it->second.idea_id;
        result.error = "idea.invalid_state: cannot snooze idea in current state";
        return result;
    }

    IdeaCard next = it->second;
    next.status = IdeaStatus::Snoozed;
    next.revision += 1;
    next.updated_at_ms = now_ms;
    next.snooze_until_ms = until_ms;
    next.decision_reason = TruncateUtf8Safe(
        TrimAscii(StripUnsafeControlChars(reason, false)), kMaxIdeaReasonBytes);

    if (!AppendLinePowerLoss(IdeaTransitionToJson(next).dump())) {
        result.status = MutationStatus::IoError;
        result.error = "idea.io_failed: append failed";
        return result;
    }

    it->second = next;
    result.status = MutationStatus::Ok;
    result.idea_id = next.idea_id;
    result.card = std::move(next);
    return result;
}

std::size_t IdeaInboxStore::ExpireDue(std::int64_t now_ms) {
    if (!open_ || broken_) {
        return 0;
    }
    std::size_t expired_count = 0;
    for (auto& [_, card] : ideas_) {
        if (!IsActionableStatus(card.status) || !IsExpiredAt(card, now_ms)) {
            continue;
        }
        IdeaCard next = card;
        next.status = IdeaStatus::Expired;
        next.revision += 1;
        next.updated_at_ms = now_ms;
        next.snooze_until_ms = 0;
        next.decision_reason = "expired";
        if (!AppendLinePowerLoss(IdeaTransitionToJson(next).dump())) {
            break;
        }
        card = std::move(next);
        ++expired_count;
    }
    return expired_count;
}

std::optional<IdeaCard> IdeaInboxStore::Find(std::string_view idea_id) const {
    const auto it = ideas_.find(std::string(idea_id));
    if (it == ideas_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<IdeaCard> IdeaInboxStore::ListVisible(std::int64_t now_ms, std::size_t limit) const {
    std::vector<IdeaCard> out;
    if (limit == 0) {
        return out;
    }
    for (const auto& [_, card] : ideas_) {
        if (IsExpiredAt(card, now_ms)) {
            continue;
        }
        const bool visible =
            card.status == IdeaStatus::Pending ||
            (card.status == IdeaStatus::Snoozed && card.snooze_until_ms <= now_ms);
        if (visible) {
            out.push_back(card);
        }
    }
    std::sort(out.begin(), out.end(), [](const IdeaCard& a, const IdeaCard& b) {
        if (a.updated_at_ms != b.updated_at_ms) {
            return a.updated_at_ms > b.updated_at_ms;
        }
        return a.idea_id < b.idea_id;
    });
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}

std::vector<IdeaCard> IdeaInboxStore::ListByStatus(IdeaStatus status, std::size_t limit) const {
    std::vector<IdeaCard> out;
    if (limit == 0) {
        return out;
    }
    for (const auto& [_, card] : ideas_) {
        if (card.status == status) {
            out.push_back(card);
        }
    }
    std::sort(out.begin(), out.end(), [](const IdeaCard& a, const IdeaCard& b) {
        if (a.updated_at_ms != b.updated_at_ms) {
            return a.updated_at_ms > b.updated_at_ms;
        }
        return a.idea_id < b.idea_id;
    });
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}

}  // namespace lubancode::gateway
