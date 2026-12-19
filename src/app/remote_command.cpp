#include "app/remote_command.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "app/node_turn_executor.hpp"
#include "app/version.hpp"
#include "app_server/ws_sockets.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/sandbox_executor.hpp"
#include "platform/secure_file.hpp"
#include "platform/sha256.hpp"
#include "platform/text_encoding.hpp"
#include "privacy/secret_scan.hpp"
#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/control_protocol.hpp"
#include "remote/experiment_bridge.hpp"
#include "remote/node_runtime.hpp"
#include "runtime/secret_resolver.hpp"
#include "trajectory/canonical_json.hpp"

namespace lubancode::app {
namespace {

constexpr std::int64_t kDefaultEnrollmentTtlMs = 3600 * 1000;  // 1 hour
constexpr std::uint32_t kDefaultEnrollmentMaxUses = 1;
constexpr std::size_t kMaxCredentialFileBytes = 16 * 1024;
constexpr int kAcceptPollMs = 150;
constexpr int kSocketRecvTimeoutMs = 5000;
constexpr int kDrainCloseTimeoutMs = 500;

std::atomic<bool>& RemoteStopFlag() noexcept {
    static std::atomic<bool> flag{false};
    return flag;
}

void HandleRemoteSignal(int) {
    RemoteStopFlag().store(true, std::memory_order_release);
}

std::int64_t NowEpochMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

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

std::string_view TrimAscii(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

std::string TrimTrailingNewlines(std::string text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    return text;
}

bool HasCrLfOrNul(std::string_view text) noexcept {
    return text.find_first_of("\r\n\0", 0, 3) != std::string_view::npos;
}

bool HasControlChars(std::string_view text) noexcept {
    return std::any_of(text.begin(), text.end(), [](char raw) {
        const auto ch = static_cast<unsigned char>(raw);
        return ch < 0x20 || ch == 0x7f;
    });
}

bool IsHttpTokenChar(char raw) noexcept {
    const auto ch = static_cast<unsigned char>(raw);
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
        (ch >= '0' && ch <= '9')) {
        return true;
    }
    switch (raw) {
        case '!':
        case '#':
        case '$':
        case '%':
        case '&':
        case '\'':
        case '*':
        case '+':
        case '-':
        case '.':
        case '^':
        case '_':
        case '`':
        case '|':
        case '~':
            return true;
        default:
            return false;
    }
}

bool ContainsEncodedDotDot(std::string_view segment) noexcept {
    auto hex_char_is_2e = [](std::string_view s, std::size_t pos) noexcept -> bool {
        if (pos + 2 >= s.size() || s[pos] != '%') {
            return false;
        }
        return s[pos + 1] == '2' && (s[pos + 2] == 'e' || s[pos + 2] == 'E');
    };
    if (segment == "..") {
        return true;
    }
    if (segment.size() == 4) {
        if (segment[0] == '.' && hex_char_is_2e(segment, 1)) return true;
        if (hex_char_is_2e(segment, 0) && segment[3] == '.') return true;
    }
    if (segment.size() == 6 && hex_char_is_2e(segment, 0) && hex_char_is_2e(segment, 3)) {
        return true;
    }
    return false;
}

bool HasPathTraversal(std::string_view path_without_query) noexcept {
    std::size_t start = 0;
    while (start <= path_without_query.size()) {
        const std::size_t slash = path_without_query.find('/', start);
        const std::string_view segment = slash == std::string_view::npos
                                             ? path_without_query.substr(start)
                                             : path_without_query.substr(start, slash - start);
        if (ContainsEncodedDotDot(segment)) {
            return true;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return false;
}

std::string LowerExtension(const std::string& path_str) {
    const std::filesystem::path p = platform::Utf8ToPath(path_str);
    std::string ext = platform::PathToUtf8(p.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return ext;
}

std::expected<std::string, std::string> ReadConfigBytes(const std::string& path_str) {
    if (path_str.empty() || path_str.find('\0') != std::string::npos) {
        return std::unexpected("invalid_config_path");
    }
    const std::filesystem::path path = platform::Utf8ToPath(path_str);
    if (!platform::RejectReparsePoint(path)) {
        return std::unexpected("config_reparse_point_rejected");
    }
    auto bytes = platform::ReadBoundedRegularFile(
        platform::FileIoPath(path), remote::kMaxRemoteConfigBytes);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    return *bytes;
}

bool ParseInt64Strict(std::string_view text, std::int64_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    std::int64_t value = 0;
    const auto* begin = text.data();
    const auto* end = begin + text.size();
    const auto res = std::from_chars(begin, end, value);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out = value;
    return true;
}

bool ParseUint64Strict(std::string_view text, std::uint64_t& out) noexcept {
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

bool ParseUint32Strict(std::string_view text, std::uint32_t& out) noexcept {
    std::uint64_t value = 0;
    if (!ParseUint64Strict(text, value) || value > 0xFFFFFFFFULL) {
        return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

const char* HttpReasonPhrase(int status) noexcept {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "OK";
    }
}

std::string ControlStateFilePath(const std::string& state_dir) {
    return platform::PathToUtf8(
        platform::Utf8ToPath(state_dir) / platform::Utf8ToPath(std::string(remote::kControlStateFileName)));
}

bool ControlStateExists(const std::string& state_dir) {
    if (state_dir.empty()) {
        return false;
    }
    std::error_code ec;
    const auto p = platform::Utf8ToPath(ControlStateFilePath(state_dir));
    return std::filesystem::exists(p, ec) && !ec;
}

std::expected<remote::ControlCoordinator, remote::CoordinatorError> OpenOrCreateCoordinator(
    const remote::ControlConfig& config) {
    std::error_code ec;
    if (!config.state_dir.empty()) {
        std::filesystem::create_directories(platform::Utf8ToPath(config.state_dir), ec);
        if (ec) {
            return std::unexpected(remote::CoordinatorError::IoFailed);
        }
    }
    if (ControlStateExists(config.state_dir)) {
        return remote::ControlCoordinator::Open(config);
    }
    return remote::ControlCoordinator::Create(config);
}

std::optional<std::string> ResolveCredentialSecret(
    const std::optional<std::string>& env_name,
    const std::optional<std::string>& file_path) {
    if (env_name.has_value() && !env_name->empty()) {
        if (const char* raw = std::getenv(env_name->c_str()); raw != nullptr && *raw != '\0') {
            return std::string(raw);
        }
    }
    if (file_path.has_value() && !file_path->empty()) {
        const std::filesystem::path p = platform::Utf8ToPath(*file_path);
        if (platform::RejectReparsePoint(p)) {
            auto bytes = platform::ReadBoundedRegularFile(
                platform::FileIoPath(p), kMaxCredentialFileBytes);
            if (bytes && !bytes->empty()) {
                return TrimTrailingNewlines(std::move(*bytes));
            }
        }
    }
    return std::nullopt;
}

std::string RandomNodeId() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string out = "node-";
    out.reserve(out.size() + 16);
    for (int i = 0; i < 2; ++i) {
        const std::uint32_t v = static_cast<std::uint32_t>(rd());
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(kHex[(v >> shift) & 0x0FU]);
        }
    }
    return out;
}

std::string RandomBootId() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string out = "boot-";
    out.reserve(out.size() + 16);
    for (int i = 0; i < 2; ++i) {
        const std::uint32_t v = static_cast<std::uint32_t>(rd());
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(kHex[(v >> shift) & 0x0FU]);
        }
    }
    return out;
}

std::optional<platform::SandboxDriverKind> ParseSandboxFlag(std::string_view value) noexcept {
    if (value == "host") return platform::SandboxDriverKind::HostPassthrough;
    if (value == "boxed") return platform::SandboxDriverKind::BoxedDocker;
    if (value == "nvx") return platform::SandboxDriverKind::NvxLinuxGuest;
    return std::nullopt;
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

nlohmann::json SerializeNodeRecordSafe(const remote::NodeRecord& node) {
    return nlohmann::json{
        {"nodeId", node.identity.node_id},
        {"label", node.node_label.empty() ? node.identity.node_id : node.node_label},
        {"controllerId", node.identity.controller_id},
        {"bootId", node.boot_id},
        {"os", node.os},
        {"arch", node.arch},
        {"programVersion", node.program_version},
        {"state", std::string(DisplayNodeState(node.readiness.state))},
        {"alive", node.readiness.alive},
        {"online", node.readiness.online},
        {"acceptingWork", node.readiness.accepting_work},
        {"activeWorkers", node.readiness.active_workers},
        {"workerConcurrencyLimit", node.worker_concurrency_limit},
        {"activeExperiments", node.readiness.active_experiments},
        {"lastContactMs", node.last_contact_ms},
        {"reasonCode", node.readiness.reason_code},
        {"allowFullToolResults", node.allow_full_tool_results},
        {"policyVersion", node.policy_version},
        {"allowedProjects", node.allowed_projects},
    };
}

std::string ControlUsageText() {
    return "Usage:\n"
           "  lubancode control serve --config <toml-or-json>\n"
           "  lubancode control token-create --config <toml-or-json> [--ttl-ms N] [--max-uses N]\n"
           "  lubancode control nodes --config <toml-or-json>\n"
           "  lubancode control status --config <toml-or-json>\n";
}

bool ParseProjectMapping(std::string_view raw,
                         std::string& out_id,
                         std::string& out_abs_path) {
    const std::size_t eq = raw.find('=');
    if (eq == std::string_view::npos || eq == 0 || eq + 1 >= raw.size()) {
        return false;
    }
    const std::string_view id = raw.substr(0, eq);
    const std::string_view path_sv = raw.substr(eq + 1);
    if (HasControlChars(id) || HasControlChars(path_sv)) {
        return false;
    }
    const std::string path_str(path_sv);
    if (!platform::Utf8ToPath(path_str).is_absolute()) {
        return false;
    }
    out_id = std::string(id);
    out_abs_path = path_str;
    return true;
}

remote::ToolApprovalClass MapToolApprovalClass(tools::ApprovalClass approval_class) noexcept {
    switch (approval_class) {
        case tools::ApprovalClass::FileEdit:
        case tools::ApprovalClass::FileDestructive:
            return remote::ToolApprovalClass::FileEdit;
        case tools::ApprovalClass::Command:
            return remote::ToolApprovalClass::Command;
        case tools::ApprovalClass::External:
            return remote::ToolApprovalClass::ExternalAction;
        case tools::ApprovalClass::None:
            return remote::ToolApprovalClass::Custom;
    }
    return remote::ToolApprovalClass::Custom;
}

std::string SanitizeApprovalSummaryValue(std::string_view raw,
                                         const runtime::SecretRedactor& secrets) {
    std::string cleaned = platform::SanitizeExternalText(std::string(raw));
    for (char& ch : cleaned) {
        const auto uch = static_cast<unsigned char>(ch);
        if ((uch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t') || uch == 0x7f) {
            ch = ' ';
        }
    }
    std::string redacted = secrets.Redact(cleaned);
    redacted = privacy::RedactSecrets(redacted);
    return platform::TruncateUtf8Prefix(redacted, remote::kDefaultApprovalFieldBytes);
}

std::string ExtractCommandExecutable(std::string_view command) {
    std::size_t start = 0;
    while (start < command.size() &&
           std::isspace(static_cast<unsigned char>(command[start]))) {
        ++start;
    }
    std::size_t end = start;
    while (end < command.size() &&
           !std::isspace(static_cast<unsigned char>(command[end]))) {
        ++end;
    }
    if (end <= start) {
        return "shell";
    }
    return std::string(command.substr(start, end - start));
}

std::map<std::string, std::string> BuildApprovalSummaryFields(
    const std::string& tool_name,
    remote::ToolApprovalClass mapped_class,
    const nlohmann::json& input,
    const runtime::SecretRedactor& secrets) {
    std::map<std::string, std::string> fields;
    if (mapped_class == remote::ToolApprovalClass::FileEdit) {
        fields["operation"] = SanitizeApprovalSummaryValue(tool_name, secrets);
        if (input.is_object() && input.contains("path") && input["path"].is_string()) {
            fields["path"] = SanitizeApprovalSummaryValue(
                input["path"].get<std::string>(), secrets);
        }
        return fields;
    }
    if (mapped_class == remote::ToolApprovalClass::Command) {
        std::string raw_cmd;
        if (input.is_object() && input.contains("command") && input["command"].is_string()) {
            raw_cmd = input["command"].get<std::string>();
        }
        fields["executable"] = SanitizeApprovalSummaryValue(
            ExtractCommandExecutable(raw_cmd), secrets);
        if (!raw_cmd.empty()) {
            fields["command_summary"] = SanitizeApprovalSummaryValue(raw_cmd, secrets);
        }
        if (input.is_object() && input.contains("cwd") && input["cwd"].is_string()) {
            fields["cwd"] = SanitizeApprovalSummaryValue(
                input["cwd"].get<std::string>(), secrets);
        }
        return fields;
    }
    if (mapped_class == remote::ToolApprovalClass::ExternalAction) {
        fields["action"] = SanitizeApprovalSummaryValue(tool_name, secrets);
        fields["target"] = "remote_tool";
    }
    return fields;
}

std::string NodeUsageText() {
    return "Usage:\n"
           "  lubancode node serve --config <toml-or-json> [--project <id>=<abs_path>]... "
           "[--allow-unattended-tools] [--approval-timeout-ms <ms>] "
           "[--runner-state-root DIR --runner-id ID] [--sandbox host|boxed|nvx]\n"
           "  lubancode node status --config <toml-or-json> [--sandbox host|boxed|nvx]\n";
}

std::optional<std::string> ExtractBearerTokenHeader(
    const std::vector<std::pair<std::string, std::string>>& headers) {
    for (const auto& [k, v] : headers) {
        if (k.size() != 13) {
            continue;
        }
        bool match = true;
        constexpr std::string_view kAuth = "authorization";
        for (std::size_t i = 0; i < 13; ++i) {
            if (static_cast<char>(std::tolower(static_cast<unsigned char>(k[i]))) != kAuth[i]) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }
        if (v.size() <= 7) {
            return std::nullopt;
        }
        constexpr std::string_view kPrefix = "bearer ";
        for (std::size_t i = 0; i < 7; ++i) {
            if (static_cast<char>(std::tolower(static_cast<unsigned char>(v[i]))) != kPrefix[i]) {
                return std::nullopt;
            }
        }
        std::string token = v.substr(7);
        if (token.empty() || token.find(' ') != std::string::npos) {
            return std::nullopt;
        }
        return token;
    }
    return std::nullopt;
}

void ServeSingleHttpConnection(
    app_server::net::Socket socket,
    const remote::ControlHttpRouter& router,
    std::map<std::string, std::string, std::less<>>* enrolled_secrets = nullptr) {
    socket.SetRecvTimeoutMs(kSocketRecvTimeoutMs);
    std::string raw;
    raw.reserve(4096);
    char buf[4096];
    const std::size_t hard_cap = kMaxControlHttpHeaderBytes + kMaxControlHttpBodyBytes + 64;

    while (raw.size() <= hard_cap) {
        const long got = socket.Recv(buf, sizeof(buf));
        if (got <= 0) {
            break;
        }
        raw.append(buf, static_cast<std::size_t>(got));
        const HttpWireParseResult parsed = ParseHttpWireRequest(raw);
        if (parsed.status == HttpParseStatus::Incomplete) {
            continue;
        }
        remote::HttpWireResponse resp;
        if (parsed.status == HttpParseStatus::Ok) {
            resp = router.Handle(parsed.request);
            if (enrolled_secrets != nullptr && resp.status == 200 &&
                StripHttpQuery(parsed.request.path) == remote::kRouteHello) {
                if (const auto bearer = ExtractBearerTokenHeader(parsed.request.headers);
                    bearer.has_value() && !bearer->empty()) {
                    const auto resp_json = nlohmann::json::parse(resp.body, nullptr, false);
                    if (!resp_json.is_discarded() && resp_json.is_object() &&
                        resp_json.contains("nodeId") && resp_json["nodeId"].is_string()) {
                        const std::string node_id = resp_json["nodeId"].get<std::string>();
                        if (!node_id.empty()) {
                            (*enrolled_secrets)[node_id] = *bearer;
                        }
                    }
                }
            }
        } else {
            resp.status = parsed.status == HttpParseStatus::HeaderTooLarge ? 431
                          : parsed.status == HttpParseStatus::BodyTooLarge ? 413
                                                                           : 400;
            resp.content_type = "application/json; charset=utf-8";
            resp.body = nlohmann::json{{"error", parsed.error_code}}.dump();
        }
        const std::string wire = FormatHttpWireResponse(resp);
        (void)socket.SendAll(wire);
        socket.DrainThenClose(kDrainCloseTimeoutMs);
        return;
    }
    remote::HttpWireResponse err;
    err.status = 400;
    err.content_type = "application/json; charset=utf-8";
    err.body = nlohmann::json{{"error", "invalid_http_request"}}.dump();
    (void)socket.SendAll(FormatHttpWireResponse(err));
    socket.DrainThenClose(kDrainCloseTimeoutMs);
}

CliCommandResult ErrorResult(std::string_view code_or_message) {
    CliCommandResult out;
    out.exit_code = 1;
    out.stderr_text = std::string(code_or_message) + "\n";
    return out;
}

}  // namespace

std::string_view StripHttpQuery(std::string_view path) noexcept {
    const std::size_t pos = path.find('?');
    return pos == std::string_view::npos ? path : path.substr(0, pos);
}

std::expected<ListenEndpoint, std::string> ParseListenEndpoint(std::string_view listen_addr) {
    if (listen_addr.empty() || HasControlChars(listen_addr)) {
        return std::unexpected("invalid_listen_addr");
    }
    if (listen_addr.find_first_of(" \t/\\") != std::string_view::npos) {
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
    if (!ParseUint64Strict(port_str, port) || port == 0 || port > 65535) {
        return std::unexpected("invalid_listen_port");
    }
    return ListenEndpoint{std::string(host), static_cast<int>(port)};
}

HttpWireParseResult ParseHttpWireRequest(std::string_view raw,
                                         std::size_t max_header_bytes,
                                         std::size_t max_body_bytes) {
    HttpWireParseResult out;
    const std::size_t header_end = raw.find("\r\n\r\n");
    if (header_end == std::string_view::npos) {
        if (raw.size() > max_header_bytes) {
            out.status = HttpParseStatus::HeaderTooLarge;
            out.error_code = "header_too_large";
            return out;
        }
        out.status = HttpParseStatus::Incomplete;
        return out;
    }
    if (header_end > max_header_bytes) {
        out.status = HttpParseStatus::HeaderTooLarge;
        out.error_code = "header_too_large";
        return out;
    }

    const std::string_view head = raw.substr(0, header_end);
    const std::size_t first_eol = head.find("\r\n");
    const std::string_view req_line =
        first_eol == std::string_view::npos ? head : head.substr(0, first_eol);
    if (req_line.empty() || req_line.find('\0') != std::string_view::npos) {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "invalid_request_line";
        return out;
    }

    const std::size_t sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos || sp1 == 0) {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "invalid_request_line";
        return out;
    }
    const std::size_t sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos || sp2 <= sp1 + 1 || sp2 + 1 >= req_line.size()) {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "invalid_request_line";
        return out;
    }
    if (req_line.find(' ', sp2 + 1) != std::string_view::npos) {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "invalid_request_line";
        return out;
    }

    const std::string_view method = req_line.substr(0, sp1);
    const std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string_view version = req_line.substr(sp2 + 1);

    if (!std::all_of(method.begin(), method.end(), [](char ch) {
            return ch >= 'A' && ch <= 'Z';
        })) {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "invalid_method";
        return out;
    }
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "invalid_http_version";
        return out;
    }
    if (target.empty() || target.front() != '/' || HasControlChars(target) ||
        target.find(' ') != std::string_view::npos || target.find('\\') != std::string_view::npos) {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "invalid_target";
        return out;
    }
    if (HasPathTraversal(StripHttpQuery(target))) {
        out.status = HttpParseStatus::Malformed;
        out.error_code = "path_traversal_rejected";
        return out;
    }

    std::size_t content_length = 0;
    bool has_content_length = false;
    std::vector<std::pair<std::string, std::string>> headers;

    if (first_eol != std::string_view::npos) {
        std::size_t pos = first_eol + 2;
        while (pos < head.size()) {
            const std::size_t eol = head.find("\r\n", pos);
            const std::string_view line =
                eol == std::string_view::npos ? head.substr(pos) : head.substr(pos, eol - pos);
            if (line.empty()) {
                break;
            }
            if (line.find('\0') != std::string_view::npos) {
                out.status = HttpParseStatus::Malformed;
                out.error_code = "invalid_header";
                return out;
            }
            const std::size_t colon = line.find(':');
            if (colon == std::string_view::npos || colon == 0) {
                out.status = HttpParseStatus::Malformed;
                out.error_code = "invalid_header";
                return out;
            }
            const std::string_view name = line.substr(0, colon);
            const std::string_view val = TrimAscii(line.substr(colon + 1));
            if (!std::all_of(name.begin(), name.end(), IsHttpTokenChar) || HasControlChars(val)) {
                out.status = HttpParseStatus::Malformed;
                out.error_code = "invalid_header";
                return out;
            }
            if (AsciiEqualIgnoreCase(name, "Transfer-Encoding")) {
                out.status = HttpParseStatus::Malformed;
                out.error_code = "unsupported_transfer_encoding";
                return out;
            }
            if (AsciiEqualIgnoreCase(name, "Content-Length")) {
                std::uint64_t parsed_len = 0;
                if (!ParseUint64Strict(val, parsed_len)) {
                    out.status = HttpParseStatus::Malformed;
                    out.error_code = "invalid_content_length";
                    return out;
                }
                if (has_content_length && parsed_len != content_length) {
                    out.status = HttpParseStatus::Malformed;
                    out.error_code = "conflicting_content_length";
                    return out;
                }
                if (parsed_len > max_body_bytes) {
                    out.status = HttpParseStatus::BodyTooLarge;
                    out.error_code = "body_too_large";
                    return out;
                }
                has_content_length = true;
                content_length = static_cast<std::size_t>(parsed_len);
            }
            headers.emplace_back(std::string(name), std::string(val));
            if (eol == std::string_view::npos) {
                break;
            }
            pos = eol + 2;
        }
    }

    const std::string_view after_head = raw.substr(header_end + 4);
    if (after_head.size() < content_length) {
        out.status = HttpParseStatus::Incomplete;
        return out;
    }

    out.status = HttpParseStatus::Ok;
    out.request.method = std::string(method);
    out.request.path = std::string(target);
    out.request.headers = std::move(headers);
    out.request.body = std::string(after_head.substr(0, content_length));
    return out;
}

std::string FormatHttpWireResponse(const remote::HttpWireResponse& response) {
    const std::string_view content_type =
        !response.content_type.empty() && !HasCrLfOrNul(response.content_type)
            ? std::string_view(response.content_type)
            : std::string_view("application/json; charset=utf-8");

    std::string out;
    out.reserve(256 + response.body.size());
    out += "HTTP/1.1 ";
    out += std::to_string(response.status);
    out += ' ';
    out += HttpReasonPhrase(response.status);
    out += "\r\nContent-Type: ";
    out += content_type;
    out += "\r\nContent-Length: ";
    out += std::to_string(response.body.size());
    out += "\r\nConnection: close\r\n";

    for (const auto& [k, v] : response.headers) {
        if (k.empty() || HasCrLfOrNul(k) || HasCrLfOrNul(v)) {
            continue;
        }
        if (AsciiEqualIgnoreCase(k, "Content-Type") ||
            AsciiEqualIgnoreCase(k, "Content-Length") ||
            AsciiEqualIgnoreCase(k, "Connection")) {
            continue;
        }
        out += k;
        out += ": ";
        out += v;
        out += "\r\n";
    }
    out += "\r\n";
    out += response.body;
    return out;
}

std::expected<remote::ControlConfig, std::string> LoadControlConfigFromFile(const std::string& path) {
    auto bytes = ReadConfigBytes(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    const bool is_json = LowerExtension(path) == ".json";
    auto cfg = is_json ? remote::ParseControlConfigJson(std::string_view(*bytes))
                       : remote::ParseControlConfigToml(std::string_view(*bytes));
    if (!cfg) {
        return std::unexpected(std::string(remote::RemoteConfigErrorCode(cfg.error())));
    }
    return *cfg;
}

std::expected<remote::NodeConfig, std::string> LoadNodeConfigFromFile(const std::string& path) {
    auto bytes = ReadConfigBytes(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    const bool is_json = LowerExtension(path) == ".json";
    auto cfg = is_json ? remote::ParseNodeConfigJson(std::string_view(*bytes))
                       : remote::ParseNodeConfigToml(std::string_view(*bytes));
    if (!cfg) {
        return std::unexpected(std::string(remote::RemoteConfigErrorCode(cfg.error())));
    }
    return *cfg;
}

CliCommandResult ExecuteControlCliSubcommand(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        return CliCommandResult{0, ControlUsageText(), ""};
    }
    const std::string& sub = args[0];
    std::string config_path;
    std::int64_t ttl_ms = kDefaultEnrollmentTtlMs;
    std::uint32_t max_uses = kDefaultEnrollmentMaxUses;

    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--help" || args[i] == "-h") {
            return CliCommandResult{0, ControlUsageText(), ""};
        }
        if (args[i] == "--config") {
            if (i + 1 >= args.size()) {
                return ErrorResult("missing_config_value");
            }
            config_path = args[++i];
            continue;
        }
        if (sub == "token-create" && args[i] == "--ttl-ms") {
            if (i + 1 >= args.size() || !ParseInt64Strict(args[++i], ttl_ms) || ttl_ms <= 0) {
                return ErrorResult("invalid_ttl_ms");
            }
            continue;
        }
        if (sub == "token-create" && args[i] == "--max-uses") {
            if (i + 1 >= args.size() || !ParseUint32Strict(args[++i], max_uses) || max_uses == 0) {
                return ErrorResult("invalid_max_uses");
            }
            continue;
        }
        return ErrorResult("unknown_option");
    }

