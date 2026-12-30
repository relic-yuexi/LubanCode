#include "config/update_checker.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <string_view>
#include <vector>

#include <cpr/cpr.h>
#include <nlohmann/json.hpp>

namespace lubancode::config {

namespace {

struct SemanticVersion {
    std::array<std::uint64_t, 3> core{};
    std::vector<std::string> prerelease;
    std::string normalized;
};

bool IsNumeric(std::string_view value) {
    return !value.empty() &&
           std::all_of(value.begin(), value.end(), [](char ch) {
               return std::isdigit(static_cast<unsigned char>(ch)) != 0;
           });
}

std::vector<std::string> Split(std::string_view value, char delimiter) {
    std::vector<std::string> parts;
    std::size_t begin = 0;
    for (;;) {
        const std::size_t end = value.find(delimiter, begin);
        parts.emplace_back(value.substr(begin, end == std::string_view::npos
                                                   ? value.size() - begin
                                                   : end - begin));
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return parts;
}

std::expected<SemanticVersion, std::string> ParseSemanticVersion(std::string_view raw) {
    if (!raw.empty() && (raw.front() == 'v' || raw.front() == 'V')) raw.remove_prefix(1);
    if (raw.empty()) return std::unexpected("版本号为空");

    const std::size_t plus = raw.find('+');
    const std::string_view without_build = raw.substr(0, plus);
    const std::size_t dash = without_build.find('-');
    const std::string_view core_text = without_build.substr(0, dash);
    const std::string_view prerelease_text =
        dash == std::string_view::npos ? std::string_view{} : without_build.substr(dash + 1);

    const auto core_parts = Split(core_text, '.');
    if (core_parts.size() != 3) {
        return std::unexpected("版本号须是 major.minor.patch: " + std::string(raw));
    }

    SemanticVersion parsed;
    for (std::size_t i = 0; i < core_parts.size(); ++i) {
        const std::string& part = core_parts[i];
        if (!IsNumeric(part) || (part.size() > 1 && part.front() == '0')) {
            return std::unexpected("版本号数字段不合法: " + std::string(raw));
        }
        const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), parsed.core[i]);
        if (error != std::errc() || end != part.data() + part.size()) {
            return std::unexpected("版本号数字过大: " + std::string(raw));
        }
    }

    if (dash != std::string_view::npos) {
        if (prerelease_text.empty()) return std::unexpected("预发布版本标识为空: " + std::string(raw));
        parsed.prerelease = Split(prerelease_text, '.');
        for (const std::string& part : parsed.prerelease) {
            if (part.empty() || !std::all_of(part.begin(), part.end(), [](char ch) {
                    return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '-';
                }) || (IsNumeric(part) && part.size() > 1 && part.front() == '0')) {
                return std::unexpected("预发布版本标识不合法: " + std::string(raw));
            }
        }
    }

    parsed.normalized = std::string(without_build);
    return parsed;
}

int ComparePrerelease(const std::vector<std::string>& left, const std::vector<std::string>& right) {
    if (left.empty() || right.empty()) {
        if (left.empty() && right.empty()) return 0;
        return left.empty() ? 1 : -1;  // 正式版高于同号预发布版
    }
    const std::size_t common = (std::min)(left.size(), right.size());
    for (std::size_t i = 0; i < common; ++i) {
        if (left[i] == right[i]) continue;
        const bool left_numeric = IsNumeric(left[i]);
        const bool right_numeric = IsNumeric(right[i]);
        if (left_numeric && right_numeric) {
            if (left[i].size() != right[i].size()) {
                return left[i].size() < right[i].size() ? -1 : 1;
            }
            return left[i] < right[i] ? -1 : 1;
        }
        if (left_numeric != right_numeric) return left_numeric ? -1 : 1;
        return left[i] < right[i] ? -1 : 1;
    }
    if (left.size() == right.size()) return 0;
    return left.size() < right.size() ? -1 : 1;
}

}  // namespace

std::expected<int, std::string> CompareSemanticVersions(const std::string& left,
                                                         const std::string& right) {
    const auto parsed_left = ParseSemanticVersion(left);
    if (!parsed_left.has_value()) return std::unexpected(parsed_left.error());
    const auto parsed_right = ParseSemanticVersion(right);
    if (!parsed_right.has_value()) return std::unexpected(parsed_right.error());
    if (parsed_left->core < parsed_right->core) return -1;
    if (parsed_left->core > parsed_right->core) return 1;
    return ComparePrerelease(parsed_left->prerelease, parsed_right->prerelease);
}

