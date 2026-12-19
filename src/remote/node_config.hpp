// Strict TOML and JSON configuration parsers for distributed Control and Node
// roles (docs/architecture/remote-agent-deployment.md §3, §8).
//
// Security contract:
//   - Only credential references (credential_env / credential_file) are
//     accepted; bare plaintext token fields are rejected as unknown keys.
//   - Legacy tool_result_sync is explicitly rejected.
//   - Error values are fixed codes and never echo config values, paths, or
//     secrets.
//   - allow_full_tool_results and preview_max_bytes are validated through
//     ParseNodeResultSyncPolicy so defaults and caps stay single-sourced.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "remote/result_sync.hpp"

namespace lubancode::remote {

inline constexpr std::size_t kDefaultWorkerConcurrencyLimit = 2;
inline constexpr std::size_t kMaxWorkerConcurrencyLimit = 64;
inline constexpr std::uint64_t kDefaultHeartbeatIntervalMs = 15000;
inline constexpr std::uint64_t kMinHeartbeatIntervalMs = 1000;
inline constexpr std::uint64_t kMaxHeartbeatIntervalMs = 300000;
inline constexpr std::size_t kMaxRemoteConfigBytes = 64 * 1024;
inline constexpr std::size_t kMaxRemoteUrlLength = 2048;
inline constexpr std::size_t kMaxNodeLabelLength = 128;
inline constexpr std::string_view kDefaultNodePolicyVersion = "node-policy-1";
inline constexpr std::string_view kDefaultControlListenAddr = "127.0.0.1:7443";

enum class RemoteConfigError {
    InvalidSyntax,
    InvalidType,
    InvalidUtf8,
    ContainsNul,
    ConfigTooLarge,
    MissingRequiredField,
    UnknownField,
    LegacyToolResultSyncRejected,
    DuplicateKey,
    InvalidUrl,
    InvalidCredentialConfig,
    InvalidStateDir,
    InvalidConcurrencyLimit,
    InvalidPreviewLimit,
    InvalidHeartbeatInterval,
    InvalidLabel,
    InvalidPolicyVersion,
};

std::string_view RemoteConfigErrorCode(RemoteConfigError error) noexcept;

struct NodeConfig {
    std::string control_url;
    std::optional<std::string> credential_env;
    std::optional<std::string> credential_file;
    std::string state_dir;
    std::size_t worker_concurrency_limit = kDefaultWorkerConcurrencyLimit;
    bool allow_full_tool_results = false;
    std::size_t preview_max_bytes = kDefaultResultPreviewBytes;
    std::uint64_t heartbeat_interval_ms = kDefaultHeartbeatIntervalMs;
    std::string node_label;
    std::string policy_version{kDefaultNodePolicyVersion};

    std::expected<NodeResultSyncPolicy, ResultSyncError> BuildResultSyncPolicy() const;
    bool operator==(const NodeConfig&) const = default;
};

struct ControlConfig {
    std::string listen_addr{kDefaultControlListenAddr};
    std::string state_dir;
    std::optional<std::string> credential_env;
    std::optional<std::string> credential_file;
    std::uint64_t heartbeat_interval_ms = kDefaultHeartbeatIntervalMs;

    bool operator==(const ControlConfig&) const = default;
};

std::expected<NodeConfig, RemoteConfigError> ParseNodeConfigJson(std::string_view json_text);
std::expected<NodeConfig, RemoteConfigError> ParseNodeConfigJson(const nlohmann::json& json_obj);
std::expected<NodeConfig, RemoteConfigError> ParseNodeConfigToml(std::string_view toml_text);

std::expected<ControlConfig, RemoteConfigError> ParseControlConfigJson(std::string_view json_text);
std::expected<ControlConfig, RemoteConfigError> ParseControlConfigJson(
    const nlohmann::json& json_obj);
std::expected<ControlConfig, RemoteConfigError> ParseControlConfigToml(std::string_view toml_text);

}  // namespace lubancode::remote
