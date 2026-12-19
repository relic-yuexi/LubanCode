#include <doctest/doctest.h>

#include <cstdint>
#include <string>

#include "platform/sha256.hpp"
#include "remote/approval_policy.hpp"
#include "runtime/secret_resolver.hpp"

namespace {

using namespace lubancode::remote;
using lubancode::runtime::SecretRedactor;
using lubancode::runtime::SecretValue;

void RegisterSecret(SecretRedactor& redactor, std::string value) {
    const SecretValue secret(std::move(value));
    redactor.Register(secret);
}

ApprovalRequestInput MakeCommandRequest(std::string raw_args, std::int64_t created_ms = 1000) {
    ApprovalRequestInput input;
    input.request_id = "req-101";
    input.session_id = "20261219-120000-APPR01";
    input.tool_name = "run_command";
    input.tool_class = ToolApprovalClass::Command;
    input.raw_arguments_json = std::move(raw_args);
    input.created_at_ms = created_ms;
    return input;
}

ApprovalReply MakeMatchingReply(const ApprovalDecisionMaterial& material,
                                std::string decision = "approve",
                                std::int64_t decided_at_ms = 2000) {
    ApprovalReply reply;
    reply.request_id = material.request_id;
    reply.session_id = material.session_id;
    reply.arguments_sha256 = material.arguments_sha256;
    reply.policy_version = material.policy_version;
    reply.decision = std::move(decision);
    reply.decided_at_ms = decided_at_ms;
    reply.decided_by = "operator-1";
    return reply;
}

}  // namespace

TEST_CASE("approval policy: extracts minimal redacted material and never exposes raw arguments") {
    SecretRedactor secrets;
    const std::string token = "FAKE_CMD_TOKEN_11223344";
    RegisterSecret(secrets, token);
    const auto policy = ApprovalMaterialPolicy::DefaultConservative("appr-p1");

    const std::string raw_args =
        R"({"executable":"pytest","cwd":"/srv/proj","command_summary":"pytest -k unit --token )" +
        token +
        R"(","api_key":"SHOULD_NEVER_APPEAR","raw_env":"SECRET_ENV"})";
    const auto input = MakeCommandRequest(raw_args, 1000);

    auto material = ExtractApprovalDecisionMaterial(policy, input, secrets);
    REQUIRE(material.has_value());
    CHECK_FALSE(material->requires_local_fallback);
    CHECK(material->fallback_reason.empty());
    CHECK(material->arguments_sha256 == lubancode::platform::Sha256Hex(raw_args));
    CHECK(material->policy_version == "appr-p1");
    CHECK(material->expires_at_ms == 1000 + static_cast<std::int64_t>(kDefaultApprovalTtlMs));
    CHECK(material->redacted == true);
    CHECK(material->summary_fields.at("executable") == "pytest");
    CHECK(material->summary_fields.at("cwd") == "/srv/proj");
    CHECK(material->summary_fields.at("command_summary").find(token) == std::string::npos);
    CHECK_FALSE(material->summary_fields.contains("api_key"));
    CHECK_FALSE(material->summary_fields.contains("raw_env"));

    const auto dto = material->ToJson();
    CHECK_FALSE(dto.contains("rawArguments"));
    CHECK_FALSE(dto.contains("args"));
    CHECK(dto.dump().find(token) == std::string::npos);
    CHECK(dto.dump().find("SHOULD_NEVER_APPEAR") == std::string::npos);
}

TEST_CASE("approval policy: marks requires_local_fallback when policy forbids material or required fields are missing") {
    SecretRedactor secrets;
    const auto policy = ApprovalMaterialPolicy::DefaultConservative("appr-p1");

    // ExternalAction defaults to local fallback and withholds summary fields.
    ApprovalRequestInput external;
    external.request_id = "req-ext";
    external.session_id = "20261219-120000-APPR01";
    external.tool_name = "deploy_prod";
    external.tool_class = ToolApprovalClass::ExternalAction;
    external.raw_arguments_json = R"({"action":"deploy","target":"prod-cluster"})";
    external.created_at_ms = 1000;

    auto ext_mat = ExtractApprovalDecisionMaterial(policy, external, secrets);
    REQUIRE(ext_mat.has_value());
    CHECK(ext_mat->requires_local_fallback == true);
    CHECK(ext_mat->fallback_reason == "remote_material_disabled");
    CHECK(ext_mat->summary_fields.empty());
    CHECK(ext_mat->arguments_sha256 == lubancode::platform::Sha256Hex(external.raw_arguments_json));

    // Remote reply cannot approve a request requiring local fallback.
    auto blocked_reply = VerifyApprovalReply(*ext_mat, MakeMatchingReply(*ext_mat), 1500);
    REQUIRE_FALSE(blocked_reply.has_value());
    CHECK(blocked_reply.error() == ApprovalPolicyError::LocalFallbackRequired);

    // Custom class also defaults to local fallback.
    ApprovalRequestInput custom = external;
    custom.request_id = "req-custom";
    custom.tool_name = "custom_plugin_tool";
    custom.tool_class = ToolApprovalClass::Custom;
    custom.raw_arguments_json = R"({"summary":"do something"})";
    auto custom_mat = ExtractApprovalDecisionMaterial(policy, custom, secrets);
    REQUIRE(custom_mat.has_value());
    CHECK(custom_mat->requires_local_fallback == true);

    // LocalOnly disables remote material for every class including ReadOnly.
    const auto local_only = ApprovalMaterialPolicy::LocalOnly("appr-local");
    auto cmd_mat = ExtractApprovalDecisionMaterial(
        local_only, MakeCommandRequest(R"({"executable":"ls","command_summary":"ls -la"})"), secrets);
    REQUIRE(cmd_mat.has_value());
    CHECK(cmd_mat->requires_local_fallback == true);
    CHECK(cmd_mat->summary_fields.empty());

    // Missing required field triggers local fallback rather than blind approval.
    auto missing_req = ExtractApprovalDecisionMaterial(
        policy, MakeCommandRequest(R"({"executable":"pytest"})"), secrets);
    REQUIRE(missing_req.has_value());
    CHECK(missing_req->requires_local_fallback == true);
    CHECK(missing_req->fallback_reason == "missing_required_material");
    CHECK(missing_req->summary_fields.empty());

    // Required field wholly redacted triggers local fallback as well.
    const std::string entire_cmd = "FAKE_ENTIRE_COMMAND_SECRET";
    RegisterSecret(secrets, entire_cmd);
    auto redacted_req = ExtractApprovalDecisionMaterial(
        policy,
        MakeCommandRequest(R"({"executable":"bash","command_summary":")" + entire_cmd + R"("})"),
        secrets);
    REQUIRE(redacted_req.has_value());
    CHECK(redacted_req->requires_local_fallback == true);
    CHECK(redacted_req->fallback_reason == "sensitive_material_withheld");
    CHECK(redacted_req->summary_fields.empty());
}

