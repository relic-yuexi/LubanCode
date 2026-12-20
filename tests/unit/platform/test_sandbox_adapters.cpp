#include <doctest/doctest.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "platform/sandbox_adapter.hpp"
#include "platform/sandbox_boxed.hpp"
#include "platform/sandbox_nvx.hpp"

namespace {

using lubancode::platform::BoxedSandboxAdapter;
using lubancode::platform::BoxedSandboxConfig;
using lubancode::platform::FormatSandboxCpuLimit;
using lubancode::platform::NvxHostPlatform;
using lubancode::platform::NvxSandboxAdapter;
using lubancode::platform::NvxSandboxConfig;
using lubancode::platform::SandboxError;
using lubancode::platform::SandboxErrorCode;
using lubancode::platform::SandboxLaunchSpec;
using lubancode::platform::SandboxMount;
using lubancode::platform::SandboxProbeOutput;
using lubancode::platform::SandboxProfile;
using lubancode::platform::ValidateSandboxLaunchSpec;

bool HasArg(const std::vector<std::string>& argv, std::string_view token) {
    return std::find(argv.begin(), argv.end(), token) != argv.end();
}

std::optional<std::string> FlagValue(const std::vector<std::string>& argv, std::string_view flag) {
    for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] == flag) {
            return argv[i + 1];
        }
    }
    return std::nullopt;
}

bool HasFlagPair(const std::vector<std::string>& argv,
                 std::string_view flag,
                 std::string_view value) {
    for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
        if (argv[i] == flag && argv[i + 1] == value) {
            return true;
        }
    }
    return false;
}

SandboxLaunchSpec MakeValidSpec() {
    SandboxLaunchSpec spec;
    spec.executable = "/bin/echo";
    spec.args = {"hello", "world"};
    spec.cwd = "/workspace";
    spec.env = {{"APP_MODE", "test"}, {"LOG_LEVEL", "info"}};
    spec.mounts = {
        SandboxMount{.host_path = "/tmp/repo", .guest_path = "/workspace", .read_only = false},
        SandboxMount{.host_path = "/tmp/ref", .guest_path = "/ref", .read_only = true},
    };
    spec.network_enabled = false;
    spec.timeout_ms = 30'000;
    spec.memory_limit_bytes = 256ULL * 1024ULL * 1024ULL;
    spec.cpu_limit_cores = 1.5;
    return spec;
}

SandboxProbeOutput OkProbe(std::string version) {
    return SandboxProbeOutput{
        .launched = true,
        .exit_code = 0,
        .output = std::move(version),
        .error = {},
    };
}

}  // namespace

TEST_CASE("SandboxErrorCode returns stable strings") {
    CHECK(SandboxErrorCode(SandboxError::InvalidSpec) == "sandbox.invalid_spec");
    CHECK(SandboxErrorCode(SandboxError::UnsupportedPlatform) == "sandbox.unsupported_platform");
    CHECK(SandboxErrorCode(SandboxError::DriverUnavailable) == "sandbox.driver_unavailable");
    CHECK(SandboxErrorCode(SandboxError::CapabilityUnsatisfied) ==
          "sandbox.capability_unsatisfied");
    CHECK(SandboxErrorCode(SandboxError::InternalError) == "sandbox.internal_error");
}

TEST_CASE("FormatSandboxCpuLimit formats locale-independently") {
    CHECK(FormatSandboxCpuLimit(1.0) == "1");
    CHECK(FormatSandboxCpuLimit(0.5) == "0.5");
    CHECK(FormatSandboxCpuLimit(2.25) == "2.25");
    CHECK(FormatSandboxCpuLimit(0.1) == "0.1");
    CHECK(FormatSandboxCpuLimit(128.0) == "128");
    CHECK(FormatSandboxCpuLimit(1.250) == "1.25");
}

TEST_CASE("ValidateSandboxLaunchSpec accepts valid POSIX and Windows specs") {
    const SandboxLaunchSpec posix_spec = MakeValidSpec();
    CHECK(ValidateSandboxLaunchSpec(posix_spec).has_value());

    SandboxLaunchSpec win_spec = MakeValidSpec();
    win_spec.cwd = "C:\\work\\project";
    win_spec.mounts = {
        SandboxMount{.host_path = "C:\\work\\project", .guest_path = "/workspace", .read_only = false},
    };
    CHECK(ValidateSandboxLaunchSpec(win_spec).has_value());
}

