#include "sdk/tenant_runtime.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/atomic_write.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "sdk/storage.hpp"

namespace lubancore::detail {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

inline constexpr std::size_t kMaxOpaqueIdBytes = 512;
inline constexpr std::size_t kMaxModelBytes = 1024;
inline constexpr std::size_t kMaxSystemPromptBytes = 1024u * 1024u;
inline constexpr std::size_t kMaxConfigAttributes = 256;
inline constexpr std::size_t kMaxAttributeKeyBytes = 256;
inline constexpr std::size_t kMaxAttributeValueBytes = 4096;
inline constexpr std::size_t kMaxSummaryBytes = 64u * 1024u;
inline constexpr std::size_t kMaxMetaJsonBytes = 2u * 1024u * 1024u;
inline constexpr std::size_t kMaxReplayRecords = 65536;
inline constexpr std::size_t kMaxReplayTotalBytes = 64u * 1024u * 1024u;
inline constexpr const char* kJournalStreamId = "main";
inline constexpr const char* kSessionMetaFileName = "session_meta.json";

using SessionKey = std::tuple<std::string, std::string, std::string, std::string>;
using ProjectKey = std::pair<std::string, std::string>;

std::uint64_t NowEpochMsUint64() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return ms > 0 ? static_cast<std::uint64_t>(ms) : 0;
}

std::int64_t NowEpochMsInt64() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

bool HasAsciiControl(std::string_view value) noexcept {
    for (const unsigned char ch : value) {
        if (ch < 0x20 || ch == 0x7f) {
            return true;
        }
    }
    return false;
}

bool IsSafeUtf8NoNul(const std::string& value, std::size_t max_bytes) {
    return value.size() <= max_bytes &&
           value.find('\0') == std::string::npos &&
           lubancode::platform::IsValidUtf8(value);
}

void AppendLengthPrefixed(lubancode::platform::Sha256Stream& stream, std::string_view value) {
    const std::string len = std::to_string(value.size());
    stream.Update(len);
    stream.Update(":");
    stream.Update(value);
    stream.Update("\n");
}

SessionKey MakeSessionKey(const authorization::v1::ResourceScope& scope) {
    return {scope.tenant_id, scope.project_id, scope.workspace_key, scope.session_id};
}

Result<lubancode::platform::WriteDurability> MapAtomicDurability(
    storage::v1::Durability durability) {
    switch (durability) {
        case storage::v1::Durability::Buffered:
            return lubancode::platform::WriteDurability::AtomicVisibility;
        case storage::v1::Durability::ProcessCrash:
            return lubancode::platform::WriteDurability::ProcessCrashDurability;
        case storage::v1::Durability::PowerLoss:
            return std::unexpected(Error{
                "storage.durability.unsupported",
                "local atomic persistence supports up to ProcessCrash durability"
            });
    }
    return std::unexpected(Error{
        "storage.invalid_durability",
        "unknown durability requirement"
    });
}

storage::v1::WriteReceipt MakeFailureReceipt(
    storage::v1::CommitState state,
    std::string code,
    std::string message) {
    storage::v1::WriteReceipt receipt;
    receipt.state = state;
    receipt.error = {std::move(code), std::move(message)};
    return receipt;
}

Result<fs::path> NormalizeManagedRoot(const std::string& managed_root) {
    if (managed_root.empty() || !IsSafeUtf8NoNul(managed_root, 4096)) {
        return std::unexpected(Error{
            "tenant.invalid_managed_root",
            "managed_root must be nonempty valid UTF-8 without NUL bytes"
        });
    }
    fs::path path = lubancode::platform::Utf8ToPath(managed_root);
    if (!path.is_absolute()) {
        return std::unexpected(Error{
            "tenant.invalid_managed_root",
            "managed_root must be an absolute path"
        });
    }
    for (const auto& component : path) {
        if (component == "." || component == "..") {
            return std::unexpected(Error{
                "tenant.invalid_managed_root",
                "managed_root must not contain '.' or '..' components"
            });
        }
    }
    while (path != path.root_path() && path.filename().empty()) {
        path = path.parent_path();
    }
    if (path == path.root_path()) {
        return std::unexpected(Error{
            "tenant.invalid_managed_root",
            "managed_root cannot be a filesystem root"
        });
    }
    const auto native = lubancode::platform::FileIoPath(path);
    std::error_code ec;
    const auto status = fs::symlink_status(native, ec);
    if (!ec && fs::exists(status)) {
        if (!lubancode::platform::RejectReparsePoint(native)) {
            return std::unexpected(Error{
                "tenant.directory_is_link",
                "managed_root must not be a symlink or reparse point"
            });
        }
        if (fs::is_symlink(status) || !fs::is_directory(status)) {
            return std::unexpected(Error{
                "tenant.invalid_managed_root",
                "managed_root exists and is not a directory"
            });
        }
    }
    return path;
}

Result<void> CheckSafeExistingDirectory(const fs::path& dir, const char* label) {
    const auto native = lubancode::platform::FileIoPath(dir);
    std::error_code ec;
    const auto status = fs::symlink_status(native, ec);
    if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status))) {
        return {};
    }
    if (ec) {
        return std::unexpected(Error{
            "tenant.directory_stat_failed",
            std::string("failed to inspect ") + label + " directory"
        });
    }
    if (!lubancode::platform::RejectReparsePoint(native) || fs::is_symlink(status)) {
        return std::unexpected(Error{
            "tenant.directory_is_link",
            std::string(label) + " directory must not be a symlink or reparse point"
        });
    }
    if (!fs::is_directory(status)) {
        return std::unexpected(Error{
            "tenant.invalid_directory",
            std::string(label) + " path exists and is not a directory"
        });
    }
    return {};
}

Result<void> CheckSafeExistingRegularFile(const fs::path& file_path, const char* label) {
    const auto native = lubancode::platform::FileIoPath(file_path);
    std::error_code ec;
    const auto status = fs::symlink_status(native, ec);
    if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status))) {
        return {};
    }
    if (ec) {
        return std::unexpected(Error{
            "tenant.file_stat_failed",
            std::string("failed to inspect ") + label
        });
    }
    if (!lubancode::platform::RejectReparsePoint(native) || fs::is_symlink(status)) {
        return std::unexpected(Error{
            "tenant.file_is_link",
            std::string(label) + " must not be a symlink or reparse point"
        });
    }
    if (!fs::is_regular_file(status)) {
        return std::unexpected(Error{
            "tenant.invalid_file",
            std::string(label) + " exists and is not a regular file"
        });
    }
    return {};
}

Result<void> EnsureSafeDirectory(const fs::path& dir, const char* label, bool recursive) {
    const auto native = lubancode::platform::FileIoPath(dir);
    std::error_code ec;
    const auto status = fs::symlink_status(native, ec);
    if (!ec && fs::exists(status)) {
        if (!lubancode::platform::RejectReparsePoint(native) || fs::is_symlink(status)) {
            return std::unexpected(Error{
                "tenant.directory_is_link",
                std::string(label) + " directory must not be a symlink or reparse point"
            });
        }
        if (!fs::is_directory(status)) {
            return std::unexpected(Error{
                "tenant.invalid_directory",
                std::string(label) + " path exists and is not a directory"
            });
        }
        return {};
    }
    if (recursive) {
        fs::create_directories(native, ec);
    } else {
        fs::create_directory(native, ec);
    }
    if (ec) {
        return std::unexpected(Error{
            "tenant.mkdir_failed",
            std::string("failed to create ") + label + " directory"
        });
    }
    return CheckSafeExistingDirectory(dir, label);
}

fs::path BuildSessionDir(
    const fs::path& managed_root,
    std::string_view tenant_id,
    std::string_view project_id,
    std::string_view workspace_key,
    std::string_view session_id) {
    return managed_root /
           "tenants" / OpaqueTenantDirId(tenant_id) /
           "workspaces" / OpaqueWorkspaceDirId(project_id, workspace_key) /
           "sessions" / OpaqueSessionDirId(session_id);
}

fs::path BuildSessionsRootDir(
    const fs::path& managed_root,
    std::string_view tenant_id,
    std::string_view project_id,
    std::string_view workspace_key) {
    return managed_root /
           "tenants" / OpaqueTenantDirId(tenant_id) /
           "workspaces" / OpaqueWorkspaceDirId(project_id, workspace_key) /
           "sessions";
}

