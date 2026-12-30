#include "app/assistant_workspaces.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <system_error>
#include <utility>

#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "app_server/schema.hpp"
#include "platform/atomic_write.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/process.hpp"
#include "platform/secure_file.hpp"
#include "platform/text_encoding.hpp"
#include "trajectory/canonical_json.hpp"
#include "trajectory/session_index.hpp"
#include "workspace/identity.hpp"
#include "workspace/index.hpp"
#include "workspace/manifest.hpp"

namespace lubancode::app {
namespace {

constexpr std::string_view kStudioWorkspacesFileName = "studio_workspaces.json";
constexpr std::string_view kStudioWorkspacesSchema = "lubancode.studio-workspaces.v1";
constexpr std::size_t kMaxRegistryBytes = 4 * 1024 * 1024;
constexpr int kGitProbeTimeoutMs = 2000;
constexpr std::size_t kMaxGitProbeOutputBytes = 512 * 1024;

bool HasNul(std::string_view text) noexcept {
    return text.find('\0') != std::string_view::npos;
}

std::int64_t WallClockMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string NormalizeRootPath(const std::filesystem::path& dir) {
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(dir, ec);
    if (!ec && !canonical.empty()) {
        return platform::PathToUtf8(canonical);
    }
    return platform::PathToUtf8(dir.lexically_normal());
}

std::string PickRoomRootPath(const workspace::WorkspaceManifest& manifest) {
    if (!manifest.checkouts.empty()) {
        const workspace::WorkspaceCheckout* best = &manifest.checkouts.front();
        for (const workspace::WorkspaceCheckout& checkout : manifest.checkouts) {
            if (checkout.root.empty()) {
                continue;
            }
            if (best->root.empty() || checkout.last_seen_at_ms > best->last_seen_at_ms) {
                best = &checkout;
            }
        }
        if (!best->root.empty()) {
            return best->root;
        }
    }
    return manifest.identity_root;
}

bool PathKeyMatchesWorkspace(const std::string& thread_key, const std::string& root_key) {
    if (thread_key.empty() || root_key.empty()) {
        return false;
    }
    if (thread_key == root_key) {
        return true;
    }
    if (root_key.back() == '/') {
        return thread_key.rfind(root_key, 0) == 0;
    }
    if (thread_key.size() > root_key.size() &&
        thread_key.rfind(root_key, 0) == 0 &&
        thread_key[root_key.size()] == '/') {
        return true;
    }
    return false;
}

std::string TrimTrailingCr(std::string line) {
    while (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    return line;
}

int ParseBracketCount(const std::string& bracket_text, std::string_view prefix) {
    const std::size_t pos = bracket_text.find(prefix);
    if (pos == std::string::npos) {
        return 0;
    }
    std::size_t i = pos + prefix.size();
    while (i < bracket_text.size() && bracket_text[i] == ' ') {
        ++i;
    }
    int value = 0;
    bool any = false;
    while (i < bracket_text.size() && std::isdigit(static_cast<unsigned char>(bracket_text[i]))) {
        any = true;
        value = value * 10 + (bracket_text[i] - '0');
        ++i;
    }
    return any ? value : 0;
}

void ParseBranchLine(const std::string& line, std::string& branch, int& ahead, int& behind) {
    // porcelain=v1 -b header forms:
    //   "## No commits yet on main"
    //   "## Initial commit on master"
    //   "## HEAD (no branch)"
    //   "## main...origin/main [ahead 2, behind 1]"
    //   "## feature/foo"
    std::string body = line.size() > 3 ? line.substr(3) : std::string();
    const std::size_t lbracket = body.find(" [");
    if (lbracket != std::string::npos) {
        const std::size_t rbracket = body.find(']', lbracket);
        const std::string bracket =
            body.substr(lbracket + 2, rbracket == std::string::npos ? std::string::npos
                                                                    : rbracket - (lbracket + 2));
        ahead = ParseBracketCount(bracket, "ahead");
        behind = ParseBracketCount(bracket, "behind");
        body.resize(lbracket);
    }
    constexpr std::string_view kNoCommits = "No commits yet on ";
    constexpr std::string_view kInitialCommit = "Initial commit on ";
    if (body.rfind(kNoCommits, 0) == 0) {
        branch = body.substr(kNoCommits.size());
        return;
    }
    if (body.rfind(kInitialCommit, 0) == 0) {
        branch = body.substr(kInitialCommit.size());
        return;
    }
    if (body == "HEAD (no branch)") {
        branch = "HEAD";
        return;
    }
    const std::size_t dots = body.find("...");
    if (dots != std::string::npos) {
        body.resize(dots);
    }
    branch = platform::SanitizeExternalText(body);
}

std::string ReadOptionalString(const nlohmann::json& obj, const char* key) {
    if (obj.is_object() && obj.contains(key) && obj[key].is_string()) {
        return obj[key].get<std::string>();
    }
    return std::string();
}

}  // namespace

AssistantWorkspaceFace::AssistantWorkspaceFace(Options options)
    : options_(std::move(options)) {}

void AssistantWorkspaceFace::SetEventSink(EventSink sink) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    options_.event_sink = std::move(sink);
}

void AssistantWorkspaceFace::SetActiveThreadsProvider(ActiveThreadsProvider provider) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    options_.active_threads_provider = std::move(provider);
}

AssistantWorkspaceFace::EventSink AssistantWorkspaceFace::CopyEventSink() const {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    return options_.event_sink;
}

AssistantWorkspaceFace::ActiveThreadsProvider
AssistantWorkspaceFace::CopyActiveThreadsProvider() const {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    return options_.active_threads_provider;
}

void AssistantWorkspaceFace::EmitEvent(const std::string& method,
                                       const nlohmann::json& params) const {
    EventSink sink = CopyEventSink();
    if (sink) {
        sink(method, params);
    }
}

std::filesystem::path AssistantWorkspaceFace::RegistryPath() const {
    return options_.profile_dir / platform::Utf8ToPath(std::string(kStudioWorkspacesFileName));
}

