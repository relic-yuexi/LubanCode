#include "trajectory/session_manager.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>

#include "approval_mode.hpp"
#include "platform/log_sink.hpp"
#include "platform/paths.hpp"
#include "platform/process.hpp"
#include "platform/text_encoding.hpp"
#include "trajectory/safety.hpp"
#include "trajectory/named_result_opening.hpp"
#include "trajectory/managed_session_ownership.hpp"
#include "trajectory/v3/reader.hpp"
#include "trajectory/v3/session_switch.hpp"
#include "workspace/identity.hpp"
#include "workspace/index.hpp"     // 账本制:构造期房门的初判
#include "workspace/manifest.hpp"  // P0-1:RegisterCheckout 的登记体

namespace lubancode::trajectory {
namespace {

constexpr char kManagedOperationUnavailable[] = "managed.manager.operation_unavailable";

bool ManagedAuditId(const std::string& value) {
    return !value.empty() && value.size() <= 512 && platform::IsValidUtf8(value) &&
        std::none_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

bool ValidManagedCreation(const ManagedSessionCreationAudit& value,
                          const ManagedSessionOwnership& ownership) {
    return ManagedAuditId(value.tenant_id) && value.tenant_id == ownership.tenant_id &&
        ManagedAuditId(value.user_id) && ManagedAuditId(value.credential_id) &&
        (value.actor_kind == "user" || value.actor_kind == "agent" || value.actor_kind == "service") &&
        value.opening_policy_revision != 0;
}

nlohmann::json ManagedCreationMetadata(const ManagedSessionOwnership& owner,
                                     const ManagedSessionCreationAudit& creator) {
    return {{"schemaVersion", 1}, {"mode", "Managed"}, {"tenantId", owner.tenant_id},
        {"projectId", owner.project_id}, {"workspaceKey", owner.workspace_key},
        {"sessionId", owner.session_id}, {"bindingVersion", owner.binding_version},
        {"creationSubject", {{"tenantId", creator.tenant_id}, {"userId", creator.user_id},
            {"actorKind", creator.actor_kind}, {"credentialId", creator.credential_id}}},
        {"openingPolicyRevision", creator.opening_policy_revision}};
}

std::expected<void, std::string> CheckManagedPublication(
    const TrajectoryDirectory& directory, const SessionLock& lock,
    const ManagedSessionOwnershipPublication& publication) {
    if (!lock.holds()) return std::unexpected("managed.ownership.lock_required");
    if (publication.knowledge != ManagedSessionOwnershipPublication::Knowledge::Committed ||
        publication.requested != platform::WriteDurability::ProcessCrashDurability ||
        !publication.native || !publication.native->has_value() ||
        publication.native->value().outcome != platform::WriteOutcome::CommittedDurable)
        return std::unexpected("managed.session.durable_publication_required");
    auto capture = CaptureManagedSessionOwnershipLocked(directory.session_dir(), lock);
    if (!capture) return std::unexpected(capture.error());
    auto matching = CheckManagedSessionOwnership(*capture, publication.expected);
    if (!matching) return std::unexpected(matching.error());
    if (capture->bytes != publication.publication_bytes)
        return std::unexpected("managed.ownership.source_changed");
    return {};
}

// LocalTrusted callers may supply a relative storage root. Resolve only the
// path spelling here; marked/bad metadata never becomes an absent capture.
std::expected<ManagedSessionOwnershipCapture, std::string> CaptureLocalSession(
    const std::filesystem::path& directory) {
    std::error_code error;
    auto path = std::filesystem::absolute(directory, error).lexically_normal();
    if (error) return std::unexpected("managed.ownership.invalid_directory");
    auto capture = CaptureManagedSessionOwnership(path);
    if (!capture) return std::unexpected(capture.error());
    auto local = CheckLocalTrustedSessionOwnership(*capture);
    if (!local) return std::unexpected(local.error());
    return capture;
}

std::expected<SessionLock, std::string> AcquireLocalSessionLock(
    const std::filesystem::path& directory, const SessionLockOwner& owner) {
    auto before = CaptureLocalSession(directory);
    if (!before) return std::unexpected(before.error());
    auto lock = SessionLock::Acquire(before->session_dir, owner);
    if (!lock) return std::unexpected(lock.error());
    auto captured = CaptureManagedSessionOwnershipLocked(before->session_dir, *lock);
    if (!captured) return std::unexpected(captured.error());
    auto local = CheckLocalTrustedSessionOwnership(*captured);
    if (!local) return std::unexpected(local.error());
    auto same = CheckManagedSessionOwnershipCaptureUnchanged(*before, *captured);
    if (!same) return std::unexpected(same.error());
    return std::move(*lock);
}

std::expected<MemoryCapabilityLease, std::string> OpenLockedMemory(
    const SessionManagerOptions& options, const std::string& workspace_key,
    const std::filesystem::path& session_dir, const std::string& session_id) {
    auto opened = OpenMemoryCapability({workspace_key, session_id}, session_dir / "artifacts",
                                      options.memory_capability_factory);
    if (!opened) return std::unexpected(opened.error().code + ": " + opened.error().message);
    return std::move(*opened);
}

std::expected<nlohmann::json, std::string> InvokeOpeningParticipant(
    const V3OpeningParticipant& participant, const V3OpeningContext& context) {
    try {
        auto extra = participant(context);
        if (!extra) return std::unexpected(extra.error());
        if (!extra->is_object()) return std::unexpected("opening.metadata_not_object");
        for (auto it = extra->begin(); it != extra->end(); ++it) {
            if (it.key() != "hostBindings" || !it.value().is_object()) {
                return std::unexpected("opening.reserved_metadata");
            }
        }
        return extra;
    } catch (const std::exception&) {
        return std::unexpected("opening.participant_exception");
    } catch (...) {
        return std::unexpected("opening.participant_exception");
    }
}

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

void NowStampParts(const SessionManagerClock* clock, std::tm* out) {
    const std::int64_t ms = clock->WallMs();
    std::time_t secs = static_cast<std::time_t>(ms / 1000);
#ifdef _WIN32
    gmtime_s(out, &secs);
#else
    gmtime_r(&secs, out);
#endif
}

// 独占创建写:文件已存在即失败(exists=true 标记),写失败 false。
// intent.json/tombstone 用——一次操作一只目录,绝不覆盖历史。
bool WriteTextExclusive(const std::filesystem::path& path, const std::string& content,
                        bool* exists) {
    *exists = false;
    std::FILE* file = nullptr;
#ifdef _WIN32
    file = _wfsopen(path.c_str(), L"wbx", _SH_DENYNO);
#else
    file = std::fopen(path.c_str(), "wbx");
#endif
    if (file == nullptr) {
        *exists = std::filesystem::exists(path);
        return false;
    }
    const bool wrote = std::fwrite(content.data(), 1, content.size(), file) == content.size() &&
                       std::fflush(file) == 0;
    std::fclose(file);
    return wrote;
}

// 临时文件 + 原子 rename;先验不存在,不覆盖历史(result.json 用)。
std::expected<void, std::string> WriteTextAtomicIfAbsent(const std::filesystem::path& path,
                                                         const std::string& content,
                                                         std::string exists_code) {
    if (std::filesystem::exists(path)) {
        return std::unexpected(std::move(exists_code) + ": " + platform::PathToUtf8(path));
    }
    std::filesystem::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            return std::unexpected("写不开临时文件: " + platform::PathToUtf8(tmp));
        }
        file.write(content.data(), static_cast<std::streamsize>(content.size()));
        file.flush();
        if (!file.good()) {
            file.close();
            std::error_code ignored;
            std::filesystem::remove(tmp, ignored);
            return std::unexpected("临时文件写失败: " + platform::PathToUtf8(tmp));
        }
    }
    if (!platform::ReplaceFileAtomically(tmp, path).has_value()) {
        std::error_code ignored;
        std::filesystem::remove(tmp, ignored);
        return std::unexpected("原子改名失败: " + platform::PathToUtf8(path));
    }
    return {};
}

std::optional<nlohmann::json> ReadJsonFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return std::nullopt;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    const auto json = nlohmann::json::parse(buffer.str(), nullptr, false);
    if (json.is_discarded()) {
        return std::nullopt;
    }
    return std::optional<nlohmann::json>{std::in_place, json};
}

// 恢复期允许的"折叠"迁移:session.json 落后或抢跑于 Journal 可证事实时,
// 事实永远赢。但不许借恢复之名 archive、复活 running 或把 corrupt 洗白
// (preparing->running 本就是图上的边,不经折叠)。
bool RecoveryCollapseAllowed(SessionStatus from, SessionStatus to) {
    if (from == SessionStatus::Corrupt || to == SessionStatus::Archived ||
        to == SessionStatus::Running) {
        return false;
    }
    return to == SessionStatus::Closed || to == SessionStatus::Incomplete ||
           to == SessionStatus::Corrupt;
}

}  // namespace

// ---------------------------------------------------------------------------
// 生命周期状态机(§3.3.2)
// ---------------------------------------------------------------------------

const char* SessionStatusName(SessionStatus status) {
    switch (status) {
        case SessionStatus::Preparing:
            return "preparing";
        case SessionStatus::Running:
            return "running";
        case SessionStatus::Closing:
            return "closing";
        case SessionStatus::Closed:
            return "closed";
        case SessionStatus::Incomplete:
            return "incomplete";
        case SessionStatus::Corrupt:
            return "corrupt";
        case SessionStatus::Archived:
            return "archived";
    }
    return "";
}

std::optional<SessionStatus> SessionStatusFromName(std::string_view name) {
    for (const SessionStatus status :
         {SessionStatus::Preparing, SessionStatus::Running, SessionStatus::Closing,
          SessionStatus::Closed, SessionStatus::Incomplete, SessionStatus::Corrupt,
          SessionStatus::Archived}) {
        if (name == SessionStatusName(status)) {
            return status;
        }
    }
    return std::nullopt;
}

bool CanTransitionSessionStatus(SessionStatus from, SessionStatus to) {
    if (from == to) {
        return false;
    }
    if (to == SessionStatus::Corrupt) {
        return from != SessionStatus::Corrupt;  // 任意可读态 -> corrupt
    }
    switch (from) {
        case SessionStatus::Preparing:
            return to == SessionStatus::Running;
        case SessionStatus::Running:
            return to == SessionStatus::Closing || to == SessionStatus::Incomplete;
        case SessionStatus::Closing:
            return to == SessionStatus::Closed || to == SessionStatus::Incomplete;
        case SessionStatus::Closed:
            return to == SessionStatus::Archived;
        case SessionStatus::Archived:
            return to == SessionStatus::Closed;  // closed <-> archived
        case SessionStatus::Incomplete:
        case SessionStatus::Corrupt:
            return false;  // 先 verify/recover;resume-as-new 另开新场
    }
    return false;
}

std::expected<void, std::string> TransitionSessionStatus(const std::filesystem::path& session_dir,
                                                         SessionManifest* manifest,
                                                         SessionStatus to, bool recovery_collapse) {
    const std::string from_text = manifest->status.empty()
                                      ? SessionStatusName(SessionStatus::Preparing)
                                      : manifest->status;
    const auto from = SessionStatusFromName(from_text);
    if (!from.has_value()) {
        return std::unexpected("session.status_unknown: session.json 的 status 认不得: " +
                               from_text);
    }
    if (!CanTransitionSessionStatus(*from, to) &&
        !(recovery_collapse && RecoveryCollapseAllowed(*from, to))) {
        return std::unexpected("session.transition_invalid: " + from_text + " -> " +
                               SessionStatusName(to));
    }
    SessionManifest updated = *manifest;
    updated.status = SessionStatusName(to);
    if (const auto written = WriteSessionJsonAtomic(session_dir, updated); !written.has_value()) {
        return std::unexpected(written.error());
    }
    *manifest = std::move(updated);
    return {};
}

// ---------------------------------------------------------------------------
// workspace lifecycle 账(§3.2)
// ---------------------------------------------------------------------------

const char* LifecycleOperationName(LifecycleOperation operation) {
    switch (operation) {
        case LifecycleOperation::CreateSession:
            return "create_session";
        case LifecycleOperation::ArchiveSession:
            return "archive_session";
        case LifecycleOperation::UnarchiveSession:
            return "unarchive_session";
        case LifecycleOperation::ResumeReference:
            return "resume_reference";
        case LifecycleOperation::DeleteSession:
            return "delete_session";
    }
    return "";
}

std::optional<LifecycleOperation> LifecycleOperationFromName(std::string_view name) {
    for (const LifecycleOperation operation :
         {LifecycleOperation::CreateSession, LifecycleOperation::ArchiveSession,
          LifecycleOperation::UnarchiveSession, LifecycleOperation::ResumeReference,
          LifecycleOperation::DeleteSession}) {
        if (name == LifecycleOperationName(operation)) {
            return operation;
        }
    }
    return std::nullopt;
}

nlohmann::json LifecycleIntent::ToJson() const {
    nlohmann::json json = nlohmann::json::object();
    json["schema_version"] = schema_version;
    json["operation_id"] = operation_id;
    json["operation"] = operation;
    json["workspace_key"] = workspace_key;
    json["session_id"] = session_id;
    json["requested_at_ms"] = requested_at_ms;
    json["parameters"] = parameters;
    return json;
}

std::optional<LifecycleIntent> LifecycleIntent::FromJson(const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::nullopt;
    }
    LifecycleIntent intent;
    const auto read_string = [&](const char* key, std::string* out) {
        return json.contains(key) && json.at(key).is_string() &&
               (*out = json.at(key).get<std::string>(), true);
    };
    if (!read_string("operation_id", &intent.operation_id) ||
        !read_string("operation", &intent.operation) ||
        !read_string("session_id", &intent.session_id)) {
        return std::nullopt;
    }
    if (LifecycleOperationFromName(intent.operation) == std::nullopt) {
        return std::nullopt;
    }
    read_string("workspace_key", &intent.workspace_key);
    if (json.contains("requested_at_ms") && json.at("requested_at_ms").is_number_integer()) {
        intent.requested_at_ms = json.at("requested_at_ms").get<std::int64_t>();
    }
    if (json.contains("parameters") && json.at("parameters").is_object()) {
        intent.parameters = json.at("parameters");
    }
    return intent;
}

nlohmann::json LifecycleResult::ToJson() const {
    nlohmann::json json = nlohmann::json::object();
    json["schema_version"] = schema_version;
    json["operation_id"] = operation_id;
    json["status"] = status;
    json["completed_at_ms"] = completed_at_ms;
    json["outcome"] = outcome;
    return json;
}

std::optional<LifecycleResult> LifecycleResult::FromJson(const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::nullopt;
    }
    LifecycleResult result;
    const auto read_string = [&](const char* key, std::string* out) {
        return json.contains(key) && json.at(key).is_string() &&
               (*out = json.at(key).get<std::string>(), true);
    };
    if (!read_string("operation_id", &result.operation_id) ||
        !read_string("status", &result.status)) {
        return std::nullopt;
    }
    if (result.status != "completed" && result.status != "failed") {
        return std::nullopt;
    }
    if (json.contains("completed_at_ms") && json.at("completed_at_ms").is_number_integer()) {
        result.completed_at_ms = json.at("completed_at_ms").get<std::int64_t>();
    }
    if (json.contains("outcome") && json.at("outcome").is_object()) {
        result.outcome = json.at("outcome");
    }
    return result;
}

std::expected<std::filesystem::path, std::string> WorkspaceLifecycle::WriteIntent(
    const LifecycleIntent& intent) const {
    const std::filesystem::path operation_dir =
        workspace_dir_ / "lifecycle" / platform::Utf8ToPath(intent.operation_id);
    std::error_code ec;
    std::filesystem::create_directories(operation_dir, ec);
    if (ec) {
        return std::unexpected("lifecycle 目录建不起: " + platform::PathToUtf8(operation_dir) +
                               ": " + ec.message());
    }
    bool exists = false;
    if (!WriteTextExclusive(operation_dir / "intent.json", intent.ToJson().dump(), &exists)) {
        if (exists) {
            return std::unexpected("lifecycle.intent_exists: operation_id 不得复用: " +
                                   intent.operation_id);
        }
        return std::unexpected("lifecycle.intent_write_failed: " +
                               platform::PathToUtf8(operation_dir / "intent.json"));
    }
    return operation_dir;
}

std::expected<void, std::string> WorkspaceLifecycle::WriteResult(
    const LifecycleResult& result) const {
    const std::filesystem::path operation_dir =
        workspace_dir_ / "lifecycle" / platform::Utf8ToPath(result.operation_id);
    return WriteTextAtomicIfAbsent(operation_dir / "result.json", result.ToJson().dump(),
                                   "lifecycle.result_exists");
}

std::optional<LifecycleIntent> WorkspaceLifecycle::ReadIntent(
    const std::filesystem::path& operation_dir) {
    const auto json = ReadJsonFile(operation_dir / "intent.json");
    if (!json.has_value()) {
        return std::nullopt;
    }
    return LifecycleIntent::FromJson(*json);
}

std::optional<LifecycleResult> WorkspaceLifecycle::ReadResult(
    const std::filesystem::path& operation_dir) {
    const auto json = ReadJsonFile(operation_dir / "result.json");
    if (!json.has_value()) {
        return std::nullopt;
    }
    return LifecycleResult::FromJson(*json);
}

nlohmann::json SessionTombstone::ToJson() const {
    nlohmann::json json = nlohmann::json::object();
    json["schema_version"] = schema_version;
    json["session_id"] = session_id;
    json["deleted_at_ms"] = deleted_at_ms;
    json["reason"] = reason;
    json["last_event_hash"] =
        last_event_hash.has_value() ? nlohmann::json(*last_event_hash) : nlohmann::json(nullptr);
    // T15-B:范围三件(首 hash/行数)。schema 1 旧档缺键读默认,不回写。
    json["first_event_hash"] =
        first_event_hash.has_value() ? nlohmann::json(*first_event_hash) : nlohmann::json(nullptr);
    json["event_count"] = event_count;
    json["operation_id"] = operation_id;
    return json;
}

std::optional<SessionTombstone> SessionTombstone::FromJson(const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::nullopt;
    }
    SessionTombstone tombstone;
    if (!json.contains("session_id") || !json.at("session_id").is_string()) {
        return std::nullopt;
    }
    tombstone.session_id = json.at("session_id").get<std::string>();
    if (json.contains("deleted_at_ms") && json.at("deleted_at_ms").is_number_integer()) {
        tombstone.deleted_at_ms = json.at("deleted_at_ms").get<std::int64_t>();
    }
    if (json.contains("reason") && json.at("reason").is_string()) {
        tombstone.reason = json.at("reason").get<std::string>();
    }
    if (json.contains("last_event_hash") && json.at("last_event_hash").is_string()) {
        tombstone.last_event_hash = json.at("last_event_hash").get<std::string>();
    }
    if (json.contains("first_event_hash") && json.at("first_event_hash").is_string()) {
        tombstone.first_event_hash = json.at("first_event_hash").get<std::string>();
    }
    if (json.contains("event_count") && json.at("event_count").is_number_unsigned()) {
        tombstone.event_count = json.at("event_count").get<std::uint64_t>();
    }
    if (json.contains("operation_id") && json.at("operation_id").is_string()) {
        tombstone.operation_id = json.at("operation_id").get<std::string>();
    }
    return tombstone;
}

std::expected<void, std::string> WriteSessionTombstone(const std::filesystem::path& tombstones_dir,
                                                       const SessionTombstone& tombstone) {
    std::error_code ec;
    std::filesystem::create_directories(tombstones_dir, ec);
    if (ec) {
        return std::unexpected("tombstones 目录建不起: " + platform::PathToUtf8(tombstones_dir));
    }
    const std::filesystem::path path =
        tombstones_dir / platform::Utf8ToPath(tombstone.session_id + ".json");
    bool exists = false;
    if (!WriteTextExclusive(path, tombstone.ToJson().dump(), &exists)) {
        if (exists) {
            return std::unexpected("lifecycle.tombstone_exists: 一枚 session 只删一次: " +
                                   tombstone.session_id);
        }
        return std::unexpected("tombstone 写失败: " + platform::PathToUtf8(path));
    }
    return {};
}

std::optional<SessionTombstone> ReadSessionTombstone(const std::filesystem::path& tombstones_dir,
                                                     const std::string& session_id) {
    const auto json = ReadJsonFile(tombstones_dir / platform::Utf8ToPath(session_id + ".json"));
    if (!json.has_value()) {
        return std::nullopt;
    }
    return SessionTombstone::FromJson(*json);
}

// ---------------------------------------------------------------------------
// 时钟注入默认实现
// ---------------------------------------------------------------------------

std::string SessionManagerClock::Random6() const {
    static const char kPool[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    static std::mt19937 rng(std::random_device{}());
    std::string out;
    for (int index = 0; index < 6; ++index) {
        out += kPool[rng() % (sizeof(kPool) - 1)];
    }
    return out;
}

SessionLockOwner SessionManagerClock::LockOwner() const {
    SessionLockOwner owner;
    owner.pid = platform::CurrentProcessId();
    owner.process_start_token = CurrentProcessStartToken();
    owner.acquired_at_ms = WallMs();
    return owner;
}

// ---------------------------------------------------------------------------
// EventRef
// ---------------------------------------------------------------------------

nlohmann::json EventRef::ToJson() const {
    nlohmann::json json = nlohmann::json::object();
    json["session_id"] = session_id;
    json["event_id"] = event_id;
    json["event_hash"] = event_hash;
    return json;
}

std::optional<EventRef> EventRef::FromJson(const nlohmann::json& json) {
    if (!json.is_object()) {
        return std::nullopt;
    }
    EventRef ref;
    const auto read_string = [&](const char* key, std::string* out) {
        return json.contains(key) && json.at(key).is_string() &&
               (*out = json.at(key).get<std::string>(), true);
    };
    if (!read_string("session_id", &ref.session_id) || !read_string("event_id", &ref.event_id) ||
        !read_string("event_hash", &ref.event_hash)) {
        return std::nullopt;
    }
    return ref;
}

// ---------------------------------------------------------------------------
// Journal 事实扫描(恢复器/硬门共用;单遍,不重放状态机)
// ---------------------------------------------------------------------------

MainJournalFacts ScanStreamFacts(const std::filesystem::path& stream_path) {
    MainJournalFacts facts;
    std::ifstream file(stream_path, std::ios::binary);
    if (!file.is_open()) {
        return facts;  // journal_exists=false
    }
    facts.journal_exists = true;

    const auto touch = [&facts](const EventEnvelope& envelope) {
        ++facts.event_count;
        facts.last_event_id = envelope.event_id;
        facts.last_event_hash = envelope.event_hash;
        if (facts.event_count == 1) {
            facts.first_event_id = envelope.event_id;
            facts.first_event_hash = envelope.event_hash;
        }
    };
    const auto erase = [](std::vector<std::string>* list, const std::string& value) {
        std::erase(*list, value);
    };

    std::string line;
    bool truncated = false;
    facts.verify_ok = true;
    while (std::getline(file, line)) {
        if (file.eof()) {
            truncated = true;  // 尾行缺 '\n'(§16.3 崩溃截断)
        }
        if (line.empty()) {
            facts.verify_ok = false;
            facts.verify_error_code = "verify.empty_line";
            break;
        }
        const auto parsed = nlohmann::json::parse(line, nullptr, false);
        EventEnvelope envelope;
        if (parsed.is_discarded() || ParseAndValidateEventLine(parsed, &envelope).has_value()) {
            facts.verify_ok = false;
            facts.verify_error_code = "verify.bad_line";
            break;
        }
        touch(envelope);
        switch (envelope.kind) {
            case EventKind::RunStarted:
                facts.has_run_started = true;
                facts.start_reason = envelope.payload.value("start_reason", "");
                if (envelope.payload.contains("previous_session_id") &&
                    envelope.payload.at("previous_session_id").is_string()) {
                    facts.previous_session_id =
                        envelope.payload.at("previous_session_id").get<std::string>();
                }
                break;
            case EventKind::SessionClearRequested:
                facts.clear_requested = true;
                facts.clear_requested_next_session_id =
                    envelope.payload.value("next_session_id", "");
                if (envelope.correlation_id.has_value() && !envelope.correlation_id->empty()) {
                    facts.boundary_operation_id = *envelope.correlation_id;
                }
                break;
            case EventKind::ControlCommandRequested:
                facts.command_requested = true;
                facts.command_requested_event_id = envelope.event_id;
                facts.command_id = envelope.payload.value("command_id", "");
                if (facts.boundary_operation_id.empty() && envelope.correlation_id.has_value()) {
                    facts.boundary_operation_id = *envelope.correlation_id;
                }
                break;
            case EventKind::ControlCommandCompleted:
                facts.command_completed = true;
                break;
            case EventKind::RunCompleted:
            case EventKind::RunFailed:
            case EventKind::RunCancelled:
                facts.run_terminal = true;
                facts.run_terminal_kind = EventKindName(envelope.kind);
                break;
            case EventKind::SessionEnded:
                facts.session_ended = true;
                facts.close_quality = envelope.payload.value("close_quality", "");
                if (envelope.payload.contains("next_session_id") &&
                    envelope.payload.at("next_session_id").is_string()) {
                    facts.next_session_id = envelope.payload.at("next_session_id").get<std::string>();
                }
                facts.session_ended_event_id = envelope.event_id;
                facts.session_ended_event_hash = envelope.event_hash;
                break;
            case EventKind::TurnStarted:
                facts.dangling_turn_ids.push_back(envelope.turn_id.value_or(""));
                break;
            case EventKind::TurnCompleted:
            case EventKind::TurnFailed:
            case EventKind::TurnCancelled:
                erase(&facts.dangling_turn_ids, envelope.turn_id.value_or(""));
                break;
            case EventKind::ControlQueueItemEnqueued:
                facts.dangling_queue_item_ids.push_back(envelope.payload.value("item_id", ""));
                break;
            case EventKind::ControlQueueItemDequeued:
            case EventKind::ControlQueueItemCancelled:
            case EventKind::ControlQueueItemExpired:
                erase(&facts.dangling_queue_item_ids, envelope.payload.value("item_id", ""));
                break;
            case EventKind::RecordSelectionStarted:
                facts.dangling_selection_ids.push_back(envelope.payload.value("record_id", ""));
                break;
            case EventKind::RecordSelectionCompleted:
            case EventKind::RecordSelectionCancelled:
            case EventKind::RecordSelectionInterrupted:
                erase(&facts.dangling_selection_ids, envelope.payload.value("record_id", ""));
                break;
            default:
                break;
        }
    }
    if (truncated) {
        facts.truncated_tail = true;
        facts.verify_ok = false;
        facts.verify_error_code = "verify.truncated_tail";
    }
    return facts;
}

SessionStatus DeriveSessionStatusFromFacts(const MainJournalFacts& facts) {
    if (!facts.journal_exists || !facts.has_run_started) {
        // 目录占住了,main 尚未 durable started(§3.3.2 preparing)。
        return SessionStatus::Preparing;
    }
    if (facts.truncated_tail) {
        // 前面完整事件照常 replay,整本判 incomplete,不伪造终态(§16.3)。
        return SessionStatus::Incomplete;
    }
    if (!facts.verify_ok) {
        return SessionStatus::Corrupt;
    }
    if (facts.session_ended) {
        const bool clean =
            facts.close_quality == "clean" && facts.run_terminal_kind == "run.completed";
        return clean ? SessionStatus::Closed : SessionStatus::Incomplete;
    }
    return SessionStatus::Incomplete;  // run 没封/session 没封,都是半场
}

// ---------------------------------------------------------------------------
// SessionManager
// ---------------------------------------------------------------------------

SessionManager::SessionManager(SessionManagerOptions options, SessionManagerClock* clock)
    : options_(std::move(options)) {
    if (clock != nullptr) {
        clock_ = clock;
    }
    // P0-1:key 只吃递进的身份;空身份(旧测试/兜底)按 workspace_root 退
    // cwd_fallback 形状,不再各算各的 hash。
    if (!options_.identity.valid()) {
        options_.identity = workspace::MakeFallbackIdentity(options_.workspace_root);
    }
    workspace_key_ = options_.identity.workspace_key;
    // 账本制:房门不再由 key 拼。已有房按 manifest 反查;没有(新进程第
    // 一次开张前)先按门牌纯函数占个名——与开房路算出的必然同名,真正
    // 的房门以 EnsureWorkspace 的注册口为准。
    if (const auto room = workspace::index::ResolveDirByWorkspaceKey(options_.workspaces_root,
                                                                     workspace_key_);
        room.has_value()) {
        workspace_dir_ = *room;
    } else {
        workspace_dir_ = options_.workspaces_root / platform::Utf8ToPath(
                                                        workspace::index::MakeWorkspaceDirName(
                                                            options_.identity));
    }
}

SessionManager::~SessionManager() = default;

bool SessionManager::EnsureWorkspace(std::string* error) {
    // P0-1:每次开张都走 manifest 对账 + checkout 登记(幂等):首仓原子写
    // v2;已存在则 key 对账(不合即隔离失败,不自动改名)+ last_opened/
    // checkouts 更新。不再"目录在就跳过"——否则 linked worktree 的检出
    // 登记永远缺账。
    auto workspace =
        TrajectoryDirectory::CreateWorkspace(options_.workspaces_root, options_.identity, clock_->WallMs());
    if (!workspace.has_value()) {
        *error = workspace.error();
        return false;
    }
    workspace_dir_ = workspace->workspace_dir();
    return true;
}

std::expected<void, std::string> SessionManager::RegisterCheckout(
    const workspace::WorkspaceIdentity& identity) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return std::unexpected(kManagedOperationUnavailable);
    if (identity.workspace_key != workspace_key_) {
        return std::unexpected("identity.key_mismatch: 登记 key=" + identity.workspace_key +
                               " 与本 workspace key=" + workspace_key_ + " 不合;跨 workspace 切换须封场换账");
    }
    if (const auto registered =
            workspace::OpenOrRegisterWorkspace(options_.workspaces_root, identity, clock_->WallMs());
        !registered.has_value()) {
        return std::unexpected(registered.error());
    }
    return {};
}