Result<fs::path> EnsureSafeSessionDirChain(
    const fs::path& managed_root,
    const authorization::v1::ResourceScope& scope) {
    if (auto ok = EnsureSafeDirectory(managed_root, "managed_root", true); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    fs::path cur = managed_root;
    const std::string segments[] = {
        "tenants",
        OpaqueTenantDirId(scope.tenant_id),
        "workspaces",
        OpaqueWorkspaceDirId(scope.project_id, scope.workspace_key),
        "sessions",
        OpaqueSessionDirId(scope.session_id)
    };
    for (const auto& segment : segments) {
        cur /= segment;
        if (auto ok = EnsureSafeDirectory(cur, "tenant namespace", false); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
    }
    return cur;
}

Result<bool> VerifyExistingSessionDirChain(
    const fs::path& managed_root,
    std::string_view tenant_id,
    std::string_view project_id,
    std::string_view workspace_key,
    std::string_view session_id) {
    if (auto ok = CheckSafeExistingDirectory(managed_root, "managed_root"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(lubancode::platform::FileIoPath(managed_root), ec)) || ec) {
        return false;
    }
    fs::path cur = managed_root;
    std::vector<std::string> segments = {
        "tenants",
        OpaqueTenantDirId(tenant_id),
        "workspaces",
        OpaqueWorkspaceDirId(project_id, workspace_key),
        "sessions"
    };
    if (!session_id.empty()) {
        segments.push_back(OpaqueSessionDirId(session_id));
    }
    for (const auto& segment : segments) {
        cur /= segment;
        const auto native = lubancode::platform::FileIoPath(cur);
        const auto status = fs::symlink_status(native, ec);
        if (ec == std::errc::no_such_file_or_directory || (!ec && !fs::exists(status))) {
            return false;
        }
        if (ec) {
            return std::unexpected(Error{
                "tenant.directory_stat_failed",
                "failed to inspect tenant namespace directory"
            });
        }
        if (!lubancode::platform::RejectReparsePoint(native) || fs::is_symlink(status)) {
            return std::unexpected(Error{
                "tenant.directory_is_link",
                "tenant namespace directory must not be a symlink or reparse point"
            });
        }
        if (!fs::is_directory(status)) {
            return std::unexpected(Error{
                "tenant.invalid_directory",
                "tenant namespace path exists and is not a directory"
            });
        }
    }
    return true;
}

Json ConfigSnapshotToJson(const tenant::v1::EffectiveConfigSnapshot& config) {
    Json attrs = Json::object();
    for (const auto& [k, v] : config.attributes) {
        attrs[k] = v;
    }
    return Json{
        {"model", config.model},
        {"systemPrompt", config.system_prompt},
        {"maxTurnTokens", config.max_turn_tokens},
        {"allowFullToolResults", config.allow_full_tool_results},
        {"attributes", std::move(attrs)},
        {"snapshotSha256", config.snapshot_sha256},
        {"frozenAtMs", config.frozen_at_ms}
    };
}

Result<tenant::v1::EffectiveConfigSnapshot> ConfigSnapshotFromJson(const Json& obj) {
    if (!obj.is_object() ||
        !obj.contains("model") || !obj.at("model").is_string() ||
        !obj.contains("systemPrompt") || !obj.at("systemPrompt").is_string() ||
        !obj.contains("maxTurnTokens") || !obj.at("maxTurnTokens").is_number_unsigned() ||
        !obj.contains("allowFullToolResults") || !obj.at("allowFullToolResults").is_boolean() ||
        !obj.contains("attributes") || !obj.at("attributes").is_object() ||
        !obj.contains("snapshotSha256") || !obj.at("snapshotSha256").is_string() ||
        !obj.contains("frozenAtMs") || !obj.at("frozenAtMs").is_number_unsigned()) {
        return std::unexpected(Error{
            "tenant.config.invalid_shape",
            "persisted config snapshot has an invalid JSON shape"
        });
    }
    tenant::v1::EffectiveConfigSnapshot config;
    config.model = obj.at("model").get<std::string>();
    config.system_prompt = obj.at("systemPrompt").get<std::string>();
    config.max_turn_tokens = obj.at("maxTurnTokens").get<std::uint64_t>();
    config.allow_full_tool_results = obj.at("allowFullToolResults").get<bool>();
    config.snapshot_sha256 = obj.at("snapshotSha256").get<std::string>();
    config.frozen_at_ms = obj.at("frozenAtMs").get<std::uint64_t>();

    if (!IsSafeUtf8NoNul(config.model, kMaxModelBytes) ||
        !IsSafeUtf8NoNul(config.system_prompt, kMaxSystemPromptBytes)) {
        return std::unexpected(Error{
            "tenant.config.invalid_value",
            "persisted config snapshot contains invalid text"
        });
    }
    const auto& attrs = obj.at("attributes");
    if (attrs.size() > kMaxConfigAttributes) {
        return std::unexpected(Error{
            "tenant.config.invalid_value",
            "persisted config snapshot exceeds attribute limit"
        });
    }
    for (auto it = attrs.begin(); it != attrs.end(); ++it) {
        if (!it.value().is_string() ||
            it.key().empty() ||
            it.key().size() > kMaxAttributeKeyBytes ||
            HasAsciiControl(it.key()) ||
            !lubancode::platform::IsValidUtf8(it.key())) {
            return std::unexpected(Error{
                "tenant.config.invalid_value",
                "persisted config attribute key is invalid"
            });
        }
        const std::string val = it.value().get<std::string>();
        if (!IsSafeUtf8NoNul(val, kMaxAttributeValueBytes)) {
            return std::unexpected(Error{
                "tenant.config.invalid_value",
                "persisted config attribute value is invalid"
            });
        }
        config.attributes.emplace(it.key(), val);
    }

    const std::string expected_sha = ComputeEffectiveConfigSha256(config);
    if (!IsLowerHexDigest(config.snapshot_sha256, storage::v1::kMaxSha256HexBytes) ||
        config.snapshot_sha256 != expected_sha) {
        return std::unexpected(Error{
            "tenant.config.checksum_mismatch",
            "persisted config snapshot SHA-256 verification failed"
        });
    }
    return config;
}

struct SessionMeta {
    tenant::v1::TenantSessionInfo info;
    bool write_sealed = false;
    std::string seal_reason;
    bool single_tenant_admin_check = false;
};

Result<void> WriteSessionMetaAtomic(const fs::path& session_dir, const SessionMeta& meta) {
    const fs::path meta_path = session_dir / kSessionMetaFileName;
    if (auto ok = CheckSafeExistingRegularFile(meta_path, kSessionMetaFileName); !ok) {
        return ok;
    }
    const Json doc = {
        {"schemaVersion", 1},
        {"tenantId", meta.info.tenant_id},
        {"projectId", meta.info.project_id},
        {"workspaceKey", meta.info.workspace_key},
        {"sessionId", meta.info.session_id},
        {"initiatingUserId", meta.info.initiating_user_id},
        {"projectBindingVersion", meta.info.project_binding_version},
        {"config", ConfigSnapshotToJson(meta.info.config)},
        {"closed", meta.info.closed},
        {"nextJournalSeq", meta.info.next_journal_seq},
        {"createdAtMs", meta.info.created_at_ms},
        {"writeSealed", meta.write_sealed},
        {"sealReason", meta.seal_reason},
        {"singleTenantAdminCheck", meta.single_tenant_admin_check}
    };
    auto write = lubancode::platform::AtomicWriteFile(
        lubancode::platform::FileIoPath(meta_path),
        doc.dump(),
        lubancode::platform::WriteDurability::ProcessCrashDurability);
    if (!write) {
        if (write.error().outcome == lubancode::platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
            return std::unexpected(Error{
                "tenant.meta.durability_unconfirmed",
                write.error().message
            });
        }
        return std::unexpected(Error{
            "tenant.meta.write_failed",
            write.error().message
        });
    }
    return {};
}

Result<SessionMeta> ReadSessionMeta(const fs::path& session_dir) {
    const fs::path meta_path = session_dir / kSessionMetaFileName;
    if (auto ok = CheckSafeExistingRegularFile(meta_path, kSessionMetaFileName); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(lubancode::platform::FileIoPath(meta_path), ec)) || ec) {
        return std::unexpected(Error{
            "tenant.session.not_found",
            "session metadata file does not exist"
        });
    }
    auto bytes = lubancode::platform::ReadBoundedRegularFile(
        lubancode::platform::FileIoPath(meta_path),
        kMaxMetaJsonBytes);
    if (!bytes) {
        return std::unexpected(Error{
            "tenant.meta.read_failed",
            bytes.error()
        });
    }
    const auto doc = Json::parse(*bytes, nullptr, false);
    if (!doc.is_object() ||
        !doc.contains("schemaVersion") || !doc.at("schemaVersion").is_number_unsigned() ||
        doc.at("schemaVersion").get<std::uint64_t>() != 1 ||
        !doc.contains("tenantId") || !doc.at("tenantId").is_string() ||
        !doc.contains("projectId") || !doc.at("projectId").is_string() ||
        !doc.contains("workspaceKey") || !doc.at("workspaceKey").is_string() ||
        !doc.contains("sessionId") || !doc.at("sessionId").is_string() ||
        !doc.contains("initiatingUserId") || !doc.at("initiatingUserId").is_string() ||
        !doc.contains("projectBindingVersion") || !doc.at("projectBindingVersion").is_number_unsigned() ||
        !doc.contains("config") || !doc.at("config").is_object() ||
        !doc.contains("closed") || !doc.at("closed").is_boolean() ||
        !doc.contains("nextJournalSeq") || !doc.at("nextJournalSeq").is_number_unsigned() ||
        !doc.contains("createdAtMs") || !doc.at("createdAtMs").is_number_unsigned()) {
        return std::unexpected(Error{
            "tenant.meta.invalid_shape",
            "session metadata has an invalid JSON shape"
        });
    }
    auto config = ConfigSnapshotFromJson(doc.at("config"));
    if (!config) {
        return std::unexpected(std::move(config.error()));
    }
    SessionMeta meta;
    meta.info.tenant_id = doc.at("tenantId").get<std::string>();
    meta.info.project_id = doc.at("projectId").get<std::string>();
    meta.info.workspace_key = doc.at("workspaceKey").get<std::string>();
    meta.info.session_id = doc.at("sessionId").get<std::string>();
    meta.info.initiating_user_id = doc.at("initiatingUserId").get<std::string>();
    meta.info.project_binding_version = doc.at("projectBindingVersion").get<std::uint64_t>();
    meta.info.config = std::move(*config);
    meta.info.closed = doc.at("closed").get<bool>();
    meta.info.next_journal_seq = doc.at("nextJournalSeq").get<std::uint64_t>();
    meta.info.created_at_ms = doc.at("createdAtMs").get<std::uint64_t>();
    if (doc.contains("writeSealed") && doc.at("writeSealed").is_boolean()) {
        meta.write_sealed = doc.at("writeSealed").get<bool>();
    }
    if (doc.contains("sealReason") && doc.at("sealReason").is_string()) {
        meta.seal_reason = doc.at("sealReason").get<std::string>();
    }
    if (doc.contains("singleTenantAdminCheck") && doc.at("singleTenantAdminCheck").is_boolean()) {
        meta.single_tenant_admin_check = doc.at("singleTenantAdminCheck").get<bool>();
    }
    if (!ValidateTenantOpaqueId(meta.info.tenant_id, "tenant_id") ||
        !ValidateTenantOpaqueId(meta.info.project_id, "project_id") ||
        !ValidateTenantOpaqueId(meta.info.workspace_key, "workspace_key") ||
        !ValidateTenantOpaqueId(meta.info.session_id, "session_id") ||
        !ValidateTenantOpaqueId(meta.info.initiating_user_id, "initiating_user_id") ||
        meta.info.project_binding_version == 0) {
        return std::unexpected(Error{
            "tenant.meta.invalid_ownership",
            "session metadata contains invalid ownership fields"
        });
    }
    return meta;
}

Result<void> VerifyOwnershipMatch(
    const tenant::v1::TenantSessionInfo& info,
    const authorization::v1::ExecutionContext& ctx) {
    if (info.tenant_id != ctx.resource.tenant_id ||
        info.project_id != ctx.resource.project_id ||
        info.workspace_key != ctx.resource.workspace_key ||
        info.session_id != ctx.resource.session_id ||
        info.project_binding_version != ctx.project_binding_version) {
        return std::unexpected(Error{
            "tenant.ownership.mismatch",
            "stored session ownership does not match execution context"
        });
    }
    return {};
}

Result<authorization::v1::Decision> RequireAuthorized(
    const std::shared_ptr<authorization::v1::PolicyProvider>& policy,
    const authorization::v1::ExecutionContext& ctx,
    authorization::v1::Action action) {
    auto decision = authorization::v1::Authorize(policy, ctx, action);
    if (!decision) {
        return std::unexpected(std::move(decision.error()));
    }
    if (!decision->allowed) {
        return std::unexpected(Error{
            decision->reason_code.empty() ? "tenant.authorization.denied" : decision->reason_code,
            "authorization policy denied action"
        });
    }
    return decision;
}

class LocalFileJournalStore final : public storage::v1::JournalStore {
public:
    LocalFileJournalStore(fs::path session_dir, storage::v1::Scope scope)
        : session_dir_(std::move(session_dir)),
          journal_dir_(session_dir_ / "journal"),
          journal_path_(journal_dir_ / "records.jsonl"),
          scope_(std::move(scope)) {
        LoadExisting();
    }

    storage::v1::WriteReceipt Append(
        const storage::v1::JournalRecord& record,
        storage::v1::Durability required_durability) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                "storage.journal.closed",
                "journal store is closed");
        }
        if (indeterminate_) {
            return MakeFailureReceipt(
                storage::v1::CommitState::Indeterminate,
                "storage.journal.indeterminate_sealed",
                "journal store is sealed after an indeterminate write");
        }
        if (!init_error_.code.empty()) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                init_error_.code,
                init_error_.message);
        }
        auto atomic_durability = MapAtomicDurability(required_durability);
        if (!atomic_durability) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(atomic_durability.error().code),
                std::move(atomic_durability.error().message));
        }
        const storage::v1::JournalReadLimits write_limits{};
        if (auto ok = ValidateJournalRecord(record, write_limits); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }

        storage::v1::JournalRecord stored = record;
        stored.sequence = head_sequence_ + 1;
        stored.bytes = stored.payload_json.size();
        if (stored.timestamp_ms == 0) {
            stored.timestamp_ms = NowEpochMsInt64();
        }
        if (stored.sha256.empty()) {
            stored.sha256 = lubancode::platform::Sha256Hex(stored.payload_json);
        }

        const Json row = {
            {"sequence", stored.sequence},
            {"streamId", stored.stream_id},
            {"kind", stored.kind},
            {"timestampMs", stored.timestamp_ms},
            {"payloadJson", stored.payload_json},
            {"sha256", stored.sha256},
            {"bytes", stored.bytes}
        };
        const std::string line = row.dump() + "\n";
        if (raw_bytes_.size() > storage::v1::kDefaultMaxJournalBytes ||
            line.size() > storage::v1::kDefaultMaxJournalBytes - raw_bytes_.size()) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                "storage.journal.limit_exceeded",
                "journal would exceed default byte cap");
        }

        if (auto ok = CheckSafeExistingDirectory(session_dir_, "session"); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        if (auto ok = EnsureSafeDirectory(journal_dir_, "journal", false); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        if (auto ok = CheckSafeExistingRegularFile(journal_path_, "records.jsonl"); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }

        std::string next_raw = raw_bytes_ + line;
        auto write = lubancode::platform::AtomicWriteFile(
            lubancode::platform::FileIoPath(journal_path_),
            next_raw,
            *atomic_durability);
        if (!write) {
            if (write.error().outcome == lubancode::platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
                indeterminate_ = true;
                return MakeFailureReceipt(
                    storage::v1::CommitState::Indeterminate,
                    "storage.journal.durability_unconfirmed",
                    write.error().message);
            }
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                write.error().code,
                write.error().message);
        }

        head_sequence_ = stored.sequence;
        raw_bytes_ = std::move(next_raw);
        records_.push_back(stored);

        storage::v1::WriteReceipt receipt;
        receipt.state = storage::v1::CommitState::Committed;
        receipt.confirmed_durability =
            (write->outcome == lubancode::platform::WriteOutcome::CommittedDurable)
                ? storage::v1::Durability::ProcessCrash
                : storage::v1::Durability::Buffered;
        receipt.sequence = stored.sequence;
        receipt.sha256 = stored.sha256;
        receipt.bytes = stored.bytes;
        return receipt;
    }

    Result<storage::v1::JournalRangeResult> ReadRange(
        const storage::v1::JournalReadRange& range) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.journal.closed", "journal store is closed"});
        }
        if (!init_error_.code.empty()) {
            return std::unexpected(init_error_);
        }
        if (range.limits.max_records == 0 ||
            range.limits.max_bytes == 0 ||
            range.limits.max_record_bytes == 0 ||
            range.limits.max_record_bytes > range.limits.max_bytes) {
            return std::unexpected(Error{
                "storage.journal.invalid_limits",
                "journal read limits are invalid"
            });
        }
        if (range.to_sequence_exclusive != 0 &&
            range.to_sequence_exclusive < range.from_sequence) {
            return std::unexpected(Error{
                "storage.journal.invalid_range",
                "to_sequence_exclusive must be zero or >= from_sequence"
            });
        }
        if (!range.stream_id.empty() &&
            !IsSafeUtf8NoNul(range.stream_id, storage::v1::kMaxStreamIdBytes)) {
            return std::unexpected(Error{
                "storage.journal.invalid_stream",
                "stream_id must be valid UTF-8 within size limit"
            });
        }

        storage::v1::JournalRangeResult result;
        result.next_sequence = range.from_sequence;
        for (const auto& record : records_) {
            if (record.sequence < range.from_sequence) {
                continue;
            }
            if (range.to_sequence_exclusive != 0 &&
                record.sequence >= range.to_sequence_exclusive) {
                break;
            }
            if (!range.stream_id.empty() && record.stream_id != range.stream_id) {
                continue;
            }
            if (record.payload_json.size() > range.limits.max_record_bytes) {
                return std::unexpected(Error{
                    "storage.journal.record_too_large",
                    "stored record exceeds max_record_bytes"
                });
            }
            if (result.records.size() >= range.limits.max_records ||
                record.payload_json.size() > range.limits.max_bytes - result.total_bytes) {
                result.truncated = true;
                result.next_sequence = record.sequence;
                return result;
            }
            result.total_bytes += record.payload_json.size();
            result.next_sequence = record.sequence + 1;
            result.records.push_back(record);
        }
        return result;
    }

    Result<std::uint64_t> HeadSequence() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.journal.closed", "journal store is closed"});
        }
        if (!init_error_.code.empty()) {
            return std::unexpected(init_error_);
        }
        return head_sequence_;
    }

    Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!closed_) {
            closed_ = true;
            close_result_ = Result<void>{};
        }
        return close_result_;
    }

