#include "app/assistant_proactive.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app_server/protocol.hpp"
#include "app_server/server.hpp"

namespace lubancode::app {
namespace {

constexpr std::size_t kDefaultSignalLimit = 50;
constexpr std::size_t kMaxSignalLimit = 200;
constexpr std::size_t kDefaultDigestMaxBytes = 4096;
constexpr std::size_t kMaxDigestMaxBytes = 16384;
constexpr std::size_t kDefaultIdeaLimit = 50;
constexpr std::size_t kMaxIdeaLimit = 200;

std::int64_t SystemNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

const char* IngestStatusToString(gateway::ContextSignalStore::IngestStatus status) {
    switch (status) {
        case gateway::ContextSignalStore::IngestStatus::Added:
            return "added";
        case gateway::ContextSignalStore::IngestStatus::Updated:
            return "updated";
        case gateway::ContextSignalStore::IngestStatus::Duplicate:
            return "duplicate";
        case gateway::ContextSignalStore::IngestStatus::Failed:
            return "failed";
    }
    return "failed";
}

const char* MutationStatusToString(gateway::IdeaInboxStore::MutationStatus status) {
    switch (status) {
        case gateway::IdeaInboxStore::MutationStatus::Ok:
            return "ok";
        case gateway::IdeaInboxStore::MutationStatus::Suppressed:
            return "suppressed";
        case gateway::IdeaInboxStore::MutationStatus::NotFound:
            return "not_found";
        case gateway::IdeaInboxStore::MutationStatus::RevisionConflict:
            return "revision_conflict";
        case gateway::IdeaInboxStore::MutationStatus::InvalidState:
            return "invalid_state";
        case gateway::IdeaInboxStore::MutationStatus::InvalidInput:
            return "invalid_input";
        case gateway::IdeaInboxStore::MutationStatus::IoError:
            return "io_error";
    }
    return "io_error";
}

bool ReadOptionalString(const nlohmann::json& obj, const char* key, std::string& out,
                        std::string& err_msg, const char* method) {
    if (!obj.contains(key) || obj[key].is_null()) {
        return true;
    }
    if (!obj[key].is_string()) {
        err_msg = std::string(method) + ": " + key + " must be a string";
        return false;
    }
    out = obj[key].get<std::string>();
    return true;
}

bool ReadRequiredNonEmptyString(const nlohmann::json& obj, const char* key, std::string& out,
                                std::string& err_msg, const char* method) {
    if (!obj.contains(key) || !obj[key].is_string()) {
        err_msg = std::string(method) + ": " + key + " must be a non-empty string";
        return false;
    }
    out = obj[key].get<std::string>();
    if (out.empty()) {
        err_msg = std::string(method) + ": " + key + " must be a non-empty string";
        return false;
    }
    return true;
}

bool ReadOptionalInt64(const nlohmann::json& obj, const char* key, std::int64_t& out,
                       std::string& err_msg, const char* method) {
    if (!obj.contains(key) || obj[key].is_null()) {
        return true;
    }
    if (!obj[key].is_number_integer()) {
        err_msg = std::string(method) + ": " + key + " must be an integer";
        return false;
    }
    out = obj[key].get<std::int64_t>();
    return true;
}

bool ReadOptionalSensitivity(const nlohmann::json& obj, const char* key,
                             gateway::SignalSensitivity& out, std::string& err_msg,
                             const char* method) {
    if (!obj.contains(key) || obj[key].is_null()) {
        return true;
    }
    if (!obj[key].is_string() ||
        !gateway::ParseSignalSensitivity(obj[key].get<std::string>(), out)) {
        err_msg = std::string(method) + ": invalid " + key +
                  " (expected public|internal|private|secret)";
        return false;
    }
    return true;
}

bool ReadLimit(const nlohmann::json& obj, std::size_t default_val, std::size_t max_val,
               std::size_t& out, std::string& err_msg, const char* method) {
    out = default_val;
    if (!obj.contains("limit") || obj["limit"].is_null()) {
        return true;
    }
    if (!obj["limit"].is_number_integer()) {
        err_msg = std::string(method) + ": limit must be an integer";
        return false;
    }
    const auto raw = obj["limit"].get<std::int64_t>();
    if (raw < 1) {
        err_msg = std::string(method) + ": limit must be >= 1";
        return false;
    }
    out = std::min(static_cast<std::size_t>(raw), max_val);
    return true;
}

bool ReadExpectedRevision(const nlohmann::json& obj, std::uint64_t& out, std::string& err_msg,
                          const char* method) {
    if (!obj.contains("expectedRevision") || !obj["expectedRevision"].is_number_integer()) {
        err_msg = std::string(method) + ": expectedRevision must be a positive integer";
        return false;
    }
    const auto raw = obj["expectedRevision"].get<std::int64_t>();
    if (raw < 1) {
        err_msg = std::string(method) + ": expectedRevision must be >= 1";
        return false;
    }
    out = static_cast<std::uint64_t>(raw);
    return true;
}

int MapMutationErrorCode(gateway::IdeaInboxStore::MutationStatus status) {
    switch (status) {
        case gateway::IdeaInboxStore::MutationStatus::InvalidInput:
            return app_server::kErrInvalidParams;
        case gateway::IdeaInboxStore::MutationStatus::NotFound:
        case gateway::IdeaInboxStore::MutationStatus::RevisionConflict:
        case gateway::IdeaInboxStore::MutationStatus::InvalidState:
            return app_server::kErrInvalidParams;
        case gateway::IdeaInboxStore::MutationStatus::IoError:
        case gateway::IdeaInboxStore::MutationStatus::Ok:
        case gateway::IdeaInboxStore::MutationStatus::Suppressed:
            return app_server::kErrInternalError;
    }
    return app_server::kErrInternalError;
}

}  // namespace

AssistantProactiveFace::AssistantProactiveFace(Options options)
    : options_(std::move(options)) {}

void AssistantProactiveFace::SetEventSink(EventSink sink) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    options_.event_sink = std::move(sink);
}