    if (sub != "serve" && sub != "token-create" && sub != "nodes" && sub != "status") {
        return ErrorResult("unknown_control_subcommand");
    }
    if (config_path.empty()) {
        return ErrorResult("missing_config_flag");
    }

    auto cfg = LoadControlConfigFromFile(config_path);
    if (!cfg) {
        return ErrorResult(cfg.error());
    }

    if (sub == "token-create") {
        auto coord = OpenOrCreateCoordinator(*cfg);
        if (!coord) {
            return ErrorResult(remote::CoordinatorErrorCode(coord.error()));
        }
        auto issued = coord->IssueEnrollmentToken(ttl_ms, NowEpochMs(), max_uses);
        if (!issued) {
            return ErrorResult(remote::CoordinatorErrorCode(issued.error()));
        }
        const nlohmann::json out{
            {"tokenId", issued->token_id},
            {"token", issued->raw_token},
            {"fingerprint", issued->token_fingerprint},
            {"expiresAtMs", issued->expires_at_ms},
            {"maxUses", issued->max_uses},
        };
        return CliCommandResult{0, out.dump(2) + "\n", ""};
    }

    if (sub == "nodes") {
        auto coord = remote::ControlCoordinator::Open(*cfg);
        if (!coord) {
            return ErrorResult(remote::CoordinatorErrorCode(coord.error()));
        }
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& node : coord->ListNodes()) {
            arr.push_back(SerializeNodeRecordSafe(node));
        }
        return CliCommandResult{0, arr.dump(2) + "\n", ""};
    }

