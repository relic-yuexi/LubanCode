#include "remote/node_config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <set>
#include <utility>
#include <vector>

#include "platform/text_encoding.hpp"

namespace lubancode::remote {
namespace {

bool HasNul(std::string_view text) noexcept {
    return text.find('\0') != std::string_view::npos;
}

bool HasControlChars(std::string_view text, bool allow_whitespace = false) noexcept {
    for (const char raw : text) {
        const auto ch = static_cast<unsigned char>(raw);
        if (ch == 0x7f) {
            return true;
        }
        if (ch < 0x20) {
            if (allow_whitespace && (ch == '\t' || ch == '\r' || ch == '\n')) {
                continue;
            }
            return true;
        }
    }
    return false;
}

std::expected<void, RemoteConfigError> CheckRawText(std::string_view text) {
    if (text.size() > kMaxRemoteConfigBytes) {
        return std::unexpected(RemoteConfigError::ConfigTooLarge);
    }
    if (HasNul(text)) {
        return std::unexpected(RemoteConfigError::ContainsNul);
    }
    if (!platform::IsValidUtf8(std::string(text))) {
        return std::unexpected(RemoteConfigError::InvalidUtf8);
    }
    return {};
}

std::expected<void, RemoteConfigError> CheckStringContent(std::string_view value,
                                                          std::size_t max_len) {
    if (HasNul(value)) {
        return std::unexpected(RemoteConfigError::ContainsNul);
    }
    if (!platform::IsValidUtf8(std::string(value))) {
        return std::unexpected(RemoteConfigError::InvalidUtf8);
    }
    if (value.size() > max_len || HasControlChars(value, false)) {
        return std::unexpected(RemoteConfigError::InvalidType);
    }
    return {};
}

bool IsValidEnvName(std::string_view name) noexcept {
    if (name.empty() || name.size() > 128) {
        return false;
    }
    const auto first = static_cast<unsigned char>(name[0]);
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_')) {
        return false;
    }
    for (std::size_t i = 1; i < name.size(); ++i) {
        const auto ch = static_cast<unsigned char>(name[i]);
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '_')) {
            return false;
        }
    }
    return true;
}

bool IsLoopbackHost(std::string_view host) noexcept {
    if (host == "127.0.0.1" || host == "::1") {
        return true;
    }
    if (host.size() == 9) {
        std::string lower;
        lower.reserve(9);
        for (const char ch : host) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
        return lower == "localhost";
    }
    return false;
}

bool IsValidPort(std::string_view port) noexcept {
    if (port.empty() || port.size() > 5) {
        return false;
    }
    unsigned value = 0;
    for (const char ch : port) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        value = value * 10 + static_cast<unsigned>(ch - '0');
    }
    return value >= 1 && value <= 65535;
}

bool SplitHostPort(std::string_view authority, std::string_view& host_out,
                   std::string_view& port_out) noexcept {
    if (authority.empty()) {
        return false;
    }
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos || close == 1) {
            return false;
        }
        host_out = authority.substr(1, close - 1);
        if (close + 1 == authority.size()) {
            port_out = {};
            return true;
        }
        if (authority[close + 1] != ':') {
            return false;
        }
        port_out = authority.substr(close + 2);
        return IsValidPort(port_out);
    }
    const std::size_t colon = authority.rfind(':');
    if (colon == std::string_view::npos) {
        host_out = authority;
        port_out = {};
        return true;
    }
    if (authority.find(':') != colon) {
        return false;
    }
    host_out = authority.substr(0, colon);
    port_out = authority.substr(colon + 1);
    return !host_out.empty() && IsValidPort(port_out);
}

bool IsValidHostChars(std::string_view host) noexcept {
    if (host.empty() || host.size() > 253) {
        return false;
    }
    for (const char raw : host) {
        const auto ch = static_cast<unsigned char>(raw);
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == ':')) {
            return false;
        }
    }
    return true;
}

