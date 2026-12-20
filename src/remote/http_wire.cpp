#include "remote/http_wire.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <utility>

#include <nlohmann/json.hpp>

#include "platform/text_encoding.hpp"

namespace lubancode::remote {
namespace {

bool AsciiEqualIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::optional<std::string_view> FindHeader(
    const std::vector<std::pair<std::string, std::string>>& headers,
    std::string_view name) noexcept {
    for (const auto& [k, v] : headers) {
        if (AsciiEqualIgnoreCase(k, name)) {
            return v;
        }
    }
    return std::nullopt;
}

std::string UpperAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string_view StripQuery(std::string_view path) noexcept {
    const auto pos = path.find('?');
    return pos == std::string_view::npos ? path : path.substr(0, pos);
}

std::optional<std::string_view> FindQueryParam(std::string_view path,
                                               std::string_view key) noexcept {
    const auto qpos = path.find('?');
    if (qpos == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view query = path.substr(qpos + 1);
    while (!query.empty()) {
        const auto amp = query.find('&');
        const std::string_view pair =
            amp == std::string_view::npos ? query : query.substr(0, amp);
        const auto eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
            return pair.substr(eq + 1);
        }
        if (amp == std::string_view::npos) {
            break;
        }
        query.remove_prefix(amp + 1);
    }
    return std::nullopt;
}

bool ParseInt64Strict(std::string_view text, std::int64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    std::int64_t val = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto res = std::from_chars(begin, end, val);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out = val;
    return true;
}

bool ParseUint64Strict(std::string_view text, std::uint64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    std::uint64_t val = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto res = std::from_chars(begin, end, val);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out = val;
    return true;
}

std::optional<std::string_view> ExtractBearerToken(std::string_view header) noexcept {
    if (header.size() <= 7) {
        return std::nullopt;
    }
    if (!AsciiEqualIgnoreCase(header.substr(0, 6), "bearer") || header[6] != ' ') {
        return std::nullopt;
    }
    const std::string_view token = header.substr(7);
    if (token.empty() || token.find(' ') != std::string_view::npos) {
        return std::nullopt;
    }
    for (char raw : token) {
        const auto ch = static_cast<unsigned char>(raw);
        if (ch < 0x20 || ch == 0x7f) {
            return std::nullopt;
        }
    }
    return token;
}

HttpWireResponse JsonResponse(int status, const nlohmann::json& payload) {
    HttpWireResponse res;
    res.status = status;
    res.content_type = "application/json; charset=utf-8";
    res.body = payload.dump();
    return res;
}

HttpWireResponse ErrorResponse(int status, std::string_view code) {
    return JsonResponse(status, nlohmann::json{{"error", std::string(code)}});
}

int CoordinatorErrorToHttpStatus(CoordinatorError error) noexcept {
    switch (error) {
        case CoordinatorError::InvalidConfig:
        case CoordinatorError::InvalidIdentity:
        case CoordinatorError::InvalidPayload:
        case CoordinatorError::ApprovalPolicyFailed:
        case CoordinatorError::ResultChunkFailed:
            return 400;
        case CoordinatorError::InvalidToken:
        case CoordinatorError::TokenExpired:
        case CoordinatorError::TokenExhausted:
        case CoordinatorError::Unauthorized:
            return 401;
        case CoordinatorError::ControllerMismatch:
        case CoordinatorError::ProjectNotAllowed:
        case CoordinatorError::FullResultSyncDisabled:
            return 403;
        case CoordinatorError::NodeNotFound:
        case CoordinatorError::SessionNotFound:
        case CoordinatorError::CommandNotFound:
        case CoordinatorError::ApprovalNotFound:
            return 404;
        case CoordinatorError::NodeAlreadyConnected:
        case CoordinatorError::StaleConnectionEpoch:
        case CoordinatorError::CommandConflict:
        case CoordinatorError::UiStreamConflict:
        case CoordinatorError::InvalidState:
            return 409;
        case CoordinatorError::IoFailed:
        case CoordinatorError::CorruptState:
            return 500;
    }
    return 500;
}

std::string ExtractErrorCode(const HttpWireResponse& res) {
    const auto parsed = nlohmann::json::parse(res.body, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object() &&
        parsed.contains("error") && parsed["error"].is_string()) {
        return parsed["error"].get<std::string>();
    }
    return "http_" + std::to_string(res.status);
}

std::string MapHttpTransportError(net::FullHttpErrorKind kind) {
    switch (kind) {
        case net::FullHttpErrorKind::Cancelled: return "cancelled";
        case net::FullHttpErrorKind::Timeout: return "timeout";
        case net::FullHttpErrorKind::ResponseHeaderTooLarge:
        case net::FullHttpErrorKind::ResponseBodyTooLarge:
            return "response_too_large";
        case net::FullHttpErrorKind::DnsFailed: return "dns_failed";
        case net::FullHttpErrorKind::TlsFailed: return "tls_failed";
        case net::FullHttpErrorKind::NetworkFailed: return "network_failed";
    }
    return "network_failed";
}

void AttachSignedHeaders(HttpWireRequest& req,
                         std::string_view node_id,
                         std::string_view secret,
                         std::int64_t now_ms) {
    req.headers.emplace_back(std::string(kHeaderNodeId), std::string(node_id));
    req.headers.emplace_back(std::string(kHeaderTimestampMs), std::to_string(now_ms));
    const std::string sig = SignRequestHmac(secret, req.method, req.path, now_ms, req.body);
    req.headers.emplace_back(std::string(kHeaderSignature), sig);
}

HttpWireRequest BuildHelloRequest(const HelloMessage& hello,
                                  std::string_view proof_secret,
                                  std::int64_t now_ms,
                                  std::string& out_error) {
    HttpWireRequest req;
    auto payload = BuildHelloPayload(hello);
    if (!payload) {
        out_error = std::string(ProtocolErrorCode(payload.error()));
        return req;
    }
    req.method = "POST";
    req.path = std::string(kRouteHello);
    req.body = payload->dump();
    req.headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    req.headers.emplace_back(std::string(kHeaderAuthorization),
                             "Bearer " + std::string(proof_secret));
    AttachSignedHeaders(req, hello.identity.node_id, proof_secret, now_ms);
    return req;
}

HttpWireRequest BuildHeartbeatRequest(const HeartbeatPayload& hb,
                                      std::string_view secret,
                                      std::int64_t now_ms,
                                      std::string& out_error) {
    HttpWireRequest req;
    auto payload = BuildHeartbeatPayload(hb);
    if (!payload) {
        out_error = std::string(ProtocolErrorCode(payload.error()));
        return req;
    }
    req.method = "POST";
    req.path = std::string(kRouteHeartbeat);
    req.body = payload->dump();
    req.headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    AttachSignedHeaders(req, hb.node_id, secret, now_ms);
    return req;
}

HttpWireRequest BuildPollCommandsRequest(std::string_view node_id,
                                         std::uint64_t connection_epoch,
                                         std::string_view secret,
                                         std::int64_t now_ms,
                                         std::size_t max_items) {
    HttpWireRequest req;
    req.method = "GET";
    req.path = std::string(kRouteCommandsSse);
    req.headers.emplace_back(std::string(kHeaderConnectionEpoch),
                             std::to_string(connection_epoch));
    req.headers.emplace_back(std::string(kHeaderMaxItems), std::to_string(max_items));
    AttachSignedHeaders(req, node_id, secret, now_ms);
    return req;
}

HttpWireRequest BuildAckCommandRequest(const CommandReceipt& receipt,
                                       std::string_view secret,
                                       std::int64_t now_ms) {
    HttpWireRequest req;
    req.method = "POST";
    req.path = std::string(kRouteCommandReceipt);
    req.body = CommandReceiptToJson(receipt).dump();
    req.headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    AttachSignedHeaders(req, receipt.target_node_id, secret, now_ms);
    return req;
}

HttpWireRequest BuildUiStreamRequest(std::string_view node_id,
                                     std::string_view session_id,
                                     std::string_view ui_stream_id,
                                     const std::vector<UiStreamRecord>& records,
                                     std::string_view secret,
                                     std::int64_t now_ms) {
    nlohmann::json recs = nlohmann::json::array();
    for (const auto& rec : records) {
        recs.push_back(rec.ToJson());
    }
    const nlohmann::json body{
        {"nodeId", std::string(node_id)},
        {"sessionId", std::string(session_id)},
        {"uiStreamId", std::string(ui_stream_id)},
        {"records", std::move(recs)},
    };
    HttpWireRequest req;
    req.method = "POST";
    req.path = std::string(kRouteUiStream);
    req.body = body.dump();
    req.headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    AttachSignedHeaders(req, node_id, secret, now_ms);
    return req;
}

HttpWireRequest BuildResultChunkRequest(std::string_view node_id,
                                        const ResultChunk& chunk,
                                        bool node_allow_full,
                                        std::string_view policy_version,
                                        std::string_view secret,
                                        std::int64_t now_ms) {
    const nlohmann::json body{
        {"nodeId", std::string(node_id)},
        {"nodeAllowFull", node_allow_full},
        {"policyVersion", std::string(policy_version)},
        {"chunk", chunk.ToJson()},
    };
    HttpWireRequest req;
    req.method = "POST";
    req.path = std::string(kRouteResultChunks);
    req.body = body.dump();
    req.headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    AttachSignedHeaders(req, node_id, secret, now_ms);
    return req;
}

HttpWireRequest BuildApprovalRequest(std::string_view node_id,
                                     const ApprovalDecisionMaterial& material,
                                     std::string_view secret,
                                     std::int64_t now_ms) {
    const nlohmann::json body{
        {"nodeId", std::string(node_id)},
        {"material", material.ToJson()},
    };
    HttpWireRequest req;
    req.method = "POST";
    req.path = std::string(kRouteApprovals);
    req.body = body.dump();
    req.headers.emplace_back("Content-Type", "application/json; charset=utf-8");
    AttachSignedHeaders(req, node_id, secret, now_ms);
    return req;
}

std::expected<WelcomeMessage, std::string> ParseHelloResponse(const HttpWireResponse& res) {
    if (res.status < 200 || res.status >= 300) {
        return std::unexpected(ExtractErrorCode(res));
    }
    const auto parsed = nlohmann::json::parse(res.body, nullptr, false);
    if (parsed.is_discarded()) {
        return std::unexpected("invalid_response");
    }
    auto welcome = ParseWelcomePayload(parsed);
    if (!welcome) {
        return std::unexpected(std::string(ProtocolErrorCode(welcome.error())));
    }
    return *welcome;
}

std::expected<void, std::string> ParseEmptyOkResponse(const HttpWireResponse& res) {
    if (res.status < 200 || res.status >= 300) {
        return std::unexpected(ExtractErrorCode(res));
    }
    return {};
}

std::expected<std::vector<QueuedCommandRecord>, std::string> ParsePollCommandsResponse(
    const HttpWireResponse& res) {
    if (res.status < 200 || res.status >= 300) {
        return std::unexpected(ExtractErrorCode(res));
    }
    SseParser parser;
    auto events = parser.Feed(res.body);
    if (!events) {
        return std::unexpected(std::string(ProtocolErrorCode(events.error())));
    }
    std::vector<QueuedCommandRecord> commands;
    for (const auto& ev : *events) {
        if (ev.event != "command") {
            continue;
        }
        const auto parsed = nlohmann::json::parse(ev.data, nullptr, false);
        if (parsed.is_discarded()) {
            return std::unexpected("invalid_sse_command");
        }
        auto cmd = QueuedCommandRecord::FromJson(parsed);
        if (!cmd) {
            return std::unexpected(std::string(CoordinatorErrorCode(cmd.error())));
        }
        commands.push_back(std::move(*cmd));
    }
    return commands;
}

std::expected<UiStreamAck, std::string> ParseUiStreamAckResponse(const HttpWireResponse& res) {
    if (res.status < 200 || res.status >= 300) {
        return std::unexpected(ExtractErrorCode(res));
    }
    const auto parsed = nlohmann::json::parse(res.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() ||
        !parsed.contains("uiStreamId") || !parsed["uiStreamId"].is_string() ||
        !parsed.contains("ackedUiSeq") || !parsed["ackedUiSeq"].is_number_unsigned() ||
        !parsed.contains("duplicateCount") || !parsed["duplicateCount"].is_number_unsigned()) {
        return std::unexpected("invalid_response");
    }
    return UiStreamAck{
        parsed["uiStreamId"].get<std::string>(),
        parsed["ackedUiSeq"].get<std::uint64_t>(),
        parsed["duplicateCount"].get<std::size_t>(),
    };
}

std::expected<std::optional<AssembledToolResult>, std::string> ParseResultChunkResponse(
    const HttpWireResponse& res) {
    if (res.status < 200 || res.status >= 300) {
        return std::unexpected(ExtractErrorCode(res));
    }
    const auto parsed = nlohmann::json::parse(res.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() || !parsed.contains("complete") ||
        !parsed["complete"].is_boolean()) {
        return std::unexpected("invalid_response");
    }
    if (!parsed["complete"].get<bool>()) {
        return std::optional<AssembledToolResult>{std::nullopt};
    }
    AssembledToolResult r;
    r.transfer_id = parsed.value("transferId", std::string{});
    r.identity.session_id = parsed.value("sessionId", std::string{});
    r.identity.tool_call_id = parsed.value("toolCallId", std::string{});
    r.identity.result_id = parsed.value("resultId", std::string{});
    r.identity.operation_id = parsed.value("operationId", std::string{});
    r.identity.turn_id = parsed.value("turnId", std::string{});
    r.identity.persisted_event_id = parsed.value("persistedEventId", std::string{});
    r.policy_version = parsed.value("policyVersion", std::string{});
    r.session_policy_version = parsed.value("sessionPolicyVersion", std::uint64_t{0});
    r.text = parsed.value("text", std::string{});
    r.total_bytes = parsed.value("totalBytes", std::size_t{0});
    r.original_bytes = parsed.value("originalBytes", std::uint64_t{0});
    r.redacted = parsed.value("redacted", false);
    r.total_sha256 = parsed.value("totalSha256", std::string{});
    return std::optional<AssembledToolResult>{std::move(r)};
}

std::string NormalizeBaseUrl(std::string url) {
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

}  // namespace

ControlHttpRouter::ControlHttpRouter(ControlCoordinator& coordinator,
                                     ControlHttpRouterOptions options)
    : coordinator_(coordinator), options_(std::move(options)) {}

std::int64_t ControlHttpRouter::NowMs() const {
    if (options_.clock_ms) {
        return options_.clock_ms();
    }
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

std::expected<ControlHttpRouter::AuthOutcome, HttpWireResponse>
ControlHttpRouter::AuthenticateNode(const HttpWireRequest& request,
                                    bool allow_enrollment_bearer,
                                    std::int64_t now_ms) const {
    const auto auth_hdr = FindHeader(request.headers, kHeaderAuthorization);
    const auto node_hdr = FindHeader(request.headers, kHeaderNodeId);
    const auto ts_hdr = FindHeader(request.headers, kHeaderTimestampMs);
    const auto sig_hdr = FindHeader(request.headers, kHeaderSignature);

    if (!auth_hdr.has_value() && !sig_hdr.has_value()) {
        return std::unexpected(ErrorResponse(401, "unauthorized"));
    }

    std::string node_id = node_hdr.has_value() ? std::string(*node_hdr) : std::string{};
    if (!allow_enrollment_bearer && node_id.empty()) {
        return std::unexpected(ErrorResponse(401, "unauthorized"));
    }

    std::string bearer_token;
    if (auth_hdr.has_value()) {
        const auto extracted = ExtractBearerToken(*auth_hdr);
        if (!extracted.has_value()) {
            return std::unexpected(ErrorResponse(401, "unauthorized"));
        }
        bearer_token = std::string(*extracted);
    }

    std::optional<std::string> known_secret;
    if (!node_id.empty() && options_.node_secret_lookup) {
        known_secret = options_.node_secret_lookup(node_id);
    }

    if (auth_hdr.has_value()) {
        if (allow_enrollment_bearer) {
            if (known_secret.has_value() &&
                !VerifyBearerToken(*auth_hdr, *known_secret)) {
                return std::unexpected(ErrorResponse(401, "unauthorized"));
            }
        } else {
            bool bearer_ok = false;
            if (known_secret.has_value()) {
                bearer_ok = VerifyBearerToken(*auth_hdr, *known_secret);
            } else if (const auto node = coordinator_.GetNode(node_id); node.has_value()) {
                const std::string fp = ComputeCredentialFingerprint(bearer_token);
                bearer_ok = ConstantTimeEqual(fp, node->identity.credential_fingerprint);
            }
            if (!bearer_ok) {
                return std::unexpected(ErrorResponse(401, "unauthorized"));
            }
        }
    }

    if (sig_hdr.has_value()) {
        std::int64_t ts_ms = 0;
        if (!ts_hdr.has_value() || !ParseInt64Strict(*ts_hdr, ts_ms)) {
            return std::unexpected(ErrorResponse(401, "protocol_invalid_timestamp"));
        }
        std::string_view signing_secret;
        if (known_secret.has_value() && !known_secret->empty()) {
            signing_secret = *known_secret;
        } else if (allow_enrollment_bearer && !bearer_token.empty()) {
            signing_secret = bearer_token;
        } else {
            return std::unexpected(ErrorResponse(401, "unauthorized"));
        }
        auto verified = VerifyRequestHmac(signing_secret, request.method, request.path, ts_ms,
                                          request.body, *sig_hdr, now_ms,
                                          options_.auth_max_skew_ms);
        if (!verified) {
            return std::unexpected(ErrorResponse(401, ProtocolErrorCode(verified.error())));
        }
    }

    std::string proof_secret = !bearer_token.empty()
                                   ? std::move(bearer_token)
                                   : known_secret.value_or(std::string{});
    return AuthOutcome{std::move(node_id), std::move(proof_secret)};
}

HttpWireResponse ControlHttpRouter::Handle(const HttpWireRequest& request) const {
    const std::string method = UpperAscii(request.method);
    const std::string_view route = StripQuery(request.path);
    const std::int64_t now_ms = NowMs();

    if (route == kRouteHealthz) {
        if (method != "GET") return ErrorResponse(405, "method_not_allowed");
        return JsonResponse(200, nlohmann::json{{"ok", true}, {"alive", true}});
    }
    if (route == kRouteReadyz) {
        if (method != "GET") return ErrorResponse(405, "method_not_allowed");
        const auto nodes = coordinator_.ListNodes();
        return JsonResponse(200, nlohmann::json{
            {"ok", true},
            {"ready", true},
            {"controllerId", coordinator_.controller_id()},
            {"nodeCount", nodes.size()},
        });
    }
    if (route == kRouteHello) {
        if (method != "POST") return ErrorResponse(405, "method_not_allowed");
        return HandleHello(request, now_ms);
    }
    if (route == kRouteHeartbeat) {
        if (method != "POST") return ErrorResponse(405, "method_not_allowed");
        return HandleHeartbeat(request, now_ms);
    }
    if (route == kRouteCommandsSse) {
        if (method != "GET") return ErrorResponse(405, "method_not_allowed");
        return HandlePollCommandsSse(request, now_ms);
    }
    if (route == kRouteCommandReceipt) {
        if (method != "POST") return ErrorResponse(405, "method_not_allowed");
        return HandleCommandReceipt(request, now_ms);
    }
    if (route == kRouteUiStream) {
        if (method != "POST") return ErrorResponse(405, "method_not_allowed");
        return HandleUiStream(request, now_ms);
    }
    if (route == kRouteResultChunks) {
        if (method != "POST") return ErrorResponse(405, "method_not_allowed");
        return HandleResultChunk(request, now_ms);
    }
    if (route == kRouteApprovals) {
        if (method != "POST") return ErrorResponse(405, "method_not_allowed");
        return HandleApproval(request, now_ms);
    }
    return ErrorResponse(404, "not_found");
}

HttpWireResponse ControlHttpRouter::HandleHello(const HttpWireRequest& request,
                                                std::int64_t now_ms) const {
    auto auth = AuthenticateNode(request, true, now_ms);
    if (!auth) {
        return std::move(auth.error());
    }
    const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
    if (parsed.is_discarded()) {
        return ErrorResponse(400, "invalid_json");
    }
    auto hello = ParseHelloPayload(parsed);
    if (!hello) {
        return ErrorResponse(400, ProtocolErrorCode(hello.error()));
    }
    if (!auth->node_id.empty() && auth->node_id != hello->identity.node_id) {
        return ErrorResponse(403, "forbidden");
    }
    auto welcome = coordinator_.EnrollOrReconnect(*hello, auth->proof_secret, now_ms);
    if (!welcome) {
        return ErrorResponse(CoordinatorErrorToHttpStatus(welcome.error()),
                             CoordinatorErrorCode(welcome.error()));
    }
    auto payload = BuildWelcomePayload(*welcome);
    if (!payload) {
        return ErrorResponse(500, ProtocolErrorCode(payload.error()));
    }
    return JsonResponse(200, *payload);
}

HttpWireResponse ControlHttpRouter::HandleHeartbeat(const HttpWireRequest& request,
                                                    std::int64_t now_ms) const {
    auto auth = AuthenticateNode(request, false, now_ms);
    if (!auth) {
        return std::move(auth.error());
    }
    const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
    if (parsed.is_discarded()) {
        return ErrorResponse(400, "invalid_json");
    }
    auto hb = ParseHeartbeatPayload(parsed);
    if (!hb) {
        return ErrorResponse(400, ProtocolErrorCode(hb.error()));
    }
    if (auth->node_id != hb->node_id) {
        return ErrorResponse(403, "forbidden");
    }
    auto ok = coordinator_.RecordHeartbeat(*hb, now_ms);
    if (!ok) {
        return ErrorResponse(CoordinatorErrorToHttpStatus(ok.error()),
                             CoordinatorErrorCode(ok.error()));
    }
    return JsonResponse(200, nlohmann::json{{"ok", true}});
}

HttpWireResponse ControlHttpRouter::HandlePollCommandsSse(const HttpWireRequest& request,
                                                          std::int64_t now_ms) const {
    auto auth = AuthenticateNode(request, false, now_ms);
    if (!auth) {
        return std::move(auth.error());
    }
    std::string_view epoch_text;
    if (const auto hdr = FindHeader(request.headers, kHeaderConnectionEpoch); hdr.has_value()) {
        epoch_text = *hdr;
    } else if (const auto q = FindQueryParam(request.path, "connection_epoch"); q.has_value()) {
        epoch_text = *q;
    }
    std::uint64_t epoch = 0;
    if (!ParseUint64Strict(epoch_text, epoch) || epoch == 0) {
        return ErrorResponse(400, "invalid_connection_epoch");
    }
    std::size_t max_items = 32;
    std::string_view max_text;
    if (const auto hdr = FindHeader(request.headers, kHeaderMaxItems); hdr.has_value()) {
        max_text = *hdr;
    } else if (const auto q = FindQueryParam(request.path, "max_items"); q.has_value()) {
        max_text = *q;
    }
    if (!max_text.empty()) {
        std::uint64_t parsed_max = 0;
        if (!ParseUint64Strict(max_text, parsed_max) || parsed_max == 0 || parsed_max > 256) {
            return ErrorResponse(400, "invalid_max_items");
        }
        max_items = static_cast<std::size_t>(parsed_max);
    }

    auto commands = coordinator_.PollNodeCommands(auth->node_id, epoch, max_items);
    if (!commands) {
        return ErrorResponse(CoordinatorErrorToHttpStatus(commands.error()),
                             CoordinatorErrorCode(commands.error()));
    }
    HttpWireResponse res;
    res.status = 200;
    res.content_type = "text/event-stream; charset=utf-8";
    if (commands->empty()) {
        res.body = ": keepalive\n\n";
        return res;
    }
    for (const auto& cmd : *commands) {
        const SseEvent ev{"command", cmd.command_id, cmd.ToJson().dump(), std::nullopt};
        auto frame = FormatSseEvent(ev);
        if (!frame) {
            return ErrorResponse(500, ProtocolErrorCode(frame.error()));
        }
        res.body.append(*frame);
    }
    return res;
}

HttpWireResponse ControlHttpRouter::HandleCommandReceipt(const HttpWireRequest& request,
                                                         std::int64_t now_ms) const {
    auto auth = AuthenticateNode(request, false, now_ms);
    if (!auth) {
        return std::move(auth.error());
    }
    const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
    if (parsed.is_discarded()) {
        return ErrorResponse(400, "invalid_json");
    }
    auto receipt = ParseCommandReceiptJson(parsed);
    if (!receipt) {
        return ErrorResponse(400, CoordinatorErrorCode(receipt.error()));
    }
    if (auth->node_id != receipt->target_node_id) {
        return ErrorResponse(403, "forbidden");
    }
    auto acked = coordinator_.AckCommandReceipt(*receipt);
    if (!acked) {
        return ErrorResponse(CoordinatorErrorToHttpStatus(acked.error()),
                             CoordinatorErrorCode(acked.error()));
    }
    return JsonResponse(200, nlohmann::json{{"ok", true}, {"commandId", acked->command_id}});
}

HttpWireResponse ControlHttpRouter::HandleUiStream(const HttpWireRequest& request,
                                                   std::int64_t now_ms) const {
    auto auth = AuthenticateNode(request, false, now_ms);
    if (!auth) {
        return std::move(auth.error());
    }
    const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() ||
        !parsed.contains("nodeId") || !parsed["nodeId"].is_string() ||
        !parsed.contains("sessionId") || !parsed["sessionId"].is_string() ||
        !parsed.contains("uiStreamId") || !parsed["uiStreamId"].is_string() ||
        !parsed.contains("records") || !parsed["records"].is_array()) {
        return ErrorResponse(400, "invalid_payload");
    }
    const std::string node_id = parsed["nodeId"].get<std::string>();
    if (auth->node_id != node_id) {
        return ErrorResponse(403, "forbidden");
    }
    std::vector<UiStreamRecord> records;
    records.reserve(parsed["records"].size());
    for (const auto& rj : parsed["records"]) {
        auto rec = ParseUiStreamRecordJson(rj);
        if (!rec) {
            return ErrorResponse(400, CoordinatorErrorCode(rec.error()));
        }
        records.push_back(std::move(*rec));
    }
    auto ack = coordinator_.IngestUiStreamBatch(
        node_id,
        parsed["sessionId"].get_ref<const std::string&>(),
        parsed["uiStreamId"].get_ref<const std::string&>(),
        records);
    if (!ack) {
        return ErrorResponse(CoordinatorErrorToHttpStatus(ack.error()),
                             CoordinatorErrorCode(ack.error()));
    }
    return JsonResponse(200, nlohmann::json{
        {"uiStreamId", ack->ui_stream_id},
        {"ackedUiSeq", ack->acked_ui_seq},
        {"duplicateCount", ack->duplicate_count},
    });
}

HttpWireResponse ControlHttpRouter::HandleResultChunk(const HttpWireRequest& request,
                                                      std::int64_t now_ms) const {
    auto auth = AuthenticateNode(request, false, now_ms);
    if (!auth) {
        return std::move(auth.error());
    }
    const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() ||
        !parsed.contains("nodeId") || !parsed["nodeId"].is_string() ||
        !parsed.contains("nodeAllowFull") || !parsed["nodeAllowFull"].is_boolean() ||
        !parsed.contains("policyVersion") || !parsed["policyVersion"].is_string() ||
        !parsed.contains("chunk")) {
        return ErrorResponse(400, "invalid_payload");
    }
    const std::string node_id = parsed["nodeId"].get<std::string>();
    if (auth->node_id != node_id) {
        return ErrorResponse(403, "forbidden");
    }
    auto chunk = ResultChunk::FromJson(parsed["chunk"]);
    if (!chunk) {
        return ErrorResponse(400, ResultChunkErrorCode(chunk.error()));
    }
    auto res = coordinator_.IngestResultChunk(
        node_id,
        *chunk,
        parsed["nodeAllowFull"].get<bool>(),
        parsed["policyVersion"].get_ref<const std::string&>());
    if (!res) {
        return ErrorResponse(CoordinatorErrorToHttpStatus(res.error()),
                             CoordinatorErrorCode(res.error()));
    }
    if (!res->has_value()) {
        return JsonResponse(200, nlohmann::json{{"complete", false}});
    }
    const AssembledToolResult& a = **res;
    return JsonResponse(200, nlohmann::json{
        {"complete", true},
        {"transferId", a.transfer_id},
        {"sessionId", a.identity.session_id},
        {"toolCallId", a.identity.tool_call_id},
        {"resultId", a.identity.result_id},
        {"operationId", a.identity.operation_id},
        {"turnId", a.identity.turn_id},
        {"persistedEventId", a.identity.persisted_event_id},
        {"policyVersion", a.policy_version},
        {"sessionPolicyVersion", a.session_policy_version},
        {"text", a.text},
        {"totalBytes", a.total_bytes},
        {"originalBytes", a.original_bytes},
        {"redacted", a.redacted},
        {"totalSha256", a.total_sha256},
    });
}

HttpWireResponse ControlHttpRouter::HandleApproval(const HttpWireRequest& request,
                                                   std::int64_t now_ms) const {
    auto auth = AuthenticateNode(request, false, now_ms);
    if (!auth) {
        return std::move(auth.error());
    }
    const auto parsed = nlohmann::json::parse(request.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object() ||
        !parsed.contains("nodeId") || !parsed["nodeId"].is_string() ||
        !parsed.contains("material")) {
        return ErrorResponse(400, "invalid_payload");
    }
    const std::string node_id = parsed["nodeId"].get<std::string>();
    if (auth->node_id != node_id) {
        return ErrorResponse(403, "forbidden");
    }
    auto material = ParseApprovalDecisionMaterialJson(parsed["material"]);
    if (!material) {
        return ErrorResponse(400, CoordinatorErrorCode(material.error()));
    }
    auto ok = coordinator_.RecordPendingApproval(node_id, *material, now_ms);
    if (!ok) {
        return ErrorResponse(CoordinatorErrorToHttpStatus(ok.error()),
                             CoordinatorErrorCode(ok.error()));
    }
    return JsonResponse(200, nlohmann::json{{"ok", true}});
}

// ---------------------------------------------------------------------------
// InMemoryControlClient
// ---------------------------------------------------------------------------

InMemoryControlClient::InMemoryControlClient(ControlHttpRouter& router)
    : router_(router) {}

std::expected<HttpWireResponse, std::string> InMemoryControlClient::Dispatch(
    const HttpWireRequest& req) {
    if (disconnected_.load()) {
        return std::unexpected("network_disconnected");
    }
    return router_.Handle(req);
}

std::expected<WelcomeMessage, std::string> InMemoryControlClient::Hello(
    const HelloMessage& hello,
    std::string_view proof_secret,
    std::int64_t now_ms) {
    std::string err;
    const auto req = BuildHelloRequest(hello, proof_secret, now_ms, err);
    if (!err.empty()) return std::unexpected(err);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseHelloResponse(*res);
}

std::expected<void, std::string> InMemoryControlClient::Heartbeat(
    const HeartbeatPayload& heartbeat,
    std::string_view secret,
    std::int64_t now_ms) {
    std::string err;
    const auto req = BuildHeartbeatRequest(heartbeat, secret, now_ms, err);
    if (!err.empty()) return std::unexpected(err);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseEmptyOkResponse(*res);
}

std::expected<std::vector<QueuedCommandRecord>, std::string> InMemoryControlClient::PollCommands(
    std::string_view node_id,
    std::uint64_t connection_epoch,
    std::string_view secret,
    std::int64_t now_ms,
    std::size_t max_items) {
    const auto req = BuildPollCommandsRequest(node_id, connection_epoch, secret, now_ms, max_items);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParsePollCommandsResponse(*res);
}

std::expected<void, std::string> InMemoryControlClient::AckCommand(
    const CommandReceipt& receipt,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildAckCommandRequest(receipt, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseEmptyOkResponse(*res);
}

std::expected<UiStreamAck, std::string> InMemoryControlClient::PushUiStream(
    std::string_view node_id,
    std::string_view session_id,
    std::string_view ui_stream_id,
    const std::vector<UiStreamRecord>& records,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildUiStreamRequest(node_id, session_id, ui_stream_id, records, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseUiStreamAckResponse(*res);
}

std::expected<std::optional<AssembledToolResult>, std::string>
InMemoryControlClient::PushResultChunk(
    std::string_view node_id,
    const ResultChunk& chunk,
    bool node_allow_full,
    std::string_view policy_version,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildResultChunkRequest(
        node_id, chunk, node_allow_full, policy_version, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseResultChunkResponse(*res);
}

std::expected<void, std::string> InMemoryControlClient::PushApprovalMaterial(
    std::string_view node_id,
    const ApprovalDecisionMaterial& material,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildApprovalRequest(node_id, material, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseEmptyOkResponse(*res);
}

// ---------------------------------------------------------------------------
// HttpControlClient
// ---------------------------------------------------------------------------

HttpControlClient::HttpControlClient(std::string base_url,
                                     net::FullHttpLimits limits,
                                     const std::atomic<bool>* cancel)
    : base_url_(NormalizeBaseUrl(std::move(base_url))),
      limits_(limits),
      cancel_(cancel) {}

std::expected<HttpWireResponse, std::string> HttpControlClient::Dispatch(
    const HttpWireRequest& req) {
    if (base_url_.empty()) {
        return std::unexpected("invalid_url");
    }
    net::FullHttpRequest http_req;
    http_req.method = UpperAscii(req.method);
    http_req.url = base_url_ + req.path;
    http_req.headers = req.headers;
    http_req.body = req.body;

    auto transport_res = net::PerformFullHttpRequest(http_req, limits_, cancel_, nullptr);
    if (!transport_res) {
        return std::unexpected(MapHttpTransportError(transport_res.error().kind));
    }
    HttpWireResponse out;
    out.status = transport_res->status;
    out.headers = std::move(transport_res->headers);
    out.body = std::move(transport_res->body);
    if (const auto ct = FindHeader(out.headers, "Content-Type"); ct.has_value()) {
        out.content_type = std::string(*ct);
    }
    return out;
}

std::expected<WelcomeMessage, std::string> HttpControlClient::Hello(
    const HelloMessage& hello,
    std::string_view proof_secret,
    std::int64_t now_ms) {
    std::string err;
    const auto req = BuildHelloRequest(hello, proof_secret, now_ms, err);
    if (!err.empty()) return std::unexpected(err);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseHelloResponse(*res);
}

std::expected<void, std::string> HttpControlClient::Heartbeat(
    const HeartbeatPayload& heartbeat,
    std::string_view secret,
    std::int64_t now_ms) {
    std::string err;
    const auto req = BuildHeartbeatRequest(heartbeat, secret, now_ms, err);
    if (!err.empty()) return std::unexpected(err);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseEmptyOkResponse(*res);
}

std::expected<std::vector<QueuedCommandRecord>, std::string> HttpControlClient::PollCommands(
    std::string_view node_id,
    std::uint64_t connection_epoch,
    std::string_view secret,
    std::int64_t now_ms,
    std::size_t max_items) {
    const auto req = BuildPollCommandsRequest(node_id, connection_epoch, secret, now_ms, max_items);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParsePollCommandsResponse(*res);
}

std::expected<void, std::string> HttpControlClient::AckCommand(
    const CommandReceipt& receipt,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildAckCommandRequest(receipt, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseEmptyOkResponse(*res);
}

std::expected<UiStreamAck, std::string> HttpControlClient::PushUiStream(
    std::string_view node_id,
    std::string_view session_id,
    std::string_view ui_stream_id,
    const std::vector<UiStreamRecord>& records,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildUiStreamRequest(node_id, session_id, ui_stream_id, records, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseUiStreamAckResponse(*res);
}

std::expected<std::optional<AssembledToolResult>, std::string>
HttpControlClient::PushResultChunk(
    std::string_view node_id,
    const ResultChunk& chunk,
    bool node_allow_full,
    std::string_view policy_version,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildResultChunkRequest(
        node_id, chunk, node_allow_full, policy_version, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseResultChunkResponse(*res);
}

std::expected<void, std::string> HttpControlClient::PushApprovalMaterial(
    std::string_view node_id,
    const ApprovalDecisionMaterial& material,
    std::string_view secret,
    std::int64_t now_ms) {
    const auto req = BuildApprovalRequest(node_id, material, secret, now_ms);
    auto res = Dispatch(req);
    if (!res) return std::unexpected(res.error());
    return ParseEmptyOkResponse(*res);
}

}  // namespace lubancode::remote
