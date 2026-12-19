#include "app/assistant_remote_facade.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <utility>

#include "app/version.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/protocol.hpp"
#include "app_server/schema.hpp"
#include "platform/paths.hpp"
#include "remote/control_protocol.hpp"
#include "remote/result_chunker.hpp"
#include "remote/result_sync.hpp"
#include "runtime/secret_resolver.hpp"

namespace lubancode::app {
namespace {

constexpr std::int64_t kDefaultEnrollTtlMs = 3600 * 1000;
constexpr std::uint32_t kDefaultEnrollMaxUses = 1;

std::int64_t DefaultWallClockMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string DefaultOsName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__linux__)
    return "linux";
#else
    return "unknown";
#endif
}

std::string DefaultArchName() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    return "x86_64";
#else
    return "unknown";
#endif
}

std::string ReadString(const nlohmann::json& obj, const char* key) {
    if (obj.is_object() && obj.contains(key) && obj[key].is_string()) {
        return obj[key].get<std::string>();
    }
    return std::string();
}

std::string ToLowerAscii(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char ch : text) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

std::string_view DisplayNodeState(remote::NodeHealthState state) noexcept {
    switch (state) {
        case remote::NodeHealthState::Healthy: return "Online/Ready";
        case remote::NodeHealthState::Busy: return "Busy";
        case remote::NodeHealthState::Degraded: return "Degraded";
        case remote::NodeHealthState::Recovering: return "Recovering";
        case remote::NodeHealthState::Offline: return "Offline";
    }
    return "Offline";
}

std::optional<remote::NodeHealthState> ParseNodeStateInput(std::string_view raw) noexcept {
    const std::string lower = ToLowerAscii(raw);
    if (lower == "healthy" || lower == "online" || lower == "ready" || lower == "online/ready") {
        return remote::NodeHealthState::Healthy;
    }
    if (lower == "busy") {
        return remote::NodeHealthState::Busy;
    }
    if (lower == "degraded") {
        return remote::NodeHealthState::Degraded;
    }
    if (lower == "recovering") {
        return remote::NodeHealthState::Recovering;
    }
    if (lower == "offline") {
        return remote::NodeHealthState::Offline;
    }
    return std::nullopt;
}

std::optional<remote::ToolApprovalClass> ParseToolClassInput(std::string_view raw) noexcept {
    const std::string lower = ToLowerAscii(raw);
    if (lower == "read_only" || lower == "readonly") return remote::ToolApprovalClass::ReadOnly;
    if (lower == "file_edit" || lower == "fileedit") return remote::ToolApprovalClass::FileEdit;
    if (lower == "command") return remote::ToolApprovalClass::Command;
    if (lower == "network") return remote::ToolApprovalClass::Network;
    if (lower == "external_action" || lower == "externalaction") {
        return remote::ToolApprovalClass::ExternalAction;
    }
    if (lower == "custom") return remote::ToolApprovalClass::Custom;
    return std::nullopt;
}

void PopulateRedactor(runtime::SecretRedactor& redactor,
                      const std::vector<std::string>& known_secrets) {
    for (const std::string& raw : known_secrets) {
        if (raw.empty()) {
            continue;
        }
        std::string copy = raw;
        runtime::SecretValue secret(std::move(copy));
        redactor.Register(secret);
    }
}

void SetRpcError(AssistantRemoteFacade::RpcError& out_error,
                 int rpc_code,
                 std::string_view stable_code,
                 std::string_view message = {}) {
    out_error.code = rpc_code;
    out_error.error_code = std::string(stable_code);
    out_error.message = message.empty() ? std::string(stable_code) : std::string(message);
}

bool ReadOptionalUint64(const nlohmann::json& obj, const char* key, std::uint64_t& out) {
    if (!obj.contains(key)) {
        return true;
    }
    const auto& val = obj[key];
    if (val.is_number_unsigned()) {
        out = val.get<std::uint64_t>();
        return true;
    }
    if (val.is_number_integer()) {
        const auto signed_val = val.get<std::int64_t>();
        if (signed_val < 0) {
            return false;
        }
        out = static_cast<std::uint64_t>(signed_val);
        return true;
    }
    return false;
}

bool ReadOptionalUint32(const nlohmann::json& obj, const char* key, std::uint32_t& out) {
    std::uint64_t tmp = out;
    if (!ReadOptionalUint64(obj, key, tmp) || tmp > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    out = static_cast<std::uint32_t>(tmp);
    return true;
}

bool ReadOptionalInt64(const nlohmann::json& obj, const char* key, std::int64_t& out) {
    if (!obj.contains(key)) {
        return true;
    }
    const auto& val = obj[key];
    if (val.is_number_integer()) {
        out = val.get<std::int64_t>();
        return true;
    }
    if (val.is_number_unsigned()) {
        const auto u = val.get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        out = static_cast<std::int64_t>(u);
        return true;
    }
    return false;
}

}  // namespace

