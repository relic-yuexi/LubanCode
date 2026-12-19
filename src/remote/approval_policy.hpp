// Per-tool remote approval minimal decision material policy.
//
// Remote approval must never present a blind "Allow" button and must never treat
// tool_result_sync="full" as permission to expose raw tool arguments. Each tool
// class (or explicit per-tool override) separately grants whether minimal
// decision material may leave the execution node.
//
// Extracted materials bind request_id, session_id, tool_name, arguments_sha256,
// policy_version, and expires_at_ms. If policy forbids transmitting required
// decision material (or required fields are missing or fully redacted), the
// extractor explicitly sets requires_local_fallback = true and withholds all
// summary/argument fields.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace lubancode::runtime {
class SecretRedactor;
}

namespace lubancode::remote {

inline constexpr std::uint64_t kDefaultApprovalTtlMs = 5ULL * 60ULL * 1000ULL;
inline constexpr std::uint64_t kMaxApprovalTtlMs = 30ULL * 60ULL * 1000ULL;
inline constexpr std::size_t kDefaultApprovalFieldBytes = 512;
inline constexpr std::size_t kMaxApprovalFieldBytes = 4096;
inline constexpr std::size_t kMaxApprovalArgumentsBytes = 1024 * 1024;

enum class ToolApprovalClass {
    ReadOnly,
    FileEdit,
    Command,
    Network,
    ExternalAction,
    Custom,
};

std::string_view ToolApprovalClassName(ToolApprovalClass tool_class);

enum class ApprovalPolicyError {
    InvalidPolicy,
    InvalidIdentity,
    SensitiveIdentity,
    InvalidArguments,
    InvalidExpiry,
    InvalidTimestamp,
    RequestExpired,
    RequestMismatch,
    SessionMismatch,
    ArgumentsDigestMismatch,
    PolicyVersionMismatch,
    EmptyDecision,
    InvalidDecision,
    LocalFallbackRequired,
};

std::string_view ApprovalPolicyErrorCode(ApprovalPolicyError error);

struct ToolApprovalClassRule {
    bool allow_remote_material = false;
    std::size_t max_summary_bytes = kDefaultApprovalFieldBytes;
    // Closed whitelist of field names permitted for remote approval display.
    std::vector<std::string> allowed_fields;
    // Minimal fields required to avoid encouraging blind approval.
    std::vector<std::string> required_fields;
};

struct ApprovalMaterialPolicy {
    std::string policy_version;
    std::uint64_t default_ttl_ms = kDefaultApprovalTtlMs;
    std::uint64_t max_ttl_ms = kMaxApprovalTtlMs;
    std::size_t max_field_value_bytes = kDefaultApprovalFieldBytes;
    std::map<ToolApprovalClass, ToolApprovalClassRule> class_rules;
    std::map<std::string, ToolApprovalClassRule> tool_overrides;

    // Conservative baseline: ReadOnly, FileEdit, Command, and Network allow
    // minimal whitelisted summary fields; ExternalAction and Custom require
    // local approval unless explicitly opted in.
    static ApprovalMaterialPolicy DefaultConservative(std::string policy_version);

    // Forbids transmitting approval decision material for all tool classes.
    static ApprovalMaterialPolicy LocalOnly(std::string policy_version);

    // Returns the override rule for tool_name if present, otherwise the rule
    // for tool_class, otherwise a deny-remote fallback rule.
    ToolApprovalClassRule RuleFor(ToolApprovalClass tool_class, std::string_view tool_name) const;
};

struct ApprovalRequestInput {
    std::string request_id;
    std::string session_id;
    std::string tool_name;
    ToolApprovalClass tool_class = ToolApprovalClass::Custom;
    // Exact canonical raw arguments string hashed into arguments_sha256.
    // Never copied verbatim into ApprovalDecisionMaterial.
    std::string raw_arguments_json;
    std::int64_t created_at_ms = 0;
    std::optional<std::int64_t> expires_at_ms;
    // Optional explicit minimal summary fields prepared by the tool adapter.
    // Only keys present in the rule's allowed_fields are retained.
    std::map<std::string, std::string> summary_fields;
};

struct ApprovalDecisionMaterial {
    std::string request_id;
    std::string session_id;
    std::string tool_name;
    ToolApprovalClass tool_class = ToolApprovalClass::Custom;
    std::string arguments_sha256;
    std::string policy_version;
    std::int64_t expires_at_ms = 0;
    // Minimal redacted, UTF-8-truncated summary fields. Always empty when
    // requires_local_fallback is true.
    std::map<std::string, std::string> summary_fields;
    bool truncated = false;
    bool redacted = false;
    bool requires_local_fallback = false;
    std::string fallback_reason;

    nlohmann::json ToJson() const;
};

struct ApprovalReply {
    std::string request_id;
    std::string session_id;
    std::string arguments_sha256;
    std::string policy_version;
    // Canonical decision tokens: "approve", "allow", "allow_once",
    // "allow_session", "deny", "reject".
    std::string decision;
    std::int64_t decided_at_ms = 0;
    std::string decided_by;
};

// Extracts minimal redacted decision material for an approval request.
// Never emits raw_arguments_json. Marks requires_local_fallback = true whenever
// policy forbids remote material, required fields are absent, or a required
// field is wholly redacted.
std::expected<ApprovalDecisionMaterial, ApprovalPolicyError> ExtractApprovalDecisionMaterial(
    const ApprovalMaterialPolicy& policy,
    const ApprovalRequestInput& input,
    const runtime::SecretRedactor& secrets);

// Verifies that an incoming approval reply strictly matches the bound material,
// has not expired, carries a valid non-empty decision, and does not attempt to
// remotely approve a request that requires local fallback.
std::expected<void, ApprovalPolicyError> VerifyApprovalReply(
    const ApprovalDecisionMaterial& material,
    const ApprovalReply& reply,
    std::int64_t now_ms);

}  // namespace lubancode::remote
