#include "app/node_turn_executor.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <variant>
#include <vector>

#include "agent/agent.hpp"
#include "agent/loop.hpp"
#include "agent/prompts.hpp"
#include "api/backend.hpp"
#include "api/types.hpp"
#include "app/version.hpp"
#include "platform/atomic_write.hpp"
#include "platform/bounded_read.hpp"
#include "platform/paths.hpp"
#include "platform/secure_file.hpp"
#include "platform/text_encoding.hpp"
#include "runtime/assembly/backend.hpp"
#include "runtime/assembly/builtin_tools.hpp"
#include "runtime/id_authority.hpp"
#include "runtime/scoped_turn_bindings.hpp"
#include "runtime/session_service.hpp"
#include "runtime/tool_trace_hub.hpp"
#include "runtime/trajectory_session.hpp"
#include "runtime/trajectory_turn_bridge.hpp"
#include "runtime/turn_event_adapter.hpp"
#include "tools/path_utils.hpp"
#include "tools/registry.hpp"
#include "tools/search_ripgrep.hpp"
#include "trajectory/canonical_json.hpp"
#include "workspace/identity.hpp"

namespace lubancode::app {
namespace {

constexpr std::string_view kNodeSessionsFileName = "node_sessions.json";
constexpr std::string_view kNodeSessionsSchema = "lubancore.remote.node-sessions.v1";
constexpr std::size_t kMaxNodeSessionsBytes = 4 * 1024 * 1024;
constexpr std::array<const char*, 5> kLocalToolNames = {
    "read_file",
    "write_file",
    "edit_file",
    "search",
    "run_command",
};

bool JsonStrEq(const nlohmann::json& value, std::string_view expected) noexcept {
    return value.is_string() && value.get_ref<const std::string&>() == expected;
}

bool HasNul(std::string_view value) noexcept {
    return value.find('\0') != std::string_view::npos;
}

// Wraps a local builtin tool so relative file/search paths and command cwd
// resolve against the session's project_path without mutating process cwd.
// Mirrors LocalTool in src/sdk/adapters.cpp.
class SessionCwdTool final : public tools::Tool {
public:
    SessionCwdTool(std::unique_ptr<tools::Tool> inner, std::string cwd)
        : inner_(std::move(inner)), cwd_(std::move(cwd)) {}

    std::string name() const override { return inner_->name(); }

    std::string description() const override {
        return name() == "run_command"
                   ? "Run a foreground command in the session cwd. Background jobs are unavailable."
                   : inner_->description();
    }

    nlohmann::json input_schema() const override {
        auto schema = inner_->input_schema();
        if (name() == "run_command" && schema.is_object() &&
            schema.contains("properties") && schema["properties"].is_object()) {
            schema["properties"].erase("run_in_background");
            schema["properties"].erase("max_runtime_ms");
        }
        return schema;
    }

    bool needs_confirm() const override { return inner_->needs_confirm(); }
    tools::ApprovalClass approval_class() const override { return inner_->approval_class(); }
    tools::EffectClass effect_class() const override { return inner_->effect_class(); }
    tools::Idempotency idempotency() const override { return inner_->idempotency(); }
    tools::RecoveryCapability recovery_capability() const override {
        return inner_->recovery_capability();
    }

    tools::Tool::Result execute(const nlohmann::json& input) override {
        return execute(input, {});
    }