bool AssistantWorkspaceFace::LoadRegistryLocked(RegistryData& out,
                                                std::string& err_msg) const {
    out.pinned.clear();
    out.hidden.clear();
    if (options_.profile_dir.empty()) {
        return true;
    }
    const std::filesystem::path path = RegistryPath();
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (status.type() == std::filesystem::file_type::not_found) {
        return true;
    }
    if (ec) {
        err_msg = "studio_workspaces.json stat failed: " + ec.message();
        return false;
    }
    if (!std::filesystem::exists(status)) {
        return true;
    }
    if (!platform::RejectReparsePoint(path)) {
        err_msg = "studio_workspaces.json reparse point rejected";
        return false;
    }
    auto bytes = platform::ReadBoundedRegularFile(platform::FileIoPath(path), kMaxRegistryBytes);
    if (!bytes) {
        err_msg = "studio_workspaces.json read failed: " + bytes.error();
        return false;
    }
    if (HasNul(*bytes) || !platform::IsValidUtf8(*bytes)) {
        err_msg = "studio_workspaces.json contains NUL or invalid UTF-8";
        return false;
    }
    const nlohmann::json root = nlohmann::json::parse(*bytes, nullptr, /*allow_exceptions=*/false);
    if (root.is_discarded() || !root.is_object() ||
        ReadOptionalString(root, "schema") != kStudioWorkspacesSchema) {
        err_msg = "studio_workspaces.json corrupt or unsupported schema";
        return false;
    }
    const auto hidden_it = root.find("hiddenWorkspaces");
    if (hidden_it != root.end() && hidden_it->is_array()) {
        for (const nlohmann::json& item : *hidden_it) {
            if (!item.is_string()) {
                continue;
            }
            const std::string key = item.get<std::string>();
            if (!key.empty() && !HasNul(key) && platform::IsValidUtf8(key)) {
                out.hidden.insert(key);
            }
        }
    }
    const auto entries_it = root.find("workspaces");
    if (entries_it == root.end() || !entries_it->is_object()) {
        return true;
    }
    for (const auto& [key, val] : entries_it->items()) {
        if (!val.is_object()) {
            err_msg = "studio_workspaces.json entry must be an object";
            return false;
        }
        PinnedEntry entry;
        entry.workspace_key = ReadOptionalString(val, "workspaceKey");
        if (entry.workspace_key.empty()) {
            entry.workspace_key = key;
        }
        entry.display_name = ReadOptionalString(val, "displayName");
        entry.root_path = ReadOptionalString(val, "rootPath");
        entry.identity_kind = ReadOptionalString(val, "identityKind");
        if (val.contains("lastOpenedAtMs") && val["lastOpenedAtMs"].is_number_integer()) {
            entry.last_opened_at_ms = val["lastOpenedAtMs"].get<std::int64_t>();
        }
        if (!entry.workspace_key.empty()) {
            out.pinned.push_back(std::move(entry));
        }
    }
    return true;
}

bool AssistantWorkspaceFace::SaveRegistryLocked(const RegistryData& data,
                                                std::string& err_msg) const {
    if (options_.profile_dir.empty()) {
        err_msg = "profile_dir is empty";
        return false;
    }
    if (const auto mkdir_ok = platform::CreateSecureDirectory(options_.profile_dir); !mkdir_ok) {
        err_msg = "failed to create profile directory: " + mkdir_ok.error().message;
        return false;
    }
    const std::filesystem::path path = RegistryPath();
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::symlink_status(path, ec))) {
        if (!platform::RejectReparsePoint(path)) {
            err_msg = "studio_workspaces.json reparse point rejected";
            return false;
        }
    }
    nlohmann::json ws_obj = nlohmann::json::object();
    for (const PinnedEntry& entry : data.pinned) {
        ws_obj[entry.workspace_key] = nlohmann::json{
            {"workspaceKey", entry.workspace_key},
            {"displayName", entry.display_name},
            {"rootPath", entry.root_path},
            {"identityKind", entry.identity_kind},
            {"lastOpenedAtMs", entry.last_opened_at_ms},
        };
    }
    nlohmann::json root{
        {"schema", std::string(kStudioWorkspacesSchema)},
        {"workspaces", std::move(ws_obj)},
    };
    if (!data.hidden.empty()) {
        nlohmann::json hidden_arr = nlohmann::json::array();
        for (const std::string& key : data.hidden) {
            hidden_arr.push_back(key);
        }
        root["hiddenWorkspaces"] = std::move(hidden_arr);
    }
    auto dumped = trajectory::CanonicalJsonDump(root);
    if (!dumped || dumped->size() > kMaxRegistryBytes) {
        err_msg = "studio_workspaces.json serialization failed";
        return false;
    }
    auto written = platform::AtomicWriteFile(
        path, *dumped, platform::WriteDurability::ProcessCrashDurability);
    if (!written) {
        err_msg = "studio_workspaces.json write failed: " + written.error().message;
        return false;
    }
    return true;
}

AssistantWorkspaceFace::GitProbeResult AssistantWorkspaceFace::ProbeGitStatus(
    const std::string& root_path) {
    GitProbeResult probe;
    if (root_path.empty() || HasNul(root_path)) {
        return probe;
    }
    const std::filesystem::path dir = platform::Utf8ToPath(root_path);
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || ec || !std::filesystem::is_directory(dir, ec) || ec) {
        return probe;
    }
    const platform::ProcessResult proc = platform::RunProcess(
        {"git", "-C", root_path, "--no-optional-locks", "status", "--porcelain=v1", "-b"},
        kGitProbeTimeoutMs, {}, kMaxGitProbeOutputBytes);
    if (proc.spawn_failed || proc.timed_out || proc.cancelled || proc.exit_code != 0) {
        return probe;
    }
    probe.git_ok = true;
    std::istringstream stream(proc.output);
    std::string raw_line;
    bool saw_branch = false;
    while (std::getline(stream, raw_line)) {
        const std::string line = TrimTrailingCr(std::move(raw_line));
        if (line.empty()) {
            continue;
        }
        if (!saw_branch && line.rfind("## ", 0) == 0) {
            saw_branch = true;
            ParseBranchLine(line, probe.branch, probe.ahead_count, probe.behind_count);
            continue;
        }
        if (line.size() >= 4 && line[2] == ' ') {
            const char x = line[0];
            const char y = line[1];
            GitFileStatus file;
            file.status = line.substr(0, 2);
            file.path = platform::SanitizeExternalText(line.substr(3));
            if (x == '?' && y == '?') {
                file.staged = false;
                file.unstaged = true;
            } else {
                file.staged = (x != ' ' && x != '?');
                file.unstaged = (y != ' ' && y != '?');
            }
            probe.files.push_back(std::move(file));
        }
    }
    probe.dirty_count = static_cast<int>(probe.files.size());
    return probe;
}

nlohmann::json AssistantWorkspaceFace::GitProbeToFilesJson(const GitProbeResult& probe) {
    nlohmann::json files = nlohmann::json::array();
    for (const GitFileStatus& file : probe.files) {
        files.push_back(nlohmann::json{
            {"status", file.status},
            {"path", file.path},
            {"staged", file.staged},
            {"unstaged", file.unstaged},
        });
    }
    return files;
}