bool ValidateControlUrl(std::string_view url) noexcept {
    if (url.empty() || url.size() > kMaxRemoteUrlLength) {
        return false;
    }
    if (HasNul(url) || HasControlChars(url, false)) {
        return false;
    }
    for (const char ch : url) {
        if (ch == ' ' || ch == '\t') {
            return false;
        }
    }
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return false;
    }
    std::string scheme;
    scheme.reserve(scheme_end);
    for (std::size_t i = 0; i < scheme_end; ++i) {
        scheme.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(url[i]))));
    }
    const bool secure = (scheme == "https" || scheme == "wss");
    const bool plain = (scheme == "http" || scheme == "ws");
    if (!secure && !plain) {
        return false;
    }
    const std::string_view rest = url.substr(scheme_end + 3);
    const std::size_t path_pos = rest.find_first_of("/?#");
    const std::string_view authority =
        path_pos == std::string_view::npos ? rest : rest.substr(0, path_pos);
    // Reject embedded user:pass@ credentials in URLs.
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return false;
    }
    std::string_view host;
    std::string_view port;
    if (!SplitHostPort(authority, host, port) || !IsValidHostChars(host)) {
        return false;
    }
    // Plain HTTP/WS is only permitted on explicit loopback addresses.
    if (plain && !IsLoopbackHost(host)) {
        return false;
    }
    return true;
}

bool ValidateListenAddr(std::string_view addr) noexcept {
    if (addr.empty() || addr.size() > 256 || HasNul(addr) || HasControlChars(addr, false)) {
        return false;
    }
    if (addr.find(' ') != std::string_view::npos) {
        return false;
    }
    std::string_view host;
    std::string_view port;
    if (!SplitHostPort(addr, host, port)) {
        return false;
    }
    return !port.empty() && IsValidHostChars(host);
}

// Strict SAX parser that rejects duplicate object keys while preserving exact
// nlohmann::json value types.
class DuplicateKeyCheckSax final {
    using Json = nlohmann::json;

public:
    bool null() { return true; }
    bool boolean(bool) { return true; }
    bool number_integer(Json::number_integer_t) { return true; }
    bool number_unsigned(Json::number_unsigned_t) { return true; }
    bool number_float(Json::number_float_t, const Json::string_t&) { return true; }
    bool string(Json::string_t& val) {
        if (HasNul(val)) {
            error_ = RemoteConfigError::ContainsNul;
            return false;
        }
        if (!platform::IsValidUtf8(val)) {
            error_ = RemoteConfigError::InvalidUtf8;
            return false;
        }
        return true;
    }
    bool binary(Json::binary_t&) {
        error_ = RemoteConfigError::InvalidType;
        return false;
    }
    bool start_object(std::size_t) {
        if (key_stack_.size() >= 16) {
            error_ = RemoteConfigError::InvalidSyntax;
            return false;
        }
        key_stack_.emplace_back();
        return true;
    }
    bool key(Json::string_t& val) {
        if (HasNul(val)) {
            error_ = RemoteConfigError::ContainsNul;
            return false;
        }
        if (!platform::IsValidUtf8(val)) {
            error_ = RemoteConfigError::InvalidUtf8;
            return false;
        }
        if (key_stack_.empty()) {
            error_ = RemoteConfigError::InvalidSyntax;
            return false;
        }
        auto [it, inserted] = key_stack_.back().insert(val);
        if (!inserted) {
            error_ = RemoteConfigError::DuplicateKey;
            return false;
        }
        return true;
    }
    bool end_object() {
        if (key_stack_.empty()) {
            error_ = RemoteConfigError::InvalidSyntax;
            return false;
        }
        key_stack_.pop_back();
        return true;
    }
    bool start_array(std::size_t) { return true; }
    bool end_array() { return true; }
    template <class Exception>
    bool parse_error(std::size_t, const std::string&, const Exception&) {
        if (!error_.has_value()) {
            error_ = RemoteConfigError::InvalidSyntax;
        }
        return false;
    }