    tools::Tool::Result execute(const nlohmann::json& input,
                                const tools::ToolExecutionContext& context) override {
        if (name() == "web_fetch") {
            return inner_->execute(input, context);
        }
        auto effective = input;
        const bool command = name() == "run_command";
        const bool search = name() == "search";
        if (search) {
            if (!input.is_object()) {
                return tools::Tool::Result::Error("node.tool.invalid_input: expected object");
            }
            const auto path = input.find("path");
            if (path != input.end() && !path->is_null() && !path->is_string()) {
                return tools::Tool::Result::Error(
                    "node.tool.invalid_path: expected string or null");
            }
            for (const char* field : {"mode", "pattern", "glob"}) {
                const auto value = input.find(field);
                if (value == input.end() || value->is_null()) {
                    continue;
                }
                if (!value->is_string()) {
                    return tools::Tool::Result::Error(
                        "node.tool.invalid_input: expected string");
                }
                const auto text = value->get<std::string>();
                if (HasNul(text) || !platform::IsValidUtf8(text)) {
                    return tools::Tool::Result::Error(
                        "node.tool.invalid_input: NUL or invalid UTF-8");
                }
            }
            if (path == input.end() || path->is_null() || JsonStrEq(*path, "")) {
                effective["path"] = cwd_;
            }
        }
        if (command) {
            if (!input.is_object()) {
                return tools::Tool::Result::Error("node.tool.invalid_input");
            }
            if (input.contains("run_in_background") && input.at("run_in_background") != false) {
                return tools::Tool::Result::Error("node.tool.detached_unsupported");
            }
        }
        const char* key = command ? "cwd" : "path";
        if (effective.is_object() && effective.contains(key) && effective.at(key).is_string()) {
            const auto value = effective.at(key).get<std::string>();
            if (HasNul(value)) {
                return tools::Tool::Result::Error("node.tool.invalid_path: NUL");
            }
            if (search && !platform::IsValidUtf8(value)) {
                return tools::Tool::Result::Error("node.tool.invalid_path: invalid UTF-8");
            }
            auto path = tools::Utf8ToPath(value);
            if (path.is_relative()) {
                effective[key] = tools::PathToUtf8(tools::Utf8ToPath(cwd_) / path);
            }
        } else if (command && effective.is_object() && !effective.contains(key)) {
            effective[key] = cwd_;
        }
        if (command && effective.is_object() && effective.contains(key) &&
            (effective.at(key).is_null() || JsonStrEq(effective.at(key), ""))) {
            effective[key] = cwd_;
        }
        return inner_->execute(effective, context);
    }

private:
    std::unique_ptr<tools::Tool> inner_;
    std::string cwd_;
};

std::string ExtractLastAssistantText(const std::vector<api::Message>& history,
                                     std::size_t start_index) {
    for (std::size_t i = history.size(); i > start_index; --i) {
        const auto& msg = history[i - 1];
        if (msg.role != api::Role::Assistant) {
            continue;
        }
        std::string text;
        for (const auto& block : msg.content) {
            if (const auto* tb = std::get_if<api::TextBlock>(&block)) {
                text += tb->text;
            }
        }
        return text;
    }
    return {};
}

struct ScopeExit {
    std::function<void()> fn;
    ~ScopeExit() {
        if (fn) {
            fn();
        }
    }
};

}  // namespace

std::unique_ptr<tools::ToolRegistry> BuildSessionCwdToolRegistry(
    const std::string& cwd_utf8,
    std::shared_ptr<tools::IRipgrepRunner> search_runner) {
    if (!search_runner) {
        search_runner = std::make_shared<tools::BundledRipgrepRunner>();
    }
    auto registry = std::make_unique<tools::ToolRegistry>();
    for (const char* tool_name : kLocalToolNames) {
        auto tool = runtime::assembly::CreateLocalTool(tool_name, search_runner);
        if (tool != nullptr) {
            registry->Register(
                std::make_unique<SessionCwdTool>(std::move(tool), cwd_utf8));
        }
    }
    return registry;
}

struct NodeAgentTurnExecutor::LiveSession {
    std::mutex mutex;
    std::string trajectory_session_id;
    std::string project_path;
    std::string wire_name;
    // Member order ensures destruction tears down agent before its borrowed
    // registry, backend, and session service.
    std::unique_ptr<runtime::SessionService> service;
    std::unique_ptr<api::Backend> backend;
    std::unique_ptr<tools::ToolRegistry> registry;
    std::unique_ptr<agent::Agent> agent;
};

NodeAgentTurnExecutor::NodeAgentTurnExecutor(Options options)
    : options_(std::move(options)) {
    if (!options_.search_runner) {
        options_.search_runner = std::make_shared<tools::BundledRipgrepRunner>();
    }
    if (options_.lubancode_version.empty()) {
        options_.lubancode_version = std::string(kVersion);
    }
}

NodeAgentTurnExecutor::~NodeAgentTurnExecutor() {
    std::map<std::string, std::shared_ptr<LiveSession>, std::less<>> closing;
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        closing.swap(sessions_);
    }
    for (auto& [session_id, live] : closing) {
        (void)session_id;
        if (!live) {
            continue;
        }
        std::lock_guard<std::mutex> s_lock(live->mutex);
        live->agent.reset();
        live->registry.reset();
        live->backend.reset();
        if (live->service) {
            (void)live->service->Close("node_shutdown");
            live->service.reset();
        }
    }
}

