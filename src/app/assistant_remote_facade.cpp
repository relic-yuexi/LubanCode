#include "app/assistant_remote_facade.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <utility>

#include "app/remote_command.hpp"
#include "app/version.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "app_server/schema.hpp"
#include "app_server/ws_sockets.hpp"
#include "platform/paths.hpp"
#include "remote/control_protocol.hpp"
#include "remote/http_wire.hpp"
#include "remote/result_chunker.hpp"
#include "remote/result_sync.hpp"
#include "runtime/secret_resolver.hpp"

namespace lubancode::app {
namespace {

constexpr std::int64_t kDefaultEnrollTtlMs = 3600 * 1000;
constexpr std::uint32_t kDefaultEnrollMaxUses = 1;
constexpr int kControlAcceptPollMs = 100;
constexpr int kControlSocketRecvTimeoutMs = 5000;
constexpr int kControlDrainCloseTimeoutMs = 500;
constexpr std::int64_t kControlLivenessIntervalMs = 1000;
constexpr std::uint64_t kMaxResultWaitMs = 5000;
constexpr std::uint64_t kResultPollIntervalMs = 25;

std::int64_t DefaultWallClockMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string DefaultOsName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

std::string DefaultArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
}

std::string ReadString(const nlohmann::json& obj, const char* key) {
    if (obj.is_object() && obj.contains(key) && obj[key].is_string()) {
        return obj[key].get<std::string>();
    }
    return std::string();
}

std::string ToLowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char ch : text) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

std::string_view DisplayNodeState(remote::NodeHealthState state) noexcept {
    switch (state) {
        case remote::NodeHealthState::Healthy: return "Online/Ready";
        case remote::NodeHealthState::Busy: return "Busy";
        case remote::NodeHealthState::Degraded: return "Degraded";
        case remote::NodeHealthState::Recovering: return "Recovering";
        case remote::NodeHealthState::Offline: return "Offline";
    }
    return "Offline";
}

std::optional<remote::NodeHealthState> ParseNodeStateInput(std::string_view raw) noexcept {
    const std::string lower = ToLowerAscii(raw);
    if (lower == "healthy" || lower == "online" || lower == "ready" || lower == "online/ready") {
        return remote::NodeHealthState::Healthy;
    }
    if (lower == "busy") {
        return remote::NodeHealthState::Busy;
    }
    if (lower == "degraded") {
        return remote::NodeHealthState::Degraded;
    }
    if (lower == "recovering") {
        return remote::NodeHealthState::Recovering;
    }
    if (lower == "offline") {
        return remote::NodeHealthState::Offline;
    }
    return std::nullopt;
}

std::optional<remote::ToolApprovalClass> ParseToolClassInput(std::string_view raw) noexcept {
    const std::string lower = ToLowerAscii(raw);
    if (lower == "read_only" || lower == "readonly") return remote::ToolApprovalClass::ReadOnly;
    if (lower == "file_edit" || lower == "fileedit") return remote::ToolApprovalClass::FileEdit;
    if (lower == "command") return remote::ToolApprovalClass::Command;
    if (lower == "network") return remote::ToolApprovalClass::Network;
    if (lower == "external_action" || lower == "externalaction") {
        return remote::ToolApprovalClass::ExternalAction;
    }
    if (lower == "custom") return remote::ToolApprovalClass::Custom;
    return std::nullopt;
}

void PopulateRedactor(runtime::SecretRedactor& redactor,
                      const std::vector<std::string>& known_secrets) {
    for (const std::string& raw : known_secrets) {
        if (raw.empty()) {
            continue;
        }
        std::string copy = raw;
        runtime::SecretValue secret(std::move(copy));
        redactor.Register(secret);
    }
}

void SetRpcError(AssistantRemoteFacade::RpcError& out_error,
                 int rpc_code,
                 std::string_view stable_code,
                 std::string_view message = {}) {
    out_error.code = rpc_code;
    out_error.error_code = std::string(stable_code);
    out_error.message = message.empty() ? std::string(stable_code) : std::string(message);
}

bool ReadOptionalUint64(const nlohmann::json& obj, const char* key, std::uint64_t& out) {
    if (!obj.contains(key)) {
        return true;
    }
    const auto& val = obj[key];
    if (val.is_number_unsigned()) {
        out = val.get<std::uint64_t>();
        return true;
    }
    if (val.is_number_integer()) {
        const auto signed_val = val.get<std::int64_t>();
        if (signed_val < 0) {
            return false;
        }
        out = static_cast<std::uint64_t>(signed_val);
        return true;
    }
    return false;
}

bool ReadOptionalUint32(const nlohmann::json& obj, const char* key, std::uint32_t& out) {
    std::uint64_t tmp = out;
    if (!ReadOptionalUint64(obj, key, tmp) || tmp > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    out = static_cast<std::uint32_t>(tmp);
    return true;
}

bool ReadOptionalInt64(const nlohmann::json& obj, const char* key, std::int64_t& out) {
    if (!obj.contains(key)) {
        return true;
    }
    const auto& val = obj[key];
    if (val.is_number_integer()) {
        out = val.get<std::int64_t>();
        return true;
    }
    if (val.is_number_unsigned()) {
        const auto u = val.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        out = static_cast<std::int64_t>(u);
        return true;
    }
    return false;
}

bool HasControlCharsAscii(std::string_view text) noexcept {
    return std::any_of(text.begin(), text.end(), [](char raw) {
        const auto ch = static_cast<unsigned char>(raw);
        return ch < 0x20 || ch == 0x7f;
    });
}

bool ParseUint64StrictAscii(std::string_view text, std::uint64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    std::uint64_t value = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto res = std::from_chars(begin, end, value);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out = value;
    return true;
}

// Allows port 0 (ephemeral bind) unlike ParseListenEndpoint in remote_command.cpp.
std::expected<ListenEndpoint, std::string> ParseControlListenAddr(std::string_view listen_addr) {
    if (listen_addr.empty() || HasControlCharsAscii(listen_addr) ||
        listen_addr.find_first_of(" \t/\\") != std::string_view::npos) {
        return std::unexpected("invalid_listen_addr");
    }
    const std::size_t colon = listen_addr.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 >= listen_addr.size()) {
        return std::unexpected("invalid_listen_addr");
    }
    const std::string_view host = listen_addr.substr(0, colon);
    const std::string_view port_str = listen_addr.substr(colon + 1);
    if (host.find(':') != std::string_view::npos) {
        return std::unexpected("invalid_listen_addr");
    }
    std::uint64_t port = 0;
    if (!ParseUint64StrictAscii(port_str, port) || port > 65535) {
        return std::unexpected("invalid_listen_port");
    }
    return ListenEndpoint{std::string(host), static_cast<int>(port)};
}

std::string RandomHex16() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string out;
    out.reserve(16);
    for (int i = 0; i < 2; ++i) {
        const std::uint32_t v = static_cast<std::uint32_t>(rd());
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(kHex[(v >> shift) & 0x0fU]);
        }
    }
    return out;
}

std::string GenerateShortId(std::string_view prefix) {
    std::string out(prefix);
    out.append(RandomHex16());
    return out;
}

std::string SanitizeCoordId(std::string_view raw, std::size_t max_len = 200) {
    std::string out;
    out.reserve(std::min(raw.size(), max_len));
    for (unsigned char ch : raw) {
        if (out.size() >= max_len) {
            break;
        }
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == ':') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('-');
        }
    }
    return out;
}

std::optional<remote::ResultSyncMode> ParseResultSyncModeInput(std::string_view raw) noexcept {
    const std::string lower = ToLowerAscii(raw);
    if (lower == "preview") return remote::ResultSyncMode::Preview;
    if (lower == "full") return remote::ResultSyncMode::Full;
    return std::nullopt;
}

const char* ResultSyncModeToString(remote::ResultSyncMode mode) noexcept {
    return mode == remote::ResultSyncMode::Full ? "full" : "preview";
}

nlohmann::json SessionBindingToJson(const remote::SessionBinding& s) {
    return nlohmann::json{
        {"nodeId", s.node_id},
        {"projectId", s.project_id},
        {"projectPath", s.project_path},
        {"sessionId", s.session_id},
        {"resultSyncMode", ResultSyncModeToString(s.result_sync_mode)},
        {"policyVersion", s.policy_version},
        {"sessionPolicyVersion", s.session_policy_version},
        {"status", s.status},
        {"createdAtMs", s.created_at_ms},
        {"updatedAtMs", s.updated_at_ms},
    };
}