std::expected<std::shared_ptr<AssistantRemoteFacade>, std::string> AssistantRemoteFacade::Create(
    Options options) {
    if (options.state_dir.empty()) {
        return std::unexpected("remote_state_dir_empty");
    }
    std::error_code ec;
    std::filesystem::create_directories(options.state_dir, ec);
    if (ec) {
        return std::unexpected("remote_state_dir_create_failed");
    }

    remote::ControlConfig cfg;
    cfg.state_dir = platform::PathToUtf8(options.state_dir);
    cfg.heartbeat_interval_ms =
        std::max<std::uint64_t>(options.heartbeat_interval_ms, remote::kMinHeartbeatIntervalMs);

    remote::ControlCoordinatorOptions coord_opts;
    coord_opts.heartbeat_timeout_ms = options.heartbeat_timeout_ms;

    const std::filesystem::path state_file =
        options.state_dir / platform::Utf8ToPath(std::string(remote::kControlStateFileName));
    const bool state_exists = std::filesystem::exists(state_file, ec) && !ec;

    auto coord_res = state_exists
                         ? remote::ControlCoordinator::Open(cfg, coord_opts)
                         : remote::ControlCoordinator::Create(cfg, options.controller_id, coord_opts);
    if (!coord_res) {
        return std::unexpected(std::string(remote::CoordinatorErrorCode(coord_res.error())));
    }

    auto coordinator = std::make_unique<remote::ControlCoordinator>(std::move(*coord_res));

    std::shared_ptr<remote::ExperimentJobBridge> bridge = options.experiment_bridge;
    std::string runner_reason;
    if (bridge == nullptr && !options.runner_state_root.empty() && !options.runner_id.empty()) {
        remote::RunnerRpcTransport transport = options.runner_transport;
        if (!transport) {
            transport = remote::MakeLocalMailboxRunnerTransport(options.runner_state_root);
        }
        auto opened = remote::ExperimentJobBridge::Open(
            options.state_dir, options.runner_id, std::move(transport));
        if (opened) {
            const std::int64_t now_ms = options.now_ms ? options.now_ms() : DefaultWallClockMs();
            (void)opened->ReconcileOnNodeRecovery(now_ms);
            bridge = std::make_shared<remote::ExperimentJobBridge>(std::move(*opened));
        } else {
            runner_reason = std::string(remote::ExperimentBridgeErrorCode(opened.error()));
        }
    } else if (bridge == nullptr) {
        runner_reason = "runner_not_configured";
    }

    auto facade = std::shared_ptr<AssistantRemoteFacade>(new AssistantRemoteFacade(
        std::move(options), std::move(coordinator), std::move(bridge), std::move(runner_reason)));
    return facade;
}

AssistantRemoteFacade::AssistantRemoteFacade(
    Options options,
    std::unique_ptr<remote::ControlCoordinator> coordinator,
    std::shared_ptr<remote::ExperimentJobBridge> experiment_bridge,
    std::string runner_unavailable_reason)
    : options_(std::move(options)),
      coordinator_(std::move(coordinator)),
      approval_policy_(remote::ApprovalMaterialPolicy::DefaultConservative(
          options_.approval_policy_version.empty() ? std::string("approval-policy-1")
                                                   : options_.approval_policy_version)),
      runner_unavailable_reason_(std::move(runner_unavailable_reason)),
      experiment_bridge_(std::move(experiment_bridge)),
      event_sink_(options_.event_sink) {}

void AssistantRemoteFacade::SetEventSink(EventSink sink) {
    std::lock_guard<std::mutex> lock(mutex_);
    event_sink_ = std::move(sink);
}

std::int64_t AssistantRemoteFacade::NowMs() const {
    return options_.now_ms ? options_.now_ms() : DefaultWallClockMs();
}

std::uint64_t AssistantRemoteFacade::NextUiSeq() {
    std::lock_guard<std::mutex> lock(mutex_);
    return ++ui_seq_;
}

std::uint64_t AssistantRemoteFacade::current_ui_seq() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return ui_seq_;
}

bool AssistantRemoteFacade::runner_configured() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return experiment_bridge_ != nullptr;
}

void AssistantRemoteFacade::EmitEvent(const std::string& method,
                                      const nlohmann::json& params) const {
    EventSink sink;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sink = event_sink_;
    }
    if (sink) {
        sink(method, params);
    }
}

