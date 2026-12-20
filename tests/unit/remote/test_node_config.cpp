#include <doctest/doctest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "remote/node_config.hpp"

using namespace lubancode::remote;

namespace {
std::expected<NodeConfig, RemoteConfigError> ParseNodeJsonText(std::string_view text) {
    return ParseNodeConfigJson(text);
}
std::expected<ControlConfig, RemoteConfigError> ParseControlJsonText(std::string_view text) {
    return ParseControlConfigJson(text);
}
}  // namespace

TEST_CASE("node_config: valid JSON and TOML node configs match with defaults") {
    const std::string json = R"({
        "control_url": "https://control.example:7443",
        "credential_env": "LUBANCODE_NODE_ENROLL_TOKEN",
        "state_dir": "./node-state"
    })";
    const auto from_json = ParseNodeJsonText(json);
    REQUIRE(from_json.has_value());
    CHECK(from_json->control_url == "https://control.example:7443");
    CHECK(from_json->credential_env == "LUBANCODE_NODE_ENROLL_TOKEN");
    CHECK_FALSE(from_json->credential_file.has_value());
    CHECK(from_json->state_dir == "./node-state");
    CHECK(from_json->worker_concurrency_limit == kDefaultWorkerConcurrencyLimit);
    CHECK_FALSE(from_json->allow_full_tool_results);
    CHECK(from_json->preview_max_bytes == kDefaultResultPreviewBytes);
    CHECK(from_json->heartbeat_interval_ms == kDefaultHeartbeatIntervalMs);
    CHECK(from_json->node_label.empty());

    const auto policy = from_json->BuildResultSyncPolicy();
    REQUIRE(policy.has_value());
    CHECK_FALSE(policy->allow_full_tool_results());
    CHECK(policy->preview_max_bytes() == kDefaultResultPreviewBytes);

    const std::string toml = R"(
# Node configuration
[node]
control_url = "https://control.example:7443"
credential_env = 'LUBANCODE_NODE_ENROLL_TOKEN'
state_dir = "./node-state"
)";
    const auto from_toml = ParseNodeConfigToml(toml);
    REQUIRE(from_toml.has_value());
    CHECK(*from_toml == *from_json);
}

TEST_CASE("node_config: explicit fields, credential_file, and loopback http/ws") {
    const std::string toml = R"(
[node]
control_url = "http://127.0.0.1:7443"
credential_file = "/etc/lubancode/node.token"
state_dir = "/var/lib/lubancode"
worker_concurrency_limit = 8
allow_full_tool_results = true
preview_max_bytes = 8192
heartbeat_interval_ms = 30_000 # inline comment
node_label = "exp-node-01"
policy_version = "node-policy-2"
)";
    const auto parsed = ParseNodeConfigToml(toml);
    REQUIRE(parsed.has_value());
    CHECK(parsed->control_url == "http://127.0.0.1:7443");
    CHECK_FALSE(parsed->credential_env.has_value());
    CHECK(parsed->credential_file == "/etc/lubancode/node.token");
    CHECK(parsed->worker_concurrency_limit == 8);
    CHECK(parsed->allow_full_tool_results);
    CHECK(parsed->preview_max_bytes == 8192);
    CHECK(parsed->heartbeat_interval_ms == 30000);
    CHECK(parsed->node_label == "exp-node-01");
    CHECK(parsed->policy_version == "node-policy-2");

    const auto wss_json = ParseNodeJsonText(R"({
        "control_url": "wss://control.example:7443/ws",
        "credential_env": "NODE_TOKEN",
        "state_dir": "./state"
    })");
    REQUIRE(wss_json.has_value());

    const auto ws_loopback = ParseNodeJsonText(R"({
        "control_url": "ws://localhost:7443/ws",
        "credential_env": "NODE_TOKEN",
        "state_dir": "./state"
    })");
    REQUIRE(ws_loopback.has_value());
}

