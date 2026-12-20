// Thread-safe Assistant host facade bridging Web UI JSON-RPC methods to the
// distributed ControlCoordinator, ExperimentJobBridge, two-tier chunked full
// tool-result access, and conservative approval decision material extraction.
//
// Boundary rule: talks directly to lubancode::remote::* and
// lubancode::app_server::* — never includes <lubancore/*.hpp>.
#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/experiment_bridge.hpp"

namespace lubancode::app_server {
class Dispatcher;
namespace net {
class Listener;
}
}  // namespace lubancode::app_server

namespace lubancode::app {

class AssistantRemoteFacade {
public:
    using EventSink = std::function<void(const std::string& method, const nlohmann::json& params)>;
    using ClockFn = std::function<std::int64_t()>;

    struct Options {
        std::filesystem::path state_dir;
        std::string controller_id;
        std::string approval_policy_version = "approval-policy-1";
        std::uint64_t heartbeat_interval_ms = remote::kDefaultHeartbeatIntervalMs;
        std::uint64_t heartbeat_timeout_ms = 0;

        // Default project path used when opening remote sessions without an
        // explicit projectPath argument.
        std::string default_project_path;
        // Optional embedded Control HTTP listen endpoint ("host:port", e.g. "127.0.0.1:0").
        std::string control_listen_addr;
        // Optional fallback shared secret for authenticating enrolled nodes on
        // the embedded HTTP server (never echoed).
        std::string shared_node_secret;
        // Optional per-node secret lookup for HMAC verification on the embedded
        // HTTP server; falls back to shared_node_secret when non-empty.
        std::function<std::optional<std::string>(std::string_view node_id)> node_secret_lookup;

        // Optional detached ExperimentRunner configuration. When omitted or
        // invalid, experiment/list returns { jobs: [], configured: false }.
        std::filesystem::path runner_state_root;
        std::string runner_id;
        remote::RunnerRpcTransport runner_transport;
        std::shared_ptr<remote::ExperimentJobBridge> experiment_bridge;

        // Known host-side secrets registered into SecretRedactor for approval
        // material extraction and chunked full-result reading (never echoed).
        std::vector<std::string> known_secrets;

        EventSink event_sink;
        ClockFn now_ms;
    };

    struct RpcError {
        int code = 0;
        std::string message;
        std::string error_code;  // placed under error.data.code when non-empty
    };

    ~AssistantRemoteFacade();

    static std::expected<std::shared_ptr<AssistantRemoteFacade>, std::string> Create(
        Options options);

    void SetEventSink(EventSink sink);

    // Embedded Control HTTP server lifecycle for direct remote Node connections.
    std::expected<std::uint16_t, std::string> StartControlHttpServer(
        std::string_view listen_addr = {});
    void StopControlHttpServer();
    std::uint16_t actual_control_port() const noexcept;
    std::string control_listen_url() const;

    // Adds `nodes`, monotonic `uiSeq`, `controlListenUrl`, and
    // `defaultProjectPath` to `assistant/status` replies.
    void AugmentStatus(nlohmann::json& status) const;

    // Exposes the underlying coordinator for trusted host/test policy setup.
    remote::ControlCoordinator& coordinator() noexcept { return *coordinator_; }
    const remote::ControlCoordinator& coordinator() const noexcept { return *coordinator_; }

    std::uint64_t current_ui_seq() const noexcept;
    bool runner_configured() const noexcept;
    const std::string& runner_unavailable_reason() const noexcept {
        return runner_unavailable_reason_;
    }

    // RPC method handlers (matching web/assistant/assistant_app.js contracts).
    nlohmann::json HandleNodeList(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleNodeEnrollToken(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleNodeRegister(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleNodeHeartbeat(const nlohmann::json& params, RpcError& out_error);

    nlohmann::json HandleRemoteSessionOpen(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleRemoteSessionList(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleRemoteTurnStart(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleRemoteTurnInterrupt(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleRemoteStreamRead(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleRemoteApprovalList(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleRemoteApprovalRespond(const nlohmann::json& params, RpcError& out_error);

    nlohmann::json HandleExperimentList(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleExperimentStart(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleExperimentGet(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleExperimentCancel(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleExperimentLogs(const nlohmann::json& params, RpcError& out_error);

    nlohmann::json HandleResultReadFull(const nlohmann::json& params, RpcError& out_error);
    nlohmann::json HandleApprovalExtractMaterial(const nlohmann::json& params, RpcError& out_error);

private:
    AssistantRemoteFacade(Options options,
                          std::unique_ptr<remote::ControlCoordinator> coordinator,
                          std::shared_ptr<remote::ExperimentJobBridge> experiment_bridge,
                          std::string runner_unavailable_reason);

    std::int64_t NowMs() const;
    std::uint64_t NextUiSeq();
    void EmitEvent(const std::string& method, const nlohmann::json& params) const;
    void EmitNodeStatusSnapshot();
    void EmitControlHttpEvents(std::string_view route,
                               const std::string& request_body,
                               int status,
                               const std::string& response_body);
    nlohmann::json BuildNodesJsonArrayLocked(std::uint64_t seq) const;
    nlohmann::json NodeToUiJson(const remote::NodeRecord& node, std::uint64_t seq) const;
    nlohmann::json ExperimentJobToUiJson(const remote::ExperimentJobRecord& job) const;

    Options options_;
    std::unique_ptr<remote::ControlCoordinator> coordinator_;
    remote::ApprovalMaterialPolicy approval_policy_;
    std::string runner_unavailable_reason_;

    mutable std::mutex mutex_;
    std::shared_ptr<remote::ExperimentJobBridge> experiment_bridge_;
    std::set<std::string> known_experiment_sessions_;
    std::uint64_t ui_seq_ = 0;
    std::string control_listen_host_;
    // In-memory only: bearer tokens cached on successful HTTP /hello enrollment
    // for authenticating subsequent HMAC-signed node requests; never persisted or echoed.
    std::map<std::string, std::string, std::less<>> http_enrolled_secrets_;
    EventSink event_sink_;

    // Declared after coordinator_ and mutex_ so the accept thread joins before
    // any coordinator/state member is destroyed.
    mutable std::mutex control_server_mutex_;
    std::atomic<bool> control_stop_requested_{false};
    std::atomic<std::uint16_t> control_listen_port_{0};
    std::unique_ptr<app_server::net::Listener> control_listener_;
    std::thread control_thread_;
};

// Registers all remote/node/experiment/result/approval-material RPC methods on
// `dispatcher` (assistant mode only).
void RegisterAssistantRemoteMethods(app_server::Dispatcher& dispatcher,
                                    const std::shared_ptr<AssistantRemoteFacade>& facade);

}  // namespace lubancode::app