private:
    void LoadExisting() {
        if (auto ok = CheckSafeExistingDirectory(session_dir_, "session"); !ok) {
            init_error_ = std::move(ok.error());
            return;
        }
        if (auto ok = CheckSafeExistingDirectory(journal_dir_, "journal"); !ok) {
            init_error_ = std::move(ok.error());
            return;
        }
        if (auto ok = CheckSafeExistingRegularFile(journal_path_, "records.jsonl"); !ok) {
            init_error_ = std::move(ok.error());
            return;
        }
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(lubancode::platform::FileIoPath(journal_path_), ec)) || ec) {
            return;
        }
        auto bytes = lubancode::platform::ReadBoundedRegularFile(
            lubancode::platform::FileIoPath(journal_path_),
            storage::v1::kDefaultMaxJournalBytes);
        if (!bytes) {
            init_error_ = {"storage.journal.read_failed", bytes.error()};
            return;
        }
        if (bytes->empty()) {
            return;
        }
        std::size_t pos = 0;
        std::uint64_t expected_seq = 0;
        std::vector<storage::v1::JournalRecord> loaded;
        const storage::v1::JournalReadLimits limits{};
        while (pos < bytes->size()) {
            const auto nl = bytes->find('\n', pos);
            if (nl == std::string::npos) {
                init_error_ = {
                    "storage.journal.corrupt",
                    "journal file ends with a truncated line"
                };
                return;
            }
            const std::string line = bytes->substr(pos, nl - pos);
            pos = nl + 1;
            if (line.empty()) {
                init_error_ = {
                    "storage.journal.corrupt",
                    "journal file contains an empty line"
                };
                return;
            }
            const auto row = Json::parse(line, nullptr, false);
            if (!row.is_object() ||
                !row.contains("sequence") || !row.at("sequence").is_number_unsigned() ||
                !row.contains("streamId") || !row.at("streamId").is_string() ||
                !row.contains("kind") || !row.at("kind").is_string() ||
                !row.contains("timestampMs") || !row.at("timestampMs").is_number_integer() ||
                !row.contains("payloadJson") || !row.at("payloadJson").is_string() ||
                !row.contains("sha256") || !row.at("sha256").is_string() ||
                !row.contains("bytes") || !row.at("bytes").is_number_unsigned()) {
                init_error_ = {
                    "storage.journal.corrupt",
                    "journal record has an invalid JSON shape"
                };
                return;
            }
            storage::v1::JournalRecord rec;
            rec.sequence = row.at("sequence").get<std::uint64_t>();
            rec.stream_id = row.at("streamId").get<std::string>();
            rec.kind = row.at("kind").get<std::string>();
            rec.timestamp_ms = row.at("timestampMs").get<std::int64_t>();
            rec.payload_json = row.at("payloadJson").get<std::string>();
            rec.sha256 = row.at("sha256").get<std::string>();
            rec.bytes = row.at("bytes").get<std::uint64_t>();
            if (rec.sequence <= expected_seq) {
                init_error_ = {
                    "storage.journal.corrupt",
                    "journal sequence numbers are not strictly monotonic"
                };
                return;
            }
            if (rec.sha256.empty() || rec.bytes != rec.payload_json.size()) {
                init_error_ = {
                    "storage.journal.corrupt",
                    "journal record digest or byte length is invalid"
                };
                return;
            }
            if (auto ok = ValidateJournalRecord(rec, limits); !ok) {
                init_error_ = std::move(ok.error());
                return;
            }
            expected_seq = rec.sequence;
            loaded.push_back(std::move(rec));
        }
        raw_bytes_ = std::move(*bytes);
        records_ = std::move(loaded);
        head_sequence_ = expected_seq;
    }

    fs::path session_dir_;
    fs::path journal_dir_;
    fs::path journal_path_;
    storage::v1::Scope scope_;
    mutable std::mutex mutex_;
    std::string raw_bytes_;
    std::vector<storage::v1::JournalRecord> records_;
    std::uint64_t head_sequence_ = 0;
    bool closed_ = false;
    bool indeterminate_ = false;
    Error init_error_;
    Result<void> close_result_{};
};

class LocalFileBlobStore final : public storage::v1::BlobStore {
public:
    LocalFileBlobStore(fs::path session_dir, storage::v1::Scope scope, std::size_t max_blob_bytes)
        : session_dir_(std::move(session_dir)),
          blobs_dir_(session_dir_ / "blobs"),
          scope_(std::move(scope)),
          max_blob_bytes_(max_blob_bytes) {}

