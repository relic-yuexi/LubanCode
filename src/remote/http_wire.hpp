// HTTP/SSE wire contracts, authenticated Control router, in-memory loopback
// client, and libcurl-backed HTTP client (via net::PerformFullHttpRequest) for
// distributed Control/Node communication.
//
// Security contract:
//   - All /api/v1/remote/* endpoints require HMAC-SHA256 request signing or
//     constant-time Bearer token verification (never unauthenticated).
//   - /healthz and /readyz return minimal status JSON with zero secrets.
//   - Error responses return fixed JSON error codes without echoing secrets,
//     tokens, headers, or request payloads.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "net/http_transport.hpp"
#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/control_protocol.hpp"
#include "remote/outbox.hpp"
#include "remote/result_chunker.hpp"
#include "remote/ui_stream.hpp"

namespace lubancode::remote {

inline constexpr std::string_view kHeaderAuthorization = "Authorization";
inline constexpr std::string_view kHeaderNodeId = "X-Luban-Node-Id";
inline constexpr std::string_view kHeaderTimestampMs = "X-Luban-Timestamp-Ms";
inline constexpr std::string_view kHeaderSignature = "X-Luban-Signature";
inline constexpr std::string_view kHeaderConnectionEpoch = "X-Luban-Connection-Epoch";
inline constexpr std::string_view kHeaderMaxItems = "X-Luban-Max-Items";

inline constexpr std::string_view kRouteHealthz = "/healthz";
inline constexpr std::string_view kRouteReadyz = "/readyz";
inline constexpr std::string_view kRouteHello = "/api/v1/remote/hello";
inline constexpr std::string_view kRouteHeartbeat = "/api/v1/remote/heartbeat";
inline constexpr std::string_view kRouteCommandsSse = "/api/v1/remote/commands/sse";
inline constexpr std::string_view kRouteCommandReceipt = "/api/v1/remote/commands/receipt";
inline constexpr std::string_view kRouteUiStream = "/api/v1/remote/ui-stream";
inline constexpr std::string_view kRouteResultChunks = "/api/v1/remote/result-chunks";
inline constexpr std::string_view kRouteApprovals = "/api/v1/remote/approvals";

struct HttpWireRequest {
    std::string method;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

struct HttpWireResponse {
    int status = 200;
    std::string content_type = "application/json; charset=utf-8";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

class RemoteControlClient {
public:
    virtual ~RemoteControlClient() = default;

    virtual std::expected<WelcomeMessage, std::string> Hello(
        const HelloMessage& hello,
        std::string_view proof_secret,
        std::int64_t now_ms) = 0;

    virtual std::expected<void, std::string> Heartbeat(
        const HeartbeatPayload& heartbeat,
        std::string_view secret,
        std::int64_t now_ms) = 0;

    virtual std::expected<std::vector<QueuedCommandRecord>, std::string> PollCommands(
        std::string_view node_id,
        std::uint64_t connection_epoch,
        std::string_view secret,
        std::int64_t now_ms,
        std::size_t max_items = 32) = 0;

    virtual std::expected<void, std::string> AckCommand(
        const CommandReceipt& receipt,
        std::string_view secret,
        std::int64_t now_ms) = 0;

    virtual std::expected<UiStreamAck, std::string> PushUiStream(
        std::string_view node_id,
        std::string_view session_id,
        std::string_view ui_stream_id,
        const std::vector<UiStreamRecord>& records,
        std::string_view secret,
        std::int64_t now_ms) = 0;

    virtual std::expected<std::optional<AssembledToolResult>, std::string> PushResultChunk(
        std::string_view node_id,
        const ResultChunk& chunk,
        bool node_allow_full,
        std::string_view policy_version,
        std::string_view secret,
        std::int64_t now_ms) = 0;

    virtual std::expected<void, std::string> PushApprovalMaterial(
        std::string_view node_id,
        const ApprovalDecisionMaterial& material,
        std::string_view secret,
        std::int64_t now_ms) = 0;
};

struct ControlHttpRouterOptions {
    std::function<std::optional<std::string>(std::string_view node_id)> node_secret_lookup;
    std::function<std::int64_t()> clock_ms;
    std::int64_t auth_max_skew_ms = kDefaultAuthMaxSkewMs;
};

class ControlHttpRouter {
public:
    explicit ControlHttpRouter(ControlCoordinator& coordinator,
                               ControlHttpRouterOptions options = {});

    HttpWireResponse Handle(const HttpWireRequest& request) const;

private:
    struct AuthOutcome {
        std::string node_id;
        std::string proof_secret;
    };

