#include "platform/sandbox_nvx.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace lubancode::platform {
namespace {

constexpr std::uint64_t kBytesPerMiB = 1024ULL * 1024ULL;

bool IsSupportedNvxHost(NvxHostPlatform platform) noexcept {
#if defined(__APPLE__)
    (void)platform;
    return false;
#else
    return platform == NvxHostPlatform::Windows || platform == NvxHostPlatform::Linux;
#endif
}

std::string_view HypervisorName(NvxHostPlatform platform) noexcept {
    switch (platform) {
        case NvxHostPlatform::Windows:
            return "whp";
        case NvxHostPlatform::Linux:
            return "kvm";
        case NvxHostPlatform::MacOS:
        case NvxHostPlatform::Other:
            return {};
    }
    return {};
}

std::string UnsupportedHostMessage(NvxHostPlatform platform) {
#if defined(__APPLE__)
    (void)platform;
    return "Microsoft NVX requires Linux (KVM/MSHV) or Windows (WHP); macOS hosts are unsupported";
#else
    if (platform == NvxHostPlatform::MacOS) {
        return "Microsoft NVX requires Linux (KVM/MSHV) or Windows (WHP); "
               "macOS hosts are unsupported";
    }
    return "Microsoft NVX is supported only on Linux and Windows hosts";
#endif
}

}  // namespace

NvxSandboxAdapter::NvxSandboxAdapter(NvxSandboxConfig config,
                                     SandboxProbeRunner probe_runner,
                                     NvxHostPlatform host_platform)
    : config_(std::move(config)),
      probe_runner_(std::move(probe_runner)),
      host_platform_(host_platform) {
    if (!probe_runner_) {
        probe_runner_ = RunSandboxProbeProcess;
    }
}

std::string_view NvxSandboxAdapter::id() const noexcept {
    return "nvx";
}

SandboxCapabilities NvxSandboxAdapter::capabilities() const {
    if (!IsSupportedNvxHost(host_platform_)) {
        return SandboxCapabilities{
            .fs_isolation = false,
            .net_isolation = false,
            .process_tree_kill = false,
            .linux_guest = false,
            .driver_name = "nvx",
            .unsupported_reason = UnsupportedHostMessage(host_platform_),
        };
    }
    return SandboxCapabilities{
        .fs_isolation = true,
        .net_isolation = true,
        .process_tree_kill = true,
        .linux_guest = true,
        .driver_name = "nvx",
        .unsupported_reason = {},
    };
}

SandboxAvailability NvxSandboxAdapter::ProbeAvailability() const {
    if (!IsSupportedNvxHost(host_platform_)) {
        return SandboxAvailability{
            .available = false,
            .status_code = std::string(SandboxErrorCode(SandboxError::UnsupportedPlatform)),
            .detail = UnsupportedHostMessage(host_platform_),
        };
    }

    if (config_.nvx_binary.empty() || ContainsSandboxControlOrNul(config_.nvx_binary)) {
        return SandboxAvailability{
            .available = false,
            .status_code = std::string(SandboxErrorCode(SandboxError::DriverUnavailable)),
            .detail = "nvx binary path is empty or contains invalid characters",
        };
    }

    const std::vector<std::string> probe_argv = {config_.nvx_binary, "--version"};
    const SandboxProbeOutput probe = probe_runner_(probe_argv, config_.probe_timeout_ms);
    if (!probe.launched) {
        const std::string err = TrimSandboxText(probe.error);
        return SandboxAvailability{
            .available = false,
            .status_code = std::string(SandboxErrorCode(SandboxError::DriverUnavailable)),
            .detail = err.empty() ? "nvx binary not found or failed to launch: " +
                                        config_.nvx_binary
                                  : "nvx unavailable (" + config_.nvx_binary + "): " + err,
        };
    }
    if (probe.exit_code != 0) {
        const std::string detail =
            TrimSandboxText(probe.error.empty() ? probe.output : probe.error);
        return SandboxAvailability{
            .available = false,
            .status_code = std::string(SandboxErrorCode(SandboxError::DriverUnavailable)),
            .detail = detail.empty()
                          ? "nvx probe exited with code " + std::to_string(probe.exit_code)
                          : "nvx hypervisor unavailable (exit " +
                                std::to_string(probe.exit_code) + "): " + detail,
        };
    }

    const std::string version = TrimSandboxText(probe.output);
    const std::string hypervisor(HypervisorName(host_platform_));
    return SandboxAvailability{
        .available = true,
        .status_code = "sandbox.ready",
        .detail = version.empty()
                      ? "nvx available (hypervisor: " + hypervisor + ")"
                      : "nvx " + version + " (hypervisor: " + hypervisor + ")",
    };
}