std::string ResolveDefaultProjectId(const remote::NodeRecord& node) {
    if (!node.allowed_projects.empty() && !node.allowed_projects.front().empty()) {
        return node.allowed_projects.front();
    }
    return "default";
}

}  // namespace

std::expected<std::shared_ptr<AssistantRemoteFacade>, std::string> AssistantRemoteFacade::Create(
    Options options) {
    if (options.state_dir.empty()) {
        return std::unexpected("remote_state_dir_empty");
    }
    std::error_code ec;
    std::filesystem::create_directories(options.state_dir, ec);
    if (ec) {
        return std::unexpected("remote_state_dir_create_failed");
    }

    remote::ControlConfig cfg;
    cfg.state_dir = platform::PathToUtf8(options.state_dir);
    cfg.heartbeat_interval_ms =
        std::max<std::uint64_t>(options.heartbeat_interval_ms, remote::kMinHeartbeatIntervalMs);

    remote::ControlCoordinatorOptions coord_opts;
    coord_opts.heartbeat_timeout_ms = options.heartbeat_timeout_ms;

    const std::filesystem::path state_file =
        options.state_dir / platform::Utf8ToPath(std::string(remote::kControlStateFileName));
    const bool state_exists = std::filesystem::exists(state_file, ec) && !ec;

    auto coord_res = state_exists
                         ? remote::ControlCoordinator::Open(cfg, coord_opts)
                         : remote::ControlCoordinator::Create(cfg, options.controller_id, coord_opts);
    if (!coord_res) {
        return std::unexpected(std::string(remote::CoordinatorErrorCode(coord_res.error())));
    }

    auto coordinator = std::make_unique<remote::ControlCoordinator>(std::move(*coord_res));

    std::shared_ptr<remote::ExperimentJobBridge> bridge = options.experiment_bridge;
    std::string runner_reason;
    if (bridge == nullptr && !options.runner_state_root.empty() && !options.runner_id.empty()) {
        remote::RunnerRpcTransport transport = options.runner_transport;
        if (!transport) {
            transport = remote::MakeLocalMailboxRunnerTransport(options.runner_state_root);
        }
        auto opened = remote::ExperimentJobBridge::Open(
            options.state_dir, options.runner_id, std::move(transport));
        if (opened) {
            const std::int64_t now_ms = options.now_ms ? options.now_ms() : DefaultWallClockMs();
            (void)opened->ReconcileOnNodeRecovery(now_ms);
            bridge = std::make_shared<remote::ExperimentJobBridge>(std::move(*opened));
        } else {
            runner_reason = std::string(remote::ExperimentBridgeErrorCode(opened.error()));
        }
    } else if (bridge == nullptr) {
        runner_reason = "runner_not_configured";
    }

    auto facade = std::shared_ptr<AssistantRemoteFacade>(new AssistantRemoteFacade(
        std::move(options), std::move(coordinator), std::move(bridge), std::move(runner_reason)));
    return facade;
}

AssistantRemoteFacade::AssistantRemoteFacade(
    Options options,
    std::unique_ptr<remote::ControlCoordinator> coordinator,
    std::shared_ptr<remote::ExperimentJobBridge> experiment_bridge,
    std::string runner_unavailable_reason)
    : options_(std::move(options)),
      coordinator_(std::move(coordinator)),
      approval_policy_(remote::ApprovalMaterialPolicy::DefaultConservative(
          options_.approval_policy_version.empty() ? std::string("approval-policy-1")
                                                   : options_.approval_policy_version)),
      runner_unavailable_reason_(std::move(runner_unavailable_reason)),
      experiment_bridge_(std::move(experiment_bridge)),
      event_sink_(options_.event_sink) {}

AssistantRemoteFacade::~AssistantRemoteFacade() {
    StopControlHttpServer();
}

void AssistantRemoteFacade::SetEventSink(EventSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    event_sink_ = std::move(sink);
}

std::expected<std::uint16_t, std::string> AssistantRemoteFacade::StartControlHttpServer(
    std::string_view listen_addr) {
    std::lock_guard<std::mutex> server_lock(control_server_mutex_);
    if (control_thread_.joinable()) {
        return std::unexpected("control_http_already_running");
    }
    const std::string_view target =
        listen_addr.empty() ? std::string_view(options_.control_listen_addr) : listen_addr;
    if (target.empty()) {
        return std::unexpected("invalid_listen_addr");
    }
    auto endpoint = ParseControlListenAddr(target);
    if (!endpoint) {
        return std::unexpected(endpoint.error());
    }

    auto listener = std::make_unique<app_server::net::Listener>();
    std::string listen_error;
    if (!listener->Start(endpoint->host, endpoint->port, listen_error)) {
        return std::unexpected(listen_error.empty() ? "control_listen_failed" : listen_error);
    }
    const int bound_port = listener->actual_port();
    if (bound_port <= 0 || bound_port > 65535) {
        listener->Stop();
        return std::unexpected("invalid_bound_port");
    }

    control_stop_requested_.store(false, std::memory_order_release);
    control_listen_port_.store(static_cast<std::uint16_t>(bound_port), std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        control_listen_host_ = endpoint->host;
    }
    control_listener_ = std::move(listener);

    remote::ControlHttpRouterOptions router_opts;
    router_opts.clock_ms = [this]() { return NowMs(); };
    {
        auto custom_lookup = options_.node_secret_lookup;
        std::string fallback_secret = options_.shared_node_secret;
        router_opts.node_secret_lookup =
            [this,
             custom_lookup = std::move(custom_lookup),
             fallback_secret = std::move(fallback_secret)](
                std::string_view node_id) -> std::optional<std::string> {
            if (custom_lookup) {
                if (auto found = custom_lookup(node_id); found.has_value() && !found->empty()) {
                    return found;
                }
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (const auto it = http_enrolled_secrets_.find(node_id);
                    it != http_enrolled_secrets_.end() && !it->second.empty()) {
                    return it->second;
                }
            }
            if (!fallback_secret.empty() && coordinator_->GetNode(node_id).has_value()) {
                return fallback_secret;
            }
            return std::nullopt;
        };
    }

    auto router =
        std::make_shared<remote::ControlHttpRouter>(*coordinator_, std::move(router_opts));
    app_server::net::Listener* listener_ptr = control_listener_.get();

    control_thread_ = std::thread([this, router = std::move(router), listener_ptr]() {
        const std::size_t hard_cap =
            kMaxControlHttpHeaderBytes + kMaxControlHttpBodyBytes + 64;
        auto last_liveness = std::chrono::steady_clock::now();

        auto extract_bearer = [](const std::vector<std::pair<std::string, std::string>>& headers)
            -> std::optional<std::string> {
            for (const auto& [k, v] : headers) {
                if (ToLowerAscii(k) != "authorization") {
                    continue;
                }
                if (v.size() <= 7 || ToLowerAscii(v.substr(0, 7)) != "bearer ") {
                    return std::nullopt;
                }
                std::string token = v.substr(7);
                if (token.empty() || token.find(' ') != std::string::npos) {
                    return std::nullopt;
                }
                return token;
            }
            return std::nullopt;
        };

        while (!control_stop_requested_.load(std::memory_order_acquire)) {
            auto accepted = listener_ptr->Accept(kControlAcceptPollMs);
            if (accepted.has_value()) {
                app_server::net::Socket socket = std::move(*accepted);
                socket.SetRecvTimeoutMs(kControlSocketRecvTimeoutMs);
                std::string raw;
                raw.reserve(4096);
                char buf[4096];
                bool handled = false;
                while (raw.size() <= hard_cap) {
                    const long got = socket.Recv(buf, sizeof(buf));
                    if (got <= 0) {
                        break;
                    }
                    raw.append(buf, static_cast<std::size_t>(got));
                    const HttpWireParseResult parsed = ParseHttpWireRequest(
                        raw, kMaxControlHttpHeaderBytes, kMaxControlHttpBodyBytes);
                    if (parsed.status == HttpParseStatus::Incomplete) {
                        continue;
                    }
                    remote::HttpWireResponse resp;
                    if (parsed.status == HttpParseStatus::Ok) {
                        resp = router->Handle(parsed.request);
                        const std::string_view route = StripHttpQuery(parsed.request.path);
                        if (resp.status == 200 && route == remote::kRouteHello) {
                            if (const auto bearer = extract_bearer(parsed.request.headers);
                                bearer.has_value() && !bearer->empty()) {
                                const auto resp_json =
                                    nlohmann::json::parse(resp.body, nullptr, false);
                                const std::string enrolled_node_id =
                                    (!resp_json.is_discarded() && resp_json.is_object())
                                        ? ReadString(resp_json, "nodeId")
                                        : std::string();
                                if (!enrolled_node_id.empty()) {
                                    std::lock_guard<std::mutex> lock(mutex_);
                                    http_enrolled_secrets_[enrolled_node_id] = *bearer;
                                }
                            }
                        }
                        // Emit push events before returning the HTTP response so callers
                        // observe UI/node/approval/result notifications immediately upon 200.
                        EmitControlHttpEvents(
                            route,
                            parsed.request.body,
                            resp.status,
                            resp.body);
                    } else {
                        resp.status = parsed.status == HttpParseStatus::HeaderTooLarge ? 431
                                      : parsed.status == HttpParseStatus::BodyTooLarge ? 413
                                                                                       : 400;
                        resp.content_type = "application/json; charset=utf-8";
                        resp.body = nlohmann::json{{"error", parsed.error_code}}.dump();
                    }
                    (void)socket.SendAll(FormatHttpWireResponse(resp));
                    socket.DrainThenClose(kControlDrainCloseTimeoutMs);
                    handled = true;
                    break;
                }
                if (!handled) {
                    if (!raw.empty()) {
                        remote::HttpWireResponse err;
                        err.status = 400;
                        err.content_type = "application/json; charset=utf-8";
                        err.body = nlohmann::json{{"error", "invalid_http_request"}}.dump();
                        (void)socket.SendAll(FormatHttpWireResponse(err));
                        socket.DrainThenClose(kControlDrainCloseTimeoutMs);
                    } else {
                        socket.Close();
                    }
                }
            } else if (listener_ptr->stopped() || !listener_ptr->last_error().empty()) {
                break;
            }

            const auto now_steady = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now_steady - last_liveness)
                    .count() >= kControlLivenessIntervalMs) {
                last_liveness = now_steady;
                const auto offline_nodes = coordinator_->EvaluateLiveness(NowMs());
                if (!offline_nodes.empty()) {
                    EmitNodeStatusSnapshot();
                }
            }
        }
    });

    return static_cast<std::uint16_t>(bound_port);
}

