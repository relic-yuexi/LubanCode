#include "platform/sandbox_adapter.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <unordered_set>

#include "platform/process.hpp"

namespace lubancode::platform {
namespace {

bool IsAsciiAlpha(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

bool IsAsciiDigit(char ch) noexcept {
    return ch >= '0' && ch <= '9';
}

bool ContainsNul(std::string_view text) noexcept {
    return text.find('\0') != std::string_view::npos;
}

bool IsWindowsDriveAbsolute(std::string_view path) noexcept {
    return path.size() >= 3 && IsAsciiAlpha(path[0]) && path[1] == ':' &&
           (path[2] == '/' || path[2] == '\\');
}

bool IsWindowsUncPath(std::string_view path) noexcept {
    return path.size() >= 2 &&
           ((path[0] == '\\' && path[1] == '\\') || (path[0] == '/' && path[1] == '/'));
}

bool HasParentTraversalSegment(std::string_view path) noexcept {
    std::size_t pos = 0;
    while (pos <= path.size()) {
        const std::size_t next = path.find_first_of("/\\", pos);
        const std::size_t end = next == std::string_view::npos ? path.size() : next;
        const std::string_view segment = path.substr(pos, end - pos);
        if (segment == "..") {
            return true;
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    return false;
}

std::string NormalizeForPolicyCheck(std::string_view path) {
    std::string out(path);
    std::replace(out.begin(), out.end(), '\\', '/');
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

bool IsDriveRoot(std::string_view normalized) noexcept {
    return normalized.size() == 2 && IsAsciiAlpha(normalized[0]) && normalized[1] == ':';
}

bool IsForbiddenHostMount(std::string_view raw_host_path) {
    const std::string norm = NormalizeForPolicyCheck(raw_host_path);
    if (norm.empty() || norm == "/" || norm == "//" || IsDriveRoot(norm)) {
        return true;
    }
    if (norm.starts_with("//./pipe/") || norm.starts_with("//?/pipe/")) {
        return true;
    }
    if (norm == "/var/run/docker.sock" || norm == "/run/docker.sock" ||
        norm.ends_with("/docker.sock")) {
        return true;
    }
    if (norm == "/dev" || norm.starts_with("/dev/") || norm == "/proc" ||
        norm.starts_with("/proc/") || norm == "/sys" || norm.starts_with("/sys/")) {
        return true;
    }
    return false;
}

bool IsValidEnvKey(std::string_view key) noexcept {
    if (key.empty()) {
        return false;
    }
    if (!IsAsciiAlpha(key[0]) && key[0] != '_') {
        return false;
    }
    for (std::size_t i = 1; i < key.size(); ++i) {
        const char ch = key[i];
        if (!IsAsciiAlpha(ch) && !IsAsciiDigit(ch) && ch != '_') {
            return false;
        }
    }
    return true;
}

std::string NormalizeGuestKey(std::string_view guest_path) {
    std::string key(guest_path);
    while (key.size() > 1 && key.back() == '/') {
        key.pop_back();
    }
    return key;
}

std::expected<void, SandboxErrorInfo> ValidateMount(const SandboxMount& mount,
                                                    std::unordered_set<std::string>& seen_guests) {
    if (mount.host_path.empty()) {
        return std::unexpected(
            MakeSandboxError(SandboxError::InvalidSpec, "mount host_path must not be empty"));
    }
    if (ContainsSandboxControlOrNul(mount.host_path)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount host_path must not contain control or NUL bytes"));
    }
    if (mount.host_path.find(',') != std::string::npos) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount host_path must not contain commas"));
    }

    const bool host_win_drive = IsWindowsDriveAbsolute(mount.host_path);
    const bool host_unc = IsWindowsUncPath(mount.host_path);
    const bool host_posix_abs = mount.host_path[0] == '/';
    if (!host_win_drive && !host_unc && !host_posix_abs) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount host_path must be an absolute path"));
    }
    if (HasParentTraversalSegment(mount.host_path)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount host_path must not contain '..' traversal segments"));
    }
    if (host_win_drive) {
        if (mount.host_path.find(':', 2) != std::string::npos) {
            return std::unexpected(MakeSandboxError(
                SandboxError::InvalidSpec, "mount host_path must not contain extra ':' characters"));
        }
    } else if (mount.host_path.find(':') != std::string::npos) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount host_path must not contain ':' characters"));
    }
    if (IsForbiddenHostMount(mount.host_path)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec,
            "mount host_path references a forbidden host root, device, pipe, or docker socket: " +
                mount.host_path));
    }

    if (mount.guest_path.empty()) {
        return std::unexpected(
            MakeSandboxError(SandboxError::InvalidSpec, "mount guest_path must not be empty"));
    }
    if (ContainsSandboxControlOrNul(mount.guest_path)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount guest_path must not contain control or NUL bytes"));
    }
    if (mount.guest_path.find(',') != std::string::npos ||
        mount.guest_path.find(':') != std::string::npos ||
        mount.guest_path.find('\\') != std::string::npos) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec,
            "mount guest_path must be a POSIX path without ',', ':', or '\\'"));
    }
    if (mount.guest_path[0] != '/') {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount guest_path must be an absolute POSIX path"));
    }
    if (HasParentTraversalSegment(mount.guest_path)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount guest_path must not contain '..' traversal segments"));
    }

    const std::string guest_key = NormalizeGuestKey(mount.guest_path);
    if (guest_key == "/") {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "mount guest_path must not replace guest root '/'"));
    }
    if (!seen_guests.insert(guest_key).second) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "duplicate mount guest_path: " + mount.guest_path));
    }
    return {};
}

}  // namespace