nlohmann::json AssistantWorkspaceFace::HandleWorkspaceList(const nlohmann::json& params,
                                                           int& err_code,
                                                           std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object() && !params.is_null()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/list: params must be an object";
        return nlohmann::json();
    }

    RegistryData reg;
    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        if (!LoadRegistryLocked(reg, err_msg)) {
            err_code = app_server::kErrInternalError;
            return nlohmann::json();
        }
    }

    struct CombinedEntry {
        std::string workspace_key;
        std::string display_name;
        std::string root_path;
        std::string identity_kind;
        bool pinned = false;
        std::int64_t last_opened_at_ms = 0;
        std::string root_key;
        int active_session_count = 0;
        int total_session_count = 0;
        int pending_approval_count = 0;
    };

    std::map<std::string, CombinedEntry> combined;
    for (const PinnedEntry& p : reg.pinned) {
        if (reg.hidden.count(p.workspace_key) > 0) {
            continue;
        }
        CombinedEntry entry;
        entry.workspace_key = p.workspace_key;
        entry.display_name = p.display_name;
        entry.root_path = p.root_path;
        entry.identity_kind = p.identity_kind;
        entry.pinned = true;
        entry.last_opened_at_ms = p.last_opened_at_ms;
        if (!entry.root_path.empty()) {
            entry.root_key = platform::PathComparisonKey(platform::Utf8ToPath(entry.root_path));
        }
        combined[entry.workspace_key] = std::move(entry);
    }

    std::set<std::string> hidden_paths;
    if (!options_.workspaces_root.empty()) {
        std::string companions_prefix;
        if (!options_.state_root.empty()) {
            companions_prefix =
                platform::PathComparisonKey(options_.state_root / "companions");
            if (!companions_prefix.empty() && companions_prefix.back() != '/') {
                companions_prefix.push_back('/');
            }
        }
        const auto rooms = workspace::index::ScanRooms(options_.workspaces_root);
        for (const auto& room : rooms) {
            const auto& manifest = room.manifest;
            if (manifest.workspace_key.empty()) {
                continue;
            }
            const std::string room_root = PickRoomRootPath(manifest);
            if (reg.hidden.count(manifest.workspace_key) > 0) {
                if (!room_root.empty()) {
                    hidden_paths.insert(room_root);
                }
                continue;
            }
            auto it = combined.find(manifest.workspace_key);
            if (it == combined.end() && !companions_prefix.empty() && !room_root.empty()) {
                const std::string room_key =
                    platform::PathComparisonKey(platform::Utf8ToPath(room_root));
                if (room_key.rfind(companions_prefix, 0) == 0 ||
                    room_key + "/" == companions_prefix) {
                    continue;
                }
            }
            if (it == combined.end()) {
                CombinedEntry entry;
                entry.workspace_key = manifest.workspace_key;
                entry.display_name = manifest.display_name;
                entry.root_path = room_root;
                entry.identity_kind = manifest.identity_kind;
                entry.pinned = false;
                entry.last_opened_at_ms = manifest.last_opened_at_ms;
                if (!entry.root_path.empty()) {
                    entry.root_key =
                        platform::PathComparisonKey(platform::Utf8ToPath(entry.root_path));
                }
                combined[entry.workspace_key] = std::move(entry);
            } else {
                if (it->second.display_name.empty()) {
                    it->second.display_name = manifest.display_name;
                }
                if (it->second.root_path.empty()) {
                    it->second.root_path = room_root;
                    if (!it->second.root_path.empty()) {
                        it->second.root_key =
                            platform::PathComparisonKey(platform::Utf8ToPath(it->second.root_path));
                    }
                }
                if (it->second.identity_kind.empty()) {
                    it->second.identity_kind = manifest.identity_kind;
                }
                if (manifest.last_opened_at_ms > it->second.last_opened_at_ms) {
                    it->second.last_opened_at_ms = manifest.last_opened_at_ms;
                }
            }
        }
    }

    // Gather active threads & pending approvals snapshot outside registry lock.
    ActiveThreadsProvider provider = CopyActiveThreadsProvider();
    if (provider) {
        const nlohmann::json active_snapshot = provider();
        if (active_snapshot.is_object() && active_snapshot.contains("threads") &&
            active_snapshot["threads"].is_array()) {
            std::map<std::string, std::string> resolved_cwd_keys;
            for (const nlohmann::json& thread : active_snapshot["threads"]) {
                if (!thread.is_object()) {
                    continue;
                }
                const std::string cwd = ReadOptionalString(thread, "cwd");
                int pending_count = 0;
                if (thread.contains("pendingApprovals") && thread["pendingApprovals"].is_array()) {
                    pending_count = static_cast<int>(thread["pendingApprovals"].size());
                }
                if (cwd.empty()) {
                    continue;
                }
                const std::string thread_key =
                    platform::PathComparisonKey(platform::Utf8ToPath(cwd));
                CombinedEntry* best_match = nullptr;
                std::size_t best_len = 0;
                for (auto& [ws_key, entry] : combined) {
                    (void)ws_key;
                    if (PathKeyMatchesWorkspace(thread_key, entry.root_key) &&
                        entry.root_key.size() > best_len) {
                        best_match = &entry;
                        best_len = entry.root_key.size();
                    }
                }
                if (best_match == nullptr) {
                    auto cache_it = resolved_cwd_keys.find(cwd);
                    if (cache_it == resolved_cwd_keys.end()) {
                        auto resolved = workspace::ResolveWorkspaceIdentity(
                            platform::Utf8ToPath(cwd), options_.state_root);
                        const std::string key =
                            resolved.has_value()
                                ? resolved->workspace_key
                                : workspace::MakeFallbackIdentity(platform::Utf8ToPath(cwd))
                                      .workspace_key;
                        cache_it = resolved_cwd_keys.emplace(cwd, key).first;
                    }
                    auto entry_it = combined.find(cache_it->second);
                    if (entry_it != combined.end()) {
                        best_match = &entry_it->second;
                    }
                }
                if (best_match != nullptr) {
                    best_match->active_session_count += 1;
                    best_match->pending_approval_count += pending_count;
                }
            }
        }
    }

    std::vector<CombinedEntry> ordered;
    ordered.reserve(combined.size());
    for (auto& [key, entry] : combined) {
        (void)key;
        if (!options_.workspaces_root.empty()) {
            trajectory::SessionIndexQuery query;
            query.all_workspaces = false;
            query.current_workspace_key = entry.workspace_key;
            query.include_archived = true;
            const auto page =
                trajectory::QueryWorkspaceSessions(options_.workspaces_root, query);
            entry.total_session_count = static_cast<int>(page.total);
        }
        ordered.push_back(std::move(entry));
    }

    std::sort(ordered.begin(), ordered.end(), [](const CombinedEntry& a, const CombinedEntry& b) {
        if (a.pinned != b.pinned) {
            return a.pinned > b.pinned;
        }
        if (a.last_opened_at_ms != b.last_opened_at_ms) {
            return a.last_opened_at_ms > b.last_opened_at_ms;
        }
        if (a.display_name != b.display_name) {
            return a.display_name < b.display_name;
        }
        return a.workspace_key < b.workspace_key;
    });

    nlohmann::json result_list = nlohmann::json::array();
    for (const CombinedEntry& entry : ordered) {
        const GitProbeResult git = ProbeGitStatus(entry.root_path);
        result_list.push_back(nlohmann::json{
            {"workspaceKey", entry.workspace_key},
            {"displayName", entry.display_name},
            {"rootPath", entry.root_path},
            {"identityKind", entry.identity_kind},
            {"pinned", entry.pinned},
            {"lastOpenedAtMs", entry.last_opened_at_ms},
            {"branch", git.branch},
            {"dirtyCount", git.dirty_count},
            {"aheadCount", git.ahead_count},
            {"behindCount", git.behind_count},
            {"gitOk", git.git_ok},
            {"activeSessionCount", entry.active_session_count},
            {"totalSessionCount", entry.total_session_count},
            {"pendingApprovalCount", entry.pending_approval_count},
        });
    }
    nlohmann::json hidden_keys_json = nlohmann::json::array();
    for (const std::string& key : reg.hidden) {
        hidden_keys_json.push_back(key);
    }
    nlohmann::json hidden_paths_json = nlohmann::json::array();
    for (const std::string& path : hidden_paths) {
        hidden_paths_json.push_back(path);
    }
    return nlohmann::json{{"workspaces", std::move(result_list)},
                          {"hiddenWorkspaceKeys", std::move(hidden_keys_json)},
                          {"hiddenWorkspacePaths", std::move(hidden_paths_json)}};
}