std::int64_t AssistantProactiveFace::NowMs() const {
    if (options_.now_ms) {
        return options_.now_ms();
    }
    return SystemNowMs();
}

void AssistantProactiveFace::EmitEvent(const std::string& method,
                                       const nlohmann::json& params) const {
    EventSink sink;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        sink = options_.event_sink;
    }
    if (sink) {
        sink(method, params);
    }
}

bool AssistantProactiveFace::EnsureSignalStoreLocked(std::string& err_msg) {
    if (signal_store_.is_open() && !signal_store_.broken()) {
        return true;
    }
    if (options_.state_root.empty()) {
        err_msg = "proactive signal store state_root is not configured";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(options_.state_root, ec);
    const auto opened = signal_store_.Open(options_.state_root / "signals.jsonl");
    if (!opened.ok) {
        err_msg = "failed to open signals.jsonl: " + opened.error;
        return false;
    }
    return true;
}

bool AssistantProactiveFace::EnsureIdeaStoreLocked(std::string& err_msg) {
    if (idea_store_.is_open() && !idea_store_.broken()) {
        return true;
    }
    if (options_.state_root.empty()) {
        err_msg = "proactive idea store state_root is not configured";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(options_.state_root, ec);
    const auto opened = idea_store_.Open(options_.state_root / "ideas.jsonl");
    if (!opened.ok) {
        err_msg = "failed to open ideas.jsonl: " + opened.error;
        return false;
    }
    return true;
}

nlohmann::json AssistantProactiveFace::SignalToJson(const gateway::ContextSignal& s) {
    return nlohmann::json{
        {"signalId", s.signal_id},
        {"sourceKind", gateway::ToString(s.source_kind)},
        {"sourceId", s.source_id},
        {"externalId", s.external_id},
        {"title", s.title},
        {"summary", s.summary},
        {"pointer", s.pointer},
        {"tags", s.tags},
        {"sensitivity", gateway::ToString(s.sensitivity)},
        {"observedAtMs", s.observed_at_ms},
        {"ingestedAtMs", s.ingested_at_ms},
        {"contentSha256", s.content_sha256},
    };
}

nlohmann::json AssistantProactiveFace::IdeaToJson(const gateway::IdeaCard& c) {
    return nlohmann::json{
        {"ideaId", c.idea_id},
        {"title", c.title},
        {"summary", c.summary},
        {"proposedPrompt", c.proposed_prompt},
        {"disclosureHint", c.disclosure_hint},
        {"triggerKind", gateway::ToString(c.trigger_kind)},
        {"riskLevel", gateway::ToString(c.risk_level)},
        {"sensitivity", gateway::ToString(c.sensitivity)},
        {"sourceSignalIds", c.source_signal_ids},
        {"dedupeKey", c.dedupe_key},
        {"status", gateway::ToString(c.status)},
        {"revision", c.revision},
        {"createdAtMs", c.created_at_ms},
        {"updatedAtMs", c.updated_at_ms},
        {"expiresAtMs", c.expires_at_ms},
        {"snoozeUntilMs", c.snooze_until_ms},
        {"acceptedJobId", c.accepted_job_id},
        {"decisionReason", c.decision_reason},
    };
}

nlohmann::json AssistantProactiveFace::IdeaCountsLocked(const gateway::IdeaInboxStore& store) {
    return nlohmann::json{
        {"pending", store.ListByStatus(gateway::IdeaStatus::Pending, 1000).size()},
        {"snoozed", store.ListByStatus(gateway::IdeaStatus::Snoozed, 1000).size()},
        {"accepted", store.ListByStatus(gateway::IdeaStatus::Accepted, 1000).size()},
        {"dismissed", store.ListByStatus(gateway::IdeaStatus::Dismissed, 1000).size()},
        {"expired", store.ListByStatus(gateway::IdeaStatus::Expired, 1000).size()},
    };
}

nlohmann::json AssistantProactiveFace::HandleSignalIngest(const nlohmann::json& params,
                                                            int& err_code, std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "signal/ingest: params must be an object";
        return {};
    }

    gateway::ContextSignal signal;
    if (params.contains("sourceKind") && !params["sourceKind"].is_null()) {
        if (!params["sourceKind"].is_string() ||
            !gateway::ParseSignalSourceKind(params["sourceKind"].get<std::string>(),
                                            signal.source_kind)) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "signal/ingest: invalid sourceKind";
            return {};
        }
    }
    if (!ReadOptionalString(params, "sourceId", signal.source_id, err_msg, "signal/ingest") ||
        !ReadOptionalString(params, "externalId", signal.external_id, err_msg, "signal/ingest") ||
        !ReadRequiredNonEmptyString(params, "title", signal.title, err_msg, "signal/ingest") ||
        !ReadOptionalString(params, "summary", signal.summary, err_msg, "signal/ingest") ||
        !ReadOptionalString(params, "pointer", signal.pointer, err_msg, "signal/ingest") ||
        !ReadOptionalSensitivity(params, "sensitivity", signal.sensitivity, err_msg,
                                 "signal/ingest") ||
        !ReadOptionalInt64(params, "observedAtMs", signal.observed_at_ms, err_msg,
                           "signal/ingest")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }
    if (params.contains("tags") && !params["tags"].is_null()) {
        if (!params["tags"].is_array()) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "signal/ingest: tags must be an array of strings";
            return {};
        }
        for (const auto& tag : params["tags"]) {
            if (!tag.is_string()) {
                err_code = app_server::kErrInvalidParams;
                err_msg = "signal/ingest: tags must contain only strings";
                return {};
            }
            signal.tags.push_back(tag.get<std::string>());
        }
    }

    gateway::ContextSignalStore::IngestResult res;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureSignalStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        res = signal_store_.Ingest(std::move(signal), NowMs());
    }
    if (!res.ok()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "signal/ingest: " + res.error;
        return {};
    }

    nlohmann::json out{
        {"status", IngestStatusToString(res.status)},
        {"signalId", res.signal_id},
    };
    if (res.stored.has_value()) {
        out["signal"] = SignalToJson(*res.stored);
    }
    if (res.status == gateway::ContextSignalStore::IngestStatus::Added ||
        res.status == gateway::ContextSignalStore::IngestStatus::Updated) {
        EmitEvent("signal/ingested", out);
    }
    return out;
}

