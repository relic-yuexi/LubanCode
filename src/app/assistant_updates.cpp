#include "app/assistant_updates.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "app/launcher.hpp"
#include "app/version.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "config/config.hpp"
#include "config/update_checker.hpp"
#include "platform/paths.hpp"

namespace lubancode::app {
namespace {

constexpr int kCliUpdateTimeoutMs = 180000;
constexpr std::size_t kMaxCommandOutputBytes = 16 * 1024;

std::int64_t NowEpochMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string DefaultPlatformSlug() {
#ifdef _WIN32
    return "windows-x64";
#elif defined(__APPLE__)
#if defined(__x86_64__)
    return "macos-x64";
#else
    return "macos-arm64";
#endif
#else
    return "linux-x64";
#endif
}

std::string TruncateUtf8Safe(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) return std::string(text);
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(text.substr(0, cut)) + "\n...(输出已截断)";
}

std::string ReadStringOr(const nlohmann::json& obj, const char* key,
                         const std::string& fallback = "") {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

bool ReadBoolOr(const nlohmann::json& obj, const char* key, bool fallback) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

std::string LayoutName(launcher::Layout layout) {
    switch (layout) {
        case launcher::Layout::VersionedEntry:
            return "versioned";
        case launcher::Layout::FlatInstall:
            return "flat";
        case launcher::Layout::RootLauncher:
            return "root_launcher";
        case launcher::Layout::Standalone:
            return "standalone";
    }
    return "standalone";
}

nlohmann::json AssetToJson(const config::ReleaseAssetInfo& asset) {
    return nlohmann::json{
        {"name", asset.name},
        {"id", asset.id},
        {"size", asset.size},
        {"digest", asset.digest},
        {"downloadUrl", asset.download_url},
    };
}

}  // namespace

AssistantUpdateFace::AssistantUpdateFace(Options options) : options_(std::move(options)) {
    if (!options_.releases_fetcher) {
        options_.releases_fetcher = [](int connect_ms, int timeout_secs) {
            return config::FetchAllReleasesListJson(connect_ms, timeout_secs);
        };
    }
    if (!options_.cli_runner) {
        options_.cli_runner = [](const std::vector<std::string>& argv, int timeout_ms) {
            return platform::RunProcess(argv, timeout_ms);
        };
    }
    if (!options_.executable_path) {
        options_.executable_path = []() { return platform::ExecutablePath(); };
    }
    if (options_.current_cli_version.empty()) {
        options_.current_cli_version = std::string(app::kVersion);
    }
}

AssistantUpdateFace::LayoutProbe AssistantUpdateFace::ProbeLayout() const {
    LayoutProbe probe;
    probe.exe_path = options_.executable_path ? options_.executable_path() : std::nullopt;
    if (!probe.exe_path.has_value() || probe.exe_path->empty()) {
        probe.reason = "无法定位当前引擎可执行文件";
        return probe;
    }
    const launcher::LayoutInfo info = launcher::ClassifyExecutionLayout(*probe.exe_path);
    probe.install_layout = LayoutName(info.layout);
    probe.install_root = info.install_root;
    if (info.install_root.empty()) {
        probe.can_self_update = false;
        probe.reason = "当前为随包内置或便携版引擎，请更新桌面端或对系统 CLI 执行 lubancode update";
        return probe;
    }
    std::error_code ec;
    const std::filesystem::path updater_script = info.install_root / "updater" / "updater.py";
    if (!std::filesystem::is_regular_file(updater_script, ec) || ec) {
        probe.can_self_update = false;
        probe.reason = "当前安装缺少 updater/updater.py（请用官方安装脚本重装一次或升级 Studio）";
        return probe;
    }
    probe.can_self_update = true;
    return probe;
}

nlohmann::json AssistantUpdateFace::HandleUpdateCheck(const nlohmann::json& params, int& err_code,
                                                      std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object() && !params.is_null()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "update/check: params must be an object";
        return nlohmann::json();
    }
    const nlohmann::json obj = params.is_object() ? params : nlohmann::json::object();
    const std::string studio_version = ReadStringOr(obj, "studioVersion");
    std::string platform = ReadStringOr(obj, "platform");
    if (platform.empty()) {
        platform = DefaultPlatformSlug();
    }
    const bool default_pre =
        options_.current_cli_version.find('-') != std::string::npos ||
        studio_version.rfind("0.", 0) == 0;
    const bool include_prerelease = ReadBoolOr(obj, "includePrerelease", default_pre);