void AssistantRemoteFacade::StopControlHttpServer() {
    std::lock_guard<std::mutex> server_lock(control_server_mutex_);
    control_stop_requested_.store(true, std::memory_order_release);
    if (control_listener_ != nullptr) {
        control_listener_->Stop();
    }
    if (control_thread_.joinable()) {
        control_thread_.join();
    }
    control_listener_.reset();
    control_listen_port_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        control_listen_host_.clear();
        http_enrolled_secrets_.clear();
    }
}

std::uint16_t AssistantRemoteFacade::actual_control_port() const noexcept {
    return control_listen_port_.load(std::memory_order_acquire);
}

std::string AssistantRemoteFacade::control_listen_url() const {
    const std::uint16_t port = control_listen_port_.load(std::memory_order_acquire);
    if (port == 0) {
        return std::string();
    }
    std::string host;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        host = control_listen_host_;
    }
    if (host.empty()) {
        return std::string();
    }
    return "http://" + host + ":" + std::to_string(port);
}

void AssistantRemoteFacade::EmitNodeStatusSnapshot() {
    const std::uint64_t seq = NextUiSeq();
    const nlohmann::json payload{
        {"nodes", BuildNodesJsonArrayLocked(seq)},
        {"uiSeq", seq},
        {"replace", true},
    };
    EmitEvent("node/status", payload);
    EmitEvent("assistant/node/status", payload);
}

void AssistantRemoteFacade::EmitControlHttpEvents(std::string_view route,
                                                  const std::string& request_body,
                                                  int status,
                                                  const std::string& response_body) {
    if (status != 200) {
        return;
    }
    if (route == remote::kRouteHello || route == remote::kRouteHeartbeat) {
        EmitNodeStatusSnapshot();
        return;
    }
    if (route == remote::kRouteUiStream) {
        const auto req_json = nlohmann::json::parse(request_body, nullptr, false);
        if (!req_json.is_discarded() && req_json.is_object() &&
            req_json.contains("records") && req_json["records"].is_array() &&
            !req_json["records"].empty()) {
            const std::uint64_t seq = NextUiSeq();
            EmitEvent("remote/ui_event", nlohmann::json{
                {"nodeId", ReadString(req_json, "nodeId")},
                {"sessionId", ReadString(req_json, "sessionId")},
                {"uiStreamId", ReadString(req_json, "uiStreamId")},
                {"records", req_json["records"]},
                {"uiSeq", seq},
            });
        }
        return;
    }
    if (route == remote::kRouteApprovals) {
        const auto req_json = nlohmann::json::parse(request_body, nullptr, false);
        if (!req_json.is_discarded() && req_json.is_object() &&
            req_json.contains("material") && req_json["material"].is_object()) {
            const std::uint64_t seq = NextUiSeq();
            EmitEvent("remote/approval_requested", nlohmann::json{
                {"nodeId", ReadString(req_json, "nodeId")},
                {"material", req_json["material"]},
                {"uiSeq", seq},
            });
        }
        return;
    }
    if (route == remote::kRouteResultChunks) {
        const auto resp_json = nlohmann::json::parse(response_body, nullptr, false);
        if (!resp_json.is_discarded() && resp_json.is_object()) {
            const bool complete =
                (resp_json.contains("complete") && resp_json["complete"].is_boolean() &&
                 resp_json["complete"].get<bool>()) ||
                (resp_json.contains("assembled") && resp_json["assembled"].is_boolean() &&
                 resp_json["assembled"].get<bool>());
            if (complete) {
                const auto req_json = nlohmann::json::parse(request_body, nullptr, false);
                const std::string node_id =
                    (!req_json.is_discarded() && req_json.is_object())
                        ? ReadString(req_json, "nodeId")
                        : std::string();
                const std::uint64_t seq = NextUiSeq();
                EmitEvent("remote/result_ready", nlohmann::json{
                    {"nodeId", node_id},
                    {"sessionId", ReadString(resp_json, "sessionId")},
                    {"toolCallId", ReadString(resp_json, "toolCallId")},
                    {"resultId", ReadString(resp_json, "resultId")},
                    {"transferId", ReadString(resp_json, "transferId")},
                    {"uiSeq", seq},
                });
            }
        }
        return;
    }
}

std::int64_t AssistantRemoteFacade::NowMs() const {
    return options_.now_ms ? options_.now_ms() : DefaultWallClockMs();
}

std::uint64_t AssistantRemoteFacade::NextUiSeq() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ++ui_seq_;
}

std::uint64_t AssistantRemoteFacade::current_ui_seq() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return ui_seq_;
}

bool AssistantRemoteFacade::runner_configured() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return experiment_bridge_ != nullptr;
}

void AssistantRemoteFacade::EmitEvent(const std::string& method,
                                      const nlohmann::json& params) const {
    EventSink sink;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink = event_sink_;
    }
    if (sink) {
        sink(method, params);
    }
}

nlohmann::json AssistantRemoteFacade::NodeToUiJson(const remote::NodeRecord& node,
                                                   std::uint64_t seq) const {
    return nlohmann::json{
        {"nodeId", node.identity.node_id},
        {"label", node.node_label.empty() ? node.identity.node_id : node.node_label},
        {"bootId", node.boot_id},
        {"state", std::string(DisplayNodeState(node.readiness.state))},
        {"alive", node.readiness.alive},
        {"online", node.readiness.online},
        {"acceptingWork", node.readiness.accepting_work},
        {"lastContactMs", node.last_contact_ms},
        {"activeWorkers", node.readiness.active_workers},
        {"workerConcurrencyLimit", node.worker_concurrency_limit},
        {"activeExperiments", node.readiness.active_experiments},
        {"uiSeq", seq},
        {"reasonCode", node.readiness.reason_code},
    };
}

nlohmann::json AssistantRemoteFacade::BuildNodesJsonArrayLocked(std::uint64_t seq) const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& node : coordinator_->ListNodes()) {
        arr.push_back(NodeToUiJson(node, seq));
    }
    return arr;
}

nlohmann::json AssistantRemoteFacade::ExperimentJobToUiJson(
    const remote::ExperimentJobRecord& job) const {
    nlohmann::json obj{
        {"jobId", job.job_id},
        {"sessionId", job.session_id},
        {"projectId", job.project_id},
        {"clientJobId", job.client_job_id},
        {"runnerId", job.runner_id},
        {"state", job.state},
        {"dispatchState", std::string(remote::ExperimentDispatchStateName(job.dispatch_state))},
        {"errorCode", job.error_code},
        {"cancelRequested", job.cancel_requested},
        {"cancelDelivered", job.cancel_delivered},
        {"createdAtMs", job.created_at_ms},
        {"updatedAtMs", job.updated_at_ms},
        {"fullLogDisabled", true},
    };
    if (job.exit_code.has_value()) {
        obj["exitCode"] = *job.exit_code;
    } else {
        obj["exitCode"] = nullptr;
    }
    return obj;
}

