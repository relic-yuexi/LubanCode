#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "platform/sandbox_adapter.hpp"

namespace lubancode::platform {

struct BoxedSandboxConfig {
    std::string docker_binary = "docker";
    std::string default_image = "ubuntu:24.04";
    int probe_timeout_ms = 5000;
    SandboxProfile profile;
};

// Boxed Docker-driver sandbox adapter.
// Builds hardened `docker run` command plans with bind mounts, network
// isolation, explicit environment forwarding, and resource limits.
class BoxedSandboxAdapter final : public SandboxAdapter {
public:
    explicit BoxedSandboxAdapter(BoxedSandboxConfig config = {},
                                 SandboxProbeRunner probe_runner = {});

    std::string_view id() const noexcept override;
    SandboxCapabilities capabilities() const override;
    SandboxAvailability ProbeAvailability() const override;
    std::expected<SandboxCommandPlan, SandboxErrorInfo> PlanLaunch(
        const SandboxLaunchSpec& spec) const override;

    // Builds a launch plan using an explicit profile override instead of config_.profile.
    std::expected<SandboxCommandPlan, SandboxErrorInfo> PlanLaunchWithProfile(
        const SandboxLaunchSpec& spec, const SandboxProfile& profile) const;

private:
    BoxedSandboxConfig config_;
    SandboxProbeRunner probe_runner_;
};

}  // namespace lubancode::platform
