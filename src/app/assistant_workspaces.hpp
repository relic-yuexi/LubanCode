// Multi-project workspace facade for Assistant / Studio mode.
//
// Combines explicitly pinned workspaces persisted in
// <profile_dir>/studio_workspaces.json with discovered workspace rooms under
// <workspaces_root>, enriches each entry with live active-session / pending-
// approval counts, total session counts from trajectory::QueryWorkspaceSessions,
// and bounded non-shell Git status probes.
//
// Boundary rule: never #include <lubancore/*.hpp>.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace lubancode::app_server {
class Dispatcher;
}

namespace lubancode::app {

class AssistantWorkspaceFace {
public:
    using EventSink = std::function<void(const std::string& method, const nlohmann::json& params)>;
    using ActiveThreadsProvider = std::function<nlohmann::json()>;

    struct Options {
        std::filesystem::path workspaces_root;
        std::filesystem::path state_root;
        std::filesystem::path profile_dir;
        EventSink event_sink;
        ActiveThreadsProvider active_threads_provider;
    };

    explicit AssistantWorkspaceFace(Options options);

    void SetEventSink(EventSink sink);
    void SetActiveThreadsProvider(ActiveThreadsProvider provider);

    // workspace/list: combines pinned entries + discovered rooms, session
    // counts, pending approval counts, and Git status summaries.
    nlohmann::json HandleWorkspaceList(const nlohmann::json& params, int& err_code,
                                       std::string& err_msg);

    // workspace/add: pins an existing absolute directory, resolves workspace
    // identity, opens/registers it under workspaces_root, saves pin registry,
    // emits workspace/updated, and returns { workspace: <entry> }.
    nlohmann::json HandleWorkspaceAdd(const nlohmann::json& params, int& err_code,
                                      std::string& err_msg);

    // workspace/remove: unpins workspaceKey and hides discovered rooms without
    // deleting user project files or trajectory history. Emits workspace/updated.
    nlohmann::json HandleWorkspaceRemove(const nlohmann::json& params, int& err_code,
                                         std::string& err_msg);

    // workspace/rename: updates only the UI displayName in studio_workspaces.json
    // without touching or renaming the directory on disk. Emits workspace/updated
    // with the updated workspace summary object.
    nlohmann::json HandleWorkspaceRename(const nlohmann::json& params, int& err_code,
                                         std::string& err_msg);

    // workspace/inspect: runs bounded non-shell Git status probe for a
    // workspaceKey or path and returns detailed file status entries.
    nlohmann::json HandleWorkspaceInspect(const nlohmann::json& params, int& err_code,
                                          std::string& err_msg);

    // workspace/files: lists non-ignored files in a workspace (git ls-files or
    // bounded directory walk) with optional query filtering for @-file picker.
    nlohmann::json HandleWorkspaceFiles(const nlohmann::json& params, int& err_code,
                                        std::string& err_msg);

    // workspace/file/read: bounded UTF-8 text preview read for a file inside
    // a workspace root (rejects path traversal, symlinks/reparse points, and NUL).
    nlohmann::json HandleWorkspaceFileRead(const nlohmann::json& params, int& err_code,
                                           std::string& err_msg);

private:
    struct PinnedEntry {
        std::string workspace_key;
        std::string display_name;
        std::string root_path;
        std::string identity_kind;
        std::int64_t last_opened_at_ms = 0;
    };

    struct RegistryData {
        std::vector<PinnedEntry> pinned;
        std::set<std::string> hidden;
    };

    struct GitFileStatus {
        std::string status;
        std::string path;
        bool staged = false;
        bool unstaged = false;
    };

    struct GitProbeResult {
        bool git_ok = false;
        std::string branch;
        int ahead_count = 0;
        int behind_count = 0;
        int dirty_count = 0;
        std::vector<GitFileStatus> files;
    };

    std::filesystem::path RegistryPath() const;
    bool LoadRegistryLocked(RegistryData& out, std::string& err_msg) const;
    bool SaveRegistryLocked(const RegistryData& data, std::string& err_msg) const;
    bool ResolveWorkspaceRoot(const nlohmann::json& params, const char* method_name,
                              std::string& out_workspace_key, std::string& out_root_path,
                              int& err_code, std::string& err_msg) const;

    EventSink CopyEventSink() const;
    ActiveThreadsProvider CopyActiveThreadsProvider() const;
    void EmitEvent(const std::string& method, const nlohmann::json& params) const;

    static GitProbeResult ProbeGitStatus(const std::string& root_path);
    static nlohmann::json GitProbeToFilesJson(const GitProbeResult& probe);

    Options options_;
    mutable std::mutex callback_mutex_;
    mutable std::mutex registry_mutex_;
};

// Registers workspace/list, workspace/add, workspace/remove, workspace/inspect,
// workspace/files, workspace/file/read on dispatcher (assistant/studio mode).
void RegisterAssistantWorkspaceMethods(app_server::Dispatcher& dispatcher,
                                       const std::shared_ptr<AssistantWorkspaceFace>& face);

}  // namespace lubancode::app