nlohmann::json AssistantRemoteFacade::NodeToUiJson(const remote::NodeRecord& node,
                                                   std::uint64_t seq) const {
    return nlohmann::json{
        {"nodeId", node.identity.node_id},
        {"label", node.node_label.empty() ? node.identity.node_id : node.node_label},
        {"bootId", node.boot_id},
        {"state", std::string(DisplayNodeState(node.readiness.state))},
        {"alive", node.readiness.alive},
        {"online", node.readiness.online},
        {"acceptingWork", node.readiness.accepting_work},
        {"lastContactMs", node.last_contact_ms},
        {"activeWorkers", node.readiness.active_workers},
        {"workerConcurrencyLimit", node.worker_concurrency_limit},
        {"activeExperiments", node.readiness.active_experiments},
        {"uiSeq", seq},
        {"reasonCode", node.readiness.reason_code},
    };
}

nlohmann::json AssistantRemoteFacade::BuildNodesJsonArrayLocked(std::uint64_t seq) const {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& node : coordinator_->ListNodes()) {
        arr.push_back(NodeToUiJson(node, seq));
    }
    return arr;
}

nlohmann::json AssistantRemoteFacade::ExperimentJobToUiJson(
    const remote::ExperimentJobRecord& job) const {
    nlohmann::json obj{
        {"jobId", job.job_id},
        {"sessionId", job.session_id},
        {"projectId", job.project_id},
        {"clientJobId", job.client_job_id},
        {"runnerId", job.runner_id},
        {"state", job.state},
        {"dispatchState", std::string(remote::ExperimentDispatchStateName(job.dispatch_state))},
        {"errorCode", job.error_code},
        {"cancelRequested", job.cancel_requested},
        {"cancelDelivered", job.cancel_delivered},
        {"createdAtMs", job.created_at_ms},
        {"updatedAtMs", job.updated_at_ms},
        {"fullLogDisabled", true},
    };
    if (job.exit_code.has_value()) {
        obj["exitCode"] = *job.exit_code;
    } else {
        obj["exitCode"] = nullptr;
    }
    return obj;
}

void AssistantRemoteFacade::AugmentStatus(nlohmann::json& status) const {
    if (!status.is_object()) {
        return;
    }
    const std::uint64_t seq = current_ui_seq();
    status["nodes"] = BuildNodesJsonArrayLocked(seq);
    status["uiSeq"] = seq;
}

nlohmann::json AssistantRemoteFacade::HandleNodeList(const nlohmann::json& params,
                                                     RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/list: params must be an object");
        return nlohmann::json();
    }
    (void)coordinator_->EvaluateLiveness(NowMs());
    const std::uint64_t seq = current_ui_seq();
    return nlohmann::json{
        {"nodes", BuildNodesJsonArrayLocked(seq)},
        {"replace", true},
        {"uiSeq", seq},
    };
}

nlohmann::json AssistantRemoteFacade::HandleNodeEnrollToken(const nlohmann::json& params,
                                                            RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/enroll_token: params must be an object");
        return nlohmann::json();
    }
    std::int64_t ttl_ms = kDefaultEnrollTtlMs;
    std::uint32_t max_uses = kDefaultEnrollMaxUses;
    if (!ReadOptionalInt64(params, "ttlMs", ttl_ms) || ttl_ms <= 0) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_ttl_ms");
        return nlohmann::json();
    }
    if (!ReadOptionalUint32(params, "maxUses", max_uses) || max_uses == 0) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_max_uses");
        return nlohmann::json();
    }
    auto issued = coordinator_->IssueEnrollmentToken(ttl_ms, NowMs(), max_uses);
    if (!issued) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(issued.error()));
        return nlohmann::json();
    }
    return nlohmann::json{
        {"tokenId", issued->token_id},
        {"token", issued->raw_token},
        {"fingerprint", issued->token_fingerprint},
        {"expiresAtMs", issued->expires_at_ms},
        {"maxUses", issued->max_uses},
    };
}

