#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lubancode::platform {

// Error categories shared across sandbox platform adapters.
enum class SandboxError {
    InvalidSpec,
    UnsupportedPlatform,
    DriverUnavailable,
    CapabilityUnsatisfied,
    InternalError,
};

struct SandboxErrorInfo {
    SandboxError code = SandboxError::InvalidSpec;
    std::string message;
};

// Returns a stable machine-readable error code for logging and telemetry.
std::string_view SandboxErrorCode(SandboxError error) noexcept;

SandboxErrorInfo MakeSandboxError(SandboxError code, std::string message);

struct SandboxCapabilities {
    bool fs_isolation = false;
    bool net_isolation = false;
    bool process_tree_kill = false;
    bool linux_guest = false;
    std::string driver_name;
    std::string unsupported_reason;
};

struct SandboxMount {
    std::string host_path;
    std::string guest_path;
    bool read_only = true;
};

struct SandboxProfile {
    std::string id;
    std::string image;
    bool read_only_root = true;
    bool drop_all_caps = true;
    bool no_new_privileges = true;
    bool require_network_isolation = true;
};

struct SandboxLaunchSpec {
    std::string executable;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    std::string cwd;
    std::vector<SandboxMount> mounts;
    bool network_enabled = false;
    std::uint64_t timeout_ms = 60'000;
    std::uint64_t memory_limit_bytes = 512ULL * 1024ULL * 1024ULL;
    double cpu_limit_cores = 1.0;
};

struct SandboxAvailability {
    bool available = false;
    std::string status_code;
    std::string detail;
};

// Planned command invocation for a sandbox backend.
// Callers MUST launch `argv` with `EnvMode::Replace` and `env` so ambient
// parent environment variables never leak into the sandbox driver or guest.
struct SandboxCommandPlan {
    std::vector<std::string> argv;
    std::vector<std::pair<std::string, std::string>> env;
    std::vector<std::string> warnings;
};

// Result of running a driver availability probe command.
struct SandboxProbeOutput {
    bool launched = false;
    int exit_code = -1;
    std::string output;
    std::string error;
};

// Injectable probe runner enabling deterministic unit tests without requiring
// Docker, NVX, or a hypervisor installed on the host.
using SandboxProbeRunner =
    std::function<SandboxProbeOutput(const std::vector<std::string>& argv, int timeout_ms)>;

inline constexpr std::uint64_t kMaxSandboxTimeoutMs = 24ULL * 60ULL * 60ULL * 1000ULL;
inline constexpr std::uint64_t kMinSandboxMemoryBytes = 16ULL * 1024ULL * 1024ULL;
inline constexpr std::uint64_t kMaxSandboxMemoryBytes = 64ULL * 1024ULL * 1024ULL * 1024ULL;
inline constexpr double kMinSandboxCpuCores = 0.1;
inline constexpr double kMaxSandboxCpuCores = 128.0;

// Pure validation helper: enforces safe executable/env strings, absolute cwd,
// bounded resource limits, and safe non-overlapping mount specs.
std::expected<void, SandboxErrorInfo> ValidateSandboxLaunchSpec(const SandboxLaunchSpec& spec);

// Locale-independent formatting for CPU core limits (e.g. 1.0 -> "1", 1.5 -> "1.5").
std::string FormatSandboxCpuLimit(double cores);

// Trims leading and trailing ASCII whitespace from probe diagnostic text.
std::string TrimSandboxText(std::string_view text);

// Checks whether a string contains NUL, CR, or LF control characters.
bool ContainsSandboxControlOrNul(std::string_view text) noexcept;

// Default probe runner delegating to platform::RunProcess.
SandboxProbeOutput RunSandboxProbeProcess(const std::vector<std::string>& argv, int timeout_ms);

// Common interface implemented by sandbox platform adapters (Boxed Docker, NVX, etc.).
class SandboxAdapter {
public:
    virtual ~SandboxAdapter() = default;

    virtual std::string_view id() const noexcept = 0;
    virtual SandboxCapabilities capabilities() const = 0;
    virtual SandboxAvailability ProbeAvailability() const = 0;
    virtual std::expected<SandboxCommandPlan, SandboxErrorInfo> PlanLaunch(
        const SandboxLaunchSpec& spec) const = 0;
};

}  // namespace lubancode::platform
