// Control/Node active registration DTOs, persistent node identity storage,
// health/readiness state model, HTTP/SSE framing, and request auth helpers
// (docs/architecture/remote-agent-deployment.md §3, §4).
//
// Security contract:
//   - Errors are fixed codes and never include secrets, tokens, or payloads.
//   - NodeReadiness keeps alive (process loop), online (authenticated link),
//     and accepting_work (capacity/policy) separate.
//   - HMAC-SHA256 reuses platform::Sha256Stream/Sha256Digest and compares
//     signatures in constant time.
//   - Identity files use UTF-8 paths, reparse-point rejection, bounded reads,
//     and crash-durable atomic replacement.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace lubancode::remote {

inline constexpr int kControlProtocolVersion = 1;
inline constexpr std::string_view kNodeIdentitySchema = "lubancore.remote.node-identity.v1";
inline constexpr std::size_t kMaxIdentityFileBytes = 16 * 1024;
inline constexpr std::size_t kMaxSseFrameBytes = 1024 * 1024;
inline constexpr std::size_t kMaxSseBufferBytes = 2 * 1024 * 1024;
inline constexpr std::int64_t kDefaultAuthMaxSkewMs = 300000;

enum class ProtocolError {
    InvalidIdentity,
    InvalidCredentialFingerprint,
    InvalidSchema,
    InvalidPayload,
    InvalidState,
    InvalidUtf8,
    ContainsNul,
    PayloadTooLarge,
    IoFailed,
    InvalidSseFrame,
    SseBufferOverflow,
    InvalidSignature,
    InvalidTimestamp,
    SignatureMismatch,
    InvalidBearerToken,
};

std::string_view ProtocolErrorCode(ProtocolError error) noexcept;

// Persistent identity established after first successful enrollment (§3).
// Never store a bare plaintext token in this struct.
struct NodeIdentity {
    std::string controller_id;
    std::string node_id;
    std::string credential_fingerprint;  // lowercase 64-char SHA-256 hex

    bool operator==(const NodeIdentity&) const = default;
};

std::string ComputeCredentialFingerprint(std::string_view credential);
std::expected<void, ProtocolError> ValidateNodeIdentity(const NodeIdentity& identity);

std::expected<NodeIdentity, ProtocolError> LoadNodeIdentity(const std::filesystem::path& path);
std::expected<NodeIdentity, ProtocolError> LoadNodeIdentityUtf8(const std::string& utf8_path);
std::expected<void, ProtocolError> SaveNodeIdentity(const std::filesystem::path& path,
                                                    const NodeIdentity& identity);
std::expected<void, ProtocolError> SaveNodeIdentityUtf8(const std::string& utf8_path,
                                                        const NodeIdentity& identity);

// Active registration handshake DTOs (§3).
struct HelloMessage {
    int protocol_version = kControlProtocolVersion;
    std::string program_version;
    std::string boot_id;
    std::string os;
    std::string arch;
    std::uint32_t worker_concurrency_limit = 1;
    std::string node_label;
    NodeIdentity identity;
    std::vector<std::string> allowed_projects;

    bool operator==(const HelloMessage&) const = default;
};

struct WelcomeMessage {
    int protocol_version = kControlProtocolVersion;
    std::string controller_id;
    std::string node_id;
    std::string connection_id;
    std::uint64_t connection_epoch = 0;
    std::uint64_t heartbeat_interval_ms = 0;
    std::uint64_t resume_cursor = 0;

    bool operator==(const WelcomeMessage&) const = default;
};

std::expected<nlohmann::json, ProtocolError> BuildHelloPayload(const HelloMessage& msg);
std::expected<HelloMessage, ProtocolError> ParseHelloPayload(const nlohmann::json& json);
std::expected<nlohmann::json, ProtocolError> BuildWelcomePayload(const WelcomeMessage& msg);
std::expected<WelcomeMessage, ProtocolError> ParseWelcomePayload(const nlohmann::json& json);