    std::optional<RemoteConfigError> error() const noexcept { return error_; }

private:
    std::vector<std::set<std::string>> key_stack_;
    std::optional<RemoteConfigError> error_;
};

std::expected<nlohmann::json, RemoteConfigError> ParseStrictJsonText(std::string_view json_text) {
    if (auto ok = CheckRawText(json_text); !ok) {
        return std::unexpected(ok.error());
    }
    DuplicateKeyCheckSax sax;
    if (!nlohmann::json::sax_parse(json_text.begin(), json_text.end(), &sax,
                                   nlohmann::json::input_format_t::json, true, false)) {
        return std::unexpected(sax.error().value_or(RemoteConfigError::InvalidSyntax));
    }
    if (sax.error().has_value()) {
        return std::unexpected(*sax.error());
    }
    nlohmann::json parsed = nlohmann::json::parse(json_text, nullptr, false);
    if (parsed.is_discarded()) {
        return std::unexpected(RemoteConfigError::InvalidSyntax);
    }
    return parsed;
}

std::expected<std::uint64_t, RemoteConfigError> ExtractUintField(const nlohmann::json& value) {
    if (value.is_number_unsigned()) {
        return value.get<std::uint64_t>();
    }
    if (value.is_number_integer()) {
        const auto signed_val = value.get<std::int64_t>();
        if (signed_val < 0) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        return static_cast<std::uint64_t>(signed_val);
    }
    return std::unexpected(RemoteConfigError::InvalidType);
}

std::expected<void, RemoteConfigError> CheckCredentialPair(
    const std::optional<std::string>& env_name, const std::optional<std::string>& file_path) {
    if (env_name.has_value() == file_path.has_value()) {
        return std::unexpected(RemoteConfigError::InvalidCredentialConfig);
    }
    if (env_name.has_value() && !IsValidEnvName(*env_name)) {
        return std::unexpected(RemoteConfigError::InvalidCredentialConfig);
    }
    if (file_path.has_value()) {
        if (file_path->empty() || file_path->size() > 4096 || HasNul(*file_path) ||
            HasControlChars(*file_path, false) || !platform::IsValidUtf8(*file_path)) {
            return std::unexpected(RemoteConfigError::InvalidCredentialConfig);
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// Minimal strict TOML subset parser (zero external dependencies)
// ---------------------------------------------------------------------------

void TrimTrailingSpaces(std::string_view& line) noexcept {
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
        line.remove_suffix(1);
    }
}

void TrimLeadingSpaces(std::string_view& line) noexcept {
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) {
        line.remove_prefix(1);
    }
}

bool AppendUtf8CodePoint(std::uint32_t cp, std::string& out) {
    if (cp == 0 || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
        return false;
    }
    if (cp <= 0x7f) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7ff) {
        out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp <= 0xffff) {
        out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
        out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
    return true;
}

bool ParseHexDigits(std::string_view input, std::size_t& pos, std::size_t count,
                    std::uint32_t& out) noexcept {
    if (pos + count > input.size()) {
        return false;
    }
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const char ch = input[pos + i];
        value <<= 4;
        if (ch >= '0' && ch <= '9') {
            value |= static_cast<std::uint32_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            value |= static_cast<std::uint32_t>(ch - 'a' + 10);
        } else if (ch >= 'A' && ch <= 'F') {
            value |= static_cast<std::uint32_t>(ch - 'A' + 10);
        } else {
            return false;
        }
    }
    pos += count;
    out = value;
    return true;
}

bool IsBareKeyChar(char raw) noexcept {
    const auto ch = static_cast<unsigned char>(raw);
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
}