TEST_CASE("ValidateSandboxLaunchSpec rejects invalid executable, args, cwd, and env") {
    SUBCASE("empty executable") {
        auto spec = MakeValidSpec();
        spec.executable.clear();
        auto res = ValidateSandboxLaunchSpec(spec);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    SUBCASE("control character in executable") {
        auto spec = MakeValidSpec();
        spec.executable = "/bin/sh\nwhoami";
        auto res = ValidateSandboxLaunchSpec(spec);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    SUBCASE("NUL in arg") {
        auto spec = MakeValidSpec();
        spec.args.push_back(std::string("a\0b", 3));
        auto res = ValidateSandboxLaunchSpec(spec);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    SUBCASE("relative cwd") {
        auto spec = MakeValidSpec();
        spec.cwd = "relative/dir";
        auto res = ValidateSandboxLaunchSpec(spec);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    SUBCASE("traversal in cwd") {
        auto spec = MakeValidSpec();
        spec.cwd = "/workspace/../etc";
        auto res = ValidateSandboxLaunchSpec(spec);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    SUBCASE("invalid env keys and duplicate key") {
        for (const char* bad_key : {"", "1BAD", "FOO=BAR", "FOO BAR"}) {
            auto spec = MakeValidSpec();
            spec.env = {{bad_key, "val"}};
            auto res = ValidateSandboxLaunchSpec(spec);
            REQUIRE(!res.has_value());
            CHECK(res.error().code == SandboxError::InvalidSpec);
        }

        auto dup_spec = MakeValidSpec();
        dup_spec.env = {{"FOO", "1"}, {"FOO", "2"}};
        auto res = ValidateSandboxLaunchSpec(dup_spec);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    SUBCASE("NUL in env value") {
        auto spec = MakeValidSpec();
        spec.env = {{"FOO", std::string("x\0y", 3)}};
        auto res = ValidateSandboxLaunchSpec(spec);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }
}

TEST_CASE("ValidateSandboxLaunchSpec enforces bounded resource limits") {
    SUBCASE("timeout bounds") {
        auto zero = MakeValidSpec();
        zero.timeout_ms = 0;
        CHECK(!ValidateSandboxLaunchSpec(zero).has_value());

        auto huge = MakeValidSpec();
        huge.timeout_ms = lubancode::platform::kMaxSandboxTimeoutMs + 1;
        CHECK(!ValidateSandboxLaunchSpec(huge).has_value());
    }

    SUBCASE("memory bounds") {
        auto too_small = MakeValidSpec();
        too_small.memory_limit_bytes = lubancode::platform::kMinSandboxMemoryBytes - 1;
        CHECK(!ValidateSandboxLaunchSpec(too_small).has_value());

        auto too_large = MakeValidSpec();
        too_large.memory_limit_bytes = lubancode::platform::kMaxSandboxMemoryBytes + 1;
        CHECK(!ValidateSandboxLaunchSpec(too_large).has_value());
    }

    SUBCASE("cpu bounds and non-finite") {
        for (double bad_cpu : {0.0, 0.05, 128.5, -1.0,
                               std::numeric_limits<double>::quiet_NaN(),
                               std::numeric_limits<double>::infinity()}) {
            auto spec = MakeValidSpec();
            spec.cpu_limit_cores = bad_cpu;
            CHECK(!ValidateSandboxLaunchSpec(spec).has_value());
        }
    }
}

TEST_CASE("ValidateSandboxLaunchSpec rejects dangerous and malformed mounts") {
    for (const char* bad_host : {"", "relative/path", "/tmp/../etc", "/", "C:\\", "C:/",
                                 "/var/run/docker.sock", "/run/docker.sock",
                                 "\\\\.\\pipe\\docker_engine", "/dev/null", "/proc", "/sys/fs",
                                 "/tmp/with:colon", "C:\\tmp\\extra:colon", "/tmp/a,b"}) {
        auto spec = MakeValidSpec();
        spec.mounts = {SandboxMount{.host_path = bad_host, .guest_path = "/workspace", .read_only = true}};
        auto res = ValidateSandboxLaunchSpec(spec);
        CAPTURE(bad_host);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    for (const char* bad_guest : {"", "workspace", "/", "/ws/../etc", "/ws:ro", "/ws,opt", "C:\\ws"}) {
        auto spec = MakeValidSpec();
        spec.mounts = {SandboxMount{.host_path = "/tmp/repo", .guest_path = bad_guest, .read_only = true}};
        auto res = ValidateSandboxLaunchSpec(spec);
        CAPTURE(bad_guest);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
    }

    auto dup_guest = MakeValidSpec();
    dup_guest.mounts = {
        SandboxMount{.host_path = "/tmp/a", .guest_path = "/workspace", .read_only = true},
        SandboxMount{.host_path = "/tmp/b", .guest_path = "/workspace/", .read_only = false},
    };
    auto res = ValidateSandboxLaunchSpec(dup_guest);
    REQUIRE(!res.has_value());
    CHECK(res.error().code == SandboxError::InvalidSpec);
}

TEST_CASE("BoxedSandboxAdapter probes availability via injected runner") {
    BoxedSandboxConfig cfg;
    cfg.docker_binary = "custom-docker";

    SUBCASE("available") {
        std::vector<std::string> seen_argv;
        BoxedSandboxAdapter adapter(cfg, [&](const std::vector<std::string>& argv, int) {
            seen_argv = argv;
            return OkProbe("27.1.1\n");
        });
        CHECK(adapter.id() == "boxed-docker");
        const auto caps = adapter.capabilities();
        CHECK(caps.fs_isolation);
        CHECK(caps.net_isolation);
        CHECK(caps.process_tree_kill);
        CHECK(caps.linux_guest);
        CHECK(caps.driver_name == "docker");
        CHECK(caps.unsupported_reason.empty());

        const auto avail = adapter.ProbeAvailability();
        CHECK(avail.available);
        CHECK(avail.status_code == "sandbox.ready");
        CHECK(avail.detail.find("27.1.1") != std::string::npos);
        REQUIRE(!seen_argv.empty());
        CHECK(seen_argv[0] == "custom-docker");
    }

    SUBCASE("missing binary") {
        BoxedSandboxAdapter adapter(cfg, [](const std::vector<std::string>&, int) {
            return SandboxProbeOutput{.launched = false, .exit_code = -1, .output = {}, .error = "not found"};
        });
        const auto avail = adapter.ProbeAvailability();
        CHECK(!avail.available);
        CHECK(avail.status_code == "sandbox.driver_unavailable");

        auto plan = adapter.PlanLaunch(MakeValidSpec());
        REQUIRE(!plan.has_value());
        CHECK(plan.error().code == SandboxError::DriverUnavailable);
    }

    SUBCASE("daemon not running") {
        BoxedSandboxAdapter adapter(cfg, [](const std::vector<std::string>&, int) {
            return SandboxProbeOutput{
                .launched = true,
                .exit_code = 1,
                .output = "Cannot connect to the Docker daemon\n",
                .error = {},
            };
        });
        const auto avail = adapter.ProbeAvailability();
        CHECK(!avail.available);
        CHECK(avail.status_code == "sandbox.driver_unavailable");
        CHECK(avail.detail.find("Cannot connect") != std::string::npos);
    }
}

TEST_CASE("BoxedSandboxAdapter builds hardened Docker command plan") {
    BoxedSandboxConfig cfg;
    cfg.default_image = "alpine:3.20";
    BoxedSandboxAdapter adapter(cfg, [](const std::vector<std::string>&, int) {
        return OkProbe("27.0.0");
    });

    auto spec = MakeValidSpec();
    spec.env = {{"EXPLICIT_TOKEN", "super-secret-value"}};
    auto plan_res = adapter.PlanLaunch(spec);
    REQUIRE(plan_res.has_value());
    const auto& plan = *plan_res;

    CHECK(plan.argv[0] == "docker");
    CHECK(plan.argv[1] == "run");
    CHECK(HasArg(plan.argv, "--rm"));
    CHECK(HasArg(plan.argv, "--init"));
    CHECK(HasArg(plan.argv, "--read-only"));
    CHECK(HasFlagPair(plan.argv, "--security-opt", "no-new-privileges"));
    CHECK(HasFlagPair(plan.argv, "--cap-drop", "ALL"));
    CHECK(HasFlagPair(plan.argv, "--network", "none"));
    CHECK(FlagValue(plan.argv, "--workdir") == "/workspace");
    CHECK(FlagValue(plan.argv, "--memory") == std::to_string(spec.memory_limit_bytes));
    CHECK(FlagValue(plan.argv, "--memory-swap") == std::to_string(spec.memory_limit_bytes));
    CHECK(FlagValue(plan.argv, "--cpus") == "1.5");
    CHECK(HasFlagPair(plan.argv, "-v", "/tmp/repo:/workspace:rw"));
    CHECK(HasFlagPair(plan.argv, "-v", "/tmp/ref:/ref:ro"));

    // Explicit env forwarding: key on argv, value solely in plan.env.
    CHECK(HasFlagPair(plan.argv, "-e", "EXPLICIT_TOKEN"));
    CHECK(!HasArg(plan.argv, "EXPLICIT_TOKEN=super-secret-value"));
    REQUIRE(plan.env.size() == 1);
    CHECK(plan.env[0].first == "EXPLICIT_TOKEN");
    CHECK(plan.env[0].second == "super-secret-value");

    // Trailing image + command + args.
    REQUIRE(plan.argv.size() >= 4);
    CHECK(plan.argv[plan.argv.size() - 4] == "alpine:3.20");
    CHECK(plan.argv[plan.argv.size() - 3] == "/bin/echo");
    CHECK(plan.argv[plan.argv.size() - 2] == "hello");
    CHECK(plan.argv[plan.argv.size() - 1] == "world");
    CHECK(plan.warnings.empty());
}

TEST_CASE("BoxedSandboxAdapter validates spec before probing and enforces network policy") {
    int probe_calls = 0;
    BoxedSandboxAdapter adapter({}, [&](const std::vector<std::string>&, int) {
        ++probe_calls;
        return OkProbe("27.0.0");
    });

    auto invalid = MakeValidSpec();
    invalid.cwd = "not-absolute";
    auto invalid_res = adapter.PlanLaunch(invalid);
    REQUIRE(!invalid_res.has_value());
    CHECK(invalid_res.error().code == SandboxError::InvalidSpec);
    CHECK(probe_calls == 0);

    auto net_spec = MakeValidSpec();
    net_spec.network_enabled = true;
    auto denied_res = adapter.PlanLaunch(net_spec);
    REQUIRE(!denied_res.has_value());
    CHECK(denied_res.error().code == SandboxError::CapabilityUnsatisfied);
    CHECK(probe_calls == 0);

    SandboxProfile relaxed;
    relaxed.image = "ubuntu:24.04";
    relaxed.read_only_root = false;
    relaxed.drop_all_caps = false;
    relaxed.no_new_privileges = false;
    relaxed.require_network_isolation = false;
    auto allowed_res = adapter.PlanLaunchWithProfile(net_spec, relaxed);
    REQUIRE(allowed_res.has_value());
    CHECK(!HasArg(allowed_res->argv, "--network"));
    CHECK(!HasArg(allowed_res->argv, "--read-only"));
    CHECK(!HasArg(allowed_res->argv, "--cap-drop"));
    CHECK(!HasArg(allowed_res->argv, "--security-opt"));
    CHECK(allowed_res->warnings.size() == 4);
    CHECK(probe_calls == 1);
}

#if !defined(__APPLE__)
TEST_CASE("NvxSandboxAdapter builds guest launch plan on Linux and Windows hosts") {
    NvxSandboxConfig cfg;
    cfg.nvx_binary = "nvx-cli";
    cfg.rootfs_image = "/images/guest.erofs";
    cfg.kernel_path = "/images/vmlinux";

    SUBCASE("Linux host uses kvm") {
        NvxSandboxAdapter adapter(
            cfg,
            [](const std::vector<std::string>&, int) { return OkProbe("0.2.0"); },
            NvxHostPlatform::Linux);
        CHECK(adapter.id() == "nvx");
        const auto caps = adapter.capabilities();
        CHECK(caps.fs_isolation);
        CHECK(caps.net_isolation);
        CHECK(caps.process_tree_kill);
        CHECK(caps.linux_guest);
        CHECK(caps.driver_name == "nvx");

        auto spec = MakeValidSpec();
        spec.memory_limit_bytes = 256ULL * 1024ULL * 1024ULL + 512ULL;  // triggers rounding warning
        auto plan_res = adapter.PlanLaunch(spec);
        REQUIRE(plan_res.has_value());
        const auto& plan = *plan_res;

        CHECK(plan.argv[0] == "nvx-cli");
        CHECK(plan.argv[1] == "run");
        CHECK(FlagValue(plan.argv, "--hypervisor") == "kvm");
        CHECK(FlagValue(plan.argv, "--guest-os") == "linux");
        CHECK(FlagValue(plan.argv, "--memory-mb") == "256");
        CHECK(FlagValue(plan.argv, "--cpus") == "1.5");
        CHECK(FlagValue(plan.argv, "--timeout-ms") == "30000");
        CHECK(FlagValue(plan.argv, "--cwd") == "/workspace");
        CHECK(FlagValue(plan.argv, "--rootfs") == "/images/guest.erofs");
        CHECK(FlagValue(plan.argv, "--kernel") == "/images/vmlinux");
        CHECK(HasArg(plan.argv, "--read-only-root"));
        CHECK(HasFlagPair(plan.argv, "--network", "none"));
        CHECK(HasFlagPair(plan.argv, "--mount", "/tmp/repo:/workspace:rw"));
        CHECK(HasFlagPair(plan.argv, "--mount", "/tmp/ref:/ref:ro"));
        CHECK(HasFlagPair(plan.argv, "--env", "APP_MODE"));
        CHECK(HasFlagPair(plan.argv, "--env", "LOG_LEVEL"));
        REQUIRE(plan.env.size() == 2);
        CHECK(plan.env[0].first == "APP_MODE");
        CHECK(plan.env[0].second == "test");
        REQUIRE(plan.argv.size() >= 4);
        CHECK(plan.argv[plan.argv.size() - 4] == "--");
        CHECK(plan.argv[plan.argv.size() - 3] == "/bin/echo");
        CHECK(!plan.warnings.empty());
    }

    SUBCASE("Windows host uses whp") {
        NvxSandboxAdapter adapter(
            cfg,
            [](const std::vector<std::string>&, int) { return OkProbe("0.2.0"); },
            NvxHostPlatform::Windows);
        auto spec = MakeValidSpec();
        spec.mounts = {
            SandboxMount{.host_path = "C:\\repo", .guest_path = "/workspace", .read_only = false},
        };
        auto plan_res = adapter.PlanLaunch(spec);
        REQUIRE(plan_res.has_value());
        CHECK(FlagValue(plan_res->argv, "--hypervisor") == "whp");
        CHECK(HasFlagPair(plan_res->argv, "--mount", "C:\\repo:/workspace:rw"));
    }

    SUBCASE("missing nvx binary returns DriverUnavailable") {
        NvxSandboxAdapter adapter(
            cfg,
            [](const std::vector<std::string>&, int) {
                return SandboxProbeOutput{.launched = false, .exit_code = -1, .output = {}, .error = "ENOENT"};
            },
            NvxHostPlatform::Linux);
        const auto avail = adapter.ProbeAvailability();
        CHECK(!avail.available);
        CHECK(avail.status_code == "sandbox.driver_unavailable");

        auto plan_res = adapter.PlanLaunch(MakeValidSpec());
        REQUIRE(!plan_res.has_value());
        CHECK(plan_res.error().code == SandboxError::DriverUnavailable);
    }

    SUBCASE("network enabled denied when isolation required") {
        NvxSandboxAdapter adapter(
            cfg,
            [](const std::vector<std::string>&, int) { return OkProbe("0.2.0"); },
            NvxHostPlatform::Linux);
        auto spec = MakeValidSpec();
        spec.network_enabled = true;
        auto plan_res = adapter.PlanLaunch(spec);
        REQUIRE(!plan_res.has_value());
        CHECK(plan_res.error().code == SandboxError::CapabilityUnsatisfied);
    }
}
#endif

TEST_CASE("NvxSandboxAdapter explicitly reports UnsupportedPlatform on macOS and other hosts") {
    for (const NvxHostPlatform unsupported : {NvxHostPlatform::MacOS, NvxHostPlatform::Other}) {
        int probe_calls = 0;
        NvxSandboxAdapter adapter(
            {},
            [&](const std::vector<std::string>&, int) {
                ++probe_calls;
                return OkProbe("0.2.0");
            },
            unsupported);

        const auto caps = adapter.capabilities();
        CHECK(!caps.fs_isolation);
        CHECK(!caps.net_isolation);
        CHECK(!caps.process_tree_kill);
        CHECK(!caps.linux_guest);
        CHECK(!caps.unsupported_reason.empty());

        const auto avail = adapter.ProbeAvailability();
        CHECK(!avail.available);
        CHECK(avail.status_code == "sandbox.unsupported_platform");

        auto plan_res = adapter.PlanLaunch(MakeValidSpec());
        REQUIRE(!plan_res.has_value());
        CHECK(plan_res.error().code == SandboxError::UnsupportedPlatform);
        CHECK(probe_calls == 0);
    }
}

#if defined(__APPLE__)
TEST_CASE("NvxSandboxAdapter native macOS host guard reports UnsupportedPlatform") {
    NvxSandboxAdapter adapter;
    const auto avail = adapter.ProbeAvailability();
    CHECK(!avail.available);
    CHECK(avail.status_code == "sandbox.unsupported_platform");

    auto plan_res = adapter.PlanLaunch(MakeValidSpec());
    REQUIRE(!plan_res.has_value());
    CHECK(plan_res.error().code == SandboxError::UnsupportedPlatform);
}
#endif