    storage::v1::WriteReceipt Put(const storage::v1::BlobPutRequest& request) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                "storage.blob.closed",
                "blob store is closed");
        }
        if (request.descriptor.scope != scope_) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                "storage.scope_mismatch",
                "blob scope does not match store owner scope");
        }
        auto atomic_durability = MapAtomicDurability(request.required_durability);
        if (!atomic_durability) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(atomic_durability.error().code),
                std::move(atomic_durability.error().message));
        }
        if (auto ok = ValidateBlobDescriptor(request.descriptor, max_blob_bytes_); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        if (request.bytes.size() > max_blob_bytes_) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                "storage.blob.too_large",
                "blob payload exceeds max_blob_bytes");
        }
        if (request.descriptor.bytes != request.bytes.size()) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                "storage.blob.size_mismatch",
                "descriptor byte count does not match payload size");
        }
        const std::string computed = lubancode::platform::Sha256Hex(request.bytes);
        if (computed != request.descriptor.sha256) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                "storage.blob.checksum_mismatch",
                "blob sha256 does not match payload bytes");
        }

        if (auto ok = CheckSafeExistingDirectory(session_dir_, "session"); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        if (auto ok = EnsureSafeDirectory(blobs_dir_, "blobs", false); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        const fs::path shard_dir = blobs_dir_ / computed.substr(0, 2);
        if (auto ok = EnsureSafeDirectory(shard_dir, "blob shard", false); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        const fs::path blob_path = shard_dir / (computed + ".blob");
        const fs::path meta_path = shard_dir / (computed + ".meta.json");
        if (auto ok = CheckSafeExistingRegularFile(blob_path, "blob file"); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }
        if (auto ok = CheckSafeExistingRegularFile(meta_path, "blob metadata"); !ok) {
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                std::move(ok.error().code),
                std::move(ok.error().message));
        }

        lubancode::platform::WriteOutcome final_outcome =
            lubancode::platform::WriteOutcome::CommittedDurable;
        auto blob_write = lubancode::platform::AtomicWriteFile(
            lubancode::platform::FileIoPath(blob_path),
            request.bytes,
            *atomic_durability);
        if (!blob_write) {
            if (blob_write.error().outcome ==
                lubancode::platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
                return MakeFailureReceipt(
                    storage::v1::CommitState::Indeterminate,
                    "storage.blob.durability_unconfirmed",
                    blob_write.error().message);
            }
            return MakeFailureReceipt(
                storage::v1::CommitState::NotCommitted,
                blob_write.error().code,
                blob_write.error().message);
        }
        final_outcome = blob_write->outcome;

        const Json meta_json = {
            {"sha256", computed},
            {"bytes", request.bytes.size()},
            {"mediaType", request.descriptor.media_type},
            {"metadataJson", request.descriptor.metadata_json},
            {"createdAtMs", NowEpochMsInt64()}
        };
        auto meta_write = lubancode::platform::AtomicWriteFile(
            lubancode::platform::FileIoPath(meta_path),
            meta_json.dump(),
            *atomic_durability);
        if (!meta_write) {
            if (meta_write.error().outcome ==
                lubancode::platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
                return MakeFailureReceipt(
                    storage::v1::CommitState::Indeterminate,
                    "storage.blob.durability_unconfirmed",
                    meta_write.error().message);
            }
            return MakeFailureReceipt(
                storage::v1::CommitState::Indeterminate,
                "storage.blob.meta_write_failed",
                meta_write.error().message);
        }

        storage::v1::WriteReceipt receipt;
        receipt.state = storage::v1::CommitState::Committed;
        receipt.confirmed_durability =
            (final_outcome == lubancode::platform::WriteOutcome::CommittedDurable &&
             meta_write->outcome == lubancode::platform::WriteOutcome::CommittedDurable)
                ? storage::v1::Durability::ProcessCrash
                : storage::v1::Durability::Buffered;
        receipt.sha256 = computed;
        receipt.bytes = request.bytes.size();
        return receipt;
    }

    Result<std::string> Get(
        const storage::v1::BlobDescriptor& descriptor,
        std::size_t byte_cap) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        const fs::path shard_dir = blobs_dir_ / descriptor.sha256.substr(0, 2);
        const fs::path blob_path = shard_dir / (descriptor.sha256 + ".blob");
        if (auto ok = CheckSafeExistingDirectory(session_dir_, "session"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (auto ok = CheckSafeExistingDirectory(blobs_dir_, "blobs"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (auto ok = CheckSafeExistingDirectory(shard_dir, "blob shard"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (auto ok = CheckSafeExistingRegularFile(blob_path, "blob file"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(lubancode::platform::FileIoPath(blob_path), ec)) || ec) {
            return std::unexpected(Error{"storage.blob.not_found", "blob not found"});
        }
        const std::size_t effective_cap = (std::min)(byte_cap, max_blob_bytes_);
        auto bytes = lubancode::platform::ReadBoundedRegularFile(
            lubancode::platform::FileIoPath(blob_path),
            effective_cap);
        if (!bytes) {
            if (bytes.error() == "read.limit_exceeded") {
                return std::unexpected(Error{
                    "storage.blob.too_large",
                    "blob payload exceeds caller byte_cap"
                });
            }
            return std::unexpected(Error{"storage.blob.read_failed", bytes.error()});
        }
        if (descriptor.bytes != 0 && bytes->size() != descriptor.bytes) {
            return std::unexpected(Error{
                "storage.blob.size_mismatch",
                "stored blob size does not match descriptor"
            });
        }
        if (lubancode::platform::Sha256Hex(*bytes) != descriptor.sha256) {
            return std::unexpected(Error{
                "storage.blob.checksum_mismatch",
                "stored blob failed SHA-256 verification"
            });
        }
        return std::move(*bytes);
    }

    Result<storage::v1::BlobMetadata> Head(
        const storage::v1::BlobDescriptor& descriptor) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        const fs::path shard_dir = blobs_dir_ / descriptor.sha256.substr(0, 2);
        const fs::path blob_path = shard_dir / (descriptor.sha256 + ".blob");
        const fs::path meta_path = shard_dir / (descriptor.sha256 + ".meta.json");
        if (auto ok = CheckSafeExistingDirectory(session_dir_, "session"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (auto ok = CheckSafeExistingDirectory(blobs_dir_, "blobs"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (auto ok = CheckSafeExistingDirectory(shard_dir, "blob shard"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (auto ok = CheckSafeExistingRegularFile(blob_path, "blob file"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        storage::v1::BlobMetadata meta;
        meta.descriptor = descriptor;
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(lubancode::platform::FileIoPath(blob_path), ec)) || ec) {
            return meta;
        }
        meta.exists = true;
        if (CheckSafeExistingRegularFile(meta_path, "blob metadata")) {
            auto raw = lubancode::platform::ReadBoundedRegularFile(
                lubancode::platform::FileIoPath(meta_path),
                storage::v1::kMaxMetadataJsonBytes + 4096);
            if (raw) {
                const auto parsed = Json::parse(*raw, nullptr, false);
                if (parsed.is_object()) {
                    if (parsed.contains("bytes") && parsed.at("bytes").is_number_unsigned()) {
                        meta.descriptor.bytes = parsed.at("bytes").get<std::uint64_t>();
                    }
                    if (parsed.contains("mediaType") && parsed.at("mediaType").is_string()) {
                        meta.descriptor.media_type = parsed.at("mediaType").get<std::string>();
                    }
                    if (parsed.contains("metadataJson") && parsed.at("metadataJson").is_string()) {
                        meta.descriptor.metadata_json = parsed.at("metadataJson").get<std::string>();
                    }
                    if (parsed.contains("createdAtMs") && parsed.at("createdAtMs").is_number_integer()) {
                        meta.created_at_ms = parsed.at("createdAtMs").get<std::int64_t>();
                    }
                }
            }
        }
        return meta;
    }

    Result<void> Delete(const storage::v1::BlobDescriptor& descriptor) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return std::unexpected(Error{"storage.blob.closed", "blob store is closed"});
        }
        if (descriptor.scope != scope_) {
            return std::unexpected(Error{
                "storage.scope_mismatch",
                "blob scope does not match store owner scope"
            });
        }
        if (auto ok = ValidateBlobDescriptor(descriptor, max_blob_bytes_); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        const fs::path shard_dir = blobs_dir_ / descriptor.sha256.substr(0, 2);
        const fs::path blob_path = shard_dir / (descriptor.sha256 + ".blob");
        const fs::path meta_path = shard_dir / (descriptor.sha256 + ".meta.json");
        if (auto ok = CheckSafeExistingDirectory(blobs_dir_, "blobs"); !ok) {
            return ok;
        }
        if (auto ok = CheckSafeExistingDirectory(shard_dir, "blob shard"); !ok) {
            return ok;
        }
        if (auto ok = CheckSafeExistingRegularFile(blob_path, "blob file"); !ok) {
            return ok;
        }
        if (auto ok = CheckSafeExistingRegularFile(meta_path, "blob metadata"); !ok) {
            return ok;
        }
        std::error_code ec;
        fs::remove(lubancode::platform::FileIoPath(blob_path), ec);
        if (ec) {
            return std::unexpected(Error{"storage.blob.delete_failed", ec.message()});
        }
        ec.clear();
        fs::remove(lubancode::platform::FileIoPath(meta_path), ec);
        if (ec) {
            return std::unexpected(Error{"storage.blob.delete_failed", ec.message()});
        }
        return {};
    }

    Result<void> CloseChecked() override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!closed_) {
            closed_ = true;
            close_result_ = Result<void>{};
        }
        return close_result_;
    }

private:
    fs::path session_dir_;
    fs::path blobs_dir_;
    storage::v1::Scope scope_;
    std::size_t max_blob_bytes_ = storage::v1::kDefaultMaxBlobBytes;
    mutable std::mutex mutex_;
    bool closed_ = false;
    Result<void> close_result_{};
};

struct BlobIndexEntry {
    std::string sha256;
    std::uint64_t bytes = 0;
};

struct SessionEntry {
    std::mutex mutex;
    fs::path session_dir;
    storage::v1::Scope store_scope;
    tenant::v1::TenantSessionInfo info;
    bool write_sealed = false;
    std::string seal_reason;
    bool single_tenant_admin_check = false;
    std::uint64_t last_journal_seq = 0;
    std::unique_ptr<storage::v1::JournalStore> journal_store;
    std::unique_ptr<storage::v1::BlobStore> blob_store;
    std::map<std::string, tenant::v1::TenantOperationRecord> operations;
    std::map<std::string, std::string> client_key_to_operation;
    std::map<std::string, BlobIndexEntry> blob_index;
    std::map<std::string, tenant::v1::TenantApprovalRecord> approvals;
    Result<void> close_result{};
};

Result<void> ReplayJournalIntoSession(
    storage::v1::JournalStore& journal,
    const authorization::v1::ExecutionContext& ctx,
    SessionEntry& entry,
    bool& saw_opened_header) {
    saw_opened_header = false;
    std::uint64_t from_seq = 1;
    std::uint64_t last_seq = 0;
    std::size_t total_records = 0;
    std::size_t total_bytes = 0;

    for (;;) {
        storage::v1::JournalReadRange range;
        range.stream_id = kJournalStreamId;
        range.from_sequence = from_seq;
        auto page = journal.ReadRange(range);
        if (!page) {
            return std::unexpected(std::move(page.error()));
        }
        for (const auto& rec : page->records) {
            if (rec.sequence <= last_seq) {
                return std::unexpected(Error{
                    "tenant.journal.non_monotonic",
                    "journal replay encountered non-monotonic sequence number"
                });
            }
            if (++total_records > kMaxReplayRecords) {
                return std::unexpected(Error{
                    "tenant.journal.replay_limit_exceeded",
                    "journal replay exceeded record cap"
                });
            }
            if (rec.payload_json.size() > kMaxReplayTotalBytes - total_bytes) {
                return std::unexpected(Error{
                    "tenant.journal.replay_limit_exceeded",
                    "journal replay exceeded byte cap"
                });
            }
            total_bytes += rec.payload_json.size();
            if (rec.sha256.empty() ||
                lubancode::platform::Sha256Hex(rec.payload_json) != rec.sha256) {
                return std::unexpected(Error{
                    "tenant.journal.checksum_mismatch",
                    "journal record failed SHA-256 verification during replay"
                });
            }
            const auto payload = Json::parse(rec.payload_json, nullptr, false);
            if (!payload.is_object()) {
                return std::unexpected(Error{
                    "tenant.journal.invalid_payload",
                    "journal record payload is not a JSON object"
                });
            }

            if (rec.kind == "session.opened") {
                if (saw_opened_header) {
                    return std::unexpected(Error{
                        "tenant.journal.duplicate_header",
                        "journal contains multiple session.opened headers"
                    });
                }
                if (!payload.contains("tenantId") || !payload.at("tenantId").is_string() ||
                    !payload.contains("projectId") || !payload.at("projectId").is_string() ||
                    !payload.contains("workspaceKey") || !payload.at("workspaceKey").is_string() ||
                    !payload.contains("sessionId") || !payload.at("sessionId").is_string() ||
                    !payload.contains("initiatingUserId") || !payload.at("initiatingUserId").is_string() ||
                    !payload.contains("projectBindingVersion") || !payload.at("projectBindingVersion").is_number_unsigned() ||
                    !payload.contains("createdAtMs") || !payload.at("createdAtMs").is_number_unsigned() ||
                    !payload.contains("config") || !payload.at("config").is_object()) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_header",
                        "session.opened header has an invalid shape"
                    });
                }
                auto config = ConfigSnapshotFromJson(payload.at("config"));
                if (!config) {
                    return std::unexpected(std::move(config.error()));
                }
                tenant::v1::TenantSessionInfo header_info;
                header_info.tenant_id = payload.at("tenantId").get<std::string>();
                header_info.project_id = payload.at("projectId").get<std::string>();
                header_info.workspace_key = payload.at("workspaceKey").get<std::string>();
                header_info.session_id = payload.at("sessionId").get<std::string>();
                header_info.initiating_user_id = payload.at("initiatingUserId").get<std::string>();
                header_info.project_binding_version = payload.at("projectBindingVersion").get<std::uint64_t>();
                header_info.created_at_ms = payload.at("createdAtMs").get<std::uint64_t>();
                header_info.config = std::move(*config);
                if (auto ok = VerifyOwnershipMatch(header_info, ctx); !ok) {
                    return ok;
                }
                entry.info = std::move(header_info);
                if (payload.contains("singleTenantAdminCheck") &&
                    payload.at("singleTenantAdminCheck").is_boolean()) {
                    entry.single_tenant_admin_check = payload.at("singleTenantAdminCheck").get<bool>();
                }
                saw_opened_header = true;
            } else if (!saw_opened_header) {
                return std::unexpected(Error{
                    "tenant.journal.missing_header",
                    "journal record appeared before session.opened header"
                });
            } else if (rec.kind == "operation.submitted") {
                if (!payload.contains("operationId") || !payload.at("operationId").is_string() ||
                    !payload.contains("clientOperationId") || !payload.at("clientOperationId").is_string() ||
                    !payload.contains("payloadSha256") || !payload.at("payloadSha256").is_string()) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "operation.submitted record has an invalid shape"
                    });
                }
                tenant::v1::TenantOperationRecord op;
                op.operation_id = payload.at("operationId").get<std::string>();
                op.client_operation_id = payload.at("clientOperationId").get<std::string>();
                op.payload_sha256 = payload.at("payloadSha256").get<std::string>();
                op.state = tenant::v1::kOperationStateAccepted;
                op.seq = rec.sequence;
                if (entry.operations.contains(op.operation_id)) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "duplicate operation.submitted record in journal"
                    });
                }
                if (!op.client_operation_id.empty()) {
                    if (entry.client_key_to_operation.contains(op.client_operation_id)) {
                        return std::unexpected(Error{
                            "tenant.journal.invalid_payload",
                            "duplicate clientOperationId in journal"
                        });
                    }
                    entry.client_key_to_operation[op.client_operation_id] = op.operation_id;
                }
                entry.operations[op.operation_id] = std::move(op);
            } else if (rec.kind == "operation.committed") {
                if (!payload.contains("operationId") || !payload.at("operationId").is_string()) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "operation.committed record has an invalid shape"
                    });
                }
                const auto op_id = payload.at("operationId").get<std::string>();
                auto it = entry.operations.find(op_id);
                if (it == entry.operations.end() ||
                    it->second.state != tenant::v1::kOperationStateAccepted) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "operation.committed does not follow an accepted operation"
                    });
                }
                it->second.state = tenant::v1::kOperationStateCommitted;
                it->second.seq = rec.sequence;
                if (payload.contains("summary") && payload.at("summary").is_string()) {
                    it->second.summary = payload.at("summary").get<std::string>();
                }
                if (payload.contains("resultBlobSha256") && payload.at("resultBlobSha256").is_string()) {
                    it->second.result_blob_sha256 = payload.at("resultBlobSha256").get<std::string>();
                }
            } else if (rec.kind == "operation.cancelled") {
                if (!payload.contains("operationId") || !payload.at("operationId").is_string()) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "operation.cancelled record has an invalid shape"
                    });
                }
                const auto op_id = payload.at("operationId").get<std::string>();
                auto it = entry.operations.find(op_id);
                if (it == entry.operations.end() ||
                    it->second.state != tenant::v1::kOperationStateAccepted) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "operation.cancelled does not follow an accepted operation"
                    });
                }
                it->second.state = tenant::v1::kOperationStateCancelled;
                it->second.seq = rec.sequence;
                if (payload.contains("reason") && payload.at("reason").is_string()) {
                    it->second.summary = payload.at("reason").get<std::string>();
                }
            } else if (rec.kind == "blob.stored") {
                if (!payload.contains("blobId") || !payload.at("blobId").is_string() ||
                    !payload.contains("sha256") || !payload.at("sha256").is_string() ||
                    !payload.contains("bytes") || !payload.at("bytes").is_number_unsigned()) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "blob.stored record has an invalid shape"
                    });
                }
                entry.blob_index[payload.at("blobId").get<std::string>()] = {
                    payload.at("sha256").get<std::string>(),
                    payload.at("bytes").get<std::uint64_t>()
                };
            } else if (rec.kind == "approval.requested") {
                if (!payload.contains("requestId") || !payload.at("requestId").is_string() ||
                    !payload.contains("toolName") || !payload.at("toolName").is_string() ||
                    !payload.contains("argumentsSha256") || !payload.at("argumentsSha256").is_string()) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "approval.requested record has an invalid shape"
                    });
                }
                tenant::v1::TenantApprovalRecord approval;
                approval.request_id = payload.at("requestId").get<std::string>();
                approval.session_id = entry.info.session_id;
                approval.tool_name = payload.at("toolName").get<std::string>();
                approval.arguments_sha256 = payload.at("argumentsSha256").get<std::string>();
                approval.state = tenant::v1::kApprovalStatePending;
                if (entry.approvals.contains(approval.request_id)) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "duplicate approval.requested record in journal"
                    });
                }
                entry.approvals[approval.request_id] = std::move(approval);
            } else if (rec.kind == "approval.resolved") {
                if (!payload.contains("requestId") || !payload.at("requestId").is_string() ||
                    !payload.contains("state") || !payload.at("state").is_string()) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "approval.resolved record has an invalid shape"
                    });
                }
                const auto req_id = payload.at("requestId").get<std::string>();
                auto it = entry.approvals.find(req_id);
                if (it == entry.approvals.end() ||
                    it->second.state != tenant::v1::kApprovalStatePending) {
                    return std::unexpected(Error{
                        "tenant.journal.invalid_payload",
                        "approval.resolved does not follow a pending approval request"
                    });
                }
                it->second.state = payload.at("state").get<std::string>();
                if (payload.contains("decidedByUserId") && payload.at("decidedByUserId").is_string()) {
                    it->second.decided_by_user_id = payload.at("decidedByUserId").get<std::string>();
                }
                if (payload.contains("reason") && payload.at("reason").is_string()) {
                    it->second.reason = payload.at("reason").get<std::string>();
                }
            }
            last_seq = rec.sequence;
        }
        if (!page->truncated) {
            break;
        }
        if (page->next_sequence <= from_seq) {
            return std::unexpected(Error{
                "tenant.journal.replay_stuck",
                "journal store returned truncated page without advancing next_sequence"
            });
        }
        from_seq = page->next_sequence;
    }

    entry.last_journal_seq = last_seq;
    entry.info.next_journal_seq = last_seq + 1;
    return {};
}