std::filesystem::path NodeAgentTurnExecutor::SessionMapPath() const {
    return options_.state_dir / platform::Utf8ToPath(std::string(kNodeSessionsFileName));
}

std::expected<std::map<std::string, NodeAgentTurnExecutor::PersistedSessionEntry>, std::string>
NodeAgentTurnExecutor::LoadSessionMapLocked() const {
    std::map<std::string, PersistedSessionEntry> out;
    const auto path = SessionMapPath();
    std::error_code ec;
    if (!std::filesystem::exists(std::filesystem::symlink_status(path, ec))) {
        return out;
    }
    if (!platform::RejectReparsePoint(path)) {
        return std::unexpected("node_turn_executor.session_map_reparse_rejected");
    }
    auto bytes = platform::ReadBoundedRegularFile(platform::FileIoPath(path), kMaxNodeSessionsBytes);
    if (!bytes) {
        return std::unexpected("node_turn_executor.session_map_read_failed");
    }
    if (HasNul(*bytes) || !platform::IsValidUtf8(*bytes)) {
        return std::unexpected("node_turn_executor.session_map_invalid_utf8");
    }
    const auto root = nlohmann::json::parse(*bytes, nullptr, false);
    if (root.is_discarded() || !root.is_object() ||
        root.value("schema", std::string{}) != kNodeSessionsSchema) {
        return std::unexpected("node_turn_executor.session_map_corrupt");
    }
    const auto sessions_it = root.find("sessions");
    if (sessions_it == root.end() || !sessions_it->is_object()) {
        return out;
    }
    for (const auto& [remote_id, val] : sessions_it->items()) {
        if (!val.is_object()) {
            return std::unexpected("node_turn_executor.session_map_corrupt");
        }
        PersistedSessionEntry entry;
        entry.trajectory_session_id = val.value("trajectorySessionId", std::string{});
        entry.project_path = val.value("projectPath", std::string{});
        if (!entry.trajectory_session_id.empty()) {
            out.emplace(remote_id, std::move(entry));
        }
    }
    return out;
}

std::expected<void, std::string> NodeAgentTurnExecutor::SaveSessionMapLocked(
    const std::map<std::string, PersistedSessionEntry>& entries) const {
    if (!platform::CreateSecureDirectory(options_.state_dir)) {
        return std::unexpected("node_turn_executor.state_dir_create_failed");
    }
    const auto path = SessionMapPath();
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::symlink_status(path, ec))) {
        if (!platform::RejectReparsePoint(path)) {
            return std::unexpected("node_turn_executor.session_map_reparse_rejected");
        }
    }
    nlohmann::json sessions_obj = nlohmann::json::object();
    for (const auto& [remote_id, entry] : entries) {
        sessions_obj[remote_id] = nlohmann::json{
            {"trajectorySessionId", entry.trajectory_session_id},
            {"projectPath", entry.project_path},
        };
    }
    const nlohmann::json root{
        {"schema", std::string(kNodeSessionsSchema)},
        {"sessions", std::move(sessions_obj)},
    };
    auto dumped = trajectory::CanonicalJsonDump(root);
    if (!dumped || dumped->size() > kMaxNodeSessionsBytes) {
        return std::unexpected("node_turn_executor.session_map_serialize_failed");
    }
    auto written = platform::AtomicWriteFile(
        path, *dumped, platform::WriteDurability::ProcessCrashDurability);
    if (!written) {
        return std::unexpected("node_turn_executor.session_map_write_failed");
    }
    return {};
}

