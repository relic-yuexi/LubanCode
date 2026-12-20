#include "platform/sandbox_executor.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

#include "platform/process.hpp"
#include "platform/sandbox_boxed.hpp"
#include "platform/sandbox_nvx.hpp"

namespace lubancode::platform {
namespace {

bool RequiresAnyIsolation(const SandboxRequirement& req) noexcept {
    return req.require_fs_isolation || req.require_net_isolation || req.require_process_tree_kill;
}

SandboxErrorInfo IsolationUnavailable(SandboxError code, std::string detail) {
    constexpr std::string_view kPrefix = "isolation_unavailable";
    if (detail.empty()) {
        return MakeSandboxError(code, std::string(kPrefix));
    }
    if (detail.find(kPrefix) != std::string::npos) {
        return MakeSandboxError(code, std::move(detail));
    }
    return MakeSandboxError(code, std::string(kPrefix) + ": " + std::move(detail));
}

SandboxProbeRunner NormalizeProbeRunner(SandboxProbeRunner probe_runner) {
    if (!probe_runner) {
        return RunSandboxProbeProcess;
    }
    return probe_runner;
}

void AppendBounded(std::string& dst, bool& truncated, std::string_view chunk) {
    if (dst.size() >= kDefaultMaxOutputBytes) {
        truncated = true;
        return;
    }
    const std::size_t room = kDefaultMaxOutputBytes - dst.size();
    const std::size_t take = std::min(room, chunk.size());
    dst.append(chunk.data(), take);
    if (take < chunk.size()) {
        truncated = true;
    }
}

SandboxExecutionResult RunPlanWithChildProcess(const SandboxCommandPlan& plan,
                                               std::uint64_t timeout_ms,
                                               const std::string& cwd) {
    SandboxExecutionResult out;
    if (plan.argv.empty() || plan.argv.front().empty()) {
        out.exit_code = -1;
        out.stderr_text = "sandbox execution plan has empty argv";
        return out;
    }

    const std::string& command = plan.argv.front();
    std::vector<std::string> args;
    if (plan.argv.size() > 1) {
        args.assign(plan.argv.begin() + 1, plan.argv.end());
    }

    std::string stdout_buf;
    std::string stderr_buf;
    bool stdout_truncated = false;
    bool stderr_truncated = false;

    ChildProcess child;
    // Launch strictly with EnvMode::Replace using only `plan.env` so ambient
    // host environment variables and secrets are never inherited.
    const SpawnResult spawn = child.Start(
        command,
        args,
        plan.env,
        [&stdout_buf, &stdout_truncated](std::string_view chunk) {
            AppendBounded(stdout_buf, stdout_truncated, chunk);
            return true;  // Continue draining to avoid blocking the child on full pipe.
        },
        [&stderr_buf, &stderr_truncated](std::string_view chunk) {
            AppendBounded(stderr_buf, stderr_truncated, chunk);
        },
        cwd,
        EnvMode::Replace);
    if (!spawn.success) {
        out.exit_code = -1;
        out.stderr_text = spawn.error.empty() ? "failed to spawn sandbox process" : spawn.error;
        return out;
    }

    // Close stdin immediately so non-interactive commands reading stdin see EOF.
    child.CloseStdin();

    const std::uint64_t clamped_ms =
        std::min<std::uint64_t>(timeout_ms, static_cast<std::uint64_t>(std::numeric_limits<int>::max()));
    const int wait_ms = static_cast<int>(std::max<std::uint64_t>(1, clamped_ms));
    const bool exited = child.WaitForExit(wait_ms);
    if (!exited) {
        out.timed_out = true;
    }

    // Shutdown(0) kills the entire process tree immediately if still alive
    // (POSIX killpg SIGTERM->SIGKILL, Windows TerminateJobObject) and joins
    // reader threads before we read stdout/stderr buffers and exit_code.
    child.Shutdown(0);

    out.stdout_text = std::move(stdout_buf);
    out.stderr_text = std::move(stderr_buf);
    out.exit_code = out.timed_out ? -1 : child.exit_code();
    if (stdout_truncated) {
        out.warnings.push_back("stdout truncated at output capture limit");
    }
    if (stderr_truncated) {
        out.warnings.push_back("stderr truncated at output capture limit");
    }
    return out;
}

}  // namespace

std::string_view SandboxDriverKindName(SandboxDriverKind kind) noexcept {
    switch (kind) {
        case SandboxDriverKind::HostPassthrough:
            return "host-passthrough";
        case SandboxDriverKind::BoxedDocker:
            return "boxed-docker";
        case SandboxDriverKind::NvxLinuxGuest:
            return "nvx";
    }
    return "unknown";
}

std::unique_ptr<SandboxAdapter> CreateSandboxAdapter(SandboxDriverKind driver,
                                                     SandboxProfile profile,
                                                     SandboxProbeRunner probe_runner) {
    probe_runner = NormalizeProbeRunner(std::move(probe_runner));
    switch (driver) {
        case SandboxDriverKind::HostPassthrough:
            return nullptr;
        case SandboxDriverKind::BoxedDocker: {
            BoxedSandboxConfig config;
            config.profile = std::move(profile);
            return std::make_unique<BoxedSandboxAdapter>(std::move(config), std::move(probe_runner));
        }
        case SandboxDriverKind::NvxLinuxGuest: {
            NvxSandboxConfig config;
            config.profile = std::move(profile);
            return std::make_unique<NvxSandboxAdapter>(std::move(config), std::move(probe_runner));
        }
    }
    return nullptr;
}

std::expected<SandboxCapabilities, SandboxErrorInfo> VerifySandboxIsolation(
    const SandboxRequirement& req,
    SandboxProbeRunner probe_runner) {
    if (req.driver == SandboxDriverKind::HostPassthrough) {
        if (RequiresAnyIsolation(req)) {
            return std::unexpected(IsolationUnavailable(
                SandboxError::CapabilityUnsatisfied,
                "HostPassthrough cannot satisfy required sandbox isolation"));
        }
        return SandboxCapabilities{
            .fs_isolation = false,
            .net_isolation = false,
            .process_tree_kill = false,
            .linux_guest = false,
            .driver_name = std::string(SandboxDriverKindName(req.driver)),
            .unsupported_reason = {},
        };
    }

    auto adapter =
        CreateSandboxAdapter(req.driver, req.profile, NormalizeProbeRunner(std::move(probe_runner)));
    if (!adapter) {
        return std::unexpected(IsolationUnavailable(
            SandboxError::DriverUnavailable,
            "unknown sandbox driver kind"));
    }

    const SandboxCapabilities caps = adapter->capabilities();
    if (!caps.unsupported_reason.empty()) {
        return std::unexpected(
            IsolationUnavailable(SandboxError::UnsupportedPlatform, caps.unsupported_reason));
    }

    const SandboxAvailability availability = adapter->ProbeAvailability();
    if (!availability.available) {
        const SandboxError code =
            availability.status_code == SandboxErrorCode(SandboxError::UnsupportedPlatform)
                ? SandboxError::UnsupportedPlatform
                : SandboxError::DriverUnavailable;
        return std::unexpected(IsolationUnavailable(
            code,
            availability.detail.empty()
                ? "sandbox driver '" + std::string(adapter->id()) + "' is unavailable"
                : availability.detail));
    }

    if (req.require_fs_isolation && !caps.fs_isolation) {
        return std::unexpected(IsolationUnavailable(
            SandboxError::CapabilityUnsatisfied,
            "driver '" + std::string(adapter->id()) + "' lacks fs_isolation"));
    }
    if (req.require_net_isolation && !caps.net_isolation) {
        return std::unexpected(IsolationUnavailable(
            SandboxError::CapabilityUnsatisfied,
            "driver '" + std::string(adapter->id()) + "' lacks net_isolation"));
    }
    if (req.require_net_isolation && !req.profile.require_network_isolation) {
        return std::unexpected(IsolationUnavailable(
            SandboxError::CapabilityUnsatisfied,
            "sandbox profile disables required network isolation"));
    }
    if (req.require_process_tree_kill && !caps.process_tree_kill) {
        return std::unexpected(IsolationUnavailable(
            SandboxError::CapabilityUnsatisfied,
            "driver '" + std::string(adapter->id()) + "' lacks process_tree_kill"));
    }

    return caps;
}

std::expected<SandboxExecutionResult, SandboxErrorInfo> ExecuteInSandbox(
    const SandboxRequirement& req,
    const SandboxLaunchSpec& spec,
    SandboxProbeRunner probe_runner,
    SandboxProcessRunner process_runner) {
    auto valid = ValidateSandboxLaunchSpec(spec);
    if (!valid) {
        return std::unexpected(std::move(valid.error()));
    }

    if (req.require_net_isolation && spec.network_enabled) {
        return std::unexpected(IsolationUnavailable(
            SandboxError::CapabilityUnsatisfied,
            "network_enabled=true violates require_net_isolation"));
    }

    SandboxProbeRunner real_probe = NormalizeProbeRunner(std::move(probe_runner));
    std::optional<SandboxProbeOutput> cached_probe;
    SandboxProbeRunner caching_probe = [&real_probe, &cached_probe](
                                           const std::vector<std::string>& argv,
                                           int timeout_ms) -> SandboxProbeOutput {
        if (!cached_probe.has_value()) {
            cached_probe = real_probe(argv, timeout_ms);
        }
        return *cached_probe;
    };

    auto caps = VerifySandboxIsolation(req, caching_probe);
    if (!caps) {
        return std::unexpected(std::move(caps.error()));
    }

    SandboxCommandPlan plan;
    std::string host_cwd;
    std::string driver_name = std::string(SandboxDriverKindName(req.driver));

    if (req.driver == SandboxDriverKind::HostPassthrough) {
        // Reachable only when all isolation requirement flags are explicitly false.
        plan.argv.reserve(1 + spec.args.size());
        plan.argv.push_back(spec.executable);
        for (const std::string& arg : spec.args) {
            plan.argv.push_back(arg);
        }
        plan.env = spec.env;
        plan.warnings.push_back("HostPassthrough executed with sandbox isolation disabled");
        host_cwd = spec.cwd;
    } else {
        auto adapter = CreateSandboxAdapter(req.driver, req.profile, caching_probe);
        if (!adapter) {
            return std::unexpected(IsolationUnavailable(
                SandboxError::DriverUnavailable,
                "unknown sandbox driver kind"));
        }
        auto planned = adapter->PlanLaunch(spec);
        if (!planned) {
            if (planned.error().code == SandboxError::DriverUnavailable ||
                planned.error().code == SandboxError::UnsupportedPlatform ||
                planned.error().code == SandboxError::CapabilityUnsatisfied) {
                return std::unexpected(
                    IsolationUnavailable(planned.error().code, std::move(planned.error().message)));
            }
            return std::unexpected(std::move(planned.error()));
        }
        plan = std::move(*planned);
        driver_name = std::string(adapter->id());
        // Guest cwd is already embedded in the container/VM argv; the host
        // driver process itself runs from the caller's cwd.
        host_cwd.clear();
    }

    if (!process_runner) {
        process_runner = RunPlanWithChildProcess;
    }

    SandboxExecutionResult result = process_runner(plan, spec.timeout_ms, host_cwd);
    if (result.driver_name.empty()) {
        result.driver_name = std::move(driver_name);
    }
    if (!plan.warnings.empty()) {
        std::vector<std::string> merged;
        merged.reserve(plan.warnings.size() + result.warnings.size());
        for (std::string& warning : plan.warnings) {
            merged.push_back(std::move(warning));
        }
        for (std::string& warning : result.warnings) {
            merged.push_back(std::move(warning));
        }
        result.warnings = std::move(merged);
    }
    return result;
}

}  // namespace lubancode::platform