    if (sub == "status") {
        auto coord = remote::ControlCoordinator::Open(*cfg);
        if (!coord) {
            return ErrorResult(remote::CoordinatorErrorCode(coord.error()));
        }
        const auto nodes = coord->ListNodes();
        std::size_t online_count = 0;
        for (const auto& node : nodes) {
            if (node.readiness.online) {
                ++online_count;
            }
        }
        const auto sessions = coord->ListSessions();
        const nlohmann::json out{
            {"controllerId", coord->controller_id()},
            {"nodeCount", nodes.size()},
            {"onlineNodeCount", online_count},
            {"sessionCount", sessions.size()},
            {"heartbeatIntervalMs", coord->heartbeat_interval_ms()},
            {"heartbeatTimeoutMs", coord->heartbeat_timeout_ms()},
            {"healthy", true},
        };
        return CliCommandResult{0, out.dump(2) + "\n", ""};
    }

    // serve
    auto endpoint = ParseListenEndpoint(cfg->listen_addr);
    if (!endpoint) {
        return ErrorResult(endpoint.error());
    }
    auto coord = OpenOrCreateCoordinator(*cfg);
    if (!coord) {
        return ErrorResult(remote::CoordinatorErrorCode(coord.error()));
    }

    const std::optional<std::string> shared_secret =
        ResolveCredentialSecret(cfg->credential_env, cfg->credential_file);
    std::map<std::string, std::string, std::less<>> enrolled_secrets;
    remote::ControlHttpRouterOptions router_opts;
    router_opts.node_secret_lookup =
        [&enrolled_secrets, &coord, shared_secret](
            std::string_view node_id) -> std::optional<std::string> {
        if (const auto it = enrolled_secrets.find(node_id);
            it != enrolled_secrets.end() && !it->second.empty()) {
            return it->second;
        }
        if (shared_secret.has_value() && !shared_secret->empty() &&
            coord->GetNode(node_id).has_value()) {
            return *shared_secret;
        }
        return std::nullopt;
    };
    remote::ControlHttpRouter router(*coord, std::move(router_opts));