std::expected<std::shared_ptr<NodeAgentTurnExecutor::LiveSession>, std::string>
NodeAgentTurnExecutor::GetOrOpenSession(const remote::TurnExecutionRequest& req) {
    if (options_.state_dir.empty()) {
        return std::unexpected("node_turn_executor.missing_state_dir");
    }
    if (req.session_id.empty()) {
        return std::unexpected("node_turn_executor.missing_session_id");
    }
    if (req.project_path.empty()) {
        return std::unexpected("node_turn_executor.missing_project_path");
    }

    std::lock_guard<std::mutex> cache_lock(sessions_mutex_);
    if (const auto it = sessions_.find(req.session_id); it != sessions_.end()) {
        return it->second;
    }

    std::string stored_trajectory_id;
    std::map<std::string, PersistedSessionEntry> session_map;
    {
        std::lock_guard<std::mutex> map_lock(session_map_mutex_);
        auto loaded_map = LoadSessionMapLocked();
        if (!loaded_map) {
            return std::unexpected(loaded_map.error());
        }
        session_map = std::move(*loaded_map);
        if (const auto mit = session_map.find(req.session_id); mit != session_map.end()) {
            stored_trajectory_id = mit->second.trajectory_session_id;
        }
    }

    std::unique_ptr<api::Backend> backend;
    std::string model_name = "node-model";
    std::string wire_name = "anthropic";
    if (options_.backend_factory) {
        backend = options_.backend_factory();
        if (!backend) {
            return std::unexpected("node_turn_executor.backend_factory_null");
        }
        if (options_.config_override.has_value()) {
            if (!options_.config_override->model.empty()) {
                model_name = options_.config_override->model;
            }
            wire_name = config::ProviderWireName(options_.config_override->wire);
        }
    } else {
        config::Config cfg;
        if (options_.config_override.has_value()) {
            cfg = *options_.config_override;
            config::ConfigResult cr;
            cr.config = cfg;
            if (auto ok = config::RequireConfigured(cr); !ok) {
                return std::unexpected("node_turn_executor.config_incomplete: " + ok.error());
            }
        } else {
            auto loaded = config::LoadFromEnv();
            if (!loaded) {
                return std::unexpected("node_turn_executor.config_load_failed: " + loaded.error());
            }
            if (auto ok = config::RequireConfigured(*loaded); !ok) {
                return std::unexpected("node_turn_executor.config_incomplete: " + ok.error());
            }
            cfg = loaded->config;
        }
        model_name = cfg.model;
        wire_name = config::ProviderWireName(cfg.wire);
        backend = runtime::assembly::BuildBackend(cfg);
        if (!backend) {
            return std::unexpected("node_turn_executor.backend_build_failed");
        }
    }

    if (!platform::CreateSecureDirectory(options_.state_dir)) {
        return std::unexpected("node_turn_executor.state_dir_create_failed");
    }
    const std::filesystem::path workspaces_root = options_.state_dir / "workspaces";
    std::error_code ec;
    std::filesystem::create_directories(workspaces_root, ec);
    if (ec) {
        return std::unexpected("node_turn_executor.workspaces_dir_create_failed");
    }

    const std::filesystem::path project_dir = platform::Utf8ToPath(req.project_path);
    auto identity_res = workspace::ResolveWorkspaceIdentity(project_dir, options_.state_dir);
    workspace::WorkspaceIdentity identity = identity_res.has_value()
                                                ? std::move(*identity_res)
                                                : workspace::MakeFallbackIdentity(project_dir);

    runtime::SessionLaunchRequest launch;
    launch.cwd_utf8 = req.project_path;
    launch.lubancode_version = options_.lubancode_version;
    launch.workspaces_root = workspaces_root;
    launch.workspace_identity = std::move(identity);
    launch.wire_name = wire_name;
    if (!stored_trajectory_id.empty()) {
        launch.resume_at_launch = true;
        launch.resume_source_session_id = stored_trajectory_id;
    }

    auto live = std::make_shared<LiveSession>();
    live->project_path = req.project_path;
    live->wire_name = wire_name;
    live->service = std::make_unique<runtime::SessionService>(std::move(launch));
    if (live->service->runtime() == nullptr || live->service->trajectory() == nullptr) {
        return std::unexpected("node_turn_executor.session_launch_failed: " +
                               live->service->launch_error());
    }
    if (!live->service->v3_format()) {
        (void)live->service->Close("node_requires_v3");
        return std::unexpected("node_turn_executor.requires_v3");
    }

    live->trajectory_session_id = live->service->trajectory()->session_id();
    live->backend = std::move(backend);
    live->registry = BuildSessionCwdToolRegistry(req.project_path, options_.search_runner);

    agent::AgentProfile profile;
    profile.system_prompt =
        agent::DefaultPersona() +
        "\n# Runtime Environment\n\n- Session working directory: " + req.project_path +
        "\nUse tools to inspect files, edit files, and run commands. Report tool outcomes accurately.\n";
    profile.request.model = model_name;
    profile.runtime.max_steps_per_turn = options_.max_steps_per_turn;
    profile.prompt_cache_key_provider =
        [key = "lubancode-" + live->trajectory_session_id]() { return key; };

    live->agent = std::make_unique<agent::Agent>(*live->backend, *live->registry, std::move(profile));
    if (!stored_trajectory_id.empty() && live->service->trajectory()->resumed_at_launch()) {
        const std::vector<api::Message> resumed_history =
            live->service->trajectory()->LaunchResumeHistory();
        if (!resumed_history.empty()) {
            live->agent->RestoreSessionHistory(resumed_history);
        }
    }

    {
        std::lock_guard<std::mutex> map_lock(session_map_mutex_);
        session_map[req.session_id] = PersistedSessionEntry{
            live->trajectory_session_id,
            req.project_path,
        };
        if (auto saved = SaveSessionMapLocked(session_map); !saved) {
            live->agent.reset();
            live->registry.reset();
            live->backend.reset();
            (void)live->service->Close("node_session_map_failed");
            live->service.reset();
            return std::unexpected(saved.error());
        }
    }

    sessions_.emplace(req.session_id, live);
    return live;
}