void CloseStoresBestEffort(
    std::unique_ptr<storage::v1::JournalStore>& journal,
    std::unique_ptr<storage::v1::BlobStore>& blobs,
    Result<void>& first_error) noexcept {
    if (journal) {
        try {
            auto res = journal->CloseChecked();
            if (!res && first_error.has_value()) {
                first_error = std::move(res);
            }
        } catch (const std::exception& ex) {
            if (first_error.has_value()) {
                first_error = std::unexpected(Error{"storage.journal.close_threw", ex.what()});
            }
        } catch (...) {
            if (first_error.has_value()) {
                first_error = std::unexpected(Error{
                    "storage.journal.close_threw",
                    "journal store threw during CloseChecked"
                });
            }
        }
        journal.reset();
    }
    if (blobs) {
        try {
            auto res = blobs->CloseChecked();
            if (!res && first_error.has_value()) {
                first_error = std::move(res);
            }
        } catch (const std::exception& ex) {
            if (first_error.has_value()) {
                first_error = std::unexpected(Error{"storage.blob.close_threw", ex.what()});
            }
        } catch (...) {
            if (first_error.has_value()) {
                first_error = std::unexpected(Error{
                    "storage.blob.close_threw",
                    "blob store threw during CloseChecked"
                });
            }
        }
        blobs.reset();
    }
}

} // namespace

Result<void> ValidateTenantOpaqueId(const std::string& value, const char* field_name) {
    if (value.empty() ||
        value.size() > kMaxOpaqueIdBytes ||
        HasAsciiControl(value) ||
        !lubancode::platform::IsValidUtf8(value)) {
        return std::unexpected(Error{
            "tenant.invalid_id",
            std::string(field_name) + " must be nonempty valid UTF-8 <= 512 bytes with no ASCII controls"
        });
    }
    return {};
}

Result<void> ValidateTenantConfigLayer(const tenant::v1::ConfigLayer& layer) {
    if (layer.model.has_value() && !IsSafeUtf8NoNul(*layer.model, kMaxModelBytes)) {
        return std::unexpected(Error{
            "tenant.config.invalid_model",
            "config model must be valid UTF-8 without NUL bytes within size limit"
        });
    }
    if (layer.system_prompt.has_value() &&
        !IsSafeUtf8NoNul(*layer.system_prompt, kMaxSystemPromptBytes)) {
        return std::unexpected(Error{
            "tenant.config.invalid_system_prompt",
            "config system_prompt must be valid UTF-8 without NUL bytes within size limit"
        });
    }
    if (layer.attributes.size() > kMaxConfigAttributes) {
        return std::unexpected(Error{
            "tenant.config.too_many_attributes",
            "config attributes exceed maximum count"
        });
    }
    for (const auto& [k, v] : layer.attributes) {
        if (k.empty() ||
            k.size() > kMaxAttributeKeyBytes ||
            HasAsciiControl(k) ||
            !lubancode::platform::IsValidUtf8(k)) {
            return std::unexpected(Error{
                "tenant.config.invalid_attribute_key",
                "config attribute key must be nonempty valid UTF-8 without ASCII controls"
            });
        }
        if (!IsSafeUtf8NoNul(v, kMaxAttributeValueBytes)) {
            return std::unexpected(Error{
                "tenant.config.invalid_attribute_value",
                "config attribute value must be valid UTF-8 without NUL bytes within size limit"
            });
        }
    }
    return {};
}

std::string ComputeEffectiveConfigSha256(const tenant::v1::EffectiveConfigSnapshot& snapshot) {
    lubancode::platform::Sha256Stream stream;
    stream.Update("lubancore.tenant.config.v1\n");
    AppendLengthPrefixed(stream, snapshot.model);
    AppendLengthPrefixed(stream, snapshot.system_prompt);
    stream.Update(std::to_string(snapshot.max_turn_tokens));
    stream.Update("\n");
    stream.Update(snapshot.allow_full_tool_results ? "1\n" : "0\n");
    stream.Update(std::to_string(snapshot.attributes.size()));
    stream.Update("\n");
    for (const auto& [k, v] : snapshot.attributes) {
        AppendLengthPrefixed(stream, k);
        AppendLengthPrefixed(stream, v);
    }
    return stream.FinalHex();
}

std::string OpaqueTenantDirId(std::string_view tenant_id) {
    return "tenant-" + lubancode::platform::Sha256Hex(tenant_id);
}

std::string OpaqueWorkspaceDirId(std::string_view project_id, std::string_view workspace_key) {
    lubancode::platform::Sha256Stream stream;
    AppendLengthPrefixed(stream, project_id);
    AppendLengthPrefixed(stream, workspace_key);
    return "ws-" + stream.FinalHex();
}

std::string OpaqueSessionDirId(std::string_view session_id) {
    return "sess-" + lubancode::platform::Sha256Hex(session_id);
}

storage::v1::Scope MakeIsolatedStorageScope(const authorization::v1::ResourceScope& resource) {
    lubancode::platform::Sha256Stream ws_stream;
    AppendLengthPrefixed(ws_stream, resource.tenant_id);
    AppendLengthPrefixed(ws_stream, resource.project_id);
    AppendLengthPrefixed(ws_stream, resource.workspace_key);
    return {
        "ws-" + ws_stream.FinalHex(),
        OpaqueSessionDirId(resource.session_id)
    };
}

} // namespace lubancore::detail

namespace lubancore::tenant::v1 {

EffectiveConfigSnapshot MergeConfigLayers(
    const ConfigLayer& global,
    const ConfigLayer& tenant,
    const ConfigLayer& project,
    const ConfigLayer& session_override,
    std::uint64_t frozen_at_ms) {
    EffectiveConfigSnapshot result;
    result.frozen_at_ms = frozen_at_ms;
    const ConfigLayer* layers[] = {&global, &tenant, &project, &session_override};
    for (const auto* layer : layers) {
        if (layer->model.has_value()) {
            result.model = *layer->model;
        }
        if (layer->system_prompt.has_value()) {
            result.system_prompt = *layer->system_prompt;
        }
        if (layer->max_turn_tokens.has_value()) {
            result.max_turn_tokens = *layer->max_turn_tokens;
        }
        if (layer->allow_full_tool_results.has_value()) {
            result.allow_full_tool_results = *layer->allow_full_tool_results;
        }
        for (const auto& [k, v] : layer->attributes) {
            result.attributes[k] = v;
        }
    }
    result.snapshot_sha256 = detail::ComputeEffectiveConfigSha256(result);
    return result;
}

struct TenantScopedRuntime::Impl {
    std::filesystem::path managed_root;
    std::shared_ptr<authorization::v1::PolicyProvider> policy;
    JournalStoreFactory journal_store_factory;
    BlobStoreFactory blob_store_factory;
    bool enable_single_tenant_admin_check = false;

    mutable std::mutex runtime_mutex;
    ConfigLayer global_config;
    std::map<std::string, ConfigLayer> tenant_configs;
    std::map<detail::ProjectKey, ConfigLayer> project_configs;
    std::map<detail::SessionKey, std::shared_ptr<detail::SessionEntry>> sessions;
    std::set<detail::SessionKey> sealed_sessions;

    ~Impl() {
        std::vector<std::shared_ptr<detail::SessionEntry>> snapshot;
        {
            std::lock_guard<std::mutex> lock(runtime_mutex);
            for (auto& [key, entry] : sessions) {
                (void)key;
                snapshot.push_back(entry);
            }
        }
        for (auto& entry : snapshot) {
            std::lock_guard<std::mutex> lock(entry->mutex);
            if (!entry->info.closed) {
                detail::CloseStoresBestEffort(
                    entry->journal_store,
                    entry->blob_store,
                    entry->close_result);
                entry->info.closed = true;
            }
        }
    }

    Result<std::pair<
        std::unique_ptr<storage::v1::JournalStore>,
        std::unique_ptr<storage::v1::BlobStore>>>
    OpenStores(
        const authorization::v1::ResourceScope& scope,
        const std::filesystem::path& session_dir,
        storage::v1::Scope& out_store_scope) const {
        const std::string tenant_dir_id = detail::OpaqueTenantDirId(scope.tenant_id);
        const std::string namespace_root = lubancode::platform::PathToUtf8(session_dir);
        const storage::v1::Scope isolated_scope = detail::MakeIsolatedStorageScope(scope);
        storage::v1::Scope raw_scope{scope.workspace_key, scope.session_id};
        const bool raw_scope_valid = storage::v1::ValidateScope(raw_scope).has_value();

        std::unique_ptr<storage::v1::JournalStore> journal;
        std::unique_ptr<storage::v1::BlobStore> blobs;
        storage::v1::Scope journal_scope = isolated_scope;
        storage::v1::Scope blob_scope = isolated_scope;

        if (journal_store_factory) {
            if (raw_scope_valid) {
                journal_scope = raw_scope;
            }
            try {
                auto created = journal_store_factory(tenant_dir_id, scope, namespace_root);
                if (!created || !*created) {
                    return std::unexpected(created
                        ? Error{"tenant.storage.journal_factory_null", "journal store factory returned null"}
                        : std::move(created.error()));
                }
                journal = storage::v1::CreateCheckedJournalStore(std::move(*created), journal_scope);
            } catch (const std::exception& ex) {
                return std::unexpected(Error{"tenant.storage.journal_factory_threw", ex.what()});
            } catch (...) {
                return std::unexpected(Error{
                    "tenant.storage.journal_factory_threw",
                    "journal store factory threw an unknown exception"
                });
            }
        } else {
            journal = storage::v1::CreateCheckedJournalStore(
                std::make_unique<detail::LocalFileJournalStore>(session_dir, isolated_scope),
                isolated_scope);
        }

        if (blob_store_factory) {
            if (raw_scope_valid) {
                blob_scope = raw_scope;
            }
            try {
                auto created = blob_store_factory(tenant_dir_id, scope, namespace_root);
                if (!created || !*created) {
                    Result<void> ignore{};
                    std::unique_ptr<storage::v1::BlobStore> no_blobs;
                    detail::CloseStoresBestEffort(journal, no_blobs, ignore);
                    return std::unexpected(created
                        ? Error{"tenant.storage.blob_factory_null", "blob store factory returned null"}
                        : std::move(created.error()));
                }
                blobs = storage::v1::CreateCheckedBlobStore(
                    std::move(*created),
                    blob_scope,
                    storage::v1::kDefaultMaxBlobBytes);
            } catch (const std::exception& ex) {
                Result<void> ignore{};
                std::unique_ptr<storage::v1::BlobStore> no_blobs;
                detail::CloseStoresBestEffort(journal, no_blobs, ignore);
                return std::unexpected(Error{"tenant.storage.blob_factory_threw", ex.what()});
            } catch (...) {
                Result<void> ignore{};
                std::unique_ptr<storage::v1::BlobStore> no_blobs;
                detail::CloseStoresBestEffort(journal, no_blobs, ignore);
                return std::unexpected(Error{
                    "tenant.storage.blob_factory_threw",
                    "blob store factory threw an unknown exception"
                });
            }
        } else {
            blobs = storage::v1::CreateCheckedBlobStore(
                std::make_unique<detail::LocalFileBlobStore>(
                    session_dir,
                    isolated_scope,
                    storage::v1::kDefaultMaxBlobBytes),
                isolated_scope,
                storage::v1::kDefaultMaxBlobBytes);
        }

        out_store_scope = std::move(blob_scope);
        return std::make_pair(std::move(journal), std::move(blobs));
    }

    std::shared_ptr<detail::SessionEntry> FindSession(
        const authorization::v1::ResourceScope& scope) const {
        std::lock_guard<std::mutex> lock(runtime_mutex);
        const auto it = sessions.find(detail::MakeSessionKey(scope));
        return it == sessions.end() ? nullptr : it->second;
    }

    void MarkSealed(const detail::SessionKey& key, detail::SessionEntry& entry, std::string reason) {
        entry.write_sealed = true;
        entry.seal_reason = std::move(reason);
        {
            std::lock_guard<std::mutex> lock(runtime_mutex);
            sealed_sessions.insert(key);
        }
        detail::SessionMeta meta;
        meta.info = entry.info;
        meta.write_sealed = true;
        meta.seal_reason = entry.seal_reason;
        meta.single_tenant_admin_check = entry.single_tenant_admin_check;
        (void)detail::WriteSessionMetaAtomic(entry.session_dir, meta);
    }

    bool IsSealedKey(const detail::SessionKey& key) const {
        std::lock_guard<std::mutex> lock(runtime_mutex);
        return sealed_sessions.contains(key);
    }