std::filesystem::path SessionManager::SessionDirOf(const std::string& session_id) const {
    return workspace_dir_ / "sessions" / platform::Utf8ToPath(session_id);
}

std::string SessionManager::NextMainRunId() const {
    // main run 号按 workspace 既有 session 推最大值:新账新号,新 session 的
    // turn/request/call/local seq 全从新命名空间起号(§3.3.1)。
    int max_number = 0;
    std::error_code ec;
    const std::filesystem::path sessions = workspace_dir_ / "sessions";
    if (std::filesystem::exists(sessions, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(sessions, ec)) {
            if (!CaptureLocalSession(entry.path())) continue;
            const auto manifest = ReadSessionJson(entry.path());
            if (!manifest.has_value() || manifest->main_run_id.rfind("main-", 0) != 0) {
                continue;
            }
            const std::string number = manifest->main_run_id.substr(5);
            if (!number.empty() && std::all_of(number.begin(), number.end(),
                                               [](char c) { return c >= '0' && c <= '9'; })) {
                max_number = std::max(max_number, std::atoi(number.c_str()));
            }
        }
    }
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "main-%04d", max_number + 1);
    return buffer;
}

std::string SessionManager::NewStampId() const {
    std::tm parts{};
    NowStampParts(clock_, &parts);
    return GenerateSessionId(parts.tm_year + 1900, parts.tm_mon + 1, parts.tm_mday, parts.tm_hour,
                             parts.tm_min, parts.tm_sec, clock_->Random6());
}

EventScope SessionManager::MainBaseScope(const SessionManifest& manifest) const {
    // session 边界事件是宿主控制(§5.5:宿主落状态变更才 actor=host);
    // control plane 一律 training_policy=exclude(§5.1)。
    EventScope scope;
    scope.workspace_key = workspace_key_;
    scope.session_id = manifest.session_id;
    scope.run_id = manifest.main_run_id;
    scope.run_kind = options_.main_run_kind;
    scope.actor = Actor::Host;
    scope.origin = Origin::ScheduledHost;
    scope.visibility = {Visibility::HostOnly};
    scope.training_policy = TrainingPolicy::Exclude;
    return scope;
}

std::expected<std::string, std::string> SessionManager::RunLifecycleOp(
    LifecycleOperation operation, const std::string& session_id, const nlohmann::json& parameters,
    const nlohmann::json& outcome) {
    LifecycleIntent intent;
    intent.operation_id = NewStampId();
    intent.operation = LifecycleOperationName(operation);
    intent.workspace_key = workspace_key_;
    intent.session_id = session_id;
    intent.requested_at_ms = clock_->WallMs();
    intent.parameters = parameters;
    const auto intent_dir = lifecycle().WriteIntent(intent);
    if (!intent_dir.has_value()) {
        return std::unexpected(intent_dir.error());
    }
    LifecycleResult result;
    result.operation_id = intent.operation_id;
    result.status = "completed";
    result.completed_at_ms = clock_->WallMs();
    result.outcome = outcome;
    if (const auto written = lifecycle().WriteResult(result); !written.has_value()) {
        return std::unexpected(written.error());
    }
    return intent.operation_id;
}

// ---------------------------------------------------------------------------
// 轨迹 v3 接线点 1:开场的写侧二选一(开关开 = v3,关 = 上方 v2 原路)。
// v3 场的目录/身份合同:无 session.json、无 main.jsonl,主账是
// sessions/<id>/<id>.jsonl,首行 system(seq=1、turnId=null)自带
// session/run/schema 身份,第二行 session.started 立链;此后 v3 写者独占。
// ---------------------------------------------------------------------------

std::expected<ActiveSession, std::string> SessionManager::OpenV3SessionLocked(
    const std::string& start_reason, const std::optional<std::string>& previous_session_id,
    const std::string& launch_cwd_override) {
    SessionManifest manifest;
    // manifest 在 v3 场只住内存(身份/审批档/前驱),不落 session.json——
    // 盘上身份由账首行携带,多落一枚 v2 manifest 会把这场从 resume 候选
    // 里挤掉(LatestResumable 先认 manifest,认到就按 v2 找 main.jsonl)。
    manifest.schema_version = 2;
    manifest.workspace_key = workspace_key_;
    manifest.session_id = NewStampId();
    manifest.launch_cwd = launch_cwd_override.empty() ? options_.launch_cwd : launch_cwd_override;
    manifest.main_run_id = NextMainRunId();
    manifest.run_kind = RunKindName(options_.main_run_kind);
    manifest.start_reason = start_reason;
    manifest.previous_session_id = previous_session_id;
    manifest.status = SessionStatusName(SessionStatus::Preparing);
    manifest.created_at_ms = clock_->WallMs();
    manifest.lubancode_version = options_.lubancode_version;
    manifest.approval_mode = options_.approval_mode;
    manifest.event_schema_version = options_.recorder.event_schema_version;

    auto directory = TrajectoryDirectory::CreateSessionV3(options_.workspaces_root,
                                                          workspace_key_, manifest.session_id);
    if (!directory.has_value()) {
        return std::unexpected("session.create_failed: " + directory.error());
    }
    auto lock_file = AcquireLocalSessionLock(directory->session_dir(), clock_->LockOwner());
    if (!lock_file.has_value()) {
        return std::unexpected("session.lock_failed: " + lock_file.error());
    }
    return AssembleV3SessionLocked(*directory, manifest, *lock_file);
}

std::expected<ActiveSession, std::string> SessionManager::AssembleV3SessionLocked(
    const TrajectoryDirectory& directory, const SessionManifest& manifest, SessionLock& lock_file,
    std::shared_ptr<const ManagedSessionOwnershipPublication> managed_publication,
    std::optional<nlohmann::json> managed_metadata) {
    auto memory_capability = OpenLockedMemory(options_, workspace_key_, directory.session_dir(),
                                              manifest.session_id);
    if (!memory_capability) return std::unexpected("session.memory_open_failed: " + memory_capability.error());
    auto named = OpenLockedNamedResults({workspace_key_, manifest.session_id}, directory.session_dir(), options_.named_result_factory);
    if (!named) return std::unexpected(named.error());
    // 首行 system(§1.2/§4.3):正文是"建场此刻已知"的基础版,宿主递进
    // 完整拼装结果;settingsVersion 从 1 起,后续切换逐次 +1。开张失败按
    // P0-C 同款纪律清 0 字节残留(先放句柄,再按所有权凭据删目标名空文件)。
    nlohmann::json system_extra = nlohmann::json::object({{"settingsVersion", 1}});
    if (options_.v3_opening_participant) {
        auto opening = InvokeOpeningParticipant(options_.v3_opening_participant,
            {directory.session_dir(), manifest.session_id, nullptr, memory_capability->share(), nullptr, named->lease.share()});
        if (!opening) return std::unexpected("session.opening_failed: " + opening.error());
        system_extra.update(*opening);
    }
    if (auto bound = MergeNamedResultBinding(system_extra, named->binding); !bound)
        return std::unexpected(bound.error());
    if (managed_publication) {
        auto checked = CheckManagedPublication(directory, lock_file, *managed_publication);
        if (!checked) return std::unexpected(checked.error());
        if (!managed_metadata) return std::unexpected("managed.session.creation_invalid");
        system_extra["managedSession"] = std::move(*managed_metadata);
    }
    v3::V3WriterOptions writer_options;
    // 会话级事实随 session.started 落账(R2):列表投影的 cwd/run_kind
    // 以此为权威来源,v2 manifest 不再是唯一出处。
    writer_options.launch_cwd = manifest.launch_cwd;
    writer_options.run_kind = manifest.run_kind;
    // 测试专用的提交故障注入(生产恒空):armed 才点火,与 P0-C 同款纪律。
    writer_options.inject_io_failure = options_.v3_main_io_fault;
    writer_options.journal_native_io_probe = std::move(options_.journal_native_io_probe);
    auto writer = v3::V3Writer::Start(directory.v3_stream_path(), manifest.session_id,
                                      manifest.main_run_id, options_.v3_system_content,
                                      std::move(system_extra), std::move(writer_options));
    if (!writer.has_value()) {
        if (managed_publication) memory_capability->CloseWrites();
        named->lease.CloseWrites();
        { auto drop_lock = std::move(lock_file); }
        (void)DiscardUncommittedStream(directory.v3_stream_path());
        return std::unexpected("session.v3_start_failed: " + writer.error());
    }
    ActiveSession session;
    session.directory = directory;
    session.v3_main = std::move(*writer);
    session.manifest = manifest;
    session.lock = std::move(lock_file);
    session.managed_publication = std::move(managed_publication);
    session.memory_capability = std::move(*memory_capability);
    session.named_result_capability = std::move(named->lease);
    // v3 没有 session.json 可翻:状态只住内存,封口/恢复按账面事实。
    session.status = SessionStatus::Running;
    // T11-B:建场基线——起手审批档落 approval.mode.applied(source=launch),
    // 此后的档位事实变更(切档/恢复重算)都在这本账上可追。落不住不拦
    // 开场(基线缺件按缺件读,不伪造),错误走日志。
    {
        v3::EventDraft baseline;
        baseline.kind = v3::EventKindV3::ApprovalModeApplied;
        baseline.payload = nlohmann::json{
            {"mode", ApprovalModeMachineName(options_.approval_mode)},
            {"source", "launch"},
            {"policyVersion", std::string(kApprovalPolicyVersion)}};
        const auto receipt =
            session.v3_main->AppendEvent(std::move(baseline), Durability::ProcessCrash);
        if (receipt.status != v3::WriteReceipt::Status::Committed) {
            platform::LogSink::Instance().Error(
                "trajectory", "v3 审批档基线落账失败: " + receipt.error_code);
            if (session.managed_publication)
                return std::unexpected("managed.session.approval_baseline_failed: " + receipt.error_code);
        }
    }
    return session;
}

std::expected<ActiveSession*, std::string> SessionManager::LaunchManagedSession(
    ManagedSessionDirectory admitted, ManagedSessionCreationAudit creation) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (boundary_in_progress_) return std::unexpected("session.boundary_in_progress: clear/close 未收完");
    if (active_) return std::unexpected("managed.session.active_exists");
    // This transition is permanent even if validation or initialization fails.
    // A caller must never silently retry the same Manager through LocalTrusted.
    managed_mode_ = true;
    try {
        auto checked = CheckManagedPublication(admitted.directory_, admitted.lock_, admitted.publication_);
        if (!checked) return std::unexpected(checked.error());
        const auto& ownership = admitted.publication_.expected;
        if (!ValidManagedCreation(creation, ownership))
            return std::unexpected("managed.session.creation_invalid");
        const auto registered = workspace::index::ResolveDirByWorkspaceKey(options_.workspaces_root, workspace_key_);
        std::error_code error;
        if (ownership.workspace_key != workspace_key_ || !registered ||
            !std::filesystem::equivalent(admitted.directory_.workspace_dir(), *registered, error) || error ||
            ownership.session_id != platform::PathToUtf8(admitted.directory_.session_dir().filename()))
            return std::unexpected("managed.session.workspace_mismatch");
        workspace_dir_ = *registered;
        SessionManifest manifest;
        manifest.schema_version = 2;
        manifest.workspace_key = ownership.workspace_key;
        manifest.session_id = ownership.session_id;
        manifest.launch_cwd = options_.launch_cwd;
        // A new Managed run is qualified by its frozen session ID. It must not
        // read unrelated Local session manifests to allocate its first run.
        manifest.main_run_id = "main-0001";
        manifest.run_kind = RunKindName(options_.main_run_kind);
        manifest.start_reason = "managed_launch";
        manifest.status = SessionStatusName(SessionStatus::Preparing);
        manifest.created_at_ms = clock_->WallMs();
        manifest.lubancode_version = options_.lubancode_version;
        manifest.approval_mode = options_.approval_mode;
        manifest.event_schema_version = options_.recorder.event_schema_version;
        auto metadata = ManagedCreationMetadata(ownership, creation);
        auto publication = std::make_shared<const ManagedSessionOwnershipPublication>(std::move(admitted.publication_));
        auto session = AssembleV3SessionLocked(admitted.directory_, manifest, admitted.lock_,
                                               std::move(publication), std::move(metadata));
        if (!session) return std::unexpected(session.error());
        active_ = std::move(*session);
        return &*active_;
    } catch (const std::exception&) {
        return std::unexpected("managed.session.open_failed");
    } catch (...) {
        return std::unexpected("managed.session.open_failed");
    }
}

std::expected<ActiveSession*, std::string> SessionManager::LaunchSessionV3Locked() {
    // lifecycle:create_session 一次管理操作一只目录(§3.2)——v3 场照记;
    // 这笔账在 workspace 层,不进 session 目录,不影响格式识别。session_id
    // 由开场铸出,intent 记到场名(v2 路 intent 在开卷前、这里在开卷后,
    // 差别只是失败时 lifecycle 少一笔,不留半账)。
    auto session = OpenV3SessionLocked("process_launch", std::nullopt);
    if (!session.has_value()) {
        return std::unexpected(session.error());
    }
    const std::string create_op = NewStampId();
    LifecycleIntent intent;
    intent.operation_id = create_op;
    intent.operation = LifecycleOperationName(LifecycleOperation::CreateSession);
    intent.workspace_key = workspace_key_;
    intent.session_id = session->session_id();
    intent.requested_at_ms = clock_->WallMs();
    intent.parameters["start_reason"] = "process_launch";
    if (const auto intent_dir = lifecycle().WriteIntent(intent); !intent_dir.has_value()) {
        return std::unexpected("session.lifecycle_intent_failed: " + intent_dir.error());
    }
    LifecycleResult result;
    result.operation_id = create_op;
    result.status = "completed";
    result.completed_at_ms = clock_->WallMs();
    result.outcome["session_dir"] = platform::PathToUtf8(session->session_dir());
    result.outcome["main_run_id"] = session->manifest.main_run_id;
    result.outcome["trajectory_format"] = "v3";
    if (const auto written = lifecycle().WriteResult(result); !written.has_value()) {
        return std::unexpected("session.lifecycle_result_failed: " + written.error());
    }
    active_ = std::move(*session);
    return &*active_;
}

std::expected<ActiveSession*, std::string> SessionManager::LaunchSession() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return std::unexpected(kManagedOperationUnavailable);
    if (boundary_in_progress_) {
        return std::unexpected("session.boundary_in_progress: clear/close 未收完");
    }
    if (active_.has_value()) {
        return std::unexpected("session.already_active: 已有 active session(" +
                               active_->session_id() + "),先 clear/close 再开");
    }
    std::string error;
    if (!EnsureWorkspace(&error)) {
        return std::unexpected(error);
    }
    // 轨迹 v3 接线点 1 收口(V3-LEGACY-01,2026-09-24):v2 新建写口退役,
    // 建场唯一 v3。旧开关 LUBANCODE_TRAJECTORY_V3_NEW_SESSIONS=0 不再分流
    // ——显式关只经 WarnV2NewSessionRetired 记一条迁移告警,照走 v3。
    // v2 建账只剩旧盘善后两路:恢复收养(ContinueNewSide 补旧账)与 v2
    // 活场 clear 换账,不经此函数。
    v3::WarnV2NewSessionRetired();
    return LaunchSessionV3Locked();
}

SessionManager::ClosureEvidence SessionManager::CloseActiveWork(
    ActiveSession* session, ClearParticipant* participant, const std::string& cancel_reason,
    const std::string& selection_interrupt_reason) {
    ClosureEvidence evidence;
    // 活动 main turn 先收——run terminal 的硬前提(§6.2)。
    const std::string turn_id = participant->CancelActiveTurn();
    if (!turn_id.empty()) {
        RecordRequest request;
        request.kind = EventKind::TurnCancelled;
        request.scope = session->main->base_scope();
        request.scope.turn_id = turn_id;
        request.payload["reason"] = cancel_reason;
        const auto receipt = session->main->Record(request, Durability::PowerLoss);
        if (receipt.status == RecordReceipt::Status::Committed) {
            evidence.turn_cancelled_event_id = receipt.event_id;
        } else {
            evidence.unknown_present = true;
        }
    }
    // 未送达 queue item 逐枚 cancelled,不能清完内存便没了下文(§3.3.1)。
    for (const std::string& item_id : participant->CancelQueuedItems()) {
        RecordRequest request;
        request.kind = EventKind::ControlQueueItemCancelled;
        request.scope = session->main->base_scope();
        request.payload["item_id"] = item_id;
        request.payload["reason"] = cancel_reason;
        const auto receipt = session->main->Record(request, Durability::PowerLoss);
        if (receipt.status == RecordReceipt::Status::Committed) {
            evidence.queue_cancelled_event_ids.push_back(receipt.event_id);
        } else {
            evidence.unknown_present = true;
        }
    }
    // /record 选段先封 interrupted,不得跨 session 暗续(§3.3.1/§14.3)。
    const std::string selection_id = participant->ActiveRecordSelectionId();
    if (!selection_id.empty()) {
        RecordRequest request;
        request.kind = EventKind::RecordSelectionInterrupted;
        request.scope = session->main->base_scope();
        request.payload["record_id"] = selection_id;
        request.payload["reason"] = selection_interrupt_reason;
        const auto receipt = session->main->Record(request, Durability::PowerLoss);
        if (receipt.status == RecordReceipt::Status::Committed) {
            evidence.selection_interrupted_event_id = receipt.event_id;
        } else {
            evidence.unknown_present = true;
        }
    }
    // 已在跑 child 的收口申报:没收口或 unknown 都不算干净(§3.3.1)。
    for (const ClearParticipant::ChildClosure& child : participant->CancelActiveChildren()) {
        if (!child.terminal_written || child.unknown) {
            evidence.unknown_present = true;
        }
    }
    return evidence;
}