std::expected<remote::TurnExecutionResult, std::string> NodeAgentTurnExecutor::ExecuteTurn(
    const remote::TurnExecutionRequest& req) {
    auto session_res = GetOrOpenSession(req);
    if (!session_res) {
        return std::unexpected(session_res.error());
    }
    std::shared_ptr<LiveSession> live = std::move(*session_res);

    const std::string turn_key = req.turn_id.empty() ? req.operation_id : req.turn_id;
    auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
    const std::pair<std::string, std::string> active_key{req.session_id, turn_key};
    {
        std::lock_guard<std::mutex> lock(active_turns_mutex_);
        active_turns_[active_key] = cancel_flag;
    }
    ScopeExit unregister_turn{[this, active_key, cancel_flag] {
        std::lock_guard<std::mutex> lock(active_turns_mutex_);
        const auto it = active_turns_.find(active_key);
        if (it != active_turns_.end() && it->second == cancel_flag) {
            active_turns_.erase(it);
        }
    }};

    std::lock_guard<std::mutex> session_lock(live->mutex);
    if (live->service == nullptr || live->service->runtime() == nullptr ||
        live->service->trajectory() == nullptr || live->agent == nullptr) {
        return std::unexpected("node_turn_executor.session_closed");
    }

    runtime::TrajectorySessionLedger* ledger = live->service->trajectory();

    runtime::SessionService::InputRequest input_req;
    input_req.client_operation_id = req.operation_id;
    input_req.text = req.prompt;
    const auto receipt = live->service->SubmitInput(input_req);
    if (!receipt.accepted && !receipt.duplicate) {
        return std::unexpected("node_turn_executor.input_rejected: " + receipt.error_code);
    }

    const auto pop = live->service->PopPendingInput();
    if (pop.status == runtime::SessionService::PendingPop::Status::WriteFailed) {
        return std::unexpected("node_turn_executor.input_dispatch_failed");
    }
    const std::string effective_prompt =
        pop.status == runtime::SessionService::PendingPop::Status::Ok ? pop.input.text : req.prompt;

    api::Message user_msg{api::Role::User, {api::TextBlock{effective_prompt}}};

    runtime::TurnEventAdapter turn_events = live->service->runtime()->MakeTurnAdapter();
    const std::string bridge_turn_id = turn_events.Start();
    auto trajectory_bridge = ledger->NewTurnBridge({"", live->wire_name, "remote_node"});
    if (trajectory_bridge != nullptr) {
        trajectory_bridge->BeginTurn(bridge_turn_id, "external_user");
        trajectory_bridge->RecordInput(user_msg);
    }

    runtime::ToolTraceHub trace_hub(runtime::ProcessIdAuthority());
    agent::TurnWiring wiring;
    runtime::ScopedTurnBindings turn_bindings(*live->agent);

    wiring.events = &turn_events;
    wiring.boundary_recorder = trajectory_bridge.get();
    wiring.turn_id = bridge_turn_id;
    const std::filesystem::path artifacts_dir = ledger->session_dir() / "artifacts" / "sha256";
    wiring.tool_artifact_dir = artifacts_dir.generic_string();

    const auto denials = std::make_shared<std::map<std::string, std::string>>();
    tools::ToolRegistry* registry_ptr = live->registry.get();
    const bool allow_unattended = options_.allow_unattended_tools;
    const auto approval_handler = options_.approval_handler;
    const std::string session_id = req.session_id;
    wiring.on_tool_confirm = [registry_ptr, allow_unattended, approval_handler, session_id, denials](
                                 const std::string& tool_use_id,
                                 const std::string& name,
                                 const nlohmann::json& input) -> bool {
        const tools::Tool* tool = registry_ptr != nullptr ? registry_ptr->Find(name) : nullptr;
        if (tool != nullptr && !tool->needs_confirm()) {
            return true;
        }
        if (allow_unattended) {
            return true;
        }
        if (!approval_handler) {
            (*denials)[tool_use_id] =
                "Remote node requires approval for tool '" + name +
                "' and no approval handler is configured (unattended tools disabled).";
            return false;
        }
        const tools::ApprovalClass approval_class =
            tool != nullptr ? tool->approval_class() : tools::ApprovalClass::External;
        std::string denial_text;
        const bool allowed =
            approval_handler(session_id, tool_use_id, name, approval_class, input, denial_text);
        if (!allowed) {
            (*denials)[tool_use_id] = denial_text.empty()
                                          ? ("Approval denied for tool '" + name + "'.")
                                          : denial_text;
        }
        return allowed;
    };
    wiring.on_tool_denial_text = [denials](const std::string& tool_use_id,
                                           const std::string& name) -> std::string {
        if (const auto it = denials->find(tool_use_id); it != denials->end()) {
            return it->second;
        }
        return "Approval denied for tool '" + name + "'.";
    };

    runtime::ScopedTurnBindings::Bindings bindings;
    bindings.hub = &trace_hub;
    bindings.trajectory = trajectory_bridge.get();
    bindings.thread_id = live->service->runtime()->thread_id();
    bindings.turn_id = bridge_turn_id;
    turn_bindings.Bind(wiring, std::move(bindings));

    if (cancel_flag->load(std::memory_order_acquire)) {
        if (trajectory_bridge != nullptr) {
            trajectory_bridge->EndTurn(false, true, "cancelled");
        }
        turn_bindings.Reset();
        turn_events.Finish(runtime::Outcome::Cancelled, "cancelled");
        return std::unexpected("cancelled");
    }

    const std::size_t history_before = live->agent->history().size();
    const auto outcome =
        agent::AgentLoop::Run(*live->agent, std::move(user_msg), wiring, cancel_flag.get());

    if (trajectory_bridge != nullptr) {
        const bool cancelled = outcome.has_value() && outcome->cancelled;
        const bool ok = outcome.has_value() && !cancelled;
        std::string reason = "done";
        if (!outcome.has_value()) {
            reason = outcome.error();
        } else if (cancelled) {
            reason = "cancelled";
        } else if (outcome->hit_turn_limit || outcome->hit_step_limit ||
                   outcome->hit_time_budget || outcome->hit_token_budget) {
            reason = "budget_exhausted";
        }
        trajectory_bridge->EndTurn(ok, cancelled, reason);
    }
    turn_bindings.Reset();
    turn_events.Finish(!outcome.has_value() ? runtime::Outcome::Failed
                       : outcome->cancelled ? runtime::Outcome::Cancelled
                                            : runtime::Outcome::Succeeded,
                       outcome.has_value() ? std::string() : outcome.error());

    if (!outcome.has_value()) {
        return std::unexpected(outcome.error());
    }
    if (outcome->cancelled) {
        return std::unexpected("cancelled");
    }

    remote::TurnExecutionResult result;
    const auto& history = live->agent->history();
    const std::string event_turn_id = req.turn_id.empty() ? bridge_turn_id : req.turn_id;
    std::size_t tool_idx = 0;
    for (std::size_t i = history_before; i < history.size(); ++i) {
        for (const auto& block : history[i].content) {
            if (const auto* tr = std::get_if<api::ToolResultBlock>(&block)) {
                remote::ExecutedToolOutput out;
                out.tool_call_id = tr->tool_use_id;
                out.result_id = "res-" + tr->tool_use_id;
                out.persisted_event_id = "ev-" + event_turn_id + "-" + std::to_string(tool_idx++);
                out.kind = remote::ResultContentKind::Text;
                out.available = true;
                out.capture_complete = tr->capture_complete;
                out.text = tr->content;
                out.original_bytes = static_cast<std::uint64_t>(tr->content.size());
                result.tool_outputs.push_back(std::move(out));
            }
        }
    }
    result.assistant_text = ExtractLastAssistantText(history, history_before);
    return result;
}