    Result<storage::v1::WriteReceipt> AppendChecked(
        const detail::SessionKey& key,
        detail::SessionEntry& entry,
        const char* kind,
        const nlohmann::json& payload,
        std::string* out_error_code = nullptr) {
        storage::v1::JournalRecord rec;
        rec.stream_id = detail::kJournalStreamId;
        rec.kind = kind;
        rec.timestamp_ms = detail::NowEpochMsInt64();
        rec.payload_json = payload.dump();
        if (rec.payload_json.size() > storage::v1::kDefaultMaxJournalRecordBytes) {
            if (out_error_code) {
                *out_error_code = "tenant.journal.record_too_large";
            }
            return std::unexpected(Error{
                "tenant.journal.record_too_large",
                "serialized journal payload exceeds max record size"
            });
        }
        rec.sha256 = lubancode::platform::Sha256Hex(rec.payload_json);
        rec.bytes = rec.payload_json.size();

        auto receipt = entry.journal_store->Append(rec, storage::v1::Durability::ProcessCrash);
        if (receipt.state == storage::v1::CommitState::Committed) {
            if (receipt.sequence == 0 || receipt.sequence <= entry.last_journal_seq) {
                const std::string msg = "journal store returned non-monotonic or zero sequence";
                MarkSealed(key, entry, msg);
                if (out_error_code) {
                    *out_error_code = "tenant.journal.indeterminate";
                }
                return std::unexpected(Error{"tenant.journal.indeterminate", msg});
            }
            return receipt;
        }
        if (receipt.state == storage::v1::CommitState::Indeterminate) {
            const std::string msg = receipt.error.message.empty()
                ? "journal append outcome is indeterminate"
                : receipt.error.message;
            MarkSealed(key, entry, msg);
            if (out_error_code) {
                *out_error_code = "tenant.journal.indeterminate";
            }
            return std::unexpected(Error{"tenant.journal.indeterminate", msg});
        }
        const std::string code = receipt.error.code.empty()
            ? "tenant.journal.not_committed"
            : receipt.error.code;
        if (out_error_code) {
            *out_error_code = code;
        }
        return std::unexpected(Error{code, receipt.error.message});
    }
};

TenantScopedRuntime::TenantScopedRuntime(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

TenantScopedRuntime::~TenantScopedRuntime() = default;
TenantScopedRuntime::TenantScopedRuntime(TenantScopedRuntime&&) noexcept = default;
TenantScopedRuntime& TenantScopedRuntime::operator=(TenantScopedRuntime&&) noexcept = default;

Result<std::unique_ptr<TenantScopedRuntime>> TenantScopedRuntime::Create(
    TenantRuntimeOptions options) {
    if (!options.policy) {
        return std::unexpected(Error{
            "tenant.policy_missing",
            "TenantRuntimeOptions::policy must not be null (default-deny)"
        });
    }
    auto root = detail::NormalizeManagedRoot(options.managed_root);
    if (!root) {
        return std::unexpected(std::move(root.error()));
    }
    auto impl = std::make_unique<Impl>();
    impl->managed_root = std::move(*root);
    impl->policy = std::move(options.policy);
    impl->journal_store_factory = std::move(options.journal_store_factory);
    impl->blob_store_factory = std::move(options.blob_store_factory);
    impl->enable_single_tenant_admin_check = options.enable_single_tenant_admin_check;
    return std::unique_ptr<TenantScopedRuntime>(new TenantScopedRuntime(std::move(impl)));
}

Result<void> TenantScopedRuntime::SetGlobalConfig(ConfigLayer layer) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::ValidateTenantConfigLayer(layer); !ok) {
        return ok;
    }
    std::lock_guard<std::mutex> lock(impl_->runtime_mutex);
    impl_->global_config = std::move(layer);
    return {};
}

Result<void> TenantScopedRuntime::SetTenantConfig(const std::string& tenant_id, ConfigLayer layer) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::ValidateTenantOpaqueId(tenant_id, "tenant_id"); !ok) {
        return ok;
    }
    if (auto ok = detail::ValidateTenantConfigLayer(layer); !ok) {
        return ok;
    }
    std::lock_guard<std::mutex> lock(impl_->runtime_mutex);
    impl_->tenant_configs[tenant_id] = std::move(layer);
    return {};
}

Result<void> TenantScopedRuntime::SetProjectConfig(
    const std::string& tenant_id,
    const std::string& project_id,
    ConfigLayer layer) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::ValidateTenantOpaqueId(tenant_id, "tenant_id"); !ok) {
        return ok;
    }
    if (auto ok = detail::ValidateTenantOpaqueId(project_id, "project_id"); !ok) {
        return ok;
    }
    if (auto ok = detail::ValidateTenantConfigLayer(layer); !ok) {
        return ok;
    }
    std::lock_guard<std::mutex> lock(impl_->runtime_mutex);
    impl_->project_configs[{tenant_id, project_id}] = std::move(layer);
    return {};
}

Result<TenantSessionInfo> TenantScopedRuntime::OpenSession(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& session_id,
    ConfigLayer session_override,
    std::uint64_t now_ms) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::OpenSession); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(session_id, "session_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!ctx.resource.session_id.empty() && ctx.resource.session_id != session_id) {
        return std::unexpected(Error{
            "tenant.session_id_mismatch",
            "ctx.resource.session_id does not match requested session_id"
        });
    }
    if (auto ok = detail::ValidateTenantConfigLayer(session_override); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    authorization::v1::ResourceScope scope = ctx.resource;
    scope.session_id = session_id;
    const detail::SessionKey key = detail::MakeSessionKey(scope);

    ConfigLayer global_layer;
    ConfigLayer tenant_layer;
    ConfigLayer project_layer;
    {
        std::lock_guard<std::mutex> lock(impl_->runtime_mutex);
        if (impl_->sessions.contains(key)) {
            return std::unexpected(Error{
                "tenant.session.already_exists",
                "session already exists; use ResumeSession to reopen"
            });
        }
        global_layer = impl_->global_config;
        if (const auto it = impl_->tenant_configs.find(scope.tenant_id);
            it != impl_->tenant_configs.end()) {
            tenant_layer = it->second;
        }
        if (const auto it = impl_->project_configs.find({scope.tenant_id, scope.project_id});
            it != impl_->project_configs.end()) {
            project_layer = it->second;
        }
    }

    auto exists = detail::VerifyExistingSessionDirChain(
        impl_->managed_root,
        scope.tenant_id,
        scope.project_id,
        scope.workspace_key,
        scope.session_id);
    if (!exists) {
        return std::unexpected(std::move(exists.error()));
    }
    if (*exists) {
        const auto existing_dir = detail::BuildSessionDir(
            impl_->managed_root,
            scope.tenant_id,
            scope.project_id,
            scope.workspace_key,
            scope.session_id);
        const auto meta_path = existing_dir / detail::kSessionMetaFileName;
        std::error_code ec;
        if (std::filesystem::exists(
                std::filesystem::symlink_status(lubancode::platform::FileIoPath(meta_path), ec)) &&
            !ec) {
            return std::unexpected(Error{
                "tenant.session.already_exists",
                "session already exists on disk; use ResumeSession to reopen"
            });
        }
    }

    auto session_dir = detail::EnsureSafeSessionDirChain(impl_->managed_root, scope);
    if (!session_dir) {
        return std::unexpected(std::move(session_dir.error()));
    }

    const std::uint64_t created_ms = now_ms == 0 ? detail::NowEpochMsUint64() : now_ms;
    EffectiveConfigSnapshot frozen = MergeConfigLayers(
        global_layer,
        tenant_layer,
        project_layer,
        session_override,
        created_ms);

    storage::v1::Scope store_scope;
    auto stores = impl_->OpenStores(scope, *session_dir, store_scope);
    if (!stores) {
        return std::unexpected(std::move(stores.error()));
    }

    auto entry = std::make_shared<detail::SessionEntry>();
    entry->session_dir = *session_dir;
    entry->store_scope = std::move(store_scope);
    entry->single_tenant_admin_check = impl_->enable_single_tenant_admin_check;
    entry->journal_store = std::move(stores->first);
    entry->blob_store = std::move(stores->second);
    entry->info.tenant_id = scope.tenant_id;
    entry->info.project_id = scope.project_id;
    entry->info.workspace_key = scope.workspace_key;
    entry->info.session_id = scope.session_id;
    entry->info.initiating_user_id = ctx.request_actor.user_id;
    entry->info.project_binding_version = ctx.project_binding_version;
    entry->info.config = std::move(frozen);
    entry->info.closed = false;
    entry->info.next_journal_seq = 1;
    entry->info.created_at_ms = created_ms;

    const nlohmann::json opened_payload = {
        {"tenantId", entry->info.tenant_id},
        {"projectId", entry->info.project_id},
        {"workspaceKey", entry->info.workspace_key},
        {"sessionId", entry->info.session_id},
        {"initiatingUserId", entry->info.initiating_user_id},
        {"projectBindingVersion", entry->info.project_binding_version},
        {"createdAtMs", entry->info.created_at_ms},
        {"singleTenantAdminCheck", entry->single_tenant_admin_check},
        {"config", detail::ConfigSnapshotToJson(entry->info.config)}
    };

    auto head_before = entry->journal_store->HeadSequence();
    if (!head_before) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(std::move(head_before.error()));
    }
    if (*head_before != 0) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(Error{
            "tenant.session.already_exists",
            "journal store already contains records; use ResumeSession to reopen"
        });
    }

    auto receipt = impl_->AppendChecked(key, *entry, "session.opened", opened_payload);
    if (!receipt) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(std::move(receipt.error()));
    }

    entry->last_journal_seq = receipt->sequence;
    entry->info.next_journal_seq = receipt->sequence + 1;

    detail::SessionMeta meta;
    meta.info = entry->info;
    meta.single_tenant_admin_check = entry->single_tenant_admin_check;
    if (auto meta_ok = detail::WriteSessionMetaAtomic(*session_dir, meta); !meta_ok) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(std::move(meta_ok.error()));
    }

    {
        std::lock_guard<std::mutex> lock(impl_->runtime_mutex);
        auto [it, inserted] = impl_->sessions.emplace(key, entry);
        (void)it;
        if (!inserted) {
            Result<void> ignore{};
            detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
            return std::unexpected(Error{
                "tenant.session.already_exists",
                "session was opened concurrently"
            });
        }
    }
    return entry->info;
}

Result<TenantSessionInfo> TenantScopedRuntime::ResumeSession(
    const authorization::v1::ExecutionContext& ctx) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::ResumeSession); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);

    if (auto existing = impl_->FindSession(ctx.resource)) {
        std::lock_guard<std::mutex> lock(existing->mutex);
        if (auto ok = detail::VerifyOwnershipMatch(existing->info, ctx); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        if (!existing->info.closed) {
            return existing->info;
        }
    }

    auto exists = detail::VerifyExistingSessionDirChain(
        impl_->managed_root,
        ctx.resource.tenant_id,
        ctx.resource.project_id,
        ctx.resource.workspace_key,
        ctx.resource.session_id);
    if (!exists) {
        return std::unexpected(std::move(exists.error()));
    }
    if (!*exists) {
        return std::unexpected(Error{
            "tenant.session.not_found",
            "session directory does not exist"
        });
    }

    const auto session_dir = detail::BuildSessionDir(
        impl_->managed_root,
        ctx.resource.tenant_id,
        ctx.resource.project_id,
        ctx.resource.workspace_key,
        ctx.resource.session_id);
    auto meta = detail::ReadSessionMeta(session_dir);
    if (!meta) {
        return std::unexpected(std::move(meta.error()));
    }
    if (auto ok = detail::VerifyOwnershipMatch(meta->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    storage::v1::Scope store_scope;
    auto stores = impl_->OpenStores(ctx.resource, session_dir, store_scope);
    if (!stores) {
        return std::unexpected(std::move(stores.error()));
    }

    auto entry = std::make_shared<detail::SessionEntry>();
    entry->session_dir = session_dir;
    entry->store_scope = std::move(store_scope);
    entry->journal_store = std::move(stores->first);
    entry->blob_store = std::move(stores->second);
    entry->write_sealed = meta->write_sealed || impl_->IsSealedKey(key);
    entry->seal_reason = meta->seal_reason;
    entry->single_tenant_admin_check = meta->single_tenant_admin_check;

    bool saw_header = false;
    auto replay = detail::ReplayJournalIntoSession(*entry->journal_store, ctx, *entry, saw_header);
    if (!replay) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(std::move(replay.error()));
    }
    if (!saw_header) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(Error{
            "tenant.journal.missing_header",
            "journal does not contain a session.opened ownership header"
        });
    }
    if (entry->info.config.snapshot_sha256 != meta->info.config.snapshot_sha256 ||
        entry->info.initiating_user_id != meta->info.initiating_user_id ||
        entry->info.created_at_ms != meta->info.created_at_ms) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(Error{
            "tenant.ownership.mismatch",
            "journal header conflicts with session metadata"
        });
    }

    entry->info.closed = false;
    if (!entry->write_sealed) {
        const nlohmann::json resumed_payload = {
            {"resumedByUserId", ctx.request_actor.user_id},
            {"resumedAtMs", detail::NowEpochMsUint64()}
        };
        auto receipt = impl_->AppendChecked(key, *entry, "session.resumed", resumed_payload);
        if (!receipt) {
            Result<void> ignore{};
            detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
            return std::unexpected(std::move(receipt.error()));
        }
        entry->last_journal_seq = receipt->sequence;
        entry->info.next_journal_seq = receipt->sequence + 1;
    }

    detail::SessionMeta updated_meta;
    updated_meta.info = entry->info;
    updated_meta.write_sealed = entry->write_sealed;
    updated_meta.seal_reason = entry->seal_reason;
    updated_meta.single_tenant_admin_check = entry->single_tenant_admin_check;
    if (auto meta_ok = detail::WriteSessionMetaAtomic(session_dir, updated_meta); !meta_ok) {
        Result<void> ignore{};
        detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, ignore);
        return std::unexpected(std::move(meta_ok.error()));
    }

    {
        std::lock_guard<std::mutex> lock(impl_->runtime_mutex);
        impl_->sessions[key] = entry;
    }
    return entry->info;
}