    const auto raw_list = options_.releases_fetcher(config::kDefaultConnectTimeoutMs,
                                                    config::kDefaultRequestTimeoutSecs);
    if (!raw_list.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = raw_list.error();
        return nlohmann::json();
    }
    const auto selected = config::SelectLatestReleasesFromList(*raw_list, include_prerelease);
    if (!selected.has_value()) {
        err_code = app_server::kErrInternalError;
        err_msg = selected.error();
        return nlohmann::json();
    }

    const LayoutProbe layout = ProbeLayout();
    const std::string cli_platform =
        platform == "android-arm64" ? DefaultPlatformSlug() : platform;

    nlohmann::json cli_json{
        {"currentVersion", options_.current_cli_version},
        {"latestVersion", ""},
        {"tagName", ""},
        {"title", ""},
        {"notes", ""},
        {"publishedAt", ""},
        {"releaseUrl", ""},
        {"prerelease", false},
        {"updateAvailable", false},
        {"platform", cli_platform},
        {"asset", nullptr},
        {"installLayout", layout.install_layout},
        {"canSelfUpdate", layout.can_self_update},
        {"selfUpdateReason", layout.reason},
        {"executablePath",
         layout.exe_path.has_value() ? platform::PathToUtf8(*layout.exe_path) : std::string()},
    };

    if (selected->cli.has_value()) {
        const auto& rel = *selected->cli;
        cli_json["latestVersion"] = rel.version;
        cli_json["tagName"] = rel.tag_name;
        cli_json["title"] = rel.name.empty() ? rel.tag_name : rel.name;
        cli_json["notes"] = rel.body;
        cli_json["publishedAt"] = rel.published_at;
        cli_json["releaseUrl"] = rel.html_url;
        cli_json["prerelease"] = rel.prerelease;
        const auto cmp =
            config::CompareSemanticVersions(rel.version, options_.current_cli_version);
        if (cmp.has_value()) {
            cli_json["updateAvailable"] = (*cmp > 0);
        }
        const auto asset = config::PickAssetForPlatform(rel, cli_platform);
        if (asset.has_value()) {
            cli_json["asset"] = AssetToJson(*asset);
        }
    }

    nlohmann::json studio_json{
        {"currentVersion", studio_version},
        {"latestVersion", ""},
        {"tagName", ""},
        {"title", ""},
        {"notes", ""},
        {"publishedAt", ""},
        {"releaseUrl", ""},
        {"prerelease", false},
        {"updateAvailable", false},
        {"platform", platform},
        {"recommendedAsset", nullptr},
        {"assets", nlohmann::json::array()},
    };

    if (selected->studio.has_value()) {
        const auto& rel = *selected->studio;
        studio_json["latestVersion"] = rel.version;
        studio_json["tagName"] = rel.tag_name;
        studio_json["title"] = rel.name.empty() ? rel.tag_name : rel.name;
        studio_json["notes"] = rel.body;
        studio_json["publishedAt"] = rel.published_at;
        studio_json["releaseUrl"] = rel.html_url;
        studio_json["prerelease"] = rel.prerelease;
        if (!studio_version.empty()) {
            const auto cmp = config::CompareSemanticVersions(rel.version, studio_version);
            if (cmp.has_value()) {
                studio_json["updateAvailable"] = (*cmp > 0);
            }
        }
        if (const auto rec = config::PickStudioAssetForPlatform(rel, platform); rec.has_value()) {
            studio_json["recommendedAsset"] = AssetToJson(*rec);
        }
        for (const auto& a : rel.assets) {
            if (a.name.size() >= 7 && a.name.substr(a.name.size() - 7) == ".sha256") continue;
            studio_json["assets"].push_back(AssetToJson(a));
        }
    }