nlohmann::json AssistantProactiveFace::HandleSignalList(const nlohmann::json& params,
                                                          int& err_code, std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "signal/list: params must be an object";
        return {};
    }

    std::optional<gateway::SignalSourceKind> source_filter;
    if (params.contains("sourceKind") && !params["sourceKind"].is_null()) {
        gateway::SignalSourceKind kind;
        if (!params["sourceKind"].is_string() ||
            !gateway::ParseSignalSourceKind(params["sourceKind"].get<std::string>(), kind)) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "signal/list: invalid sourceKind";
            return {};
        }
        source_filter = kind;
    }
    std::string source_id_filter;
    auto max_sensitivity = gateway::SignalSensitivity::Internal;
    std::size_t limit = kDefaultSignalLimit;
    if (!ReadOptionalString(params, "sourceId", source_id_filter, err_msg, "signal/list") ||
        !ReadOptionalSensitivity(params, "maxSensitivity", max_sensitivity, err_msg,
                                 "signal/list") ||
        !ReadLimit(params, kDefaultSignalLimit, kMaxSignalLimit, limit, err_msg, "signal/list")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }

    std::vector<gateway::ContextSignal> recent;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureSignalStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        recent = signal_store_.ListRecent(limit, source_filter, max_sensitivity);
    }

    nlohmann::json items = nlohmann::json::array();
    for (const auto& s : recent) {
        if (!source_id_filter.empty() && s.source_id != source_id_filter) {
            continue;
        }
        items.push_back(SignalToJson(s));
    }
    return nlohmann::json{{"items", std::move(items)}};
}