void AssistantRemoteFacade::AugmentStatus(nlohmann::json& status) const {
    if (!status.is_object()) {
        return;
    }
    const std::uint64_t seq = current_ui_seq();
    status["nodes"] = BuildNodesJsonArrayLocked(seq);
    status["uiSeq"] = seq;
    status["controlListenUrl"] = control_listen_url();
    status["defaultProjectPath"] = options_.default_project_path;
}

nlohmann::json AssistantRemoteFacade::HandleNodeList(const nlohmann::json& params,
                                                     RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/list: params must be an object");
        return nlohmann::json();
    }
    (void)coordinator_->EvaluateLiveness(NowMs());
    const std::uint64_t seq = current_ui_seq();
    return nlohmann::json{
        {"nodes", BuildNodesJsonArrayLocked(seq)},
        {"replace", true},
        {"uiSeq", seq},
    };
}

nlohmann::json AssistantRemoteFacade::HandleNodeEnrollToken(const nlohmann::json& params,
                                                            RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/enroll_token: params must be an object");
        return nlohmann::json();
    }
    std::int64_t ttl_ms = kDefaultEnrollTtlMs;
    std::uint32_t max_uses = kDefaultEnrollMaxUses;
    if (!ReadOptionalInt64(params, "ttlMs", ttl_ms) || ttl_ms <= 0) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_ttl_ms");
        return nlohmann::json();
    }
    if (!ReadOptionalUint32(params, "maxUses", max_uses) || max_uses == 0) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_max_uses");
        return nlohmann::json();
    }
    auto issued = coordinator_->IssueEnrollmentToken(ttl_ms, NowMs(), max_uses);
    if (!issued) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(issued.error()));
        return nlohmann::json();
    }
    return nlohmann::json{
        {"tokenId", issued->token_id},
        {"token", issued->raw_token},
        {"fingerprint", issued->token_fingerprint},
        {"expiresAtMs", issued->expires_at_ms},
        {"maxUses", issued->max_uses},
    };
}

nlohmann::json AssistantRemoteFacade::HandleNodeRegister(const nlohmann::json& params,
                                                         RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/register: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    std::string proof_secret = ReadString(params, "proofSecret");
    if (proof_secret.empty()) {
        proof_secret = ReadString(params, "token");
    }
    if (node_id.empty() || proof_secret.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/register: nodeId and proofSecret/token are required");
        return nlohmann::json();
    }

    remote::HelloMessage hello;
    hello.protocol_version = remote::kControlProtocolVersion;
    hello.identity.node_id = node_id;
    hello.identity.controller_id = ReadString(params, "controllerId");
    if (hello.identity.controller_id.empty()) {
        hello.identity.controller_id = std::string(remote::kPendingControllerId);
    }
    hello.identity.credential_fingerprint = ReadString(params, "credentialFingerprint");
    if (hello.identity.credential_fingerprint.empty()) {
        hello.identity.credential_fingerprint = remote::ComputeCredentialFingerprint(proof_secret);
    }
    hello.program_version = ReadString(params, "programVersion");
    if (hello.program_version.empty()) {
        hello.program_version = std::string(kVersion);
    }
    hello.boot_id = ReadString(params, "bootId");
    if (hello.boot_id.empty()) {
        hello.boot_id = "boot-" + node_id;
    }
    hello.os = ReadString(params, "os");
    if (hello.os.empty()) {
        hello.os = DefaultOsName();
    }
    hello.arch = ReadString(params, "arch");
    if (hello.arch.empty()) {
        hello.arch = DefaultArchName();
    }
    hello.node_label = ReadString(params, "label");
    if (hello.node_label.empty()) {
        hello.node_label = ReadString(params, "nodeLabel");
    }
    if (hello.node_label.empty()) {
        hello.node_label = node_id;
    }
    hello.worker_concurrency_limit = 1;
    if (!ReadOptionalUint32(params, "workerConcurrencyLimit", hello.worker_concurrency_limit) ||
        hello.worker_concurrency_limit == 0) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_worker_concurrency_limit");
        return nlohmann::json();
    }
    if (params.contains("allowedProjects")) {
        if (!params["allowedProjects"].is_array()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_allowed_projects");
            return nlohmann::json();
        }
        for (const auto& item : params["allowedProjects"]) {
            if (!item.is_string()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_allowed_projects");
                return nlohmann::json();
            }
            hello.allowed_projects.push_back(item.get<std::string>());
        }
    }

    auto welcome = coordinator_->EnrollOrReconnect(hello, proof_secret, NowMs());
    if (!welcome) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(welcome.error()));
        return nlohmann::json();
    }

    const std::uint64_t seq = NextUiSeq();
    if (const auto node = coordinator_->GetNode(welcome->node_id); node.has_value()) {
        EmitEvent("node/status", nlohmann::json{
            {"nodes", nlohmann::json::array({NodeToUiJson(*node, seq)})},
            {"uiSeq", seq},
        });
    }

    return nlohmann::json{
        {"protocolVersion", welcome->protocol_version},
        {"controllerId", welcome->controller_id},
        {"nodeId", welcome->node_id},
        {"connectionId", welcome->connection_id},
        {"connectionEpoch", welcome->connection_epoch},
        {"heartbeatIntervalMs", welcome->heartbeat_interval_ms},
        {"resumeCursor", welcome->resume_cursor},
        {"uiSeq", seq},
    };
}

nlohmann::json AssistantRemoteFacade::HandleNodeHeartbeat(const nlohmann::json& params,
                                                          RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/heartbeat: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    if (node_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/heartbeat: nodeId is required");
        return nlohmann::json();
    }
    const auto existing = coordinator_->GetNode(node_id);
    if (!existing.has_value()) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(remote::CoordinatorError::NodeNotFound));
        return nlohmann::json();
    }

    const std::int64_t now_ms = NowMs();
    remote::HeartbeatPayload hb;
    hb.protocol_version = remote::kControlProtocolVersion;
    hb.controller_id = ReadString(params, "controllerId");
    if (hb.controller_id.empty()) {
        hb.controller_id = coordinator_->controller_id();
    }
    hb.node_id = node_id;
    hb.boot_id = ReadString(params, "bootId");
    if (hb.boot_id.empty()) {
        hb.boot_id = existing->boot_id;
    }
    hb.connection_epoch = existing->connection_epoch;
    if (!ReadOptionalUint64(params, "connectionEpoch", hb.connection_epoch)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_connection_epoch");
        return nlohmann::json();
    }
    hb.seq = 1;
    if (!ReadOptionalUint64(params, "seq", hb.seq)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_seq");
        return nlohmann::json();
    }
    hb.timestamp_ms = now_ms;

    bool alive = true;
    bool online = true;
    if (params.contains("alive")) {
        if (!params["alive"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_alive");
            return nlohmann::json();
        }
        alive = params["alive"].get<bool>();
    }
    if (params.contains("online")) {
        if (!params["online"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_online");
            return nlohmann::json();
        }
        online = params["online"].get<bool>();
    }
    remote::NodeHealthState state =
        online ? remote::NodeHealthState::Healthy : remote::NodeHealthState::Offline;
    const std::string state_str = ReadString(params, "state");
    if (!state_str.empty()) {
        const auto parsed = ParseNodeStateInput(state_str);
        if (!parsed.has_value()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_state");
            return nlohmann::json();
        }
        state = *parsed;
    }
    std::uint32_t active_workers = 0;
    std::uint32_t limit = existing->worker_concurrency_limit > 0
                              ? existing->worker_concurrency_limit
                              : 1;
    std::uint32_t active_experiments = 0;
    if (!ReadOptionalUint32(params, "activeWorkers", active_workers) ||
        !ReadOptionalUint32(params, "workerConcurrencyLimit", limit) ||
        !ReadOptionalUint32(params, "activeExperiments", active_experiments)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_capacity");
        return nlohmann::json();
    }
    bool accepting_work = (alive && online && state == remote::NodeHealthState::Healthy &&
                           limit > 0 && active_workers < limit);
    if (params.contains("acceptingWork")) {
        if (!params["acceptingWork"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_accepting_work");
            return nlohmann::json();
        }
        accepting_work = params["acceptingWork"].get<bool>();
    }

    hb.readiness.alive = alive;
    hb.readiness.online = online;
    hb.readiness.accepting_work = accepting_work;
    hb.readiness.state = state;
    hb.readiness.active_workers = active_workers;
    hb.readiness.worker_concurrency_limit = limit;
    hb.readiness.active_experiments = active_experiments;
    hb.readiness.last_contact_ms = static_cast<std::uint64_t>(std::max<std::int64_t>(0, now_ms));
    hb.readiness.reason_code = ReadString(params, "reasonCode");

    if (auto recorded = coordinator_->RecordHeartbeat(hb, now_ms); !recorded) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(recorded.error()));
        return nlohmann::json();
    }

    const std::uint64_t seq = NextUiSeq();
    nlohmann::json result{{"ok", true}, {"uiSeq", seq}};
    if (const auto updated = coordinator_->GetNode(node_id); updated.has_value()) {
        const nlohmann::json node_json = NodeToUiJson(*updated, seq);
        EmitEvent("node/status", nlohmann::json{
            {"nodes", nlohmann::json::array({node_json})},
            {"uiSeq", seq},
        });
        result = node_json;
        result["ok"] = true;
    }
    return result;
}