std::expected<UpdateInfo, std::string> ParseLatestReleaseJson(const std::string& text,
                                                              const std::string& current_version) {
    const nlohmann::json release = nlohmann::json::parse(text, nullptr, false);
    if (release.is_discarded() || !release.is_object()) {
        return std::unexpected("GitHub 返回的 Release 不是合法 JSON object");
    }
    if (!release.contains("tag_name") || !release["tag_name"].is_string() ||
        release["tag_name"].get_ref<const std::string&>().empty()) {
        return std::unexpected("GitHub Release 缺少 tag_name");
    }
    if (!release.contains("html_url") || !release["html_url"].is_string() ||
        release["html_url"].get_ref<const std::string&>().empty()) {
        return std::unexpected("GitHub Release 缺少 html_url");
    }

    const auto current = ParseSemanticVersion(current_version);
    if (!current.has_value()) return std::unexpected("当前" + current.error());
    const auto latest = ParseSemanticVersion(release["tag_name"].get<std::string>());
    if (!latest.has_value()) return std::unexpected("远端" + latest.error());
    const auto comparison = CompareSemanticVersions(latest->normalized, current->normalized);
    if (!comparison.has_value()) return std::unexpected(comparison.error());

    UpdateInfo info;
    info.current_version = current->normalized;
    info.latest_version = latest->normalized;
    info.release_url = release["html_url"].get<std::string>();
    info.update_available = *comparison > 0;
    return info;
}

std::expected<UpdateInfo, std::string> CheckForUpdate(const std::string& current_version,
                                                      int connect_timeout_ms,
                                                      int request_timeout_secs) {
    const cpr::Header headers{{"User-Agent", "lubancode-update-check/" + current_version},
                              {"Accept", "application/vnd.github+json"},
                              {"X-GitHub-Api-Version", "2022-11-28"}};
    const cpr::Response response = cpr::Get(
        cpr::Url{kLatestReleaseApiUrl}, headers,
        cpr::ConnectTimeout{std::chrono::milliseconds(connect_timeout_ms)},
        cpr::Timeout{std::chrono::seconds(request_timeout_secs)});
    if (response.error) return std::unexpected("查询 GitHub Release 失败: " + response.error.message);
    if (response.status_code < 200 || response.status_code >= 300) {
        return std::unexpected("查询 GitHub Release 失败: HTTP " + std::to_string(response.status_code));
    }
    if (response.text.size() > 1024 * 1024) {
        return std::unexpected("GitHub Release 响应超过 1 MiB，已拒绝解析");
    }
    auto parsed = ParseLatestReleaseJson(response.text, current_version);
    if (parsed.has_value()) {
        return parsed;
    }
    // GitHub /releases/latest 可能指向 studio-v* 等非 CLI 标签;此时回退扫列表取最新稳定 CLI。
    const auto list_text = FetchAllReleasesListJson(connect_timeout_ms, request_timeout_secs);
    if (!list_text.has_value()) return std::unexpected(parsed.error());
    const auto pair = SelectLatestReleasesFromList(*list_text, /*include_prerelease=*/false);
    if (!pair.has_value() || !pair->cli.has_value()) {
        return std::unexpected(parsed.error());
    }
    const auto current = ParseSemanticVersion(current_version);
    if (!current.has_value()) return std::unexpected("当前" + current.error());
    const auto comparison = CompareSemanticVersions(pair->cli->version, current->normalized);
    if (!comparison.has_value()) return std::unexpected(comparison.error());
    UpdateInfo info;
    info.current_version = current->normalized;
    info.latest_version = pair->cli->version;
    info.release_url = pair->cli->html_url;
    info.update_available = *comparison > 0;
    return info;
}

// ---------------------------------------------------------------------------
// P1:update 子命令的 Release 解析与抓取
// ---------------------------------------------------------------------------