nlohmann::json AssistantWorkspaceFace::HandleWorkspaceAdd(const nlohmann::json& params,
                                                          int& err_code,
                                                          std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/add: params must be an object";
        return nlohmann::json();
    }
    const std::string raw_path = ReadOptionalString(params, "path");
    if (raw_path.empty() || HasNul(raw_path) || !platform::IsValidUtf8(raw_path)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/add: path must be a non-empty valid UTF-8 string";
        return nlohmann::json();
    }
    const std::filesystem::path dir = platform::Utf8ToPath(raw_path);
    if (!dir.is_absolute()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/add: path must be absolute";
        return nlohmann::json();
    }
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || ec || !std::filesystem::is_directory(dir, ec) || ec) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/add: directory does not exist";
        return nlohmann::json();
    }

    const std::string requested_display_name = ReadOptionalString(params, "displayName");
    if (HasNul(requested_display_name) || !platform::IsValidUtf8(requested_display_name)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/add: displayName contains NUL or invalid UTF-8";
        return nlohmann::json();
    }

    const std::string root_path = NormalizeRootPath(dir);
    auto identity_res = workspace::ResolveWorkspaceIdentity(dir, options_.state_root);
    workspace::WorkspaceIdentity identity =
        identity_res.has_value() ? std::move(*identity_res)
                                 : workspace::MakeFallbackIdentity(dir);
    const std::int64_t now_ms = WallClockMs();

    if (!options_.workspaces_root.empty()) {
        auto opened = workspace::OpenOrRegisterWorkspace(options_.workspaces_root, identity, now_ms);
        if (!opened.has_value()) {
            err_code = app_server::kErrInternalError;
            err_msg = "workspace/add: failed to register workspace: " + opened.error();
            return nlohmann::json();
        }
    }

    std::string display_name = requested_display_name;
    if (display_name.empty()) {
        display_name = identity.display_name;
    }
    if (display_name.empty()) {
        display_name = platform::PathToUtf8(platform::Utf8ToPath(root_path).filename());
    }
    if (display_name.empty()) {
        display_name = root_path;
    }

    PinnedEntry saved_entry;
    saved_entry.workspace_key = identity.workspace_key;
    saved_entry.display_name = display_name;
    saved_entry.root_path = root_path;
    saved_entry.identity_kind = identity.identity_kind;
    saved_entry.last_opened_at_ms = now_ms;

    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        RegistryData reg;
        if (!LoadRegistryLocked(reg, err_msg)) {
            err_code = app_server::kErrInternalError;
            return nlohmann::json();
        }
        reg.hidden.erase(saved_entry.workspace_key);
        bool updated = false;
        for (PinnedEntry& existing : reg.pinned) {
            if (existing.workspace_key == saved_entry.workspace_key) {
                existing = saved_entry;
                updated = true;
                break;
            }
        }
        if (!updated) {
            reg.pinned.push_back(saved_entry);
        }
        if (!SaveRegistryLocked(reg, err_msg)) {
            err_code = app_server::kErrInternalError;
            return nlohmann::json();
        }
    }

    int total_session_count = 0;
    if (!options_.workspaces_root.empty()) {
        trajectory::SessionIndexQuery query;
        query.all_workspaces = false;
        query.current_workspace_key = saved_entry.workspace_key;
        query.include_archived = true;
        total_session_count = static_cast<int>(
            trajectory::QueryWorkspaceSessions(options_.workspaces_root, query).total);
    }

    int active_session_count = 0;
    int pending_approval_count = 0;
    ActiveThreadsProvider provider = CopyActiveThreadsProvider();
    if (provider) {
        const nlohmann::json active_snapshot = provider();
        const std::string root_key =
            platform::PathComparisonKey(platform::Utf8ToPath(saved_entry.root_path));
        if (active_snapshot.is_object() && active_snapshot.contains("threads") &&
            active_snapshot["threads"].is_array()) {
            for (const nlohmann::json& thread : active_snapshot["threads"]) {
                if (!thread.is_object()) {
                    continue;
                }
                const std::string cwd = ReadOptionalString(thread, "cwd");
                if (cwd.empty()) {
                    continue;
                }
                const std::string thread_key =
                    platform::PathComparisonKey(platform::Utf8ToPath(cwd));
                bool matches = PathKeyMatchesWorkspace(thread_key, root_key);
                if (!matches) {
                    auto resolved = workspace::ResolveWorkspaceIdentity(
                        platform::Utf8ToPath(cwd), options_.state_root);
                    const std::string key =
                        resolved.has_value()
                            ? resolved->workspace_key
                            : workspace::MakeFallbackIdentity(platform::Utf8ToPath(cwd))
                                  .workspace_key;
                    matches = (key == saved_entry.workspace_key);
                }
                if (matches) {
                    active_session_count += 1;
                    if (thread.contains("pendingApprovals") &&
                        thread["pendingApprovals"].is_array()) {
                        pending_approval_count +=
                            static_cast<int>(thread["pendingApprovals"].size());
                    }
                }
            }
        }
    }

    const GitProbeResult git = ProbeGitStatus(saved_entry.root_path);
    EmitEvent("workspace/updated",
              nlohmann::json{{"action", "add"}, {"workspaceKey", saved_entry.workspace_key}});

    return nlohmann::json{
        {"workspace",
         {{"workspaceKey", saved_entry.workspace_key},
          {"displayName", saved_entry.display_name},
          {"rootPath", saved_entry.root_path},
          {"identityKind", saved_entry.identity_kind},
          {"pinned", true},
          {"lastOpenedAtMs", saved_entry.last_opened_at_ms},
          {"branch", git.branch},
          {"dirtyCount", git.dirty_count},
          {"aheadCount", git.ahead_count},
          {"behindCount", git.behind_count},
          {"gitOk", git.git_ok},
          {"activeSessionCount", active_session_count},
          {"totalSessionCount", total_session_count},
          {"pendingApprovalCount", pending_approval_count}}}};
}