nlohmann::json AssistantRemoteFacade::HandleNodeRegister(const nlohmann::json& params,
                                                         RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/register: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    std::string proof_secret = ReadString(params, "proofSecret");
    if (proof_secret.empty()) {
        proof_secret = ReadString(params, "token");
    }
    if (node_id.empty() || proof_secret.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/register: nodeId and proofSecret/token are required");
        return nlohmann::json();
    }

    remote::HelloMessage hello;
    hello.protocol_version = remote::kControlProtocolVersion;
    hello.identity.node_id = node_id;
    hello.identity.controller_id = ReadString(params, "controllerId");
    if (hello.identity.controller_id.empty()) {
        hello.identity.controller_id = std::string(remote::kPendingControllerId);
    }
    hello.identity.credential_fingerprint = ReadString(params, "credentialFingerprint");
    if (hello.identity.credential_fingerprint.empty()) {
        hello.identity.credential_fingerprint = remote::ComputeCredentialFingerprint(proof_secret);
    }
    hello.program_version = ReadString(params, "programVersion");
    if (hello.program_version.empty()) {
        hello.program_version = std::string(kVersion);
    }
    hello.boot_id = ReadString(params, "bootId");
    if (hello.boot_id.empty()) {
        hello.boot_id = "boot-" + node_id;
    }
    hello.os = ReadString(params, "os");
    if (hello.os.empty()) {
        hello.os = DefaultOsName();
    }
    hello.arch = ReadString(params, "arch");
    if (hello.arch.empty()) {
        hello.arch = DefaultArchName();
    }
    hello.node_label = ReadString(params, "label");
    if (hello.node_label.empty()) {
        hello.node_label = ReadString(params, "nodeLabel");
    }
    if (hello.node_label.empty()) {
        hello.node_label = node_id;
    }
    hello.worker_concurrency_limit = 1;
    if (!ReadOptionalUint32(params, "workerConcurrencyLimit", hello.worker_concurrency_limit) ||
        hello.worker_concurrency_limit == 0) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_worker_concurrency_limit");
        return nlohmann::json();
    }
    if (params.contains("allowedProjects")) {
        if (!params["allowedProjects"].is_array()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_allowed_projects");
            return nlohmann::json();
        }
        for (const auto& item : params["allowedProjects"]) {
            if (!item.is_string()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_allowed_projects");
                return nlohmann::json();
            }
            hello.allowed_projects.push_back(item.get<std::string>());
        }
    }

    auto welcome = coordinator_->EnrollOrReconnect(hello, proof_secret, NowMs());
    if (!welcome) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(welcome.error()));
        return nlohmann::json();
    }

    const std::uint64_t seq = NextUiSeq();
    if (const auto node = coordinator_->GetNode(welcome->node_id); node.has_value()) {
        EmitEvent("node/status", nlohmann::json{
            {"nodes", nlohmann::json::array({NodeToUiJson(*node, seq)})},
            {"uiSeq", seq},
        });
    }

    return nlohmann::json{
        {"protocolVersion", welcome->protocol_version},
        {"controllerId", welcome->controller_id},
        {"nodeId", welcome->node_id},
        {"connectionId", welcome->connection_id},
        {"connectionEpoch", welcome->connection_epoch},
        {"heartbeatIntervalMs", welcome->heartbeat_interval_ms},
        {"resumeCursor", welcome->resume_cursor},
        {"uiSeq", seq},
    };
}