// Health & readiness states (§4). alive, online, and accepting_work remain
// distinct booleans so callers never conflate liveness with schedulability.
enum class NodeHealthState {
    Healthy,
    Degraded,
    Busy,
    Recovering,
    Offline,
};

std::string_view NodeHealthStateName(NodeHealthState state) noexcept;
std::optional<NodeHealthState> ParseNodeHealthState(std::string_view name) noexcept;

struct NodeReadiness {
    bool alive = false;
    bool online = false;
    bool accepting_work = false;
    NodeHealthState state = NodeHealthState::Offline;
    std::uint32_t active_workers = 0;
    std::uint32_t worker_concurrency_limit = 0;
    std::uint32_t active_experiments = 0;
    std::uint64_t last_contact_ms = 0;
    std::string reason_code;

    bool operator==(const NodeReadiness&) const = default;
};

std::expected<void, ProtocolError> ValidateNodeReadiness(const NodeReadiness& readiness);

struct HeartbeatPayload {
    int protocol_version = kControlProtocolVersion;
    std::string controller_id;
    std::string node_id;
    std::string boot_id;
    std::uint64_t connection_epoch = 0;
    std::uint64_t seq = 0;
    std::int64_t timestamp_ms = 0;
    NodeReadiness readiness;

    bool operator==(const HeartbeatPayload&) const = default;
};

std::expected<nlohmann::json, ProtocolError> BuildHeartbeatPayload(const HeartbeatPayload& hb);
std::expected<HeartbeatPayload, ProtocolError> ParseHeartbeatPayload(const nlohmann::json& json);

// HTTP/SSE framing encoder and bounded incremental parser.
struct SseEvent {
    std::string event;
    std::string id;
    std::string data;
    std::optional<std::uint64_t> retry_ms;

    bool operator==(const SseEvent&) const = default;
};

std::expected<std::string, ProtocolError> FormatSseEvent(const SseEvent& event);

class SseParser {
public:
    explicit SseParser(std::size_t max_buffer_bytes = kMaxSseBufferBytes,
                       std::size_t max_event_bytes = kMaxSseFrameBytes);

    std::expected<std::vector<SseEvent>, ProtocolError> Feed(std::string_view chunk);
    void Reset();
    std::size_t buffered_bytes() const noexcept;

private:
    std::expected<void, ProtocolError> ProcessLine(std::string_view line,
                                                   std::vector<SseEvent>& out);
    std::expected<void, ProtocolError> DispatchEvent(std::vector<SseEvent>& out);

    std::size_t max_buffer_bytes_;
    std::size_t max_event_bytes_;
    std::string current_line_;
    std::string current_event_;
    std::string current_id_;
    std::string current_data_;
    std::optional<std::uint64_t> current_retry_;
    bool pending_cr_ = false;
    bool has_data_ = false;
};

// Auth & integrity primitives (built on platform::Sha256Stream/Sha256Digest).
std::array<std::byte, 32> HmacSha256Digest(std::string_view key, std::string_view message);
std::string HmacSha256Hex(std::string_view key, std::string_view message);
bool ConstantTimeEqual(std::string_view a, std::string_view b) noexcept;

// Verifies an HTTP Authorization header ("Bearer <token>") against the
// expected token without short-circuiting or leaking token length.
bool VerifyBearerToken(std::string_view authorization_header,
                       std::string_view expected_token) noexcept;

std::string BuildCanonicalAuthMessage(std::string_view method, std::string_view path,
                                      std::int64_t timestamp_ms, std::string_view body_sha256_hex);

std::string SignRequestHmac(std::string_view secret_key, std::string_view method,
                            std::string_view path, std::int64_t timestamp_ms,
                            std::string_view body);

std::expected<void, ProtocolError> VerifyRequestHmac(
    std::string_view secret_key, std::string_view method, std::string_view path,
    std::int64_t timestamp_ms, std::string_view body, std::string_view signature_hex,
    std::int64_t now_ms, std::int64_t max_skew_ms = kDefaultAuthMaxSkewMs);

}  // namespace lubancode::remote