nlohmann::json AssistantWorkspaceFace::HandleWorkspaceRemove(const nlohmann::json& params,
                                                             int& err_code,
                                                             std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/remove: params must be an object";
        return nlohmann::json();
    }
    const std::string workspace_key = ReadOptionalString(params, "workspaceKey");
    if (workspace_key.empty() || HasNul(workspace_key)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/remove: workspaceKey is required";
        return nlohmann::json();
    }

    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        RegistryData reg;
        if (!LoadRegistryLocked(reg, err_msg)) {
            err_code = app_server::kErrInternalError;
            return nlohmann::json();
        }
        const auto old_size = reg.pinned.size();
        reg.pinned.erase(std::remove_if(reg.pinned.begin(), reg.pinned.end(),
                                        [&workspace_key](const PinnedEntry& entry) {
                                            return entry.workspace_key == workspace_key;
                                        }),
                         reg.pinned.end());
        const bool removed_pinned = (reg.pinned.size() != old_size);
        const bool inserted_hidden = reg.hidden.insert(workspace_key).second;
        if (removed_pinned || inserted_hidden) {
            removed = true;
            if (!SaveRegistryLocked(reg, err_msg)) {
                err_code = app_server::kErrInternalError;
                return nlohmann::json();
            }
        }
    }

    if (removed) {
        EmitEvent("workspace/updated",
                  nlohmann::json{{"action", "remove"}, {"workspaceKey", workspace_key}});
    }
    return nlohmann::json{{"ok", true}, {"workspaceKey", workspace_key}, {"removed", removed}};
}

nlohmann::json AssistantWorkspaceFace::HandleWorkspaceRename(const nlohmann::json& params,
                                                             int& err_code,
                                                             std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/rename: params must be an object";
        return nlohmann::json();
    }
    const std::string workspace_key = ReadOptionalString(params, "workspaceKey");
    if (workspace_key.empty() || HasNul(workspace_key) || !platform::IsValidUtf8(workspace_key)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/rename: workspaceKey is required";
        return nlohmann::json();
    }
    if (!params.contains("displayName") || !params["displayName"].is_string()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/rename: displayName must be a string";
        return nlohmann::json();
    }
    std::string requested = params["displayName"].get<std::string>();
    if (HasNul(requested) || !platform::IsValidUtf8(requested)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/rename: displayName contains NUL or invalid UTF-8";
        return nlohmann::json();
    }
    // Trim leading/trailing ASCII whitespace without mutating UTF-8 content.
    std::size_t start = 0;
    while (start < requested.size() &&
           std::isspace(static_cast<unsigned char>(requested[start])) != 0) {
        ++start;
    }
    std::size_t end = requested.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(requested[end - 1])) != 0) {
        --end;
    }
    std::string trimmed = requested.substr(start, end - start);
    if (trimmed.size() > 120) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/rename: displayName exceeds 120 bytes";
        return nlohmann::json();
    }

    PinnedEntry saved_entry;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(registry_mutex_);
        RegistryData reg;
        if (!LoadRegistryLocked(reg, err_msg)) {
            err_code = app_server::kErrInternalError;
            return nlohmann::json();
        }
        for (PinnedEntry& entry : reg.pinned) {
            if (entry.workspace_key == workspace_key) {
                found = true;
                if (trimmed.empty()) {
                    const std::string fallback_name =
                        platform::PathToUtf8(platform::Utf8ToPath(entry.root_path).filename());
                    entry.display_name =
                        fallback_name.empty() ? entry.root_path : fallback_name;
                } else {
                    entry.display_name = trimmed;
                }
                saved_entry = entry;
                break;
            }
        }
        if (found) {
            reg.hidden.erase(workspace_key);
            if (!SaveRegistryLocked(reg, err_msg)) {
                err_code = app_server::kErrInternalError;
                return nlohmann::json();
            }
        }
    }

    if (!found) {
        std::string resolved_key;
        std::string resolved_root;
        int resolve_err = 0;
        std::string resolve_msg;
        if (!ResolveWorkspaceRoot(params, "workspace/rename", resolved_key, resolved_root,
                                  resolve_err, resolve_msg) ||
            resolved_root.empty()) {
            err_code = app_server::kErrInvalidParams;
            err_msg = "workspace/rename: workspace not found";
            return nlohmann::json();
        }
        const std::filesystem::path dir = platform::Utf8ToPath(resolved_root);
        auto identity_res = workspace::ResolveWorkspaceIdentity(dir, options_.state_root);
        workspace::WorkspaceIdentity identity =
            identity_res.has_value() ? std::move(*identity_res)
                                     : workspace::MakeFallbackIdentity(dir);
        PinnedEntry new_entry;
        new_entry.workspace_key = workspace_key;
        new_entry.root_path = resolved_root;
        new_entry.identity_kind = identity.identity_kind;
        new_entry.last_opened_at_ms = WallClockMs();
        if (trimmed.empty()) {
            const std::string fallback_name = platform::PathToUtf8(dir.filename());
            new_entry.display_name =
                !identity.display_name.empty()
                    ? identity.display_name
                    : (fallback_name.empty() ? resolved_root : fallback_name);
        } else {
            new_entry.display_name = trimmed;
        }

        std::lock_guard<std::mutex> lock(registry_mutex_);
        RegistryData reg;
        if (!LoadRegistryLocked(reg, err_msg)) {
            err_code = app_server::kErrInternalError;
            return nlohmann::json();
        }
        reg.hidden.erase(workspace_key);
        bool updated_existing = false;
        for (PinnedEntry& entry : reg.pinned) {
            if (entry.workspace_key == workspace_key) {
                updated_existing = true;
                if (trimmed.empty()) {
                    const std::string fallback_name =
                        platform::PathToUtf8(platform::Utf8ToPath(entry.root_path).filename());
                    entry.display_name =
                        fallback_name.empty() ? entry.root_path : fallback_name;
                } else {
                    entry.display_name = trimmed;
                }
                saved_entry = entry;
                break;
            }
        }
        if (!updated_existing) {
            saved_entry = new_entry;
            reg.pinned.push_back(saved_entry);
        }
        if (!SaveRegistryLocked(reg, err_msg)) {
            err_code = app_server::kErrInternalError;
            return nlohmann::json();
        }
    }

    int total_session_count = 0;
    if (!options_.workspaces_root.empty()) {
        trajectory::SessionIndexQuery query;
        query.all_workspaces = false;
        query.current_workspace_key = saved_entry.workspace_key;
        query.include_archived = true;
        total_session_count = static_cast<int>(
            trajectory::QueryWorkspaceSessions(options_.workspaces_root, query).total);
    }

    int active_session_count = 0;
    int pending_approval_count = 0;
    ActiveThreadsProvider provider = CopyActiveThreadsProvider();
    if (provider) {
        const nlohmann::json active_snapshot = provider();
        const std::string root_key =
            platform::PathComparisonKey(platform::Utf8ToPath(saved_entry.root_path));
        if (active_snapshot.is_object() && active_snapshot.contains("threads") &&
            active_snapshot["threads"].is_array()) {
            for (const nlohmann::json& thread : active_snapshot["threads"]) {
                if (!thread.is_object()) continue;
                const std::string cwd = ReadOptionalString(thread, "cwd");
                if (cwd.empty()) continue;
                const std::string thread_key =
                    platform::PathComparisonKey(platform::Utf8ToPath(cwd));
                bool matches = PathKeyMatchesWorkspace(thread_key, root_key);
                if (!matches) {
                    auto resolved = workspace::ResolveWorkspaceIdentity(
                        platform::Utf8ToPath(cwd), options_.state_root);
                    const std::string key =
                        resolved.has_value()
                            ? resolved->workspace_key
                            : workspace::MakeFallbackIdentity(platform::Utf8ToPath(cwd))
                                  .workspace_key;
                    matches = (key == saved_entry.workspace_key);
                }
                if (matches) {
                    active_session_count += 1;
                    if (thread.contains("pendingApprovals") &&
                        thread["pendingApprovals"].is_array()) {
                        pending_approval_count +=
                            static_cast<int>(thread["pendingApprovals"].size());
                    }
                }
            }
        }
    }

    const GitProbeResult git = ProbeGitStatus(saved_entry.root_path);
    const nlohmann::json ws_json{
        {"workspaceKey", saved_entry.workspace_key},
        {"displayName", saved_entry.display_name},
        {"rootPath", saved_entry.root_path},
        {"identityKind", saved_entry.identity_kind},
        {"pinned", true},
        {"lastOpenedAtMs", saved_entry.last_opened_at_ms},
        {"branch", git.branch},
        {"dirtyCount", git.dirty_count},
        {"aheadCount", git.ahead_count},
        {"behindCount", git.behind_count},
        {"gitOk", git.git_ok},
        {"activeSessionCount", active_session_count},
        {"totalSessionCount", total_session_count},
        {"pendingApprovalCount", pending_approval_count},
    };
    EmitEvent("workspace/updated",
              nlohmann::json{{"action", "rename"},
                             {"workspaceKey", saved_entry.workspace_key},
                             {"workspace", ws_json}});
    return nlohmann::json{{"workspace", ws_json}};
}

