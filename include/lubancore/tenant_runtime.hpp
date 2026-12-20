#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <lubancore/api.hpp>
#include <lubancore/authorization.hpp>
#include <lubancore/managed.hpp>
#include <lubancore/storage.hpp>

// Experimental C++23 multi-tenant session runtime and pluggable storage SPI
// wiring for LubanCore. Every session and data method enforces default-deny
// authorization via authorization::v1::Authorize and isolates storage paths
// and scopes per (tenant_id, project_id, workspace_key, session_id).
namespace lubancore::tenant::v1 {

inline constexpr const char* kOperationStateAccepted = "accepted";
inline constexpr const char* kOperationStateCommitted = "committed";
inline constexpr const char* kOperationStateCancelled = "cancelled";
inline constexpr const char* kOperationStateIndeterminate = "indeterminate";

inline constexpr const char* kApprovalStatePending = "pending";
inline constexpr const char* kApprovalStateApproved = "approved";
inline constexpr const char* kApprovalStateDenied = "denied";

struct ConfigLayer {
    std::optional<std::string> model;
    std::optional<std::string> system_prompt;
    std::optional<std::uint64_t> max_turn_tokens;
    std::optional<bool> allow_full_tool_results;
    std::map<std::string, std::string> attributes;

    bool operator==(const ConfigLayer&) const = default;
};

struct EffectiveConfigSnapshot {
    std::string model;
    std::string system_prompt;
    std::uint64_t max_turn_tokens = 0;
    bool allow_full_tool_results = false;
    std::map<std::string, std::string> attributes;
    std::string snapshot_sha256;
    std::uint64_t frozen_at_ms = 0;

    bool operator==(const EffectiveConfigSnapshot&) const = default;
};

// Merges configuration layers with strict precedence:
//   Global < Tenant < Project < SessionOverride
// Computes a deterministic canonical lowercase 64-hex SHA-256 over the merged
// configuration fields.
LUBANCORE_API EffectiveConfigSnapshot MergeConfigLayers(
    const ConfigLayer& global,
    const ConfigLayer& tenant,
    const ConfigLayer& project,
    const ConfigLayer& session_override,
    std::uint64_t frozen_at_ms = 0);

// Pluggable storage SPI factories.
// tenant_dir_id is an opaque tenant-scoped directory token ("tenant-<sha256>").
// namespace_root is the UTF-8 tenant/workspace/session namespace directory path.
using JournalStoreFactory = std::function<Result<std::unique_ptr<::lubancore::storage::v1::JournalStore>>(
    const std::string& tenant_dir_id,
    const ::lubancore::authorization::v1::ResourceScope& scope,
    const std::string& namespace_root)>;

using BlobStoreFactory = std::function<Result<std::unique_ptr<::lubancore::storage::v1::BlobStore>>(
    const std::string& tenant_dir_id,
    const ::lubancore::authorization::v1::ResourceScope& scope,
    const std::string& namespace_root)>;

struct TenantRuntimeOptions {
    // Required absolute UTF-8 directory root for tenant-isolated persistence.
    std::string managed_root;
    // Required default-deny policy provider. Null is rejected by Create().
    std::shared_ptr<::lubancore::authorization::v1::PolicyProvider> policy;
    // Optional custom factories; null falls back to durable local-file adapters
    // under <managed_root>/tenants/<opaque_tenant>/workspaces/<opaque_ws>/sessions/<opaque_session>/.
    JournalStoreFactory journal_store_factory;
    BlobStoreFactory blob_store_factory;
    // Records single-tenant admin provenance mode. Authorization still flows
    // strictly through PolicyProvider and never bypasses policy checks.
    bool enable_single_tenant_admin_check = false;
};

struct TenantSessionInfo {
    std::string tenant_id;
    std::string project_id;
    std::string workspace_key;
    std::string session_id;
    std::string initiating_user_id;
    std::uint64_t project_binding_version = 0;
    EffectiveConfigSnapshot config;
    bool closed = false;
    std::uint64_t next_journal_seq = 1;
    std::uint64_t created_at_ms = 0;
};

struct TenantOperationRecord {
    std::string operation_id;
    std::string client_operation_id;
    std::string payload_sha256;
    // One of: "accepted", "committed", "cancelled", "indeterminate".
    std::string state;
    std::uint64_t seq = 0;
    std::string result_blob_sha256;
    std::string summary;
};

struct TenantApprovalRecord {
    std::string request_id;
    std::string session_id;
    std::string tool_name;
    std::string arguments_sha256;
    // One of: "pending", "approved", "denied".
    std::string state;
    std::string decided_by_user_id;
    std::string reason;
};

struct TenantSessionListPage {
    std::vector<TenantSessionInfo> items;
    std::size_t total_authorized = 0;
    std::optional<std::string> next_cursor;
};

class LUBANCORE_API TenantScopedRuntime {
public:
    static Result<std::unique_ptr<TenantScopedRuntime>> Create(TenantRuntimeOptions options);

    ~TenantScopedRuntime();
    TenantScopedRuntime(const TenantScopedRuntime&) = delete;
    TenantScopedRuntime& operator=(const TenantScopedRuntime&) = delete;
    TenantScopedRuntime(TenantScopedRuntime&&) noexcept;
    TenantScopedRuntime& operator=(TenantScopedRuntime&&) noexcept;

    Result<void> SetGlobalConfig(ConfigLayer layer);
    Result<void> SetTenantConfig(const std::string& tenant_id, ConfigLayer layer);
    Result<void> SetProjectConfig(
        const std::string& tenant_id,
        const std::string& project_id,
        ConfigLayer layer);

    Result<TenantSessionInfo> OpenSession(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& session_id,
        ConfigLayer session_override = {},
        std::uint64_t now_ms = 0);

    Result<TenantSessionInfo> ResumeSession(
        const ::lubancore::authorization::v1::ExecutionContext& ctx);

    Result<TenantSessionInfo> ReadSession(
        const ::lubancore::authorization::v1::ExecutionContext& ctx) const;

    Result<TenantSessionListPage> ListProjectSessions(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        std::size_t limit = 50,
        const std::string& cursor = {}) const;

    Result<TenantOperationRecord> SubmitOperation(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& operation_id,
        const std::string& client_operation_id,
        const std::string& canonical_payload);

    Result<TenantOperationRecord> CommitOperation(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& operation_id,
        const std::string& summary,
        const std::string& result_blob_sha256 = {});

    Result<TenantOperationRecord> CancelOperation(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& operation_id,
        const std::string& reason = {});

    Result<std::string> PutResultBlob(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& blob_id,
        const std::string& data);

    Result<std::string> ReadResultBlob(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& blob_id) const;

    Result<TenantApprovalRecord> RecordApprovalRequest(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& request_id,
        const std::string& tool_name,
        const std::string& arguments_sha256);

    Result<std::vector<TenantApprovalRecord>> ListApprovals(
        const ::lubancore::authorization::v1::ExecutionContext& ctx) const;

    Result<TenantApprovalRecord> ResolveApproval(
        const ::lubancore::authorization::v1::ExecutionContext& ctx,
        const std::string& request_id,
        bool approve,
        const std::string& reason = {});

    Result<void> CloseSession(
        const ::lubancore::authorization::v1::ExecutionContext& ctx);

private:
    struct Impl;
    explicit TenantScopedRuntime(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace lubancore::tenant::v1