std::string_view SandboxErrorCode(SandboxError error) noexcept {
    switch (error) {
        case SandboxError::InvalidSpec:
            return "sandbox.invalid_spec";
        case SandboxError::UnsupportedPlatform:
            return "sandbox.unsupported_platform";
        case SandboxError::DriverUnavailable:
            return "sandbox.driver_unavailable";
        case SandboxError::CapabilityUnsatisfied:
            return "sandbox.capability_unsatisfied";
        case SandboxError::InternalError:
            return "sandbox.internal_error";
    }
    return "sandbox.internal_error";
}

SandboxErrorInfo MakeSandboxError(SandboxError code, std::string message) {
    return SandboxErrorInfo{
        .code = code,
        .message = std::move(message),
    };
}

bool ContainsSandboxControlOrNul(std::string_view text) noexcept {
    for (const char ch : text) {
        if (ch == '\0' || ch == '\r' || ch == '\n') {
            return true;
        }
    }
    return false;
}

std::string TrimSandboxText(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

std::string FormatSandboxCpuLimit(double cores) {
    std::array<char, 64> buf{};
    const auto [ptr, ec] =
        std::to_chars(buf.data(), buf.data() + buf.size(), cores, std::chars_format::fixed, 3);
    if (ec != std::errc{}) {
        return "1";
    }
    std::string out(buf.data(), static_cast<std::size_t>(ptr - buf.data()));
    const std::size_t dot = out.find('.');
    if (dot != std::string::npos) {
        while (!out.empty() && out.back() == '0') {
            out.pop_back();
        }
        if (!out.empty() && out.back() == '.') {
            out.pop_back();
        }
    }
    return out;
}

std::expected<void, SandboxErrorInfo> ValidateSandboxLaunchSpec(const SandboxLaunchSpec& spec) {
    if (spec.executable.empty()) {
        return std::unexpected(
            MakeSandboxError(SandboxError::InvalidSpec, "executable must not be empty"));
    }
    if (ContainsSandboxControlOrNul(spec.executable)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "executable must not contain control or NUL bytes"));
    }

    for (const std::string& arg : spec.args) {
        if (ContainsNul(arg)) {
            return std::unexpected(
                MakeSandboxError(SandboxError::InvalidSpec, "args must not contain NUL bytes"));
        }
    }

    if (spec.cwd.empty()) {
        return std::unexpected(
            MakeSandboxError(SandboxError::InvalidSpec, "cwd must not be empty"));
    }
    if (ContainsSandboxControlOrNul(spec.cwd)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "cwd must not contain control or NUL bytes"));
    }
    const bool cwd_is_abs =
        spec.cwd[0] == '/' || IsWindowsDriveAbsolute(spec.cwd) || IsWindowsUncPath(spec.cwd);
    if (!cwd_is_abs) {
        return std::unexpected(
            MakeSandboxError(SandboxError::InvalidSpec, "cwd must be an absolute path"));
    }
    if (HasParentTraversalSegment(spec.cwd)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "cwd must not contain '..' traversal segments"));
    }

    if (spec.timeout_ms == 0 || spec.timeout_ms > kMaxSandboxTimeoutMs) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "timeout_ms must be between 1 and 86400000"));
    }
    if (spec.memory_limit_bytes < kMinSandboxMemoryBytes ||
        spec.memory_limit_bytes > kMaxSandboxMemoryBytes) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "memory_limit_bytes must be between 16 MiB and 64 GiB"));
    }
    if (!std::isfinite(spec.cpu_limit_cores) || spec.cpu_limit_cores < kMinSandboxCpuCores ||
        spec.cpu_limit_cores > kMaxSandboxCpuCores) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "cpu_limit_cores must be finite and between 0.1 and 128"));
    }

    std::unordered_set<std::string> seen_env_keys;
    seen_env_keys.reserve(spec.env.size());
    for (const auto& [key, value] : spec.env) {
        if (!IsValidEnvKey(key)) {
            return std::unexpected(MakeSandboxError(
                SandboxError::InvalidSpec, "invalid environment variable name: " + key));
        }
        if (ContainsNul(value)) {
            return std::unexpected(MakeSandboxError(
                SandboxError::InvalidSpec, "environment value must not contain NUL bytes: " + key));
        }
        if (!seen_env_keys.insert(key).second) {
            return std::unexpected(MakeSandboxError(
                SandboxError::InvalidSpec, "duplicate environment variable name: " + key));
        }
    }

    std::unordered_set<std::string> seen_guests;
    seen_guests.reserve(spec.mounts.size());
    for (const SandboxMount& mount : spec.mounts) {
        auto mount_ok = ValidateMount(mount, seen_guests);
        if (!mount_ok) {
            return std::unexpected(std::move(mount_ok.error()));
        }
    }

    return {};
}

SandboxProbeOutput RunSandboxProbeProcess(const std::vector<std::string>& argv, int timeout_ms) {
    SandboxProbeOutput out;
    if (argv.empty()) {
        out.error = "empty probe command";
        return out;
    }
    const ProcessResult result = RunProcess(argv, timeout_ms);
    out.output = result.output;
    if (result.spawn_failed) {
        out.launched = false;
        out.exit_code = -1;
        out.error = result.spawn_error.empty() ? "failed to spawn probe process"
                                               : result.spawn_error;
        return out;
    }
    if (result.timed_out) {
        out.launched = true;
        out.exit_code = -1;
        out.error = "probe process timed out";
        return out;
    }
    out.launched = true;
    out.exit_code = static_cast<int>(result.exit_code);
    return out;
}

}  // namespace lubancode::platform
