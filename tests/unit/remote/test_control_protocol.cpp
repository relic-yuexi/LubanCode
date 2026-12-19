#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include "platform/paths.hpp"
#include "remote/control_protocol.hpp"

namespace {

using namespace lubancode::remote;

struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* name) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               lubancode::platform::Utf8ToPath(std::string("lubancode_") + name + "_" +
                                               std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace

TEST_CASE("control_protocol: NodeIdentity validation and persistent round-trip") {
    TempDir dir("node_identity");
    const auto file = dir.path / "identity.json";

    const NodeIdentity id{
        "ctrl-main-01",
        "node-exp-a",
        ComputeCredentialFingerprint("dummy-enrollment-material"),
    };
    REQUIRE(ValidateNodeIdentity(id).has_value());
    REQUIRE(SaveNodeIdentity(file, id).has_value());

    const auto loaded = LoadNodeIdentity(file);
    REQUIRE(loaded.has_value());
    CHECK(*loaded == id);

    // Reject uppercase/short fingerprint and invalid ID characters.
    NodeIdentity bad = id;
    bad.credential_fingerprint = "NOT_A_HASH";
    CHECK(ValidateNodeIdentity(bad).error() == ProtocolError::InvalidCredentialFingerprint);

    bad = id;
    bad.node_id = "../escape";
    CHECK(ValidateNodeIdentity(bad).error() == ProtocolError::InvalidIdentity);

    // UTF-8 path overload round-trip.
    const std::string utf8_file = lubancode::platform::PathToUtf8(dir.path / "utf8_id.json");
    REQUIRE(SaveNodeIdentityUtf8(utf8_file, id).has_value());
    const auto loaded_utf8 = LoadNodeIdentityUtf8(utf8_file);
    REQUIRE(loaded_utf8.has_value());
    CHECK(*loaded_utf8 == id);
}

TEST_CASE("control_protocol: HELLO/WELCOME round-trip and closed field enforcement") {
    const HelloMessage hello{
        kControlProtocolVersion,
        "1.2.3",
        "boot-abc-123",
        "linux",
        "x86_64",
        4,
        "lab-runner-1",
        {"ctrl-1", "node-1", ComputeCredentialFingerprint("node-key")},
        {"proj-alpha", "proj-beta"},
    };
    const auto encoded_hello = BuildHelloPayload(hello);
    REQUIRE(encoded_hello.has_value());
    const auto decoded_hello = ParseHelloPayload(*encoded_hello);
    REQUIRE(decoded_hello.has_value());
    CHECK(*decoded_hello == hello);

    auto extra = *encoded_hello;
    extra["unexpected"] = true;
    CHECK(ParseHelloPayload(extra).error() == ProtocolError::InvalidSchema);

    const WelcomeMessage welcome{
        kControlProtocolVersion, "ctrl-1", "node-1", "conn-42", 7, 15000, 128,
    };
    const auto encoded_welcome = BuildWelcomePayload(welcome);
    REQUIRE(encoded_welcome.has_value());
    const auto decoded_welcome = ParseWelcomePayload(*encoded_welcome);
    REQUIRE(decoded_welcome.has_value());
    CHECK(*decoded_welcome == welcome);
}

TEST_CASE("control_protocol: readiness separates alive/online/accepting and heartbeat round-trip") {
    NodeReadiness ready{true, true, true, NodeHealthState::Healthy, 1, 4, 2, 1000, "ok"};
    CHECK(ValidateNodeReadiness(ready).has_value());

    // Busy: alive and online, NOT accepting new work.
    NodeReadiness busy{true, true, false, NodeHealthState::Busy, 4, 4, 0, 1000,
                       "worker_limit_reached"};
    CHECK(ValidateNodeReadiness(busy).has_value());
    busy.accepting_work = true;
    CHECK(ValidateNodeReadiness(busy).error() == ProtocolError::InvalidState);

    // Recovering/Degraded cannot accept work.
    NodeReadiness recovering{true, true, true, NodeHealthState::Recovering, 0, 4, 0, 1000,
                             "recovering"};
    CHECK(ValidateNodeReadiness(recovering).error() == ProtocolError::InvalidState);

    NodeReadiness degraded{true, true, false, NodeHealthState::Degraded, 0, 4, 0, 1000,
                           "storage_degraded"};
    CHECK(ValidateNodeReadiness(degraded).has_value());

    // Offline cannot be online or accepting work.
    NodeReadiness offline{true, false, false, NodeHealthState::Offline, 0, 4, 0, 1000,
                          "unreachable"};
    CHECK(ValidateNodeReadiness(offline).has_value());
    offline.online = true;
    CHECK(ValidateNodeReadiness(offline).error() == ProtocolError::InvalidState);

    // Online cannot be !alive.
    NodeReadiness impossible{false, true, false, NodeHealthState::Degraded, 0, 4, 0, 1000, ""};
    CHECK(ValidateNodeReadiness(impossible).error() == ProtocolError::InvalidState);

    // Accepting when worker limit is full is rejected.
    NodeReadiness full_cap{true, true, true, NodeHealthState::Healthy, 4, 4, 0, 1000, "ok"};
    CHECK(ValidateNodeReadiness(full_cap).error() == ProtocolError::InvalidState);

    const HeartbeatPayload hb{
        kControlProtocolVersion, "ctrl-1", "node-1", "boot-1", 3, 9, 1700000000000LL, ready};
    const auto json = BuildHeartbeatPayload(hb);
    REQUIRE(json.has_value());
    const auto decoded = ParseHeartbeatPayload(*json);
    REQUIRE(decoded.has_value());
    CHECK(*decoded == hb);
}

TEST_CASE("control_protocol: SSE encoder and incremental parser handle split CRLF and multiline") {
    const SseEvent ev{"command.ack", "42", "line1\nline2\nline3", 2500};
    const auto wire = FormatSseEvent(ev);
    REQUIRE(wire.has_value());

    // Feed 1 byte at a time to verify split line-ending and field buffering.
    SseParser parser;
    std::vector<SseEvent> collected;
    for (std::size_t i = 0; i < wire->size(); ++i) {
        auto res = parser.Feed(std::string_view(*wire).substr(i, 1));
        REQUIRE(res.has_value());
        collected.insert(collected.end(), res->begin(), res->end());
    }
    REQUIRE(collected.size() == 1);
    CHECK(collected[0] == ev);

    // Comment lines and split \r\n across chunks.
    const std::string c1 = ": keepalive\r\nevent: ping\r";
    const std::string c2 = "\ndata: ok\r\n\r\n";
    auto r1 = parser.Feed(c1);
    REQUIRE(r1.has_value());
    CHECK(r1->empty());
    auto r2 = parser.Feed(c2);
    REQUIRE(r2.has_value());
    REQUIRE(r2->size() == 1);
    CHECK(r2->at(0).event == "ping");
    CHECK(r2->at(0).data == "ok");

    // Reject CRLF injection in event/id.
    CHECK(FormatSseEvent({"bad\nevent", "1", "x", std::nullopt}).error() ==
          ProtocolError::InvalidSseFrame);
    CHECK(FormatSseEvent({"ev", "bad\rid", "x", std::nullopt}).error() ==
          ProtocolError::InvalidSseFrame);

    // Reject buffer overflow.
    SseParser tiny(8, 8);
    CHECK(tiny.Feed("data: 0123456789\n\n").error() == ProtocolError::SseBufferOverflow);
}

TEST_CASE("control_protocol: RFC 4231 HMAC-SHA256, bearer auth, and request signing") {
    // RFC 4231 Test Case 2.
    CHECK(HmacSha256Hex("Jefe", "what do ya want for nothing?") ==
          "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");

    // Constant-time comparison.
    CHECK(ConstantTimeEqual("abcdef", "abcdef"));
    CHECK_FALSE(ConstantTimeEqual("abcdef", "abcdeg"));
    CHECK_FALSE(ConstantTimeEqual("abc", "abcd"));

    // Bearer verification.
    CHECK(VerifyBearerToken("Bearer my-secret-token-123", "my-secret-token-123"));
    CHECK(VerifyBearerToken("bearer my-secret-token-123", "my-secret-token-123"));
    CHECK_FALSE(VerifyBearerToken("Bearer wrong-token", "my-secret-token-123"));
    CHECK_FALSE(VerifyBearerToken("Basic my-secret-token-123", "my-secret-token-123"));
    CHECK_FALSE(VerifyBearerToken("Bearer ", "my-secret-token-123"));

    // Request signing & skew validation.
    const std::int64_t now_ms = 1700000000000LL;
    const std::string body = R"({"hello":"world"})";
    const std::string sig = SignRequestHmac("shared-key", "post", "/v1/nodes/register", now_ms, body);
    CHECK(VerifyRequestHmac("shared-key", "POST", "/v1/nodes/register", now_ms, body, sig, now_ms)
              .has_value());
    CHECK(VerifyRequestHmac("shared-key", "POST", "/v1/nodes/register", now_ms, R"({"x":1})", sig,
                            now_ms)
              .error() == ProtocolError::SignatureMismatch);
    CHECK(VerifyRequestHmac("shared-key", "POST", "/v1/nodes/register", now_ms - 400000, body, sig,
                            now_ms)
              .error() == ProtocolError::InvalidTimestamp);
}