TEST_CASE("node_config: rejects legacy tool_result_sync, unknown keys, and bare tokens") {
    const std::vector<std::string> bad_json{
        R"({"control_url":"https://a.example","credential_env":"TOK","state_dir":"./s","tool_result_sync":"full"})",
        R"({"control_url":"https://a.example","credential_env":"TOK","state_dir":"./s","unknown_key":1})",
        R"({"control_url":"https://a.example","credential_env":"TOK","state_dir":"./s","token":"secret"})",
        R"({"control_url":"https://a.example","credential_env":"TOK","state_dir":"./s","enrollment_token":"secret"})",
    };
    const auto legacy = ParseNodeJsonText(bad_json[0]);
    REQUIRE_FALSE(legacy.has_value());
    CHECK(legacy.error() == RemoteConfigError::LegacyToolResultSyncRejected);
    CHECK(RemoteConfigErrorCode(legacy.error()) ==
          "remote_config_legacy_tool_result_sync_rejected");

    for (std::size_t i = 1; i < bad_json.size(); ++i) {
        const auto res = ParseNodeJsonText(bad_json[i]);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error() == RemoteConfigError::UnknownField);
    }

    const auto legacy_toml = ParseNodeConfigToml(R"(
[node]
control_url = "https://a.example"
credential_env = "TOK"
state_dir = "./s"
tool_result_sync = "preview"
)");
    REQUIRE_FALSE(legacy_toml.has_value());
    CHECK(legacy_toml.error() == RemoteConfigError::LegacyToolResultSyncRejected);

    const auto wrong_section = ParseNodeConfigToml(R"(
[session]
tool_result_sync = "full"
)");
    REQUIRE_FALSE(wrong_section.has_value());
}

TEST_CASE("node_config: rejects invalid URLs, credentials, types, bounds, UTF-8, NUL, duplicates") {
    // Non-loopback plaintext HTTP rejected.
    CHECK_FALSE(ParseNodeJsonText(R"({
        "control_url": "http://control.example:7443",
        "credential_env": "NODE_TOKEN",
        "state_dir": "./s"
    })")
                    .has_value());

    // Embedded credentials in URL rejected.
    CHECK_FALSE(ParseNodeJsonText(R"({
        "control_url": "https://user:pass@control.example:7443",
        "credential_env": "NODE_TOKEN",
        "state_dir": "./s"
    })")
                    .has_value());

    // Missing both or specifying both credential sources rejected.
    const auto missing_cred = ParseNodeJsonText(R"({
        "control_url": "https://control.example:7443",
        "state_dir": "./s"
    })");
    REQUIRE_FALSE(missing_cred.has_value());
    CHECK(missing_cred.error() == RemoteConfigError::InvalidCredentialConfig);

    const auto dual_cred = ParseNodeJsonText(R"({
        "control_url": "https://control.example:7443",
        "credential_env": "TOK",
        "credential_file": "/tmp/tok",
        "state_dir": "./s"
    })");
    REQUIRE_FALSE(dual_cred.has_value());
    CHECK(dual_cred.error() == RemoteConfigError::InvalidCredentialConfig);

    // Out-of-range concurrency, preview, and heartbeat bounds.
    const auto bad_conc = ParseNodeJsonText(R"({
        "control_url": "https://control.example:7443",
        "credential_env": "TOK",
        "state_dir": "./s",
        "worker_concurrency_limit": 0
    })");
    REQUIRE_FALSE(bad_conc.has_value());
    CHECK(bad_conc.error() == RemoteConfigError::InvalidConcurrencyLimit);

    const auto high_conc = ParseNodeJsonText(R"({
        "control_url": "https://control.example:7443",
        "credential_env": "TOK",
        "state_dir": "./s",
        "worker_concurrency_limit": 65
    })");
    REQUIRE_FALSE(high_conc.has_value());
    CHECK(high_conc.error() == RemoteConfigError::InvalidConcurrencyLimit);

    const auto bad_preview = ParseNodeJsonText(R"({
        "control_url": "https://control.example:7443",
        "credential_env": "TOK",
        "state_dir": "./s",
        "preview_max_bytes": 65537
    })");
    REQUIRE_FALSE(bad_preview.has_value());
    CHECK(bad_preview.error() == RemoteConfigError::InvalidPreviewLimit);

    const auto bad_hb = ParseNodeJsonText(R"({
        "control_url": "https://control.example:7443",
        "credential_env": "TOK",
        "state_dir": "./s",
        "heartbeat_interval_ms": 500
    })");
    REQUIRE_FALSE(bad_hb.has_value());
    CHECK(bad_hb.error() == RemoteConfigError::InvalidHeartbeatInterval);

    // Wrong types (string for bool, float for int).
    CHECK_FALSE(ParseNodeJsonText(R"({
        "control_url": "https://control.example:7443",
        "credential_env": "TOK",
        "state_dir": "./s",
        "allow_full_tool_results": "true"
    })")
                    .has_value());

    CHECK_FALSE(ParseNodeConfigToml(R"(
[node]
control_url = "https://control.example:7443"
credential_env = "TOK"
state_dir = "./s"
preview_max_bytes = 4096.0
)")
                    .has_value());

    // Duplicate keys in JSON and TOML.
    const auto dup_json = ParseNodeJsonText(R"({
        "control_url": "https://a.example",
        "control_url": "https://b.example",
        "credential_env": "TOK",
        "state_dir": "./s"
    })");
    REQUIRE_FALSE(dup_json.has_value());
    CHECK(dup_json.error() == RemoteConfigError::DuplicateKey);

    const auto dup_toml = ParseNodeConfigToml(R"(
[node]
control_url = "https://a.example"
control_url = "https://b.example"
credential_env = "TOK"
state_dir = "./s"
)");
    REQUIRE_FALSE(dup_toml.has_value());
    CHECK(dup_toml.error() == RemoteConfigError::DuplicateKey);

    // Invalid UTF-8 and raw NUL bytes.
    const std::string bad_utf8 =
        "{\"control_url\":\"https://a.example\",\"credential_env\":\"TOK\","
        "\"state_dir\":\"./s\",\"node_label\":\"\xC0\xAF\"}";
    const auto utf8_err = ParseNodeJsonText(bad_utf8);
    REQUIRE_FALSE(utf8_err.has_value());
    CHECK(utf8_err.error() == RemoteConfigError::InvalidUtf8);

    std::string with_nul =
        "{\"control_url\":\"https://a.example\",\"credential_env\":\"TOK\",\"state_dir\":\"./s\"}";
    with_nul.push_back('\0');
    const auto nul_err = ParseNodeJsonText(with_nul);
    REQUIRE_FALSE(nul_err.has_value());
    CHECK(nul_err.error() == RemoteConfigError::ContainsNul);

    const auto escaped_nul = ParseNodeJsonText(R"({
        "control_url": "https://a.example",
        "credential_env": "TOK",
        "state_dir": "./s",
        "node_label": "abc\u0000def"
    })");
    REQUIRE_FALSE(escaped_nul.has_value());
    CHECK(escaped_nul.error() == RemoteConfigError::ContainsNul);
}