TEST_CASE("approval policy: VerifyApprovalReply binds request_id, arguments_sha256, expiry, and decision") {
    SecretRedactor secrets;
    const auto policy = ApprovalMaterialPolicy::DefaultConservative("appr-p1");
    auto input = MakeCommandRequest(R"({"executable":"git","command_summary":"git status"})", 1000);
    input.expires_at_ms = 5000;

    auto material = ExtractApprovalDecisionMaterial(policy, input, secrets);
    REQUIRE(material.has_value());
    REQUIRE_FALSE(material->requires_local_fallback);

    CHECK(VerifyApprovalReply(*material, MakeMatchingReply(*material, "approve", 2000), 2500).has_value());
    CHECK(VerifyApprovalReply(*material, MakeMatchingReply(*material, "deny", 2000), 2500).has_value());

    // Wrong request_id.
    auto bad_req = MakeMatchingReply(*material);
    bad_req.request_id = "req-other";
    auto r_req = VerifyApprovalReply(*material, bad_req, 2500);
    REQUIRE_FALSE(r_req.has_value());
    CHECK(r_req.error() == ApprovalPolicyError::RequestMismatch);

    // Wrong session_id.
    auto bad_sess = MakeMatchingReply(*material);
    bad_sess.session_id = "other-session";
    auto r_sess = VerifyApprovalReply(*material, bad_sess, 2500);
    REQUIRE_FALSE(r_sess.has_value());
    CHECK(r_sess.error() == ApprovalPolicyError::SessionMismatch);

    // Tampered arguments_sha256.
    auto bad_sha = MakeMatchingReply(*material);
    bad_sha.arguments_sha256 = lubancode::platform::Sha256Hex("different-args");
    auto r_sha = VerifyApprovalReply(*material, bad_sha, 2500);
    REQUIRE_FALSE(r_sha.has_value());
    CHECK(r_sha.error() == ApprovalPolicyError::ArgumentsDigestMismatch);

    // Policy version mismatch.
    auto bad_pol = MakeMatchingReply(*material);
    bad_pol.policy_version = "appr-p2";
    auto r_pol = VerifyApprovalReply(*material, bad_pol, 2500);
    REQUIRE_FALSE(r_pol.has_value());
    CHECK(r_pol.error() == ApprovalPolicyError::PolicyVersionMismatch);

    // Expired at exact boundary.
    auto r_exp = VerifyApprovalReply(*material, MakeMatchingReply(*material, "approve", 2000), 5000);
    REQUIRE_FALSE(r_exp.has_value());
    CHECK(r_exp.error() == ApprovalPolicyError::RequestExpired);

    auto r_late_reply = VerifyApprovalReply(*material, MakeMatchingReply(*material, "approve", 5000), 2500);
    REQUIRE_FALSE(r_late_reply.has_value());
    CHECK(r_late_reply.error() == ApprovalPolicyError::RequestExpired);

    // Empty / whitespace decision.
    auto r_empty = VerifyApprovalReply(*material, MakeMatchingReply(*material, "   ", 2000), 2500);
    REQUIRE_FALSE(r_empty.has_value());
    CHECK(r_empty.error() == ApprovalPolicyError::EmptyDecision);

    // Invalid decision token.
    auto r_invalid = VerifyApprovalReply(*material, MakeMatchingReply(*material, "maybe", 2000), 2500);
    REQUIRE_FALSE(r_invalid.has_value());
    CHECK(r_invalid.error() == ApprovalPolicyError::InvalidDecision);
}
