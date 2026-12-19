#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "platform/sandbox_executor.hpp"

namespace {

using lubancode::platform::CreateSandboxAdapter;
using lubancode::platform::ExecuteInSandbox;
using lubancode::platform::SandboxCommandPlan;
using lubancode::platform::SandboxDriverKind;
using lubancode::platform::SandboxDriverKindName;
using lubancode::platform::SandboxError;
using lubancode::platform::SandboxExecutionResult;
using lubancode::platform::SandboxLaunchSpec;
using lubancode::platform::SandboxMount;
using lubancode::platform::SandboxProbeOutput;
using lubancode::platform::SandboxRequirement;
using lubancode::platform::VerifySandboxIsolation;

SandboxLaunchSpec MakeValidSpec() {
    SandboxLaunchSpec spec;
    spec.executable = "/bin/echo";
    spec.args = {"hello"};
    spec.cwd = "/workspace";
    spec.env = {{"EXPLICIT_KEY", "explicit-value"}};
    spec.mounts = {
        SandboxMount{.host_path = "/tmp/repo", .guest_path = "/workspace", .read_only = false},
    };
    spec.network_enabled = false;
    spec.timeout_ms = 5'000;
    spec.memory_limit_bytes = 256ULL * 1024ULL * 1024ULL;
    spec.cpu_limit_cores = 1.0;
    return spec;
}

SandboxProbeOutput OkProbe(std::string text = "27.1.1\n") {
    return SandboxProbeOutput{
        .launched = true,
        .exit_code = 0,
        .output = std::move(text),
        .error = {},
    };
}

SandboxProbeOutput MissingProbe(std::string err = "not found") {
    return SandboxProbeOutput{
        .launched = false,
        .exit_code = -1,
        .output = {},
        .error = std::move(err),
    };
}

bool HasArg(const std::vector<std::string>& argv, std::string_view value) {
    return std::find(argv.begin(), argv.end(), value) != argv.end();
}

#if !defined(_WIN32)
class ScopedEnvVar {
public:
    ScopedEnvVar(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_value_ = old;
        }
        ::setenv(name, value, 1);
    }

    ~ScopedEnvVar() {
        if (had_old_) {
            ::setenv(name_.c_str(), old_value_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

private:
    std::string name_;
    bool had_old_ = false;
    std::string old_value_;
};
#endif

}  // namespace

TEST_CASE("SandboxDriverKindName returns stable identifiers") {
    CHECK(SandboxDriverKindName(SandboxDriverKind::HostPassthrough) == "host-passthrough");
    CHECK(SandboxDriverKindName(SandboxDriverKind::BoxedDocker) == "boxed-docker");
    CHECK(SandboxDriverKindName(SandboxDriverKind::NvxLinuxGuest) == "nvx");
}

TEST_CASE("CreateSandboxAdapter instantiates requested driver or nullptr for HostPassthrough") {
    auto none = CreateSandboxAdapter(SandboxDriverKind::HostPassthrough, {});
    CHECK(none == nullptr);

    auto boxed = CreateSandboxAdapter(
        SandboxDriverKind::BoxedDocker,
        {},
        [](const std::vector<std::string>&, int) { return OkProbe(); });
    REQUIRE(boxed != nullptr);
    CHECK(boxed->id() == "boxed-docker");

    auto nvx = CreateSandboxAdapter(
        SandboxDriverKind::NvxLinuxGuest,
        {},
        [](const std::vector<std::string>&, int) { return OkProbe("0.2.0"); });
    REQUIRE(nvx != nullptr);
    CHECK(nvx->id() == "nvx");
}

TEST_CASE("VerifySandboxIsolation fails closed on HostPassthrough when isolation is required") {
    SUBCASE("fs isolation required") {
        SandboxRequirement req;
        req.driver = SandboxDriverKind::HostPassthrough;
        req.require_fs_isolation = true;
        req.require_net_isolation = false;
        req.require_process_tree_kill = false;
        auto res = VerifySandboxIsolation(req);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::CapabilityUnsatisfied);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    }

    SUBCASE("net isolation required") {
        SandboxRequirement req;
        req.driver = SandboxDriverKind::HostPassthrough;
        req.require_fs_isolation = false;
        req.require_net_isolation = true;
        req.require_process_tree_kill = false;
        auto res = VerifySandboxIsolation(req);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::CapabilityUnsatisfied);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    }