std::expected<SandboxCommandPlan, SandboxErrorInfo> NvxSandboxAdapter::PlanLaunch(
    const SandboxLaunchSpec& spec) const {
    if (!IsSupportedNvxHost(host_platform_)) {
        return std::unexpected(
            MakeSandboxError(SandboxError::UnsupportedPlatform,
                             UnsupportedHostMessage(host_platform_)));
    }

    auto valid = ValidateSandboxLaunchSpec(spec);
    if (!valid) {
        return std::unexpected(std::move(valid.error()));
    }

    if (!config_.rootfs_image.empty() && ContainsSandboxControlOrNul(config_.rootfs_image)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "nvx rootfs_image contains invalid characters"));
    }
    if (!config_.kernel_path.empty() && ContainsSandboxControlOrNul(config_.kernel_path)) {
        return std::unexpected(MakeSandboxError(
            SandboxError::InvalidSpec, "nvx kernel_path contains invalid characters"));
    }

    if (spec.network_enabled && config_.profile.require_network_isolation) {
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
    plan.argv.push_back(config_.nvx_binary);
    plan.argv.push_back("run");
    plan.argv.push_back("--hypervisor");
    plan.argv.push_back(std::string(HypervisorName(host_platform_)));
    plan.argv.push_back("--guest-os");
    plan.argv.push_back("linux");

    const std::uint64_t memory_mib = spec.memory_limit_bytes / kBytesPerMiB;
    if (spec.memory_limit_bytes % kBytesPerMiB != 0) {
        plan.warnings.push_back(
            "memory_limit_bytes rounded down to nearest MiB boundary for nvx guest");
    }
    plan.argv.push_back("--memory-mb");
    plan.argv.push_back(std::to_string(memory_mib));

    plan.argv.push_back("--cpus");
    plan.argv.push_back(FormatSandboxCpuLimit(spec.cpu_limit_cores));

    plan.argv.push_back("--timeout-ms");
    plan.argv.push_back(std::to_string(spec.timeout_ms));

    plan.argv.push_back("--cwd");
    plan.argv.push_back(spec.cwd);

    if (!config_.rootfs_image.empty()) {
        plan.argv.push_back("--rootfs");
        plan.argv.push_back(config_.rootfs_image);
    }
    if (!config_.kernel_path.empty()) {
        plan.argv.push_back("--kernel");
        plan.argv.push_back(config_.kernel_path);
    }

    if (config_.profile.read_only_root) {
        plan.argv.push_back("--read-only-root");
    } else {
        plan.warnings.push_back("read_only_root is disabled; guest rootfs is writable");
    }

    if (!spec.network_enabled) {
        plan.argv.push_back("--network");
        plan.argv.push_back("none");
    } else {
        plan.warnings.push_back("guest network is enabled without egress filtering");
    }

    for (const SandboxMount& mount : spec.mounts) {
        plan.argv.push_back("--mount");
        plan.argv.push_back(mount.host_path + ":" + mount.guest_path +
                            (mount.read_only ? ":ro" : ":rw"));
    }

    // Forward only explicit env names via `--env KEY` and keep values solely in
    // `plan.env` for launching under EnvMode::Replace (no ambient env leak).
    plan.env.reserve(spec.env.size());
    for (const auto& [key, value] : spec.env) {
        plan.argv.push_back("--env");
        plan.argv.push_back(key);
        plan.env.emplace_back(key, value);
    }

    plan.argv.push_back("--");
    plan.argv.push_back(spec.executable);
    for (const std::string& arg : spec.args) {
        plan.argv.push_back(arg);
    }

    return plan;
}

}  // namespace lubancode::platform