nlohmann::json AssistantRemoteFacade::HandleNodeHeartbeat(const nlohmann::json& params,
                                                          RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/heartbeat: params must be an object");
        return nlohmann::json();
    }
    const std::string node_id = ReadString(params, "nodeId");
    if (node_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "node/heartbeat: nodeId is required");
        return nlohmann::json();
    }
    const auto existing = coordinator_->GetNode(node_id);
    if (!existing.has_value()) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(remote::CoordinatorError::NodeNotFound));
        return nlohmann::json();
    }

    const std::int64_t now_ms = NowMs();
    remote::HeartbeatPayload hb;
    hb.protocol_version = remote::kControlProtocolVersion;
    hb.controller_id = ReadString(params, "controllerId");
    if (hb.controller_id.empty()) {
        hb.controller_id = coordinator_->controller_id();
    }
    hb.node_id = node_id;
    hb.boot_id = ReadString(params, "bootId");
    if (hb.boot_id.empty()) {
        hb.boot_id = existing->boot_id;
    }
    hb.connection_epoch = existing->connection_epoch;
    if (!ReadOptionalUint64(params, "connectionEpoch", hb.connection_epoch)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_connection_epoch");
        return nlohmann::json();
    }
    hb.seq = 1;
    if (!ReadOptionalUint64(params, "seq", hb.seq)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_seq");
        return nlohmann::json();
    }
    hb.timestamp_ms = now_ms;

    bool alive = true;
    bool online = true;
    if (params.contains("alive")) {
        if (!params["alive"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_alive");
            return nlohmann::json();
        }
        alive = params["alive"].get<bool>();
    }
    if (params.contains("online")) {
        if (!params["online"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_online");
            return nlohmann::json();
        }
        online = params["online"].get<bool>();
    }
    remote::NodeHealthState state =
        online ? remote::NodeHealthState::Healthy : remote::NodeHealthState::Offline;
    const std::string state_str = ReadString(params, "state");
    if (!state_str.empty()) {
        const auto parsed = ParseNodeStateInput(state_str);
        if (!parsed.has_value()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_state");
            return nlohmann::json();
        }
        state = *parsed;
    }
    std::uint32_t active_workers = 0;
    std::uint32_t limit = existing->worker_concurrency_limit > 0
                              ? existing->worker_concurrency_limit
                              : 1;
    std::uint32_t active_experiments = 0;
    if (!ReadOptionalUint32(params, "activeWorkers", active_workers) ||
        !ReadOptionalUint32(params, "workerConcurrencyLimit", limit) ||
        !ReadOptionalUint32(params, "activeExperiments", active_experiments)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_capacity");
        return nlohmann::json();
    }
    bool accepting_work = (alive && online && state == remote::NodeHealthState::Healthy &&
                           limit > 0 && active_workers < limit);
    if (params.contains("acceptingWork")) {
        if (!params["acceptingWork"].is_boolean()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_accepting_work");
            return nlohmann::json();
        }
        accepting_work = params["acceptingWork"].get<bool>();
    }

    hb.readiness.alive = alive;
    hb.readiness.online = online;
    hb.readiness.accepting_work = accepting_work;
    hb.readiness.state = state;
    hb.readiness.active_workers = active_workers;
    hb.readiness.worker_concurrency_limit = limit;
    hb.readiness.active_experiments = active_experiments;
    hb.readiness.last_contact_ms = static_cast<std::uint64_t>(std::max<std::int64_t>(0, now_ms));
    hb.readiness.reason_code = ReadString(params, "reasonCode");

    if (auto recorded = coordinator_->RecordHeartbeat(hb, now_ms); !recorded) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::CoordinatorErrorCode(recorded.error()));
        return nlohmann::json();
    }

    const std::uint64_t seq = NextUiSeq();
    nlohmann::json result{{"ok", true}, {"uiSeq", seq}};
    if (const auto updated = coordinator_->GetNode(node_id); updated.has_value()) {
        const nlohmann::json node_json = NodeToUiJson(*updated, seq);
        EmitEvent("node/status", nlohmann::json{
            {"nodes", nlohmann::json::array({node_json})},
            {"uiSeq", seq},
        });
        result = node_json;
        result["ok"] = true;
    }
    return result;
}

nlohmann::json AssistantRemoteFacade::HandleExperimentList(const nlohmann::json& params,
                                                           RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/list: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    std::vector<std::string> sessions;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
        if (bridge == nullptr) {
            return nlohmann::json{
                {"jobs", nlohmann::json::array()},
                {"configured", false},
            };
        }
        const std::string filter_session = ReadString(params, "sessionId");
        if (!filter_session.empty()) {
            sessions.push_back(filter_session);
        } else {
            sessions.assign(known_experiment_sessions_.begin(), known_experiment_sessions_.end());
        }
    }

    nlohmann::json jobs_json = nlohmann::json::array();
    std::set<std::string> seen_ids;
    for (const std::string& sid : sessions) {
        for (const auto& rec : bridge->ListSessionJobs(sid)) {
            const std::string dedup_key = rec.session_id + '\0' + rec.client_job_id;
            if (seen_ids.insert(dedup_key).second) {
                jobs_json.push_back(ExperimentJobToUiJson(rec));
            }
        }
    }
    return nlohmann::json{
        {"jobs", std::move(jobs_json)},
        {"configured", true},
    };
}

nlohmann::json AssistantRemoteFacade::HandleExperimentStart(const nlohmann::json& params,
                                                            RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/start: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
    }
    if (bridge == nullptr) {
        SetRpcError(out_error, app_server::kErrInternalError, "runner.not_configured",
                    "runner.not_configured");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string project_id = ReadString(params, "projectId").empty()
                                       ? std::string("default")
                                       : ReadString(params, "projectId");
    const std::string client_job_id = ReadString(params, "clientJobId");
    if (session_id.empty() || client_job_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/start: sessionId and clientJobId are required");
        return nlohmann::json();
    }

    const nlohmann::json& spec_src =
        params.contains("spec") && params["spec"].is_object() ? params["spec"] : params;
    remote::ExperimentJobSpec spec;
    spec.executable = ReadString(spec_src, "executable");
    spec.cwd = ReadString(spec_src, "cwd");
    spec.description = ReadString(spec_src, "description");
    if (!ReadOptionalUint64(spec_src, "timeoutMs", spec.timeout_ms)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_timeout_ms");
        return nlohmann::json();
    }
    if (spec_src.contains("args")) {
        if (!spec_src["args"].is_array()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_args");
            return nlohmann::json();
        }
        for (const auto& item : spec_src["args"]) {
            if (!item.is_string()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_args");
                return nlohmann::json();
            }
            spec.args.push_back(item.get<std::string>());
        }
    }
    if (spec_src.contains("env")) {
        if (!spec_src["env"].is_array()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_env");
            return nlohmann::json();
        }
        for (const auto& item : spec_src["env"]) {
            if (!item.is_string()) {
                SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_env");
                return nlohmann::json();
            }
            spec.env.push_back(item.get<std::string>());
        }
    }

    std::expected<remote::ExperimentJobRecord, remote::ExperimentBridgeError> started;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        known_experiment_sessions_.insert(session_id);
        started = bridge->StartJob(session_id, project_id, client_job_id, spec, NowMs());
    }
    if (!started) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::ExperimentBridgeErrorCode(started.error()));
        return nlohmann::json();
    }

    const nlohmann::json job_json = ExperimentJobToUiJson(*started);
    const std::uint64_t seq = NextUiSeq();
    nlohmann::json event_payload{
        {"kind", "experiment.started"},
        {"job", job_json},
        {"uiSeq", seq},
    };
    EmitEvent("assistant/job/event", event_payload);
    EmitEvent("experiment/event", event_payload);
    return job_json;
}

