// Studio / CLI 更新检查与 CLI 一键更新 RPC 门面(assistant/studio 模式)。
// 复用 config::update_checker 的纯函数与 app::launcher 的安装布局识别;
// 不碰 std::cin/cout/cerr/clog,不 include cli/*。
#pragma once

#include <atomic>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/process.hpp"

namespace lubancode::app_server {
class Dispatcher;
}

namespace lubancode::app {

class AssistantUpdateFace {
public:
    using ReleasesFetcherFn =
        std::function<std::expected<std::string, std::string>(int connect_ms, int timeout_secs)>;
    using CliRunnerFn =
        std::function<platform::ProcessResult(const std::vector<std::string>& argv, int timeout_ms)>;
    using ExecutablePathFn = std::function<std::optional<std::filesystem::path>()>;

    struct Options {
        ReleasesFetcherFn releases_fetcher;
        CliRunnerFn cli_runner;
        ExecutablePathFn executable_path;
        std::string current_cli_version;
    };

    explicit AssistantUpdateFace(Options options = Options{});

    // update/check: 同时检查 CLI 与 Studio 最新 Release(含更新说明与当前平台资产)。
    nlohmann::json HandleUpdateCheck(const nlohmann::json& params, int& err_code,
                                     std::string& err_msg);

    // update/cli/apply: 若当前引擎处于受管安装布局(带 updater/updater.py),
    // 委托 `<exe> update [--prerelease] [--dry-run]` 执行受保护的事务更新。
    nlohmann::json HandleCliUpdateApply(const nlohmann::json& params, int& err_code,
                                        std::string& err_msg);

private:
    struct LayoutProbe {
        std::optional<std::filesystem::path> exe_path;
        std::string install_layout = "standalone";  // versioned | flat | root_launcher | standalone
        std::filesystem::path install_root;
        bool can_self_update = false;
        std::string reason;
    };

    LayoutProbe ProbeLayout() const;

    Options options_;
    std::atomic<bool> update_in_progress_{false};
};

// 返回 update/* RPC 方法名列表(供 initialize capabilities 声明)。
const std::vector<const char*>& AssistantUpdateMethodNames();

// 注册 update/check 与 update/cli/apply 到 Dispatcher。
void RegisterAssistantUpdateMethods(app_server::Dispatcher& dispatcher,
                                    const std::shared_ptr<AssistantUpdateFace>& face);

}  // namespace lubancode::app