    SUBCASE("process tree kill required") {
        SandboxRequirement req;
        req.driver = SandboxDriverKind::HostPassthrough;
        req.require_fs_isolation = false;
        req.require_net_isolation = false;
        req.require_process_tree_kill = true;
        auto res = VerifySandboxIsolation(req);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::CapabilityUnsatisfied);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    }

    SUBCASE("explicitly opting out of all isolation succeeds") {
        SandboxRequirement req;
        req.driver = SandboxDriverKind::HostPassthrough;
        req.require_fs_isolation = false;
        req.require_net_isolation = false;
        req.require_process_tree_kill = false;
        auto res = VerifySandboxIsolation(req);
        REQUIRE(res.has_value());
        CHECK_FALSE(res->fs_isolation);
        CHECK_FALSE(res->net_isolation);
        CHECK_FALSE(res->process_tree_kill);
        CHECK(res->driver_name == "host-passthrough");
    }
}

TEST_CASE("VerifySandboxIsolation checks BoxedDocker availability and profile degradation") {
    SandboxRequirement req;
    req.driver = SandboxDriverKind::BoxedDocker;

    SUBCASE("available") {
        auto res = VerifySandboxIsolation(
            req, [](const std::vector<std::string>&, int) { return OkProbe("27.1.1"); });
        REQUIRE(res.has_value());
        CHECK(res->fs_isolation);
        CHECK(res->net_isolation);
        CHECK(res->process_tree_kill);
        CHECK(res->driver_name == "docker");
    }

    SUBCASE("unavailable fails closed with isolation_unavailable") {
        auto res = VerifySandboxIsolation(
            req, [](const std::vector<std::string>&, int) { return MissingProbe("ENOENT"); });
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::DriverUnavailable);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    }

    SUBCASE("profile disabling required network isolation fails closed") {
        req.profile.require_network_isolation = false;
        auto res = VerifySandboxIsolation(
            req, [](const std::vector<std::string>&, int) { return OkProbe("27.1.1"); });
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::CapabilityUnsatisfied);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    }
}

TEST_CASE("ExecuteInSandbox never silently falls back to HostPassthrough") {
    int runner_calls = 0;
    auto mock_runner = [&](const SandboxCommandPlan&, std::uint64_t, const std::string&) {
        ++runner_calls;
        return SandboxExecutionResult{.exit_code = 0};
    };

    SandboxRequirement req;
    req.driver = SandboxDriverKind::BoxedDocker;
    auto res = ExecuteInSandbox(
        req,
        MakeValidSpec(),
        [](const std::vector<std::string>&, int) { return MissingProbe("daemon down"); },
        mock_runner);
    REQUIRE(!res.has_value());
    CHECK(res.error().code == SandboxError::DriverUnavailable);
    CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    CHECK(runner_calls == 0);
}

TEST_CASE("ExecuteInSandbox rejects invalid spec and policy violations before probing") {
    int probe_calls = 0;
    int runner_calls = 0;
    auto probe = [&](const std::vector<std::string>&, int) {
        ++probe_calls;
        return OkProbe();
    };
    auto runner = [&](const SandboxCommandPlan&, std::uint64_t, const std::string&) {
        ++runner_calls;
        return SandboxExecutionResult{.exit_code = 0};
    };

    SandboxRequirement req;
    req.driver = SandboxDriverKind::BoxedDocker;

    SUBCASE("invalid spec") {
        auto spec = MakeValidSpec();
        spec.cwd = "relative/path";
        auto res = ExecuteInSandbox(req, spec, probe, runner);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::InvalidSpec);
        CHECK(probe_calls == 0);
        CHECK(runner_calls == 0);
    }

    SUBCASE("network_enabled violates require_net_isolation") {
        auto spec = MakeValidSpec();
        spec.network_enabled = true;
        auto res = ExecuteInSandbox(req, spec, probe, runner);
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::CapabilityUnsatisfied);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
        CHECK(probe_calls == 0);
        CHECK(runner_calls == 0);
    }
}