    app_server::net::Listener listener;
    std::string bind_err;
    if (!listener.Start(endpoint->host, endpoint->port, bind_err)) {
        return ErrorResult("control_listen_failed");
    }

    RemoteStopFlag().store(false, std::memory_order_release);
    const auto prev_int = std::signal(SIGINT, HandleRemoteSignal);
    const auto prev_term = std::signal(SIGTERM, HandleRemoteSignal);

    std::cerr << "lubancode control listening on " << endpoint->host << ":"
              << listener.actual_port() << " (controllerId=" << coord->controller_id() << ")\n";

    while (!RemoteStopFlag().load(std::memory_order_acquire)) {
        auto sock = listener.Accept(kAcceptPollMs);
        if (sock.has_value()) {
            ServeSingleHttpConnection(std::move(*sock), router, &enrolled_secrets);
            continue;
        }
        if (listener.stopped()) {
            break;
        }
        if (!listener.last_error().empty()) {
            std::signal(SIGINT, prev_int);
            std::signal(SIGTERM, prev_term);
            return ErrorResult("control_accept_failed");
        }
        (void)coord->EvaluateLiveness(NowEpochMs());
    }

    listener.Stop();
    std::signal(SIGINT, prev_int);
    std::signal(SIGTERM, prev_term);
    return CliCommandResult{0, "", ""};
}