nlohmann::json AssistantRemoteFacade::HandleRemoteSessionOpen(const nlohmann::json& params,
                                                              RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/session/open: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    if (node_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/session/open: nodeId is required");
        return nlohmann::json();
    }
    const auto node = coordinator_->GetNode(node_id);
    if (!node.has_value()) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(remote::CoordinatorError::NodeNotFound));
        return nlohmann::json();
    }

    std::string project_id = ReadString(params, "projectId");
    if (project_id.empty()) {
        project_id = ResolveDefaultProjectId(*node);
    }
    std::string project_path = ReadString(params, "projectPath");
    if (project_path.empty()) {
        project_path = !options_.default_project_path.empty() ? options_.default_project_path
                                                              : std::string(".");
    }
    std::string session_id = ReadString(params, "sessionId");
    if (session_id.empty()) {
        session_id = GenerateShortId("rsess-");
    }

    remote::ResultSyncMode mode = remote::ResultSyncMode::Preview;
    if (params.contains("resultSyncMode")) {
        if (!params["resultSyncMode"].is_string()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_result_sync_mode");
            return nlohmann::json();
        }
        const auto parsed =
            ParseResultSyncModeInput(params["resultSyncMode"].get_ref<const std::string&>());
        if (!parsed.has_value()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_result_sync_mode");
            return nlohmann::json();
        }
        mode = *parsed;
    }

    if (mode == remote::ResultSyncMode::Full && !node->allow_full_tool_results) {
        SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled",
                    "full_result_sync_disabled");
        return nlohmann::json();
    }

    const std::int64_t now_ms = NowMs();
    std::string command_id = ReadString(params, "commandId");
    if (command_id.empty()) {
        command_id = SanitizeCoordId("cmd-open-" + session_id + "-" + std::to_string(now_ms), 200);
    }
    const std::string policy_version =
        node->policy_version.empty() ? std::string(remote::kDefaultNodePolicyVersion)
                                     : node->policy_version;

    auto queued = coordinator_->QueueOpenSession(
        command_id, node_id, project_id, project_path, session_id, mode, policy_version, 1, now_ms);
    if (!queued) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(queued.error()));
        return nlohmann::json();
    }

    nlohmann::json result;
    if (const auto binding = coordinator_->GetSession(node_id, session_id); binding.has_value()) {
        result = SessionBindingToJson(*binding);
    } else {
        result = nlohmann::json{
            {"nodeId", node_id},
            {"projectId", project_id},
            {"projectPath", project_path},
            {"sessionId", session_id},
            {"resultSyncMode", ResultSyncModeToString(mode)},
            {"policyVersion", policy_version},
            {"sessionPolicyVersion", 1},
            {"status", "opening"},
        };
    }
    result["commandId"] = queued->command_id;
    result["state"] = std::string(remote::CommandStateName(queued->state));
    return result;
}

nlohmann::json AssistantRemoteFacade::HandleRemoteSessionList(const nlohmann::json& params,
                                                              RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/session/list: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& binding : coordinator_->ListSessions(node_id)) {
        arr.push_back(SessionBindingToJson(binding));
    }
    return nlohmann::json{{"sessions", std::move(arr)}};
}

nlohmann::json AssistantRemoteFacade::HandleRemoteTurnStart(const nlohmann::json& params,
                                                            RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/turn/start: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    std::string prompt;
    if (params.contains("prompt")) {
        if (!params["prompt"].is_string()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                        "remote/turn/start: prompt must be a string");
            return nlohmann::json();
        }
        prompt = params["prompt"].get<std::string>();
    } else if (params.contains("text")) {
        if (!params["text"].is_string()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                        "remote/turn/start: text must be a string");
            return nlohmann::json();
        }
        prompt = params["text"].get<std::string>();
    }
    if (node_id.empty() || prompt.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/turn/start: nodeId and prompt/text are required");
        return nlohmann::json();
    }

    bool auto_open = true;
    if (params.contains("autoOpen")) {
        if (!params["autoOpen"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_auto_open");
            return nlohmann::json();
        }
        auto_open = params["autoOpen"].get<bool>();
    }

    const auto node = coordinator_->GetNode(node_id);
    if (!node.has_value()) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(remote::CoordinatorError::NodeNotFound));
        return nlohmann::json();
    }

    std::string session_id = ReadString(params, "sessionId");
    if (session_id.empty()) {
        session_id = GenerateShortId("rsess-");
    }
    std::string turn_id = ReadString(params, "turnId");
    if (turn_id.empty()) {
        turn_id = GenerateShortId("rturn-");
    }
    std::string command_id = ReadString(params, "commandId");
    if (command_id.empty()) {
        command_id = ReadString(params, "clientOperationId");
    }
    if (command_id.empty()) {
        command_id = GenerateShortId("cmd-turn-");
    }

    const std::int64_t now_ms = NowMs();
    auto existing_session = coordinator_->GetSession(node_id, session_id);
    remote::ResultSyncMode effective_mode = remote::ResultSyncMode::Preview;

    if (!existing_session.has_value()) {
        if (!auto_open) {
            SetRpcError(out_error, app_server::kErrInternalError,
                        remote::CoordinatorErrorCode(remote::CoordinatorError::SessionNotFound));
            return nlohmann::json();
        }
        if (params.contains("resultSyncMode")) {
            if (!params["resultSyncMode"].is_string()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_result_sync_mode");
                return nlohmann::json();
            }
            const auto parsed =
                ParseResultSyncModeInput(params["resultSyncMode"].get_ref<const std::string&>());
            if (!parsed.has_value()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_result_sync_mode");
                return nlohmann::json();
            }
            effective_mode = *parsed;
        }
        if (effective_mode == remote::ResultSyncMode::Full && !node->allow_full_tool_results) {
            SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled",
                        "full_result_sync_disabled");
            return nlohmann::json();
        }
        std::string project_id = ReadString(params, "projectId");
        if (project_id.empty()) {
            project_id = ResolveDefaultProjectId(*node);
        }
        std::string project_path = ReadString(params, "projectPath");
        if (project_path.empty()) {
            project_path = !options_.default_project_path.empty() ? options_.default_project_path
                                                                  : std::string(".");
        }
        const std::string policy_version =
            node->policy_version.empty() ? std::string(remote::kDefaultNodePolicyVersion)
                                         : node->policy_version;
        const std::string open_cmd_id =
            SanitizeCoordId("cmd-open-" + session_id + "-" + RandomHex16(), 200);
        auto opened = coordinator_->QueueOpenSession(
            open_cmd_id, node_id, project_id, project_path, session_id, effective_mode,
            policy_version, 1, now_ms);
        if (!opened) {
            SetRpcError(out_error, app_server::kErrInternalError,
                        remote::CoordinatorErrorCode(opened.error()));
            return nlohmann::json();
        }
    } else {
        effective_mode = existing_session->result_sync_mode;
    }

    auto queued = coordinator_->QueueSubmitTurn(
        command_id, node_id, session_id, turn_id, prompt, now_ms);
    if (!queued) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(queued.error()));
        return nlohmann::json();
    }
    return nlohmann::json{
        {"commandId", queued->command_id},
        {"nodeId", node_id},
        {"sessionId", session_id},
        {"turnId", turn_id},
        {"resultSyncMode", ResultSyncModeToString(effective_mode)},
        {"state", std::string(remote::CommandStateName(queued->state))},
    };
}