TEST_CASE("ExecuteInSandbox plans BoxedDocker and NvxLinuxGuest commands and probes once") {
    SUBCASE("BoxedDocker") {
        int probe_calls = 0;
        SandboxCommandPlan seen_plan;
        std::string seen_cwd;
        std::uint64_t seen_timeout = 0;

        SandboxRequirement req;
        req.driver = SandboxDriverKind::BoxedDocker;
        req.profile.image = "alpine:3.20";

        auto spec = MakeValidSpec();
        spec.env = {{"API_TOKEN", "do-not-put-on-argv"}};
        auto res = ExecuteInSandbox(
            req,
            spec,
            [&](const std::vector<std::string>&, int) {
                ++probe_calls;
                return OkProbe("27.2.0");
            },
            [&](const SandboxCommandPlan& plan, std::uint64_t timeout_ms, const std::string& cwd) {
                seen_plan = plan;
                seen_timeout = timeout_ms;
                seen_cwd = cwd;
                return SandboxExecutionResult{
                    .exit_code = 0,
                    .timed_out = false,
                    .cancelled = false,
                    .stdout_text = "ok\n",
                    .stderr_text = {},
                    .driver_name = {},
                    .warnings = {},
                };
            });

        REQUIRE(res.has_value());
        CHECK(probe_calls == 1);
        CHECK(res->exit_code == 0);
        CHECK(res->stdout_text == "ok\n");
        CHECK(res->driver_name == "boxed-docker");
        CHECK(seen_timeout == spec.timeout_ms);
        CHECK(seen_cwd.empty());
        CHECK(HasArg(seen_plan.argv, "docker"));
        CHECK(HasArg(seen_plan.argv, "alpine:3.20"));
        CHECK(HasArg(seen_plan.argv, "API_TOKEN"));
        CHECK_FALSE(HasArg(seen_plan.argv, "API_TOKEN=do-not-put-on-argv"));
        REQUIRE(seen_plan.env.size() == 1);
        CHECK(seen_plan.env[0].first == "API_TOKEN");
        CHECK(seen_plan.env[0].second == "do-not-put-on-argv");
    }

#if !defined(__APPLE__)
    SUBCASE("NvxLinuxGuest available") {
        int probe_calls = 0;
        SandboxCommandPlan seen_plan;
        SandboxRequirement req;
        req.driver = SandboxDriverKind::NvxLinuxGuest;

        auto res = ExecuteInSandbox(
            req,
            MakeValidSpec(),
            [&](const std::vector<std::string>&, int) {
                ++probe_calls;
                return OkProbe("0.2.0");
            },
            [&](const SandboxCommandPlan& plan, std::uint64_t, const std::string& cwd) {
                seen_plan = plan;
                CHECK(cwd.empty());
                return SandboxExecutionResult{.exit_code = 7};
            });

        REQUIRE(res.has_value());
        CHECK(probe_calls == 1);
        CHECK(res->exit_code == 7);
        CHECK(res->driver_name == "nvx");
        CHECK(HasArg(seen_plan.argv, "nvx"));
        CHECK(HasArg(seen_plan.argv, "--guest-os"));
        CHECK(HasArg(seen_plan.argv, "linux"));
    }

    SUBCASE("NvxLinuxGuest unavailable fails closed") {
        SandboxRequirement req;
        req.driver = SandboxDriverKind::NvxLinuxGuest;
        auto res = VerifySandboxIsolation(
            req, [](const std::vector<std::string>&, int) { return MissingProbe("no nvx"); });
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::DriverUnavailable);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    }
#else
    SUBCASE("NvxLinuxGuest unsupported on macOS fails closed") {
        SandboxRequirement req;
        req.driver = SandboxDriverKind::NvxLinuxGuest;
        auto res = VerifySandboxIsolation(
            req, [](const std::vector<std::string>&, int) { return OkProbe("0.2.0"); });
        REQUIRE(!res.has_value());
        CHECK(res.error().code == SandboxError::UnsupportedPlatform);
        CHECK(res.error().message.find("isolation_unavailable") != std::string::npos);
    }