bool AssistantWorkspaceFace::ResolveWorkspaceRoot(const nlohmann::json& params,
                                                  const char* method_name,
                                                  std::string& out_workspace_key,
                                                  std::string& out_root_path,
                                                  int& err_code,
                                                  std::string& err_msg) const {
    out_workspace_key = ReadOptionalString(params, "workspaceKey");
    std::string raw_path = ReadOptionalString(params, "rootPath");
    if (raw_path.empty()) {
        raw_path = ReadOptionalString(params, "path");
    }
    if (out_workspace_key.empty() && raw_path.empty()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = std::string(method_name) + ": workspaceKey or path is required";
        return false;
    }

    out_root_path.clear();
    if (!out_workspace_key.empty()) {
        RegistryData reg;
        {
            std::lock_guard<std::mutex> lock(registry_mutex_);
            if (!LoadRegistryLocked(reg, err_msg)) {
                err_code = app_server::kErrInternalError;
                return false;
            }
        }
        for (const PinnedEntry& entry : reg.pinned) {
            if (entry.workspace_key == out_workspace_key) {
                out_root_path = entry.root_path;
                break;
            }
        }
        if (out_root_path.empty() && !options_.workspaces_root.empty()) {
            const auto rooms = workspace::index::ScanRooms(options_.workspaces_root);
            for (const auto& room : rooms) {
                if (room.manifest.workspace_key == out_workspace_key) {
                    out_root_path = PickRoomRootPath(room.manifest);
                    break;
                }
            }
        }
        if (out_root_path.empty() && raw_path.empty()) {
            err_code = app_server::kErrInvalidParams;
            err_msg = std::string(method_name) + ": workspace not found: " + out_workspace_key;
            return false;
        }
    }

    if (out_root_path.empty()) {
        if (HasNul(raw_path) || !platform::IsValidUtf8(raw_path)) {
            err_code = app_server::kErrInvalidParams;
            err_msg = std::string(method_name) + ": path must be valid UTF-8 without NUL";
            return false;
        }
        const std::filesystem::path dir = platform::Utf8ToPath(raw_path);
        if (!dir.is_absolute()) {
            err_code = app_server::kErrInvalidParams;
            err_msg = std::string(method_name) + ": path must be absolute";
            return false;
        }
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec) || ec ||
            !std::filesystem::is_directory(dir, ec) || ec) {
            err_code = app_server::kErrInvalidParams;
            err_msg = std::string(method_name) + ": directory does not exist";
            return false;
        }
        out_root_path = NormalizeRootPath(dir);
        if (out_workspace_key.empty()) {
            auto identity_res = workspace::ResolveWorkspaceIdentity(dir, options_.state_root);
            out_workspace_key = identity_res.has_value()
                                    ? identity_res->workspace_key
                                    : workspace::MakeFallbackIdentity(dir).workspace_key;
        }
    }
    return true;
}

nlohmann::json AssistantWorkspaceFace::HandleWorkspaceInspect(const nlohmann::json& params,
                                                              int& err_code,
                                                              std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/inspect: params must be an object";
        return nlohmann::json();
    }
    std::string workspace_key;
    std::string root_path;
    if (!ResolveWorkspaceRoot(params, "workspace/inspect", workspace_key, root_path, err_code,
                              err_msg)) {
        return nlohmann::json();
    }

    const GitProbeResult git = ProbeGitStatus(root_path);
    return nlohmann::json{
        {"workspaceKey", workspace_key},
        {"rootPath", root_path},
        {"gitOk", git.git_ok},
        {"branch", git.branch},
        {"aheadCount", git.ahead_count},
        {"behindCount", git.behind_count},
        {"dirtyCount", git.dirty_count},
        {"files", GitProbeToFilesJson(git)},
    };
}

