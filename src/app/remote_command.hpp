// CLI entrypoints and bounded HTTP/1.1 wire helpers for distributed Control
// and Node roles (`lubancode control ...` and `lubancode node ...`).
//
// Boundary rule: talks directly to lubancode::remote::*, lubancode::platform::*,
// and lubancode::app_server::net::* — never includes <lubancore/*.hpp>.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "remote/http_wire.hpp"
#include "remote/node_config.hpp"

namespace lubancode::app {

inline constexpr std::size_t kMaxControlHttpHeaderBytes = 16 * 1024;
inline constexpr std::size_t kMaxControlHttpBodyBytes = 4 * 1024 * 1024;
inline constexpr std::int64_t kDefaultNodeApprovalTimeoutMs = 120000;

struct ListenEndpoint {
    std::string host;
    int port = 0;

    bool operator==(const ListenEndpoint&) const = default;
};

enum class HttpParseStatus {
    Ok,
    Incomplete,
    Malformed,
    HeaderTooLarge,
    BodyTooLarge,
};

struct HttpWireParseResult {
    HttpParseStatus status = HttpParseStatus::Incomplete;
    remote::HttpWireRequest request;
    std::string error_code;
};

struct CliCommandResult {
    int exit_code = 0;
    std::string stdout_text;
    std::string stderr_text;
};

// Strips any `?query` suffix from an HTTP request target path.
std::string_view StripHttpQuery(std::string_view path) noexcept;

// Parses `host:port` (IPv4 literal or `localhost`, port 1..65535).
std::expected<ListenEndpoint, std::string> ParseListenEndpoint(std::string_view listen_addr);

// Parses one bounded HTTP/1.1 request using Content-Length framing.
// Rejects path traversal segments (`..`), control characters, duplicate or
// conflicting Content-Length headers, Transfer-Encoding, and oversized headers/bodies.
HttpWireParseResult ParseHttpWireRequest(
    std::string_view raw,
    std::size_t max_header_bytes = kMaxControlHttpHeaderBytes,
    std::size_t max_body_bytes = kMaxControlHttpBodyBytes);

// Formats an HTTP/1.1 response with Connection: close and CR/LF-sanitized headers.
std::string FormatHttpWireResponse(const remote::HttpWireResponse& response);

// Loads and validates a TOML or JSON Control/Node configuration file with bounded
// regular-file reads and reparse-point rejection. Errors are fixed codes only.
std::expected<remote::ControlConfig, std::string> LoadControlConfigFromFile(const std::string& path);
std::expected<remote::NodeConfig, std::string> LoadNodeConfigFromFile(const std::string& path);

// Testable subcommand dispatchers returning captured stdout/stderr and exit code.
CliCommandResult ExecuteControlCliSubcommand(const std::vector<std::string>& args);
CliCommandResult ExecuteNodeCliSubcommand(const std::vector<std::string>& args);

// CLI top-level subcommand entrypoints (`lubancode control ...`, `lubancode node ...`).
int RunControlCommand(const std::vector<std::string>& args);
int RunNodeCommand(const std::vector<std::string>& args);

}  // namespace lubancode::app