#endif
}

#if !defined(_WIN32)
TEST_CASE("ExecuteInSandbox default runner enforces EnvMode::Replace, exit codes, and timeout") {
    SandboxRequirement req;
    req.driver = SandboxDriverKind::HostPassthrough;
    req.require_fs_isolation = false;
    req.require_net_isolation = false;
    req.require_process_tree_kill = false;

    SUBCASE("EnvMode::Replace strips ambient parent secrets") {
        ScopedEnvVar parent_secret("LUBANCODE_SANDBOX_TEST_SECRET", "super-secret-ambient-999");

        SandboxLaunchSpec spec;
        spec.executable = "/bin/sh";
        spec.args = {"-c", "/usr/bin/env"};
        spec.cwd = "/tmp";
        spec.env = {{"ALLOWED_TEST_VAR", "visible-value"}};
        spec.timeout_ms = 5'000;
        spec.memory_limit_bytes = 256ULL * 1024ULL * 1024ULL;
        spec.cpu_limit_cores = 1.0;

        auto res = ExecuteInSandbox(req, spec);
        REQUIRE(res.has_value());
        CHECK_FALSE(res->timed_out);
        CHECK(res->exit_code == 0);
        CHECK(res->driver_name == "host-passthrough");
        CHECK(res->stdout_text.find("ALLOWED_TEST_VAR=visible-value") != std::string::npos);
        CHECK(res->stdout_text.find("LUBANCODE_SANDBOX_TEST_SECRET") == std::string::npos);
        CHECK(res->stdout_text.find("super-secret-ambient-999") == std::string::npos);
        CHECK_FALSE(res->warnings.empty());
    }

    SUBCASE("propagates exit code and separates stdout and stderr") {
        SandboxLaunchSpec spec;
        spec.executable = "/bin/sh";
        spec.args = {"-c", "echo out_line; echo err_line >&2; exit 42"};
        spec.cwd = "/tmp";
        spec.timeout_ms = 5'000;
        spec.memory_limit_bytes = 256ULL * 1024ULL * 1024ULL;
        spec.cpu_limit_cores = 1.0;

        auto res = ExecuteInSandbox(req, spec);
        REQUIRE(res.has_value());
        CHECK_FALSE(res->timed_out);
        CHECK(res->exit_code == 42);
        CHECK(res->stdout_text.find("out_line") != std::string::npos);
        CHECK(res->stdout_text.find("err_line") == std::string::npos);
        CHECK(res->stderr_text.find("err_line") != std::string::npos);
    }

    SUBCASE("kills process tree on timeout") {
        SandboxLaunchSpec spec;
        spec.executable = "/bin/sh";
        spec.args = {"-c", "sleep 10"};
        spec.cwd = "/tmp";
        spec.timeout_ms = 150;
        spec.memory_limit_bytes = 256ULL * 1024ULL * 1024ULL;
        spec.cpu_limit_cores = 1.0;

        const auto start = std::chrono::steady_clock::now();
        auto res = ExecuteInSandbox(req, spec);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
        REQUIRE(res.has_value());
        CHECK(res->timed_out);
        CHECK(res->exit_code == -1);
        CHECK(elapsed_ms < 5000);
    }
}
#endif
