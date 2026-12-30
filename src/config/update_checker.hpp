#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lubancode::config {

inline constexpr const char* kLatestReleaseApiUrl =
    "https://api.github.com/repos/relic-yuexi/LubanCode/releases/latest";

inline constexpr const char* kReleasesListApiUrl =
    "https://api.github.com/repos/relic-yuexi/LubanCode/releases?per_page=20";

inline constexpr const char* kReleasesList30ApiUrl =
    "https://api.github.com/repos/relic-yuexi/LubanCode/releases?per_page=30";

struct UpdateInfo {
    std::string current_version;
    std::string latest_version;
    std::string release_url;
    bool update_available = false;
};

// GitHubRelease自动更新单 P1:Release 一侧的资产账(update 子命令用)。
// digest 是 GitHub 资产自带的 "sha256:<hex>";缺失时按 §四,没有可信摘要
// 不做自动安装——由调用方拒绝,不静默降级为不校验。
struct ReleaseAssetInfo {
    std::string name;             // 如 lubancode-v0.26.300-windows-x64.zip
    std::uint64_t id = 0;         // asset id:下载钉死它,发布更新拼不成套
    std::uint64_t size = 0;       // 字节;下载上限与磁盘预检的输入
    std::string digest;           // "sha256:<hex>";可空 = 资产没带
    std::string download_url;     // browser_download_url(展示用;下载走 asset id)
};

struct ReleaseInfo {
    std::string tag_name;         // v0.26.300 或 studio-v0.1.4
    std::string version;          // 剥前缀后的 SemVer 版本号
    std::string name;             // Release 标题
    std::string body;             // Release 更新说明(UTF-8 截断至 32 KiB)
    std::string published_at;     // ISO 8601 发布时间
    std::string html_url;
    std::uint64_t id = 0;         // release id
    bool prerelease = false;
    std::vector<ReleaseAssetInfo> assets;
};

struct ReleasePairSelection {
    std::optional<ReleaseInfo> cli;
    std::optional<ReleaseInfo> studio;
};

// 比较两个 SemVer 版本。left 新于 right 返回 1，相同返回 0，旧于返回 -1。
// 认开头的 v；构建元数据不参与比较。
std::expected<int, std::string> CompareSemanticVersions(const std::string& left,
                                                         const std::string& right);

// 解析 GitHub releases/latest 的响应。拆出来单测，网络层只管 HTTP。
std::expected<UpdateInfo, std::string> ParseLatestReleaseJson(const std::string& text,
                                                              const std::string& current_version);

std::expected<UpdateInfo, std::string> CheckForUpdate(
    const std::string& current_version, int connect_timeout_ms, int request_timeout_secs);

// ---- P1:update 子命令的 Release 解析与抓取(版本比较复用上面那枚) ----

// 解析一枚 CLI Release JSON(含 assets)。坏 JSON/缺 tag 明错;资产缺 digest 不算
// 错——那是调用方按 §四 拒绝自动安装的事,解析层如实交账。
std::expected<ReleaseInfo, std::string> ParseReleaseInfoJson(const std::string& text);

// 解析一枚 Studio Release JSON(tag 以 studio-v 或 studio- 开头,大小写不敏感)。
std::expected<ReleaseInfo, std::string> ParseStudioReleaseInfoJson(const std::string& text);

// 从 GitHub /releases 数组里同时挑出最高 SemVer 的 CLI 与 Studio Release(跳过 draft)。
std::expected<ReleasePairSelection, std::string> SelectLatestReleasesFromList(
    const std::string& list_json, bool include_prerelease);

// GET releases?per_page=30 原始 JSON 字符串。
std::expected<std::string, std::string> FetchAllReleasesListJson(int connect_timeout_ms,
                                                                 int request_timeout_secs);

// GET releases/latest(稳定通道;当 latest 指向 studio-v* 等非 CLI tag 时自动回退扫列表)。
std::expected<ReleaseInfo, std::string> FetchLatestRelease(int connect_timeout_ms,
                                                            int request_timeout_secs);
// GET releases 列表,挑最新的 prerelease(预发布通道:显式选择才走)。
std::expected<ReleaseInfo, std::string> FetchNewestPrerelease(int connect_timeout_ms,
                                                              int request_timeout_secs);

// 在 Release 里按平台精确挑 CLI 资产(windows-x64 / linux-x64 / macos-arm64 / macos-x64)。
// 名字对不上明确报错,不猜。
std::expected<ReleaseAssetInfo, std::string> PickAssetForPlatform(const ReleaseInfo& release,
                                                                  const std::string& platform);

// 在 Studio Release 里按平台挑推荐安装包(windows-x64 / macos-arm64 / macos-x64 / linux-x64 / android-arm64)。
std::optional<ReleaseAssetInfo> PickStudioAssetForPlatform(const ReleaseInfo& release,
                                                           const std::string& platform);

// tag/版本串 -> EXE 探针期望的版本号:剥 v 前缀及可选 '+build' 构建元数据,
// 保留 '-beta.N' 等预发布后缀(对齐 release.yml 注入完整版本号的口径)。
std::string ExeVersionFromTag(std::string_view tag);

}  // namespace lubancode::config