TEST_CASE("node_config: control config JSON and TOML parsing") {
    const auto from_json = ParseControlJsonText(R"({
        "listen_addr": "127.0.0.1:7443",
        "state_dir": "./control-state",
        "credential_env": "LUBANCODE_CONTROL_SECRET",
        "heartbeat_interval_ms": 10000
    })");
    REQUIRE(from_json.has_value());
    CHECK(from_json->listen_addr == "127.0.0.1:7443");
    CHECK(from_json->state_dir == "./control-state");
    CHECK(from_json->credential_env == "LUBANCODE_CONTROL_SECRET");
    CHECK(from_json->heartbeat_interval_ms == 10000);

    const auto from_toml = ParseControlConfigToml(R"(
[control]
listen_addr = "127.0.0.1:7443"
state_dir = "./control-state"
credential_env = "LUBANCODE_CONTROL_SECRET"
heartbeat_interval_ms = 10000
)");
    REQUIRE(from_toml.has_value());
    CHECK(*from_toml == *from_json);

    // Control config rejects [node] section and legacy tool_result_sync.
    CHECK_FALSE(ParseControlConfigToml("[node]\nstate_dir = \"./s\"\n").has_value());
    const auto legacy =
        ParseControlJsonText(R"({"state_dir":"./s","tool_result_sync":"preview"})");
    REQUIRE_FALSE(legacy.has_value());
    CHECK(legacy.error() == RemoteConfigError::LegacyToolResultSyncRejected);
}
