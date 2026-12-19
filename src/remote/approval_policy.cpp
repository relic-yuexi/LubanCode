#include "remote/approval_policy.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <utility>

#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "privacy/secret_scan.hpp"
#include "privacy/sensitive_keys.hpp"
#include "runtime/secret_resolver.hpp"

namespace lubancode::remote {
namespace {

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

bool IsSensitiveFieldName(std::string_view key) {
    std::string lower;
    lower.reserve(key.size());
    for (unsigned char ch : key) {
        lower.push_back(static_cast<char>(std::tolower(ch)));
    }
    for (const std::string_view word : privacy::kSensitiveKeyWords) {
        if (lower.find(word) != std::string::npos) {
            return true;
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

bool IsLowerHex64(std::string_view value) {
    if (value.size() != 64) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}

std::string_view TrimAscii(std::string_view value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
    }
    return value;
}

bool IsAllowedDecisionToken(std::string_view decision) {
    static constexpr std::string_view kTokens[] = {
        "approve",
        "allow",
        "allow_once",
        "allow_session",
        "deny",
        "reject",
    };
    return std::any_of(std::begin(kTokens), std::end(kTokens),
                       [decision](std::string_view token) { return token == decision; });
}

bool IsWhollyRedacted(std::string_view value) {
    return value == "[REDACTED]" || value == "[REDACTED:private_key]";
}

std::optional<std::string> ExtractScalarString(const nlohmann::json& val) {
    if (val.is_string()) {
        return val.get<std::string>();
    }
    if (val.is_boolean()) {
        return val.get<bool>() ? "true" : "false";
    }
    if (val.is_number_integer() || val.is_number_unsigned() || val.is_number_float()) {
        return val.dump();
    }
    return std::nullopt;
}

}  // namespace

std::string_view ToolApprovalClassName(ToolApprovalClass tool_class) {
    switch (tool_class) {
        case ToolApprovalClass::ReadOnly: return "read_only";
        case ToolApprovalClass::FileEdit: return "file_edit";
        case ToolApprovalClass::Command: return "command";
        case ToolApprovalClass::Network: return "network";
        case ToolApprovalClass::ExternalAction: return "external_action";
        case ToolApprovalClass::Custom: return "custom";
    }
    return "unknown";
}

std::string_view ApprovalPolicyErrorCode(ApprovalPolicyError error) {
    switch (error) {
        case ApprovalPolicyError::InvalidPolicy: return "approval_invalid_policy";
        case ApprovalPolicyError::InvalidIdentity: return "approval_invalid_identity";
        case ApprovalPolicyError::SensitiveIdentity: return "approval_sensitive_identity";
        case ApprovalPolicyError::InvalidArguments: return "approval_invalid_arguments";
        case ApprovalPolicyError::InvalidExpiry: return "approval_invalid_expiry";
        case ApprovalPolicyError::InvalidTimestamp: return "approval_invalid_timestamp";
        case ApprovalPolicyError::RequestExpired: return "approval_request_expired";
        case ApprovalPolicyError::RequestMismatch: return "approval_request_mismatch";
        case ApprovalPolicyError::SessionMismatch: return "approval_session_mismatch";
        case ApprovalPolicyError::ArgumentsDigestMismatch: return "approval_arguments_digest_mismatch";
        case ApprovalPolicyError::PolicyVersionMismatch: return "approval_policy_version_mismatch";
        case ApprovalPolicyError::EmptyDecision: return "approval_empty_decision";
        case ApprovalPolicyError::InvalidDecision: return "approval_invalid_decision";
        case ApprovalPolicyError::LocalFallbackRequired: return "approval_local_fallback_required";
    }
    return "approval_invalid_error";
}

ApprovalMaterialPolicy ApprovalMaterialPolicy::DefaultConservative(std::string policy_version) {
    ApprovalMaterialPolicy policy;
    policy.policy_version = std::move(policy_version);

    policy.class_rules[ToolApprovalClass::ReadOnly] = ToolApprovalClassRule{
        true, kDefaultApprovalFieldBytes,
        {"target", "path", "scope", "reason"},
        {"target"},
    };
    policy.class_rules[ToolApprovalClass::FileEdit] = ToolApprovalClassRule{
        true, kDefaultApprovalFieldBytes,
        {"path", "operation", "lines_changed", "summary", "reason"},
        {"path", "operation"},
    };
    policy.class_rules[ToolApprovalClass::Command] = ToolApprovalClassRule{
        true, kDefaultApprovalFieldBytes,
        {"executable", "cwd", "command_summary", "reason"},
        {"executable", "command_summary"},
    };
    policy.class_rules[ToolApprovalClass::Network] = ToolApprovalClassRule{
        true, kDefaultApprovalFieldBytes,
        {"host", "method", "scheme", "reason"},
        {"host", "method"},
    };
    policy.class_rules[ToolApprovalClass::ExternalAction] = ToolApprovalClassRule{
        false, kDefaultApprovalFieldBytes,
        {"action", "target", "reason"},
        {"action", "target"},
    };
    policy.class_rules[ToolApprovalClass::Custom] = ToolApprovalClassRule{
        false, kDefaultApprovalFieldBytes,
        {"action", "summary", "reason"},
        {"summary"},
    };
    return policy;
}

ApprovalMaterialPolicy ApprovalMaterialPolicy::LocalOnly(std::string policy_version) {
    ApprovalMaterialPolicy policy = DefaultConservative(std::move(policy_version));
    for (auto& [cls, rule] : policy.class_rules) {
        (void)cls;
        rule.allow_remote_material = false;
    }
    return policy;
}

ToolApprovalClassRule ApprovalMaterialPolicy::RuleFor(
    ToolApprovalClass tool_class, std::string_view tool_name) const {
    if (const auto it = tool_overrides.find(std::string(tool_name)); it != tool_overrides.end()) {
        return it->second;
    }
    if (const auto it = class_rules.find(tool_class); it != class_rules.end()) {
        return it->second;
    }
    return ToolApprovalClassRule{};
}

nlohmann::json ApprovalDecisionMaterial::ToJson() const {
    return nlohmann::json{
        {"requestId", request_id},
        {"sessionId", session_id},
        {"toolName", tool_name},
        {"toolClass", ToolApprovalClassName(tool_class)},
        {"argumentsSha256", arguments_sha256},
        {"policyVersion", policy_version},
        {"expiresAtMs", expires_at_ms},
        {"summaryFields", summary_fields},
        {"truncated", truncated},
        {"redacted", redacted},
        {"requiresLocalFallback", requires_local_fallback},
        {"fallbackReason", fallback_reason},
    };
}

std::expected<ApprovalDecisionMaterial, ApprovalPolicyError> ExtractApprovalDecisionMaterial(
    const ApprovalMaterialPolicy& policy,
    const ApprovalRequestInput& input,
    const runtime::SecretRedactor& secrets) {
    if (!ValidIdentity(policy.policy_version) ||
        policy.default_ttl_ms == 0 ||
        policy.max_ttl_ms == 0 ||
        policy.default_ttl_ms > policy.max_ttl_ms ||
        policy.max_ttl_ms > kMaxApprovalTtlMs ||
        policy.max_field_value_bytes == 0 ||
        policy.max_field_value_bytes > kMaxApprovalFieldBytes) {
        return std::unexpected(ApprovalPolicyError::InvalidPolicy);
    }
    if (SensitiveIdentity(policy.policy_version, secrets)) {
        return std::unexpected(ApprovalPolicyError::SensitiveIdentity);
    }
    if (!ValidIdentity(input.request_id) ||
        !ValidIdentity(input.session_id) ||
        !ValidIdentity(input.tool_name)) {
        return std::unexpected(ApprovalPolicyError::InvalidIdentity);
    }
    if (SensitiveIdentity(input.request_id, secrets) ||
        SensitiveIdentity(input.session_id, secrets) ||
        SensitiveIdentity(input.tool_name, secrets)) {
        return std::unexpected(ApprovalPolicyError::SensitiveIdentity);
    }
    if (input.created_at_ms < 0) {
        return std::unexpected(ApprovalPolicyError::InvalidTimestamp);
    }
    if (!input.expires_at_ms.has_value() &&
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - input.created_at_ms) <
            policy.default_ttl_ms) {
        return std::unexpected(ApprovalPolicyError::InvalidExpiry);
    }
    const std::int64_t expires_at_ms = input.expires_at_ms.has_value()
        ? *input.expires_at_ms
        : input.created_at_ms + static_cast<std::int64_t>(policy.default_ttl_ms);
    if (expires_at_ms <= input.created_at_ms) {
        return std::unexpected(ApprovalPolicyError::InvalidExpiry);
    }
    const std::uint64_t ttl_ms = static_cast<std::uint64_t>(expires_at_ms - input.created_at_ms);
    if (ttl_ms > policy.max_ttl_ms) {
        return std::unexpected(ApprovalPolicyError::InvalidExpiry);
    }
    if (input.raw_arguments_json.size() > kMaxApprovalArgumentsBytes ||
        !platform::IsValidUtf8(input.raw_arguments_json)) {
        return std::unexpected(ApprovalPolicyError::InvalidArguments);
    }

    ApprovalDecisionMaterial material;
    material.request_id = input.request_id;
    material.session_id = input.session_id;
    material.tool_name = input.tool_name;
    material.tool_class = input.tool_class;
    material.arguments_sha256 = platform::Sha256Hex(input.raw_arguments_json);
    material.policy_version = policy.policy_version;
    material.expires_at_ms = expires_at_ms;

    const ToolApprovalClassRule rule = policy.RuleFor(input.tool_class, input.tool_name);
    if (!rule.allow_remote_material || rule.max_summary_bytes == 0) {
        material.requires_local_fallback = true;
        material.fallback_reason = "remote_material_disabled";
        return material;
    }

    const std::size_t field_cap = std::min(rule.max_summary_bytes, policy.max_field_value_bytes);

    // Optional JSON argument parse used solely to populate allowlisted fields
    // when explicit summary_fields were not provided by the caller.
    std::optional<nlohmann::json> parsed_args;
    if (!input.raw_arguments_json.empty()) {
        auto parsed = nlohmann::json::parse(input.raw_arguments_json, nullptr, false);
        if (parsed.is_object()) {
            parsed_args = std::move(parsed);
        }
    }

    for (const std::string& field : rule.allowed_fields) {
        if (IsSensitiveFieldName(field)) {
            continue;
        }
        std::optional<std::string> candidate;
        if (const auto it = input.summary_fields.find(field); it != input.summary_fields.end()) {
            candidate = it->second;
        } else if (parsed_args.has_value()) {
            if (const auto it = parsed_args->find(field); it != parsed_args->end()) {
                candidate = ExtractScalarString(*it);
            }
        }
        if (!candidate.has_value()) {
            continue;
        }
        if (!platform::IsValidUtf8(*candidate) || HasBinaryControls(*candidate)) {
            return std::unexpected(ApprovalPolicyError::InvalidArguments);
        }
        const std::string redacted = RedactTextConservative(*candidate, secrets);
        if (!platform::IsValidUtf8(redacted)) {
            return std::unexpected(ApprovalPolicyError::InvalidArguments);
        }
        const bool was_redacted = (redacted != *candidate);
        const bool was_truncated = redacted.size() > field_cap;
        const std::string final_value = was_truncated
            ? platform::TruncateUtf8Prefix(redacted, field_cap)
            : redacted;

        if (was_redacted) {
            material.redacted = true;
        }
        if (was_truncated) {
            material.truncated = true;
        }
        material.summary_fields.emplace(field, final_value);
    }

    for (const std::string& required : rule.required_fields) {
        const auto it = material.summary_fields.find(required);
        if (it == material.summary_fields.end() || it->second.empty()) {
            material.summary_fields.clear();
            material.truncated = false;
            material.requires_local_fallback = true;
            material.fallback_reason = "missing_required_material";
            return material;
        }
        if (IsWhollyRedacted(it->second)) {
            material.summary_fields.clear();
            material.truncated = false;
            material.requires_local_fallback = true;
            material.fallback_reason = "sensitive_material_withheld";
            return material;
        }
    }

    // If a rule allows remote material with no explicit required_fields, still
    // guard against exposing zero decision context (blind approval).
    if (rule.required_fields.empty() && material.summary_fields.empty()) {
        material.requires_local_fallback = true;
        material.fallback_reason = "missing_required_material";
        return material;
    }

    return material;
}

std::expected<void, ApprovalPolicyError> VerifyApprovalReply(
    const ApprovalDecisionMaterial& material,
    const ApprovalReply& reply,
    std::int64_t now_ms) {
    if (material.requires_local_fallback) {
        return std::unexpected(ApprovalPolicyError::LocalFallbackRequired);
    }
    if (now_ms < 0 || reply.decided_at_ms < 0) {
        return std::unexpected(ApprovalPolicyError::InvalidTimestamp);
    }
    if (reply.request_id != material.request_id) {
        return std::unexpected(ApprovalPolicyError::RequestMismatch);
    }
    if (reply.session_id != material.session_id) {
        return std::unexpected(ApprovalPolicyError::SessionMismatch);
    }
    if (!IsLowerHex64(material.arguments_sha256) ||
        reply.arguments_sha256 != material.arguments_sha256) {
        return std::unexpected(ApprovalPolicyError::ArgumentsDigestMismatch);
    }
    if (reply.policy_version != material.policy_version) {
        return std::unexpected(ApprovalPolicyError::PolicyVersionMismatch);
    }
    if (material.expires_at_ms <= 0 ||
        now_ms >= material.expires_at_ms ||
        reply.decided_at_ms >= material.expires_at_ms) {
        return std::unexpected(ApprovalPolicyError::RequestExpired);
    }
    const std::string_view decision = TrimAscii(reply.decision);
    if (decision.empty()) {
        return std::unexpected(ApprovalPolicyError::EmptyDecision);
    }
    if (!IsAllowedDecisionToken(decision)) {
        return std::unexpected(ApprovalPolicyError::InvalidDecision);
    }
    if (!reply.decided_by.empty() && !ValidIdentity(reply.decided_by)) {
        return std::unexpected(ApprovalPolicyError::InvalidIdentity);
    }
    return {};
}

}  // namespace lubancode::remote