nlohmann::json AssistantProactiveFace::HandleSignalDigest(const nlohmann::json& params,
                                                            int& err_code, std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "signal/digest: params must be an object";
        return {};
    }

    auto max_sensitivity = gateway::SignalSensitivity::Internal;
    std::size_t limit = kDefaultSignalLimit;
    std::size_t max_bytes = kDefaultDigestMaxBytes;
    if (!ReadOptionalSensitivity(params, "maxSensitivity", max_sensitivity, err_msg,
                                 "signal/digest") ||
        !ReadLimit(params, kDefaultSignalLimit, kMaxSignalLimit, limit, err_msg,
                   "signal/digest")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }
    if (params.contains("maxBytes") && !params["maxBytes"].is_null()) {
        if (!params["maxBytes"].is_number_integer() || params["maxBytes"].get<std::int64_t>() < 1) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "signal/digest: maxBytes must be a positive integer";
            return {};
        }
        max_bytes = std::min(static_cast<std::size_t>(params["maxBytes"].get<std::int64_t>()),
                             kMaxDigestMaxBytes);
    }

    std::vector<gateway::ContextSignal> recent;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureSignalStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        recent = signal_store_.ListRecent(limit, std::nullopt, max_sensitivity);
    }

    const std::string digest =
        gateway::BuildSignalDigestForPrompt(recent, max_sensitivity, max_bytes);
    return nlohmann::json{
        {"digest", digest},
        {"signalCount", recent.size()},
        {"maxSensitivity", gateway::ToString(max_sensitivity)},
    };
}