namespace {

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool ShouldSkipWalkDir(std::string_view name) {
    return name == ".git" || name == "node_modules" || name == "build" || name == "dist" ||
           name == "target" || name == ".next" || name == ".nuxt" || name == ".turbo" ||
           name == ".cache" || name == "__pycache__" || name == ".venv" || name == "venv" ||
           name == ".lubancode";
}

// Returns match score > 0 when rel_path matches query_lower; 0 if not matched.
int ScoreWorkspaceFileMatch(const std::string& rel_path, const std::string& query_lower) {
    if (query_lower.empty()) {
        return 1;
    }
    const std::string path_lower = ToLowerAscii(rel_path);
    const std::size_t slash = path_lower.rfind('/');
    const std::string_view base_lower =
        slash == std::string::npos ? std::string_view(path_lower)
                                   : std::string_view(path_lower).substr(slash + 1);
    if (base_lower == query_lower) {
        return 100;
    }
    if (base_lower.rfind(query_lower, 0) == 0) {
        return 85;
    }
    if (base_lower.find(query_lower) != std::string_view::npos) {
        return 70;
    }
    if (path_lower.rfind(query_lower, 0) == 0) {
        return 60;
    }
    if (path_lower.find(query_lower) != std::string::npos) {
        return 45;
    }
    // Subsequence match for quick fuzzy typing (e.g. "spane" -> "StudioPane.tsx")
    std::size_t qi = 0;
    for (char ch : path_lower) {
        if (ch == query_lower[qi]) {
            ++qi;
            if (qi == query_lower.size()) {
                return 20;
            }
        }
    }
    return 0;
}

bool IsPathWithinRoot(const std::filesystem::path& root_canonical,
                      const std::filesystem::path& candidate_canonical) {
    auto r_it = root_canonical.begin();
    auto c_it = candidate_canonical.begin();
    for (; r_it != root_canonical.end(); ++r_it, ++c_it) {
        if (c_it == candidate_canonical.end() || *r_it != *c_it) {
            return false;
        }
    }
    return true;
}

}  // namespace

nlohmann::json AssistantWorkspaceFace::HandleWorkspaceFiles(const nlohmann::json& params,
                                                            int& err_code,
                                                            std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/files: params must be an object";
        return nlohmann::json();
    }
    std::string workspace_key;
    std::string root_path;
    if (!ResolveWorkspaceRoot(params, "workspace/files", workspace_key, root_path, err_code,
                              err_msg)) {
        return nlohmann::json();
    }

    const std::string query = ReadOptionalString(params, "query");
    const std::string query_lower = ToLowerAscii(query);
    int limit = 200;
    if (params.contains("limit") && params["limit"].is_number_integer()) {
        limit = std::clamp(params["limit"].get<int>(), 1, 500);
    }

    std::vector<std::string> raw_files;
    constexpr std::size_t kMaxScannedFiles = 15000;
    constexpr std::size_t kMaxGitLsBytes = 2 * 1024 * 1024;
    const platform::ProcessResult git_ls = platform::RunProcess(
        {"git", "-C", root_path, "--no-optional-locks", "ls-files", "-z", "--cached", "--others",
         "--exclude-standard"},
        kGitProbeTimeoutMs, {}, kMaxGitLsBytes);
    if (!git_ls.spawn_failed && !git_ls.timed_out && !git_ls.cancelled && git_ls.exit_code == 0 &&
        !git_ls.output.empty()) {
        std::size_t start = 0;
        while (start < git_ls.output.size() && raw_files.size() < kMaxScannedFiles) {
            std::size_t end = git_ls.output.find('\0', start);
            if (end == std::string::npos) {
                end = git_ls.output.size();
            }
            if (end > start) {
                std::string rel =
                    platform::SanitizeExternalText(git_ls.output.substr(start, end - start));
                std::replace(rel.begin(), rel.end(), '\\', '/');
                if (!rel.empty()) {
                    raw_files.push_back(std::move(rel));
                }
            }
            start = end + 1;
        }
    } else {
        const std::filesystem::path root_dir = platform::Utf8ToPath(root_path);
        std::error_code ec;
        std::filesystem::recursive_directory_iterator it(
            root_dir, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::recursive_directory_iterator end_it;
        while (!ec && it != end_it && raw_files.size() < kMaxScannedFiles) {
            const std::filesystem::path entry_path = it->path();
            const std::string name = platform::PathToUtf8(entry_path.filename());
            std::error_code sym_ec;
            const auto sym_st = it->symlink_status(sym_ec);
            if (sym_ec || std::filesystem::is_symlink(sym_st)) {
                it.disable_recursion_pending();
                it.increment(ec);
                continue;
            }
            if (std::filesystem::is_directory(sym_st)) {
                if (ShouldSkipWalkDir(name)) {
                    it.disable_recursion_pending();
                }
                it.increment(ec);
                continue;
            }
            if (std::filesystem::is_regular_file(sym_st)) {
                std::error_code rel_ec;
                const auto rel_p = std::filesystem::relative(entry_path, root_dir, rel_ec);
                if (!rel_ec && !rel_p.empty()) {
                    std::string rel = platform::PathToUtf8(rel_p);
                    std::replace(rel.begin(), rel.end(), '\\', '/');
                    if (!rel.empty()) {
                        raw_files.push_back(std::move(rel));
                    }
                }
            }
            it.increment(ec);
        }
    }

    struct ScoredFile {
        int score = 0;
        std::string path;
    };
    std::vector<ScoredFile> matched;
    matched.reserve(std::min<std::size_t>(raw_files.size(), 1024));
    for (std::string& rel : raw_files) {
        const int score = ScoreWorkspaceFileMatch(rel, query_lower);
        if (score > 0) {
            matched.push_back(ScoredFile{score, std::move(rel)});
        }
    }
    std::sort(matched.begin(), matched.end(), [](const ScoredFile& a, const ScoredFile& b) {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        if (a.path.size() != b.path.size()) {
            return a.path.size() < b.path.size();
        }
        return a.path < b.path;
    });

    const std::size_t total_matched = matched.size();
    const std::filesystem::path root_dir = platform::Utf8ToPath(root_path);
    nlohmann::json files_json = nlohmann::json::array();
    const std::size_t take = std::min<std::size_t>(matched.size(), static_cast<std::size_t>(limit));
    for (std::size_t i = 0; i < take; ++i) {
        std::error_code sz_ec;
        const auto full_p = root_dir / platform::Utf8ToPath(matched[i].path);
        const auto fsize = std::filesystem::file_size(full_p, sz_ec);
        files_json.push_back(nlohmann::json{
            {"path", matched[i].path},
            {"sizeBytes", sz_ec ? std::uint64_t{0} : static_cast<std::uint64_t>(fsize)},
        });
    }

    return nlohmann::json{
        {"workspaceKey", workspace_key},
        {"rootPath", root_path},
        {"totalMatched", total_matched},
        {"files", std::move(files_json)},
    };
}