    std::int64_t NowMs() const;
    std::expected<AuthOutcome, HttpWireResponse> AuthenticateNode(
        const HttpWireRequest& request,
        bool allow_enrollment_bearer,
        std::int64_t now_ms) const;

    HttpWireResponse HandleHello(const HttpWireRequest& request, std::int64_t now_ms) const;
    HttpWireResponse HandleHeartbeat(const HttpWireRequest& request, std::int64_t now_ms) const;
    HttpWireResponse HandlePollCommandsSse(const HttpWireRequest& request,
                                           std::int64_t now_ms) const;
    HttpWireResponse HandleCommandReceipt(const HttpWireRequest& request,
                                          std::int64_t now_ms) const;
    HttpWireResponse HandleUiStream(const HttpWireRequest& request, std::int64_t now_ms) const;
    HttpWireResponse HandleResultChunk(const HttpWireRequest& request, std::int64_t now_ms) const;
    HttpWireResponse HandleApproval(const HttpWireRequest& request, std::int64_t now_ms) const;

    ControlCoordinator& coordinator_;
    ControlHttpRouterOptions options_;
};

class InMemoryControlClient final : public RemoteControlClient {
public:
    explicit InMemoryControlClient(ControlHttpRouter& router);

    void SetDisconnected(bool disconnected) noexcept { disconnected_.store(disconnected); }
    bool is_disconnected() const noexcept { return disconnected_.load(); }

    std::expected<WelcomeMessage, std::string> Hello(
        const HelloMessage& hello,
        std::string_view proof_secret,
        std::int64_t now_ms) override;

    std::expected<void, std::string> Heartbeat(
        const HeartbeatPayload& heartbeat,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<std::vector<QueuedCommandRecord>, std::string> PollCommands(
        std::string_view node_id,
        std::uint64_t connection_epoch,
        std::string_view secret,
        std::int64_t now_ms,
        std::size_t max_items = 32) override;

    std::expected<void, std::string> AckCommand(
        const CommandReceipt& receipt,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<UiStreamAck, std::string> PushUiStream(
        std::string_view node_id,
        std::string_view session_id,
        std::string_view ui_stream_id,
        const std::vector<UiStreamRecord>& records,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<std::optional<AssembledToolResult>, std::string> PushResultChunk(
        std::string_view node_id,
        const ResultChunk& chunk,
        bool node_allow_full,
        std::string_view policy_version,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<void, std::string> PushApprovalMaterial(
        std::string_view node_id,
        const ApprovalDecisionMaterial& material,
        std::string_view secret,
        std::int64_t now_ms) override;

private:
    std::expected<HttpWireResponse, std::string> Dispatch(const HttpWireRequest& req);

    ControlHttpRouter& router_;
    std::atomic<bool> disconnected_{false};
};

class HttpControlClient final : public RemoteControlClient {
public:
    explicit HttpControlClient(std::string base_url,
                               net::FullHttpLimits limits = {},
                               const std::atomic<bool>* cancel = nullptr);

    std::expected<WelcomeMessage, std::string> Hello(
        const HelloMessage& hello,
        std::string_view proof_secret,
        std::int64_t now_ms) override;

    std::expected<void, std::string> Heartbeat(
        const HeartbeatPayload& heartbeat,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<std::vector<QueuedCommandRecord>, std::string> PollCommands(
        std::string_view node_id,
        std::uint64_t connection_epoch,
        std::string_view secret,
        std::int64_t now_ms,
        std::size_t max_items = 32) override;

    std::expected<void, std::string> AckCommand(
        const CommandReceipt& receipt,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<UiStreamAck, std::string> PushUiStream(
        std::string_view node_id,
        std::string_view session_id,
        std::string_view ui_stream_id,
        const std::vector<UiStreamRecord>& records,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<std::optional<AssembledToolResult>, std::string> PushResultChunk(
        std::string_view node_id,
        const ResultChunk& chunk,
        bool node_allow_full,
        std::string_view policy_version,
        std::string_view secret,
        std::int64_t now_ms) override;

    std::expected<void, std::string> PushApprovalMaterial(
        std::string_view node_id,
        const ApprovalDecisionMaterial& material,
        std::string_view secret,
        std::int64_t now_ms) override;

private:
    std::expected<HttpWireResponse, std::string> Dispatch(const HttpWireRequest& req);

    std::string base_url_;
    net::FullHttpLimits limits_;
    const std::atomic<bool>* cancel_ = nullptr;
};

}  // namespace lubancode::remote
