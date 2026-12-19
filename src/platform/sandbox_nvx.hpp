#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "platform/sandbox_adapter.hpp"

namespace lubancode::platform {

enum class NvxHostPlatform {
    Windows,
    Linux,
    MacOS,
    Other,
};

constexpr NvxHostPlatform CurrentNvxHostPlatform() noexcept {
#if defined(__APPLE__)
    return NvxHostPlatform::MacOS;
#elif defined(_WIN32)
    return NvxHostPlatform::Windows;
#elif defined(__linux__)
    return NvxHostPlatform::Linux;
#else
    return NvxHostPlatform::Other;
#endif
}

struct NvxSandboxConfig {
    std::string nvx_binary = "nvx";
    std::string rootfs_image;
    std::string kernel_path;
    int probe_timeout_ms = 5000;
    SandboxProfile profile;
};

// Microsoft NVX Linux-guest hypervisor adapter (OpenVMM-based).
// Supported on Linux (KVM/MSHV) and Windows (WHP) hosts only; macOS hosts
// explicitly report SandboxError::UnsupportedPlatform.
class NvxSandboxAdapter final : public SandboxAdapter {
public:
    explicit NvxSandboxAdapter(NvxSandboxConfig config = {},
                               SandboxProbeRunner probe_runner = {},
                               NvxHostPlatform host_platform = CurrentNvxHostPlatform());

    std::string_view id() const noexcept override;
    SandboxCapabilities capabilities() const override;
    SandboxAvailability ProbeAvailability() const override;
    std::expected<SandboxCommandPlan, SandboxErrorInfo> PlanLaunch(
        const SandboxLaunchSpec& spec) const override;

private:
    NvxSandboxConfig config_;
    SandboxProbeRunner probe_runner_;
    NvxHostPlatform host_platform_;
};

}  // namespace lubancode::platform