nlohmann::json AssistantProactiveFace::HandleIdeaPropose(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "idea/propose: params must be an object";
        return {};
    }

    gateway::IdeaCard card;
    if (!ReadRequiredNonEmptyString(params, "title", card.title, err_msg, "idea/propose") ||
        !ReadOptionalString(params, "summary", card.summary, err_msg, "idea/propose") ||
        !ReadOptionalString(params, "proposedPrompt", card.proposed_prompt, err_msg,
                            "idea/propose") ||
        !ReadOptionalString(params, "disclosureHint", card.disclosure_hint, err_msg,
                            "idea/propose") ||
        !ReadOptionalString(params, "dedupeKey", card.dedupe_key, err_msg, "idea/propose") ||
        !ReadOptionalSensitivity(params, "sensitivity", card.sensitivity, err_msg,
                                 "idea/propose") ||
        !ReadOptionalInt64(params, "expiresAtMs", card.expires_at_ms, err_msg, "idea/propose")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }
    if (params.contains("triggerKind") && !params["triggerKind"].is_null()) {
        if (!params["triggerKind"].is_string() ||
            !gateway::ParseIdeaTriggerKind(params["triggerKind"].get<std::string>(),
                                           card.trigger_kind)) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "idea/propose: invalid triggerKind";
            return {};
        }
    }
    if (params.contains("riskLevel") && !params["riskLevel"].is_null()) {
        if (!params["riskLevel"].is_string() ||
            !gateway::ParseIdeaRiskLevel(params["riskLevel"].get<std::string>(), card.risk_level)) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "idea/propose: invalid riskLevel";
            return {};
        }
    }
    if (params.contains("sourceSignalIds") && !params["sourceSignalIds"].is_null()) {
        if (!params["sourceSignalIds"].is_array()) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "idea/propose: sourceSignalIds must be an array of strings";
            return {};
        }
        for (const auto& sid : params["sourceSignalIds"]) {
            if (!sid.is_string()) {
                err_code = app_server::kErrInvalidParams;
                err_msg = "idea/propose: sourceSignalIds must contain only strings";
                return {};
            }
            card.source_signal_ids.push_back(sid.get<std::string>());
        }
    }

    gateway::IdeaInboxStore::MutationResult res;
    nlohmann::json counts;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureIdeaStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        res = idea_store_.Propose(std::move(card), NowMs());
        counts = IdeaCountsLocked(idea_store_);
    }

    if (res.status != gateway::IdeaInboxStore::MutationStatus::Ok &&
        res.status != gateway::IdeaInboxStore::MutationStatus::Suppressed) {
        err_code = MapMutationErrorCode(res.status);
        err_msg = "idea/propose: " + res.error;
        return {};
    }

    nlohmann::json out{
        {"status", MutationStatusToString(res.status)},
        {"ideaId", res.idea_id},
        {"counts", std::move(counts)},
    };
    if (res.card.has_value()) {
        out["card"] = IdeaToJson(*res.card);
    }
    if (res.status == gateway::IdeaInboxStore::MutationStatus::Ok) {
        EmitEvent("idea/updated", out);
    }
    return out;
}