nlohmann::json AssistantRemoteFacade::HandleExperimentGet(const nlohmann::json& params,
                                                          RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/get: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
    }
    if (bridge == nullptr) {
        SetRpcError(out_error, app_server::kErrInternalError, "runner.not_configured");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string job_id = ReadString(params, "jobId");
    if (session_id.empty() || job_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/get: sessionId and jobId are required");
        return nlohmann::json();
    }
    std::expected<remote::ExperimentJobRecord, remote::ExperimentBridgeError> fetched;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fetched = bridge->GetJob(session_id, job_id, NowMs());
    }
    if (!fetched) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::ExperimentBridgeErrorCode(fetched.error()));
        return nlohmann::json();
    }
    return ExperimentJobToUiJson(*fetched);
}

nlohmann::json AssistantRemoteFacade::HandleExperimentCancel(const nlohmann::json& params,
                                                             RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/cancel: params must be an object");
        return nlohmann::json();
    }
    std::shared_ptr<remote::ExperimentJobBridge> bridge;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bridge = experiment_bridge_;
    }
    if (bridge == nullptr) {
        SetRpcError(out_error, app_server::kErrInternalError, "runner.not_configured");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string job_id = ReadString(params, "jobId");
    if (session_id.empty() || job_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "experiment/cancel: sessionId and jobId are required");
        return nlohmann::json();
    }
    std::expected<remote::ExperimentJobRecord, remote::ExperimentBridgeError> cancelled;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cancelled = bridge->CancelJob(session_id, job_id, NowMs());
    }
    if (!cancelled) {
        SetRpcError(out_error, app_server::kErrInternalError,
                    remote::ExperimentBridgeErrorCode(cancelled.error()));
        return nlohmann::json();
    }

    const nlohmann::json job_json = ExperimentJobToUiJson(*cancelled);
    const std::uint64_t seq = NextUiSeq();
    nlohmann::json event_payload{
        {"kind", "experiment.cancelled"},
        {"job", job_json},
        {"uiSeq", seq},
    };
    EmitEvent("assistant/job/event", event_payload);
    EmitEvent("experiment/event", event_payload);
    return job_json;
}

nlohmann::json AssistantRemoteFacade::HandleExperimentLogs(const nlohmann::json& params,
                                                           RpcError& out_error) {
    (void)params;
    SetRpcError(out_error, app_server::kErrInternalError,
                remote::ExperimentBridgeErrorCode(remote::ExperimentBridgeError::FullLogSyncDisabled),
                "runner.full_log_sync_disabled");
    return nlohmann::json();
}