nlohmann::json AssistantRemoteFacade::HandleRemoteTurnInterrupt(const nlohmann::json& params,
                                                                RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/turn/interrupt: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    const std::string session_id = ReadString(params, "sessionId");
    const std::string turn_id = ReadString(params, "turnId");
    if (node_id.empty() || session_id.empty() || turn_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/turn/interrupt: nodeId, sessionId, and turnId are required");
        return nlohmann::json();
    }
    std::string command_id = ReadString(params, "commandId");
    if (command_id.empty()) {
        command_id = GenerateShortId("cmd-cancel-");
    }
    auto queued = coordinator_->QueueCancelTurn(command_id, node_id, session_id, turn_id, NowMs());
    if (!queued) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(queued.error()));
        return nlohmann::json();
    }
    return nlohmann::json{
        {"commandId", queued->command_id},
        {"nodeId", node_id},
        {"sessionId", session_id},
        {"turnId", turn_id},
        {"state", std::string(remote::CommandStateName(queued->state))},
    };
}

nlohmann::json AssistantRemoteFacade::HandleRemoteStreamRead(const nlohmann::json& params,
                                                             RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/stream/read: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    const std::string session_id = ReadString(params, "sessionId");
    if (node_id.empty() || session_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/stream/read: nodeId and sessionId are required");
        return nlohmann::json();
    }
    const std::string ui_stream_id = ReadString(params, "uiStreamId");
    std::uint64_t after_ui_seq = 0;
    std::uint64_t max_records = remote::kDefaultUiStreamPageLimit;
    if (!ReadOptionalUint64(params, "afterUiSeq", after_ui_seq)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_after_ui_seq");
        return nlohmann::json();
    }
    if (!ReadOptionalUint64(params, "maxRecords", max_records) || max_records == 0) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_max_records");
        return nlohmann::json();
    }
    max_records = std::min<std::uint64_t>(max_records, remote::kMaxUiStreamPageLimit);

    auto read = coordinator_->ReadSessionUiStream(
        node_id, session_id, ui_stream_id, after_ui_seq, static_cast<std::size_t>(max_records));
    if (!read) {
        if (read.error() == remote::CoordinatorError::SessionNotFound) {
            return nlohmann::json{
                {"nodeId", node_id},
                {"sessionId", session_id},
                {"uiStreamId", ""},
                {"records", nlohmann::json::array()},
                {"historyGap", false},
                {"earliestAvailableUiSeq", 0},
                {"lastUiSeq", 0},
            };
        }
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(read.error()));
        return nlohmann::json();
    }

    nlohmann::json records = nlohmann::json::array();
    for (const auto& rec : read->records) {
        records.push_back(rec.ToJson());
    }
    return nlohmann::json{
        {"nodeId", read->node_id},
        {"sessionId", read->session_id},
        {"uiStreamId", read->ui_stream_id},
        {"records", std::move(records)},
        {"historyGap", read->history_gap},
        {"earliestAvailableUiSeq", read->earliest_available_ui_seq},
        {"lastUiSeq", read->last_ui_seq},
    };
}

nlohmann::json AssistantRemoteFacade::HandleRemoteApprovalList(const nlohmann::json& params,
                                                               RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/approval/list: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& entry : coordinator_->ListPendingApprovals(node_id)) {
        nlohmann::json item{
            {"nodeId", entry.node_id},
            {"material", entry.material.ToJson()},
            {"recordedAtMs", entry.recorded_at_ms},
            {"resolved", entry.decision.has_value()},
        };
        if (entry.decision.has_value()) {
            item["decision"] = nlohmann::json{
                {"decision", entry.decision->decision},
                {"decidedAtMs", entry.decision->decided_at_ms},
                {"decidedBy", entry.decision->decided_by},
            };
        }
        arr.push_back(std::move(item));
    }
    return nlohmann::json{{"approvals", std::move(arr)}};
}

nlohmann::json AssistantRemoteFacade::HandleRemoteApprovalRespond(const nlohmann::json& params,
                                                                  RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/approval/respond: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    const std::string request_id = ReadString(params, "requestId");
    if (node_id.empty() || request_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "remote/approval/respond: nodeId and requestId are required");
        return nlohmann::json();
    }

    std::string decision;
    if (params.contains("decision")) {
        if (!params["decision"].is_string()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_decision");
            return nlohmann::json();
        }
        decision = ToLowerAscii(params["decision"].get_ref<const std::string&>());
    } else if (params.contains("approved")) {
        if (!params["approved"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_decision");
            return nlohmann::json();
        }
        decision = params["approved"].get<bool>() ? "approve" : "deny";
    }
    if (decision.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_decision",
                    "remote/approval/respond: decision or approved is required");
        return nlohmann::json();
    }

    const auto entry = coordinator_->GetApproval(node_id, request_id);
    if (!entry.has_value()) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(remote::CoordinatorError::ApprovalNotFound));
        return nlohmann::json();
    }

    std::string session_id = ReadString(params, "sessionId");
    if (session_id.empty()) {
        session_id = entry->material.session_id;
    }
    std::string arguments_sha256 = ReadString(params, "argumentsSha256");
    if (arguments_sha256.empty()) {
        arguments_sha256 = entry->material.arguments_sha256;
    } else if (!remote::ConstantTimeEqual(arguments_sha256, entry->material.arguments_sha256)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "approval_arguments_digest_mismatch",
                    "approval_arguments_digest_mismatch");
        return nlohmann::json();
    }

    std::string decided_by = ReadString(params, "decidedBy");
    if (decided_by.empty()) {
        decided_by = "assistant_ui";
    }
    std::string command_id = ReadString(params, "commandId");
    if (command_id.empty()) {
        command_id = GenerateShortId("cmd-appr-");
    }

    const std::int64_t now_ms = NowMs();
    remote::ApprovalReply reply;
    reply.request_id = request_id;
    reply.session_id = session_id;
    reply.arguments_sha256 = arguments_sha256;
    reply.policy_version = entry->material.policy_version;
    reply.decision = decision;
    reply.decided_at_ms = now_ms;
    reply.decided_by = decided_by;

    auto queued = coordinator_->QueueApprovalDecision(command_id, node_id, reply, now_ms);
    if (!queued) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(queued.error()));
        return nlohmann::json();
    }

    const std::uint64_t seq = NextUiSeq();
    EmitEvent("remote/approval_resolved", nlohmann::json{
        {"commandId", queued->command_id},
        {"nodeId", node_id},
        {"requestId", request_id},
        {"sessionId", session_id},
        {"decision", decision},
        {"decidedBy", decided_by},
        {"decidedAtMs", now_ms},
        {"uiSeq", seq},
    });

    return nlohmann::json{
        {"ok", true},
        {"commandId", queued->command_id},
        {"nodeId", node_id},
        {"requestId", request_id},
        {"sessionId", session_id},
        {"decision", decision},
    };
}

nlohmann::json AssistantRemoteFacade::HandleExperimentList(const nlohmann::json& params,
                                                           RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/list: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    std::vector<std::string> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
        if (bridge == nullptr) {
            return nlohmann::json{
                {"jobs", nlohmann::json::array()},
                {"configured", false},
            };
        }
        const std::string filter_session = ReadString(params, "sessionId");
        if (!filter_session.empty()) {
            sessions.push_back(filter_session);
        } else {
            sessions.assign(known_experiment_sessions_.begin(), known_experiment_sessions_.end());
        }
    }

    nlohmann::json jobs_json = nlohmann::json::array();
    std::set<std::string> seen_ids;
    for (const std::string& sid : sessions) {
        for (const auto& rec : bridge->ListSessionJobs(sid)) {
            const std::string dedup_key = rec.session_id + '\0' + rec.client_job_id;
            if (seen_ids.insert(dedup_key).second) {
                jobs_json.push_back(ExperimentJobToUiJson(rec));
            }
        }
    }
    return nlohmann::json{
        {"jobs", std::move(jobs_json)},
        {"configured", true},
    };
}