CliCommandResult ExecuteNodeCliSubcommand(const std::vector<std::string>& args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h") {
        return CliCommandResult{0, NodeUsageText(), ""};
    }
    const std::string& sub = args[0];
    std::string config_path;
    std::string runner_state_root;
    std::string runner_id;
    std::optional<platform::SandboxDriverKind> sandbox_kind;
    std::vector<std::string> allowed_projects;
    std::map<std::string, std::string> project_paths;
    bool allow_unattended_tools = false;
    std::int64_t approval_timeout_ms = kDefaultNodeApprovalTimeoutMs;

    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--help" || args[i] == "-h") {
            return CliCommandResult{0, NodeUsageText(), ""};
        }
        if (args[i] == "--config") {
            if (i + 1 >= args.size()) {
                return ErrorResult("missing_config_value");
            }
            config_path = args[++i];
            continue;
        }
        if (sub == "serve" && args[i] == "--project") {
            if (i + 1 >= args.size()) {
                return ErrorResult("missing_project_value");
            }
            std::string project_id;
            std::string abs_path;
            if (!ParseProjectMapping(args[++i], project_id, abs_path)) {
                return ErrorResult("invalid_project_mapping");
            }
            if (std::find(allowed_projects.begin(), allowed_projects.end(), project_id) ==
                allowed_projects.end()) {
                allowed_projects.push_back(project_id);
            }
            project_paths[project_id] = abs_path;
            continue;
        }
        if (sub == "serve" && args[i] == "--allow-unattended-tools") {
            allow_unattended_tools = true;
            continue;
        }
        if (sub == "serve" && args[i] == "--approval-timeout-ms") {
            if (i + 1 >= args.size() ||
                !ParseInt64Strict(args[++i], approval_timeout_ms) ||
                approval_timeout_ms <= 0) {
                return ErrorResult("invalid_approval_timeout_ms");
            }
            continue;
        }
        if (sub == "serve" && args[i] == "--runner-state-root") {
            if (i + 1 >= args.size()) {
                return ErrorResult("missing_runner_state_root_value");
            }
            runner_state_root = args[++i];
            continue;
        }
        if (sub == "serve" && args[i] == "--runner-id") {
            if (i + 1 >= args.size()) {
                return ErrorResult("missing_runner_id_value");
            }
            runner_id = args[++i];
            continue;
        }
        if (args[i] == "--sandbox") {
            if (i + 1 >= args.size()) {
                return ErrorResult("missing_sandbox_value");
            }
            const auto parsed = ParseSandboxFlag(args[++i]);
            if (!parsed.has_value()) {
                return ErrorResult("invalid_sandbox_driver");
            }
            sandbox_kind = *parsed;
            continue;
        }
        return ErrorResult("unknown_option");
    }

    if (sub != "serve" && sub != "status") {
        return ErrorResult("unknown_node_subcommand");
    }
    if (config_path.empty()) {
        return ErrorResult("missing_config_flag");
    }
    if (runner_state_root.empty() != runner_id.empty()) {
        return ErrorResult("runner_flags_must_be_paired");
    }

    auto cfg = LoadNodeConfigFromFile(config_path);
    if (!cfg) {
        return ErrorResult(cfg.error());
    }

    nlohmann::json sandbox_json = nullptr;
    if (sandbox_kind.has_value() && *sandbox_kind != platform::SandboxDriverKind::HostPassthrough) {
        platform::SandboxRequirement req;
        req.driver = *sandbox_kind;
        req.require_fs_isolation = true;
        req.require_net_isolation = true;
        req.require_process_tree_kill = true;
        auto caps = platform::VerifySandboxIsolation(req);
        if (!caps) {
            return ErrorResult(platform::SandboxErrorCode(caps.error().code));
        }
        sandbox_json = nlohmann::json{
            {"driver", std::string(platform::SandboxDriverKindName(*sandbox_kind))},
            {"fsIsolation", caps->fs_isolation},
            {"netIsolation", caps->net_isolation},
            {"processTreeKill", caps->process_tree_kill},
            {"linuxGuest", caps->linux_guest},
            {"verified", true},
        };
    } else if (sandbox_kind.has_value()) {
        sandbox_json = nlohmann::json{
            {"driver", std::string(platform::SandboxDriverKindName(*sandbox_kind))},
            {"verified", false},
        };
    }

    const std::filesystem::path state_dir = platform::Utf8ToPath(cfg->state_dir);
    const std::filesystem::path id_path =
        state_dir / platform::Utf8ToPath(std::string(remote::kNodeIdentityFileName));
    std::optional<remote::NodeIdentity> existing_identity;
    if (std::error_code ec; std::filesystem::exists(id_path, ec) && !ec) {
        if (auto loaded = remote::LoadNodeIdentity(id_path); loaded.has_value()) {
            existing_identity = *loaded;
        }
    }

    if (sub == "status") {
        nlohmann::json out{
            {"nodeLabel", cfg->node_label},
            {"controlUrl", cfg->control_url},
            {"enrolled", existing_identity.has_value()},
            {"workerConcurrencyLimit", cfg->worker_concurrency_limit},
            {"allowFullToolResults", cfg->allow_full_tool_results},
            {"heartbeatIntervalMs", cfg->heartbeat_interval_ms},
            {"policyVersion", cfg->policy_version},
        };
        if (existing_identity.has_value()) {
            out["controllerId"] = existing_identity->controller_id;
            out["nodeId"] = existing_identity->node_id;
        }
        if (!sandbox_json.is_null()) {
            out["sandbox"] = std::move(sandbox_json);
        }
        return CliCommandResult{0, out.dump(2) + "\n", ""};
    }

    // serve
    const auto auth_secret = ResolveCredentialSecret(cfg->credential_env, cfg->credential_file);
    if (!auth_secret.has_value() || auth_secret->empty()) {
        return ErrorResult("missing_node_credential");
    }

    std::error_code ec;
    std::filesystem::create_directories(state_dir, ec);
    if (ec) {
        return ErrorResult("node_state_dir_create_failed");
    }

    std::shared_ptr<remote::ExperimentJobBridge> exp_bridge;
    if (!runner_state_root.empty()) {
        auto opened = remote::ExperimentJobBridge::Open(
            state_dir,
            runner_id,
            remote::MakeLocalMailboxRunnerTransport(platform::Utf8ToPath(runner_state_root)));
        if (!opened) {
            return ErrorResult(remote::ExperimentBridgeErrorCode(opened.error()));
        }
        (void)opened->ReconcileOnNodeRecovery(NowEpochMs());
        exp_bridge = std::make_shared<remote::ExperimentJobBridge>(std::move(*opened));
    }

    runtime::SecretRedactor secrets;
    {
        std::string secret_copy = *auth_secret;
        runtime::SecretValue secret_val(std::move(secret_copy));
        secrets.Register(secret_val);
    }

    RemoteStopFlag().store(false, std::memory_order_release);
    remote::HttpControlClient client(cfg->control_url, {}, &RemoteStopFlag());

    auto runtime_slot = std::make_shared<remote::NodeRuntime*>(nullptr);

    NodeAgentTurnExecutor::Options exec_opts;
    exec_opts.state_dir = state_dir;
    exec_opts.allow_unattended_tools = allow_unattended_tools;
    exec_opts.lubancode_version = std::string(kVersion);
    if (!allow_unattended_tools) {
        const std::string policy_version = cfg->policy_version;
        const std::string auth_secret_copy = *auth_secret;
        exec_opts.approval_handler =
            [runtime_slot, &client, &secrets, policy_version, auth_secret_copy,
             approval_timeout_ms](
                const std::string& session_id,
                const std::string& tool_use_id,
                const std::string& tool_name,
                tools::ApprovalClass approval_class,
                const nlohmann::json& input,
                std::string& out_denial_text) -> bool {
            remote::NodeRuntime* rt = runtime_slot ? *runtime_slot : nullptr;
            if (rt == nullptr || !rt->is_online()) {
                out_denial_text = "Remote node is not connected to Control for approval.";
                return false;
            }
            const auto mapped_class = MapToolApprovalClass(approval_class);
            remote::ApprovalRequestInput ap_in;
            ap_in.request_id =
                "apr-" + platform::Sha256Hex(session_id + ":" + tool_use_id).substr(0, 24);
            ap_in.session_id = session_id;
            ap_in.tool_name = tool_name;
            ap_in.tool_class = mapped_class;
            auto canonical_args = trajectory::CanonicalJsonDump(input);
            ap_in.raw_arguments_json = canonical_args ? *canonical_args : input.dump();
            ap_in.created_at_ms = NowEpochMs();
            const std::int64_t clamped_ttl_ms = std::clamp<std::int64_t>(
                approval_timeout_ms, 1000, static_cast<std::int64_t>(remote::kMaxApprovalTtlMs));
            ap_in.expires_at_ms = ap_in.created_at_ms + clamped_ttl_ms;
            ap_in.summary_fields =
                BuildApprovalSummaryFields(tool_name, mapped_class, input, secrets);

            const auto policy = remote::ApprovalMaterialPolicy::DefaultConservative(policy_version);
            auto mat = rt->SubmitApprovalMaterial(
                client, policy, ap_in, secrets, ap_in.created_at_ms);
            if (!mat) {
                out_denial_text = "Remote approval submission failed: " +
                                  std::string(remote::NodeRuntimeErrorCode(mat.error()));
                return false;
            }
            (void)rt->FlushUiStreams(client, ap_in.created_at_ms);
            if (mat->requires_local_fallback) {
                out_denial_text = "Remote approval requires local fallback (" +
                                  mat->fallback_reason + "), denied in headless node serve.";
                return false;
            }

            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(approval_timeout_ms);
            while (!RemoteStopFlag().load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline) {
                const std::int64_t poll_now = NowEpochMs();
                // Poll and process strictly approval.decision commands here to avoid
                // re-entering turn.submit while waiting for the current tool's approval.
                if (auto cmds = client.PollCommands(
                        rt->identity().node_id, rt->connection_epoch(),
                        auth_secret_copy, poll_now, 256);
                    cmds.has_value()) {
                    for (const auto& cmd : *cmds) {
                        if (cmd.operation_type == "approval.decision") {
                            (void)rt->ProcessSingleCommand(cmd, &client, poll_now, secrets);
                        }
                    }
                }
                (void)rt->FlushUiStreams(client, poll_now);
                if (auto reply = rt->GetApprovalDecision(ap_in.request_id); reply.has_value()) {
                    if (reply->decision == "approve") {
                        return true;
                    }
                    out_denial_text =
                        "Remote approval denied (decision=" + reply->decision + ").";
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (RemoteStopFlag().load(std::memory_order_acquire)) {
                out_denial_text = "Remote approval interrupted by node shutdown.";
            } else {
                out_denial_text = "Remote approval timed out after " +
                                  std::to_string(approval_timeout_ms) + "ms.";
            }
            return false;
        };
    }

    auto turn_executor = std::make_shared<NodeAgentTurnExecutor>(std::move(exec_opts));

    remote::NodeRuntimeOptions opts;
    opts.config = *cfg;
    opts.node_id = existing_identity.has_value() ? existing_identity->node_id : RandomNodeId();
    opts.program_version = std::string(kVersion);
    opts.boot_id = RandomBootId();
    opts.auth_secret = *auth_secret;
    opts.allowed_projects = std::move(allowed_projects);
    opts.project_paths = std::move(project_paths);
    opts.turn_executor = [turn_executor](const remote::TurnExecutionRequest& req) {
        return turn_executor->ExecuteTurn(req);
    };
    opts.cancel_executor = [turn_executor](std::string_view session_id,
                                           std::string_view turn_id) {
        return turn_executor->CancelTurn(session_id, turn_id);
    };
    if (exp_bridge != nullptr) {
        opts.active_experiments_provider = [exp_bridge]() -> std::uint32_t {
            return static_cast<std::uint32_t>(exp_bridge->ActiveJobCount());
        };
    }

    auto runtime_res = remote::NodeRuntime::Create(std::move(opts));
    if (!runtime_res) {
        return ErrorResult(remote::NodeRuntimeErrorCode(runtime_res.error()));
    }
    auto runtime = std::move(*runtime_res);
    *runtime_slot = runtime.get();
    struct RuntimeSlotGuard {
        std::shared_ptr<remote::NodeRuntime*> slot;
        ~RuntimeSlotGuard() {
            if (slot) {
                *slot = nullptr;
            }
        }
    } slot_guard{runtime_slot};

    if (auto recovered = runtime->Recover(NowEpochMs(), secrets); !recovered) {
        return ErrorResult(remote::NodeRuntimeErrorCode(recovered.error()));
    }

    const auto prev_int = std::signal(SIGINT, HandleRemoteSignal);
    const auto prev_term = std::signal(SIGTERM, HandleRemoteSignal);

    if (auto welcome = runtime->ConnectAndRegister(client, NowEpochMs()); !welcome) {
        std::signal(SIGINT, prev_int);
        std::signal(SIGTERM, prev_term);
        return ErrorResult(remote::NodeRuntimeErrorCode(welcome.error()));
    }

    std::cerr << "lubancode node connected (nodeId=" << runtime->identity().node_id
              << ", controllerId=" << runtime->identity().controller_id << ")\n";

    const auto interval = std::chrono::milliseconds(
        std::max<std::uint64_t>(cfg->heartbeat_interval_ms, remote::kMinHeartbeatIntervalMs));
    auto next_tick = std::chrono::steady_clock::now();

    while (!RemoteStopFlag().load(std::memory_order_acquire)) {
        const auto now_steady = std::chrono::steady_clock::now();
        if (now_steady >= next_tick) {
            const std::int64_t now_ms = NowEpochMs();
            (void)runtime->SendHeartbeat(client, now_ms);
            (void)runtime->PollAndProcessCommands(client, now_ms, secrets);
            (void)runtime->FlushUiStreams(client, now_ms);
            next_tick = now_steady + interval;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    runtime->Disconnect();
    *runtime_slot = nullptr;
    std::signal(SIGINT, prev_int);
    std::signal(SIGTERM, prev_term);
    return CliCommandResult{0, "", ""};
}

int RunControlCommand(const std::vector<std::string>& args) {
    const CliCommandResult res = ExecuteControlCliSubcommand(args);
    if (!res.stdout_text.empty()) {
        std::cout << res.stdout_text;
    }
    if (!res.stderr_text.empty()) {
        std::cerr << res.stderr_text;
    }
    return res.exit_code;
}

int RunNodeCommand(const std::vector<std::string>& args) {
    const CliCommandResult res = ExecuteNodeCliSubcommand(args);
    if (!res.stdout_text.empty()) {
        std::cout << res.stdout_text;
    }
    if (!res.stderr_text.empty()) {
        std::cerr << res.stderr_text;
    }
    return res.exit_code;
}

}  // namespace lubancode::app