namespace {

constexpr std::size_t kMaxReleaseBodyBytes = 32 * 1024;

std::string ToLowerAscii(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string TruncateUtf8Bytes(std::string_view text, std::size_t max_bytes) {
    if (text.size() <= max_bytes) return std::string(text);
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return std::string(text.substr(0, cut));
}

bool EndsWithInsensitive(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    return ToLowerAscii(s.substr(s.size() - suffix.size())) == ToLowerAscii(suffix);
}

bool StripStudioPrefix(std::string_view tag, std::string_view& out_semver) {
    if (tag.size() <= 7) return false;
    if (ToLowerAscii(tag.substr(0, 7)) != "studio-") return false;
    out_semver = tag.substr(7);
    return !out_semver.empty();
}

std::expected<ReleaseInfo, std::string> ParseReleaseObject(const nlohmann::json& release,
                                                           bool studio_release) {
    if (!release.is_object()) {
        return std::unexpected("GitHub 返回的 Release 不是合法 JSON object");
    }
    if (!release.contains("tag_name") || !release["tag_name"].is_string() ||
        release["tag_name"].get_ref<const std::string&>().empty()) {
        return std::unexpected("GitHub Release 缺少 tag_name");
    }
    const std::string tag_name = release["tag_name"].get<std::string>();
    std::string_view version_part = tag_name;
    if (studio_release) {
        if (!StripStudioPrefix(tag_name, version_part)) {
            return std::unexpected("Studio Release tag 须以 studio- 开头: " + tag_name);
        }
    }
    const auto parsed = ParseSemanticVersion(version_part);
    if (!parsed.has_value()) {
        return std::unexpected(std::string(studio_release ? "Studio Release " : "Release ") +
                               parsed.error());
    }

    ReleaseInfo info;
    info.tag_name = tag_name;
    info.version = parsed->normalized;
    if (release.contains("name") && release["name"].is_string()) {
        info.name = release["name"].get<std::string>();
    }
    if (release.contains("body") && release["body"].is_string()) {
        info.body = TruncateUtf8Bytes(release["body"].get_ref<const std::string&>(),
                                      kMaxReleaseBodyBytes);
    }
    if (release.contains("published_at") && release["published_at"].is_string()) {
        info.published_at = release["published_at"].get<std::string>();
    }
    if (release.contains("html_url") && release["html_url"].is_string()) {
        info.html_url = release["html_url"].get<std::string>();
    }
    if (release.contains("id") && release["id"].is_number_unsigned()) {
        info.id = release["id"].get<std::uint64_t>();
    }
    if (release.contains("prerelease") && release["prerelease"].is_boolean()) {
        info.prerelease = release["prerelease"].get<bool>();
    }
    if (release.contains("assets") && release["assets"].is_array()) {
        for (const auto& asset : release["assets"]) {
            if (!asset.is_object() || !asset.contains("name") || !asset["name"].is_string()) {
                continue;
            }
            ReleaseAssetInfo entry;
            entry.name = asset["name"].get<std::string>();
            if (asset.contains("id") && asset["id"].is_number_unsigned()) {
                entry.id = asset["id"].get<std::uint64_t>();
            }
            if (asset.contains("size") && asset["size"].is_number_unsigned()) {
                entry.size = asset["size"].get<std::uint64_t>();
            }
            if (asset.contains("digest") && asset["digest"].is_string()) {
                entry.digest = asset["digest"].get<std::string>();
            }
            if (asset.contains("browser_download_url") &&
                asset["browser_download_url"].is_string()) {
                entry.download_url = asset["browser_download_url"].get<std::string>();
            }
            info.assets.push_back(std::move(entry));
        }
    }
    return info;
}

std::expected<std::string, std::string> GetReleaseJson(const char* url,
                                                       int connect_timeout_ms,
                                                       int request_timeout_secs) {
    const cpr::Header headers{{"User-Agent", "lubancode-update-check"},
                              {"Accept", "application/vnd.github+json"},
                              {"X-GitHub-Api-Version", "2022-11-28"}};
    const cpr::Response response = cpr::Get(
        cpr::Url{url}, headers,
        cpr::ConnectTimeout{std::chrono::milliseconds(connect_timeout_ms)},
        cpr::Timeout{std::chrono::seconds(request_timeout_secs)});
    if (response.error) return std::unexpected("查询 GitHub Release 失败: " + response.error.message);
    if (response.status_code < 200 || response.status_code >= 300) {
        return std::unexpected("查询 GitHub Release 失败: HTTP " +
                               std::to_string(response.status_code));
    }
    if (response.text.size() > 4 * 1024 * 1024) {
        return std::unexpected("GitHub Release 响应超过 4 MiB，已拒绝解析");
    }
    return response.text;
}

}  // namespace

std::expected<ReleaseInfo, std::string> ParseReleaseInfoJson(const std::string& text) {
    const nlohmann::json release = nlohmann::json::parse(text, nullptr, false);
    if (release.is_discarded() || !release.is_object()) {
        return std::unexpected("GitHub 返回的 Release 不是合法 JSON object");
    }
    return ParseReleaseObject(release, /*studio_release=*/false);
}

std::expected<ReleaseInfo, std::string> ParseStudioReleaseInfoJson(const std::string& text) {
    const nlohmann::json release = nlohmann::json::parse(text, nullptr, false);
    if (release.is_discarded() || !release.is_object()) {
        return std::unexpected("GitHub 返回的 Studio Release 不是合法 JSON object");
    }
    return ParseReleaseObject(release, /*studio_release=*/true);
}

std::expected<ReleasePairSelection, std::string> SelectLatestReleasesFromList(
    const std::string& list_json, bool include_prerelease) {
    const nlohmann::json list = nlohmann::json::parse(list_json, nullptr, false);
    if (list.is_discarded() || !list.is_array()) {
        return std::unexpected("GitHub releases 列表不是 JSON 数组");
    }

    ReleasePairSelection selection;
    auto maybe_replace = [](std::optional<ReleaseInfo>& slot, ReleaseInfo candidate) {
        if (!slot.has_value()) {
            slot = std::move(candidate);
            return;
        }
        const auto cmp = CompareSemanticVersions(candidate.version, slot->version);
        if (cmp.has_value() && *cmp > 0) {
            slot = std::move(candidate);
        }
    };

    for (const auto& item : list) {
        if (!item.is_object()) continue;
        if (item.contains("draft") && item["draft"].is_boolean() && item["draft"].get<bool>()) {
            continue;
        }
        const bool is_pre =
            item.contains("prerelease") && item["prerelease"].is_boolean() &&
            item["prerelease"].get<bool>();
        if (is_pre && !include_prerelease) {
            continue;
        }
        if (!item.contains("tag_name") || !item["tag_name"].is_string()) {
            continue;
        }
        const std::string tag = item["tag_name"].get<std::string>();
        std::string_view unused;
        if (StripStudioPrefix(tag, unused)) {
            auto parsed = ParseReleaseObject(item, /*studio_release=*/true);
            if (parsed.has_value()) {
                maybe_replace(selection.studio, std::move(*parsed));
            }
        } else {
            auto parsed = ParseReleaseObject(item, /*studio_release=*/false);
            if (parsed.has_value()) {
                maybe_replace(selection.cli, std::move(*parsed));
            }
        }
    }
    return selection;
}

std::expected<std::string, std::string> FetchAllReleasesListJson(int connect_timeout_ms,
                                                                 int request_timeout_secs) {
    return GetReleaseJson(kReleasesList30ApiUrl, connect_timeout_ms, request_timeout_secs);
}

std::expected<ReleaseInfo, std::string> FetchLatestRelease(int connect_timeout_ms,
                                                            int request_timeout_secs) {
    const auto text = GetReleaseJson(kLatestReleaseApiUrl, connect_timeout_ms, request_timeout_secs);
    if (text.has_value()) {
        auto info = ParseReleaseInfoJson(*text);
        if (info.has_value()) {
            info->prerelease = false;  // latest 语义:不含预发布
            return info;
        }
    }
    // GitHub /releases/latest 可能指向 studio-v* 等非 CLI 标签;回退扫列表取最新稳定 CLI Release。
    const auto list_text = FetchAllReleasesListJson(connect_timeout_ms, request_timeout_secs);
    if (!list_text.has_value()) {
        return std::unexpected(text.has_value() ? list_text.error() : text.error());
    }
    auto pair = SelectLatestReleasesFromList(*list_text, /*include_prerelease=*/false);
    if (!pair.has_value()) return std::unexpected(pair.error());
    if (!pair->cli.has_value()) return std::unexpected("没有找到稳定版 CLI Release");
    pair->cli->prerelease = false;
    return std::move(*pair->cli);
}

std::expected<ReleaseInfo, std::string> FetchNewestPrerelease(int connect_timeout_ms,
                                                              int request_timeout_secs) {
    const auto text = FetchAllReleasesListJson(connect_timeout_ms, request_timeout_secs);
    if (!text.has_value()) return std::unexpected(text.error());
    const nlohmann::json list = nlohmann::json::parse(*text, nullptr, false);
    if (list.is_discarded() || !list.is_array()) {
        return std::unexpected("GitHub releases 列表不是 JSON 数组");
    }
    std::optional<ReleaseInfo> best;
    for (const auto& item : list) {
        if (!item.is_object()) continue;
        if (item.contains("draft") && item["draft"].is_boolean() && item["draft"].get<bool>()) {
            continue;
        }
        if (!item.contains("prerelease") || !item["prerelease"].is_boolean() ||
            !item["prerelease"].get<bool>()) {
            continue;
        }
        if (!item.contains("tag_name") || !item["tag_name"].is_string()) continue;
        std::string_view unused;
        if (StripStudioPrefix(item["tag_name"].get_ref<const std::string&>(), unused)) {
            continue;
        }
        auto info = ParseReleaseObject(item, /*studio_release=*/false);
        if (!info.has_value()) continue;
        if (!best.has_value()) {
            best = std::move(*info);
        } else {
            const auto cmp = CompareSemanticVersions(info->version, best->version);
            if (cmp.has_value() && *cmp > 0) best = std::move(*info);
        }
    }
    if (best.has_value()) return std::move(*best);
    return std::unexpected("没有找到预发布 CLI Release");
}

std::expected<ReleaseAssetInfo, std::string> PickAssetForPlatform(const ReleaseInfo& release,
                                                                  const std::string& platform) {
    const std::string marker = "-" + platform + ".";
    for (const auto& asset : release.assets) {
        const std::size_t at = asset.name.find(marker);
        if (at == std::string::npos) continue;
        if (at + marker.size() <= asset.name.size()) return asset;  // 后缀是 .zip/.tar.gz
    }
    return std::unexpected("Release " + release.tag_name + " 里找不到平台 " + platform +
                           " 的资产");
}

std::optional<ReleaseAssetInfo> PickStudioAssetForPlatform(const ReleaseInfo& release,
                                                           const std::string& platform) {
    auto find_first = [&](auto&& predicate) -> std::optional<ReleaseAssetInfo> {
        for (const auto& asset : release.assets) {
            if (predicate(asset.name)) return asset;
        }
        return std::nullopt;
    };

    if (platform == "windows-x64") {
        if (auto hit = find_first([](const std::string& n) {
                return EndsWithInsensitive(n, "x64-setup.exe");
            })) return hit;
        if (auto hit = find_first([](const std::string& n) {
                return EndsWithInsensitive(n, ".exe") || EndsWithInsensitive(n, ".msi");
            })) return hit;
    } else if (platform == "macos-arm64") {
        if (auto hit = find_first([](const std::string& n) {
                return EndsWithInsensitive(n, "aarch64.dmg") ||
                       EndsWithInsensitive(n, "arm64.dmg");
            })) return hit;
    } else if (platform == "macos-x64") {
        if (auto hit = find_first([](const std::string& n) {
                return EndsWithInsensitive(n, "x64.dmg");
            })) return hit;
    } else if (platform == "linux-x64") {
        if (auto hit = find_first([](const std::string& n) {
                return EndsWithInsensitive(n, "amd64.appimage") ||
                       EndsWithInsensitive(n, ".appimage");
            })) return hit;
        if (auto hit = find_first([](const std::string& n) {
                return EndsWithInsensitive(n, "amd64.deb") ||
                       EndsWithInsensitive(n, ".deb");
            })) return hit;
    } else if (platform == "android-arm64") {
        if (auto hit = find_first([](const std::string& n) {
                return EndsWithInsensitive(n, ".apk");
            })) return hit;
    }
    return std::nullopt;
}

std::string ExeVersionFromTag(std::string_view tag) {
    if (!tag.empty() && (tag.front() == 'v' || tag.front() == 'V')) tag.remove_prefix(1);
    const std::size_t plus = tag.find('+');
    return std::string(tag.substr(0, plus == std::string_view::npos ? tag.size() : plus));
}

}  // namespace lubancode::config