std::expected<nlohmann::json, RemoteConfigError> ParseTomlValue(std::string_view text) {
    TrimLeadingSpaces(text);
    if (text.empty()) {
        return std::unexpected(RemoteConfigError::InvalidSyntax);
    }
    auto check_trailing = [](std::string_view tail) -> std::expected<void, RemoteConfigError> {
        TrimLeadingSpaces(tail);
        if (tail.empty() || tail.front() == '#') {
            return {};
        }
        return std::unexpected(RemoteConfigError::InvalidSyntax);
    };

    if (text.front() == '"') {
        if (text.size() >= 3 && text.substr(0, 3) == "\"\"\"") {
            return std::unexpected(RemoteConfigError::InvalidSyntax);
        }
        std::string out;
        std::size_t i = 1;
        bool closed = false;
        while (i < text.size()) {
            const char ch = text[i++];
            if (ch == '"') {
                closed = true;
                break;
            }
            if (ch == '\\') {
                if (i >= text.size()) {
                    return std::unexpected(RemoteConfigError::InvalidSyntax);
                }
                const char esc = text[i++];
                switch (esc) {
                    case '\\': out.push_back('\\'); break;
                    case '"': out.push_back('"'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        std::uint32_t cp = 0;
                        if (!ParseHexDigits(text, i, 4, cp)) {
                            return std::unexpected(RemoteConfigError::InvalidSyntax);
                        }
                        if (cp == 0) {
                            return std::unexpected(RemoteConfigError::ContainsNul);
                        }
                        if (!AppendUtf8CodePoint(cp, out)) {
                            return std::unexpected(RemoteConfigError::InvalidUtf8);
                        }
                        break;
                    }
                    case 'U': {
                        std::uint32_t cp = 0;
                        if (!ParseHexDigits(text, i, 8, cp)) {
                            return std::unexpected(RemoteConfigError::InvalidSyntax);
                        }
                        if (cp == 0) {
                            return std::unexpected(RemoteConfigError::ContainsNul);
                        }
                        if (!AppendUtf8CodePoint(cp, out)) {
                            return std::unexpected(RemoteConfigError::InvalidUtf8);
                        }
                        break;
                    }
                    default:
                        return std::unexpected(RemoteConfigError::InvalidSyntax);
                }
                continue;
            }
            if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) {
                return std::unexpected(RemoteConfigError::InvalidSyntax);
            }
            out.push_back(ch);
        }
        if (!closed) {
            return std::unexpected(RemoteConfigError::InvalidSyntax);
        }
        if (auto ok = check_trailing(text.substr(i)); !ok) {
            return std::unexpected(ok.error());
        }
        if (!platform::IsValidUtf8(out)) {
            return std::unexpected(RemoteConfigError::InvalidUtf8);
        }
        return nlohmann::json(std::move(out));
    }

    if (text.front() == '\'') {
        if (text.size() >= 3 && text.substr(0, 3) == "'''") {
            return std::unexpected(RemoteConfigError::InvalidSyntax);
        }
        const std::size_t close = text.find('\'', 1);
        if (close == std::string_view::npos) {
            return std::unexpected(RemoteConfigError::InvalidSyntax);
        }
        const std::string_view body = text.substr(1, close - 1);
        if (HasControlChars(body, false)) {
            return std::unexpected(RemoteConfigError::InvalidSyntax);
        }
        if (auto ok = check_trailing(text.substr(close + 1)); !ok) {
            return std::unexpected(ok.error());
        }
        return nlohmann::json(std::string(body));
    }

    // Bare token up to whitespace or '#'.
    std::size_t end = 0;
    while (end < text.size() && text[end] != ' ' && text[end] != '\t' && text[end] != '#') {
        ++end;
    }
    const std::string_view token = text.substr(0, end);
    if (auto ok = check_trailing(text.substr(end)); !ok) {
        return std::unexpected(ok.error());
    }
    if (token == "true") {
        return nlohmann::json(true);
    }
    if (token == "false") {
        return nlohmann::json(false);
    }

    // Strict decimal integer (no floats, no hex/oct/bin, no leading zeros).
    std::string_view digits = token;
    bool negative = false;
    if (!digits.empty() && (digits.front() == '+' || digits.front() == '-')) {
        negative = (digits.front() == '-');
        digits.remove_prefix(1);
    }
    if (digits.empty()) {
        return std::unexpected(RemoteConfigError::InvalidSyntax);
    }
    std::string clean;
    clean.reserve(digits.size());
    bool prev_underscore = true;  // disallow leading '_'
    for (const char ch : digits) {
        if (ch == '_') {
            if (prev_underscore) {
                return std::unexpected(RemoteConfigError::InvalidSyntax);
            }
            prev_underscore = true;
            continue;
        }
        if (ch < '0' || ch > '9') {
            return std::unexpected(RemoteConfigError::InvalidSyntax);
        }
        clean.push_back(ch);
        prev_underscore = false;
    }
    if (prev_underscore || clean.empty() || (clean.size() > 1 && clean.front() == '0')) {
        return std::unexpected(RemoteConfigError::InvalidSyntax);
    }
    if (negative) {
        std::string signed_str = "-" + clean;
        std::int64_t val = 0;
        const auto [ptr, ec] =
            std::from_chars(signed_str.data(), signed_str.data() + signed_str.size(), val);
        if (ec != std::errc() || ptr != signed_str.data() + signed_str.size()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        return nlohmann::json(val);
    }
    std::uint64_t val = 0;
    const auto [ptr, ec] = std::from_chars(clean.data(), clean.data() + clean.size(), val);
    if (ec != std::errc() || ptr != clean.data() + clean.size()) {
        return std::unexpected(RemoteConfigError::InvalidType);
    }
    return nlohmann::json(val);
}