nlohmann::json AssistantRemoteFacade::HandleExperimentStart(const nlohmann::json& params,
                                                            RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/start: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
    }
    if (bridge == nullptr) {
        SetRpcError(out_error, app_server::kErrInternalError, "runner.not_configured",
                    "runner.not_configured");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string project_id = ReadString(params, "projectId").empty()
                                       ? std::string("default")
                                       : ReadString(params, "projectId");
    const std::string client_job_id = ReadString(params, "clientJobId");
    if (session_id.empty() || client_job_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/start: sessionId and clientJobId are required");
        return nlohmann::json();
    }

    const nlohmann::json& spec_src =
        params.contains("spec") && params["spec"].is_object() ? params["spec"] : params;
    remote::ExperimentJobSpec spec;
    spec.executable = ReadString(spec_src, "executable");
    spec.cwd = ReadString(spec_src, "cwd");
    spec.description = ReadString(spec_src, "description");
    if (!ReadOptionalUint64(spec_src, "timeoutMs", spec.timeout_ms)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_timeout_ms");
        return nlohmann::json();
    }
    if (spec_src.contains("args")) {
        if (!spec_src["args"].is_array()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_args");
            return nlohmann::json();
        }
        for (const auto& item : spec_src["args"]) {
            if (!item.is_string()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_args");
                return nlohmann::json();
            }
            spec.args.push_back(item.get<std::string>());
        }
    }
    if (spec_src.contains("env")) {
        if (!spec_src["env"].is_array()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_env");
            return nlohmann::json();
        }
        for (const auto& item : spec_src["env"]) {
            if (!item.is_string()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_env");
                return nlohmann::json();
            }
            spec.env.push_back(item.get<std::string>());
        }
    }

    std::expected<remote::ExperimentJobRecord, remote::ExperimentBridgeError> started;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        known_experiment_sessions_.insert(session_id);
        started = bridge->StartJob(session_id, project_id, client_job_id, spec, NowMs());
    }
    if (!started) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::ExperimentBridgeErrorCode(started.error()));
        return nlohmann::json();
    }

    const nlohmann::json job_json = ExperimentJobToUiJson(*started);
    const std::uint64_t seq = NextUiSeq();
    nlohmann::json event_payload{
        {"kind", "experiment.started"},
        {"job", job_json},
        {"uiSeq", seq},
    };
    EmitEvent("assistant/job/event", event_payload);
    EmitEvent("experiment/event", event_payload);
    return job_json;
}

nlohmann::json AssistantRemoteFacade::HandleExperimentGet(const nlohmann::json& params,
                                                          RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/get: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
    }
    if (bridge == nullptr) {
        SetRpcError(out_error, app_server::kErrInternalError, "runner.not_configured");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string job_id = ReadString(params, "jobId");
    if (session_id.empty() || job_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/get: sessionId and jobId are required");
        return nlohmann::json();
    }
    std::expected<remote::ExperimentJobRecord, remote::ExperimentBridgeError> fetched;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fetched = bridge->GetJob(session_id, job_id, NowMs());
    }
    if (!fetched) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::ExperimentBridgeErrorCode(fetched.error()));
        return nlohmann::json();
    }
    return ExperimentJobToUiJson(*fetched);
}

nlohmann::json AssistantRemoteFacade::HandleExperimentCancel(const nlohmann::json& params,
                                                             RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/cancel: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
    }
    if (bridge == nullptr) {
        SetRpcError(out_error, app_server::kErrInternalError, "runner.not_configured");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string job_id = ReadString(params, "jobId");
    if (session_id.empty() || job_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/cancel: sessionId and jobId are required");
        return nlohmann::json();
    }
    std::expected<remote::ExperimentJobRecord, remote::ExperimentBridgeError> cancelled;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled = bridge->CancelJob(session_id, job_id, NowMs());
    }
    if (!cancelled) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::ExperimentBridgeErrorCode(cancelled.error()));
        return nlohmann::json();
    }

    const nlohmann::json job_json = ExperimentJobToUiJson(*cancelled);
    const std::uint64_t seq = NextUiSeq();
    nlohmann::json event_payload{
        {"kind", "experiment.cancelled"},
        {"job", job_json},
        {"uiSeq", seq},
    };
    EmitEvent("assistant/job/event", event_payload);
    EmitEvent("experiment/event", event_payload);
    return job_json;
}

nlohmann::json AssistantRemoteFacade::HandleExperimentLogs(const nlohmann::json& params,
                                                           RpcError& out_error) {
    (void)params;
    SetRpcError(out_error, app_server::kErrInternalError,
                remote::ExperimentBridgeErrorCode(remote::ExperimentBridgeError::FullLogSyncDisabled),
                "runner.full_log_sync_disabled");
    return nlohmann::json();
}

nlohmann::json AssistantRemoteFacade::HandleResultReadFull(const nlohmann::json& params,
                                                           RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "result/read_full: params must be an object");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string tool_call_id = ReadString(params, "toolCallId");
    const std::string result_id = ReadString(params, "resultId");
    if (session_id.empty() || tool_call_id.empty() || result_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "result/read_full: sessionId, toolCallId, and resultId are required");
        return nlohmann::json();
    }

    std::string node_id = ReadString(params, "nodeId");
    std::optional<remote::SessionBinding> session;
    if (!node_id.empty()) {
        session = coordinator_->GetSession(node_id, session_id);
    } else {
        for (const auto& candidate : coordinator_->ListSessions()) {
            if (candidate.session_id == session_id) {
                node_id = candidate.node_id;
                session = candidate;
                break;
            }
        }
    }

    if (!session.has_value()) {
        SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled",
                    "full_result_sync_disabled");
        return nlohmann::json();
    }
    const auto node = coordinator_->GetNode(node_id);
    if (!node.has_value() ||
        !node->allow_full_tool_results ||
        session->result_sync_mode != remote::ResultSyncMode::Full ||
        node->policy_version.empty() ||
        node->policy_version != session->policy_version) {
        SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled",
                    "full_result_sync_disabled");
        return nlohmann::json();
    }

    auto assembled =
        coordinator_->GetFullToolResult(node_id, session_id, tool_call_id, result_id);
    if (!assembled.has_value()) {
        bool request_if_missing = false;
        if (params.contains("requestIfMissing")) {
            if (!params["requestIfMissing"].is_boolean()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_request_if_missing");
                return nlohmann::json();
            }
            request_if_missing = params["requestIfMissing"].get<bool>();
        }
        if (!request_if_missing) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "result_not_found",
                        "result_not_found");
            return nlohmann::json();
        }

        std::uint64_t wait_ms = 0;
        if (!ReadOptionalUint64(params, "waitMs", wait_ms)) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_wait_ms");
            return nlohmann::json();
        }
        wait_ms = std::min<std::uint64_t>(wait_ms, kMaxResultWaitMs);

        remote::ResultSyncIdentity identity;
        identity.session_id = session_id;
        identity.tool_call_id = tool_call_id;
        identity.result_id = result_id;
        identity.operation_id = ReadString(params, "operationId");
        if (identity.operation_id.empty()) {
            identity.operation_id = SanitizeCoordId("op-read-" + result_id, 200);
        }
        identity.turn_id = ReadString(params, "turnId");
        if (identity.turn_id.empty()) {
            identity.turn_id = "turn-read";
        }
        identity.persisted_event_id = ReadString(params, "persistedEventId");
        if (identity.persisted_event_id.empty()) {
            identity.persisted_event_id = "ev-read";
        }

        const std::int64_t now_ms = NowMs();
        const std::string command_id = SanitizeCoordId(
            "cmd-full-" + tool_call_id + "-" + result_id + "-" + std::to_string(now_ms), 200);
        auto queued = coordinator_->QueueRequestFullResult(
            command_id, node_id, session_id, identity, now_ms);
        if (!queued) {
            SetRpcError(out_error, app_server::kErrInternalError,
                        remote::CoordinatorErrorCode(queued.error()));
            return nlohmann::json();
        }

        if (wait_ms > 0) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
            while (std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kResultPollIntervalMs));
                assembled = coordinator_->GetFullToolResult(
                    node_id, session_id, tool_call_id, result_id);
                if (assembled.has_value()) {
                    break;
                }
            }
        }

        if (!assembled.has_value()) {
            return nlohmann::json{
                {"mode", "full"},
                {"status", "pending"},
                {"commandId", queued->command_id},
                {"nodeId", node_id},
                {"sessionId", session_id},
                {"toolCallId", tool_call_id},
                {"resultId", result_id},
            };
        }

        // Re-verify two-tier policy after waiting in case it was revoked mid-poll.
        const auto current_node = coordinator_->GetNode(node_id);
        const auto current_session = coordinator_->GetSession(node_id, session_id);
        if (!current_node.has_value() || !current_session.has_value() ||
            !current_node->allow_full_tool_results ||
            current_session->result_sync_mode != remote::ResultSyncMode::Full ||
            current_node->policy_version.empty() ||
            current_node->policy_version != current_session->policy_version) {
            SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled",
                        "full_result_sync_disabled");
            return nlohmann::json();
        }
    }

    const bool want_chunked = params.contains("chunked") && params["chunked"].is_boolean() &&
                              params["chunked"].get<bool>();
    if (want_chunked) {
        std::uint64_t chunk_max_bytes = remote::kDefaultResultChunkBytes;
        if (!ReadOptionalUint64(params, "chunkMaxBytes", chunk_max_bytes) ||
            chunk_max_bytes < remote::kMinResultChunkBytes ||
            chunk_max_bytes > remote::kMaxResultChunkBytes) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_chunk_max_bytes");
            return nlohmann::json();
        }
        auto node_policy = remote::ParseNodeResultSyncPolicy(
            nlohmann::json{{"allow_full_tool_results", true}}, node->policy_version);
        if (!node_policy) {
            SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled");
            return nlohmann::json();
        }
        const remote::SessionResultSyncPolicy session_policy{
            session->session_id,
            session->result_sync_mode,
            session->session_policy_version,
        };
        const remote::SavedToolResult saved{
            remote::ResultContentKind::Text,
            true,
            true,
            assembled->text,
            assembled->text.size(),
        };
        runtime::SecretRedactor redactor;
        PopulateRedactor(redactor, options_.known_secrets);
        remote::ResultChunkOptions chunk_opts;
        chunk_opts.chunk_max_bytes = static_cast<std::size_t>(chunk_max_bytes);
        auto reader = remote::ChunkReader::Create(
            *node_policy, session_policy, assembled->identity, saved, redactor, chunk_opts);
        if (!reader) {
            SetRpcError(out_error, app_server::kErrInternalError,
                        remote::ResultChunkErrorCode(reader.error()));
            return nlohmann::json();
        }
        nlohmann::json chunks = nlohmann::json::array();
        while (reader->has_next()) {
            auto chunk = reader->NextChunk(*node_policy, session_policy, redactor);
            if (!chunk) {
                SetRpcError(out_error, app_server::kErrInternalError,
                            remote::ResultChunkErrorCode(chunk.error()));
                return nlohmann::json();
            }
            chunks.push_back(chunk->ToJson());
        }
        return nlohmann::json{
            {"mode", "full"},
            {"truncated", false},
            {"chunks", std::move(chunks)},
            {"transferId", reader->transfer_id()},
            {"totalBytes", reader->total_bytes()},
            {"originalBytes", reader->original_bytes()},
            {"redacted", reader->redacted()},
            {"policyVersion", reader->policy_version()},
            {"totalSha256", reader->total_sha256()},
            {"nodeAllowsFull", true},
            {"sessionId", session_id},
            {"toolCallId", tool_call_id},
            {"resultId", result_id},
        };
    }

    return nlohmann::json{
        {"mode", "full"},
        {"text", assembled->text},
        {"truncated", false},
        {"transferId", assembled->transfer_id},
        {"totalBytes", assembled->total_bytes},
        {"originalBytes", assembled->original_bytes},
        {"redacted", assembled->redacted},
        {"policyVersion", assembled->policy_version},
        {"totalSha256", assembled->total_sha256},
        {"nodeAllowsFull", true},
        {"sessionId", session_id},
        {"toolCallId", tool_call_id},
        {"resultId", result_id},
    };
}

