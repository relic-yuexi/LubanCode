#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "platform/sandbox_adapter.hpp"

namespace lubancode::platform {

// Supported sandbox execution drivers.
// HostPassthrough disables isolation and is rejected whenever any isolation
// requirement flag is set.
enum class SandboxDriverKind {
    HostPassthrough,
    BoxedDocker,
    NvxLinuxGuest,
};

// Returns a stable machine-readable driver identifier.
std::string_view SandboxDriverKindName(SandboxDriverKind kind) noexcept;

// Isolation requirements enforced fail-closed before launching a command.
struct SandboxRequirement {
    SandboxDriverKind driver = SandboxDriverKind::BoxedDocker;
    bool require_fs_isolation = true;
    bool require_net_isolation = true;
    bool require_process_tree_kill = true;
    SandboxProfile profile;
};

struct SandboxExecutionResult {
    int exit_code = -1;
    bool timed_out = false;
    bool cancelled = false;
    std::string stdout_text;
    std::string stderr_text;
    std::string driver_name;
    std::vector<std::string> warnings;
};

// Injectable process runner enabling deterministic unit tests without spawning
// Docker, NVX, or host commands. Implementations MUST honor EnvMode::Replace
// semantics using only `plan.env` so ambient parent secrets never leak.
// `cwd` is the host working directory (empty for container/VM drivers whose
// guest cwd is encoded in `plan.argv`; `spec.cwd` for HostPassthrough).
using SandboxProcessRunner = std::function<SandboxExecutionResult(
    const SandboxCommandPlan& plan, std::uint64_t timeout_ms, const std::string& cwd)>;

// Constructs the concrete sandbox adapter for `driver`, or nullptr for
// HostPassthrough (which has no isolation adapter).
std::unique_ptr<SandboxAdapter> CreateSandboxAdapter(
    SandboxDriverKind driver,
    SandboxProfile profile,
    SandboxProbeRunner probe_runner = RunSandboxProbeProcess);

// Fail-closed isolation verification:
// - HostPassthrough with any required isolation flag rejects with
//   CapabilityUnsatisfied and message containing "isolation_unavailable".
// - BoxedDocker / NvxLinuxGuest probe availability, verify host platform
//   support, and confirm all requested hard capabilities without ever falling
//   back to HostPassthrough.
std::expected<SandboxCapabilities, SandboxErrorInfo> VerifySandboxIsolation(
    const SandboxRequirement& req,
    SandboxProbeRunner probe_runner = RunSandboxProbeProcess);

// Validates `spec`, verifies isolation fail-closed, builds the backend command
// plan, and executes it under EnvMode::Replace with bounded timeout and
// process-tree cleanup on timeout/failure.
std::expected<SandboxExecutionResult, SandboxErrorInfo> ExecuteInSandbox(
    const SandboxRequirement& req,
    const SandboxLaunchSpec& spec,
    SandboxProbeRunner probe_runner = RunSandboxProbeProcess,
    SandboxProcessRunner process_runner = {});

}  // namespace lubancode::platform