std::expected<nlohmann::json, RemoteConfigError> ParseTomlSection(std::string_view toml_text,
                                                                  std::string_view expected_table) {
    if (auto ok = CheckRawText(toml_text); !ok) {
        return std::unexpected(ok.error());
    }
    nlohmann::json result = nlohmann::json::object();
    bool saw_table = false;
    bool in_table = false;
    std::size_t pos = 0;
    while (pos <= toml_text.size()) {
        const std::size_t nl = toml_text.find('\n', pos);
        std::string_view line = nl == std::string_view::npos
                                    ? toml_text.substr(pos)
                                    : toml_text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (HasControlChars(line, true)) {
            return std::unexpected(RemoteConfigError::InvalidSyntax);
        }
        TrimLeadingSpaces(line);
        TrimTrailingSpaces(line);
        if (!line.empty() && line.front() != '#') {
            if (line.front() == '[') {
                const std::size_t close = line.find(']');
                if (close == std::string_view::npos || close == 1) {
                    return std::unexpected(RemoteConfigError::InvalidSyntax);
                }
                std::string_view table_name = line.substr(1, close - 1);
                TrimLeadingSpaces(table_name);
                TrimTrailingSpaces(table_name);
                std::string_view tail = line.substr(close + 1);
                TrimLeadingSpaces(tail);
                if (!tail.empty() && tail.front() != '#') {
                    return std::unexpected(RemoteConfigError::InvalidSyntax);
                }
                if (table_name != expected_table) {
                    return std::unexpected(RemoteConfigError::UnknownField);
                }
                if (saw_table || !result.empty()) {
                    return std::unexpected(RemoteConfigError::DuplicateKey);
                }
                saw_table = true;
                in_table = true;
            } else {
                const std::size_t eq = line.find('=');
                if (eq == std::string_view::npos || eq == 0) {
                    return std::unexpected(RemoteConfigError::InvalidSyntax);
                }
                std::string_view key_sv = line.substr(0, eq);
                TrimTrailingSpaces(key_sv);
                if (key_sv.empty() ||
                    !std::all_of(key_sv.begin(), key_sv.end(), IsBareKeyChar)) {
                    return std::unexpected(RemoteConfigError::InvalidSyntax);
                }
                const std::string key(key_sv);
                if (key == "tool_result_sync") {
                    return std::unexpected(RemoteConfigError::LegacyToolResultSyncRejected);
                }
                if (result.contains(key)) {
                    return std::unexpected(RemoteConfigError::DuplicateKey);
                }
                if (saw_table && !in_table) {
                    return std::unexpected(RemoteConfigError::InvalidSyntax);
                }
                auto value = ParseTomlValue(line.substr(eq + 1));
                if (!value) {
                    return std::unexpected(value.error());
                }
                result[key] = std::move(*value);
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    return result;
}

}  // namespace

std::string_view RemoteConfigErrorCode(RemoteConfigError error) noexcept {
    switch (error) {
        case RemoteConfigError::InvalidSyntax: return "remote_config_invalid_syntax";
        case RemoteConfigError::InvalidType: return "remote_config_invalid_type";
        case RemoteConfigError::InvalidUtf8: return "remote_config_invalid_utf8";
        case RemoteConfigError::ContainsNul: return "remote_config_contains_nul";
        case RemoteConfigError::ConfigTooLarge: return "remote_config_too_large";
        case RemoteConfigError::MissingRequiredField: return "remote_config_missing_required";
        case RemoteConfigError::UnknownField: return "remote_config_unknown_field";
        case RemoteConfigError::LegacyToolResultSyncRejected:
            return "remote_config_legacy_tool_result_sync_rejected";
        case RemoteConfigError::DuplicateKey: return "remote_config_duplicate_key";
        case RemoteConfigError::InvalidUrl: return "remote_config_invalid_url";
        case RemoteConfigError::InvalidCredentialConfig:
            return "remote_config_invalid_credential_config";
        case RemoteConfigError::InvalidStateDir: return "remote_config_invalid_state_dir";
        case RemoteConfigError::InvalidConcurrencyLimit:
            return "remote_config_invalid_concurrency_limit";
        case RemoteConfigError::InvalidPreviewLimit: return "remote_config_invalid_preview_limit";
        case RemoteConfigError::InvalidHeartbeatInterval:
            return "remote_config_invalid_heartbeat_interval";
        case RemoteConfigError::InvalidLabel: return "remote_config_invalid_label";
        case RemoteConfigError::InvalidPolicyVersion: return "remote_config_invalid_policy_version";
    }
    return "remote_config_invalid_error";
}

std::expected<NodeResultSyncPolicy, ResultSyncError> NodeConfig::BuildResultSyncPolicy() const {
    nlohmann::json section{
        {"allow_full_tool_results", allow_full_tool_results},
        {"preview_max_bytes", preview_max_bytes},
    };
    return ParseNodeResultSyncPolicy(section, policy_version);
}

std::expected<NodeConfig, RemoteConfigError> ParseNodeConfigJson(const nlohmann::json& json_obj) {
    if (!json_obj.is_object()) {
        return std::unexpected(RemoteConfigError::InvalidType);
    }

    static const std::set<std::string_view> kAllowedKeys{
        "control_url",
        "credential_env",
        "credential_file",
        "state_dir",
        "worker_concurrency_limit",
        "allow_full_tool_results",
        "preview_max_bytes",
        "heartbeat_interval_ms",
        "node_label",
        "policy_version",
    };

    for (auto it = json_obj.begin(); it != json_obj.end(); ++it) {
        if (it.key() == "tool_result_sync") {
            return std::unexpected(RemoteConfigError::LegacyToolResultSyncRejected);
        }
        if (!kAllowedKeys.contains(it.key())) {
            return std::unexpected(RemoteConfigError::UnknownField);
        }
    }

    NodeConfig config;
    nlohmann::json policy_section = nlohmann::json::object();

    // control_url (required)
    if (const auto it = json_obj.find("control_url"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, kMaxRemoteUrlLength); !ok) {
            return std::unexpected(ok.error());
        }
        if (!ValidateControlUrl(val)) {
            return std::unexpected(RemoteConfigError::InvalidUrl);
        }
        config.control_url = val;
    } else {
        return std::unexpected(RemoteConfigError::MissingRequiredField);
    }

    // credential_env / credential_file (exactly one required)
    if (const auto it = json_obj.find("credential_env"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 128); !ok) {
            return std::unexpected(ok.error());
        }
        config.credential_env = val;
    }
    if (const auto it = json_obj.find("credential_file"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 4096); !ok) {
            return std::unexpected(ok.error());
        }
        config.credential_file = val;
    }
    if (auto ok = CheckCredentialPair(config.credential_env, config.credential_file); !ok) {
        return std::unexpected(ok.error());
    }

    // state_dir (required)
    if (const auto it = json_obj.find("state_dir"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 4096); !ok) {
            return std::unexpected(ok.error());
        }
        if (val.empty()) {
            return std::unexpected(RemoteConfigError::InvalidStateDir);
        }
        config.state_dir = val;
    } else {
        return std::unexpected(RemoteConfigError::MissingRequiredField);
    }

    // worker_concurrency_limit (optional, bounded)
    if (const auto it = json_obj.find("worker_concurrency_limit"); it != json_obj.end()) {
        if (!it->is_number_integer() && !it->is_number_unsigned()) {
            return std::unexpected(RemoteConfigError::InvalidConcurrencyLimit);
        }
        auto val = ExtractUintField(*it);
        if (!val || *val < 1 || *val > kMaxWorkerConcurrencyLimit) {
            return std::unexpected(RemoteConfigError::InvalidConcurrencyLimit);
        }
        config.worker_concurrency_limit = static_cast<std::size_t>(*val);
    }

    // allow_full_tool_results / preview_max_bytes (validated via ParseNodeResultSyncPolicy)
    if (const auto it = json_obj.find("allow_full_tool_results"); it != json_obj.end()) {
        policy_section["allow_full_tool_results"] = *it;
    }
    if (const auto it = json_obj.find("preview_max_bytes"); it != json_obj.end()) {
        policy_section["preview_max_bytes"] = *it;
    }
    if (const auto it = json_obj.find("policy_version"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 200); !ok) {
            return std::unexpected(ok.error());
        }
        config.policy_version = val;
    }

    auto policy = ParseNodeResultSyncPolicy(policy_section, config.policy_version);
    if (!policy) {
        switch (policy.error()) {
            case ResultSyncError::InvalidPreviewLimit:
                return std::unexpected(RemoteConfigError::InvalidPreviewLimit);
            case ResultSyncError::InvalidIdentity:
                return std::unexpected(RemoteConfigError::InvalidPolicyVersion);
            default:
                return std::unexpected(RemoteConfigError::InvalidType);
        }
    }
    config.allow_full_tool_results = policy->allow_full_tool_results();
    config.preview_max_bytes = policy->preview_max_bytes();

    // heartbeat_interval_ms (optional, bounded)
    if (const auto it = json_obj.find("heartbeat_interval_ms"); it != json_obj.end()) {
        if (!it->is_number_integer() && !it->is_number_unsigned()) {
            return std::unexpected(RemoteConfigError::InvalidHeartbeatInterval);
        }
        auto val = ExtractUintField(*it);
        if (!val || *val < kMinHeartbeatIntervalMs || *val > kMaxHeartbeatIntervalMs) {
            return std::unexpected(RemoteConfigError::InvalidHeartbeatInterval);
        }
        config.heartbeat_interval_ms = *val;
    }

    // node_label (optional)
    if (const auto it = json_obj.find("node_label"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (HasNul(val)) {
            return std::unexpected(RemoteConfigError::ContainsNul);
        }
        if (!platform::IsValidUtf8(val)) {
            return std::unexpected(RemoteConfigError::InvalidUtf8);
        }
        if (val.size() > kMaxNodeLabelLength || HasControlChars(val, false)) {
            return std::unexpected(RemoteConfigError::InvalidLabel);
        }
        config.node_label = val;
    }

    return config;
}