std::expected<void, std::string> NodeAgentTurnExecutor::CancelTurn(
    std::string_view session_id, std::string_view turn_id) {
    std::lock_guard<std::mutex> lock(active_turns_mutex_);
    if (turn_id.empty()) {
        for (const auto& [key, flag] : active_turns_) {
            if (key.first == session_id && flag != nullptr) {
                flag->store(true, std::memory_order_release);
            }
        }
        return {};
    }
    const auto it = active_turns_.find(std::pair<std::string, std::string>{
        std::string(session_id), std::string(turn_id)});
    if (it != active_turns_.end() && it->second != nullptr) {
        it->second->store(true, std::memory_order_release);
    }
    return {};
}

std::size_t NodeAgentTurnExecutor::live_session_count() const {
    std::lock_guard<std::mutex> lock(sessions_mutex_);
    return sessions_.size();
}

std::optional<std::string> NodeAgentTurnExecutor::GetTrajectorySessionId(
    std::string_view remote_session_id) const {
    {
        std::lock_guard<std::mutex> lock(sessions_mutex_);
        if (const auto it = sessions_.find(remote_session_id); it != sessions_.end() && it->second) {
            return it->second->trajectory_session_id;
        }
    }
    std::lock_guard<std::mutex> map_lock(session_map_mutex_);
    auto loaded_map = LoadSessionMapLocked();
    if (!loaded_map) {
        return std::nullopt;
    }
    const auto it = loaded_map->find(std::string(remote_session_id));
    if (it == loaded_map->end()) {
        return std::nullopt;
    }
    return it->second.trajectory_session_id;
}

}  // namespace lubancode::app