Result<TenantSessionInfo> TenantScopedRuntime::ReadSession(
    const authorization::v1::ExecutionContext& ctx) const {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::ReadSession); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    if (auto entry = impl_->FindSession(ctx.resource)) {
        std::lock_guard<std::mutex> lock(entry->mutex);
        if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
        return entry->info;
    }

    auto exists = detail::VerifyExistingSessionDirChain(
        impl_->managed_root,
        ctx.resource.tenant_id,
        ctx.resource.project_id,
        ctx.resource.workspace_key,
        ctx.resource.session_id);
    if (!exists) {
        return std::unexpected(std::move(exists.error()));
    }
    if (!*exists) {
        return std::unexpected(Error{
            "tenant.session.not_found",
            "session does not exist"
        });
    }
    const auto session_dir = detail::BuildSessionDir(
        impl_->managed_root,
        ctx.resource.tenant_id,
        ctx.resource.project_id,
        ctx.resource.workspace_key,
        ctx.resource.session_id);
    auto meta = detail::ReadSessionMeta(session_dir);
    if (!meta) {
        return std::unexpected(std::move(meta.error()));
    }
    if (auto ok = detail::VerifyOwnershipMatch(meta->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    return meta->info;
}

Result<TenantSessionListPage> TenantScopedRuntime::ListProjectSessions(
    const authorization::v1::ExecutionContext& ctx,
    std::size_t limit,
    const std::string& cursor) const {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (limit == 0) {
        return std::unexpected(Error{
            "tenant.invalid_limit",
            "list limit must be strictly positive"
        });
    }
    if (auto ok = detail::ValidateTenantOpaqueId(ctx.request_actor.tenant_id, "actor.tenant_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(ctx.request_actor.user_id, "actor.user_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(ctx.request_actor.credential_id, "actor.credential_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(ctx.resource.tenant_id, "resource.tenant_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(ctx.resource.project_id, "resource.project_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(ctx.resource.workspace_key, "resource.workspace_key"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!ctx.resource.session_id.empty()) {
        if (auto ok = detail::ValidateTenantOpaqueId(ctx.resource.session_id, "resource.session_id"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
    }
    if (ctx.request_actor.tenant_id != ctx.resource.tenant_id) {
        return std::unexpected(Error{
            "sdk.authorization.cross_tenant",
            "cross-tenant project session listing denied"
        });
    }
    if (ctx.project_binding_version == 0) {
        return std::unexpected(Error{
            "sdk.authorization.binding_invalid",
            "project_binding_version must be strictly positive"
        });
    }

    std::map<std::string, TenantSessionInfo> candidates;

    auto dir_exists = detail::VerifyExistingSessionDirChain(
        impl_->managed_root,
        ctx.resource.tenant_id,
        ctx.resource.project_id,
        ctx.resource.workspace_key,
        {});
    if (!dir_exists) {
        return std::unexpected(std::move(dir_exists.error()));
    }
    if (*dir_exists) {
        const auto sessions_root = detail::BuildSessionsRootDir(
            impl_->managed_root,
            ctx.resource.tenant_id,
            ctx.resource.project_id,
            ctx.resource.workspace_key);
        std::error_code ec;
        const auto native_root = lubancode::platform::FileIoPath(sessions_root);
        auto it = std::filesystem::directory_iterator(native_root, ec);
        if (ec) {
            return std::unexpected(Error{
                "tenant.list.scan_failed",
                "failed to enumerate tenant session directory"
            });
        }
        for (const std::filesystem::directory_iterator end; it != end; it.increment(ec)) {
            if (ec) {
                return std::unexpected(Error{
                    "tenant.list.scan_failed",
                    "failed to enumerate tenant session directory"
                });
            }
            const auto entry_path = it->path();
            const std::string name = lubancode::platform::PathToUtf8(entry_path.filename());
            if (!name.starts_with("sess-")) {
                continue;
            }
            if (auto ok = detail::CheckSafeExistingDirectory(entry_path, "session"); !ok) {
                return std::unexpected(std::move(ok.error()));
            }
            const auto meta_path = entry_path / detail::kSessionMetaFileName;
            std::error_code meta_ec;
            if (!std::filesystem::exists(
                    std::filesystem::symlink_status(lubancode::platform::FileIoPath(meta_path), meta_ec)) ||
                meta_ec) {
                continue;
            }
            auto meta = detail::ReadSessionMeta(entry_path);
            if (!meta) {
                return std::unexpected(std::move(meta.error()));
            }
            if (meta->info.tenant_id != ctx.resource.tenant_id ||
                meta->info.project_id != ctx.resource.project_id ||
                meta->info.workspace_key != ctx.resource.workspace_key ||
                detail::OpaqueSessionDirId(meta->info.session_id) != name) {
                return std::unexpected(Error{
                    "tenant.ownership.mismatch",
                    "session metadata does not match directory tenant/project/workspace owner"
                });
            }
            candidates.emplace(meta->info.session_id, std::move(meta->info));
        }
        if (ec) {
            return std::unexpected(Error{
                "tenant.list.scan_failed",
                "failed to enumerate tenant session directory"
            });
        }
    }

    // Overlay live in-memory session state for matching (tenant, project, workspace).
    std::vector<std::shared_ptr<detail::SessionEntry>> mem_entries;
    {
        std::lock_guard<std::mutex> lock(impl_->runtime_mutex);
        for (const auto& [key, entry] : impl_->sessions) {
            if (std::get<0>(key) == ctx.resource.tenant_id &&
                std::get<1>(key) == ctx.resource.project_id &&
                std::get<2>(key) == ctx.resource.workspace_key) {
                mem_entries.push_back(entry);
            }
        }
    }
    for (const auto& entry : mem_entries) {
        std::lock_guard<std::mutex> lock(entry->mutex);
        candidates[entry->info.session_id] = entry->info;
    }

    // Authorize per session strictly before counting or paginating.
    std::vector<TenantSessionInfo> authorized;
    std::string first_deny_reason;
    for (auto& [session_id, info] : candidates) {
        authorization::v1::ExecutionContext session_ctx = ctx;
        session_ctx.resource.session_id = session_id;
        if (session_ctx.execution) {
            session_ctx.execution->resource = session_ctx.resource;
        }
        auto decision = authorization::v1::Authorize(
            impl_->policy,
            session_ctx,
            authorization::v1::Action::ReadSession);
        if (!decision) {
            return std::unexpected(std::move(decision.error()));
        }
        if (decision->allowed) {
            authorized.push_back(std::move(info));
        } else if (first_deny_reason.empty()) {
            first_deny_reason = decision->reason_code;
        }
    }

    if (authorized.empty()) {
        authorization::v1::ExecutionContext project_ctx = ctx;
        project_ctx.resource.session_id.clear();
        if (project_ctx.execution) {
            project_ctx.execution->resource = project_ctx.resource;
        }
        auto project_decision = authorization::v1::Authorize(
            impl_->policy,
            project_ctx,
            authorization::v1::Action::OpenSession);
        if (!project_decision) {
            return std::unexpected(std::move(project_decision.error()));
        }
        if (!project_decision->allowed) {
            return std::unexpected(Error{
                !first_deny_reason.empty()
                    ? first_deny_reason
                    : (project_decision->reason_code.empty()
                           ? "tenant.authorization.denied"
                           : project_decision->reason_code),
                "authorization policy denied project session listing"
            });
        }
    }

    TenantSessionListPage page;
    page.total_authorized = authorized.size();

    for (const auto& info : authorized) {
        if (!cursor.empty() && info.session_id <= cursor) {
            continue;
        }
        if (page.items.size() < limit) {
            page.items.push_back(info);
        } else {
            page.next_cursor = page.items.back().session_id;
            break;
        }
    }
    return page;
}

Result<TenantOperationRecord> TenantScopedRuntime::SubmitOperation(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& operation_id,
    const std::string& client_operation_id,
    const std::string& canonical_payload) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::Submit); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(operation_id, "operation_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!client_operation_id.empty()) {
        if (auto ok = detail::ValidateTenantOpaqueId(client_operation_id, "client_operation_id"); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
    }
    if (!detail::IsSafeUtf8NoNul(canonical_payload, storage::v1::kDefaultMaxJournalRecordBytes)) {
        return std::unexpected(Error{
            "tenant.operation.invalid_payload",
            "canonical_payload must be valid UTF-8 without NUL bytes within size limit"
        });
    }

    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return std::unexpected(Error{"tenant.session.closed", "session is closed"});
    }
    if (entry->write_sealed) {
        return std::unexpected(Error{
            "tenant.journal.indeterminate_sealed",
            entry->seal_reason.empty()
                ? "session writes are sealed after an indeterminate journal write"
                : entry->seal_reason
        });
    }

    const std::string payload_sha = lubancode::platform::Sha256Hex(canonical_payload);

    if (!client_operation_id.empty()) {
        if (const auto cit = entry->client_key_to_operation.find(client_operation_id);
            cit != entry->client_key_to_operation.end()) {
            const auto& existing = entry->operations.at(cit->second);
            if (existing.state == kOperationStateIndeterminate) {
                return std::unexpected(Error{
                    "tenant.journal.indeterminate_sealed",
                    "existing operation for client_operation_id is indeterminate"
                });
            }
            if (existing.payload_sha256 != payload_sha) {
                return std::unexpected(Error{
                    "tenant.operation.idempotency_conflict",
                    "client_operation_id was previously submitted with a different payload"
                });
            }
            return existing;
        }
    }
    if (const auto oit = entry->operations.find(operation_id); oit != entry->operations.end()) {
        if (oit->second.client_operation_id == client_operation_id &&
            oit->second.payload_sha256 == payload_sha) {
            if (oit->second.state == kOperationStateIndeterminate) {
                return std::unexpected(Error{
                    "tenant.journal.indeterminate_sealed",
                    "operation is indeterminate"
                });
            }
            return oit->second;
        }
        return std::unexpected(Error{
            "tenant.operation.conflict",
            "operation_id already exists with different parameters"
        });
    }

    const nlohmann::json payload = {
        {"operationId", operation_id},
        {"clientOperationId", client_operation_id},
        {"payloadSha256", payload_sha},
        {"canonicalPayload", canonical_payload},
        {"submittedByUserId", ctx.request_actor.user_id}
    };
    std::string err_code;
    auto receipt = impl_->AppendChecked(key, *entry, "operation.submitted", payload, &err_code);
    if (!receipt) {
        if (err_code == "tenant.journal.indeterminate") {
            TenantOperationRecord ind;
            ind.operation_id = operation_id;
            ind.client_operation_id = client_operation_id;
            ind.payload_sha256 = payload_sha;
            ind.state = kOperationStateIndeterminate;
            if (!client_operation_id.empty()) {
                entry->client_key_to_operation[client_operation_id] = operation_id;
            }
            entry->operations[operation_id] = std::move(ind);
        }
        return std::unexpected(std::move(receipt.error()));
    }

    entry->last_journal_seq = receipt->sequence;
    entry->info.next_journal_seq = receipt->sequence + 1;

    TenantOperationRecord record;
    record.operation_id = operation_id;
    record.client_operation_id = client_operation_id;
    record.payload_sha256 = payload_sha;
    record.state = kOperationStateAccepted;
    record.seq = receipt->sequence;
    if (!client_operation_id.empty()) {
        entry->client_key_to_operation[client_operation_id] = operation_id;
    }
    entry->operations[operation_id] = record;
    return record;
}

Result<TenantOperationRecord> TenantScopedRuntime::CommitOperation(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& operation_id,
    const std::string& summary,
    const std::string& result_blob_sha256) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::Submit); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(operation_id, "operation_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!detail::IsSafeUtf8NoNul(summary, detail::kMaxSummaryBytes)) {
        return std::unexpected(Error{
            "tenant.operation.invalid_summary",
            "summary must be valid UTF-8 without NUL bytes within size limit"
        });
    }
    if (!result_blob_sha256.empty()) {
        if (auto ok = storage::v1::ValidateSha256Hex(result_blob_sha256); !ok) {
            return std::unexpected(std::move(ok.error()));
        }
    }

    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return std::unexpected(Error{"tenant.session.closed", "session is closed"});
    }
    if (entry->write_sealed) {
        return std::unexpected(Error{
            "tenant.journal.indeterminate_sealed",
            entry->seal_reason.empty()
                ? "session writes are sealed after an indeterminate journal write"
                : entry->seal_reason
        });
    }
    auto it = entry->operations.find(operation_id);
    if (it == entry->operations.end()) {
        return std::unexpected(Error{"tenant.operation.not_found", "operation not found"});
    }
    if (it->second.state != kOperationStateAccepted) {
        return std::unexpected(Error{
            "tenant.operation.invalid_state",
            "only accepted operations can be committed"
        });
    }

    const nlohmann::json payload = {
        {"operationId", operation_id},
        {"summary", summary},
        {"resultBlobSha256", result_blob_sha256},
        {"committedByUserId", ctx.request_actor.user_id}
    };
    std::string err_code;
    auto receipt = impl_->AppendChecked(key, *entry, "operation.committed", payload, &err_code);
    if (!receipt) {
        if (err_code == "tenant.journal.indeterminate") {
            it->second.state = kOperationStateIndeterminate;
        }
        return std::unexpected(std::move(receipt.error()));
    }

    entry->last_journal_seq = receipt->sequence;
    entry->info.next_journal_seq = receipt->sequence + 1;
    it->second.state = kOperationStateCommitted;
    it->second.seq = receipt->sequence;
    it->second.summary = summary;
    it->second.result_blob_sha256 = result_blob_sha256;
    return it->second;
}

Result<TenantOperationRecord> TenantScopedRuntime::CancelOperation(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& operation_id,
    const std::string& reason) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::CancelOperation); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(operation_id, "operation_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!detail::IsSafeUtf8NoNul(reason, detail::kMaxSummaryBytes)) {
        return std::unexpected(Error{
            "tenant.operation.invalid_reason",
            "reason must be valid UTF-8 without NUL bytes within size limit"
        });
    }

    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return std::unexpected(Error{"tenant.session.closed", "session is closed"});
    }
    if (entry->write_sealed) {
        return std::unexpected(Error{
            "tenant.journal.indeterminate_sealed",
            entry->seal_reason.empty()
                ? "session writes are sealed after an indeterminate journal write"
                : entry->seal_reason
        });
    }
    auto it = entry->operations.find(operation_id);
    if (it == entry->operations.end()) {
        return std::unexpected(Error{"tenant.operation.not_found", "operation not found"});
    }
    if (it->second.state != kOperationStateAccepted) {
        return std::unexpected(Error{
            "tenant.operation.invalid_state",
            "only accepted operations can be cancelled"
        });
    }

    const nlohmann::json payload = {
        {"operationId", operation_id},
        {"reason", reason},
        {"cancelledByUserId", ctx.request_actor.user_id}
    };
    std::string err_code;
    auto receipt = impl_->AppendChecked(key, *entry, "operation.cancelled", payload, &err_code);
    if (!receipt) {
        if (err_code == "tenant.journal.indeterminate") {
            it->second.state = kOperationStateIndeterminate;
        }
        return std::unexpected(std::move(receipt.error()));
    }

    entry->last_journal_seq = receipt->sequence;
    entry->info.next_journal_seq = receipt->sequence + 1;
    it->second.state = kOperationStateCancelled;
    it->second.seq = receipt->sequence;
    it->second.summary = reason;
    return it->second;
}

