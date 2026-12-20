// Real AgentLoop-backed turn executor for distributed execution nodes.
//
// Invariants:
//   - Isolates per-session working directories via SessionCwdTool path/cwd
//     rewriting without ever calling process-global chdir().
//   - Persists V3 trajectory sessions under <state_dir>/workspaces and maps
//     remote_session_id -> { trajectorySessionId, projectPath } atomically in
//     <state_dir>/node_sessions.json for multi-turn history and across-restart
//     resume.
//   - Fails closed for tools requiring confirmation when allow_unattended_tools
//     is false and no approval_handler is configured (or handler denies).
//   - Destroys Agent before its borrowed ToolRegistry, Backend, and SessionService.
//
// Boundary rule: never #include <lubancore/*.hpp>.
#pragma once

#include <atomic>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "config/config.hpp"
#include "remote/node_runtime.hpp"
#include "tools/tool.hpp"

namespace lubancode::api {
class Backend;
}

namespace lubancode::tools {
class IRipgrepRunner;
class ToolRegistry;
}

namespace lubancode::app {

// Builds a ToolRegistry containing the local builtin tools (read_file,
// write_file, edit_file, search, run_command) wrapped with SessionCwdTool so
// relative paths and command cwd resolve against cwd_utf8 without calling
// process-global chdir(). Constructs a BundledRipgrepRunner when search_runner
// is null.
std::unique_ptr<tools::ToolRegistry> BuildSessionCwdToolRegistry(
    const std::string& cwd_utf8,
    std::shared_ptr<tools::IRipgrepRunner> search_runner = nullptr);

class NodeAgentTurnExecutor {
public:
    using ApprovalCallback = std::function<bool(
        const std::string& session_id,
        const std::string& tool_use_id,
        const std::string& tool_name,
        tools::ApprovalClass approval_class,
        const nlohmann::json& input,
        std::string& out_denial_text)>;

    struct Options {
        std::filesystem::path state_dir;
        std::optional<config::Config> config_override;
        std::function<std::unique_ptr<api::Backend>()> backend_factory;
        std::shared_ptr<tools::IRipgrepRunner> search_runner;
        bool allow_unattended_tools = false;
        int max_steps_per_turn = 32;
        std::string lubancode_version;
        ApprovalCallback approval_handler;
    };

    explicit NodeAgentTurnExecutor(Options options);
    ~NodeAgentTurnExecutor();

    NodeAgentTurnExecutor(const NodeAgentTurnExecutor&) = delete;
    NodeAgentTurnExecutor& operator=(const NodeAgentTurnExecutor&) = delete;
    NodeAgentTurnExecutor(NodeAgentTurnExecutor&&) = delete;
    NodeAgentTurnExecutor& operator=(NodeAgentTurnExecutor&&) = delete;

    std::expected<remote::TurnExecutionResult, std::string> ExecuteTurn(
        const remote::TurnExecutionRequest& req);
    std::expected<void, std::string> CancelTurn(
        std::string_view session_id, std::string_view turn_id);

    std::size_t live_session_count() const;
    std::optional<std::string> GetTrajectorySessionId(
        std::string_view remote_session_id) const;

private:
    struct LiveSession;

    struct PersistedSessionEntry {
        std::string trajectory_session_id;
        std::string project_path;
    };

    std::filesystem::path SessionMapPath() const;
    std::expected<std::map<std::string, PersistedSessionEntry>, std::string>
    LoadSessionMapLocked() const;
    std::expected<void, std::string> SaveSessionMapLocked(
        const std::map<std::string, PersistedSessionEntry>& entries) const;

    std::expected<std::shared_ptr<LiveSession>, std::string> GetOrOpenSession(
        const remote::TurnExecutionRequest& req);

    Options options_;
    mutable std::mutex sessions_mutex_;
    std::map<std::string, std::shared_ptr<LiveSession>, std::less<>> sessions_;
    mutable std::mutex session_map_mutex_;
    mutable std::mutex active_turns_mutex_;
    std::map<std::pair<std::string, std::string>, std::shared_ptr<std::atomic<bool>>> active_turns_;
};

}  // namespace lubancode::app