nlohmann::json AssistantRemoteFacade::HandleApprovalExtractMaterial(const nlohmann::json& params,
                                                                    RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "approval/extract_material: params must be an object");
        return nlohmann::json();
    }
    remote::ApprovalRequestInput input;
    input.request_id = ReadString(params, "requestId");
    input.session_id = ReadString(params, "sessionId");
    input.tool_name = ReadString(params, "toolName");
    if (input.request_id.empty() || input.session_id.empty() || input.tool_name.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "approval/extract_material: requestId, sessionId, and toolName are required");
        return nlohmann::json();
    }
    const std::string cls_str = ReadString(params, "toolClass");
    if (!cls_str.empty()) {
        const auto parsed = ParseToolClassInput(cls_str);
        if (!parsed.has_value()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_tool_class");
            return nlohmann::json();
        }
        input.tool_class = *parsed;
    } else {
        input.tool_class = remote::ToolApprovalClass::Custom;
    }

    if (params.contains("rawArgumentsJson")) {
        if (!params["rawArgumentsJson"].is_string()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_raw_arguments");
            return nlohmann::json();
        }
        input.raw_arguments_json = params["rawArgumentsJson"].get<std::string>();
    } else if (params.contains("arguments")) {
        if (params["arguments"].is_string()) {
            input.raw_arguments_json = params["arguments"].get<std::string>();
        } else {
            input.raw_arguments_json = params["arguments"].dump();
        }
    } else {
        input.raw_arguments_json = "{}";
    }

    input.created_at_ms = NowMs();
    if (!ReadOptionalInt64(params, "createdAtMs", input.created_at_ms)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_created_at_ms");
        return nlohmann::json();
    }
    if (params.contains("expiresAtMs") && !params["expiresAtMs"].is_null()) {
        std::int64_t exp = 0;
        if (!ReadOptionalInt64(params, "expiresAtMs", exp)) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_expires_at_ms");
            return nlohmann::json();
        }
        input.expires_at_ms = exp;
    }

    if (params.contains("summaryFields")) {
        if (!params["summaryFields"].is_object()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_summary_fields");
            return nlohmann::json();
        }
        for (auto it = params["summaryFields"].begin(); it != params["summaryFields"].end(); ++it) {
            if (it.value().is_string()) {
                input.summary_fields.emplace(it.key(), it.value().get<std::string>());
            } else if (it.value().is_boolean()) {
                input.summary_fields.emplace(it.key(), it.value().get<bool>() ? "true" : "false");
            } else if (it.value().is_number_integer() || it.value().is_number_unsigned() ||
                       it.value().is_number_float()) {
                input.summary_fields.emplace(it.key(), it.value().dump());
            }
        }
    }

    runtime::SecretRedactor redactor;
    PopulateRedactor(redactor, options_.known_secrets);
    auto material = remote::ExtractApprovalDecisionMaterial(approval_policy_, input, redactor);
    if (!material) {
        SetRpcError(out_error, app_server::kErrInvalidParams,
                    remote::ApprovalPolicyErrorCode(material.error()));
        return nlohmann::json();
    }
    return material->ToJson();
}

void RegisterAssistantRemoteMethods(app_server::Dispatcher& dispatcher,
                                    const std::shared_ptr<AssistantRemoteFacade>& facade) {
    if (facade == nullptr) {
        return;
    }
    const auto bind_method = [&dispatcher, &facade](
        const char* method,
        nlohmann::json (AssistantRemoteFacade::*handler)(
            const nlohmann::json&, AssistantRemoteFacade::RpcError&)) {
        dispatcher.RegisterMethod(
            method,
            [facade, handler](const app_server::IncomingRequest& request,
                              app_server::DispatchContext&) -> std::optional<nlohmann::json> {
                AssistantRemoteFacade::RpcError err;
                nlohmann::json result = (*facade.*handler)(request.params, err);
                if (err.code != 0) {
                    const nlohmann::json data =
                        err.error_code.empty()
                            ? nlohmann::json()
                            : nlohmann::json{{"code", err.error_code}};
                    return app_server::MakeError(request.id, err.code, err.message, data);
                }
                return app_server::MakeResult(request.id, std::move(result));
            });
    };

    bind_method("node/list", &AssistantRemoteFacade::HandleNodeList);
    bind_method("node/enroll_token", &AssistantRemoteFacade::HandleNodeEnrollToken);
    bind_method("node/register", &AssistantRemoteFacade::HandleNodeRegister);
    bind_method("node/heartbeat", &AssistantRemoteFacade::HandleNodeHeartbeat);
    bind_method("remote/session/open", &AssistantRemoteFacade::HandleRemoteSessionOpen);
    bind_method("remote/session/list", &AssistantRemoteFacade::HandleRemoteSessionList);
    bind_method("remote/turn/start", &AssistantRemoteFacade::HandleRemoteTurnStart);
    bind_method("remote/turn/interrupt", &AssistantRemoteFacade::HandleRemoteTurnInterrupt);
    bind_method("remote/stream/read", &AssistantRemoteFacade::HandleRemoteStreamRead);
    bind_method("remote/approval/list", &AssistantRemoteFacade::HandleRemoteApprovalList);
    bind_method("remote/approval/respond", &AssistantRemoteFacade::HandleRemoteApprovalRespond);
    bind_method("experiment/list", &AssistantRemoteFacade::HandleExperimentList);
    bind_method("experiment/start", &AssistantRemoteFacade::HandleExperimentStart);
    bind_method("experiment/get", &AssistantRemoteFacade::HandleExperimentGet);
    bind_method("experiment/cancel", &AssistantRemoteFacade::HandleExperimentCancel);
    bind_method("experiment/logs", &AssistantRemoteFacade::HandleExperimentLogs);
    bind_method("result/read_full", &AssistantRemoteFacade::HandleResultReadFull);
    bind_method("approval/extract_material",
                &AssistantRemoteFacade::HandleApprovalExtractMaterial);
}

}  // namespace lubancode::app