ClearOutcome SessionManager::Clear(const ClearRequest& request, ClearParticipant* participant) {
    // 快路径:换账掌管中直接回忙,不排队压 mutex(§3.3.1"重复请求要排队
    // 或回 clear_in_progress",这里选回忙)。
    if (boundary_in_progress_.load()) {
        ClearOutcome busy;
        busy.error_code = "clear.busy";
        busy.message = "同一时刻只许一场 clear(§3.3.1)";
        return busy;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ClearOutcome outcome;
    if (managed_mode_) { outcome.error_code = kManagedOperationUnavailable; return outcome; }
    const auto fail = [&outcome](std::string code, std::string message) {
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    if (boundary_in_progress_.load()) {
        return fail("clear.busy", "同一时刻只许一场 clear(§3.3.1)");
    }
    if (!active_.has_value() || active_->status != SessionStatus::Running) {
        return fail("clear.no_active_session", "没有可换的 active running session");
    }
    if (options_.named_result_factory) return fail("named_result.cross_session_unsupported", "external named storage does not support clear");
    NullClearParticipant null_participant;
    if (participant == nullptr) {
        participant = &null_participant;
    }
    // 串行闸(锁内置位,门闩析构时仍在锁内复位):八步掌管期间,并发
    // 重复请求一律 clear.busy。
    boundary_in_progress_ = true;
    struct Gate {
        std::atomic<bool>& flag;
        ~Gate() { flag = false; }
    } gate{boundary_in_progress_};
    // 接线点 1 收尾棒:v3 场走 clear 八步的 v3 折算(关当前场开新场,
    // §3.3.1 语义同源);v2 原路(下方)一字不动。V3-LEGACY-01(2026-09-24)
    // 起 v2 活场只剩一个来路:恢复收养旧盘上未竟的 v2 换账(ContinueNewSide)
    // ——launch/resume 已建不出 v2 场,这条 v2 clear 是旧盘善后,不是新写口。
    if (active_->is_v3()) {
        return ClearV3Locked(request, participant);
    }

    ActiveSession& old = *active_;
    outcome.old_session_id = old.session_id();
    outcome.old_main_run_id = old.manifest.main_run_id;

    // ---- 第 1 步:新 session_id create-new 建新目录,session.json(preparing)。
    SessionManifest new_manifest;
    new_manifest.schema_version = 2;
    new_manifest.workspace_key = workspace_key_;
    new_manifest.session_id = NewStampId();
    new_manifest.launch_cwd = old.manifest.launch_cwd;
    new_manifest.main_run_id = NextMainRunId();
    new_manifest.start_reason = "clear";
    new_manifest.previous_session_id = old.session_id();
    new_manifest.status = SessionStatusName(SessionStatus::Preparing);
    new_manifest.created_at_ms = clock_->WallMs();
    new_manifest.lubancode_version = old.manifest.lubancode_version;
    new_manifest.approval_mode = old.manifest.approval_mode.value_or(options_.approval_mode);
    new_manifest.run_kind = RunKindName(options_.main_run_kind);
    new_manifest.event_schema_version = options_.recorder.event_schema_version;

    auto new_directory = TrajectoryDirectory::CreateSession(options_.workspaces_root,
                                                            workspace_key_, new_manifest);
    if (!new_directory.has_value()) {
        // 第 1 步失败:旧 session 仍可用,clear 返回失败(§3.3.1)。
        return fail("clear.step1_failed", new_directory.error());
    }
    auto new_lock = AcquireLocalSessionLock(new_directory->session_dir(), clock_->LockOwner());
    if (!new_lock.has_value()) {
        return fail("clear.step1_failed", new_lock.error());
    }
    auto memory_capability = OpenLockedMemory(options_, workspace_key_, new_directory->session_dir(),
                                              new_manifest.session_id);
    if (!memory_capability) return fail("clear.step1_failed", memory_capability.error());
    outcome.boundary_operation_id = NewStampId();
    const std::string create_op = NewStampId();
    LifecycleIntent intent;
    intent.operation_id = create_op;
    intent.operation = LifecycleOperationName(LifecycleOperation::CreateSession);
    intent.workspace_key = workspace_key_;
    intent.session_id = new_manifest.session_id;
    intent.requested_at_ms = clock_->WallMs();
    intent.parameters["start_reason"] = "clear";
    intent.parameters["previous_session_id"] = old.session_id();
    intent.parameters["boundary_operation_id"] = outcome.boundary_operation_id;
    if (const auto intent_dir = lifecycle().WriteIntent(intent); !intent_dir.has_value()) {
        return fail("clear.step1_failed", intent_dir.error());
    }
    LifecycleResult create_result;
    create_result.operation_id = create_op;
    create_result.status = "completed";
    create_result.completed_at_ms = clock_->WallMs();
    create_result.outcome["session_dir"] = platform::PathToUtf8(new_directory->session_dir());
    create_result.outcome["status"] = SessionStatusName(SessionStatus::Preparing);
    if (const auto written = lifecycle().WriteResult(create_result); !written.has_value()) {
        return fail("clear.step1_failed", written.error());
    }
    outcome.new_session_id = new_manifest.session_id;
    outcome.new_main_run_id = new_manifest.main_run_id;
    outcome.new_session_prepared = true;

    // ---- 第 2 步:旧 main 写 qualified requested + session.clear_requested,
    // 均落 PowerLoss 档(append 后即 fsync,§7.4)。
    RecordRequest command_request;
    command_request.kind = EventKind::ControlCommandRequested;
    command_request.scope = old.main->base_scope();
    if (request.user_initiated) {
        command_request.scope.actor = Actor::User;
        command_request.scope.origin = Origin::ExternalUser;
    }
    command_request.payload["command_id"] = request.command_id;
    command_request.payload["command_name"] = "clear";
    command_request.payload["action_name"] = "clear";
    command_request.payload["effect_class"] = "session_boundary";
    command_request.payload["args_ref"] =
        nlohmann::json{{"boundary_operation_id", outcome.boundary_operation_id}};
    command_request.links.correlation_id = outcome.boundary_operation_id;
    const auto requested = old.main->Record(command_request, Durability::PowerLoss);
    if (requested.status != RecordReceipt::Status::Committed) {
        return fail("clear.step2_failed", "control.command.requested 落不了: " + requested.error_code);
    }
    outcome.requested_event_id = requested.event_id;

    RecordRequest clear_request_event;
    clear_request_event.kind = EventKind::SessionClearRequested;
    clear_request_event.scope = old.main->base_scope();
    clear_request_event.payload["next_session_id"] = new_manifest.session_id;
    if (!request.reason.empty()) {
        clear_request_event.payload["reason"] = request.reason;
    }
    clear_request_event.links.correlation_id = outcome.boundary_operation_id;
    const auto clear_requested = old.main->Record(clear_request_event, Durability::PowerLoss);
    if (clear_requested.status != RecordReceipt::Status::Committed) {
        // 换账没立起来:补一枚 command failed,旧 session 仍可用。
        RecordRequest failed_event;
        failed_event.kind = EventKind::ControlCommandFailed;
        failed_event.scope = old.main->base_scope();
        if (request.user_initiated) {
            failed_event.scope.actor = Actor::User;
            failed_event.scope.origin = Origin::ExternalUser;
        }
        failed_event.payload["command_id"] = request.command_id;
        failed_event.payload["reason"] = "clear_requested_write_failed";
        failed_event.payload["error_code"] = clear_requested.error_code;
        (void)old.main->Record(failed_event, Durability::PowerLoss);
        return fail("clear.step2_failed",
                    "session.clear_requested 落不了: " + clear_requested.error_code);
    }
    outcome.clear_requested_event_id = clear_requested.event_id;

    // ---- 第 3 步:停接新活,收口活动执行。session.json 转 closing(照
    // §3.3.2 图;写失败不挡——Journal 才是事实,恢复器会补)。
    SessionManifest closing_manifest = old.manifest;
    (void)TransitionSessionStatus(old.session_dir(), &closing_manifest, SessionStatus::Closing);
    old.manifest = closing_manifest;
    old.status = SessionStatus::Closing;
    const ClosureEvidence evidence =
        CloseActiveWork(&old, participant, "clear", "interrupted_by_clear");
    outcome.turn_cancelled_event_id = evidence.turn_cancelled_event_id;
    outcome.queue_cancelled_event_ids = evidence.queue_cancelled_event_ids;
    outcome.selection_interrupted_event_id = evidence.selection_interrupted_event_id;

    // closed 硬门(§3.3.2):盘上还有未收口的 stream 就不算干净。
    const bool unterminated = !UnterminatedStreamsInSession(old.session_dir()).empty();
    const bool unknown_present = evidence.unknown_present || unterminated;

    // ---- 第 4 步:旧流收齐写 run terminal;有 unknown 便 run.failed,
    // 随后 session.ended 封链。
    const EventKind terminal_kind = unknown_present ? EventKind::RunFailed : EventKind::RunCompleted;
    const auto run_terminal = old.main->FinishRun(terminal_kind, "clear", Durability::PowerLoss);
    if (run_terminal.status != RecordReceipt::Status::Committed) {
        return fail("clear.step4_failed", "run terminal 落不了: " + run_terminal.error_code);
    }
    outcome.old_run_terminal_event_id = run_terminal.event_id;
    outcome.old_run_terminal_kind = EventKindName(terminal_kind);
    outcome.old_close_quality = unknown_present ? "incomplete" : "clean";
    const auto ended = old.main->EndSession("clear", new_manifest.session_id,
                                            outcome.old_close_quality, Durability::PowerLoss);
    if (ended.status != RecordReceipt::Status::Committed) {
        return fail("clear.step4_failed", "session.ended 落不了: " + ended.error_code);
    }
    outcome.old_session_ended_event_id = ended.event_id;
    outcome.old_session_ended_ref = EventRef{old.session_id(), ended.event_id, ended.event_hash};

    // ---- 第 5 步:原子更新旧 session.json——干净收口 closed,否则 incomplete。
    const SessionStatus old_final =
        unknown_present ? SessionStatus::Incomplete : SessionStatus::Closed;
    if (const auto transition = TransitionSessionStatus(old.session_dir(), &old.manifest, old_final,
                                                        /*recovery_collapse=*/true);
        !transition.has_value()) {
        return fail("clear.step5_failed", transition.error());
    }
    old.status = old_final;
    outcome.old_session_json_finalized = true;

    // ---- 第 6 步:新 main 首条 run.started(start_reason=clear,反指旧
    // session 终态事件)+ 第二条跨 session control.command.completed,两条
    // 均逐条 fsync("一并 flush/fsync":第二条落稳前不许走第 7 步)。
    auto new_recorder =
        TrajectoryRecorder::Start(new_directory->main_stream_path(),
                                  new_directory->artifacts_root(), MainBaseScope(new_manifest),
                                  options_.recorder, clock_);
    if (!new_recorder.has_value()) {
        return fail("clear.step6_failed", new_recorder.error());
    }
    nlohmann::json start_extra;
    start_extra["start_reason"] = "clear";
    start_extra["previous_session_id"] = old.session_id();
    start_extra["caused_by_event_ref"] = outcome.old_session_ended_ref.ToJson();
    const auto new_started = new_recorder->WriteRunStarted(start_extra, Durability::PowerLoss);
    if (new_started.status != RecordReceipt::Status::Committed) {
        return fail("clear.step6_failed", "新 main run.started 落不了: " + new_started.error_code);
    }
    outcome.new_run_started_event_id = new_started.event_id;

    RecordRequest completed;
    completed.kind = EventKind::ControlCommandCompleted;
    completed.scope = new_recorder->base_scope();
    if (request.user_initiated) {
        completed.scope.actor = Actor::User;
        completed.scope.origin = Origin::ExternalUser;
    }
    completed.payload["command_id"] = request.command_id;
    completed.payload["status"] = "completed";
    completed.payload["qualified_requested_ref"] =
        nlohmann::json{{"session_id", old.session_id()},
                       {"event_id", outcome.requested_event_id}};
    completed.payload["boundary_operation_id"] = outcome.boundary_operation_id;
    completed.links.correlation_id = outcome.boundary_operation_id;
    const auto new_completed = new_recorder->Record(completed, Durability::PowerLoss);
    if (new_completed.status != RecordReceipt::Status::Committed) {
        return fail("clear.step6_failed",
                    "跨 session command completed 落不了: " + new_completed.error_code);
    }
    outcome.new_command_completed_event_id = new_completed.event_id;

    // ---- 第 7 步:原子更新新 session.json(status=running),再切进程内
    // active 指针。
    ActiveSession new_session;
    new_session.directory = *new_directory;
    new_session.main = std::move(*new_recorder);
    new_session.manifest = new_manifest;
    new_session.lock = std::move(*new_lock);
    new_session.memory_capability = std::move(*memory_capability);
    if (const auto transition = TransitionSessionStatus(
            new_session.session_dir(), &new_session.manifest, SessionStatus::Running);
        !transition.has_value()) {
        return fail("clear.step7_failed", transition.error());
    }
    new_session.status = SessionStatus::Running;
    outcome.new_session_running = true;

    // 旧 recorder 关柄算整本 hash(§8.3),旧锁放掉,末后一次换指针。
    if (const auto sha = old.main->Close(); sha.has_value()) {
        outcome.old_journal_sha256 = *sha;
    }
    old.memory_capability.CloseWrites();
    old.named_result_capability.CloseWrites();
    old.lock.Release();
    active_ = std::move(new_session);
    outcome.active_switched = true;

    // ---- 第 8 步:清内存状态(main history、turn state、临时队列、缓存),
    // 向界面报告 clear 完成(话术归前端,不进 Journal)。
    participant->ResetInMemoryState();
    return outcome;
}

ClearOutcome SessionManager::ClearV3Locked(const ClearRequest& request,
                                           ClearParticipant* participant) {
    // v3 折算表(v2 八步 → v3 事实;无对应物的 outcome 字段留空,不伪造):
    //   第 1 步  新目录+session.json → OpenV3SessionLocked 开新卷(首行
    //           system + session.started,start_reason=clear,previous 指旧
    //           场)+ lifecycle create_session(§3.2)。无 session.json——
    //           盘上身份在账首行。
    //   第 2 步  旧 main control.command.requested + session.clear_requested
    //           → 旧账 command.received(§2.1 命令族,commandId 贯穿)。
    //           v3 无 session.clear_requested 对应 kind,nextSessionId 改随
    //           第 4 步 session.ended 载荷走。
    //   第 3 步  停活收口(turn/queue/selection cancel 事件)→ 运行侧回调
    //           照做;turn 收口账的 v3 对应(input.* 族)属后续棒,有活没
    //           收口如实标 unknown,不冒充写过。
    //   第 4 步  run terminal + session.ended → v3 无 run 概念:只落
    //           session.ended(reason=clear, closeQuality, nextSessionId)。
    //   第 5 步  旧 session.json 转 closed → 无 json 可翻,跳(账面即终态;
    //           old_session_json_finalized 恒 false)。
    //   第 6 步  新 main run.started + 跨场 command.completed → v3 无
    //           run.started(首行身份在账上);跨场账照落 command.completed,
    //           qualifiedRequestedRef 指旧场 command.received(与 resume
    //           交互路同形)。
    //   第 7 步  新 session.json running + 切指针 → 无 json;切 active、放
    //           旧锁(§3.3.2 口径:没有活 writer 的场不攥独占锁)。
    //   第 8 步  清内存 → participant->ResetInMemoryState()(v3_books 重绑
    //           归运行侧 ClearSession;新场 system 回基础版,§4.3 首次请求
    //           三步切换补真身)。
    // 半路失败(第 4/6 步落不了):active 不切、旧锁不放;盘上半开的新场
    // 按 v3 恢复器口径归后续棒续办(与 v2"恢复器续办"同语义,不硬造回滚)。
    ClearOutcome outcome;
    const auto fail = [&outcome](std::string code, std::string message) {
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    ActiveSession& old = *active_;
    outcome.old_session_id = old.session_id();
    outcome.old_main_run_id = old.manifest.main_run_id;
    outcome.boundary_operation_id = NewStampId();

    // ---- 第 1 步:开新 v3 场(先备好,旧账未动;失败则旧场照常可用)。
    auto session = OpenV3SessionLocked("clear", old.session_id());
    if (!session.has_value()) {
        return fail("clear.step1_failed", session.error());
    }
    outcome.new_session_id = session->session_id();
    outcome.new_main_run_id = session->manifest.main_run_id;
    outcome.new_session_prepared = true;
    const std::string create_op = NewStampId();
    LifecycleIntent intent;
    intent.operation_id = create_op;
    intent.operation = LifecycleOperationName(LifecycleOperation::CreateSession);
    intent.workspace_key = workspace_key_;
    intent.session_id = session->session_id();
    intent.requested_at_ms = clock_->WallMs();
    intent.parameters["start_reason"] = "clear";
    intent.parameters["previous_session_id"] = old.session_id();
    intent.parameters["boundary_operation_id"] = outcome.boundary_operation_id;
    intent.parameters["trajectory_format"] = "v3";
    if (const auto intent_dir = lifecycle().WriteIntent(intent); !intent_dir.has_value()) {
        return fail("clear.step1_failed", intent_dir.error());
    }
    LifecycleResult create_result;
    create_result.operation_id = create_op;
    create_result.status = "completed";
    create_result.completed_at_ms = clock_->WallMs();
    create_result.outcome["session_dir"] = platform::PathToUtf8(session->session_dir());
    create_result.outcome["trajectory_format"] = "v3";
    if (const auto written = lifecycle().WriteResult(create_result); !written.has_value()) {
        return fail("clear.step1_failed", written.error());
    }

    // ---- 第 2 步:旧账 command.received(qualified requested 的 v3 对应)。
    v3::EventDraft received;
    received.kind = v3::EventKindV3::CommandReceived;
    received.command_id = request.command_id;
    received.payload = nlohmann::json{{"commandId", request.command_id},
                                      {"commandName", "clear"},
                                      {"actionName", "clear"},
                                      {"effectClass", "session_boundary"},
                                      {"boundaryOperationId", outcome.boundary_operation_id}};
    const auto received_receipt = old.v3_main->AppendEvent(std::move(received), Durability::PowerLoss);
    if (received_receipt.status != v3::WriteReceipt::Status::Committed) {
        return fail("clear.step2_failed",
                    "旧账 command.received 落不了: " + received_receipt.error_code + " " +
                        received_receipt.error_message);
    }
    outcome.requested_event_id = received_receipt.id;

    // ---- 第 3 步:运行侧收口(与 CloseV3Locked 同款;v3 无 turn 收口事件
    // 可落,有活没收口如实标 unknown)。
    bool unknown_present = false;
    if (participant != nullptr) {
        if (!participant->CancelActiveTurn().empty()) {
            unknown_present = true;
        }
        unknown_present = !participant->CancelQueuedItems().empty() || unknown_present;
        for (const ClearParticipant::ChildClosure& child : participant->CancelActiveChildren()) {
            if (!child.terminal_written || child.unknown) {
                unknown_present = true;
            }
        }
    }
    outcome.old_close_quality = unknown_present ? "incomplete" : "clean";

    // ---- 第 4 步:旧场封账 session.ended(reason=clear;nextSessionId 随行)。
    v3::EventDraft ended;
    ended.kind = v3::EventKindV3::SessionEnded;
    ended.payload = nlohmann::json{{"reason", "clear"},
                                   {"closeQuality", outcome.old_close_quality},
                                   {"nextSessionId", session->session_id()}};
    const auto ended_receipt = old.v3_main->AppendEvent(std::move(ended), Durability::PowerLoss);
    if (ended_receipt.status != v3::WriteReceipt::Status::Committed) {
        return fail("clear.step4_failed",
                    "旧账 session.ended 落不了: " + ended_receipt.error_code + " " +
                        ended_receipt.error_message);
    }
    outcome.old_session_ended_event_id = ended_receipt.id;
    outcome.old_session_ended_ref =
        EventRef{old.session_id(), ended_receipt.id, ended_receipt.line_hash};
    outcome.old_journal_sha256 = ended_receipt.line_hash;  // 封账行 hash(§8.3 同口径)
    // 封口后先关写句柄,再推进换场。沿用 checked Close,关闭失败不能冒充
    // 清场成功;保留旧场身份与只读上下文,也不把正常关闭标成 broken。
    if (const auto closed = old.v3_main->Close(); !closed.has_value()) {
        return fail("clear.step4_failed", closed.error());
    }
    old.status = SessionStatus::Closed;  // 只住内存(v3 无 session.json 可翻)

    // ---- 第 5 步:v3 无 session.json,跳——账面 session.ended 即终态。

    // ---- 第 6 步:新场跨场 command.completed(qualifiedRequestedRef 指旧场
    // command.received;与 resume 交互路同形)。
    v3::EventDraft completed;
    completed.kind = v3::EventKindV3::CommandCompleted;
    completed.status = v3::OpStatus::Done;
    completed.command_id = request.command_id;
    completed.payload =
        nlohmann::json{{"status", "completed"},
                       {"qualifiedRequestedRef", nlohmann::json{{"sessionId", old.session_id()},
                                                                {"eventId",
                                                                 outcome.requested_event_id}}},
                       {"boundaryOperationId", outcome.boundary_operation_id}};
    const auto completed_receipt =
        session->v3_main->AppendEvent(std::move(completed), Durability::PowerLoss);
    if (completed_receipt.status != v3::WriteReceipt::Status::Committed) {
        return fail("clear.step6_failed",
                    "跨场 command.completed 落不了: " + completed_receipt.error_code + " " +
                        completed_receipt.error_message);
    }
    outcome.new_command_completed_event_id = completed_receipt.id;

    // ---- 第 7 步:切 active,放旧锁;旧写者随换值自然关柄。
    old.memory_capability.CloseWrites();
    old.named_result_capability.CloseWrites();
    old.lock.Release();
    active_ = std::move(*session);
    outcome.new_session_running = true;
    outcome.active_switched = true;

    // ---- 第 8 步:清内存(账本侧重绑/换场善后归运行侧 ClearSession)。
    participant->ResetInMemoryState();
    return outcome;
}

CloseOutcome SessionManager::CloseV3Locked(const CloseRequest& request,
                                            ClearParticipant* participant) {
    CloseOutcome outcome;
    const auto fail = [&outcome](std::string code, std::string message) {
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    ActiveSession& session = *active_;
    outcome.session_id = session.session_id();
    // 运行侧收口照做(停 turn/收队列/报子代),但 v2 的事件账没有落处——
    // 这些事实的 v3 对应物(turn 收口靠悬空调用 Cancel/queue 的 input.*
    // 事件族)属后续棒,这里如实以 unknown 标记,不冒充写过。
    bool unknown_present = false;
    if (participant != nullptr) {
        if (!participant->CancelActiveTurn().empty()) {
            unknown_present = true;  // 活动 turn 被掐:v3 turn 收口账未接,如实标
        }
        unknown_present = !participant->CancelQueuedItems().empty() || unknown_present;
        for (const ClearParticipant::ChildClosure& child : participant->CancelActiveChildren()) {
            if (!child.terminal_written || child.unknown) {
                unknown_present = true;
            }
        }
    }
    outcome.close_quality = unknown_present ? "incomplete" : "clean";
    // 封账:session.ended(PowerLoss)。v3 没有 run 概念,也不写 session.json。
    v3::EventDraft ended;
    ended.kind = v3::EventKindV3::SessionEnded;
    ended.payload = nlohmann::json{{"reason", request.reason},
                                   {"closeQuality", outcome.close_quality}};
    const auto receipt = session.v3_main->AppendEvent(std::move(ended), Durability::PowerLoss);
    if (receipt.status != v3::WriteReceipt::Status::Committed) {
        return fail("close.step2_failed",
                    "session.ended 落不了: " + receipt.error_code + " " + receipt.error_message);
    }
    outcome.journal_sha256 = receipt.line_hash;
    // session.ended 落稳后先关写句柄,再交还独占锁。仅放锁不关柄时,
    // Windows 仍拒绝删除/改名;管理器存活期间关闭的会话也应能管理。
    // 保留 v3_main 对象,不让 ActiveSession::is_v3() 与只读查询丢身份。
    if (const auto closed = session.v3_main->Close(); !closed.has_value()) {
        return fail("close.step3_failed", closed.error());
    }
    session.status = SessionStatus::Closed;
    // 封口即放锁(§3.3.2 同一口径:没有活 writer 的场不攥独占锁)。
    session.memory_capability.CloseWrites();
    session.named_result_capability.CloseWrites();
    session.lock.Release();
    return outcome;
}

CloseOutcome SessionManager::Close(const CloseRequest& request, ClearParticipant* participant) {
    // 快路径:与 clear 同一把串行闸,掌管中直接回忙。
    if (boundary_in_progress_.load()) {
        CloseOutcome busy;
        busy.error_code = "close.busy";
        busy.message = "clear/close 未收完";
        return busy;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    CloseOutcome outcome;
    const auto fail = [&outcome](std::string code, std::string message) {
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    if (boundary_in_progress_.load()) {
        return fail("close.busy", "clear/close 未收完");
    }
    if (!active_.has_value() || active_->status != SessionStatus::Running) {
        return fail("close.no_active_session", "没有可封的 active running session");
    }
    boundary_in_progress_ = true;
    struct Gate {
        std::atomic<bool>& flag;
        ~Gate() { flag = false; }
    } gate{boundary_in_progress_};
    // 接线点 1:v3 场走 v3 封账(session.ended),v2 原路一字不动。
    if (active_->is_v3()) {
        return CloseV3Locked(request, participant);
    }

    ActiveSession& session = *active_;
    outcome.session_id = session.session_id();
    // running -> closing:拒绝新活,只收 terminal(§3.3.2)。
    SessionManifest closing_manifest = session.manifest;
    (void)TransitionSessionStatus(session.session_dir(), &closing_manifest, SessionStatus::Closing);
    session.manifest = closing_manifest;
    session.status = SessionStatus::Closing;

    const ClosureEvidence evidence =
        CloseActiveWork(&session, participant, request.reason, "interrupted_by_" + request.reason);
    // closed 硬门:session 内 active stream count 必须为 0;收不回记
    // unknown,不写 clean closed(§3.3.2)。
    const bool unterminated = !UnterminatedStreamsInSession(session.session_dir()).empty();
    const bool unknown_present = evidence.unknown_present || unterminated;
    outcome.close_quality = unknown_present ? "incomplete" : "clean";

    const EventKind terminal_kind = unknown_present ? EventKind::RunFailed : EventKind::RunCompleted;
    const auto run_terminal = session.main->FinishRun(terminal_kind, request.reason,
                                                      Durability::PowerLoss);
    if (run_terminal.status != RecordReceipt::Status::Committed) {
        return fail("close.step2_failed", "run terminal 落不了: " + run_terminal.error_code);
    }
    outcome.run_terminal_kind = EventKindName(terminal_kind);
    const auto ended = session.main->EndSession(request.reason, std::nullopt, outcome.close_quality,
                                                Durability::PowerLoss);
    if (ended.status != RecordReceipt::Status::Committed) {
        return fail("close.step3_failed", "session.ended 落不了: " + ended.error_code);
    }
    const SessionStatus final_status =
        unknown_present ? SessionStatus::Incomplete : SessionStatus::Closed;
    if (const auto transition = TransitionSessionStatus(
            session.session_dir(), &session.manifest, final_status, /*recovery_collapse=*/true);
        !transition.has_value()) {
        return fail("close.step4_failed", transition.error());
    }
    session.status = final_status;
    if (const auto sha = session.main->Close(); sha.has_value()) {
        outcome.journal_sha256 = *sha;
    }
    // 封口即放锁:没有活 writer 的 session 不许再攥独占锁(§3.3.2)。
    session.memory_capability.CloseWrites();
    session.named_result_capability.CloseWrites();
    session.lock.Release();
    return outcome;
}

// ---------------------------------------------------------------------------
// resume-as-new(§10.4 七步)
// ---------------------------------------------------------------------------

std::string SessionManager::LatestResumableSessionId() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return {}; // No Managed recovery/read contract yet.
    return LatestResumableSessionIdLocked();
}

std::expected<void, std::string> SessionManager::UpdateApprovalMode(ApprovalMode mode) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return std::unexpected(kManagedOperationUnavailable);
    if (!active_.has_value()) {
        return std::unexpected("session.no_active_session: 没有可更新审批档的活动场");
    }
    // 只在 running 态改:clear/close 封口中或已封口的场,session.json 是
    // 终态账,不再翻改(切档只在内存生效,下一次开张按起手配置走)。
    if (active_->status != SessionStatus::Running) {
        return std::unexpected("session.not_running: 场已不在 running 态,审批档不再回写");
    }
    // T11-B / V3-GAP-06:v3 场审批档自本批起落 approval.mode.applied 事实行
    //(档位变更与单次审批分家;载荷带来源/策略版本)。无 session.json 的
    // 状况不变——盘上事实在 v3 主账,内存 manifest 同步翻。事件落不住时
    // 如实回告,切档内存份照 v2 老规矩不翻(两本账不岔开)。
    if (active_->is_v3()) {
        v3::EventDraft applied;
        applied.kind = v3::EventKindV3::ApprovalModeApplied;
        applied.payload = nlohmann::json{
            {"mode", ApprovalModeMachineName(mode)},
            {"source", "user_toggle"},
            {"policyVersion", std::string(kApprovalPolicyVersion)}};
        if (active_->manifest.approval_mode.has_value()) {
            applied.payload["oldMode"] = ApprovalModeMachineName(*active_->manifest.approval_mode);
        }
        const auto receipt =
            active_->v3_main->AppendEvent(std::move(applied), Durability::ProcessCrash);
        if (receipt.status != v3::WriteReceipt::Status::Committed) {
            return std::unexpected("session.approval_mode_write_failed: " + receipt.error_code +
                                   " " + receipt.error_message);
        }
        active_->manifest.approval_mode = mode;
        return {};
    }
    // 先写盘再改内存份:盘上写失败时内存仍是旧档,两本账不会岔开。
    SessionManifest updated = active_->manifest;
    updated.approval_mode = mode;
    if (const auto written = WriteSessionJsonAtomic(active_->session_dir(), updated);
        !written.has_value()) {
        return std::unexpected("session.approval_mode_write_failed: " + written.error());
    }
    active_->manifest = std::move(updated);
    return {};
}

// v3 链输入 → ReplayMessage(有效对话;§4.10:只取本账链,compact 内部
// 问答/prompt 从未入链,天然排除)。工具配对键统一 actionId:assistant
// 调用块的 provider 调用号经 FoldToolActions 换成 actionId,与 tool 消息
// 的 tool_call_id 同键(§4.15 全局调用身份)。context_summary 是链上的
// 生效摘要,按 user 消息进有效对话(§4.10"生效摘要 + 保留消息")。
// (原住匿名命名空间;接线点 1 收尾棒起升为公开投影——resume 第 3 步与
// FoldMainReplay 的 v3 分支[/export、/copy 的 ReplayState 取数口]共用。)
std::vector<ReplayMessage> EffectiveConversationFromV3(const v3::V3Ledger& ledger,
                                                       const v3::ModelContext& context) {
    std::map<std::string, std::string> provider_call_to_action;
    for (const auto& action : v3::FoldToolActions(ledger)) {
        if (action.provider_reply_required && action.provider_tool_call_id.has_value() && !action.provider_tool_call_id->empty()) {
            provider_call_to_action[*action.provider_tool_call_id] = action.tool_call_id;
        }
    }
    std::vector<ReplayMessage> conversation;
    for (const auto& input : context.inputs) {
        const nlohmann::json& body = input.message;
        if (!body.is_object()) {
            continue;
        }
        ReplayMessage message;
        message.source_event_id = input.message_id;
        const auto append_text = [&message](const nlohmann::json& content) {
            if (content.is_string()) {
                message.blocks.push_back(nlohmann::json{{"type", "text"}, {"text", content}});
                return;
            }
            if (content.is_array()) {
                for (const auto& part : content) {
                    if (part.is_object() && part.value("type", std::string()) == "text" &&
                        part.contains("text")) {
                        message.blocks.push_back(
                            nlohmann::json{{"type", "text"}, {"text", part["text"]}});
                    } else if (message.role == ReplayMessage::Role::Assistant && part.is_object() &&
                               part.value("type", std::string()) == "thinking" && part.contains("text")) {
                        // 原块保留签名和原生 reasoning item,不能在恢复时只挑正文。
                        message.blocks.push_back(part);
                    }
                }
            }
        };
        const std::string role = body.value("role", std::string("user"));
        if (role == "assistant") {
            message.role = ReplayMessage::Role::Assistant;
            if (body.contains("content")) {
                append_text(body["content"]);
            }
            if (body.contains("tool_calls") && body["tool_calls"].is_array()) {
                for (const auto& call : body["tool_calls"]) {
                    if (!call.is_object()) {
                        continue;
                    }
                    nlohmann::json block{{"type", "tool_call"}};
                    const std::string provider_id = call.value("id", std::string());
                    const auto mapped = provider_call_to_action.find(provider_id);
                    block["call_id"] = mapped != provider_call_to_action.end() ? mapped->second
                                                                               : provider_id;
                    if (call.contains("function") && call["function"].is_object()) {
                        block["name"] = call["function"].value("name", std::string());
                        nlohmann::json arguments =
                            nlohmann::json::parse(call["function"].value("arguments", std::string("{}")),
                                                  nullptr, /*allow_exceptions=*/false);
                        block["arguments"] =
                            arguments.is_discarded() ? nlohmann::json::object() : arguments;
                    }
                    message.blocks.push_back(std::move(block));
                }
            }
        } else if (role == "tool") {
            message.role = ReplayMessage::Role::Tool;
            message.call_id = body.value("tool_call_id", std::string());
            // 回喂语义(P1-B/FA-02):写侧把最终回喂结果的 is_error 落在最终
            // tool 消息本体;读取从本体还原,不从执行终态猜。旧账缺键 =
            // false(写侧只写真值)。
            if (body.contains("is_error") && body["is_error"].is_boolean()) {
                message.is_error = body["is_error"].get<bool>();
            }
            if (body.contains("content")) {
                append_text(body["content"]);
            }
        } else {
            // user / context_summary(摘要按 user 消息携带,与 v2 投影同形)。
            message.role = ReplayMessage::Role::User;
            if (body.contains("content")) {
                append_text(body["content"]);
            }
        }
        conversation.push_back(std::move(message));
    }
    return conversation;
}

// ---------------------------------------------------------------------------
// resume 沿源链折算(D2:§4.10 第 3-4 条)
//
// 有效对话不再只折直接源本账链,而是沿 resume.source.attached 链遍历
// (reader 的 ProjectResume:逐级验五键、按场去重、防环、深度护栏),
// 祖先场历史全部进新场模型上下文;折出的史同时落成新账抄本(第 6.5
// 步),新场链自足——首笔请求的 prepared.inputMessageRefs 与实发消息
// 一致,不再账实分离。链有缺口(祖先缺失/hash 对不上/环/超深)时
// 精确恢复拒绝(§4.10"源缺失时……精确上下文恢复应拒绝")。
// ---------------------------------------------------------------------------

// 链折算的产出:有效对话(链序:最老祖先 → 直接源)+ 逐位对应的新场
// 抄本草稿。ResumeAsNewV3Locked 的第 6.5 步消费(session_manager.hpp
// 前向引用)。
struct V3ResumeFold {
    std::vector<ReplayMessage> conversation;
    std::vector<v3::MessageDraft> imports;
};

namespace {

// 折算失败:code ∈ {"corrupt"(源账读不动),"chain"(来源链验不过)}。
struct V3FoldError {
    std::string code;
    std::string message;
};

// 一场账的 provider 调用号 → actionId 配对键(EffectiveConversation
// FromV3 同源;链折算各段各建一份)。
std::map<std::string, std::string> ProviderCallToActionMap(const v3::V3Ledger& ledger) {
    std::map<std::string, std::string> mapping;
    for (const auto& action : v3::FoldToolActions(ledger)) {
        if (action.provider_reply_required && action.provider_tool_call_id.has_value() && !action.provider_tool_call_id->empty()) {
            mapping[*action.provider_tool_call_id] = action.tool_call_id;
        }
    }
    return mapping;
}

// message 正文里的 text 块(string 或 blocks 数组两形,与
// EffectiveConversationFromV3 同规则)。
void AppendConversationText(const nlohmann::json& content, ReplayMessage* out) {
    const auto append_text = [out](const nlohmann::json& text) {
        out->blocks.push_back(nlohmann::json{{"type", "text"}, {"text", text}});
    };
    if (content.is_string()) {
        append_text(content);
        return;
    }
    if (!content.is_array()) {
        return;
    }
    for (const auto& part : content) {
        if (part.is_object() && part.value("type", std::string()) == "text" && part.contains("text")) {
            append_text(part["text"]);
        } else if (out->role == ReplayMessage::Role::Assistant && part.is_object() &&
                   part.value("type", std::string()) == "thinking" && part.contains("text")) {
            out->blocks.push_back(part);
        }
    }
}

// 一枚链输入折成两件:有效对话消息 + 新场抄本草稿。键规则:
//   对话配对键(call_id):多段链(有祖先)带来源场名("<场>/<action-N>",
//     段间不撞);单源照旧裸键——现行 wire 形状不惊动。
//   抄本键(messageId/turnId/actionId/requestId…/正文 tool_call_id):
//     恒带来源场名——与写者发号空间(msg-000001 等)永不撞,且抄本在
//     新账里自配对(新账没有祖先的工具事件账,provider 号配不出对)。
// is_copy:本段账上的跨场抄本(sourceMessageRef 带跨场来源键)——
// 键已带场名,原样沿用。
std::expected<V3ResumeFold, V3FoldError> FoldV3ResumeChain(
    const v3::V3Ledger& own, const std::filesystem::path& own_stream) {
    struct RefusedLocalSource { std::string error; };
    auto projection = [&]() -> std::expected<v3::ResumeProjection, std::string> {
        try {
            return v3::ProjectResume(own, [&](const std::string& session_id) {
                if (!IsSafeSingleSegment(session_id))
                    throw RefusedLocalSource{"managed.ownership.invalid_source"};
                const auto directory = own_stream.parent_path().parent_path() /
                    platform::Utf8ToPath(session_id);
                std::error_code error;
                const auto status = std::filesystem::symlink_status(directory, error);
                if (error == std::errc::no_such_file_or_directory ||
                    (!error && status.type() == std::filesystem::file_type::not_found))
                    return directory / platform::Utf8ToPath(session_id + ".jsonl");
                auto local = CaptureLocalSession(directory);
                if (!local) throw RefusedLocalSource{local.error()};
                return directory / platform::Utf8ToPath(session_id + ".jsonl");
            });
        } catch (const RefusedLocalSource& refused) {
            return std::unexpected(refused.error);
        }
    }();
    if (!projection.has_value()) {
        return std::unexpected(V3FoldError{"corrupt", projection.error()});
    }
    if (!projection->source_chain_ok) {
        std::string detail;
        for (const auto& step : projection->source_chain) {
            if (step.duplicate) {
                detail = "来源链回环(重复场 " + step.session_id + ")";
                break;
            }
            if (!step.check.ok) {
                detail = "祖先 " + step.session_id + ": " + step.check.reason;
                break;
            }
        }
        return std::unexpected(
            V3FoldError{"chain", detail.empty() ? "来源链验不过" : detail});
    }
    // 段序:最老祖先 → …… → 直接源(own)。ProjectResume 的 source_chain
    // [0] 是直接源的 attached 目标(其父),倒序遍历即从老到新;祖先账
    // 缺失(ledger 空)该段跳过——本账抄本(若有)顶上,不因缺源丢史。
    std::vector<const v3::V3Ledger*> segments;
    for (auto step = projection->source_chain.rbegin(); step != projection->source_chain.rend();
         ++step) {
        if (step->ledger.has_value()) {
            segments.push_back(&*step->ledger);
        }
    }
    segments.push_back(&own);

    V3ResumeFold fold;
    std::set<std::string> seen;  // 完整来源键("<场>/<msgId>")去重(§4.10)
    const bool rename_keys = !projection->source_chain.empty();
    for (const v3::V3Ledger* segment : segments) {
        const v3::ModelContext context = segment == &own ? projection->model_context
                                                         : v3::ProjectModelContext(*segment);
        const std::map<std::string, std::string> call_to_action = ProviderCallToActionMap(*segment);
        const std::string& session_id = segment->session_id;
        for (const auto& input : context.inputs) {
            const v3::MessageLine* line = segment->FindMessage(input.message_id);
            if (line == nullptr) {
                continue;  // 空引用不虚构(缺件归 reader 的 missing_refs 报)
            }
            // 来源键:跨场抄本的 sourceMessageRef 已是 "<场>/<msg>";原生
            // 行用本场场名拼同形键。键相同 = 同一条史,先到先得。
            bool is_copy = false;
            std::string source_key;
            if (line->source_message_ref.has_value()) {
                const std::string& ref = *line->source_message_ref;
                const std::size_t slash = ref.find('/');
                if (slash != std::string::npos && slash > 0 &&
                    ref.compare(0, slash, session_id) != 0) {
                    is_copy = true;
                    source_key = ref;
                }
            }
            if (!is_copy) {
                source_key = session_id + "/" + line->message_id;
            }
            if (!seen.insert(source_key).second) {
                continue;  // 祖先已供原装,后代抄本让位(不重复显示/携带)
            }

            const std::string role = line->message.value("role", std::string("user"));
            nlohmann::json body = line->message;  // 抄本正文(键改名在最后做)
            // ---- 有效对话消息(内存/wire 用) ----
            ReplayMessage message;
            message.source_event_id = rename_keys ? source_key : line->message_id;
            const auto wire_key = [&](const std::string& id) {
                return rename_keys && !is_copy ? session_id + "/" + id : id;
            };
            const auto pair_id_of = [&](const nlohmann::json& call) {
                const std::string provider_id = call.value("id", std::string());
                const auto mapped = call_to_action.find(provider_id);
                return mapped != call_to_action.end() ? mapped->second : provider_id;
            };
            if (role == "assistant") {
                message.role = ReplayMessage::Role::Assistant;
                if (body.contains("content")) {
                    AppendConversationText(body["content"], &message);
                }
                if (body.contains("tool_calls") && body["tool_calls"].is_array()) {
                    for (const auto& call : body["tool_calls"]) {
                        if (!call.is_object()) {
                            continue;
                        }
                        nlohmann::json block{{"type", "tool_call"}};
                        block["call_id"] = wire_key(pair_id_of(call));
                        if (call.contains("function") && call["function"].is_object()) {
                            block["name"] = call["function"].value("name", std::string());
                            nlohmann::json arguments = nlohmann::json::parse(
                                call["function"].value("arguments", std::string("{}")), nullptr,
                                /*allow_exceptions=*/false);
                            block["arguments"] =
                                arguments.is_discarded() ? nlohmann::json::object() : arguments;
                        }
                        message.blocks.push_back(std::move(block));
                    }
                }
            } else if (role == "tool") {
                message.role = ReplayMessage::Role::Tool;
                message.call_id = wire_key(body.value("tool_call_id", std::string()));
                if (body.contains("is_error") && body["is_error"].is_boolean()) {
                    message.is_error = body["is_error"].get<bool>();
                }
                if (body.contains("content")) {
                    AppendConversationText(body["content"], &message);
                }
            } else {
                // user / context_summary(摘要按 user 消息携带,同 v2 投影)。
                message.role = ReplayMessage::Role::User;
                if (body.contains("content")) {
                    AppendConversationText(body["content"], &message);
                }
            }
            fold.conversation.push_back(std::move(message));

            // ---- 新场抄本草稿 ----
            // 键恒带来源场名(与写者发号空间不撞);usage 不复制——唯一
            // owner 在原场(§4.12),抄本缺实报记 null;正文里的调用键
            // 同步改名,抄本在新账自配对。compactId/origin/display 等
            // 原样照抄(历史事实,不冒充也不洗白)。
            const auto import_key = [&](const std::string& id) {
                return is_copy ? id : session_id + "/" + id;
            };
            if (role == "assistant" && body.contains("tool_calls") &&
                body["tool_calls"].is_array()) {
                for (auto& call : body["tool_calls"]) {
                    if (call.is_object()) {
                        call["id"] = import_key(pair_id_of(call));
                    }
                }
            } else if (role == "tool") {
                body["tool_call_id"] = import_key(body.value("tool_call_id", std::string()));
            }
            v3::MessageDraft draft;
            draft.message_id_override = source_key;
            if (line->turn_id.has_value()) {
                draft.turn_id = import_key(*line->turn_id);
            }
            if (line->parent_turn_id.has_value()) {
                draft.parent_turn_id = import_key(*line->parent_turn_id);
            }
            if (line->step_id.has_value()) {
                draft.step_id = import_key(*line->step_id);
            }
            if (line->request_id.has_value()) {
                draft.request_id = import_key(*line->request_id);
            }
            draft.compact_id = line->compact_id;            // 指祖先场的 compact,原样
            draft.purpose = line->purpose;
            draft.origin = line->origin;
            draft.display = line->display;
            draft.message = std::move(body);
            if (role == "tool") {
                draft.action_id = draft.message.value("tool_call_id", std::string());
            } else {
                draft.action_id = line->action_id;
            }
            draft.source_message_ref = source_key;          // 来源指认(抄本身份)
            draft.source_tool_message_ref = line->source_tool_message_ref;  // 降档派生照指原版
            if (role == "assistant") {
                // 键必现、值 null(§4.12):usage 唯一 owner 在原场,抄本
                // 不复制、不补 0。
                draft.usage = nlohmann::json(nullptr);
            }
            draft.completion_status = line->completion_status;
            draft.provider = line->provider;
            draft.wire = line->wire;
            draft.model = line->model;
            draft.response_model = line->response_model;
            fold.imports.push_back(std::move(draft));
        }
    }
    return fold;
}

}  // namespace

// 调用方须已持 mutex_(ResumeAsNew 七步内取默认源用,不再二次加锁)。
std::string SessionManager::LatestResumableSessionIdLocked() {
    std::error_code ec;
    const auto sessions = workspace_dir_ / "sessions";
    if (!std::filesystem::exists(sessions, ec)) {
        return std::string();
    }
    std::string best;
    std::int64_t best_created = -1;
    for (const auto& entry : std::filesystem::directory_iterator(sessions, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const std::string id = platform::PathToUtf8(entry.path().filename());
        if (active_.has_value() && id == active_->session_id()) {
            continue;  // 自己这场不作为 resume 源
        }
        if (!CaptureLocalSession(entry.path())) continue;
        const auto manifest = ReadSessionJson(entry.path());
        if (!manifest.has_value()) {
            // v3 会话(session_switch 接线点 2):无 manifest,认
            // <id>.jsonl 首行 schemaVersion==3;创建时间取首行 timestamp
            //(ISO→ms),解析不动按最旧。one_shot 排除是 v2 manifest 的账,
            // v3 源不适用。可恢复性随后由 ResumeAsNew 的验卷裁定。
            if (const auto v3_stream = v3::FindV3SessionStream(entry.path()); v3_stream.has_value()) {
                std::int64_t created = 0;
                if (const auto first = v3::ReadV3FirstLine(*v3_stream); first.has_value()) {
                    if (const auto stamp = first->find("timestamp");
                        stamp != first->end() && stamp->is_string()) {
                        if (auto ms = v3::ParseV3TimestampMs(stamp->get<std::string>())) {
                            created = *ms;
                        }
                    }
                }
                if (created > best_created) {
                    best_created = created;
                    best = id;
                }
            }
            continue;
        }
        const auto status = SessionStatusFromName(manifest->status);
        // 可恢复源:closed/archived 为正路;无活 writer 的 incomplete 按
        // 已验证前缀 resume-as-new(§3.3.2)。running/preparing 不碰。
        if (!status.has_value() || (*status != SessionStatus::Closed &&
                                    *status != SessionStatus::Archived &&
                                    *status != SessionStatus::Incomplete)) {
            continue;
        }
        // 单发场不作为恢复候选(单发轨迹断档单:单发语义不续,审计可读)
        //——--continue 与裸 /resume 不许悄悄把一场 one_shot 折叠成新交互场。
        if (manifest->run_kind == RunKindName(RunKind::OneShot)) {
            continue;
        }
        if (!std::filesystem::exists(entry.path() / "main.jsonl", ec)) {
            continue;
        }
        if (manifest->created_at_ms > best_created) {
            best_created = manifest->created_at_ms;
            best = id;
        }
    }
    return best;
}

SessionManager::ResumeSourceProbe SessionManager::ProbeResumeSource(
    const std::string& source_session_id) {
    // 只读预检(R3):interactive 入口在 Close 当前场之前先问这道——不过
    // 就地返回,场不封。检查项与 ResumeAsNew 第 1 步同口径(单段名/目录/
    // 格式探针/one_shot/活锁),但轻量:v3 源只读前两行认 runKind,不整卷
    // 验账(七步 resume 仍全量验,这里只挡"一眼就过不了")。
    std::lock_guard<std::mutex> lock(mutex_);
    ResumeSourceProbe probe;
    if (managed_mode_) { probe.error_code = kManagedOperationUnavailable; return probe; }
    const auto fail = [&probe](std::string code, std::string message) {
        probe.error_code = std::move(code);
        probe.message = std::move(message);
        return probe;
    };
    std::string source_id = source_session_id;
    if (source_id.empty()) {
        source_id = LatestResumableSessionIdLocked();
        if (source_id.empty()) {
            return fail("resume.source_not_found", "本 workspace 没有可恢复的 session");
        }
    }
    if (!IsSafeSingleSegment(source_id)) {
        return fail("resume.source_invalid_ref", "session id 须是单段名(不带路径): " + source_id);
    }
    const auto source_dir = SessionDirOf(source_id);
    if (!std::filesystem::is_directory(source_dir)) {
        return fail("resume.source_not_found", "source session 目录不存在");
    }
    const auto local = CaptureLocalSession(source_dir);
    if (!local) return fail(local.error(), "LocalTrusted source ownership refused");
    // one_shot 两路认:先 v2 manifest,再 v3 session.started 的 runKind。
    if (const auto manifest = ReadSessionJson(source_dir); manifest.has_value()) {
        if (manifest->run_kind == RunKindName(RunKind::OneShot)) {
            return fail("resume.source_not_resumable",
                        "单发场(one_shot)不参与 resume:轨迹可审计读取,不续聊");
        }
    }
    const auto v3_probe = v3::ProbeV3SessionStream(source_dir);
    if (v3_probe.status == v3::V3StreamProbe::Status::FormatConflict) {
        return fail("resume.source_format_conflict",
                    v3_probe.detail + ";两种主账并存须人工裁决,不自动选边");
    }
    if (v3_probe.status == v3::V3StreamProbe::Status::EmptyFirstLine ||
        v3_probe.status == v3::V3StreamProbe::Status::BadFirstLine ||
        v3_probe.status == v3::V3StreamProbe::Status::NotV3Schema) {
        return fail("resume.source_format_unknown", v3_probe.detail);
    }
    if (v3_probe.status == v3::V3StreamProbe::Status::V3Stream) {
        // 轻量读第二行(session.started)认 runKind:首行是 system。老档
        // 没写该键 = 未知,放行走七步(未知不等于单发)。
        std::ifstream file(v3_probe.stream, std::ios::binary);
        std::string line;
        std::getline(file, line);  // 首行 system
        if (std::getline(file, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            const auto row = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
            if (!row.is_discarded() && row.is_object() &&
                row.value("kind", std::string()) == "session.started" &&
                row.contains("payload") && row["payload"].is_object()) {
                const auto run_kind = row["payload"].find("runKind");
                if (run_kind != row["payload"].end() && run_kind->is_string() &&
                    run_kind->get<std::string>() == RunKindName(RunKind::OneShot)) {
                    return fail("resume.source_not_resumable",
                                "单发场(one_shot)不参与 resume:轨迹可审计读取,不续聊");
                }
            }
        }
    }
    // 活锁在外进程:默认拒绝(§10.4 末段)。本 manager 自己的 active 场
    // 例外——交互 /resume 的 source 就是当前场(马上要 Close 它),锁在
    // 本进程手里不算外部锁;ResumeAsNew 的七步在 Close 之后跑,不受影响。
    const bool source_is_own_active =
        active_.has_value() && active_->session_id() == source_id;
    if (!source_is_own_active) {
        if (const auto holder = SessionLock::Inspect(source_dir); holder.has_value()) {
            if (ProbeLockHolder(*holder) == LockHolderState::Alive) {
                return fail("resume.source_locked", "source session 仍被别的进程持写锁");
            }
        }
    }
    return probe;
}

ResumeOutcome SessionManager::ResumeAsNew(const ResumeRequest& request) {
    if (boundary_in_progress_.load()) {
        ResumeOutcome busy;
        busy.error_code = "resume.busy";
        busy.message = "clear/close 未收完";
        return busy;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ResumeOutcome outcome;
    if (managed_mode_) { outcome.error_code = kManagedOperationUnavailable; return outcome; }
    if (options_.journal_native_io_probe) {
        outcome.error_code = "resume.native_probe_unsupported";
        return outcome;
    }
    const auto fail = [&outcome](std::string code, std::string message) {
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    if (boundary_in_progress_.load()) {
        return fail("resume.busy", "clear/close 未收完");
    }
    // active 残留判定:Close 封口后 active_ 仍挂着(进程一场、封口即退的
    // 语义),但 status 已是 Closed/Incomplete——没有活 writer,不算占着;
    // 只有 Running/Preparing/Closing 的活场才挡 resume(交互 /resume 须先
    // Close(switch_to_resume))。
    const bool active_live =
        active_.has_value() && (active_->status == SessionStatus::Running ||
                                active_->status == SessionStatus::Preparing ||
                                active_->status == SessionStatus::Closing);
    if (active_live) {
        return fail("resume.busy",
                    "active session 还开着(" + active_->session_id() +
                        ");交互 /resume 先 Close(switch_to_resume) 再来");
    }
    std::string error;
    if (!EnsureWorkspace(&error)) {
        return fail("resume.step1_failed", error);
    }
    boundary_in_progress_ = true;
    struct Gate {
        std::atomic<bool>& flag;
        ~Gate() { flag = false; }
    } gate{boundary_in_progress_};

    // ---- 第 1 步:锁定并读取 source,验 schema/逐流 seq/hash chain/父子边。
    std::string source_id = request.source_session_id;
    if (source_id.empty()) {
        source_id = LatestResumableSessionIdLocked();
        if (source_id.empty()) {
            return fail("resume.source_not_found", "本 workspace 没有可恢复的 session");
        }
    }
    // §12.1:用户递进来的 session ref 先过单段名校验,拒绝路径逃逸。
    if (!IsSafeSingleSegment(source_id)) {
        return fail("resume.source_invalid_ref", "session id 须是单段名(不带路径): " + source_id);
    }
    outcome.source_session_id = source_id;
    const auto source_dir = SessionDirOf(source_id);
    if (!std::filesystem::is_directory(source_dir)) {
        return fail("resume.source_not_found", "source session 目录不存在");
    }
    const auto local = CaptureLocalSession(source_dir);
    if (!local) return fail(local.error(), "LocalTrusted source ownership refused");
    // 单发场不可 resume(单发轨迹断档单):单发语义不续,审计可读——/resume
    // <id> 指名要续也明拒,不折叠成新交互场。manifest 读不动照旧往下走,
    // 由后面的验账说话。
    std::optional<SessionManifest> source_manifest = ReadSessionJson(source_dir);
    if (source_manifest.has_value()) {
        if (source_manifest->run_kind == RunKindName(RunKind::OneShot)) {
            return fail("resume.source_not_resumable",
                        "单发场(one_shot)不参与 resume:轨迹可审计读取,不续聊");
        }
    }
    // 活锁在外进程:默认拒绝(§10.4 末段);若调用方显式允许 fork_if_locked
    //(例如 Studio 向仍在 CLI 终端打开的会话发消息),先放过读侧折算并在第
    // 5 步走 ResumeAsNewV3Locked 派生带完整上下文的新场,不碰源场写锁。
    bool source_locked_externally = false;
    if (const auto holder = SessionLock::Inspect(source_dir); holder.has_value()) {
        if (ProbeLockHolder(*holder) == LockHolderState::Alive) {
            if (!request.fork_if_locked || options_.named_result_factory) {
                return fail("resume.source_locked", "source session 仍被别的进程持写锁");
            }
            source_locked_externally = true;
        }
    }
    // ---- 源格式分派(session_switch 接线点 2/3):两回路并存,按源目录
    // 格式走,不迁移旧档(§1.5)。main.jsonl 在即 v2(下方原路一字不动);
    // <id>.jsonl 首行 schemaVersion==3 即 v3:ReadV3Ledger 验卷 + 沿源链
    // 折算(FoldV3ResumeChain,D2)。悬空工具三道账与 checkpoint 是 v2
    // 折叠的概念,v3 源不伪造(执行状态恢复走 v3::ProjectResume 的后续棒)。
    // 认不出的目录(两账并存/首行坏/异版本)各自报状态,不混作"没档"
    //(R2 与旧设计清理单 T00 共用的读面合同)。
    std::string source_last_event_id;
    std::string source_run_id;
    std::string source_run_kind;  // v3 源 session.started 的 runKind(续接沿用)
    std::uint64_t source_seq = 0;
    V3ResumeFold chain_fold;       // v3 源的链折算(第 6.5 步导入新场用)
    bool has_chain_fold = false;
    std::optional<v3::V3Ledger> bounded_preflight;
    v3::V3StreamProbe v3_probe;
    std::error_code layout_error;
    const auto logical_main = source_dir / (source_id + ".jsonl");
    const bool bounded_same_id = options_.recovery_capture.limits &&
        !std::filesystem::exists(platform::FileIoPath(source_dir / "main.jsonl"), layout_error) && !layout_error &&
        std::filesystem::exists(platform::FileIoPath(logical_main), layout_error) && !layout_error;
    if (bounded_same_id) {
        // A finite SDK budget precedes the old getline/whole-file reader.
        // Eligibility only: adopted facts are recaptured under the native lock.
        const auto& limits = *options_.recovery_capture.limits;
        auto captured = JournalFileAnchor::ReadExisting(logical_main,
            (std::min)(limits.journal.max_bytes, limits.view_total_bytes));
        if (!captured) return fail("resume.source_corrupt", captured.error());
        auto closed = captured->anchor->Close();
        if (!closed) return fail("resume.source_corrupt", closed.error());
        const auto first_end = captured->bytes.find('\n');
        const auto first = nlohmann::json::parse(captured->bytes.substr(0, first_end), nullptr, false);
        if (!first.is_object() || !first.contains("schemaVersion") ||
            !first["schemaVersion"].is_number_integer() || first["schemaVersion"] != 3)
            return fail("resume.source_format_unknown", "bounded V3 first line is not schemaVersion 3");
        auto raw = RecoveryStreamLines(captured->bytes, limits.journal, true);
        if (!raw) return fail("resume.source_corrupt", raw.error());
        auto ledger = v3::ReadV3LedgerOwned(logical_main, *raw);
        if (!ledger) return fail("resume.source_corrupt", ledger.error());
        bounded_preflight = std::move(*ledger);
        v3_probe.status = v3::V3StreamProbe::Status::V3Stream;
        v3_probe.stream = logical_main;
    } else {
        // CLI unset and legacy V2/AsNew keep the original layout reader.
        v3_probe = v3::ProbeV3SessionStream(source_dir);
    }
    if (v3_probe.status == v3::V3StreamProbe::Status::FormatConflict) {
        return fail("resume.source_format_conflict",
                    v3_probe.detail + ";两种主账并存须人工裁决,不自动选边");
    }
    if (v3_probe.status == v3::V3StreamProbe::Status::EmptyFirstLine ||
        v3_probe.status == v3::V3StreamProbe::Status::BadFirstLine ||
        v3_probe.status == v3::V3StreamProbe::Status::NotV3Schema) {
        return fail("resume.source_format_unknown",
                    v3_probe.detail + ";目录无 main.jsonl,按 v3 主账认但首行不合 schema");
    }
    if (v3_probe.status == v3::V3StreamProbe::Status::V3Stream) {
        const std::filesystem::path& v3_stream = v3_probe.stream;
        auto ledger = bounded_preflight
            ? std::expected<v3::V3Ledger, std::string>(std::move(*bounded_preflight))
            : v3::ReadV3Ledger(v3_stream);
        if (!ledger.has_value()) {
            return fail("resume.source_corrupt", ledger.error());
        }
        if (HasExternalNamedResultBinding(*ledger) && !options_.named_result_factory)
            return fail("named_result.provider_required", "external named result provider is required");
        // v3 源的 one_shot(R2 写读接通后的真闸):session.started 的
        // runKind 是权威;老档没写该键 = 未知,放行走验卷(未知不等于单发)。
        // run_kind 顺路留底——续接源场时内存 manifest 的 run_kind 以此为
        // 权威(R2),老档缺键按起手配置读。
        for (const auto& event : ledger->events) {
            if (event.kind != v3::EventKindV3::SessionStarted) {
                continue;
            }
            const auto run_kind = event.payload.find("runKind");
            if (run_kind != event.payload.end() && run_kind->is_string()) {
                source_run_kind = run_kind->get<std::string>();
                if (source_run_kind == RunKindName(RunKind::OneShot)) {
                    return fail("resume.source_not_resumable",
                                "单发场(one_shot)不参与 resume:轨迹可审计读取,不续聊");
                }
            }
            break;
        }
        outcome.source_verified = true;
        outcome.source_is_v3 = true;
        outcome.source_v3_stream = v3_stream;
        outcome.source_event_count = ledger->lines;
        source_run_id = ledger->run_id;
        source_seq = ledger->lines;
        if (const auto last = ledger->LastEntry(); last.has_value()) {
            if (last->is_message) {
                source_last_event_id = ledger->messages[last->index].message_id;
                outcome.source_main_last_event_hash = ledger->messages[last->index].line_hash;
            } else {
                source_last_event_id = ledger->events[last->index].event_id;
                outcome.source_main_last_event_hash = ledger->events[last->index].line_hash;
            }
            source_seq = ledger->LastEntry()->seq;
        }
        // 有效对话沿 resume.source.attached 链折算(§4.10 第 3-4 条,D2):
        // 祖先场历史全部进新场模型上下文;逐级验五键、按完整来源键去重、
        // 防环、深度护栏。compact 内部问答从未入链,天然排除;被摘要替代
        // 的原文不回潮(各段取各自 ModelContext 投影)。链有缺口时精确
        // 恢复拒绝,不缺斤短两地续。
        auto folded = FoldV3ResumeChain(*ledger, v3_stream);
        if (!folded.has_value()) {
            return fail(folded.error().code == "chain" ? "resume.source_chain_broken"
                                                       : "resume.source_corrupt",
                        folded.error().message);
        }
        chain_fold = std::move(*folded);
        has_chain_fold = true;
        outcome.effective_conversation = chain_fold.conversation;
        ReplayState projection;
        projection.session_id = ledger->session_id;
        projection.run_id = ledger->run_id;
        projection.effective_conversation = outcome.effective_conversation;
        outcome.replay_version = "v3-context-chain-2";  // -2:链折算(D2)
        outcome.imported_state_hash = ComputeReplayStateHash(projection);
        // T11-A/T11-B:源场"已采用标题"与"最后档位"折成事实(最后一枚
        // 胜——applied 本就是按序提交的终值)。标题进 control.title 供
        // 显示/索引;档位只作重算输入,恢复有效档在 ResumeAsNewV3Locked
        // 按当前策略 clamp 后才进 outcome.approval_mode,不静默提权。
        for (const auto& event : ledger->events) {
            if (event.kind == v3::EventKindV3::SessionTitleApplied) {
                const auto title = event.payload.find("title");
                if (title != event.payload.end() && title->is_string() &&
                    !title->get<std::string>().empty()) {
                    outcome.control.title = title->get<std::string>();
                    outcome.source_title = title->get<std::string>();
                    outcome.source_title_event_id = event.event_id;
                    outcome.source_title_seq = event.seq;
                    outcome.source_title_line_hash = event.line_hash;
                }
            } else if (event.kind == v3::EventKindV3::ApprovalModeApplied) {
                const auto mode = event.payload.find("mode");
                if (mode != event.payload.end() && mode->is_string()) {
                    outcome.source_approval_mode = ParseApprovalModeOrDefault(mode->get<std::string>());
                }
            } else if (event.kind == v3::EventKindV3::SessionContextWindowApplied) {
                // 上下文预算单(P1):窗口预算折进 control(末枚胜,同标题
                // 口径)。身份/来源照抄——恢复裁决在 runtime 侧,这里只交
                // 事实,不裁"该不该套用"。
                const auto window = event.payload.find("contextWindow");
                const bool window_valid =
                    window != event.payload.end() &&
                    ((window->is_number_unsigned() && window->get<std::uint64_t>() > 0) ||
                     (window->is_number_integer() && window->get<std::int64_t>() > 0));
                if (window_valid) {
                    outcome.control.context_window = window->get<std::uint64_t>();
                    const auto read_string = [&event](const char* key) {
                        const auto field = event.payload.find(key);
                        return field != event.payload.end() && field->is_string()
                                   ? field->get<std::string>()
                                   : std::string();
                    };
                    outcome.control.context_window_provider = read_string("provider");
                    outcome.control.context_window_model = read_string("model");
                    outcome.control.context_window_source = read_string("source");
                }
            }
        }
    } else {
        // 逐流验链 + 父子边交叉核(§3.9)。尾行截断是可恢复缺口:按已验证
        // 前缀续(§3.3.2);链断/坏行才是 corrupt。
        const auto verify = VerifySessionDir(source_dir);
        bool truncated_tail = false;
        for (const auto& stream : verify.streams) {
            if (stream.error_code == "verify.truncated_tail") {
                truncated_tail = true;
            }
        }
        const bool corrupt = !verify.ok && !truncated_tail;
        if (corrupt) {
            return fail("resume.source_corrupt",
                        verify.message.empty() ? verify.error_code : verify.message);
        }
        outcome.source_verified = true;
        outcome.source_truncated_tail = truncated_tail;

        // ---- 第 2/3 步:找最后一枚完整 checkpoint;没有便从头折叠。折叠出
        // effective conversation、control state 与 state hash。
        const auto main_stream = source_dir / "main.jsonl";
        ReplayReport fold = FoldStreamReplay(main_stream);
        if (fold.ok()) {
            outcome.from_checkpoint = false;
        } else if (fold.error_code == "replay.unsupported") {
            return fail("resume.source_unsupported", fold.message);
        } else {
            return fail("resume.source_corrupt", fold.error_code + ": " + fold.message);
        }
        const auto checkpoint = FindLatestUsableCheckpoint(source_dir, "main", main_stream);
        if (checkpoint.has_value()) {
            ReplayState continued = checkpoint->folded;
            std::string continue_error;
            if (ContinueFoldFrom(main_stream, &continued, &continue_error)) {
                fold.state = std::move(continued);
                outcome.from_checkpoint = true;
                outcome.checkpoint_seq = checkpoint->source_seq;
                outcome.checkpoint_event_hash = checkpoint->source_event_hash;
            }
            // 续折失败:checkpoint 缓存靠不住,退回整折(上面的 fold 还在)。
        }
        outcome.source_event_count = fold.state.integrity.events_folded;
        outcome.source_main_last_event_hash = fold.state.integrity.last_event_hash;
        outcome.replay_version = std::to_string(kReplayProjectionVersion);
        outcome.imported_state_hash = ComputeReplayStateHash(fold.state);
        outcome.effective_conversation = fold.state.effective_conversation;
        outcome.control = fold.state.control;
        if (source_manifest.has_value() && source_manifest->approval_mode.has_value()) {
            outcome.approval_mode = source_manifest->approval_mode;
            // T11-B:v2 源的档位原始事实同折一份,v3 新场的恢复重算要用。
            outcome.source_approval_mode = source_manifest->approval_mode;
        }
        // 已完成的 child 只在 verifier 里核过 terminal hash;正文不进新 main
        //(§10.4"不把正文灌进新 main.jsonl",effective history 只引用 source
        // 事件——ReplayMessage 带的就是 source event id,不复制 child 细账)。

        // ---- 第 4 步:尾部悬空工具按三道账给明确状态;未知副作用不可重跑。
        outcome.dangling_tools = CollectDanglingTools(fold.state);
        source_last_event_id =
            FormatEventId(fold.state.run_id, fold.state.integrity.events_folded);
        source_run_id = fold.state.run_id;
        source_seq = fold.state.integrity.events_folded;
    }

    // ---- 第 5 步:落点按源格式分派(2026-09-19 用户拍板:"resume 就是
    // resume,干嘛新建一个 session")。v3 源续接源场——不开新账、不抄链、
    // 列表不新增条目,writer 从源账尾 append;v2 源维持 fork 迁移(v2 账
    // 写不动,新场另开)。源格式与落点由此绑定:fork 只剩 v2 迁移与未来
    // 显式 fork 两处来路。
    if (outcome.source_is_v3) {
        if (source_locked_externally) {
            std::string previous_session_id = request.previous_session_id;
            if (previous_session_id.empty() && !request.interactive) {
                previous_session_id = source_id;
            }
            ResumeOutcome forked = ResumeAsNewV3Locked(
                request, source_id, previous_session_id, source_run_id, source_last_event_id,
                source_seq, std::move(outcome), has_chain_fold ? &chain_fold : nullptr);
            if (forked.error_code.empty()) {
                forked.forked_from_locked_source = true;
            }
            return forked;
        }
        return ResumeInPlaceV3Locked(request, source_id, source_run_id, source_run_kind,
                                     std::move(outcome));
    }

    // ---- 第 5 步(v2 源的 fork 路):建新 session 接续源账。接线点 1 的
    // 同款收口(V3-LEGACY-01,2026-09-24):v2 源的 fork 新场也唯一 v3
    //(首行 system + resume.source.attached 五键指源末行,§4.10)。旧开关
    // 不再分流——显式关只经 WarnV2NewSessionRetired 记一条迁移告警,照走
    // v3。源格式(v2/v3)只管读侧怎么折;旧 v2 源账写不动,新场一律 v3。
    std::string previous_session_id = request.previous_session_id;
    if (previous_session_id.empty() && !request.interactive) {
        previous_session_id = source_id;  // --continue:直接前驱就是 source
    }
    v3::WarnV2NewSessionRetired();
    return ResumeAsNewV3Locked(request, source_id, previous_session_id, source_run_id,
                               source_last_event_id, source_seq, std::move(outcome),
                               has_chain_fold ? &chain_fold : nullptr);
}

ResumeOutcome SessionManager::ResumeAsNewV3Locked(const ResumeRequest& request,
                                                  const std::string& source_id,
                                                  const std::string& previous_session_id,
                                                  const std::string& source_run_id,
                                                  const std::string& source_last_event_id,
                                                  std::uint64_t source_seq, ResumeOutcome outcome,
                                                  const V3ResumeFold* chain_fold) {
    const auto fail = [&outcome](std::string code, std::string message) {
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    if (options_.named_result_factory)
        return fail("named_result.cross_session_unsupported", "external named storage requires same-ID continuation");
    // 第 5 步(v3):开新 v3 场(首行 system + session.started)。
    auto session = OpenV3SessionLocked(
        "resume", previous_session_id.empty() ? std::optional<std::string>{}
                                              : std::optional(previous_session_id));
    if (!session.has_value()) {
        return fail("resume.step5_failed", session.error());
    }
    outcome.new_session_id = session->session_id();
    outcome.new_main_run_id = session->manifest.main_run_id;
    outcome.new_run_started_event_id = std::string();  // v3 无 run.started;首行身份在账上

    // lifecycle:create_session + resume_reference(§3.2 恢复引用账)。
    const std::string create_op = NewStampId();
    LifecycleIntent intent;
    intent.operation_id = create_op;
    intent.operation = LifecycleOperationName(LifecycleOperation::CreateSession);
    intent.workspace_key = workspace_key_;
    intent.session_id = session->session_id();
    intent.requested_at_ms = clock_->WallMs();
    intent.parameters["start_reason"] = "resume";
    intent.parameters["resumed_from_session_id"] = source_id;
    intent.parameters["trajectory_format"] = "v3";
    if (const auto intent_dir = lifecycle().WriteIntent(intent); !intent_dir.has_value()) {
        return fail("resume.step5_failed", intent_dir.error());
    }

    // 第 6 步(v3):resume.source.attached,sourceRef 五键指源末行(§4.10:
    // sessionId/runId/seq/id/hash,不带可搬绝对路径)。
    nlohmann::json source_ref = nlohmann::json::object(
        {{"sessionId", source_id},
         {"runId", source_run_id},
         {"seq", source_seq},
         {"id", source_last_event_id},
         {"hash", outcome.source_main_last_event_hash}});
    v3::EventDraft attached;
    attached.kind = v3::EventKindV3::ResumeSourceAttached;
    attached.payload = nlohmann::json{{"sourceRef", std::move(source_ref)},
                                      {"replayVersion", outcome.replay_version},
                                      {"importedStateHash", outcome.imported_state_hash}};
    const auto attached_receipt =
        session->v3_main->AppendEvent(std::move(attached), Durability::PowerLoss);
    if (attached_receipt.status != v3::WriteReceipt::Status::Committed) {
        return fail("resume.step6_failed",
                    "resume.source.attached 落不了: " + attached_receipt.error_code + " " +
                        attached_receipt.error_message);
    }
    outcome.resume_attached_event_id = attached_receipt.id;

    // 第 6.6 步(v3,T11-A/T11-B):恢复事实重申——不是重放,是"本场从源
    // 场继承/重算出了什么"的提交。
    //   标题:源场已采用标题以 source=inherited 重申进新账(inheritedFrom
    //   五键指源事件),新场自己的 /sessions 索引立即可读,不靠跨场对账;
    //   显示真值仍以 control.title 折叠(两处同源)。
    //   审批档:恢复有效档 = 按宽严序取源场档与当前策略(本场起手配置)
    //   的较严者——不能仅从旧历史恢复更高权限;重算结果落
    //   approval.mode.applied(source=resume_recomputed,oldMode=源场原始
    //   档),outcome.approval_mode 给的是重算后的值。
    if (outcome.source_title.has_value()) {
        v3::EventDraft inherited;
        inherited.kind = v3::EventKindV3::SessionTitleApplied;
        inherited.payload = nlohmann::json{
            {"title", *outcome.source_title},
            {"source", "inherited"},
            {"inheritedFrom",
             nlohmann::json{{"sessionId", source_id},
                            {"runId", source_run_id},
                            {"seq", outcome.source_title_seq},
                            {"id", outcome.source_title_event_id},
                            {"hash", outcome.source_title_line_hash}}}};
        const auto title_receipt =
            session->v3_main->AppendEvent(std::move(inherited), Durability::PowerLoss);
        if (title_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail("resume.step6_failed",
                        "继承标题落不了: " + title_receipt.error_code + " " +
                            title_receipt.error_message);
        }
    }
    {
        const ApprovalMode effective = StricterApprovalMode(
            outcome.source_approval_mode.value_or(options_.approval_mode), options_.approval_mode);
        v3::EventDraft recomputed;
        recomputed.kind = v3::EventKindV3::ApprovalModeApplied;
        recomputed.payload = nlohmann::json{
            {"mode", ApprovalModeMachineName(effective)},
            {"source", "resume_recomputed"},
            {"policyVersion", std::string(kApprovalPolicyVersion)}};
        if (outcome.source_approval_mode.has_value()) {
            recomputed.payload["oldMode"] = ApprovalModeMachineName(*outcome.source_approval_mode);
        }
        const auto mode_receipt =
            session->v3_main->AppendEvent(std::move(recomputed), Durability::PowerLoss);
        if (mode_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail("resume.step6_failed",
                        "恢复档位重算落不了: " + mode_receipt.error_code + " " +
                            mode_receipt.error_message);
        }
        outcome.approval_mode = effective;
    }

    // 第 6.5 步(v3,D2):链折算的祖先+直接源有效对话抄进本账并接纳进
    // 链(§4.10 第 3/5 条)。抄本 messageId/身份键带来源场名,与写者
    // 发号空间不撞;usage 不复制(唯一 owner 在原场);一条
    // context.input.applied 批量提交(§4.30)。此后本账链自足——首笔
    // 请求的 prepared.inputMessageRefs 与实发消息逐位对得上。v2 源没有
    // 链折算(chain_fold 空),不走这步,保持既有行为。
    if (chain_fold != nullptr && !chain_fold->imports.empty()) {
        std::vector<std::string> import_ids;
        import_ids.reserve(chain_fold->imports.size());
        for (const v3::MessageDraft& draft : chain_fold->imports) {
            const auto receipt =
                session->v3_main->AppendMessage(draft, Durability::ProcessCrash);
            if (receipt.status != v3::WriteReceipt::Status::Committed) {
                return fail("resume.step6_failed",
                            "链史抄本落不了: " + receipt.error_code + " " + receipt.error_message);
            }
            import_ids.push_back(receipt.id);
        }
        const auto admitted =
            session->v3_main->AdmitMessages(std::move(import_ids), Durability::PowerLoss);
        if (admitted.status != v3::WriteReceipt::Status::Committed) {
            return fail("resume.step6_failed",
                        "链史接纳不进上下文: " + admitted.error_code + " " +
                            admitted.error_message);
        }
        outcome.imported_history_count = chain_fold->imports.size();
    }

    // 交互路的跨 session command.completed:旧场的 requested 只在旧场是 v2
    // 时才落得了(v3 场写不了 v2 requested),这里照实补终态(commandId
    // 贯穿)。boundary_command 空则按启动路口径不写。
    if (request.interactive && !request.boundary_command.command_id.empty()) {
        v3::EventDraft completed;
        completed.kind = v3::EventKindV3::CommandCompleted;
        completed.status = v3::OpStatus::Done;
        completed.command_id = request.boundary_command.command_id;
        completed.payload = nlohmann::json{
            {"status", "completed"},
            {"qualifiedRequestedRef",
             nlohmann::json{{"sessionId", request.boundary_command.requested_session_id},
                            {"eventId", request.boundary_command.requested_event_id}}},
            {"boundaryOperationId", request.boundary_command.boundary_operation_id}};
        const auto completed_receipt =
            session->v3_main->AppendEvent(std::move(completed), Durability::PowerLoss);
        if (completed_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail("resume.step6_failed",
                        "跨 session command completed 落不了: " + completed_receipt.error_code);
        }
        outcome.command_completed_event_id = completed_receipt.id;
    }

    // 第 7 步(v3):切 active。v3 无 session.json 可翻,状态住内存;
    // turn/request/step/action 从新写者的新命名空间起号。
    LifecycleResult result;
    result.operation_id = create_op;
    result.status = "completed";
    result.completed_at_ms = clock_->WallMs();
    result.outcome["session_dir"] = platform::PathToUtf8(session->session_dir());
    result.outcome["resumed_from_session_id"] = source_id;
    result.outcome["imported_state_hash"] = outcome.imported_state_hash;
    result.outcome["trajectory_format"] = "v3";
    if (const auto written = lifecycle().WriteResult(result); !written.has_value()) {
        return fail("resume.step5_failed", written.error());
    }
    active_ = std::move(*session);
    outcome.new_session_running = true;
    outcome.active_switched = true;
    return outcome;
}

namespace {

bool IsCanonicalMainTurnId(std::string_view turn_id) {
    if (turn_id.size() <= 5 || turn_id.substr(0, 5) != "turn-") {
        return false;
    }
    for (std::size_t i = 5; i < turn_id.size(); ++i) {
        if (turn_id[i] < '0' || turn_id[i] > '9') {
            return false;
        }
    }
    return true;
}

struct V3MainTurnSpan {
    std::string turn_id;
    std::uint64_t first_seq = 0;
    std::uint64_t last_seq = 0;
    bool has_assistant = false;
    std::set<std::string> open_requests;
    std::set<std::string> open_actions;
};

struct V3ForkCutPlan {
    std::uint64_t cut_seq = 0;
    std::string cut_turn_id;
    std::size_t closed_turns_total = 0;
    std::size_t turns_kept = 0;
};

std::expected<V3ForkCutPlan, std::pair<std::string, std::string>> ResolveV3ForkCutPlan(
    const v3::V3Ledger& full, std::string_view cut_turn_spec, std::string_view in_flight_turn_id) {
    std::vector<V3MainTurnSpan> turns;
    std::map<std::string, std::size_t> turn_idx;
    for (const auto& entry : full.timeline) {
        std::optional<std::string> tid;
        if (entry.is_message) {
            tid = full.messages[entry.index].turn_id;
        } else {
            tid = full.events[entry.index].turn_id;
        }
        if (!tid.has_value() || !IsCanonicalMainTurnId(*tid)) {
            continue;
        }
        auto it = turn_idx.find(*tid);
        if (it == turn_idx.end()) {
            turn_idx.emplace(*tid, turns.size());
            turns.push_back(V3MainTurnSpan{*tid, entry.seq, entry.seq});
            it = turn_idx.find(*tid);
        }
        V3MainTurnSpan& span = turns[it->second];
        span.last_seq = entry.seq;
        if (entry.is_message) {
            const auto& msg = full.messages[entry.index];
            if (msg.message.value("role", "") == "assistant") {
                span.has_assistant = true;
            }
        } else {
            const auto& ev = full.events[entry.index];
            const std::string req_id = ev.request_id.value_or("");
            const std::string act_id = ev.action_id.value_or("");
            switch (ev.kind) {
                case v3::EventKindV3::ModelRequestSent:
                    if (!req_id.empty()) span.open_requests.insert(req_id);
                    break;
                case v3::EventKindV3::ModelResponseCompleted:
                case v3::EventKindV3::ModelResponseFailed:
                case v3::EventKindV3::ModelResponseCancelled:
                case v3::EventKindV3::ModelRequestFailed:
                    if (!req_id.empty()) span.open_requests.erase(req_id);
                    break;
                case v3::EventKindV3::ToolExecutionPending:
                case v3::EventKindV3::ToolExecutionStarted:
                case v3::EventKindV3::ToolExecutionWaiting:
                case v3::EventKindV3::ToolExecutionResumed:
                    if (!act_id.empty()) span.open_actions.insert(act_id);
                    break;
                case v3::EventKindV3::ToolExecutionFinished:
                case v3::EventKindV3::ToolExecutionFailed:
                case v3::EventKindV3::ToolExecutionCancelled:
                case v3::EventKindV3::ToolExecutionRejected:
                case v3::EventKindV3::ToolExecutionUnknown:
                    if (!act_id.empty()) span.open_actions.erase(act_id);
                    break;
                default:
                    break;
            }
        }
    }

    // 若尾轮正处于运行中(显式 in_flight_turn_id 命中,或请求/工具未收口且无回复),
    // 将其视为未收口尾轮排除在已收口回合表之外。
    std::optional<std::uint64_t> trailing_open_first_seq;
    if (!turns.empty()) {
        const V3MainTurnSpan& last = turns.back();
        const bool explicitly_in_flight =
            !in_flight_turn_id.empty() && last.turn_id == in_flight_turn_id;
        const bool structurally_open =
            !last.open_requests.empty() || !last.open_actions.empty() || !last.has_assistant;
        if (explicitly_in_flight || structurally_open) {
            trailing_open_first_seq = last.first_seq;
            turns.pop_back();
        }
    }

    // 若文件尾已有 session.ended 且无需包含封场行(防新链误引用旧封场后的空尾巴),
    // 默认全量上限仍可取到封场前或末行(sourceRef 指任意有效行均合法)。
    std::uint64_t default_eof_seq = full.lines;
    for (auto it = full.events.rbegin(); it != full.events.rend(); ++it) {
        if (it->kind == v3::EventKindV3::SessionEnded && it->seq == default_eof_seq &&
            default_eof_seq > 2) {
            default_eof_seq = it->seq - 1;
            break;
        }
    }

    const std::uint64_t default_cut_seq =
        trailing_open_first_seq.has_value()
            ? (*trailing_open_first_seq > 1 ? *trailing_open_first_seq - 1 : 1)
            : default_eof_seq;

    V3ForkCutPlan plan;
    plan.closed_turns_total = turns.size();
    if (cut_turn_spec.empty()) {
        plan.cut_seq = default_cut_seq;
        plan.turns_kept = turns.size();
        plan.cut_turn_id = turns.empty() ? std::string() : turns.back().turn_id;
        return plan;
    }

    if (cut_turn_spec.front() == '-') {
        if (cut_turn_spec.size() < 2) {
            return std::unexpected(std::make_pair(
                std::string("fork.invalid_cut_turn"),
                std::string("--at 相对回退须为 -<正整数>(如 -1 表示丢弃最后 1 轮)")));
        }
        std::size_t drop_count = 0;
        for (std::size_t i = 1; i < cut_turn_spec.size(); ++i) {
            const char c = cut_turn_spec[i];
            if (c < '0' || c > '9') {
                return std::unexpected(std::make_pair(
                    std::string("fork.invalid_cut_turn"),
                    "非法回退轮数: " + std::string(cut_turn_spec)));
            }
            drop_count = drop_count * 10 + static_cast<std::size_t>(c - '0');
        }
        if (drop_count == 0) {
            return std::unexpected(std::make_pair(
                std::string("fork.invalid_cut_turn"),
                std::string("--at -0 无意义;使用 --at -1 回退 1 轮或省略 --at 分叉当前最新轮")));
        }
        if (drop_count > turns.size()) {
            return std::unexpected(std::make_pair(
                std::string("fork.turn_out_of_range"),
                "源会话仅包含 " + std::to_string(turns.size()) +
                    " 轮已收口对话,无法回退 " + std::to_string(drop_count) + " 轮"));
        }
        const std::size_t first_dropped = turns.size() - drop_count;
        plan.cut_seq = turns[first_dropped].first_seq > 1 ? turns[first_dropped].first_seq - 1 : 1;
        plan.turns_kept = first_dropped;
        plan.cut_turn_id = first_dropped == 0 ? std::string() : turns[first_dropped - 1].turn_id;
        return plan;
    }

    if (!IsCanonicalMainTurnId(cut_turn_spec)) {
        return std::unexpected(std::make_pair(
            std::string("fork.invalid_cut_turn"),
            "--at 只接受 turn-<正整数> 或 -<正整数>,收到: " + std::string(cut_turn_spec)));
    }
    std::optional<std::size_t> matched;
    for (std::size_t i = 0; i < turns.size(); ++i) {
        if (turns[i].turn_id == cut_turn_spec) {
            matched = i;
            break;
        }
    }
    if (!matched.has_value()) {
        return std::unexpected(std::make_pair(
            std::string("fork.turn_not_found"),
            "源会话中未找到已收口回合: " + std::string(cut_turn_spec)));
    }
    if (*matched + 1 < turns.size()) {
        plan.cut_seq = turns[*matched + 1].first_seq - 1;
    } else {
        plan.cut_seq = default_cut_seq;
    }
    plan.turns_kept = *matched + 1;
    plan.cut_turn_id = turns[*matched].turn_id;
    return plan;
}

}  // namespace

SessionManager::ForkOutcome SessionManager::ForkV3(const ForkRequest& request,
                                                   ForkBeforeSealHook before_seal) {
    ForkOutcome outcome;
    const auto fail_unlocked = [&outcome](std::string code, std::string message) {
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    if (request.switch_active) {
        bool expected = false;
        if (!boundary_in_progress_.compare_exchange_strong(expected, true)) {
            return fail_unlocked("fork.busy", "会话换账操作进行中,请稍后再试");
        }
    }
    struct BoundaryGuard {
        std::atomic<bool>& flag;
        bool armed = false;
        ~BoundaryGuard() {
            if (armed) {
                flag.store(false);
            }
        }
    } guard{boundary_in_progress_, request.switch_active};

    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) {
        return fail_unlocked(kManagedOperationUnavailable, "managed session does not support local fork");
    }
    if (options_.named_result_factory) {
        return fail_unlocked("named_result.cross_session_unsupported",
                             "external named storage requires same-ID continuation");
    }

    std::string source_id = request.source_session_id;
    if (source_id.empty()) {
        if (!active_.has_value()) {
            return fail_unlocked("fork.no_active_session", "当前没有活动会话可供分叉");
        }
        source_id = active_->session_id();
    }
    if (!IsSafeSingleSegment(source_id)) {
        return fail_unlocked("fork.source_invalid_ref", "非法源会话 ID: " + source_id);
    }
    outcome.source_session_id = source_id;

    const std::filesystem::path source_dir = SessionDirOf(source_id);
    if (!std::filesystem::is_directory(source_dir)) {
        return fail_unlocked("fork.source_not_found", "源会话目录不存在: " + source_id);
    }
    const auto v3_probe = v3::ProbeV3SessionStream(source_dir);
    if (v3_probe.status != v3::V3StreamProbe::Status::V3Stream) {
        return fail_unlocked("fork.source_not_v3",
                             "仅支持从 V3 会话流执行显式分叉: " + v3_probe.detail);
    }
    const std::filesystem::path v3_stream = v3_probe.stream;

    // 1. 捕获源账行集:若源即本 manager 正在写的 active_,走 V3Writer::CaptureJournal
    //    兼容 Windows 共享句柄;否则走只读 JournalFileAnchor(不因外部活锁拒绝分叉)。
    std::vector<std::string> raw_lines;
    if (active_.has_value() && active_->session_id() == source_id && active_->v3_main.has_value()) {
        auto captured = active_->v3_main->CaptureJournal();
        if (!captured.has_value()) {
            return fail_unlocked("fork.source_corrupt", captured.error());
        }
        auto parsed_lines = RecoveryStreamLines(captured->bytes(), std::nullopt, true);
        (void)captured->Close();
        if (!parsed_lines.has_value()) {
            return fail_unlocked("fork.source_corrupt", parsed_lines.error());
        }
        raw_lines = std::move(*parsed_lines);
    } else {
        auto captured = JournalFileAnchor::ReadExisting(v3_stream, std::nullopt);
        if (!captured.has_value()) {
            return fail_unlocked("fork.source_corrupt", captured.error());
        }
        auto parsed_lines = RecoveryStreamLines(captured->bytes, std::nullopt, true);
        (void)captured->anchor->Close();
        if (!parsed_lines.has_value()) {
            return fail_unlocked("fork.source_corrupt", parsed_lines.error());
        }
        raw_lines = std::move(*parsed_lines);
    }

    auto full_ledger = v3::ReadV3LedgerOwned(v3_stream, raw_lines);
    if (!full_ledger.has_value()) {
        return fail_unlocked("fork.source_corrupt", full_ledger.error());
    }
    for (const auto& event : full_ledger->events) {
        if (event.kind != v3::EventKindV3::SessionStarted) {
            continue;
        }
        if (event.payload.value("runKind", std::string()) == RunKindName(RunKind::OneShot)) {
            return fail_unlocked("fork.source_not_forkable", "one_shot 单发场不支持交互分叉");
        }
        if (outcome.effective_cwd.empty()) {
            outcome.effective_cwd = event.payload.value("launchCwd", options_.launch_cwd);
        }
        break;
    }
    if (!request.launch_cwd_override.empty()) {
        outcome.effective_cwd = request.launch_cwd_override;
    } else if (outcome.effective_cwd.empty()) {
        outcome.effective_cwd = options_.launch_cwd;
    }

    // 2. 解析切点并在必要时裁剪行集重放,精确还原切点时刻的上下文链与控制态。
    const auto cut_plan =
        ResolveV3ForkCutPlan(*full_ledger, request.cut_turn_spec, request.in_flight_turn_id);
    if (!cut_plan.has_value()) {
        return fail_unlocked(cut_plan.error().first, cut_plan.error().second);
    }
    outcome.cut_seq = cut_plan->cut_seq;
    outcome.cut_turn_id = cut_plan->cut_turn_id;
    outcome.closed_turns_in_source = cut_plan->closed_turns_total;
    outcome.turns_kept = cut_plan->turns_kept;

    v3::V3Ledger cut_ledger;
    if (cut_plan->cut_seq < raw_lines.size()) {
        raw_lines.resize(static_cast<std::size_t>(cut_plan->cut_seq));
        auto sliced = v3::ReadV3LedgerOwned(v3_stream, raw_lines);
        if (!sliced.has_value()) {
            return fail_unlocked("fork.cut_corrupt", sliced.error());
        }
        cut_ledger = std::move(*sliced);
    } else {
        cut_ledger = std::move(*full_ledger);
    }

    const auto last_entry = cut_ledger.LastEntry();
    if (!last_entry.has_value()) {
        return fail_unlocked("fork.source_corrupt", "源会话切点为空");
    }
    const std::string source_last_id = last_entry->is_message
                                           ? cut_ledger.messages[last_entry->index].message_id
                                           : cut_ledger.events[last_entry->index].event_id;
    const std::string source_last_hash = last_entry->is_message
                                             ? cut_ledger.messages[last_entry->index].line_hash
                                             : cut_ledger.events[last_entry->index].line_hash;

    auto folded = FoldV3ResumeChain(cut_ledger, v3_stream);
    if (!folded.has_value()) {
        return fail_unlocked(folded.error().code == "chain" ? "fork.source_chain_broken"
                                                            : "fork.source_corrupt",
                             folded.error().message);
    }
    outcome.effective_conversation = folded->conversation;

    ReplayState projection;
    projection.session_id = cut_ledger.session_id;
    projection.run_id = cut_ledger.run_id;
    projection.effective_conversation = outcome.effective_conversation;
    const std::string replay_version = "v3-context-chain-2";
    const std::string imported_state_hash = ComputeReplayStateHash(projection);

    std::optional<std::string> source_title;
    std::string source_title_event_id;
    std::uint64_t source_title_seq = 0;
    std::string source_title_hash;
    std::optional<ApprovalMode> source_approval_mode;
    for (const auto& event : cut_ledger.events) {
        if (event.kind == v3::EventKindV3::SessionTitleApplied) {
            const std::string t = event.payload.value("title", std::string());
            if (!t.empty()) {
                outcome.control.title = t;
                source_title = t;
                source_title_event_id = event.event_id;
                source_title_seq = event.seq;
                source_title_hash = event.line_hash;
            }
        } else if (event.kind == v3::EventKindV3::ApprovalModeApplied) {
            if (event.payload.contains("mode") && event.payload["mode"].is_string()) {
                source_approval_mode =
                    ParseApprovalModeOrDefault(event.payload["mode"].get<std::string>());
            }
        } else if (event.kind == v3::EventKindV3::SessionContextWindowApplied) {
            const auto window = event.payload.find("contextWindow");
            if (window != event.payload.end() &&
                ((window->is_number_unsigned() && window->get<std::uint64_t>() > 0) ||
                 (window->is_number_integer() && window->get<std::int64_t>() > 0))) {
                outcome.control.context_window = window->get<std::uint64_t>();
                outcome.control.context_window_provider =
                    event.payload.value("provider", std::string());
                outcome.control.context_window_model =
                    event.payload.value("model", std::string());
                outcome.control.context_window_source =
                    event.payload.value("source", std::string());
            }
        }
    }

    // 3. 创建新分叉场(start_reason="fork",旧场未封前先建稳新场)。
    auto session = OpenV3SessionLocked("fork", source_id, request.launch_cwd_override);
    if (!session.has_value()) {
        return fail_unlocked("fork.open_failed", session.error());
    }
    outcome.new_session_id = session->session_id();
    outcome.new_main_run_id = session->manifest.main_run_id;
    outcome.new_v3_stream = session->directory.v3_stream_path();

    const std::string create_op = NewStampId();
    LifecycleIntent intent;
    intent.operation_id = create_op;
    intent.operation = LifecycleOperationName(LifecycleOperation::CreateSession);
    intent.workspace_key = workspace_key_;
    intent.session_id = session->session_id();
    intent.requested_at_ms = clock_->WallMs();
    intent.parameters["start_reason"] = "fork";
    intent.parameters["resumed_from_session_id"] = source_id;
    intent.parameters["forked_from_session_id"] = source_id;
    if (!outcome.cut_turn_id.empty()) {
        intent.parameters["cut_turn_id"] = outcome.cut_turn_id;
    }
    intent.parameters["cut_seq"] = outcome.cut_seq;
    intent.parameters["trajectory_format"] = "v3";
    if (const auto intent_dir = lifecycle().WriteIntent(intent); !intent_dir.has_value()) {
        return fail_unlocked("fork.lifecycle_failed", intent_dir.error());
    }

    // 4. 落 resume.source.attached(五键精确指向切点行 seq/id/hash)。
    nlohmann::json source_ref = nlohmann::json::object(
        {{"sessionId", source_id},
         {"runId", cut_ledger.run_id},
         {"seq", last_entry->seq},
         {"id", source_last_id},
         {"hash", source_last_hash}});
    v3::EventDraft attached;
    attached.kind = v3::EventKindV3::ResumeSourceAttached;
    attached.payload = nlohmann::json{{"sourceRef", std::move(source_ref)},
                                      {"replayVersion", replay_version},
                                      {"importedStateHash", imported_state_hash}};
    const auto attached_receipt =
        session->v3_main->AppendEvent(std::move(attached), Durability::PowerLoss);
    if (attached_receipt.status != v3::WriteReceipt::Status::Committed) {
        return fail_unlocked("fork.attach_failed",
                             "resume.source.attached 落盘失败: " + attached_receipt.error_code);
    }
    outcome.resume_attached_event_id = attached_receipt.id;

    // 5. 标题与审批档重申。
    if (!request.title_override.empty()) {
        outcome.effective_title = request.title_override;
        outcome.control.title = outcome.effective_title;
        v3::EventDraft manual_title;
        manual_title.kind = v3::EventKindV3::SessionTitleApplied;
        manual_title.payload =
            nlohmann::json{{"title", outcome.effective_title}, {"source", "manual"}};
        const auto title_receipt =
            session->v3_main->AppendEvent(std::move(manual_title), Durability::PowerLoss);
        if (title_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail_unlocked("fork.title_failed", title_receipt.error_code);
        }
    } else if (source_title.has_value()) {
        outcome.effective_title = *source_title + " (fork)";
        outcome.control.title = outcome.effective_title;
        v3::EventDraft inherited;
        inherited.kind = v3::EventKindV3::SessionTitleApplied;
        inherited.payload = nlohmann::json{
            {"title", outcome.effective_title},
            {"source", "inherited"},
            {"inheritedFrom",
             nlohmann::json{{"sessionId", source_id},
                            {"runId", cut_ledger.run_id},
                            {"seq", source_title_seq},
                            {"id", source_title_event_id},
                            {"hash", source_title_hash}}}};
        const auto title_receipt =
            session->v3_main->AppendEvent(std::move(inherited), Durability::PowerLoss);
        if (title_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail_unlocked("fork.title_failed", title_receipt.error_code);
        }
    }

    {
        const ApprovalMode effective = StricterApprovalMode(
            source_approval_mode.value_or(options_.approval_mode), options_.approval_mode);
        v3::EventDraft recomputed;
        recomputed.kind = v3::EventKindV3::ApprovalModeApplied;
        recomputed.payload = nlohmann::json{
            {"mode", ApprovalModeMachineName(effective)},
            {"source", "resume_recomputed"},
            {"policyVersion", std::string(kApprovalPolicyVersion)}};
        if (source_approval_mode.has_value()) {
            recomputed.payload["oldMode"] = ApprovalModeMachineName(*source_approval_mode);
        }
        const auto mode_receipt =
            session->v3_main->AppendEvent(std::move(recomputed), Durability::PowerLoss);
        if (mode_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail_unlocked("fork.approval_failed", mode_receipt.error_code);
        }
        outcome.approval_mode = effective;
    }

    // 6. 抄入截至切点的有效对话并一次 AdmitMessages 进链。
    if (!folded->imports.empty()) {
        std::vector<std::string> import_ids;
        import_ids.reserve(folded->imports.size());
        for (const v3::MessageDraft& draft : folded->imports) {
            const auto receipt =
                session->v3_main->AppendMessage(draft, Durability::ProcessCrash);
            if (receipt.status != v3::WriteReceipt::Status::Committed) {
                return fail_unlocked("fork.import_failed",
                                     "消息抄本落盘失败: " + receipt.error_code);
            }
            import_ids.push_back(receipt.id);
        }
        const auto admitted =
            session->v3_main->AdmitMessages(std::move(import_ids), Durability::PowerLoss);
        if (admitted.status != v3::WriteReceipt::Status::Committed) {
            return fail_unlocked("fork.admit_failed",
                                 "上下文链提交失败: " + admitted.error_code);
        }
    }

    // 7. 领域层封口前钩子(继承切点 system、拷贝 Soul 快照、分叉 Goal 并强制置 Paused)。
    if (before_seal) {
        auto hooked = before_seal(*session->v3_main, session->session_dir(), source_dir,
                                  cut_ledger, outcome.resume_attached_event_id);
        if (!hooked.has_value()) {
            (void)session->v3_main->Close();
            session->memory_capability.CloseWrites();
            session->named_result_capability.CloseWrites();
            session->lock.Release();
            return fail_unlocked("fork.domain_hook_failed", hooked.error());
        }
    }

    LifecycleResult result;
    result.operation_id = create_op;
    result.status = "completed";
    result.completed_at_ms = clock_->WallMs();
    result.outcome["session_dir"] = platform::PathToUtf8(session->session_dir());
    result.outcome["resumed_from_session_id"] = source_id;
    result.outcome["forked_from_session_id"] = source_id;
    result.outcome["imported_state_hash"] = imported_state_hash;
    result.outcome["trajectory_format"] = "v3";
    if (const auto written = lifecycle().WriteResult(result); !written.has_value()) {
        return fail_unlocked("fork.lifecycle_failed", written.error());
    }

    // 8. 落点分流:--stay / thread/fork 封存新场并保留当前 active_;默认切换则封旧场并接管新场。
    if (!request.switch_active) {
        v3::EventDraft ended;
        ended.kind = v3::EventKindV3::SessionEnded;
        ended.payload = nlohmann::json{{"reason", "fork_created"}, {"closeQuality", "clean"}};
        const auto ended_receipt =
            session->v3_main->AppendEvent(std::move(ended), Durability::PowerLoss);
        if (ended_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail_unlocked("fork.seal_failed", ended_receipt.error_code);
        }
        if (const auto closed = session->v3_main->Close(); !closed.has_value()) {
            return fail_unlocked("fork.seal_failed", closed.error());
        }
        session->memory_capability.CloseWrites();
        session->named_result_capability.CloseWrites();
        session->lock.Release();
        outcome.active_switched = false;
        return outcome;
    }

    if (active_.has_value()) {
        CloseRequest close_req;
        close_req.reason = "switch_to_fork";
        NullClearParticipant null_participant;
        const CloseOutcome closed = CloseV3Locked(close_req, &null_participant);
        if (!closed.error_code.empty()) {
            (void)session->v3_main->Close();
            session->memory_capability.CloseWrites();
            session->named_result_capability.CloseWrites();
            session->lock.Release();
            return fail_unlocked("fork." + closed.error_code, "封旧场失败: " + closed.message);
        }
        active_->memory_capability.CloseWrites();
        active_->named_result_capability.CloseWrites();
        active_->lock.Release();
    }
    active_ = std::move(*session);
    outcome.active_switched = true;
    return outcome;
}

// ---------------------------------------------------------------------------
// v3 源的续接落点(2026-09-19 用户拍板:"resume 就是 resume")。验卷/链
// 折算/恢复视图是 ResumeAsNew 第 1-4 步的产物(outcome 由调用方整备),
// 这里只换落点:源场重开为当前场,不开新账、不写 resume.source.attached、
// 不抄祖先链——本账自足,列表不新增条目。底线不松:源账 append-only
//(旧行一个字节不动),V3Writer::Continue 续卷前整卷重验,崩溃窗口有账。
// ---------------------------------------------------------------------------
ResumeOutcome SessionManager::ResumeInPlaceV3Locked(const ResumeRequest& request,
                                                    const std::string& source_id,
                                                    const std::string& source_run_id,
                                                    const std::string& source_run_kind,
                                                    ResumeOutcome outcome) {
    JournalReadHandle opening_journal;
    const auto fail = [&outcome, &opening_journal](std::string code, std::string message) {
        if (opening_journal) {
            const auto closed = opening_journal.Close();
            if (!closed) message += ";" + closed.error();
        }
        outcome.error_code = std::move(code);
        outcome.message = std::move(message);
        return outcome;
    };
    // 第 5 步(续接):拿独占锁,续卷。源场若还挂在本 manager 的 active 上
    //(交互 /resume 源即当前场:Close 封口后写者句柄仍攥在自己手里),
    // 先放干净再续——同一文件不许两个追加句柄。旧锁在 Close 已放,
    // Release 幂等;外部活锁在第 1 步与 ProbeResumeSource 都拦过了,这里
    // Acquire 撞上的是极小窗(拿到即拒,不硬闯)。
    const std::filesystem::path source_dir = SessionDirOf(source_id);
    if (active_.has_value() && active_->session_id() == source_id) {
        active_->memory_capability.CloseWrites();
        active_->named_result_capability.CloseWrites();
        active_->lock.Release();
        active_.reset();
    }
    auto lock_file = AcquireLocalSessionLock(source_dir, clock_->LockOwner());
    if (!lock_file.has_value()) {
        return fail("resume.step5_failed", "源场独占锁拿不下: " + lock_file.error());
    }
    auto memory_capability = OpenLockedMemory(options_, workspace_key_, source_dir, source_id);
    if (!memory_capability) return fail("resume.opening_failed", memory_capability.error());
    (void)source_run_kind; // Lock-preflight values never become adopted facts.
    auto capture = CaptureSessionRecovery(source_dir, workspace_key_, source_id,
        options_.recovery_capture, options_.recovery_factory);
    if (!capture) return fail(capture.error() == "recovery.prepare_source_changed"
        ? "resume.source_changed" : "resume.source_corrupt", capture.error());
    opening_journal = capture->main_journal;
    auto source = v3::ReadV3LedgerCaptured(capture->main_journal, options_.recovery_capture.limits
        ? std::optional(options_.recovery_capture.limits->journal) : std::nullopt);
    if (!source) return fail("resume.source_corrupt", source.error());
    if (source->session_id != source_id || source->run_id.empty())
        return fail("resume.source_corrupt", "recovery.source_scope_mismatch");
    const auto tail = source->LastEntry();
    if (!tail) return fail("resume.source_corrupt", "recovery.empty_source");
    const auto captured_tail_hash = tail->is_message
        ? source->messages[tail->index].line_hash : source->events[tail->index].line_hash;
    // Preserve the original host eligibility fence. These lock-preflight values
    // may reject drift; they never supply the subsequently adopted fold.
    if (options_.v3_opening_participant && (source->run_id != source_run_id ||
        source->lines != outcome.source_event_count || tail->seq != outcome.source_event_count ||
        captured_tail_hash != outcome.source_main_last_event_hash))
        return fail("resume.source_changed", "source changed before the locked opening");
    auto named = OpenLockedNamedResults({workspace_key_, source_id}, source_dir, options_.named_result_factory, &*source);
    if (!named) return fail("resume.opening_failed", named.error());
    const std::string locked_run_id = source->run_id;
    std::string locked_run_kind;
    for (const auto& event : source->events) {
        if (event.kind != v3::EventKindV3::SessionStarted) continue;
        const auto kind = event.payload.find("runKind");
        if (kind != event.payload.end() && kind->is_string()) locked_run_kind = kind->get<std::string>();
        break;
    }
    if (locked_run_kind == RunKindName(RunKind::OneShot))
        return fail("resume.source_not_resumable", "one_shot source cannot be resumed");
    auto folded = FoldV3ResumeChain(*source, outcome.source_v3_stream);
    if (!folded) return fail(folded.error().code == "chain" ? "resume.source_chain_broken" : "resume.source_corrupt", folded.error().message);
    outcome.source_verified = true;
    outcome.source_event_count = source->lines;
    outcome.source_main_last_event_hash = captured_tail_hash;
    outcome.effective_conversation = std::move(folded->conversation);
    ReplayState projection;
    projection.session_id = source->session_id;
    projection.run_id = source->run_id;
    projection.effective_conversation = outcome.effective_conversation;
    outcome.replay_version = "v3-context-chain-2";
    outcome.imported_state_hash = ComputeReplayStateHash(projection);
    outcome.control = ReplayControlState{};
    outcome.source_title.reset();
    outcome.source_title_event_id.clear();
    outcome.source_title_seq = 0;
    outcome.source_title_line_hash.clear();
    outcome.source_approval_mode.reset();
    for (const auto& event : source->events) {
        if (event.kind == v3::EventKindV3::SessionTitleApplied) {
            const auto title = event.payload.find("title");
            if (title != event.payload.end() && title->is_string() &&
                !title->get<std::string>().empty()) {
                outcome.control.title = title->get<std::string>();
                outcome.source_title = title->get<std::string>();
                outcome.source_title_event_id = event.event_id;
                outcome.source_title_seq = event.seq;
                outcome.source_title_line_hash = event.line_hash;
            }
        } else if (event.kind == v3::EventKindV3::ApprovalModeApplied) {
            const auto mode = event.payload.find("mode");
            if (mode != event.payload.end() && mode->is_string()) {
                outcome.source_approval_mode = ParseApprovalModeOrDefault(mode->get<std::string>());
            }
        } else if (event.kind == v3::EventKindV3::SessionContextWindowApplied) {
            // 上下文预算单(P1):窗口预算折进 control(末枚胜,同标题
            // 口径)。身份/来源照抄——恢复裁决在 runtime 侧,这里只交
            // 事实,不裁"该不该套用"。
            const auto window = event.payload.find("contextWindow");
            const bool window_valid =
                window != event.payload.end() &&
                ((window->is_number_unsigned() && window->get<std::uint64_t>() > 0) ||
                 (window->is_number_integer() && window->get<std::int64_t>() > 0));
            if (window_valid) {
                outcome.control.context_window = window->get<std::uint64_t>();
                const auto read_string = [&event](const char* key) {
                    const auto field = event.payload.find(key);
                    return field != event.payload.end() && field->is_string()
                               ? field->get<std::string>()
                               : std::string();
                };
                outcome.control.context_window_provider = read_string("provider");
                outcome.control.context_window_model = read_string("model");
                outcome.control.context_window_source = read_string("source");
            }
        }
    }
    if (options_.v3_opening_participant) {
        const auto* root = source->FindMessage(source->context.system_message_ref);
        if (!root || !root->system_meta || root->message.value("role", std::string()) != "system" ||
            !root->message.contains("content") || !root->message["content"].is_string()) {
            return fail("resume.opening_failed", "opening.effective_system_missing");
        }
        if (root->system_meta->contains("settingsVersion")) {
            const auto& version = root->system_meta->at("settingsVersion");
            if ((!version.is_number_unsigned() && !version.is_number_integer()) ||
                (version.is_number_integer() && !version.is_number_unsigned() && version.get<std::int64_t>() < 1) ||
                (version.is_number_unsigned() && version.get<std::uint64_t>() == 0)) {
                return fail("resume.opening_failed", "opening.invalid_settings_version");
            }
        }
        auto opening = InvokeOpeningParticipant(options_.v3_opening_participant,
            {source_dir, source_id, &*source, memory_capability->share(), &capture->view, named->lease.share()});
        if (!opening) return fail("resume.opening_failed", opening.error());
        const auto saved_bindings = root->system_meta && root->system_meta->contains("hostBindings")
            ? root->system_meta->at("hostBindings") : nlohmann::json::object();
        if (auto bound = MergeNamedResultBinding(*opening, named->binding); !bound)
            return fail("resume.opening_failed", bound.error());
        const auto expected_bindings = opening->contains("hostBindings")
            ? opening->at("hostBindings") : nlohmann::json::object();
        if (saved_bindings != expected_bindings) {
            return fail("resume.opening_failed", "opening.host_bindings_mismatch");
        }
    }
    v3::V3WriterOptions writer_options;
    // launch_cwd/run_kind 是 Start 时写 session.started 用的,续卷不写;
    // 故障注入照递(测试专用,生产恒空)。
    writer_options.inject_io_failure = options_.v3_main_io_fault;
    auto writer = v3::V3Writer::ContinueCaptured(capture->main_journal, std::move(writer_options));
    if (!writer.has_value()) {
        return fail("resume.step5_failed", "源账续卷验不过: " + writer.error());
    }

    auto anchor_closed = capture->main_journal.Close();
    if (!anchor_closed) return fail("resume.step5_failed", anchor_closed.error());

    ActiveSession session;
    session.directory = TrajectoryDirectory::OpenExisting(source_dir);
    session.v3_main = std::move(*writer);
    // manifest 只住内存(v3 场合同,接线点 1):身份在账首行,run_kind 以
    // session.started 为权威(R2;老档缺键按起手配置读)。previous
    // session_id 不落——续接没有"前驱",本场就是源场。
    session.manifest.schema_version = 2;
    session.manifest.workspace_key = workspace_key_;
    session.manifest.session_id = source_id;
    session.manifest.launch_cwd = options_.launch_cwd;
    session.manifest.main_run_id = locked_run_id;
    session.manifest.run_kind =
        locked_run_kind.empty() ? RunKindName(options_.main_run_kind) : locked_run_kind;
    session.manifest.start_reason = "resume";
    session.manifest.status = SessionStatusName(SessionStatus::Running);
    session.manifest.created_at_ms = clock_->WallMs();
    session.manifest.lubancode_version = options_.lubancode_version;
    session.manifest.event_schema_version = options_.recorder.event_schema_version;
    session.lock = std::move(*lock_file);
    session.memory_capability = std::move(*memory_capability);
    session.named_result_capability = std::move(named->lease);
    session.recovery_view = std::make_shared<const SessionRecoveryView>(std::move(capture->view));
    session.status = SessionStatus::Running;

    // 续接事实入账:lifecycle 的 resume_reference(§3.2 恢复引用账)。
    // v3 schema 没有 session.resume/继续事件,不发明新 kind——事实三件:
    // 谁被续接(session_id)、为什么(start_reason=resume_in_place)、从哪
    // 场换过来(previous_session_id,交互路是刚封口的旧场;--continue 无)。
    const std::string resume_op = NewStampId();
    LifecycleIntent intent;
    intent.operation_id = resume_op;
    intent.operation = LifecycleOperationName(LifecycleOperation::ResumeReference);
    intent.workspace_key = workspace_key_;
    intent.session_id = source_id;
    intent.requested_at_ms = clock_->WallMs();
    intent.parameters["start_reason"] = "resume_in_place";
    // previous 只在真有"刚封口的旧场"时记(交互路);源场即当前场的换场
    // 事务里 previous 与 source 同 id,不记自指。--continue 无 previous。
    if (!request.previous_session_id.empty() && request.previous_session_id != source_id) {
        intent.parameters["previous_session_id"] = request.previous_session_id;
    }
    intent.parameters["trajectory_format"] = "v3";
    if (const auto intent_dir = lifecycle().WriteIntent(intent); !intent_dir.has_value()) {
        return fail("resume.step5_failed", intent_dir.error());
    }

    // 审批档重算(沿 fork 路 6.6 步同款):恢复有效档 = 按宽严序取源场档
    // 与当前策略较严者,不静默提权;事实落本场账上(source=resume_
    // recomputed,oldMode=源场原始档)。
    {
        const ApprovalMode effective = StricterApprovalMode(
            outcome.source_approval_mode.value_or(options_.approval_mode), options_.approval_mode);
        v3::EventDraft recomputed;
        recomputed.kind = v3::EventKindV3::ApprovalModeApplied;
        recomputed.payload = nlohmann::json{
            {"mode", ApprovalModeMachineName(effective)},
            {"source", "resume_recomputed"},
            {"policyVersion", std::string(kApprovalPolicyVersion)}};
        if (outcome.source_approval_mode.has_value()) {
            recomputed.payload["oldMode"] = ApprovalModeMachineName(*outcome.source_approval_mode);
        }
        const auto mode_receipt =
            session.v3_main->AppendEvent(std::move(recomputed), Durability::PowerLoss);
        if (mode_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail("resume.step6_failed",
                        "恢复档位重算落不了: " + mode_receipt.error_code + " " +
                            mode_receipt.error_message);
        }
        outcome.approval_mode = effective;
        session.manifest.approval_mode = effective;
    }
    // 标题不重申:本场 session.title.applied 本就在账上,control.title 折
    // 叠即得,没有 inherited 的必要(fork 路才要往新账搬)。

    // 交互路的跨 session command.completed:旧场的 requested 只在旧场是 v2
    // 时才落得了(同 fork 路口径),落在续接后的本场账尾。boundary_command
    // 空则按启动路口径不写。
    if (request.interactive && !request.boundary_command.command_id.empty()) {
        v3::EventDraft completed;
        completed.kind = v3::EventKindV3::CommandCompleted;
        completed.status = v3::OpStatus::Done;
        completed.command_id = request.boundary_command.command_id;
        completed.payload = nlohmann::json{
            {"status", "completed"},
            {"qualifiedRequestedRef",
             nlohmann::json{{"sessionId", request.boundary_command.requested_session_id},
                            {"eventId", request.boundary_command.requested_event_id}}},
            {"boundaryOperationId", request.boundary_command.boundary_operation_id}};
        const auto completed_receipt =
            session.v3_main->AppendEvent(std::move(completed), Durability::PowerLoss);
        if (completed_receipt.status != v3::WriteReceipt::Status::Committed) {
            return fail("resume.step6_failed",
                        "跨 session command completed 落不了: " + completed_receipt.error_code);
        }
        outcome.command_completed_event_id = completed_receipt.id;
    }

    LifecycleResult result;
    result.operation_id = resume_op;
    result.status = "completed";
    result.completed_at_ms = clock_->WallMs();
    result.outcome["session_dir"] = platform::PathToUtf8(session.session_dir());
    result.outcome["continued_in_place"] = true;
    result.outcome["trajectory_format"] = "v3";
    if (const auto written = lifecycle().WriteResult(result); !written.has_value()) {
        return fail("resume.step5_failed", written.error());
    }

    // 第 7 步(续接):切 active。new_session_id 即 source id——同场续写,
    // turn/request/step/action 沿源账命名空间续号(V3Writer::Continue 已
    // 从账上恢复发号计数器),不另起。
    active_ = std::move(session);
    outcome.new_session_id = source_id;
    outcome.new_main_run_id = locked_run_id;
    outcome.new_run_started_event_id = std::string();  // v3 无 run.started,身份在账首行
    outcome.imported_history_count = 0;                // 不抄链,本账自足
    outcome.new_session_running = true;
    outcome.active_switched = true;
    return outcome;
}

std::vector<std::filesystem::path> SessionManager::UnterminatedStreamsInSession(
    const std::filesystem::path& session_dir) {
    // main.jsonl 不算——封口时它正在写 terminal。goal/loop 首版只有占位
    // 目录,有文件照算(§3.7)。
    std::vector<std::filesystem::path> unterminated;
    std::error_code ec;
    const auto scan_dir = [&](const std::filesystem::path& dir) {
        if (!std::filesystem::exists(dir, ec)) {
            return;
        }
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (!entry.is_regular_file(ec) || entry.path().extension() != ".jsonl") {
                continue;
            }
            if (!ScanStreamFacts(entry.path()).run_terminal) {
                unterminated.push_back(entry.path());
            }
        }
    };
    scan_dir(session_dir / "subagents");
    scan_dir(session_dir / "goals");
    scan_dir(session_dir / "loops");
    const std::filesystem::path workflows = session_dir / "workflows";
    if (std::filesystem::exists(workflows, ec)) {
        for (const auto& run : std::filesystem::directory_iterator(workflows, ec)) {
            if (!run.is_directory(ec)) {
                continue;
            }
            const std::filesystem::path main_stream = run.path() / "workflow.jsonl";
            if (std::filesystem::exists(main_stream, ec) &&
                !ScanStreamFacts(main_stream).run_terminal) {
                unterminated.push_back(main_stream);
            }
            scan_dir(run.path() / "nodes");
        }
    }
    return unterminated;
}

// ---------------------------------------------------------------------------
// 恢复器(§3.3.1 末段/§3.3.2)
// ---------------------------------------------------------------------------

namespace {

// 陈旧/无主的旧账续办:收悬空、封 run terminal、封 session.ended。
// 返回 false = 没封干净(调用方按事实标 incomplete,不假装 closed)。
bool SealSessionForClear(TrajectoryRecorder* main, const std::filesystem::path& session_dir,
                         const MainJournalFacts& facts) {
    bool unknown = false;
    const auto recovery_event = [main](EventKind kind, std::optional<std::string> turn_id,
                                       nlohmann::json payload) {
        RecordRequest request;
        request.kind = kind;
        request.scope = main->base_scope();
        request.scope.actor = Actor::Host;
        request.scope.origin = Origin::RecoveryRuntime;
        request.scope.turn_id = std::move(turn_id);
        request.payload = std::move(payload);
        return main->Record(request, Durability::PowerLoss);
    };
    for (const std::string& record_id : facts.dangling_selection_ids) {
        const auto receipt =
            recovery_event(EventKind::RecordSelectionInterrupted, std::nullopt,
                           nlohmann::json{{"record_id", record_id},
                                          {"reason", "interrupted_by_clear"}});
        unknown |= receipt.status != RecordReceipt::Status::Committed;
    }
    for (const std::string& item_id : facts.dangling_queue_item_ids) {
        const auto receipt =
            recovery_event(EventKind::ControlQueueItemCancelled, std::nullopt,
                           nlohmann::json{{"item_id", item_id},
                                          {"reason", "clear_crash_recovery"}});
        unknown |= receipt.status != RecordReceipt::Status::Committed;
    }
    for (const std::string& turn_id : facts.dangling_turn_ids) {
        const auto receipt = recovery_event(
            EventKind::TurnCancelled, turn_id, nlohmann::json{{"reason", "clear_crash_recovery"}});
        unknown |= receipt.status != RecordReceipt::Status::Committed;
    }
    // 子流没 terminal 的:续账后补 run.cancelled。崩前没收口的执行,副作用
    // 便是不可判——补写成功也不许算 clean(§3.3.2:收不回记 unknown,不写
    // clean closed)。
    for (const std::filesystem::path& stream :
         SessionManager::UnterminatedStreamsInSession(session_dir)) {
        unknown = true;
        auto child = TrajectoryRecorder::Continue(stream, session_dir / "artifacts");
        if (!child.has_value()) {
            continue;
        }
        const MainJournalFacts child_facts = ScanStreamFacts(stream);
        for (const std::string& turn_id : child_facts.dangling_turn_ids) {
            RecordRequest cancel;
            cancel.kind = EventKind::TurnCancelled;
            cancel.scope = child->base_scope();
            cancel.scope.actor = Actor::Host;
            cancel.scope.origin = Origin::RecoveryRuntime;
            cancel.scope.turn_id = turn_id;
            cancel.payload["reason"] = "clear_crash_recovery";
            (void)child->Record(cancel, Durability::PowerLoss);
        }
        (void)child->FinishRun(EventKind::RunCancelled, "crash_recovery_unknown",
                               Durability::PowerLoss);
    }
    const EventKind terminal = unknown ? EventKind::RunFailed : EventKind::RunCompleted;
    const auto terminal_receipt = main->FinishRun(terminal, "clear", Durability::PowerLoss);
    if (terminal_receipt.status != RecordReceipt::Status::Committed) {
        return false;
    }
    const std::string close_quality = unknown ? "incomplete" : "clean";
    const auto ended = main->EndSession("clear", facts.clear_requested_next_session_id,
                                        close_quality, Durability::PowerLoss);
    return ended.status == RecordReceipt::Status::Committed;
}

}  // namespace

void SessionManager::ContinueNewSide(const std::filesystem::path& next_dir,
                                     const std::string& next_id, const MainJournalFacts& next_facts,
                                     const MainJournalFacts& old_facts, SessionRecoveryEntry* old_entry,
                                     WorkspaceRecoveryReport* report) {
    SessionRecoveryEntry next_entry;
    next_entry.session_id = next_id;
    next_entry.clear_continued = true;

    auto next_lock = AcquireLocalSessionLock(next_dir, clock_->LockOwner());
    if (!next_lock.has_value()) {
        next_entry.status = SessionStatus::Incomplete;
        next_entry.notes.push_back("新账锁拿不到: " + next_lock.error());
        report->sessions.push_back(std::move(next_entry));
        return;
    }
    auto memory_capability = OpenLockedMemory(options_, workspace_key_, next_dir, next_id);
    if (!memory_capability) {
        next_entry.status = SessionStatus::Incomplete;
        next_entry.notes.push_back("memory capability refused: " + memory_capability.error());
        report->sessions.push_back(std::move(next_entry));
        return;
    }
    const std::filesystem::path next_main = next_dir / "main.jsonl";
    std::optional<TrajectoryRecorder> recorder;
    if (next_facts.has_run_started) {
        // 半开的新账:合法 run.started 在,它便是一场独立 session(§3.3.1)。
        auto continued = TrajectoryRecorder::Continue(next_main, next_dir / "artifacts",
                                                      options_.recorder, clock_);
        if (!continued.has_value()) {
            next_entry.status = SessionStatus::Incomplete;
            next_entry.notes.push_back("新 main 续账拒开: " + continued.error());
            report->sessions.push_back(std::move(next_entry));
            return;
        }
        recorder = std::move(*continued);
    } else {
        // 空 preparing 的新账:替它把 run.started 开张。
        if (next_facts.journal_exists && next_facts.event_count > 0) {
            // 有字节却没有 run.started:事实可疑,只读隔离,不删不写。
            next_entry.status = SessionStatus::Incomplete;
            next_entry.notes.push_back("新 main 有行无 run.started,只读隔离");
            report->sessions.push_back(std::move(next_entry));
            return;
        }
        if (next_facts.journal_exists) {
            // 零字节占位可回收(§3.10),删了再 create-new。
            std::error_code remove_ec;
            std::filesystem::remove(next_main, remove_ec);
        }
        SessionManifest manifest;
        manifest.schema_version = 2;
        manifest.workspace_key = workspace_key_;
        manifest.session_id = next_id;
        manifest.launch_cwd = options_.launch_cwd;
        // main_run_id 用 step 1 已写进 session.json 的那个:半途的换账不许
        // 给新账换第二个 run 号。
        const auto disk_manifest = ReadSessionJson(next_dir);
        manifest.main_run_id =
            disk_manifest.has_value() ? disk_manifest->main_run_id : NextMainRunId();
        manifest.start_reason = "clear";
        manifest.previous_session_id = old_entry->session_id;
        manifest.status = SessionStatusName(SessionStatus::Preparing);
        manifest.created_at_ms = clock_->WallMs();
        manifest.lubancode_version = options_.lubancode_version;
        manifest.approval_mode = options_.approval_mode;
        manifest.run_kind = RunKindName(options_.main_run_kind);
        manifest.event_schema_version = options_.recorder.event_schema_version;
        const TrajectoryDirectory directory = TrajectoryDirectory::OpenExisting(next_dir);
        auto started = TrajectoryRecorder::Start(directory.main_stream_path(),
                                                 directory.artifacts_root(),
                                                 MainBaseScope(manifest), options_.recorder, clock_);
        if (!started.has_value()) {
            next_entry.status = SessionStatus::Incomplete;
            next_entry.notes.push_back("新 main 开张拒: " + started.error());
            report->sessions.push_back(std::move(next_entry));
            return;
        }
        nlohmann::json start_extra;
        start_extra["start_reason"] = "clear";
        start_extra["previous_session_id"] = old_entry->session_id;
        if (!old_facts.session_ended_event_id.empty()) {
            start_extra["caused_by_event_ref"] =
                EventRef{old_entry->session_id, old_facts.session_ended_event_id,
                         old_facts.session_ended_event_hash}
                    .ToJson();
        }
        const auto started_receipt = started->WriteRunStarted(start_extra, Durability::PowerLoss);
        if (started_receipt.status != RecordReceipt::Status::Committed) {
            next_entry.status = SessionStatus::Incomplete;
            next_entry.notes.push_back("run.started 补写失败: " + started_receipt.error_code);
            report->sessions.push_back(std::move(next_entry));
            return;
        }
        recorder = std::move(*started);
    }

    // 补第 6 步第二条:跨 session control.command.completed(两个分支共用;
    // 空账开张刚落 run.started,半账续写前查过 facts)。
    if (!next_facts.command_completed) {
        RecordRequest completed;
        completed.kind = EventKind::ControlCommandCompleted;
        completed.scope = recorder->base_scope();
        completed.scope.actor = Actor::Host;
        completed.scope.origin = Origin::RecoveryRuntime;
        completed.payload["command_id"] =
            old_facts.command_id.empty() ? "cmd-clear-recovered" : old_facts.command_id;
        completed.payload["status"] = "completed";
        completed.payload["qualified_requested_ref"] =
            nlohmann::json{{"session_id", old_entry->session_id},
                           {"event_id", old_facts.command_requested_event_id}};
        if (!old_facts.boundary_operation_id.empty()) {
            completed.payload["boundary_operation_id"] = old_facts.boundary_operation_id;
            completed.links.correlation_id = old_facts.boundary_operation_id;
        }
        const auto receipt = recorder->Record(completed, Durability::PowerLoss);
        next_entry.notes.push_back(receipt.status == RecordReceipt::Status::Committed
                                       ? "补跨 session command completed"
                                       : "command completed 补写失败: " + receipt.error_code);
    }

    // session.json 转 running(空账新写,半账按事实折叠补正)。
    auto manifest = ReadSessionJson(next_dir);
    if (!manifest.has_value()) {
        manifest = SessionManifest{};
        manifest->schema_version = 2;
        manifest->workspace_key = workspace_key_;
        manifest->session_id = next_id;
        manifest->main_run_id = recorder->base_scope().run_id;
        manifest->start_reason = "clear";
        manifest->previous_session_id = old_entry->session_id;
        manifest->status = SessionStatusName(SessionStatus::Preparing);
    }
    if (TransitionSessionStatus(next_dir, &*manifest, SessionStatus::Running,
                                /*recovery_collapse=*/true)
            .has_value()) {
        next_entry.session_json_corrected = true;
    }
    next_entry.status = SessionStatus::Running;
    next_entry.notes.push_back("换账续办完成,新账 running");

    if (!active_.has_value()) {
        ActiveSession session;
        session.directory = TrajectoryDirectory::OpenExisting(next_dir);
        session.main = std::move(*recorder);
        session.manifest = *manifest;
        session.lock = std::move(*next_lock);
        session.memory_capability = std::move(*memory_capability);
        session.status = SessionStatus::Running;
        active_ = std::move(session);
        report->adopted_session_id = next_id;
    }
    report->sessions.push_back(std::move(next_entry));
}

SessionRecoveryEntry SessionManager::AbortEmptyPreparing(const std::filesystem::path& session_dir,
                                                         const std::string& session_id) {
    SessionRecoveryEntry entry;
    entry.session_id = session_id;
    const auto local = CaptureLocalSession(session_dir);
    if (!local) {
        entry.notes.push_back(local.error());
        return entry;
    }
    entry.aborted_before_start = true;
    const auto operation = RunLifecycleOp(
        LifecycleOperation::DeleteSession, session_id,
        nlohmann::json{{"reason", "aborted_before_start"}}, nlohmann::json{{"tombstone", true}});
    if (!operation.has_value()) {
        entry.aborted_before_start = false;
        entry.notes.push_back("lifecycle 删账落不了: " + operation.error());
        return entry;
    }
    SessionTombstone tombstone;
    tombstone.session_id = session_id;
    tombstone.deleted_at_ms = clock_->WallMs();
    tombstone.reason = "aborted_before_start";
    tombstone.operation_id = *operation;
    if (const auto written = WriteSessionTombstone(workspace_dir_ / "tombstones", tombstone);
        !written.has_value()) {
        entry.aborted_before_start = false;
        entry.notes.push_back(written.error());
        return entry;
    }
    std::error_code ec;
    std::filesystem::remove_all(session_dir, ec);
    entry.notes.push_back("空 preparing 清账,tombstone 已留");
    return entry;
}

WorkspaceRecoveryReport SessionManager::RecoverWorkspace(ClearRecoveryPolicy policy) {
    std::lock_guard<std::mutex> lock(mutex_);
    WorkspaceRecoveryReport report;
    if (managed_mode_) { report.notes.push_back(kManagedOperationUnavailable); return report; }
    std::string error;
    if (!EnsureWorkspace(&error)) {
        return report;
    }

    // T15-B(勾五):先把挂起的删除四段(intent/tombstone/remove/收据)续办
    // 到一致——tombstone 已落但目录未删的续删,收据未落的补收据,没到
    // 承诺点的标 failed 留档。逐笔记人话摘要进 report.notes。
    for (const DeleteRecoveryEntry& entry : RecoverPendingDeletes(workspace_dir_, clock_->WallMs())) {
        report.notes.push_back("删除续办[" + entry.action + "] " + entry.operation_id + ": " +
                               entry.detail);
    }

    // 第一遍:只扫事实。换账新旧两侧可能任意排序(session_id 的时间戳不
    // 保证旧侧在前),先把 old -> next 的换账关系找齐再按依赖次序办。
    struct Scanned {
        std::filesystem::path dir;
        MainJournalFacts facts;
    };
    std::map<std::string, Scanned> scanned;
    std::error_code ec;
    const std::filesystem::path sessions = workspace_dir_ / "sessions";
    if (std::filesystem::exists(sessions, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(sessions, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::string id = platform::PathToUtf8(entry.path().filename());
            if (!CaptureLocalSession(entry.path())) continue;
            scanned.emplace(id, Scanned{entry.path(), ScanStreamFacts(entry.path() / "main.jsonl")});
        }
    }
    // next_targets:某场换账要开的新账(它们归旧侧那一轮续办,不走通用路径)。
    std::map<std::string, std::string> next_targets;  // next_id -> old_id
    for (const auto& [id, scan] : scanned) {
        if (scan.facts.clear_requested && !scan.facts.clear_requested_next_session_id.empty()) {
            next_targets.emplace(scan.facts.clear_requested_next_session_id, id);
        }
    }

    std::set<std::string> handled;  // 已出账的 session
    // 单场 session 的通用恢复(不含换账新侧续办——那归旧侧办完后触发)。
    const auto process = [&](const std::string& session_id) {
        const Scanned& scan = scanned.at(session_id);
        const std::filesystem::path& session_dir = scan.dir;
        MainJournalFacts facts = scan.facts;
        if (!CaptureLocalSession(session_dir)) return;

        SessionRecoveryEntry entry;
        entry.session_id = session_id;
        entry.status = DeriveSessionStatusFromFacts(facts);

        // 活锁在外进程:只读不动(§7.5 inspect 可并行,不抢活人的账)。
        const auto holder = SessionLock::Inspect(session_dir);
        const bool foreign_live = holder.has_value() &&
                                  ProbeLockHolder(*holder) == LockHolderState::Alive &&
                                  holder->pid != clock_->LockOwner().pid;
        if (foreign_live) {
            entry.owned_by_live_process = true;
            entry.notes.push_back("活锁 pid=" + std::to_string(holder->pid));
            report.sessions.push_back(std::move(entry));
            return;
        }

        // 接线点 1 的 v3 场(无 session.json/main.jsonl):恢复器是 v2 状态机
        // 的账,不碰 v3 卷。不跳过的话,下面"无 manifest 无 Journal 事实"
        // 的分支会把 v3 场当空 preparing 孤儿清账误删。v3 场自己的崩溃恢复
        //(Continue 续卷/删尾修复 §4.60)属后续棒。
        if (v3::FindV3SessionStream(session_dir).has_value()) {
            entry.notes.push_back("v3 会话(首行 schemaVersion==3):原样保留,恢复属后续棒");
            report.sessions.push_back(std::move(entry));
            return;
        }

        auto manifest = ReadSessionJson(session_dir);
        if (!manifest.has_value() && facts.has_run_started) {
            // session.json 坏/丢:按 Journal 可证事实重建索引(§3.3.2)。
            SessionManifest rebuilt;
            rebuilt.schema_version = 2;
            rebuilt.workspace_key = workspace_key_;
            rebuilt.session_id = session_id;
            rebuilt.launch_cwd = options_.launch_cwd;
            const auto colon = facts.first_event_id.find(':');
            rebuilt.main_run_id = colon == std::string::npos
                                      ? facts.first_event_id
                                      : facts.first_event_id.substr(0, colon);
            rebuilt.start_reason = facts.start_reason.empty() ? "unknown" : facts.start_reason;
            rebuilt.previous_session_id = facts.previous_session_id;
            rebuilt.status = SessionStatusName(entry.status);
            rebuilt.created_at_ms = clock_->WallMs();
            rebuilt.lubancode_version = options_.lubancode_version;
            manifest = std::move(rebuilt);
            entry.session_json_corrected = true;
        }
        if (!manifest.has_value()) {
            // 连 Journal 都没有事实:空 preparing 孤儿,走清账。
            if (next_targets.count(session_id) == 0) {
                const SessionRecoveryEntry aborted = AbortEmptyPreparing(session_dir, session_id);
                entry.aborted_before_start = aborted.aborted_before_start;
                for (const std::string& note : aborted.notes) {
                    entry.notes.push_back(note);
                }
            }
            report.sessions.push_back(std::move(entry));
            return;
        }

        // ---- 换账旧侧续办:clear_requested 已 durable、账未封 ----
        if (facts.clear_requested && !facts.session_ended && entry.status != SessionStatus::Corrupt) {
            auto stale_lock = AcquireLocalSessionLock(session_dir, clock_->LockOwner());
            if (!stale_lock.has_value()) {
                entry.notes.push_back("旧账锁拿不到: " + stale_lock.error());
            } else {
                auto recorder = TrajectoryRecorder::Continue(session_dir / "main.jsonl",
                                                             session_dir / "artifacts",
                                                             options_.recorder, clock_);
                if (!recorder.has_value()) {
                    entry.notes.push_back("旧 main 续账拒开: " + recorder.error());
                    entry.status = SessionStatus::Corrupt;
                } else if (SealSessionForClear(&*recorder, session_dir, facts)) {
                    entry.clear_continued = true;
                    stale_lock->Release();
                    facts = ScanStreamFacts(session_dir / "main.jsonl");
                    entry.status = DeriveSessionStatusFromFacts(facts);
                    entry.notes.push_back("旧账已按 clear 封链: " + facts.session_ended_event_id);
                } else {
                    entry.notes.push_back("旧账续封失败,按事实标 incomplete");
                    entry.status = SessionStatus::Incomplete;
                }
            }
        }

        // session.json 与 Journal 事实不符:恢复器重建(折叠迁移,事实赢)。
        const std::string disk_status = manifest->status.empty()
                                            ? SessionStatusName(SessionStatus::Preparing)
                                            : manifest->status;
        if (disk_status != SessionStatusName(entry.status) &&
            entry.status != SessionStatus::Preparing) {
            if (TransitionSessionStatus(session_dir, &*manifest, entry.status,
                                        /*recovery_collapse=*/true)
                    .has_value()) {
                entry.session_json_corrected = true;
            } else {
                entry.notes.push_back("状态补正被拒: " + disk_status + " -> " +
                                      SessionStatusName(entry.status));
            }
        }

        // ---- 换账新侧续办:旧账已封(或本就封好),照 next_session_id 办 ----
        if (facts.clear_requested && facts.session_ended &&
            !facts.clear_requested_next_session_id.empty()) {
            const std::string next_id = facts.clear_requested_next_session_id;
            const auto next_it = scanned.find(next_id);
            if (next_it != scanned.end() && CaptureLocalSession(next_it->second.dir)) {
                const MainJournalFacts& next_facts = next_it->second.facts;
                if (next_facts.truncated_tail ||
                    (next_facts.journal_exists && !next_facts.verify_ok)) {
                    SessionRecoveryEntry next_entry;
                    next_entry.session_id = next_id;
                    next_entry.status = DeriveSessionStatusFromFacts(next_facts);
                    next_entry.notes.push_back("新账验不过,只读隔离");
                    // session.json 按事实补正(截断→incomplete,坏行→corrupt)。
                    auto next_manifest = ReadSessionJson(next_it->second.dir);
                    if (next_manifest.has_value() &&
                        next_manifest->status != SessionStatusName(next_entry.status)) {
                        if (TransitionSessionStatus(next_it->second.dir, &*next_manifest,
                                                    next_entry.status,
                                                    /*recovery_collapse=*/true)
                                .has_value()) {
                            next_entry.session_json_corrected = true;
                        }
                    }
                    report.sessions.push_back(std::move(next_entry));
                } else if (!next_facts.has_run_started &&
                           policy != ClearRecoveryPolicy::CompleteSwitch) {
                    // 空 preparing 的新账按策略清账(§3.3.1"可标 aborted_before_start")。
                    report.sessions.push_back(AbortEmptyPreparing(next_it->second.dir, next_id));
                } else {
                    ContinueNewSide(next_it->second.dir, next_id, next_facts, facts, &entry,
                                    &report);
                }
                handled.insert(next_id);
            }
        }

        // ---- 空 preparing 孤儿:无换账关系、无 run.started、无活锁 ----
        if (entry.status == SessionStatus::Preparing && !facts.clear_requested &&
            !facts.has_run_started && !facts.journal_exists &&
            next_targets.count(session_id) == 0) {
            const SessionRecoveryEntry aborted = AbortEmptyPreparing(session_dir, session_id);
            entry.aborted_before_start = aborted.aborted_before_start;
            for (const std::string& note : aborted.notes) {
                entry.notes.push_back(note);
            }
        }
        report.sessions.push_back(std::move(entry));
    };

    // 依名序跑通用路径;换账新侧若先到,推迟到旧侧那轮(依赖次序)。
    std::vector<std::string> deferred;
    for (const auto& [id, scan] : scanned) {
        (void)scan;
        const auto target = next_targets.find(id);
        if (target != next_targets.end() && handled.count(id) == 0 &&
            scanned.contains(target->second) && id < target->second) {
            // 新账排序在旧账之前:等旧账那轮顺手办它。
            deferred.push_back(id);
            continue;
        }
        if (handled.insert(id).second) {
            process(id);
        }
    }
    for (const std::string& id : deferred) {
        if (handled.insert(id).second) {
            // 旧账那轮没办到它(旧账被活锁挡住/不存在):按通用路径出账,
            // 不确定的账不删不动。
            process(id);
        }
    }
    return report;
}

// ---------------------------------------------------------------------------
// workspace 管理操作(§3.2/§14.2)
// ---------------------------------------------------------------------------

std::expected<void, std::string> SessionManager::ArchiveSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return std::unexpected(kManagedOperationUnavailable);
    // §12.1:归档也是目录管理操作,先过单段名校验。
    if (!IsSafeSingleSegment(session_id)) {
        return std::unexpected("session.invalid_ref: session id 须是单段名(不带路径)");
    }
    if (active_.has_value() && active_->session_id() == session_id &&
        active_->status == SessionStatus::Running) {
        return std::unexpected("session.archive_active: active session 先 close 再归档");
    }
    // P0-2:搬删路径收进自由函数(命令面/成员版同一条路)。
    const SessionAdminOutcome outcome =
        ArchiveSessionDir(workspace_dir_, session_id, clock_->WallMs());
    if (!outcome.ok()) {
        return std::unexpected(outcome.error_code + ": " + outcome.message);
    }
    return {};
}

std::expected<void, std::string> SessionManager::UnarchiveSession(const std::string& session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return std::unexpected(kManagedOperationUnavailable);
    if (!IsSafeSingleSegment(session_id)) {
        return std::unexpected("session.invalid_ref: session id 须是单段名(不带路径)");
    }
    const SessionAdminOutcome outcome =
        UnarchiveSessionDir(workspace_dir_, session_id, clock_->WallMs());
    if (!outcome.ok()) {
        return std::unexpected(outcome.error_code + ": " + outcome.message);
    }
    return {};
}

std::expected<void, std::string> SessionManager::DeleteSession(const std::string& session_id,
                                                               const std::string& reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return std::unexpected(kManagedOperationUnavailable);
    // §12.1:删除是毁档操作,用户递的名字先过单段名校验再拼路径。
    if (!IsSafeSingleSegment(session_id)) {
        return std::unexpected("session.invalid_ref: session id 须是单段名(不带路径)");
    }
    if (active_.has_value() && active_->session_id() == session_id &&
        active_->status == SessionStatus::Running) {
        return std::unexpected("session.delete_active: active session 不得删");
    }
    const SessionAdminOutcome outcome =
        DeleteSessionDir(workspace_dir_, session_id, reason, clock_->WallMs());
    if (!outcome.ok()) {
        return std::unexpected(outcome.error_code + ": " + outcome.message);
    }
    return {};
}

std::expected<void, std::string> SessionManager::RecordResumeReference(
    const std::string& source_session_id, const std::string& note) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (managed_mode_) return std::unexpected(kManagedOperationUnavailable);
    if (!IsSafeSingleSegment(source_session_id))
        return std::unexpected("session.invalid_ref");
    const std::filesystem::path source_dir = SessionDirOf(source_session_id);
    if (!std::filesystem::exists(source_dir)) {
        return std::unexpected("session.not_found: " + source_session_id);
    }
    const auto local = CaptureLocalSession(source_dir);
    if (!local) return std::unexpected(local.error());
    // resume source 通常须 closed/archived;无活 writer 的 incomplete 也可按
    // 已验证前缀 resume-as-new(§3.3.2)。这里只记引用,不校验投影。
    nlohmann::json parameters;
    parameters["source_session_id"] = source_session_id;
    if (!note.empty()) {
        parameters["note"] = note;
    }
    if (const auto op = RunLifecycleOp(LifecycleOperation::ResumeReference, source_session_id,
                                       parameters, nlohmann::json{{"referenced", true}});
        !op.has_value()) {
        return std::unexpected(op.error());
    }
    return {};
}


// ---------------------------------------------------------------------------
// P0-2:管理操作自由函数(命令面/session 服务用;与成员版同一条路)
// ---------------------------------------------------------------------------

namespace {

// lifecycle intent + result 一笔(自由函数版:operation_id 由操作名 +
// session_id + 时刻拼单段名,同毫秒同场次同操作的重复请求会被
// lifecycle intent 的 create-new 占位拒——正好是抢占语义,v2 既有册钉着
// 这条,T15-B 不动它;v3 的 archive/unarchive 幂等靠 ScanSessionArchiveState
// 提前短路,不靠撞名重试)。
SessionAdminOutcome RunDirLifecycleOp(const std::filesystem::path& workspace_dir,
                                      LifecycleOperation operation, const std::string& session_id,
                                      const nlohmann::json& parameters, const nlohmann::json& outcome_json,
                                      std::int64_t now_ms, std::string* operation_id_out) {
    const WorkspaceLifecycle lifecycle(workspace_dir);
    LifecycleIntent intent;
    intent.operation_id = std::string(LifecycleOperationName(operation)) + "-" + session_id + "-" +
                          std::to_string(now_ms);
    intent.operation = LifecycleOperationName(operation);
    // 账本制:目录名是门牌不是 key,intent 记真钥匙(房 manifest 自描述);
    // manifest 读不出(坏房)才退门牌,审计仍可对号。
    intent.workspace_key = platform::PathToUtf8(workspace_dir.filename());
    if (const auto read = workspace::ReadWorkspaceManifest(workspace_dir);
        read.status == workspace::ManifestRead::Status::Ok &&
        !read.manifest.workspace_key.empty()) {
        intent.workspace_key = read.manifest.workspace_key;
    }
    intent.session_id = session_id;
    intent.requested_at_ms = now_ms;
    intent.parameters = parameters;
    const auto intent_dir = lifecycle.WriteIntent(intent);
    if (!intent_dir.has_value()) {
        return SessionAdminOutcome{"lifecycle.intent_failed", intent_dir.error()};
    }
    LifecycleResult result;
    result.operation_id = intent.operation_id;
    result.status = "completed";
    result.completed_at_ms = now_ms;
    result.outcome = outcome_json;
    if (const auto written = lifecycle.WriteResult(result); !written.has_value()) {
        return SessionAdminOutcome{"lifecycle.result_failed", written.error()};
    }
    if (operation_id_out != nullptr) {
        *operation_id_out = intent.operation_id;
    }
    return SessionAdminOutcome{};
}

// ---------------------------------------------------------------------------
// T15-B(V3-GAP-09 完整生命周期)的管理操作底座
// ---------------------------------------------------------------------------

// 路径门(T15-B 勾六):管理操作只认"规范化 workspace 根下的 sessions/
// <单段名>",目标目录不得是软链接,规范化结果不得越出 sessions 根。
// 输出规范化后的 session_dir(后续 remove_all/读账都吃这份,不碰调用方
// 原始路径)。逐组件小写比较做前缀判定(Windows 路径大小写不敏感)。
SessionAdminOutcome GuardAdminTargetPath(const std::filesystem::path& workspace_dir,
                                         const std::string& session_id,
                                         std::filesystem::path* session_dir_out) {
    if (!IsSafeSingleSegment(session_id)) {
        return SessionAdminOutcome{"session.invalid_ref", "session id 须是单段名(不带路径)"};
    }
    std::error_code ec;
    const std::filesystem::path canonical_root = std::filesystem::weakly_canonical(workspace_dir, ec);
    if (ec) {
        return SessionAdminOutcome{"session.path_unresolvable",
                                   platform::PathToUtf8(workspace_dir) + ": " + ec.message()};
    }
    const std::filesystem::path sessions_root = canonical_root / "sessions";
    const std::filesystem::path session_dir = sessions_root / platform::Utf8ToPath(session_id);
    // 软链接不跟:目标本身是 symlink 时 remove_all/读账都会被引到界外。
    const auto link_type = std::filesystem::symlink_status(session_dir, ec).type();
    if (!ec && link_type == std::filesystem::file_type::symlink) {
        return SessionAdminOutcome{"session.path_symlink",
                                   "目标 session 目录是软链接,不跟链: " +
                                       platform::PathToUtf8(session_dir)};
    }
    ec.clear();
    const std::filesystem::path canonical_session = std::filesystem::weakly_canonical(session_dir, ec);
    if (ec) {
        return SessionAdminOutcome{"session.path_unresolvable",
                                   platform::PathToUtf8(session_dir) + ": " + ec.message()};
    }
    // 前缀判定:canonical_session 必须仍在 sessions_root 之下(含符号链接
    // 组件被解析后的越界,如 sessions/<id> 内嵌再指回外部的链)。比较用
    // 统一 UTF-8 文本(PathToUtf8)+ 折 '/' + 折小写——Windows 路径大小写
    // 不敏感,path::native() 在 MSVC 又是 wstring,逐组件比两头不讨好。
    const auto compare_text = [](std::filesystem::path path) {
        std::string text = platform::PathToUtf8(path);
        for (char& c : text) {
            if (c == '\\') {
                c = '/';
            } else if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return text;
    };
    const std::string root_text = compare_text(sessions_root);
    const std::string session_text = compare_text(canonical_session);
    const bool inside =
        session_text == root_text || (session_text.size() > root_text.size() &&
                                      session_text.compare(0, root_text.size(), root_text) == 0 &&
                                      session_text[root_text.size()] == '/');
    if (!inside) {
        return SessionAdminOutcome{"session.path_escape",
                                   "规范化路径越出 workspace sessions 根: " +
                                       platform::PathToUtf8(canonical_session)};
    }
    const bool exists = std::filesystem::exists(session_dir, ec);
    if (ec) return SessionAdminOutcome{"managed.ownership.invalid_directory", ec.message()};
    if (exists) {
        const auto local = CaptureLocalSession(session_dir);
        if (!local) return SessionAdminOutcome{local.error(), "LocalTrusted target ownership refused"};
    }
    *session_dir_out = session_dir;
    return SessionAdminOutcome{};
}

// v3 主账的执行状态事实(T15-B 勾一):验卷(ReadV3Ledger:严格解析 +
// 语义 + seq 连续 + 哈希链)+ session.ended 终态 + 首/末行 hash 与行数。
// 不造 session.json——状态是推导结果,不是盘上材料。
struct V3ExecutionFacts {
    bool readable = false;
    std::string verify_error;      // readable=false 时的原因
    bool sealed = false;           // session.ended 在账
    std::string first_line_hash;   // 首行(system message)lineHash
    std::string last_line_hash;    // 末行 lineHash
    std::uint64_t line_count = 0;  // 两类行合计
};

V3ExecutionFacts ReadV3ExecutionFacts(const std::filesystem::path& v3_stream) {
    V3ExecutionFacts facts;
    const auto ledger = v3::ReadV3Ledger(v3_stream);
    if (!ledger.has_value()) {
        facts.verify_error = ledger.error();
        return facts;
    }
    facts.readable = true;
    facts.line_count = ledger->lines;
    for (const auto& event : ledger->events) {
        if (event.kind == v3::EventKindV3::SessionEnded) {
            facts.sealed = true;
            break;
        }
    }
    if (!ledger->timeline.empty()) {
        const auto& first = ledger->timeline.front();
        facts.first_line_hash = first.is_message
                                    ? ledger->messages[first.index].line_hash
                                    : ledger->events[first.index].line_hash;
        if (const auto last = ledger->LastEntry(); last.has_value()) {
            facts.last_line_hash = last->is_message ? ledger->messages[last->index].line_hash
                                                    : ledger->events[last->index].line_hash;
        }
    }
    return facts;
}

// 活锁门(archive/unarchive/delete 共用):目标目录有活进程持锁即拒。
SessionAdminOutcome RejectIfLocked(const std::filesystem::path& session_dir,
                                   const char* code) {
    const auto holder = SessionLock::Inspect(session_dir);
    if (holder.has_value() && ProbeLockHolder(*holder) == LockHolderState::Alive) {
        return SessionAdminOutcome{code, "活进程正持有此 session"};
    }
    return SessionAdminOutcome{};
}

// 删除四段的 intent 段(T15-B 勾五:durable intent 先行,与 result 分家)。
// 与 RunDirLifecycleOp 不同:result 不在这里写——删除必须 tombstone/remove
// 全成之后才许报成功,失败路径写 result(failed) 由恢复器续办。
std::expected<std::string, std::string> WriteDeleteIntent(const std::filesystem::path& workspace_dir,
                                                          const std::string& session_id,
                                                          const nlohmann::json& parameters,
                                                          std::int64_t now_ms) {
    const WorkspaceLifecycle lifecycle(workspace_dir);
    LifecycleIntent intent;
    intent.operation_id =
        std::string(LifecycleOperationName(LifecycleOperation::DeleteSession)) + "-" + session_id +
        "-" + std::to_string(now_ms);
    intent.operation = LifecycleOperationName(LifecycleOperation::DeleteSession);
    intent.workspace_key = platform::PathToUtf8(workspace_dir.filename());
    if (const auto read = workspace::ReadWorkspaceManifest(workspace_dir);
        read.status == workspace::ManifestRead::Status::Ok &&
        !read.manifest.workspace_key.empty()) {
        intent.workspace_key = read.manifest.workspace_key;
    }
    intent.session_id = session_id;
    intent.requested_at_ms = now_ms;
    intent.parameters = parameters;
    auto intent_dir = lifecycle.WriteIntent(intent);
    for (int retry = 2; retry <= 9 && !intent_dir.has_value(); ++retry) {
        if (intent_dir.error().rfind("lifecycle.intent_exists", 0) != 0) {
            break;
        }
        intent.operation_id =
            std::string(LifecycleOperationName(LifecycleOperation::DeleteSession)) + "-" +
            session_id + "-" + std::to_string(now_ms) + "-" + std::to_string(retry);
        intent_dir = lifecycle.WriteIntent(intent);
    }
    if (!intent_dir.has_value()) {
        return std::unexpected(intent_dir.error());
    }
    return intent.operation_id;
}

// 指定 operation_id 的 result(删除四段的收尾段;status 由调用方定)。
SessionAdminOutcome WriteAdminResultFor(const std::filesystem::path& workspace_dir,
                                        const std::string& operation_id, const char* status,
                                        const nlohmann::json& outcome_json, std::int64_t now_ms) {
    const WorkspaceLifecycle lifecycle(workspace_dir);
    LifecycleResult result;
    result.operation_id = operation_id;
    result.status = status;
    result.completed_at_ms = now_ms;
    result.outcome = outcome_json;
    if (const auto written = lifecycle.WriteResult(result); !written.has_value()) {
        return SessionAdminOutcome{"lifecycle.result_failed", written.error()};
    }
    return SessionAdminOutcome{};
}

// T15-A(V3-GAP-09 P0,SessionV3 旧设计清理单):<id>.jsonl 是否是一份
// v3 主账(读首行验 schemaVersion;不看 main.jsonl——并存的歧义判定
// 需要在两件都在场时仍能认出 v3 侧)。
bool LooksLikeV3SessionStream(const std::filesystem::path& session_dir) {
    const std::string id = platform::PathToUtf8(session_dir.filename());
    if (id.empty()) {
        return false;
    }
    const auto first =
        v3::ReadV3FirstLine(session_dir / platform::Utf8ToPath(id + ".jsonl"));
    if (!first.has_value()) {
        return false;
    }
    const auto version = first->find("schemaVersion");
    return version != first->end() && version->is_number_integer() &&
           version->get<int>() == v3::kSchemaVersion;
}

// T15-A + T15-B:v3 主账的删除。T15-A 的准入(验整卷 + session.ended
// 封口 + 活锁 + 格式歧义)不动;T15-B 补三件:
//   1. incoming refs 核验(勾四):首版默认拒删仍被引用的源——别场
//      resume/fork 链指它、跨目录子账引用、memory 条目溯源它,都不放行,
//      错误信息点名引用方;不级联删后代,不偷偷复制解除依赖;
//   2. 四段顺序(勾五):intent → tombstone → remove → result(completed)。
//      任何一段失败都不写 completed——旧实现 intent+result 一笔先落、
//      remove 失败时 result 已报"删除成功",违"失败不能先报告成功";
//   3. tombstone 存实际范围(首/末行 hash + 行数)与原因。
SessionAdminOutcome DeleteV3SessionDir(const std::filesystem::path& workspace_dir,
                                       const std::filesystem::path& session_dir,
                                       const std::filesystem::path& v3_stream,
                                       const std::string& session_id, const std::string& reason,
                                       std::int64_t now_ms) {
    const V3ExecutionFacts facts = ReadV3ExecutionFacts(v3_stream);
    if (!facts.readable) {
        // 账损坏/状态不可知:拒绝删除,给稳定原因。删了就丢"跑到一半"
        // 的事实,半场账先 resume/verify 收口。
        return SessionAdminOutcome{"session.delete_v3_unreadable",
                                   "v3 主账验卷不过: " + facts.verify_error};
    }
    if (!facts.sealed) {
        return SessionAdminOutcome{"session.delete_unsealed",
                                   "v3 账没有 session.ended 终态,先 close/verify"};
    }
    // 勾四:incoming refs 核验(同 workspace 扫别场账 + memory 条目)。
    const IncomingSessionRefs refs = ScanIncomingSessionRefs(workspace_dir, session_id);
    if (!refs.ownership_unreadable_sessions.empty())
        return SessionAdminOutcome{"session.delete_references_unknown",
                                   "LocalTrusted cannot read all peer session ownership"};
    if (!refs.empty()) {
        std::string detail;
        for (const std::string& id : refs.resume_referrers) {
            detail += " resume_by=" + id;
        }
        for (const std::string& id : refs.subagent_referrers) {
            detail += " subagent_by=" + id;
        }
        for (const std::string& file : refs.memory_files) {
            detail += " memory=" + file;
        }
        return SessionAdminOutcome{"session.delete_referenced",
                                   "仍被引用,默认拒删;先处理引用方或另待政策:" + detail};
    }
    // 四段之一:durable intent(带 reason/format 与范围材料)。
    const auto operation_id =
        WriteDeleteIntent(workspace_dir, session_id,
                          nlohmann::json{{"reason", reason},
                                         {"format", "v3"},
                                         {"first_hash", facts.first_line_hash},
                                         {"last_hash", facts.last_line_hash},
                                         {"line_count", facts.line_count}},
                          now_ms);
    if (!operation_id.has_value()) {
        return SessionAdminOutcome{"lifecycle.intent_failed", operation_id.error()};
    }
    // 四段之二:tombstone(实际 v3 首/末 hash/行数与原因;create-new,
    // 一枚 session 只删一次)。
    SessionTombstone tombstone;
    tombstone.session_id = session_id;
    tombstone.deleted_at_ms = now_ms;
    tombstone.reason = reason;
    tombstone.last_event_hash =
        facts.last_line_hash.empty() ? std::nullopt : std::optional(facts.last_line_hash);
    tombstone.first_event_hash =
        facts.first_line_hash.empty() ? std::nullopt : std::optional(facts.first_line_hash);
    tombstone.event_count = facts.line_count;
    tombstone.operation_id = *operation_id;
    if (const auto written = WriteSessionTombstone(workspace_dir / "tombstones", tombstone);
        !written.has_value()) {
        return SessionAdminOutcome{"session.delete_tombstone_failed", written.error()};
    }
    // 四段之三:物理删除(限定路径门产出的规范化目录)。
    std::error_code ec;
    std::filesystem::remove_all(session_dir, ec);
    if (ec) {
        return SessionAdminOutcome{"session.delete_remove_failed",
                                   platform::PathToUtf8(session_dir) + ": " + ec.message()};
    }
    // 四段之四:完成回执(remove 成功之后才许写 completed。
    const SessionAdminOutcome receipt =
        WriteAdminResultFor(workspace_dir, *operation_id, "completed",
                            nlohmann::json{{"tombstone", true},
                                           {"format", "v3"},
                                           {"removed", true},
                                           {"line_count", facts.line_count}},
                            now_ms);
    if (!receipt.ok()) {
        // 目录已删、回执没落下:恢复器(RecoverPendingDeletes)会补收据,
        // 这里如实报"已删但回执未落"。
        return SessionAdminOutcome{"session.delete_receipt_pending", receipt.message};
    }
    return SessionAdminOutcome{};
}

// T15-B(勾一/勾二):v3 场归档。无 session.json——执行状态从账推导
//(验卷 + session.ended),归档状态落 lifecycle 账(目录管理状态,与执行
// closed/interrupted 分开),<id>.jsonl 一字不动(已封口账不为切 archived
// 改原行)。幂等:已是归档中直接成功,不重复落笔。拒绝面:活锁、账验
// 不过、未封口、来源缺件(两账并存/主账缺)。
SessionAdminOutcome ArchiveV3SessionDir(const std::filesystem::path& workspace_dir,
                                        const std::filesystem::path& session_dir,
                                        const std::filesystem::path& v3_stream,
                                        const std::string& session_id, std::int64_t now_ms) {
    if (const auto locked = RejectIfLocked(session_dir, "session.locked"); !locked.ok()) {
        return locked;
    }
    // 幂等:已是归档中直接成功(勾三),不追加 lifecycle 笔。
    const auto archive_state = ScanSessionArchiveState(workspace_dir);
    const auto state_it = archive_state.find(session_id);
    if (state_it != archive_state.end() && state_it->second.archived) {
        return SessionAdminOutcome{};
    }
    const V3ExecutionFacts facts = ReadV3ExecutionFacts(v3_stream);
    if (!facts.readable) {
        return SessionAdminOutcome{"session.archive_v3_unreadable",
                                   "v3 主账验卷不过: " + facts.verify_error};
    }
    if (!facts.sealed) {
        return SessionAdminOutcome{"session.archive_rejected",
                                   "v3 账没有 session.ended 终态,执行状态不是 closed;先 "
                                   "resume/verify 收口再归档"};
    }
    return RunDirLifecycleOp(workspace_dir, LifecycleOperation::ArchiveSession, session_id,
                             nlohmann::json{{"format", "v3"},
                                            {"first_hash", facts.first_line_hash},
                                            {"last_hash", facts.last_line_hash},
                                            {"line_count", facts.line_count}},
                             nlohmann::json{{"status", "archived"}, {"format", "v3"}}, now_ms,
                             nullptr);
}

// T15-B:v3 场解归档。幂等:不在归档中直接成功。
SessionAdminOutcome UnarchiveV3SessionDir(const std::filesystem::path& workspace_dir,
                                          const std::filesystem::path& session_dir,
                                          const std::string& session_id, std::int64_t now_ms) {
    if (const auto locked = RejectIfLocked(session_dir, "session.locked"); !locked.ok()) {
        return locked;
    }
    const auto archive_state = ScanSessionArchiveState(workspace_dir);
    const auto state_it = archive_state.find(session_id);
    if (state_it == archive_state.end() || !state_it->second.archived) {
        return SessionAdminOutcome{};  // 幂等:本就不在归档中
    }
    return RunDirLifecycleOp(workspace_dir, LifecycleOperation::UnarchiveSession, session_id,
                             nlohmann::json{{"from", "archived"}, {"format", "v3"}},
                             nlohmann::json{{"status", "closed"}, {"format", "v3"}}, now_ms,
                             nullptr);
}

}  // namespace

SessionAdminOutcome ArchiveSessionDir(const std::filesystem::path& workspace_dir,
                                      const std::string& session_id, std::int64_t now_ms) {
    std::filesystem::path session_dir;
    if (const auto guard = GuardAdminTargetPath(workspace_dir, session_id, &session_dir);
        !guard.ok()) {
        return guard;
    }
    // T15-B:先分派格式。session.json 在 = v2 原路一字不动;不在时按 v3
    // 探针走 v3 路;两本主账并存 = 来源缺件,拒绝(勾三)。
    auto manifest = ReadSessionJson(session_dir);
    const auto v3_probe = v3::ProbeV3SessionStream(session_dir);
    if (!manifest.has_value()) {
        if (v3_probe.status == v3::V3StreamProbe::Status::FormatConflict) {
            return SessionAdminOutcome{"session.archive_format_ambiguous",
                                       "同目录并存 main.jsonl 与 <id>.jsonl(v3),先厘清正身"};
        }
        if (v3_probe.status == v3::V3StreamProbe::Status::V3Stream) {
            return ArchiveV3SessionDir(workspace_dir, session_dir, v3_probe.stream, session_id,
                                       now_ms);
        }
        return SessionAdminOutcome{"session.not_found", session_id};
    }
    // session.json 落后于 Journal 可证事实(崩溃残留 running/preparing)时,
    // 先按事实推导收口(recovery_collapse 允许折掉中间态),再走 closed ->
    // archived 的正门;推导不出 closed 的(incomplete/corrupt)不归档——
    // 半场账先 resume/verify 收口,不拿归档遮坏账。
    if (manifest->status != SessionStatusName(SessionStatus::Closed)) {
        const auto holder = SessionLock::Inspect(session_dir);
        if (holder.has_value() && ProbeLockHolder(*holder) == LockHolderState::Alive) {
            return SessionAdminOutcome{"session.locked", "活进程正持有此 session"};
        }
        const MainJournalFacts facts = ScanStreamFacts(session_dir / "main.jsonl");
        const SessionStatus derived = DeriveSessionStatusFromFacts(facts);
        if (const auto transition = TransitionSessionStatus(session_dir, &*manifest, derived,
                                                            /*recovery_collapse=*/true);
            !transition.has_value()) {
            return SessionAdminOutcome{"session.archive_rejected",
                                       "状态按 Journal 事实收口失败: " + transition.error()};
        }
        if (derived != SessionStatus::Closed) {
            return SessionAdminOutcome{"session.archive_rejected",
                                       "状态是 " + std::string(SessionStatusName(derived)) +
                                           ",不是 closed;先 resume/verify 收口再归档"};
        }
    }
    // archived 是 closed 的目录管理标记;正文与 hash 不变(§3.3.2)。
    if (const auto transition =
            TransitionSessionStatus(session_dir, &*manifest, SessionStatus::Archived);
        !transition.has_value()) {
        return SessionAdminOutcome{"session.archive_rejected", transition.error()};
    }
    return RunDirLifecycleOp(workspace_dir, LifecycleOperation::ArchiveSession, session_id,
                             nlohmann::json{{"from", "closed"}}, nlohmann::json{{"status", "archived"}},
                             now_ms, nullptr);
}

SessionAdminOutcome UnarchiveSessionDir(const std::filesystem::path& workspace_dir,
                                        const std::string& session_id, std::int64_t now_ms) {
    std::filesystem::path session_dir;
    if (const auto guard = GuardAdminTargetPath(workspace_dir, session_id, &session_dir);
        !guard.ok()) {
        return guard;
    }
    // T15-B:v3 场归档状态在 lifecycle 账,不在 session.json;先分派。
    auto manifest = ReadSessionJson(session_dir);
    if (!manifest.has_value()) {
        const auto v3_probe = v3::ProbeV3SessionStream(session_dir);
        if (v3_probe.status == v3::V3StreamProbe::Status::FormatConflict) {
            return SessionAdminOutcome{"session.unarchive_format_ambiguous",
                                       "同目录并存 main.jsonl 与 <id>.jsonl(v3),先厘清正身"};
        }
        if (v3_probe.status == v3::V3StreamProbe::Status::V3Stream) {
            return UnarchiveV3SessionDir(workspace_dir, session_dir, session_id, now_ms);
        }
        return SessionAdminOutcome{"session.not_found", session_id};
    }
    if (manifest->status != SessionStatusName(SessionStatus::Archived)) {
        return SessionAdminOutcome{"session.unarchive_rejected",
                                   "状态是 " + manifest->status + ",不是 archived"};
    }
    if (const auto transition =
            TransitionSessionStatus(session_dir, &*manifest, SessionStatus::Closed);
        !transition.has_value()) {
        return SessionAdminOutcome{"session.unarchive_rejected", transition.error()};
    }
    return RunDirLifecycleOp(workspace_dir, LifecycleOperation::UnarchiveSession, session_id,
                             nlohmann::json{{"from", "archived"}}, nlohmann::json{{"status", "closed"}},
                             now_ms, nullptr);
}

SessionAdminOutcome DeleteSessionDir(const std::filesystem::path& workspace_dir,
                                     const std::string& session_id, const std::string& reason,
                                     std::int64_t now_ms) {
    // T15-B(勾五):先续办挂起的删除(上一回崩溃在四段中间的),再办新的
    // ——旧账不清,新删除会被 create-new 占位/tombstone_exists 误伤。
    (void)RecoverPendingDeletes(workspace_dir, now_ms);
    std::filesystem::path session_dir;
    if (const auto guard = GuardAdminTargetPath(workspace_dir, session_id, &session_dir);
        !guard.ok()) {
        return guard;
    }
    if (!std::filesystem::exists(session_dir)) {
        return SessionAdminOutcome{"session.not_found", session_id};
    }
    const auto holder = SessionLock::Inspect(session_dir);
    if (holder.has_value() && ProbeLockHolder(*holder) == LockHolderState::Alive) {
        return SessionAdminOutcome{"session.delete_locked", "活进程正持有此 session"};
    }
    // T15-A(V3-GAP-09 P0):先识别实际主账,再谈封口。旧判据只扫
    // main.jsonl——v3 场(只有 sessions/<id>/<id>.jsonl)journal_exists
    // 恒假,封口门直穿 remove_all,运行中的 v3 档也能被删。分派三路:
    //   两本主账并存 -> 格式歧义,拒绝(不因 main.jsonl 先命中就忽略合法
    //                  v3;留人看清哪本是正身,T00 统一识别后另有定夺);
    //   只 v3 主账   -> v3 删除准入(验卷 + session.ended 封口 + incoming
    //                  refs 核验 + 范围 tombstone + 四段顺序);
    //   其余         -> v2 原路(四段顺序随 T15-B 对齐,引用核验首版
    //                  只挂 v3 路——v2 退役在途,不再扩面)。
    {
        std::error_code ec;
        const bool main_exists = std::filesystem::exists(session_dir / "main.jsonl", ec);
        const bool v3_candidate = LooksLikeV3SessionStream(session_dir);
        if (main_exists && v3_candidate) {
            return SessionAdminOutcome{"session.delete_format_ambiguous",
                                       "同目录并存 main.jsonl 与 <id>.jsonl(v3),先厘清正身再删"};
        }
        if (!main_exists && v3_candidate) {
            const std::string id = platform::PathToUtf8(session_dir.filename());
            return DeleteV3SessionDir(workspace_dir, session_dir,
                                      session_dir / platform::Utf8ToPath(id + ".jsonl"),
                                      session_id, reason, now_ms);
        }
    }
    const MainJournalFacts facts = ScanStreamFacts(session_dir / "main.jsonl");
    if (facts.journal_exists && !facts.run_terminal) {
        // 未封口的账不许删:删了就丢了"跑到一半"的事实(§14.5 先封再删)。
        return SessionAdminOutcome{"session.delete_unsealed", "run 没 terminal,先 close/verify"};
    }
    // T15-B(勾五):v2 路同款四段——intent → tombstone → remove →
    // result(completed)。失败不先报成功;挂起由 RecoverPendingDeletes 续办。
    const auto operation_id = WriteDeleteIntent(
        workspace_dir, session_id,
        nlohmann::json{{"reason", reason},
                       {"format", "v2"},
                       {"first_hash", facts.first_event_hash},
                       {"last_hash", facts.last_event_hash},
                       {"event_count", facts.event_count}},
        now_ms);
    if (!operation_id.has_value()) {
        return SessionAdminOutcome{"lifecycle.intent_failed", operation_id.error()};
    }
    SessionTombstone tombstone;
    tombstone.session_id = session_id;
    tombstone.deleted_at_ms = now_ms;
    tombstone.reason = reason;
    tombstone.last_event_hash =
        facts.last_event_hash.empty() ? std::nullopt : std::optional(facts.last_event_hash);
    tombstone.first_event_hash =
        facts.first_event_hash.empty() ? std::nullopt : std::optional(facts.first_event_hash);
    tombstone.event_count = facts.event_count;
    tombstone.operation_id = *operation_id;
    if (const auto written = WriteSessionTombstone(workspace_dir / "tombstones", tombstone);
        !written.has_value()) {
        return SessionAdminOutcome{"session.delete_tombstone_failed", written.error()};
    }
    std::error_code ec;
    std::filesystem::remove_all(session_dir, ec);
    if (ec) {
        return SessionAdminOutcome{"session.delete_remove_failed",
                                   platform::PathToUtf8(session_dir) + ": " + ec.message()};
    }
    if (const SessionAdminOutcome receipt = WriteAdminResultFor(
            workspace_dir, *operation_id, "completed",
            nlohmann::json{{"tombstone", true}, {"format", "v2"}, {"removed", true}}, now_ms);
        !receipt.ok()) {
        return SessionAdminOutcome{"session.delete_receipt_pending", receipt.message};
    }
    return SessionAdminOutcome{};
}

// ---------------------------------------------------------------------------
// T15-B / V3-GAP-09 的公共生命周期面(声明见 session_manager.hpp)
// ---------------------------------------------------------------------------

std::map<std::string, SessionAdminState> ScanSessionArchiveState(
    const std::filesystem::path& workspace_dir) {
    std::map<std::string, SessionAdminState> states;
    const std::filesystem::path lifecycle_dir = workspace_dir / "lifecycle";
    std::error_code ec;
    if (!std::filesystem::exists(lifecycle_dir, ec)) {
        return states;
    }
    // 逐笔读 intent/result;只认 archive/unarchive 且 result=completed 的
    // 笔。排序键 (completed_at_ms, operation_id):同毫秒并列时
    // unarchive_session 字典序在后即赢(先归档再解归档的直觉序)。
    struct Pending {
        std::int64_t completed_at_ms = 0;
        std::string operation_id;
        bool archived = false;
    };
    std::map<std::string, Pending> latest;  // session_id -> 最新成功笔
    for (const auto& entry : std::filesystem::directory_iterator(lifecycle_dir, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto intent = WorkspaceLifecycle::ReadIntent(entry.path());
        if (!intent.has_value()) {
            continue;  // 占位/坏 intent:不是完整事实,不猜
        }
        if (intent->operation != LifecycleOperationName(LifecycleOperation::ArchiveSession) &&
            intent->operation != LifecycleOperationName(LifecycleOperation::UnarchiveSession)) {
            continue;  // create/delete/resume_reference/memory 域的笔不掺和
        }
        const auto result = WorkspaceLifecycle::ReadResult(entry.path());
        if (!result.has_value() || result->status != "completed") {
            continue;  // 没收尾/失败的笔不改管理状态
        }
        Pending candidate;
        candidate.completed_at_ms = result->completed_at_ms;
        candidate.operation_id = intent->operation_id;
        candidate.archived =
            intent->operation == LifecycleOperationName(LifecycleOperation::ArchiveSession);
        const auto existing = latest.find(intent->session_id);
        const bool newer =
            existing == latest.end() ||
            std::tie(candidate.completed_at_ms, candidate.operation_id) >
                std::tie(existing->second.completed_at_ms, existing->second.operation_id);
        if (newer) {
            latest[intent->session_id] = candidate;
        }
    }
    for (const auto& [session_id, pending] : latest) {
        SessionAdminState state;
        state.archived = pending.archived;
        state.changed_at_ms = pending.completed_at_ms;
        state.operation_id = pending.operation_id;
        states.emplace(session_id, state);
    }
    return states;
}

namespace {

// 行级宽松扫一份流(引用提取用,不整卷验链——别场坏尾不挡前段引用,
// 坏行跳过)。两形状通用:v3 行(kind/sourceRef)与 v2 行(kind/payload)。
struct StreamRefHits {
    std::vector<std::string> resume_sources;   // v3 sourceRef.sessionId
    std::vector<std::string> subagent_targets;  // v3 childSessionRef 指到的 id/路径
    std::vector<std::string> previous_ids;      // v2 run.started previous_session_id
};

StreamRefHits ScanStreamForRefs(const std::filesystem::path& stream) {
    StreamRefHits hits;
    std::ifstream file(stream, std::ios::binary);
    if (!file.is_open()) {
        return hits;
    }
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const nlohmann::json row = nlohmann::json::parse(line, nullptr, /*allow_exceptions=*/false);
        if (row.is_discarded() || !row.is_object()) {
            continue;  // 坏行跳过:引用提取要覆盖坏尾场,不整卷验
        }
        const std::string kind = row.contains("kind") && row["kind"].is_string()
                                     ? row["kind"].get<std::string>()
                                     : std::string();
        if (kind == "resume.source.attached") {
            if (row.contains("payload") && row["payload"].is_object() &&
                row["payload"].contains("sourceRef") && row["payload"]["sourceRef"].is_object()) {
                const auto& ref = row["payload"]["sourceRef"];
                if (ref.contains("sessionId") && ref["sessionId"].is_string()) {
                    hits.resume_sources.push_back(ref["sessionId"].get<std::string>());
                }
            }
        } else if (kind == "subagent.linked") {
            if (row.contains("payload") && row["payload"].is_object() &&
                row["payload"].contains("childSessionRef") &&
                row["payload"]["childSessionRef"].is_object()) {
                const auto& ref = row["payload"]["childSessionRef"];
                if (ref.contains("sessionId") && ref["sessionId"].is_string()) {
                    hits.subagent_targets.push_back(ref["sessionId"].get<std::string>());
                }
                if (ref.contains("journalPath") && ref["journalPath"].is_string()) {
                    hits.subagent_targets.push_back(ref["journalPath"].get<std::string>());
                }
            }
        } else if (kind == "run.started") {
            if (row.contains("payload") && row["payload"].is_object() &&
                row["payload"].contains("previous_session_id") &&
                row["payload"]["previous_session_id"].is_string()) {
                hits.previous_ids.push_back(
                    row["payload"]["previous_session_id"].get<std::string>());
            }
        }
    }
    return hits;
}

// 文本文件是否含目标串(引用溯源扫描;≤2MB,防读巨型异常文件)。
bool FileMentionsTarget(const std::filesystem::path& file_path, const std::string& target) {
    std::error_code ec;
    if (std::filesystem::file_size(file_path, ec) > (2u << 20) || ec) {
        return false;
    }
    std::ifstream file(file_path, std::ios::binary);
    if (!file.is_open()) {
        return false;
    }
    std::string content((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    return content.find(target) != std::string::npos;
}

}  // namespace

IncomingSessionRefs ScanIncomingSessionRefs(const std::filesystem::path& workspace_dir,
                                            const std::string& session_id) {
    IncomingSessionRefs refs;
    const std::filesystem::path sessions_root = workspace_dir / "sessions";
    std::error_code ec;
    if (std::filesystem::exists(sessions_root, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(sessions_root, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::string other_id = platform::PathToUtf8(entry.path().filename());
            if (other_id == session_id) {
                continue;  // 目标自己目录内的子账随整场删除,不算跨场引用
            }
            if (!CaptureLocalSession(entry.path())) {
                // Its body is outside LocalTrusted authority. Conservatively
                // retain the target instead of declaring that no reference exists.
                refs.ownership_unreadable_sessions.push_back(other_id);
                continue;
            }
            // 主账两形状都扫(v3 <id>.jsonl 与 v2 main.jsonl);resume 链可
            // 跨格式存在(v2 场 resume v3 源,反之亦然)。
            const auto v3_probe = v3::ProbeV3SessionStream(entry.path());
            std::vector<std::filesystem::path> streams;
            if (v3_probe.status == v3::V3StreamProbe::Status::V3Stream) {
                streams.push_back(v3_probe.stream);
            } else if (v3_probe.status != v3::V3StreamProbe::Status::FormatConflict) {
                streams.push_back(entry.path() / "main.jsonl");
            }
            for (const std::filesystem::path& stream : streams) {
                if (!std::filesystem::exists(stream, ec)) {
                    continue;
                }
                const StreamRefHits hits = ScanStreamForRefs(stream);
                for (const std::string& source : hits.resume_sources) {
                    if (source == session_id) {
                        refs.resume_referrers.push_back(other_id);
                    }
                }
                for (const std::string& previous : hits.previous_ids) {
                    if (previous == session_id) {
                        refs.resume_referrers.push_back(other_id);
                    }
                }
                for (const std::string& target : hits.subagent_targets) {
                    // journalPath 相对形状(subagents/<cid>/...):只认指向
                    // 目标 session 目录的跨场摆放;sessionId 直接对号。
                    if (target == session_id ||
                        target.find("sessions/" + session_id + "/") != std::string::npos ||
                        target.find("sessions\\" + session_id + "\\") != std::string::npos) {
                        refs.subagent_referrers.push_back(other_id);
                    }
                }
            }
        }
    }
    // workspace 项目记忆的溯源引用:条目 .md(frontmatter source_sessions)
    // 与 .state 下的 job json 都按文本子串探——宁拒不漏(误报只多拒不
    // 漏删)。user 层记忆在 home 根跨 workspace,不属本 workspace 删除的
    // 作用域,归 memory 域单子处置。
    const std::filesystem::path memory_dir = workspace_dir / "memory";
    if (std::filesystem::exists(memory_dir, ec)) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(memory_dir, ec)) {
            std::error_code type_ec;
            if (!entry.is_regular_file(type_ec)) {
                continue;
            }
            const std::string name = platform::PathToUtf8(entry.path().filename());
            const bool candidate = name.ends_with(".md") || name.ends_with(".json");
            if (!candidate) {
                continue;
            }
            if (FileMentionsTarget(entry.path(), session_id)) {
                refs.memory_files.push_back(
                    platform::PathToUtf8(std::filesystem::relative(entry.path(), workspace_dir, ec)));
            }
        }
    }
    return refs;
}

std::vector<DeleteRecoveryEntry> RecoverPendingDeletes(const std::filesystem::path& workspace_dir,
                                                       std::int64_t now_ms) {
    std::vector<DeleteRecoveryEntry> recovered;
    const std::filesystem::path lifecycle_dir = workspace_dir / "lifecycle";
    std::error_code ec;
    if (!std::filesystem::exists(lifecycle_dir, ec)) {
        return recovered;
    }
    const std::string delete_op = LifecycleOperationName(LifecycleOperation::DeleteSession);
    for (const auto& entry : std::filesystem::directory_iterator(lifecycle_dir, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto intent = WorkspaceLifecycle::ReadIntent(entry.path());
        if (!intent.has_value() || intent->operation != delete_op) {
            continue;
        }
        if (WorkspaceLifecycle::ReadResult(entry.path()).has_value()) {
            continue;  // 已收尾
        }
        const std::filesystem::path session_dir =
            workspace_dir / "sessions" / platform::Utf8ToPath(intent->session_id);
        if (!IsSafeSingleSegment(intent->session_id)) continue;
        const bool dir_exists = std::filesystem::exists(session_dir, ec);
        if (ec || (dir_exists && !CaptureLocalSession(session_dir))) continue;
        const auto tombstone =
            ReadSessionTombstone(workspace_dir / "tombstones", intent->session_id);

        DeleteRecoveryEntry record;
        record.operation_id = intent->operation_id;
        record.session_id = intent->session_id;

        if (!tombstone.has_value()) {
            // tombstone 未落 = 删除未承诺:不代用户续删,留 failed 收据说明
            // 断点;目录原样,可重新请求删除。
            const char* reason =
                dir_exists ? "interrupted_before_tombstone" : "directory_missing";
            const SessionAdminOutcome written = WriteAdminResultFor(
                workspace_dir, intent->operation_id, "failed",
                nlohmann::json{{"reason", reason},
                               {"recovered", true},
                               {"directory_present", dir_exists}},
                now_ms);
            if (written.ok()) {
                record.action = dir_exists ? "failed_interrupted" : "failed_missing";
                record.detail =
                    (dir_exists ? "intent 后断:tombstone 未落,目录原样保留,未续删"
                                : "目录不在且无 tombstone:异常现场,已留 failed 收据") +
                    std::string(" (") + intent->session_id + ")";
                recovered.push_back(std::move(record));
            }
            continue;
        }
        // tombstone 已 durable = 删除已承诺:物理收尾幂等续办。
        if (dir_exists) {
            std::error_code remove_ec;
            std::filesystem::remove_all(session_dir, remove_ec);
            if (remove_ec) {
                continue;  // 收不了尾:留着下回再试,不写假收据
            }
            const SessionAdminOutcome written = WriteAdminResultFor(
                workspace_dir, intent->operation_id, "completed",
                nlohmann::json{{"tombstone", true},
                               {"recovered", true},
                               {"removed", true},
                               {"resumed_after_crash", true}},
                now_ms);
            if (written.ok()) {
                record.action = "completed_resumed_remove";
                record.detail = "tombstone 后断:已续办物理删除并补收据 (" + intent->session_id +
                                ")";
                recovered.push_back(std::move(record));
            }
            continue;
        }
        // 目录已删、收据未落:补 completed。
        const SessionAdminOutcome written = WriteAdminResultFor(
            workspace_dir, intent->operation_id, "completed",
            nlohmann::json{{"tombstone", true}, {"recovered", true}, {"removed", true}}, now_ms);
        if (written.ok()) {
            record.action = "completed_receipt_backlog";
            record.detail = "remove 后断:目录已删,补完成收据 (" + intent->session_id + ")";
            recovered.push_back(std::move(record));
        }
    }
    return recovered;
}

}  // namespace lubancode::trajectory
