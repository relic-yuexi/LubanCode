#pragma once

#include <string>
#include <string_view>

#include <lubancore/tenant_runtime.hpp>

namespace lubancore::detail {

// Validates an opaque tenant/project/workspace/session/operation/blob/request ID:
// nonempty, <= 512 bytes, valid UTF-8, and free of ASCII control characters.
Result<void> ValidateTenantOpaqueId(const std::string& value, const char* field_name);

// Validates a ConfigLayer before storing or merging into a session snapshot.
Result<void> ValidateTenantConfigLayer(const tenant::v1::ConfigLayer& layer);

// Computes the canonical lowercase 64-hex SHA-256 over the merged configuration
// fields (excluding frozen_at_ms so identical effective configs match).
std::string ComputeEffectiveConfigSha256(const tenant::v1::EffectiveConfigSnapshot& snapshot);

// Produces opaque SHA-256-derived directory segment tokens so arbitrary opaque
// IDs (including traversal sequences or reserved names) cannot escape root.
std::string OpaqueTenantDirId(std::string_view tenant_id);
std::string OpaqueWorkspaceDirId(std::string_view project_id, std::string_view workspace_key);
std::string OpaqueSessionDirId(std::string_view session_id);

// Builds tenant-isolated storage::v1::Scope tokens that always satisfy
// storage::v1::kMaxScopeFieldBytes (200 bytes) and never collide across tenants.
storage::v1::Scope MakeIsolatedStorageScope(
    const authorization::v1::ResourceScope& resource);

} // namespace lubancore::detail