nlohmann::json AssistantProactiveFace::HandleIdeaList(const nlohmann::json& params, int& err_code,
                                                        std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "idea/list: params must be an object";
        return {};
    }

    std::string status_str = "visible";
    auto max_sensitivity = gateway::SignalSensitivity::Internal;
    std::size_t limit = kDefaultIdeaLimit;
    if (!ReadOptionalString(params, "status", status_str, err_msg, "idea/list") ||
        !ReadOptionalSensitivity(params, "maxSensitivity", max_sensitivity, err_msg,
                                 "idea/list") ||
        !ReadLimit(params, kDefaultIdeaLimit, kMaxIdeaLimit, limit, err_msg, "idea/list")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }

    std::vector<gateway::IdeaCard> cards;
    nlohmann::json counts;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureIdeaStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        const std::int64_t now = NowMs();
        (void)idea_store_.ExpireDue(now);
        if (status_str.empty() || status_str == "visible") {
            cards = idea_store_.ListVisible(now, limit);
        } else {
            gateway::IdeaStatus parsed;
            if (!gateway::ParseIdeaStatus(status_str, parsed)) {
                err_code = app_server::kErrInvalidParams;
                err_msg = "idea/list: invalid status";
                return {};
            }
            cards = idea_store_.ListByStatus(parsed, limit);
        }
        counts = IdeaCountsLocked(idea_store_);
    }

    nlohmann::json items = nlohmann::json::array();
    for (const auto& c : cards) {
        if (!gateway::IsAllowedForEgress(c.sensitivity, max_sensitivity)) {
            continue;
        }
        items.push_back(IdeaToJson(c));
    }
    return nlohmann::json{
        {"items", std::move(items)},
        {"counts", std::move(counts)},
    };
}

nlohmann::json AssistantProactiveFace::HandleIdeaAccept(const nlohmann::json& params,
                                                          int& err_code, std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "idea/accept: params must be an object";
        return {};
    }
    std::string idea_id;
    std::string accepted_job_id;
    std::string reason;
    std::uint64_t expected_revision = 0;
    if (!ReadRequiredNonEmptyString(params, "ideaId", idea_id, err_msg, "idea/accept") ||
        !ReadExpectedRevision(params, expected_revision, err_msg, "idea/accept") ||
        !ReadOptionalString(params, "acceptedJobId", accepted_job_id, err_msg, "idea/accept") ||
        !ReadOptionalString(params, "reason", reason, err_msg, "idea/accept")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }

    gateway::IdeaInboxStore::MutationResult res;
    nlohmann::json counts;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureIdeaStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        res = idea_store_.Accept(idea_id, expected_revision, std::move(accepted_job_id), NowMs(),
                                 std::move(reason));
        counts = IdeaCountsLocked(idea_store_);
    }
    if (!res.ok()) {
        err_code = MapMutationErrorCode(res.status);
        err_msg = std::string("idea/accept [") + MutationStatusToString(res.status) + "]: " +
                  res.error;
        return {};
    }
    nlohmann::json out{
        {"status", "ok"},
        {"ideaId", res.idea_id},
        {"card", res.card.has_value() ? IdeaToJson(*res.card) : nlohmann::json(nullptr)},
        {"counts", std::move(counts)},
    };
    EmitEvent("idea/updated", out);
    return out;
}

nlohmann::json AssistantProactiveFace::HandleIdeaSnooze(const nlohmann::json& params,
                                                          int& err_code, std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "idea/snooze: params must be an object";
        return {};
    }
    std::string idea_id;
    std::string reason;
    std::uint64_t expected_revision = 0;
    std::int64_t snooze_until_ms = 0;
    if (!ReadRequiredNonEmptyString(params, "ideaId", idea_id, err_msg, "idea/snooze") ||
        !ReadExpectedRevision(params, expected_revision, err_msg, "idea/snooze") ||
        !ReadOptionalInt64(params, "snoozeUntilMs", snooze_until_ms, err_msg, "idea/snooze") ||
        !ReadOptionalString(params, "reason", reason, err_msg, "idea/snooze")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }
    if (snooze_until_ms <= 0) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "idea/snooze: snoozeUntilMs must be a positive integer";
        return {};
    }

    gateway::IdeaInboxStore::MutationResult res;
    nlohmann::json counts;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureIdeaStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        res = idea_store_.Snooze(idea_id, expected_revision, snooze_until_ms, NowMs(),
                                 std::move(reason));
        counts = IdeaCountsLocked(idea_store_);
    }
    if (!res.ok()) {
        err_code = MapMutationErrorCode(res.status);
        err_msg = std::string("idea/snooze [") + MutationStatusToString(res.status) + "]: " +
                  res.error;
        return {};
    }
    nlohmann::json out{
        {"status", "ok"},
        {"ideaId", res.idea_id},
        {"card", res.card.has_value() ? IdeaToJson(*res.card) : nlohmann::json(nullptr)},
        {"counts", std::move(counts)},
    };
    EmitEvent("idea/updated", out);
    return out;
}