nlohmann::json AssistantWorkspaceFace::HandleWorkspaceFileRead(const nlohmann::json& params,
                                                               int& err_code,
                                                               std::string& err_msg) {
    err_code = 0;
    err_msg.clear();
    if (!params.is_object()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/file/read: params must be an object";
        return nlohmann::json();
    }
    const std::string file_path_str = ReadOptionalString(params, "filePath");
    if (file_path_str.empty() || HasNul(file_path_str) || !platform::IsValidUtf8(file_path_str)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/file/read: filePath is required";
        return nlohmann::json();
    }

    std::string workspace_key;
    std::string root_path;
    if (!ResolveWorkspaceRoot(params, "workspace/file/read", workspace_key, root_path, err_code,
                              err_msg)) {
        return nlohmann::json();
    }

    std::size_t max_bytes = 32 * 1024;
    if (params.contains("maxBytes") && params["maxBytes"].is_number_integer()) {
        const int req_max = params["maxBytes"].get<int>();
        if (req_max > 0) {
            max_bytes = static_cast<std::size_t>(std::clamp(req_max, 512, 128 * 1024));
        }
    }

    std::error_code ec;
    const std::filesystem::path root_dir = platform::Utf8ToPath(root_path);
    const std::filesystem::path root_canonical = std::filesystem::weakly_canonical(root_dir, ec);
    if (ec || root_canonical.empty()) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/file/read: invalid workspace root";
        return nlohmann::json();
    }

    const std::filesystem::path input_path = platform::Utf8ToPath(file_path_str);
    const std::filesystem::path candidate =
        input_path.is_absolute() ? input_path : (root_canonical / input_path);
    const std::filesystem::path candidate_canonical =
        std::filesystem::weakly_canonical(candidate, ec);
    if (ec || candidate_canonical.empty() || !IsPathWithinRoot(root_canonical, candidate_canonical)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/file/read: filePath must stay within workspace root";
        return nlohmann::json();
    }
    if (!std::filesystem::exists(candidate_canonical, ec) || ec ||
        !std::filesystem::is_regular_file(candidate_canonical, ec) || ec) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/file/read: file not found";
        return nlohmann::json();
    }
    if (!platform::RejectReparsePoint(candidate_canonical)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/file/read: symlink or reparse point rejected";
        return nlohmann::json();
    }

    const auto total_size = std::filesystem::file_size(candidate_canonical, ec);
    if (ec) {
        err_code = app_server::kErrInternalError;
        err_msg = "workspace/file/read: failed to stat file";
        return nlohmann::json();
    }

    std::ifstream in(candidate_canonical, std::ios::binary);
    if (!in) {
        err_code = app_server::kErrInternalError;
        err_msg = "workspace/file/read: failed to open file";
        return nlohmann::json();
    }
    std::string content(std::min<std::uintmax_t>(total_size, max_bytes), '\0');
    if (!content.empty()) {
        in.read(content.data(), static_cast<std::streamsize>(content.size()));
        const auto got = in.gcount();
        content.resize(got > 0 ? static_cast<std::size_t>(got) : 0);
    }
    if (HasNul(content)) {
        err_code = app_server::kErrInvalidParams;
        err_msg = "workspace/file/read: binary file is not supported as text attachment";
        return nlohmann::json();
    }

    const bool truncated = total_size > content.size();
    if (truncated && !content.empty()) {
        // Trim any trailing incomplete UTF-8 multibyte sequence at truncation boundary
        std::size_t cut = content.size();
        while (cut > 0 && (content.size() - cut) < 4 &&
               (static_cast<unsigned char>(content[cut - 1]) & 0xC0u) == 0x80u) {
            --cut;
        }
        if (cut > 0 && (static_cast<unsigned char>(content[cut - 1]) & 0x80u) != 0) {
            const unsigned char lead = static_cast<unsigned char>(content[cut - 1]);
            std::size_t expected_len = 1;
            if ((lead & 0xE0u) == 0xC0u) expected_len = 2;
            else if ((lead & 0xF0u) == 0xE0u) expected_len = 3;
            else if ((lead & 0xF8u) == 0xF0u) expected_len = 4;
            if (content.size() - (cut - 1) < expected_len) {
                content.resize(cut - 1);
            }
        }
    }
    content = platform::SanitizeExternalText(content);

    std::error_code rel_ec;
    std::string rel_utf8 = file_path_str;
    const auto rel_p = std::filesystem::relative(candidate_canonical, root_canonical, rel_ec);
    if (!rel_ec && !rel_p.empty()) {
        rel_utf8 = platform::PathToUtf8(rel_p);
        std::replace(rel_utf8.begin(), rel_utf8.end(), '\\', '/');
    }

    return nlohmann::json{
        {"workspaceKey", workspace_key},
        {"rootPath", root_path},
        {"path", rel_utf8},
        {"sizeBytes", static_cast<std::uint64_t>(total_size)},
        {"truncated", truncated},
        {"content", std::move(content)},
    };
}

void RegisterAssistantWorkspaceMethods(app_server::Dispatcher& dispatcher,
                                       const std::shared_ptr<AssistantWorkspaceFace>& face) {
    const auto wrap = [face](auto method_fn) -> app_server::MethodHandler {
        return [face, method_fn](const app_server::IncomingRequest& request,
                                 app_server::DispatchContext&)
                   -> std::optional<nlohmann::json> {
            if (face == nullptr) {
                return app_server::MakeError(request.id, app_server::kErrInternalError,
                                             "workspace face unavailable");
            }
            int err_code = 0;
            std::string err_msg;
            nlohmann::json result = (face.get()->*method_fn)(request.params, err_code, err_msg);
            if (err_code != 0) {
                return app_server::MakeError(request.id, err_code, err_msg);
            }
            return app_server::MakeResult(request.id, std::move(result));
        };
    };

    dispatcher.RegisterMethod("workspace/list", wrap(&AssistantWorkspaceFace::HandleWorkspaceList));
    dispatcher.RegisterMethod("workspace/add", wrap(&AssistantWorkspaceFace::HandleWorkspaceAdd));
    dispatcher.RegisterMethod("workspace/remove",
                              wrap(&AssistantWorkspaceFace::HandleWorkspaceRemove));
    dispatcher.RegisterMethod("workspace/rename",
                              wrap(&AssistantWorkspaceFace::HandleWorkspaceRename));
    dispatcher.RegisterMethod("workspace/inspect",
                              wrap(&AssistantWorkspaceFace::HandleWorkspaceInspect));
    dispatcher.RegisterMethod("workspace/files",
                              wrap(&AssistantWorkspaceFace::HandleWorkspaceFiles));
    dispatcher.RegisterMethod("workspace/file/read",
                              wrap(&AssistantWorkspaceFace::HandleWorkspaceFileRead));
}

}  // namespace lubancode::app
