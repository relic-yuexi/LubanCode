// Thread-safe Assistant host facade bridging Web UI JSON-RPC methods to the
// distributed ControlCoordinator, ExperimentJobBridge, two-tier chunked full
// tool-result access, and conservative approval decision material extraction.
//
// Boundary rule: talks directly to lubancode::remote::* and
// lubancode::app_server::* — never includes <lubancore/*.hpp>.
#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "remote/approval_policy.hpp"
#include "remote/control_coordinator.hpp"
#include "remote/experiment_bridge.hpp"

namespace lubancode::app_server {
class Dispatcher;
}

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

    static std::expected<std::shared_ptr<AssistantRemoteFacade>, std::string> Create(
        Options options);

    void SetEventSink(EventSink sink);

    // Adds `nodes` array and monotonic `uiSeq` to `assistant/status` replies.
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
    EventSink event_sink_;
};

// Registers all remote/node/experiment/result/approval-material RPC methods on
// `dispatcher` (assistant mode only).
void RegisterAssistantRemoteMethods(app_server::Dispatcher& dispatcher,
                                    const std::shared_ptr<AssistantRemoteFacade>& facade);

}  // namespace lubancode::app