nlohmann::json AssistantRemoteFacade::HandleResultReadFull(const nlohmann::json& params,
                                                           RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "result/read_full: params must be an object");
        return nlohmann::json();
    }
    const std::string session_id = ReadString(params, "sessionId");
    const std::string tool_call_id = ReadString(params, "toolCallId");
    const std::string result_id = ReadString(params, "resultId");
    if (session_id.empty() || tool_call_id.empty() || result_id.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "result/read_full: sessionId, toolCallId, and resultId are required");
        return nlohmann::json();
    }

    std::string node_id = ReadString(params, "nodeId");
    std::optional<remote::SessionBinding> session;
    if (!node_id.empty()) {
        session = coordinator_->GetSession(node_id, session_id);
    } else {
        for (const auto& candidate : coordinator_->ListSessions()) {
            if (candidate.session_id == session_id) {
                node_id = candidate.node_id;
                session = candidate;
                break;
            }
        }
    }

    if (!session.has_value()) {
        SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled",
                    "full_result_sync_disabled");
        return nlohmann::json();
    }
    const auto node = coordinator_->GetNode(node_id);
    if (!node.has_value() ||
        !node->allow_full_tool_results ||
        session->result_sync_mode != remote::ResultSyncMode::Full ||
        node->policy_version.empty() ||
        node->policy_version != session->policy_version) {
        SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled",
                    "full_result_sync_disabled");
        return nlohmann::json();
    }

    const auto assembled =
        coordinator_->GetFullToolResult(node_id, session_id, tool_call_id, result_id);
    if (!assembled.has_value()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "result_not_found",
                    "result_not_found");
        return nlohmann::json();
    }

    const bool want_chunked = params.contains("chunked") && params["chunked"].is_boolean() &&
                              params["chunked"].get<bool>();
    if (want_chunked) {
        std::uint64_t chunk_max_bytes = remote::kDefaultResultChunkBytes;
        if (!ReadOptionalUint64(params, "chunkMaxBytes", chunk_max_bytes) ||
            chunk_max_bytes < remote::kMinResultChunkBytes ||
            chunk_max_bytes > remote::kMaxResultChunkBytes) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_chunk_max_bytes");
            return nlohmann::json();
        }
        auto node_policy = remote::ParseNodeResultSyncPolicy(
            nlohmann::json{{"allow_full_tool_results", true}}, node->policy_version);
        if (!node_policy) {
            SetRpcError(out_error, app_server::kErrInternalError, "full_result_sync_disabled");
            return nlohmann::json();
        }
        const remote::SessionResultSyncPolicy session_policy{
            session->session_id,
            session->result_sync_mode,
            session->session_policy_version,
        };
        const remote::SavedToolResult saved{
            remote::ResultContentKind::Text,
            true,
            true,
            assembled->text,
            assembled->text.size(),
        };
        runtime::SecretRedactor redactor;
        PopulateRedactor(redactor, options_.known_secrets);
        remote::ResultChunkOptions chunk_opts;
        chunk_opts.chunk_max_bytes = static_cast<std::size_t>(chunk_max_bytes);
        auto reader = remote::ChunkReader::Create(
            *node_policy, session_policy, assembled->identity, saved, redactor, chunk_opts);
        if (!reader) {
            SetRpcError(out_error, app_server::kErrInternalError,
                        remote::ResultChunkErrorCode(reader.error()));
            return nlohmann::json();
        }
        nlohmann::json chunks = nlohmann::json::array();
        while (reader->has_next()) {
            auto chunk = reader->NextChunk(*node_policy, session_policy, redactor);
            if (!chunk) {
                SetRpcError(out_error, app_server::kErrInternalError,
                            remote::ResultChunkErrorCode(chunk.error()));
                return nlohmann::json();
            }
            chunks.push_back(chunk->ToJson());
        }
        return nlohmann::json{
            {"mode", "full"},
            {"truncated", false},
            {"chunks", std::move(chunks)},
            {"transferId", reader->transfer_id()},
            {"totalBytes", reader->total_bytes()},
            {"originalBytes", reader->original_bytes()},
            {"redacted", reader->redacted()},
            {"policyVersion", reader->policy_version()},
            {"totalSha256", reader->total_sha256()},
            {"nodeAllowsFull", true},
            {"sessionId", session_id},
            {"toolCallId", tool_call_id},
            {"resultId", result_id},
        };
    }

    return nlohmann::json{
        {"mode", "full"},
        {"text", assembled->text},
        {"truncated", false},
        {"transferId", assembled->transfer_id},
        {"totalBytes", assembled->total_bytes},
        {"originalBytes", assembled->original_bytes},
        {"redacted", assembled->redacted},
        {"policyVersion", assembled->policy_version},
        {"totalSha256", assembled->total_sha256},
        {"nodeAllowsFull", true},
        {"sessionId", session_id},
        {"toolCallId", tool_call_id},
        {"resultId", result_id},
    };
}