    return nlohmann::json{
        {"checkedAtMs", NowEpochMs()},
        {"includePrerelease", include_prerelease},
        {"cli", std::move(cli_json)},
        {"studio", std::move(studio_json)},
    };
}

nlohmann::json AssistantUpdateFace::HandleCliUpdateApply(const nlohmann::json& params,
                                                         int& err_code, std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object() && !params.is_null()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "update/cli/apply: params must be an object";
        return nlohmann::json();
    }
    const nlohmann::json obj = params.is_object() ? params : nlohmann::json::object();
    const bool prerelease = ReadBoolOr(obj, "prerelease",
                                       options_.current_cli_version.find('-') != std::string::npos);
    const bool dry_run = ReadBoolOr(obj, "dryRun", false);

    const LayoutProbe layout = ProbeLayout();
    if (!layout.can_self_update || !layout.exe_path.has_value()) {
        return nlohmann::json{
            {"ok", false},
            {"canSelfUpdate", false},
            {"installLayout", layout.install_layout},
            {"exitCode", 1},
            {"timedOut", false},
            {"output", ""},
            {"restartRecommended", false},
            {"message", layout.reason},
        };
    }

    bool expected = false;
    if (!update_in_progress_.compare_exchange_strong(expected, true)) {
        err_code = app_server::kErrInternalError;
        err_msg = "另一个 CLI 更新任务正在进行中，请稍候";
        return nlohmann::json();
    }
    struct Guard {
        std::atomic<bool>& flag;
        ~Guard() { flag.store(false); }
    } guard{update_in_progress_};

    std::vector<std::string> argv;
    argv.push_back(platform::PathToUtf8(*layout.exe_path));
    argv.push_back("update");
    if (dry_run) {
        argv.push_back("--dry-run");
    }
    if (prerelease) {
        argv.push_back("--prerelease");
    }

    const platform::ProcessResult res = options_.cli_runner(argv, kCliUpdateTimeoutMs);
    const bool ok = !res.spawn_failed && !res.timed_out && res.exit_code == 0;
    std::string message;
    if (res.spawn_failed) {
        message = "启动 lubancode update 失败: " + res.spawn_error;
    } else if (res.timed_out) {
        message = "CLI 更新超时（超过 180 秒）";
    } else if (ok) {
        message = dry_run ? "更新预演已完成" : "CLI 更新已完成，建议重启本地服务以切换至新版";
    } else {
        message = "CLI 更新失败（退出码 " + std::to_string(res.exit_code) + "）";
    }

    return nlohmann::json{
        {"ok", ok},
        {"canSelfUpdate", true},
        {"installLayout", layout.install_layout},
        {"exitCode", res.exit_code},
        {"timedOut", res.timed_out},
        {"output", TruncateUtf8Safe(res.output, kMaxCommandOutputBytes)},
        {"restartRecommended", (!dry_run && ok)},
        {"message", message},
    };
}

const std::vector<const char*>& AssistantUpdateMethodNames() {
    static const std::vector<const char*> kMethods = {
        "update/check",
        "update/cli/apply",
    };
    return kMethods;
}

void RegisterAssistantUpdateMethods(app_server::Dispatcher& dispatcher,
                                    const std::shared_ptr<AssistantUpdateFace>& face) {
    if (face == nullptr) return;
    auto bind_method = [face](nlohmann::json (AssistantUpdateFace::*fn)(const nlohmann::json&,
                                                                        int&, std::string&)) {
        return [face, fn](const app_server::IncomingRequest& request,
                          app_server::DispatchContext&) -> std::optional<nlohmann::json> {
            int err_code = 0;
            std::string err_msg;
            nlohmann::json result = (face.get()->*fn)(request.params, err_code, err_msg);
            if (err_code != 0) {
                return app_server::MakeError(request.id, err_code, err_msg);
            }
            return app_server::MakeResult(request.id, std::move(result));
        };
    };

    dispatcher.RegisterMethod("update/check",
                              bind_method(&AssistantUpdateFace::HandleUpdateCheck));
    dispatcher.RegisterMethod("update/cli/apply",
                              bind_method(&AssistantUpdateFace::HandleCliUpdateApply));
}

}  // namespace lubancode::app
