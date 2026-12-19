#include "platform/sandbox_boxed.hpp"

#include <cctype>
#include <string>
#include <utility>
#include <vector>

namespace lubancode::platform {
namespace {

bool HasWhitespaceOrControl(std::string_view text) noexcept {
    for (const char ch : text) {
        if (ch == '\0' || ch == '\r' || ch == '\n' ||
            std::isspace(static_cast<unsigned char>(ch)) != 0) {
            return true;
        }
    }
    return false;
}

}  // namespace

BoxedSandboxAdapter::BoxedSandboxAdapter(BoxedSandboxConfig config,
                                         SandboxProbeRunner probe_runner)
    : config_(std::move(config)), probe_runner_(std::move(probe_runner)) {
    if (!probe_runner_) {
        probe_runner_ = RunSandboxProbeProcess;
    }
}

std::string_view BoxedSandboxAdapter::id() const noexcept {
    return "boxed-docker";
}

SandboxCapabilities BoxedSandboxAdapter::capabilities() const {
    return SandboxCapabilities{
        .fs_isolation = true,
        .net_isolation = true,
        .process_tree_kill = true,
        .linux_guest = true,
        .driver_name = "docker",
        .unsupported_reason = {},
    };
}

SandboxAvailability BoxedSandboxAdapter::ProbeAvailability() const {
    if (config_.docker_binary.empty() || ContainsSandboxControlOrNul(config_.docker_binary)) {
        return SandboxAvailability{
            .available = false,
            .status_code = std::string(SandboxErrorCode(SandboxError::DriverUnavailable)),
            .detail = "docker binary path is empty or contains invalid characters",
        };
    }

    const std::vector<std::string> probe_argv = {
        config_.docker_binary,
        "version",
        "--format",
        "{{.Server.Version}}",
    };
    const SandboxProbeOutput probe = probe_runner_(probe_argv, config_.probe_timeout_ms);
    if (!probe.launched) {
        const std::string err = TrimSandboxText(probe.error);
        return SandboxAvailability{
            .available = false,
            .status_code = std::string(SandboxErrorCode(SandboxError::DriverUnavailable)),
            .detail = err.empty() ? "docker binary not found or failed to launch: " +
                                        config_.docker_binary
                                  : "docker unavailable (" + config_.docker_binary + "): " + err,
        };
    }
    if (probe.exit_code != 0) {
        const std::string detail =
            TrimSandboxText(probe.error.empty() ? probe.output : probe.error);
        return SandboxAvailability{
            .available = false,
            .status_code = std::string(SandboxErrorCode(SandboxError::DriverUnavailable)),
            .detail = detail.empty()
                          ? "docker version probe exited with code " +
                                std::to_string(probe.exit_code)
                          : "docker daemon unavailable (exit " +
                                std::to_string(probe.exit_code) + "): " + detail,
        };
    }

    const std::string version = TrimSandboxText(probe.output);
    return SandboxAvailability{
        .available = true,
        .status_code = "sandbox.ready",
        .detail = version.empty() ? "docker available" : "docker server version: " + version,
    };
}

std::expected<SandboxCommandPlan, SandboxErrorInfo> BoxedSandboxAdapter::PlanLaunch(
    const SandboxLaunchSpec& spec) const {
    return PlanLaunchWithProfile(spec, config_.profile);
}

std::expected<SandboxCommandPlan, SandboxErrorInfo> BoxedSandboxAdapter::PlanLaunchWithProfile(
    const SandboxLaunchSpec& spec, const SandboxProfile& profile) const {
    auto valid = ValidateSandboxLaunchSpec(spec);
    if (!valid) {
        return std::unexpected(std::move(valid.error()));
    }

    const std::string& image = !profile.image.empty() ? profile.image : config_.default_image;
    if (image.empty() || HasWhitespaceOrControl(image)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "docker image must be non-empty without whitespace"));
    }

    if (spec.network_enabled && profile.require_network_isolation) {
        return std::unexpected(MakeSandboxError(
            SandboxError::CapabilityUnsatisfied,
            "network_enabled=true is denied while profile requires network isolation"));
    }

    const SandboxAvailability availability = ProbeAvailability();
    if (!availability.available) {
        return std::unexpected(
            MakeSandboxError(SandboxError::DriverUnavailable, availability.detail));
    }

    SandboxCommandPlan plan;
    plan.argv.push_back(config_.docker_binary);
    plan.argv.push_back("run");
    plan.argv.push_back("--rm");
    plan.argv.push_back("--init");
    plan.argv.push_back("--workdir");
    plan.argv.push_back(spec.cwd);

    const std::string memory_bytes = std::to_string(spec.memory_limit_bytes);
    plan.argv.push_back("--memory");
    plan.argv.push_back(memory_bytes);
    plan.argv.push_back("--memory-swap");
    plan.argv.push_back(memory_bytes);

    plan.argv.push_back("--cpus");
    plan.argv.push_back(FormatSandboxCpuLimit(spec.cpu_limit_cores));

    plan.argv.push_back("--pids-limit");
    plan.argv.push_back("256");

    if (profile.read_only_root) {
        plan.argv.push_back("--read-only");
    } else {
        plan.warnings.push_back("read_only_root is disabled; container rootfs is writable");
    }

    if (profile.no_new_privileges) {
        plan.argv.push_back("--security-opt");
        plan.argv.push_back("no-new-privileges");
    } else {
        plan.warnings.push_back("no_new_privileges is disabled");
    }

    if (profile.drop_all_caps) {
        plan.argv.push_back("--cap-drop");
        plan.argv.push_back("ALL");
    } else {
        plan.warnings.push_back("drop_all_caps is disabled; default container capabilities apply");
    }

    if (!spec.network_enabled) {
        plan.argv.push_back("--network");
        plan.argv.push_back("none");
    } else {
        plan.warnings.push_back("container network is enabled without egress filtering");
    }

    for (const SandboxMount& mount : spec.mounts) {
        plan.argv.push_back("-v");
        plan.argv.push_back(mount.host_path + ":" + mount.guest_path +
                            (mount.read_only ? ":ro" : ":rw"));
    }

    // Forward only explicitly listed env variable names via `-e KEY` while
    // placing the key/value pairs exclusively in `plan.env`. Callers invoke
    // `plan.argv` with `EnvMode::Replace`, preventing both cmdline secret
    // exposure and ambient parent environment leaks.
    plan.env.reserve(spec.env.size());
    for (const auto& [key, value] : spec.env) {
        plan.argv.push_back("-e");
        plan.argv.push_back(key);
        plan.env.emplace_back(key, value);
    }

    plan.argv.push_back(image);
    plan.argv.push_back(spec.executable);
    for (const std::string& arg : spec.args) {
        plan.argv.push_back(arg);
    }

    return plan;
}

}  // namespace lubancode::platform