nlohmann::json AssistantRemoteFacade::HandleApprovalExtractMaterial(const nlohmann::json& params,
                                                                    RpcError& out_error) {
    if (!params.is_object()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "approval/extract_material: params must be an object");
        return nlohmann::json();
    }
    remote::ApprovalRequestInput input;
    input.request_id = ReadString(params, "requestId");
    input.session_id = ReadString(params, "sessionId");
    input.tool_name = ReadString(params, "toolName");
    if (input.request_id.empty() || input.session_id.empty() || input.tool_name.empty()) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_params",
                    "approval/extract_material: requestId, sessionId, and toolName are required");
        return nlohmann::json();
    }
    const std::string cls_str = ReadString(params, "toolClass");
    if (!cls_str.empty()) {
        const auto parsed = ParseToolClassInput(cls_str);
        if (!parsed.has_value()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_tool_class");
            return nlohmann::json();
        }
        input.tool_class = *parsed;
    } else {
        input.tool_class = remote::ToolApprovalClass::Custom;
    }

    if (params.contains("rawArgumentsJson")) {
        if (!params["rawArgumentsJson"].is_string()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_raw_arguments");
            return nlohmann::json();
        }
        input.raw_arguments_json = params["rawArgumentsJson"].get<std::string>();
    } else if (params.contains("arguments")) {
        if (params["arguments"].is_string()) {
            input.raw_arguments_json = params["arguments"].get<std::string>();
        } else {
            input.raw_arguments_json = params["arguments"].dump();
        }
    } else {
        input.raw_arguments_json = "{}";
    }

    input.created_at_ms = NowMs();
    if (!ReadOptionalInt64(params, "createdAtMs", input.created_at_ms)) {
        SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_created_at_ms");
        return nlohmann::json();
    }
    if (params.contains("expiresAtMs") && !params["expiresAtMs"].is_null()) {
        std::int64_t exp = 0;
        if (!ReadOptionalInt64(params, "expiresAtMs", exp)) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_expires_at_ms");
            return nlohmann::json();
        }
        input.expires_at_ms = exp;
    }

    if (params.contains("summaryFields")) {
        if (!params["summaryFields"].is_object()) {
            SetRpcError(out_error, app_server::kErrInvalidParams, "invalid_summary_fields");
            return nlohmann::json();
        }
        for (auto it = params["summaryFields"].begin(); it != params["summaryFields"].end(); ++it) {
            if (it.value().is_string()) {
                input.summary_fields.emplace(it.key(), it.value().get<std::string>());
            } else if (it.value().is_boolean()) {
                input.summary_fields.emplace(it.key(), it.value().get<bool>() ? "true" : "false");
            } else if (it.value().is_number_integer() || it.value().is_number_unsigned() ||
                       it.value().is_number_float()) {
                input.summary_fields.emplace(it.key(), it.value().dump());
            }
        }
    }

    runtime::SecretRedactor redactor;
    PopulateRedactor(redactor, options_.known_secrets);
    auto material = remote::ExtractApprovalDecisionMaterial(approval_policy_, input, redactor);
    if (!material) {
        SetRpcError(out_error, app_server::kErrInvalidParams,
                    remote::ApprovalPolicyErrorCode(material.error()));
        return nlohmann::json();
    }
    return material->ToJson();
}

void RegisterAssistantRemoteMethods(app_server::Dispatcher& dispatcher,
                                    const std::shared_ptr<AssistantRemoteFacade>& facade) {
    if (facade == nullptr) {
        return;
    }
    const auto bind_method = [&dispatcher, &facade](
        const char* method,
        nlohmann::json (AssistantRemoteFacade::*handler)(
            const nlohmann::json&, AssistantRemoteFacade::RpcError&)) {
        dispatcher.RegisterMethod(
            method,
            [facade, handler](const app_server::IncomingRequest& request,
                              app_server::DispatchContext&) -> std::optional<nlohmann::json> {
                AssistantRemoteFacade::RpcError err;
                nlohmann::json result = (*facade.*handler)(request.params, err);
                if (err.code != 0) {
                    const nlohmann::json data =
                        err.error_code.empty()
                            ? nlohmann::json()
                            : nlohmann::json{{"code", err.error_code}};
                    return app_server::MakeError(request.id, err.code, err.message, data);
                }
                return app_server::MakeResult(request.id, std::move(result));
            });
    };

    bind_method("node/list", &AssistantRemoteFacade::HandleNodeList);
    bind_method("node/enroll_token", &AssistantRemoteFacade::HandleNodeEnrollToken);
    bind_method("node/register", &AssistantRemoteFacade::HandleNodeRegister);
    bind_method("node/heartbeat", &AssistantRemoteFacade::HandleNodeHeartbeat);
    bind_method("experiment/list", &AssistantRemoteFacade::HandleExperimentList);
    bind_method("experiment/start", &AssistantRemoteFacade::HandleExperimentStart);
    bind_method("experiment/get", &AssistantRemoteFacade::HandleExperimentGet);
    bind_method("experiment/cancel", &AssistantRemoteFacade::HandleExperimentCancel);
    bind_method("experiment/logs", &AssistantRemoteFacade::HandleExperimentLogs);
    bind_method("result/read_full", &AssistantRemoteFacade::HandleResultReadFull);
    bind_method("approval/extract_material",
                &AssistantRemoteFacade::HandleApprovalExtractMaterial);
}

}  // namespace lubancode::app
