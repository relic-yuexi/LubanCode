#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "app/assistant_updates.hpp"

namespace fs = std::filesystem;
using namespace lubancode::app;

namespace {

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("lubancode_upd_test_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void Touch(const fs::path& p, const std::string& content = "x") {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary);
    out << content;
}

std::string SampleReleasesJson() {
    return R"([
      {
        "tag_name": "studio-v0.1.5",
        "name": "Studio 0.1.5",
        "body": "- 新增更新弹窗与发布说明",
        "published_at": "2026-12-30T08:00:00Z",
        "html_url": "https://github.com/relic-yuexi/LubanCode/releases/tag/studio-v0.1.5",
        "id": 200,
        "draft": false,
        "prerelease": false,
        "assets": [
          {"name": "LubanCode.Studio_0.1.5_x64-setup.exe", "id": 21, "size": 50000000, "browser_download_url": "https://github.com/relic-yuexi/LubanCode/releases/download/studio-v0.1.5/win.exe"},
          {"name": "studio-windows-x64.sha256", "id": 22, "size": 64, "browser_download_url": "https://github.com/relic-yuexi/LubanCode/releases/download/studio-v0.1.5/win.sha256"}
        ]
      },
      {
        "tag_name": "v0.26.284-beta.7",
        "name": "v0.26.284-beta.7",
        "body": "- 修复更新检查",
        "published_at": "2026-12-30T07:00:00Z",
        "html_url": "https://github.com/relic-yuexi/LubanCode/releases/tag/v0.26.284-beta.7",
        "id": 201,
        "draft": false,
        "prerelease": true,
        "assets": [
          {"name": "lubancode-v0.26.284-beta.7-windows-x64.zip", "id": 31, "size": 30000000, "digest": "sha256:abc", "browser_download_url": "https://github.com/relic-yuexi/LubanCode/releases/download/v0.26.284-beta.7/cli.zip"}
        ]
      },
      {
        "tag_name": "v0.26.283",
        "name": "v0.26.283",
        "body": "- 稳定版",
        "published_at": "2026-12-25T00:00:00Z",
        "html_url": "https://github.com/relic-yuexi/LubanCode/releases/tag/v0.26.283",
        "id": 100,
        "draft": false,
        "prerelease": false,
        "assets": []
      }
    ])";
}

}  // namespace

TEST_CASE("AssistantUpdateFace: update/check detects Studio & CLI updates and standalone layout") {
    TempDir tmp("check");
    const fs::path fake_exe = tmp.path / "bin" / "lubancode";
    Touch(fake_exe);

    AssistantUpdateFace::Options opts;
    opts.current_cli_version = "0.26.284-beta.6";
    opts.executable_path = [fake_exe]() { return fake_exe; };
    opts.releases_fetcher = [](int, int) -> std::expected<std::string, std::string> {
        return SampleReleasesJson();
    };
    AssistantUpdateFace face(std::move(opts));

    int err_code = 0;
    std::string err_msg;
    const auto beta_res = face.HandleUpdateCheck(
        nlohmann::json{{"studioVersion", "0.1.4"}, {"platform", "windows-x64"}, {"includePrerelease", true}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(beta_res["cli"]["updateAvailable"].get<bool>());
    CHECK(beta_res["cli"]["tagName"] == "v0.26.284-beta.7");
    CHECK(beta_res["cli"]["canSelfUpdate"].get<bool>() == false);
    CHECK(beta_res["cli"]["installLayout"] == "standalone");
    CHECK(beta_res["cli"]["asset"]["name"] == "lubancode-v0.26.284-beta.7-windows-x64.zip");
    CHECK(beta_res["studio"]["updateAvailable"].get<bool>());
    CHECK(beta_res["studio"]["tagName"] == "studio-v0.1.5");
    CHECK(beta_res["studio"]["recommendedAsset"]["name"] == "LubanCode.Studio_0.1.5_x64-setup.exe");
    CHECK(beta_res["studio"]["assets"].size() == 1);  // .sha256 filtered out

    const auto stable_res = face.HandleUpdateCheck(
        nlohmann::json{{"studioVersion", "0.1.5"}, {"platform", "windows-x64"}, {"includePrerelease", false}},
        err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(stable_res["cli"]["tagName"] == "v0.26.283");
    CHECK_FALSE(stable_res["cli"]["updateAvailable"].get<bool>());
    CHECK_FALSE(stable_res["studio"]["updateAvailable"].get<bool>());
}

TEST_CASE("AssistantUpdateFace: update/cli/apply runs managed install and rejects standalone") {
    TempDir tmp("apply");
    const fs::path root = tmp.path / "install";
    const fs::path version_exe = root / "versions" / "v0.26.284-beta.6" / "lubancode";
    Touch(root / "current.json", R"({"current":"v0.26.284-beta.6"})");
    Touch(root / "updater" / "updater.py", "# stub");
    Touch(version_exe);

    std::vector<std::string> seen_argv;
    AssistantUpdateFace::Options opts;
    opts.current_cli_version = "0.26.284-beta.6";
    opts.executable_path = [version_exe]() { return version_exe; };
    opts.cli_runner = [&](const std::vector<std::string>& argv, int) {
        seen_argv = argv;
        lubancode::platform::ProcessResult r;
        r.exit_code = 0;
        r.output = "updated ok";
        return r;
    };
    AssistantUpdateFace face(std::move(opts));

    int err_code = 0;
    std::string err_msg;
    const auto dry = face.HandleCliUpdateApply(
        nlohmann::json{{"prerelease", true}, {"dryRun", true}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(dry["ok"].get<bool>());
    CHECK(dry["canSelfUpdate"].get<bool>());
    CHECK_FALSE(dry["restartRecommended"].get<bool>());
    REQUIRE(seen_argv.size() == 4);
    CHECK(seen_argv[1] == "update");
    CHECK(seen_argv[2] == "--dry-run");
    CHECK(seen_argv[3] == "--prerelease");

    const auto applied = face.HandleCliUpdateApply(
        nlohmann::json{{"prerelease", true}, {"dryRun", false}}, err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK(applied["ok"].get<bool>());
    CHECK(applied["restartRecommended"].get<bool>());

    // Standalone executable is safely refused without spawning.
    seen_argv.clear();
    AssistantUpdateFace::Options sa_opts;
    sa_opts.current_cli_version = "0.26.284-beta.6";
    sa_opts.executable_path = [&]() { return tmp.path / "portable" / "lubancode"; };
    sa_opts.cli_runner = [&](const std::vector<std::string>& argv, int) {
        seen_argv = argv;
        return lubancode::platform::ProcessResult{};
    };
    AssistantUpdateFace standalone(std::move(sa_opts));
    const auto refused = standalone.HandleCliUpdateApply(nlohmann::json::object(), err_code, err_msg);
    REQUIRE(err_code == 0);
    CHECK_FALSE(refused["ok"].get<bool>());
    CHECK_FALSE(refused["canSelfUpdate"].get<bool>());
    CHECK(seen_argv.empty());
}