Result<std::string> TenantScopedRuntime::PutResultBlob(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& blob_id,
    const std::string& data) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::Submit); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(blob_id, "blob_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (data.size() > storage::v1::kDefaultMaxBlobBytes) {
        return std::unexpected(Error{
            "storage.blob.too_large",
            "blob data exceeds default maximum blob size"
        });
    }

    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return std::unexpected(Error{"tenant.session.closed", "session is closed"});
    }
    if (entry->write_sealed) {
        return std::unexpected(Error{
            "tenant.journal.indeterminate_sealed",
            entry->seal_reason.empty()
                ? "session writes are sealed after an indeterminate write"
                : entry->seal_reason
        });
    }

    const std::string sha256 = lubancode::platform::Sha256Hex(data);
    if (const auto it = entry->blob_index.find(blob_id); it != entry->blob_index.end()) {
        if (it->second.sha256 == sha256) {
            return sha256;
        }
        return std::unexpected(Error{
            "tenant.blob.conflict",
            "blob_id already exists with different content"
        });
    }

    storage::v1::BlobDescriptor desc;
    desc.scope = entry->store_scope;
    desc.sha256 = sha256;
    desc.bytes = data.size();
    desc.media_type = "application/octet-stream";

    const auto blob_receipt = entry->blob_store->Put(
        storage::v1::BlobPutRequest{desc, data, storage::v1::Durability::ProcessCrash});
    if (blob_receipt.state == storage::v1::CommitState::Indeterminate) {
        const std::string msg = blob_receipt.error.message.empty()
            ? "blob store Put outcome is indeterminate"
            : blob_receipt.error.message;
        impl_->MarkSealed(key, *entry, msg);
        return std::unexpected(Error{"tenant.blob.indeterminate", msg});
    }
    if (blob_receipt.state != storage::v1::CommitState::Committed) {
        return std::unexpected(Error{
            blob_receipt.error.code.empty() ? "tenant.blob.not_committed" : blob_receipt.error.code,
            blob_receipt.error.message
        });
    }

    const nlohmann::json payload = {
        {"blobId", blob_id},
        {"sha256", sha256},
        {"bytes", data.size()},
        {"storedByUserId", ctx.request_actor.user_id}
    };
    auto jreceipt = impl_->AppendChecked(key, *entry, "blob.stored", payload);
    if (!jreceipt) {
        return std::unexpected(std::move(jreceipt.error()));
    }

    entry->last_journal_seq = jreceipt->sequence;
    entry->info.next_journal_seq = jreceipt->sequence + 1;
    entry->blob_index[blob_id] = {sha256, data.size()};
    return sha256;
}

Result<std::string> TenantScopedRuntime::ReadResultBlob(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& blob_id) const {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::ReadToolResult); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(blob_id, "blob_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return std::unexpected(Error{"tenant.session.closed", "session is closed"});
    }
    const auto it = entry->blob_index.find(blob_id);
    if (it == entry->blob_index.end()) {
        return std::unexpected(Error{"tenant.blob.not_found", "blob_id not found in session"});
    }

    storage::v1::BlobDescriptor desc;
    desc.scope = entry->store_scope;
    desc.sha256 = it->second.sha256;
    desc.bytes = it->second.bytes;
    desc.media_type = "application/octet-stream";
    return entry->blob_store->Get(desc, storage::v1::kDefaultMaxBlobBytes);
}

Result<TenantApprovalRecord> TenantScopedRuntime::RecordApprovalRequest(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& request_id,
    const std::string& tool_name,
    const std::string& arguments_sha256) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::Submit); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(request_id, "request_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(tool_name, "tool_name"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = storage::v1::ValidateSha256Hex(arguments_sha256); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return std::unexpected(Error{"tenant.session.closed", "session is closed"});
    }
    if (entry->write_sealed) {
        return std::unexpected(Error{
            "tenant.journal.indeterminate_sealed",
            entry->seal_reason.empty()
                ? "session writes are sealed after an indeterminate journal write"
                : entry->seal_reason
        });
    }
    if (entry->approvals.contains(request_id)) {
        return std::unexpected(Error{
            "tenant.approval.already_exists",
            "approval request_id already exists in session"
        });
    }

    const nlohmann::json payload = {
        {"requestId", request_id},
        {"toolName", tool_name},
        {"argumentsSha256", arguments_sha256},
        {"requestedByUserId", ctx.request_actor.user_id}
    };
    auto receipt = impl_->AppendChecked(key, *entry, "approval.requested", payload);
    if (!receipt) {
        return std::unexpected(std::move(receipt.error()));
    }

    entry->last_journal_seq = receipt->sequence;
    entry->info.next_journal_seq = receipt->sequence + 1;

    TenantApprovalRecord approval;
    approval.request_id = request_id;
    approval.session_id = entry->info.session_id;
    approval.tool_name = tool_name;
    approval.arguments_sha256 = arguments_sha256;
    approval.state = kApprovalStatePending;
    entry->approvals[request_id] = approval;
    return approval;
}

Result<std::vector<TenantApprovalRecord>> TenantScopedRuntime::ListApprovals(
    const authorization::v1::ExecutionContext& ctx) const {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::ReadApprovals); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    std::vector<TenantApprovalRecord> result;
    result.reserve(entry->approvals.size());
    for (const auto& [id, approval] : entry->approvals) {
        (void)id;
        result.push_back(approval);
    }
    return result;
}

Result<TenantApprovalRecord> TenantScopedRuntime::ResolveApproval(
    const authorization::v1::ExecutionContext& ctx,
    const std::string& request_id,
    bool approve,
    const std::string& reason) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::ResolveApproval); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = detail::ValidateTenantOpaqueId(request_id, "request_id"); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!detail::IsSafeUtf8NoNul(reason, detail::kMaxSummaryBytes)) {
        return std::unexpected(Error{
            "tenant.approval.invalid_reason",
            "reason must be valid UTF-8 without NUL bytes within size limit"
        });
    }

    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return std::unexpected(Error{"tenant.session.closed", "session is closed"});
    }
    if (entry->write_sealed) {
        return std::unexpected(Error{
            "tenant.journal.indeterminate_sealed",
            entry->seal_reason.empty()
                ? "session writes are sealed after an indeterminate journal write"
                : entry->seal_reason
        });
    }
    auto it = entry->approvals.find(request_id);
    if (it == entry->approvals.end()) {
        return std::unexpected(Error{"tenant.approval.not_found", "approval request not found"});
    }
    if (it->second.state != kApprovalStatePending) {
        return std::unexpected(Error{
            "tenant.approval.already_resolved",
            "approval request has already been resolved"
        });
    }

    const std::string next_state = approve ? kApprovalStateApproved : kApprovalStateDenied;
    const nlohmann::json payload = {
        {"requestId", request_id},
        {"state", next_state},
        {"decidedByUserId", ctx.request_actor.user_id},
        {"reason", reason}
    };
    auto receipt = impl_->AppendChecked(key, *entry, "approval.resolved", payload);
    if (!receipt) {
        return std::unexpected(std::move(receipt.error()));
    }

    entry->last_journal_seq = receipt->sequence;
    entry->info.next_journal_seq = receipt->sequence + 1;
    it->second.state = next_state;
    it->second.decided_by_user_id = ctx.request_actor.user_id;
    it->second.reason = reason;
    return it->second;
}

Result<void> TenantScopedRuntime::CloseSession(
    const authorization::v1::ExecutionContext& ctx) {
    if (!impl_) {
        return std::unexpected(Error{"tenant.runtime.closed", "runtime handle is moved-from"});
    }
    if (auto ok = detail::RequireAuthorized(impl_->policy, ctx, authorization::v1::Action::CloseSession); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    auto entry = impl_->FindSession(ctx.resource);
    if (!entry) {
        return std::unexpected(Error{"tenant.session.not_open", "session is not open"});
    }
    const detail::SessionKey key = detail::MakeSessionKey(ctx.resource);
    std::lock_guard<std::mutex> lock(entry->mutex);
    if (auto ok = detail::VerifyOwnershipMatch(entry->info, ctx); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (entry->info.closed) {
        return entry->close_result;
    }

    Result<void> first_error{};
    if (!entry->write_sealed && entry->journal_store) {
        const nlohmann::json payload = {
            {"closedByUserId", ctx.request_actor.user_id},
            {"closedAtMs", detail::NowEpochMsUint64()}
        };
        auto receipt = impl_->AppendChecked(key, *entry, "session.closed", payload);
        if (!receipt) {
            if (first_error.has_value()) {
                first_error = std::unexpected(std::move(receipt.error()));
            }
        } else {
            entry->last_journal_seq = receipt->sequence;
            entry->info.next_journal_seq = receipt->sequence + 1;
        }
    }

    entry->info.closed = true;

    detail::SessionMeta meta;
    meta.info = entry->info;
    meta.write_sealed = entry->write_sealed;
    meta.seal_reason = entry->seal_reason;
    meta.single_tenant_admin_check = entry->single_tenant_admin_check;
    if (auto meta_ok = detail::WriteSessionMetaAtomic(entry->session_dir, meta);
        !meta_ok && first_error.has_value()) {
        first_error = std::move(meta_ok);
    }

    detail::CloseStoresBestEffort(entry->journal_store, entry->blob_store, first_error);
    entry->close_result = first_error;
    return entry->close_result;
}

} // namespace lubancore::tenant::v1