std::expected<NodeConfig, RemoteConfigError> ParseNodeConfigJson(std::string_view json_text) {
    auto parsed = ParseStrictJsonText(json_text);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    return ParseNodeConfigJson(*parsed);
}

std::expected<NodeConfig, RemoteConfigError> ParseNodeConfigToml(std::string_view toml_text) {
    auto parsed = ParseTomlSection(toml_text, "node");
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    return ParseNodeConfigJson(*parsed);
}

std::expected<ControlConfig, RemoteConfigError> ParseControlConfigJson(
    const nlohmann::json& json_obj) {
    if (!json_obj.is_object()) {
        return std::unexpected(RemoteConfigError::InvalidType);
    }

    static const std::set<std::string_view> kAllowedKeys{
        "listen_addr",
        "state_dir",
        "credential_env",
        "credential_file",
        "heartbeat_interval_ms",
    };

    for (auto it = json_obj.begin(); it != json_obj.end(); ++it) {
        if (it.key() == "tool_result_sync") {
            return std::unexpected(RemoteConfigError::LegacyToolResultSyncRejected);
        }
        if (!kAllowedKeys.contains(it.key())) {
            return std::unexpected(RemoteConfigError::UnknownField);
        }
    }

    ControlConfig config;

    if (const auto it = json_obj.find("listen_addr"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 256); !ok) {
            return std::unexpected(ok.error());
        }
        if (!ValidateListenAddr(val)) {
            return std::unexpected(RemoteConfigError::InvalidUrl);
        }
        config.listen_addr = val;
    }

    if (const auto it = json_obj.find("state_dir"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 4096); !ok) {
            return std::unexpected(ok.error());
        }
        if (val.empty()) {
            return std::unexpected(RemoteConfigError::InvalidStateDir);
        }
        config.state_dir = val;
    } else {
        return std::unexpected(RemoteConfigError::MissingRequiredField);
    }

    if (const auto it = json_obj.find("credential_env"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 128); !ok) {
            return std::unexpected(ok.error());
        }
        config.credential_env = val;
    }
    if (const auto it = json_obj.find("credential_file"); it != json_obj.end()) {
        if (!it->is_string()) {
            return std::unexpected(RemoteConfigError::InvalidType);
        }
        const auto& val = it->get_ref<const std::string&>();
        if (auto ok = CheckStringContent(val, 4096); !ok) {
            return std::unexpected(ok.error());
        }
        config.credential_file = val;
    }
    if (config.credential_env.has_value() || config.credential_file.has_value()) {
        if (auto ok = CheckCredentialPair(config.credential_env, config.credential_file); !ok) {
            return std::unexpected(ok.error());
        }
    }

    if (const auto it = json_obj.find("heartbeat_interval_ms"); it != json_obj.end()) {
        if (!it->is_number_integer() && !it->is_number_unsigned()) {
            return std::unexpected(RemoteConfigError::InvalidHeartbeatInterval);
        }
        auto val = ExtractUintField(*it);
        if (!val || *val < kMinHeartbeatIntervalMs || *val > kMaxHeartbeatIntervalMs) {
            return std::unexpected(RemoteConfigError::InvalidHeartbeatInterval);
        }
        config.heartbeat_interval_ms = *val;
    }

    return config;
}

std::expected<ControlConfig, RemoteConfigError> ParseControlConfigJson(std::string_view json_text) {
    auto parsed = ParseStrictJsonText(json_text);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    return ParseControlConfigJson(*parsed);
}

std::expected<ControlConfig, RemoteConfigError> ParseControlConfigToml(std::string_view toml_text) {
    auto parsed = ParseTomlSection(toml_text, "control");
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    return ParseControlConfigJson(*parsed);
}

}  // namespace lubancode::remote