nlohmann::json AssistantProactiveFace::HandleIdeaDismiss(const nlohmann::json& params,
                                                           int& err_code, std::string& err_msg) {
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "idea/dismiss: params must be an object";
        return {};
    }
    std::string idea_id;
    std::string reason;
    std::uint64_t expected_revision = 0;
    if (!ReadRequiredNonEmptyString(params, "ideaId", idea_id, err_msg, "idea/dismiss") ||
        !ReadExpectedRevision(params, expected_revision, err_msg, "idea/dismiss") ||
        !ReadOptionalString(params, "reason", reason, err_msg, "idea/dismiss")) {
        err_code = app_server::kErrInvalidParams;
        return {};
    }

    gateway::IdeaInboxStore::MutationResult res;
    nlohmann::json counts;
    {
        std::lock_guard<std::mutex> lock(store_mutex_);
        if (!EnsureIdeaStoreLocked(err_msg)) {
            err_code = app_server::kErrInternalError;
            return {};
        }
        res = idea_store_.Dismiss(idea_id, expected_revision, NowMs(), std::move(reason));
        counts = IdeaCountsLocked(idea_store_);
    }
    if (!res.ok()) {
        err_code = MapMutationErrorCode(res.status);
        err_msg = std::string("idea/dismiss [") + MutationStatusToString(res.status) + "]: " +
                  res.error;
        return {};
    }
    nlohmann::json out{
        {"status", "ok"},
        {"ideaId", res.idea_id},
        {"card", res.card.has_value() ? IdeaToJson(*res.card) : nlohmann::json(nullptr)},
        {"counts", std::move(counts)},
    };
    EmitEvent("idea/updated", out);
    return out;
}

void RegisterAssistantProactiveMethods(app_server::Dispatcher& dispatcher,
                                       const std::shared_ptr<AssistantProactiveFace>& face) {
    const auto wrap = [face](auto method_fn) -> app_server::MethodHandler {
        return [face, method_fn](const app_server::IncomingRequest& request,
                                 app_server::DispatchContext&)
                   -> std::optional<nlohmann::json> {
            if (face == nullptr) {
                return app_server::MakeError(request.id, app_server::kErrInternalError,
                                             "proactive face unavailable");
            }
            int err_code = 0;
            std::string err_msg;
            nlohmann::json result = (face.get()->*method_fn)(request.params, err_code, err_msg);
            if (err_code != 0) {
                return app_server::MakeError(request.id, err_code, err_msg);
            }
            return app_server::MakeResult(request.id, std::move(result));
        };
    };

    dispatcher.RegisterMethod("signal/ingest",
                              wrap(&AssistantProactiveFace::HandleSignalIngest));
    dispatcher.RegisterMethod("signal/list", wrap(&AssistantProactiveFace::HandleSignalList));
    dispatcher.RegisterMethod("signal/digest",
                              wrap(&AssistantProactiveFace::HandleSignalDigest));
    dispatcher.RegisterMethod("idea/propose", wrap(&AssistantProactiveFace::HandleIdeaPropose));
    dispatcher.RegisterMethod("idea/list", wrap(&AssistantProactiveFace::HandleIdeaList));
    dispatcher.RegisterMethod("idea/accept", wrap(&AssistantProactiveFace::HandleIdeaAccept));
    dispatcher.RegisterMethod("idea/snooze", wrap(&AssistantProactiveFace::HandleIdeaSnooze));
    dispatcher.RegisterMethod("idea/dismiss", wrap(&AssistantProactiveFace::HandleIdeaDismiss));
}

}  // namespace lubancode::app
