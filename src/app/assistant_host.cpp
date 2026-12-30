// assistant_host.hpp 的实现。装配序(§四):
//   1. 解析参数根/状态根/profile;配置装载 + 活配置快照(首配模型后
//      新会话吃到新配置);
//   2. LocalWebServer 起监听(资源门/端口门先过)→ WebAuthService 装门;
//   3. 拿 profile 锁(此时端口已知,锁账写全;撞活实例→验明正身只开
//      它的页面,不杀原进程);
//   4. app_server::Server(助理模式 Detached + 扩展方法面)就绪;
//   5. 接口健康了才开浏览器(--no-open 只打印 URL);
//   6. 主循环:串行服务控制连接(单控制连接 + 显式接管,§六),Ctrl+C/
//      exit 走宽限收口,释放监听与锁。
#include "app/assistant_host.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <share.h>  // _wfsopen 的 _SH_DENYNO
#endif

#include <nlohmann/json.hpp>

#include "agent/prompts.hpp"
#include "app/assistant_channels.hpp"
#include "app/assistant_remote_facade.hpp"
#include "app/assistant_tasks.hpp"
#include "app/assistant_proactive.hpp"
#include "app/assistant_companion.hpp"
#include "app/assistant_updates.hpp"
#include "app/assistant_workspaces.hpp"
#include "app/backend_stack.hpp"
#include "app/cli_options.hpp"
#include "app/node_turn_executor.hpp"
#include "app/tool_runtime.hpp"
#include "app/version.hpp"
#include "app_server/connection_snapshot.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/http_support.hpp"
#include "app_server/local_web_server.hpp"
#include "app_server/protocol.hpp"
#include "app_server/schema.hpp"
#include "app_server/server.hpp"
#include "app_server/session_assembly.hpp"
#include "channel/manager.hpp"  // DefaultChannelsStateRoot(W3 渠道面)
#include "config/config.hpp"
#include "config/model_catalog.hpp"
#include "config/provider_catalog.hpp"
#include "gateway/profile.hpp"
#include "platform/paths.hpp"
#include "platform/process.hpp"
#include "runtime/assembly/builtin_tools.hpp"
#include "tools/agent_tool.hpp"
#include "tools/ask_user.hpp"
#include "tools/path_utils.hpp"
#include "tools/registry.hpp"
#include "tools/todo_tool.hpp"
#include "workspace/identity.hpp"

namespace lubancode::app {

namespace {

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

// 随机凭据(bootstrap/会话/控制口):32 字节十六进制。random_device 是
// 本地一次性配对凭据的合适来源——不是长期密钥,不是跨机秘密。
std::string GenerateSecretHex() {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::random_device source;
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 32; ++i) {
        const unsigned byte = static_cast<unsigned>(source()) & 0xFFu;
        out.push_back(kDigits[(byte >> 4) & 0xF]);
        out.push_back(kDigits[byte & 0xF]);
    }
    return out;
}

std::string MakeBootId() {
    return "asst-" + GenerateSecretHex().substr(0, 16);
}

std::int64_t WallClockMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// ---------------------------------------------------------------------------
// WebAuthService:一次性 bootstrap 凭据 + 会话 cookie(§七)。
// 线程安全(accept 线程与控制口回调并发碰)。
// ---------------------------------------------------------------------------

class WebAuthService {
public:
    WebAuthService(std::int64_t bootstrap_ttl_ms, std::int64_t session_ttl_ms)
        : bootstrap_ttl_ms_(bootstrap_ttl_ms), session_ttl_ms_(session_ttl_ms) {}

    const std::string& control_secret() const { return control_secret_; }

    // 铸一张新的 bootstrap URL(一次性凭据只进 URL fragment,永不进服务
    // 端访问日志——fragment 根本不发到服务端,这里只发放在内存账里)。
    // 悬着的 bootstrap 有帽,旧的自然过期淘汰,不无限攒。
    std::string MakeBootstrapUrl(int port) {
        const std::string secret = GenerateSecretHex();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending_.push_back({secret, SteadyMs() + bootstrap_ttl_ms_});
            while (pending_.size() > 8) {
                pending_.pop_front();
            }
        }
        return "http://127.0.0.1:" + std::to_string(port) + "/#b=" + secret;
    }

    // 一次性消费:恒时比较、限时效、用过即焚(防重放)。任何一路不过都
    // 回 nullopt——话面不区分"没带/带错/过期/用过",不给试探省事。
    std::optional<std::string> ConsumeBootstrap(const std::string& given) {
        if (given.empty() || given.size() > 256) {
            return std::nullopt;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const std::int64_t now = SteadyMs();
        for (auto it = pending_.begin(); it != pending_.end(); ++it) {
            if (app_server::ConstantTimeEqual(given, it->secret)) {
                const bool expired = now > it->expires_at_ms;
                pending_.erase(it);  // 过期/用过都焚
                if (expired) {
                    return std::nullopt;
                }
                const std::string session = GenerateSecretHex();
                sessions_[session] = now + session_ttl_ms_;
                PruneSessionsLocked(now);
                return session;
            }
        }
        return std::nullopt;
    }

    bool ValidateSession(const std::string& value) {
        if (value.empty()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const std::int64_t now = SteadyMs();
        PruneSessionsLocked(now);
        const auto found = sessions_.find(value);
        return found != sessions_.end() && now <= found->second;
    }

    // 控制口凭据校验(锁文件里的 control_secret;恒时比较)。
    bool ValidateControlSecret(const std::string& given) const {
        return app_server::ConstantTimeEqual(given, control_secret_);
    }

private:
    static std::int64_t SteadyMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    void PruneSessionsLocked(std::int64_t now) {
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (now > it->second) {
                it = sessions_.erase(it);
            } else {
                ++it;
            }
        }
    }

    struct SecretEntry {
        std::string secret;
        std::int64_t expires_at_ms;
    };

    mutable std::mutex mutex_;
    std::deque<SecretEntry> pending_;
    std::map<std::string, std::int64_t> sessions_;
    std::int64_t bootstrap_ttl_ms_;
    std::int64_t session_ttl_ms_;
    std::string control_secret_ = GenerateSecretHex();
};

// ---------------------------------------------------------------------------
// 助理实例锁(§四:重复启动/探测失败/锁不明的裁决)。
// 锁账:JSON {schema,pid,bootId,port,controlSecret,startedAtMs}。
// 独占靠 create-new("x" 模式)原子占位——与 GatewayLock 同一把尺;账面
// 字段是助理自己的(port/controlSecret),不复用 GatewayLockRecord。
// ---------------------------------------------------------------------------

struct AssistantLockRecord {
    unsigned long pid = 0;
    std::string boot_id;
    int port = 0;
    std::string control_secret;
    std::int64_t started_at_ms = 0;

    nlohmann::json ToJson() const {
        return nlohmann::json{{"schema", 1},
                              {"pid", pid},
                              {"bootId", boot_id},
                              {"port", port},
                              {"controlSecret", control_secret},
                              {"startedAtMs", started_at_ms}};
    }

    // 读侧容错:缺 pid/bootId/port 的账按"不完整"交回(调用方裁决),坏
    // JSON 按"读不懂"处理。
    enum class ParseStatus { Ok, Incomplete, Unreadable };
    static ParseStatus Parse(const std::string& text, AssistantLockRecord& out) {
        const nlohmann::json json = nlohmann::json::parse(text, nullptr, false);
        if (json.is_discarded() || !json.is_object()) {
            return ParseStatus::Unreadable;
        }
        if (!json.contains("pid") || !json["pid"].is_number_unsigned() ||
            !json.contains("bootId") || !json["bootId"].is_string()) {
            return ParseStatus::Incomplete;
        }
        out = AssistantLockRecord();
        out.pid = json["pid"].get<unsigned long>();
        out.boot_id = json["bootId"].get<std::string>();
        if (json.contains("port") && json["port"].is_number_integer()) {
            out.port = json["port"].get<int>();
        }
        if (json.contains("controlSecret") && json["controlSecret"].is_string()) {
            out.control_secret = json["controlSecret"].get<std::string>();
        }
        if (json.contains("startedAtMs") && json["startedAtMs"].is_number_integer()) {
            out.started_at_ms = json["startedAtMs"].get<std::int64_t>();
        }
        if (out.port <= 0) {
            return ParseStatus::Incomplete;
        }
        return ParseStatus::Ok;
    }
};

class AssistantLock {
public:
    AssistantLock() = default;
    ~AssistantLock() { Release(); }
    AssistantLock(const AssistantLock&) = delete;
    AssistantLock& operator=(const AssistantLock&) = delete;

    struct Outcome {
        enum class Status { Acquired, AliveHolder, BrokenLock, IoError };
        Status status = Status::IoError;
        AssistantLockRecord holder;
        std::string detail;
    };

    // 取锁(实例方法:成功后本对象持锁,析构释放)。
    Outcome TryAcquire(const std::filesystem::path& file, const AssistantLockRecord& self) {
        Release();
        Outcome outcome;
        for (int attempt = 0; attempt < 5; ++attempt) {
            std::error_code ec;
            std::filesystem::create_directories(file.parent_path(), ec);
            if (ec && !file.parent_path().empty()) {
                outcome.detail = "建锁目录失败: " + ec.message();
                return outcome;
            }
            std::FILE* handle = nullptr;
#ifdef _WIN32
            handle = _wfsopen(file.c_str(), L"wbx", _SH_DENYNO);
#else
            handle = std::fopen(file.c_str(), "wbx");
#endif
            if (handle != nullptr) {
                const std::string text = self.ToJson().dump();
                const bool wrote = std::fwrite(text.data(), 1, text.size(), handle) == text.size() &&
                                   std::fflush(handle) == 0;
                std::fclose(handle);
                if (!wrote) {
                    std::filesystem::remove(file, ec);
                    outcome.detail = "锁账写不进";
                    return outcome;
                }
                file_ = file;
                outcome.status = Outcome::Status::Acquired;
                return outcome;
            }
            // 占位撞上:读账核身份。读不懂 = 保守拒(不删不抢);持有者
            // 死透 = 陈旧,清掉重试;活着 = AliveHolder(调用方探健康)。
            std::ifstream in(file, std::ios::binary);
            if (!in) {
                outcome.status = Outcome::Status::BrokenLock;
                outcome.detail = "锁文件在但读不开(权限?): " + platform::PathToUtf8(file);
                return outcome;
            }
            std::stringstream buffer;
            buffer << in.rdbuf();
            AssistantLockRecord existing;
            const AssistantLockRecord::ParseStatus parse =
                AssistantLockRecord::Parse(buffer.str(), existing);
            if (parse != AssistantLockRecord::ParseStatus::Ok) {
                outcome.status = Outcome::Status::BrokenLock;
                outcome.detail = parse == AssistantLockRecord::ParseStatus::Unreadable
                                     ? "锁账读不懂,保守不动: " + platform::PathToUtf8(file)
                                     : "锁账不完整(实例可能在启动窗口里),稍候重试: " +
                                           platform::PathToUtf8(file);
                return outcome;
            }
            if (platform::IsProcessAlive(existing.pid)) {
                outcome.status = Outcome::Status::AliveHolder;
                outcome.holder = existing;
                return outcome;
            }
            std::filesystem::remove(file, ec);  // 陈旧锁,清掉有界重试
        }
        outcome.detail = "锁竞争重试撞满(陈旧锁清了又被占?)";
        return outcome;
    }

    void Release() {
        if (!file_.empty()) {
            std::error_code ec;
            std::filesystem::remove(file_, ec);
            file_.clear();
        }
    }

private:
    std::filesystem::path file_;
};

// ---------------------------------------------------------------------------
// 跨进程探测(重复启动分叉):/healthz 对 bootId、/control/open 拿新 URL。
// 走 net::ConnectTcp + 手写 HTTP/1.1(回环一次性请求,Connection: close)。
// ---------------------------------------------------------------------------

struct HttpProbeResult {
    int status = 0;  // 0 = 连不上/读不回
    std::string body;
};

HttpProbeResult HttpOnce(int port, const std::string& method, const std::string& target,
                         const std::string& body) {
    HttpProbeResult result;
    std::string error;
    app_server::net::Socket socket = app_server::net::ConnectTcp("127.0.0.1", port, error);
    if (!socket.valid()) {
        return result;
    }
    socket.SetRecvTimeoutMs(3000);
    std::string request;
    request += method + " " + target + " HTTP/1.1\r\n";
    request += "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
    if (!body.empty()) {
        request += "Content-Type: text/plain; charset=utf-8\r\n";
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    request += "Connection: close\r\n\r\n";
    request += body;
    if (!socket.SendAll(request)) {
        return result;
    }
    std::string response;
    char buffer[4096];
    while (response.size() <= 64 * 1024) {
        const long got = socket.Recv(buffer, sizeof(buffer));
        if (got <= 0) {
            break;
        }
        response.append(buffer, buffer + got);
        // Connection: close:读空即齐;body 齐不齐由调用方按 Content-Length
        // 或 JSON 可解性裁。
    }
    if (response.rfind("HTTP/1.1 ", 0) == 0 && response.size() > 12) {
        result.status = std::atoi(response.c_str() + 9);
    }
    const std::size_t split = response.find("\r\n\r\n");
    if (split != std::string::npos) {
        result.body = response.substr(split + 4);
    }
    return result;
}

// ---------------------------------------------------------------------------
// 浏览器打开(监听就绪后才调;失败不拦启动——URL 已打印可复制)。
// ---------------------------------------------------------------------------

void OpenBrowserFor(const std::string& url) {
#ifdef _WIN32
    // cmd start 的空标题参数挡住"URL 被当窗口标题"的老坑。
    const platform::ProcessResult result =
        platform::RunProcess({"cmd.exe", "/d", "/c", "start", "", url}, 8000);
    if (result.spawn_failed || result.exit_code != 0) {
        std::fprintf(stderr,
                     "[assistant] 打开浏览器失败,请手动复制上面的地址(%s)\n",
                     result.spawn_error.empty() ? "start 退出码非零" : result.spawn_error.c_str());
    }
#else
    for (const char* opener : {"xdg-open", "open"}) {
        const platform::ProcessResult result = platform::RunProcess({opener, url}, 8000);
        if (!result.spawn_failed && result.exit_code == 0) {
            return;
        }
    }
    std::fprintf(stderr, "[assistant] 打开浏览器失败(xdg-open/open 都不行),请手动复制上面的地址\n");
#endif
}

// ---------------------------------------------------------------------------
// 活配置快照:首配模型后,新 thread 的装配吃到新配置(§六 config 族:
// "区分需重启与新会话生效"——本进程不改已开 thread 的冻结材料,新场吃
// 新账)。线程安全:方法面在读线程,装配工厂在 thread/start(同一条
// 读线程)——但配置方法与装配可能被不同连接碰,仍按共享件加锁。
// ---------------------------------------------------------------------------

class AssistantConfigState {
public:
    struct FullSnapshot {
        config::ConfigResult config_result;
        config::ProviderCatalog provider_catalog;
        config::ModelCatalog model_catalog;
        std::optional<std::string> live_model_override;
        std::optional<std::string> live_effort_override;
        lubancode::ApprovalMode approval_mode = lubancode::ApprovalMode::Default;
    };

    explicit AssistantConfigState(config::ConfigResult initial)
        : current_(std::move(initial)),
          provider_catalog_(config::LoadProviderCatalog()),
          model_catalog_(config::LoadModelCatalog()) {}

    void Update(config::ConfigResult next, bool clear_live_model = false) {
        std::lock_guard<std::mutex> lock(mutex_);
        current_ = std::move(next);
        provider_catalog_ = config::LoadProviderCatalog();
        model_catalog_ = config::LoadModelCatalog();
        if (clear_live_model) {
            live_model_override_.reset();
        }
    }

    void SetLiveOverrides(std::optional<std::string> model,
                          std::optional<std::string> effort,
                          std::optional<lubancode::ApprovalMode> approval) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (model.has_value()) {
            if (model->empty()) {
                live_model_override_.reset();
            } else {
                live_model_override_ = std::move(*model);
            }
        }
        if (effort.has_value()) {
            live_effort_override_ = std::move(*effort);
        }
        if (approval.has_value()) {
            approval_mode_ = *approval;
        }
    }

    void ClearLiveEffort() {
        std::lock_guard<std::mutex> lock(mutex_);
        live_effort_override_.reset();
    }

    config::ConfigResult Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        config::ConfigResult out = current_;
        if (live_model_override_.has_value() && !live_model_override_->empty()) {
            out.config.model = *live_model_override_;
        }
        if (live_effort_override_.has_value()) {
            out.config.think = *live_effort_override_;
        }
        return out;
    }

    FullSnapshot SnapshotFull() const {
        std::lock_guard<std::mutex> lock(mutex_);
        FullSnapshot snap{current_, provider_catalog_, model_catalog_, live_model_override_,
                          live_effort_override_, approval_mode_};
        if (snap.live_model_override.has_value() && !snap.live_model_override->empty()) {
            snap.config_result.config.model = *snap.live_model_override;
        }
        if (snap.live_effort_override.has_value()) {
            snap.config_result.config.think = *snap.live_effort_override;
        }
        return snap;
    }

private:
    mutable std::mutex mutex_;
    config::ConfigResult current_;
    config::ProviderCatalog provider_catalog_;
    config::ModelCatalog model_catalog_;
    std::optional<std::string> live_model_override_;
    std::optional<std::string> live_effort_override_;
    lubancode::ApprovalMode approval_mode_ = lubancode::ApprovalMode::Default;
};

// ---------------------------------------------------------------------------
// 助理扩展方法面(§六:方法族先复用已有,缺口定名再接线;全部 additive,
// 只在助理模式的方法注册器里挂,独立 app-server 不见)。
// 凭据纪律(§五/§七):永不回显密钥,错误话里也不带。
// ---------------------------------------------------------------------------

constexpr const char* kMethodAssistantStatus = "assistant/status";
constexpr const char* kMethodConfigStatus = "config/status";
constexpr const char* kMethodConfigModelSet = "config/model/set";
constexpr const char* kMethodConfigProviderSwitch = "config/provider/switch";
constexpr const char* kMethodConfigTest = "config/test";
// W2 任务/审批/补账方法面(全部 additive;名字表与 RegisterAssistantTaskMethods
// 的注册清单同源)。
constexpr const char* kMethodTaskCreate = "task/create";
constexpr const char* kMethodTaskRunNow = "task/run-now";
constexpr const char* kMethodTaskList = "task/list";
constexpr const char* kMethodTaskRead = "task/read";
constexpr const char* kMethodTaskCancel = "task/cancel";
// W4:周期任务面(pause/resume 透传 V2 CAS 命令;run-now 方法面 W2 已有,
// W4 补页面按钮)。
constexpr const char* kMethodTaskPause = "task/pause";
constexpr const char* kMethodTaskResume = "task/resume";
constexpr const char* kMethodApprovalList = "approval/list";
constexpr const char* kMethodApprovalRespond = "approval/respond";
constexpr const char* kMethodEventsRead = "assistant/events/read";
// W3:渠道面(只读四态投影 + 配对转发)与 V4 系统托管只读投影。
constexpr const char* kMethodChannelList = "channel/list";
constexpr const char* kMethodChannelStatus = "channel/status";
constexpr const char* kMethodChannelPairingRespond = "channel/pairing/respond";
constexpr const char* kMethodServiceStatus = "gateway/service/status";
// 分布式 Control/Node、ExperimentRunner、两层全文同步与审批最小材料方法面。
constexpr const char* kMethodNodeList = "node/list";
constexpr const char* kMethodNodeEnrollToken = "node/enroll_token";
constexpr const char* kMethodNodeRegister = "node/register";
constexpr const char* kMethodNodeHeartbeat = "node/heartbeat";
constexpr const char* kMethodRemoteSessionOpen = "remote/session/open";
constexpr const char* kMethodRemoteSessionList = "remote/session/list";
constexpr const char* kMethodRemoteTurnStart = "remote/turn/start";
constexpr const char* kMethodRemoteTurnInterrupt = "remote/turn/interrupt";
constexpr const char* kMethodRemoteStreamRead = "remote/stream/read";
constexpr const char* kMethodRemoteApprovalList = "remote/approval/list";
constexpr const char* kMethodRemoteApprovalRespond = "remote/approval/respond";
constexpr const char* kMethodExperimentList = "experiment/list";
constexpr const char* kMethodExperimentStart = "experiment/start";
constexpr const char* kMethodExperimentGet = "experiment/get";
constexpr const char* kMethodExperimentCancel = "experiment/cancel";
constexpr const char* kMethodExperimentLogs = "experiment/logs";
constexpr const char* kMethodResultReadFull = "result/read_full";
constexpr const char* kMethodApprovalExtractMaterial = "approval/extract_material";
// Studio multi-workspace, live thread snapshot, and direct approval sync.
constexpr const char* kMethodWorkspaceList = "workspace/list";
constexpr const char* kMethodWorkspaceAdd = "workspace/add";
constexpr const char* kMethodWorkspaceRemove = "workspace/remove";
constexpr const char* kMethodWorkspaceRename = "workspace/rename";
constexpr const char* kMethodWorkspaceInspect = "workspace/inspect";
constexpr const char* kMethodWorkspaceFiles = "workspace/files";
constexpr const char* kMethodWorkspaceFileRead = "workspace/file/read";
constexpr const char* kMethodThreadActive = "thread/active";
constexpr const char* kMethodThreadPolicySet = "thread/policy/set";
constexpr const char* kMethodPermissionRespond = "permission/respond";

struct AssistantIdentity {
    std::string boot_id;
    std::string profile;
    int port = 0;
    std::string cwd;
    std::int64_t started_at_ms = 0;
};

const config::ModelCatalogEntry* FindCatalogModelEntry(const config::ModelCatalog& catalog,
                                                       const std::string& provider_name,
                                                       const std::string& model_slug) {
    if (model_slug.empty()) {
        return nullptr;
    }
    if (!provider_name.empty()) {
        if (const auto* exact = catalog.FindByProviderAndSlug(provider_name, model_slug);
            exact != nullptr) {
            return exact;
        }
    }
    return catalog.FindBySlug(model_slug);
}

nlohmann::json BuildSupportedThinkLevelsJson(const config::ModelCatalogEntry* entry,
                                             const std::vector<std::string>& provider_levels) {
    nlohmann::json levels = nlohmann::json::array();
    if (entry != nullptr && entry->reasoning.declined) {
        return levels;
    }
    if (entry != nullptr && !entry->supported_think_levels.empty()) {
        for (const auto& lv : entry->supported_think_levels) {
            levels.push_back(nlohmann::json{{"effort", lv.effort}, {"description", lv.description}});
        }
        return levels;
    }
    if (entry != nullptr && !entry->reasoning.supported_efforts.empty()) {
        for (const auto& eff : entry->reasoning.supported_efforts) {
            levels.push_back(nlohmann::json{{"effort", eff}, {"description", std::string()}});
        }
        return levels;
    }
    if (!provider_levels.empty()) {
        for (const auto& eff : provider_levels) {
            levels.push_back(nlohmann::json{{"effort", eff}, {"description", std::string()}});
        }
        return levels;
    }
    // Undeclared / custom endpoint: expose standard neutral effort choices
    for (const auto& [eff, desc] : std::vector<std::pair<const char*, const char*>>{
             {"none", "关闭思考"},
             {"low", "轻量推理"},
             {"medium", "均衡推理"},
             {"high", "深度推理"},
             {"xhigh", "最高推理"}}) {
        levels.push_back(nlohmann::json{{"effort", eff}, {"description", desc}});
    }
    return levels;
}

nlohmann::json BuildConfigStatus(const AssistantConfigState::FullSnapshot& snap) {
    const config::ConfigResult& config_result = snap.config_result;
    const config::Config& config = config_result.config;
    const bool configured = config::RequireConfigured(config_result).has_value();
    const config::ProviderConfig* provider =
        config::FindProvider(config.providers, config.active_provider);
    // 密钥只报"有没有、从哪来",绝不回值(inline 打码也不打——根本不回)。
    std::string key_source = "none";
    if (config.auth_mode == config::ProviderAuthMode::Inline) {
        key_source = "inline";
    } else if (config.auth_mode == config::ProviderAuthMode::Env) {
        key_source = "env:" + (provider != nullptr && !provider->key_env.empty()
                                   ? provider->key_env
                                   : std::string("LUBAN_API_KEY"));
    }
    const bool key_configured =
        config.auth_mode == config::ProviderAuthMode::None || !config.auth_token.empty();
    nlohmann::json presets = nlohmann::json::array();
    for (const auto& preset : config::UserAgentPresets()) {
        presets.push_back(
            nlohmann::json{{"id", preset.id}, {"name", preset.name}, {"value", preset.value}});
    }

    const std::string bound_provider =
        config::BoundProviderName(config, config.active_provider);
    const config::ModelCatalogEntry* active_entry =
        FindCatalogModelEntry(snap.model_catalog,
                              bound_provider.empty() ? config.active_provider : bound_provider,
                              config.model);
    const std::size_t context_window_tokens =
        (active_entry != nullptr && active_entry->context_window_tokens.has_value() &&
         *active_entry->context_window_tokens > 0)
            ? *active_entry->context_window_tokens
            : (config.context_window_tokens > 0 ? config.context_window_tokens
                                                : config::kDefaultContextWindowTokens);
    const bool thinking_declined = active_entry != nullptr && active_entry->reasoning.declined;

    auto collect_models_for_provider = [&](const std::string& prov_name,
                                           config::Wire prov_wire,
                                           const std::string& prov_base_url,
                                           const std::string& current_model) {
        nlohmann::json models_arr = nlohmann::json::array();
        std::vector<std::string> seen_ids;
        const auto add_model = [&](const std::string& id, const std::string& display_name,
                                   const std::string& desc, std::size_t ctx_tokens,
                                   const std::string& default_think) {
            if (id.empty()) return;
            if (std::find(seen_ids.begin(), seen_ids.end(), id) != seen_ids.end()) return;
            seen_ids.push_back(id);
            const auto* cat_entry = FindCatalogModelEntry(snap.model_catalog, prov_name, id);
            const std::size_t resolved_ctx =
                ctx_tokens > 0
                    ? ctx_tokens
                    : (cat_entry != nullptr && cat_entry->context_window_tokens.has_value()
                           ? *cat_entry->context_window_tokens
                           : std::size_t{0});
            models_arr.push_back(nlohmann::json{
                {"id", id},
                {"name", display_name.empty() ? id : display_name},
                {"description", desc},
                {"contextWindowTokens", resolved_ctx},
                {"defaultThink", default_think},
                {"supportedThinkLevels", BuildSupportedThinkLevelsJson(cat_entry, {})},
            });
        };

        if (!current_model.empty()) {
            const auto* cur_cat = FindCatalogModelEntry(snap.model_catalog, prov_name, current_model);
            add_model(current_model,
                      cur_cat != nullptr && !cur_cat->display_name.empty() ? cur_cat->display_name
                                                                           : current_model,
                      cur_cat != nullptr ? cur_cat->description : std::string(),
                      cur_cat != nullptr && cur_cat->context_window_tokens.has_value()
                          ? *cur_cat->context_window_tokens
                          : std::size_t{0},
                      cur_cat != nullptr ? cur_cat->default_think : std::string());
        }

        const config::ProviderPreset* matched_preset =
            !prov_name.empty() ? snap.provider_catalog.FindProvider(prov_name) : nullptr;
        if (matched_preset == nullptr && !prov_base_url.empty()) {
            for (const auto& preset : snap.provider_catalog.providers) {
                if (preset.wire == prov_wire && preset.base_url == prov_base_url) {
                    matched_preset = &preset;
                    break;
                }
            }
        }
        if (matched_preset != nullptr) {
            for (const auto& m : matched_preset->models) {
                add_model(m.id, m.name, m.description,
                          m.context_window_tokens.value_or(0), m.default_think);
            }
        }
        for (const auto& entry : snap.model_catalog.models) {
            if (!prov_name.empty() && entry.provider_id == prov_name) {
                add_model(entry.slug, entry.display_name, entry.description,
                          entry.context_window_tokens.value_or(0), entry.default_think);
            }
        }
        return models_arr;
    };

    nlohmann::json providers_json = nlohmann::json::array();
    for (const auto& p : config.providers) {
        bool p_key_ok = p.auth == config::ProviderAuthMode::None || !p.api_key.empty();
        if (!p_key_ok && p.auth == config::ProviderAuthMode::Env && !p.key_env.empty()) {
            const char* env_v = std::getenv(p.key_env.c_str());
            p_key_ok = (env_v != nullptr && *env_v != '\0');
        }
        const bool is_active = (p.name == config.active_provider);
        const std::string p_model = is_active && !config.model.empty() ? config.model : p.model;
        providers_json.push_back(nlohmann::json{
            {"name", p.name},
            {"model", p_model},
            {"wire", config::ProviderWireName(p.wire)},
            {"baseUrl", p.base_url},
            {"authMode", config::ProviderAuthModeName(p.auth)},
            {"keyEnv", p.key_env},
            {"apiKeyConfigured", p_key_ok},
            {"reasoningEffort", is_active ? config.think : p.model_reasoning_effort},
            {"contextWindowTokens", p.context_window_tokens},
            {"active", is_active},
            {"models", collect_models_for_provider(p.name, p.wire, p.base_url, p_model)},
        });
    }

    nlohmann::json catalog_models = collect_models_for_provider(
        config.active_provider, config.wire, config.base_url, config.model);
    if (catalog_models.size() <= 1) {
        // Also surface wire-compatible builtin preset models so users with custom
        // gateway baseUrl can still pick common models in one click.
        std::vector<std::string> seen;
        for (const auto& item : catalog_models) {
            if (item.contains("id") && item["id"].is_string()) {
                seen.push_back(item["id"].get<std::string>());
            }
        }
        for (const auto& preset : snap.provider_catalog.providers) {
            if (preset.wire != config.wire) continue;
            for (const auto& m : preset.models) {
                if (m.id.empty() ||
                    std::find(seen.begin(), seen.end(), m.id) != seen.end()) {
                    continue;
                }
                seen.push_back(m.id);
                const auto* cat_entry = FindCatalogModelEntry(snap.model_catalog, preset.id, m.id);
                catalog_models.push_back(nlohmann::json{
                    {"id", m.id},
                    {"name", m.name.empty() ? m.id : m.name},
                    {"description", m.description},
                    {"providerPreset", preset.name},
                    {"contextWindowTokens", m.context_window_tokens.value_or(0)},
                    {"defaultThink", m.default_think},
                    {"supportedThinkLevels", BuildSupportedThinkLevelsJson(cat_entry, {})},
                });
                if (catalog_models.size() >= 24) break;
            }
            if (catalog_models.size() >= 24) break;
        }
    }

    nlohmann::json provider_presets = nlohmann::json::array();
    for (const auto& preset : snap.provider_catalog.providers) {
        provider_presets.push_back(nlohmann::json{
            {"id", preset.id},
            {"name", preset.name},
            {"description", preset.description},
            {"wire", config::ProviderWireName(preset.wire)},
            {"baseUrl", preset.base_url},
            {"keyEnv", preset.key_env},
            {"defaultModel", preset.default_model},
        });
    }

    nlohmann::json available_providers = nlohmann::json::array();
    for (const auto& entry : config.providers) {
        available_providers.push_back(nlohmann::json{{"name", entry.name},
                                                     {"model", entry.model},
                                                     {"wire", config::ProviderWireName(entry.wire)}});
    }

    return nlohmann::json{
        {"configured", configured},
        {"provider", config.active_provider},
        {"model", config.model},
        {"wire", config::ProviderWireName(config.wire)},
        {"baseUrl", config.base_url},
        {"apiKeyConfigured", key_configured},
        {"apiKeySource", key_source},
        {"userAgent", config::ResolveUserAgentValue(config.user_agent)},
        {"userAgentPresets", std::move(presets)},
        {"availableProviders", std::move(available_providers)},
        {"reasoningEffort", config.think},
        {"approvalMode", ApprovalModeMachineName(snap.approval_mode)},
        {"contextWindowTokens", context_window_tokens},
        {"thinkingDeclined", thinking_declined},
        {"supportedThinkLevels",
         BuildSupportedThinkLevelsJson(active_entry, config.provider_think_levels)},
        {"providers", std::move(providers_json)},
        {"catalogModels", std::move(catalog_models)},
        {"providerPresets", std::move(provider_presets)},
    };
}

void RegisterAssistantMethods(app_server::Dispatcher& dispatcher,
                              const std::shared_ptr<AssistantConfigState>& config_state,
                              const AssistantIdentity& identity,
                              const std::shared_ptr<AssistantAutomationFace>& task_face,
                              const std::shared_ptr<RebuildableBackend>& chat_backend,
                              const std::shared_ptr<RebuildableBackend>& automation_backend,
                              const std::shared_ptr<AssistantRemoteFacade>& remote_facade) {
    // assistant/status:实例健康快照(页头用;停止助理走既有 shutdown)。
    dispatcher.RegisterMethod(
        kMethodAssistantStatus,
        [identity, task_face, remote_facade](const app_server::IncomingRequest& request,
                                             app_server::DispatchContext&)
            -> std::optional<nlohmann::json> {
            if (!request.params.is_object()) {
                return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                             "assistant/status: params 须是对象");
            }
            nlohmann::json result = nlohmann::json::object();
            result["bootId"] = identity.boot_id;
            result["profile"] = identity.profile;
            result["port"] = identity.port;
            result["cwd"] = identity.cwd;
            result["lubancodeVersion"] = std::string(kVersion);
            result["workLifetime"] = "detached";
            result["uptimeMs"] = WallClockMs() - identity.started_at_ms;
            // W2:任务面可用性(锁被同 profile gateway 占时如实报,页面
            // 显示"任务面不可用",聊天线不受影响)。
            nlohmann::json automation;
            automation["available"] = task_face->available();
            if (!task_face->available()) {
                automation["reason"] = task_face->unavailable_reason();
            }
            result["automation"] = std::move(automation);
            if (remote_facade != nullptr) {
                remote_facade->AugmentStatus(result);
            } else {
                result["nodes"] = nlohmann::json::array();
                result["uiSeq"] = 0;
            }
            return app_server::MakeResult(request.id, std::move(result));
        });

    // config/status:当前生效配置投影(零密钥)。
    dispatcher.RegisterMethod(
        kMethodConfigStatus,
        [config_state](const app_server::IncomingRequest& request, app_server::DispatchContext&)
            -> std::optional<nlohmann::json> {
            if (!request.params.is_object()) {
                return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                             "config/status: params 须是对象");
            }
            return app_server::MakeResult(request.id,
                                          BuildConfigStatus(config_state->SnapshotFull()));
        });

    // config/model/set:定点保存模型配置(provider 名缺省 "assistant")。
    // 保存与连接检查分开(§五:"测试连接失败与配置保存成功分开显示")。
    dispatcher.RegisterMethod(
        kMethodConfigModelSet,
        [config_state, chat_backend, automation_backend](
            const app_server::IncomingRequest& request, app_server::DispatchContext&)
            -> std::optional<nlohmann::json> {
            const nlohmann::json& params = request.params;
            if (!params.is_object()) {
                return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                             "config/model/set: params 须是对象");
            }
            const auto read_string = [&params](const char* key) -> std::string {
                if (params.contains(key) && params[key].is_string()) {
                    return params[key].get<std::string>();
                }
                return std::string();
            };
            const config::ConfigResult snapshot = config_state->Snapshot();
            std::string target_name = read_string("name");
            if (target_name.empty()) {
                target_name = !snapshot.config.active_provider.empty()
                                  ? snapshot.config.active_provider
                                  : std::string("assistant");
            }
            const config::ProviderConfig* existing =
                config::FindProvider(snapshot.config.providers, target_name);
            config::ProviderConfig provider = existing != nullptr ? *existing : config::ProviderConfig{};
            provider.name = target_name;
            const std::string given_base_url = read_string("baseUrl");
            if (!given_base_url.empty()) {
                provider.base_url = given_base_url;
            }
            const std::string given_model = read_string("model");
            if (!given_model.empty()) {
                provider.model = given_model;
            }
            if (params.contains("reasoningEffort") && params["reasoningEffort"].is_string()) {
                provider.model_reasoning_effort = params["reasoningEffort"].get<std::string>();
            }
            const std::string wire_name = read_string("wire");
            if (!wire_name.empty()) {
                const auto wire = config::ParseProviderWire(wire_name);
                if (!wire.has_value()) {
                    return app_server::MakeError(
                        request.id, app_server::kErrInvalidParams,
                        "config/model/set: wire 认不得 \"" + wire_name +
                            "\"(认 anthropic|responses|chat|google-generate-content)");
                }
                provider.wire = *wire;
            }
            if (params.contains("userAgent")) {
                if (!params["userAgent"].is_string()) {
                    return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                                 "config/model/set: userAgent 须是字符串");
                }
                const std::string raw_ua = params["userAgent"].get<std::string>();
                const auto ua_valid = config::ValidateUserAgentValue(raw_ua);
                if (!ua_valid.has_value()) {
                    return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                                 "config/model/set: " + ua_valid.error());
                }
                provider.user_agent = config::ResolveUserAgentValue(raw_ua);
            }
            const std::string auth_mode_str = read_string("authMode");
            const std::string api_key = read_string("apiKey");
            const std::string key_env = read_string("keyEnv");
            if (auth_mode_str == "none") {
                provider.auth = config::ProviderAuthMode::None;
                provider.key_env.clear();
            } else if (!api_key.empty()) {
                provider.auth = config::ProviderAuthMode::Inline;
                provider.api_key = api_key;
            } else if (!key_env.empty()) {
                provider.auth = config::ProviderAuthMode::Env;
                provider.key_env = key_env;
            } else if (existing == nullptr) {
                return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                             "config/model/set: apiKey 与 keyEnv 至少给一个");
            }
            if (provider.base_url.empty() || provider.model.empty()) {
                return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                             "config/model/set: baseUrl 与 model 都要有");
            }
            // 保存:同名已存在走 Replace(再配置),否则 Add;然后置 active。
            const bool exists = existing != nullptr;
            auto saved = exists ? config::ReplaceProviderInGlobalConfig(provider.name, provider)
                                : config::AddProviderToGlobalConfig(provider);
            if (!saved.has_value()) {
                return app_server::MakeError(request.id, app_server::kErrInternalError,
                                             "config/model/set: 保存失败——" + saved.error(),
                                             nlohmann::json{{"code", "config_write_failed"}});
            }
            const auto activated = config::SetActiveProviderInGlobalConfig(provider.name);
            if (!activated.has_value()) {
                return app_server::MakeError(request.id, app_server::kErrInternalError,
                                             "config/model/set: 保存了但激活失败——" +
                                                 activated.error(),
                                             nlohmann::json{{"code", "config_write_failed"}});
            }
            if (params.contains("reasoningEffort") && params["reasoningEffort"].is_string()) {
                config_state->SetLiveOverrides(std::nullopt,
                                               params["reasoningEffort"].get<std::string>(),
                                               std::nullopt);
            }
            const auto reloaded = config::LoadFromEnv();
            if (reloaded.has_value()) {
                config_state->Update(*reloaded, /*clear_live_model=*/true);
                if (chat_backend != nullptr) {
                    chat_backend->Rebuild(reloaded->config);
                }
                if (automation_backend != nullptr) {
                    automation_backend->Rebuild(reloaded->config);
                }
            }
            nlohmann::json result = nlohmann::json::object();
            result["saved"] = true;
            result["provider"] = provider.name;
            result["model"] = provider.model;
            result["userAgent"] = provider.user_agent;
            result["savedTo"] = saved->path;
            if (saved->outcome == platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
                result["durability"] = "unconfirmed";
            }
            return app_server::MakeResult(request.id, std::move(result));
        });

    // config/provider/switch:对话框快捷切换 Provider / 模型 / Think 推理档位 / 默认审批模式。
    dispatcher.RegisterMethod(
        kMethodConfigProviderSwitch,
        [config_state, chat_backend, automation_backend](
            const app_server::IncomingRequest& request, app_server::DispatchContext&)
            -> std::optional<nlohmann::json> {
            const nlohmann::json& params = request.params;
            if (!params.is_object()) {
                return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                             "config/provider/switch: params 须是对象");
            }
            const config::ConfigResult snapshot = config_state->Snapshot();
            std::string target_provider = snapshot.config.active_provider;
            bool provider_changed = false;

            if (params.contains("provider") && !params["provider"].is_null()) {
                if (!params["provider"].is_string()) {
                    return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                                 "config/provider/switch: provider 须是字符串");
                }
                const std::string req_prov = params["provider"].get<std::string>();
                if (!req_prov.empty() && req_prov != snapshot.config.active_provider) {
                    if (config::FindProvider(snapshot.config.providers, req_prov) == nullptr) {
                        return app_server::MakeError(
                            request.id, app_server::kErrInvalidParams,
                            "config/provider/switch: 未找到已配置的 provider: " + req_prov);
                    }
                    const auto activated = config::SetActiveProviderInGlobalConfig(req_prov);
                    if (!activated.has_value()) {
                        return app_server::MakeError(
                            request.id, app_server::kErrInternalError,
                            "config/provider/switch: 切换 provider 失败——" + activated.error());
                    }
                    target_provider = req_prov;
                    provider_changed = true;
                    config_state->ClearLiveEffort();
                }
            }

            std::optional<std::string> next_live_model;
            if (provider_changed) {
                next_live_model = std::string();  // clear previous model override
            }
            if (params.contains("model") && !params["model"].is_null()) {
                if (!params["model"].is_string()) {
                    return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                                 "config/provider/switch: model 须是字符串");
                }
                const std::string req_model = params["model"].get<std::string>();
                if (!req_model.empty()) {
                    next_live_model = req_model;
                    if (const auto global_path = config::GlobalConfigFilePath();
                        global_path.has_value()) {
                        bool updated_in_provider = false;
                        if (!target_provider.empty()) {
                            const auto up = config::UpdateProviderModelInConfigFile(
                                *global_path, target_provider, req_model);
                            updated_in_provider = up.has_value() && *up;
                        }
                        if (!updated_in_provider) {
                            (void)config::UpdateModelInConfigFile(*global_path, req_model);
                        }
                        if (const auto catalog_path = config::ModelCatalogPath();
                            catalog_path.has_value()) {
                            (void)config::RememberModelChoiceInCatalog(
                                *catalog_path, target_provider, req_model, req_model);
                        }
                    }
                }
            }

            std::optional<std::string> next_effort;
            if (params.contains("reasoningEffort") && !params["reasoningEffort"].is_null()) {
                if (!params["reasoningEffort"].is_string()) {
                    return app_server::MakeError(
                        request.id, app_server::kErrInvalidParams,
                        "config/provider/switch: reasoningEffort 须是字符串");
                }
                const std::string req_effort = params["reasoningEffort"].get<std::string>();
                next_effort = req_effort;
                if (!target_provider.empty()) {
                    const auto latest = config::LoadFromEnv();
                    if (latest.has_value()) {
                        if (const auto* existing =
                                config::FindProvider(latest->config.providers, target_provider);
                            existing != nullptr) {
                            config::ProviderConfig updated = *existing;
                            updated.model_reasoning_effort = req_effort;
                            (void)config::ReplaceProviderInGlobalConfig(target_provider, updated);
                        }
                    }
                }
            }

            std::optional<lubancode::ApprovalMode> next_approval;
            if (params.contains("approvalMode") && !params["approvalMode"].is_null()) {
                if (!params["approvalMode"].is_string()) {
                    return app_server::MakeError(
                        request.id, app_server::kErrInvalidParams,
                        "config/provider/switch: approvalMode 须是字符串");
                }
                const auto parsed =
                    ParseApprovalMode(params["approvalMode"].get<std::string>());
                if (!parsed.has_value()) {
                    return app_server::MakeError(
                        request.id, app_server::kErrInvalidParams,
                        "config/provider/switch: approvalMode 仅支持 default|accept_edits|auto|dont_ask|yolo");
                }
                next_approval = *parsed;
            }

            const auto reloaded = config::LoadFromEnv();
            if (reloaded.has_value()) {
                config_state->Update(*reloaded, /*clear_live_model=*/false);
                if (chat_backend != nullptr) {
                    chat_backend->Rebuild(reloaded->config);
                }
                if (automation_backend != nullptr) {
                    automation_backend->Rebuild(reloaded->config);
                }
            }
            config_state->SetLiveOverrides(next_live_model, next_effort, next_approval);
            return app_server::MakeResult(request.id,
                                          BuildConfigStatus(config_state->SnapshotFull()));
        });

    // config/test:端点连通检查(如实:只验 TCP 可达,不冒充"鉴权通过")。
    // 有界:探测线程 + 8 秒 deadline,读线程不被慢 DNS/黑洞 IP 吊死。
    dispatcher.RegisterMethod(
        kMethodConfigTest,
        [config_state](const app_server::IncomingRequest& request, app_server::DispatchContext&)
            -> std::optional<nlohmann::json> {
            const config::ConfigResult snapshot = config_state->Snapshot();
            const std::string& base_url = snapshot.config.base_url;
            if (base_url.rfind("http://", 0) != 0 && base_url.rfind("https://", 0) != 0) {
                return app_server::MakeResult(
                    request.id, nlohmann::json{{"reachable", false},
                                               {"detail", "baseUrl 未配置或不合法(先保存模型配置)"}});
            }
            std::string rest = base_url.substr(base_url.find("://") + 3);
            const std::size_t slash = rest.find('/');
            const std::string host_port = slash == std::string::npos ? rest : rest.substr(0, slash);
            std::string host = host_port;
            int port = base_url.rfind("https://", 0) == 0 ? 443 : 80;
            const std::size_t colon = host_port.rfind(':');
            if (colon != std::string::npos) {
                host = host_port.substr(0, colon);
                port = std::atoi(host_port.c_str() + colon + 1);
            }
            if (host.empty() || port <= 0) {
                return app_server::MakeResult(request.id,
                                              nlohmann::json{{"reachable", false},
                                                             {"detail", "baseUrl 主机/端口解析不出"}});
            }
            std::future<bool> probe = std::async(std::launch::async, [host, port]() {
                std::string error;
                app_server::net::Socket socket = app_server::net::ConnectTcp(host, port, error);
                return socket.valid();
            });
            const std::future_status status = probe.wait_for(std::chrono::seconds(8));
            nlohmann::json result = nlohmann::json::object();
            if (status == std::future_status::timeout) {
                result["reachable"] = false;
                result["detail"] = "8 秒内连不上 " + host + ":" + std::to_string(port);
            } else {
                const bool reachable = probe.get();
                result["reachable"] = reachable;
                result["detail"] = reachable ? "TCP 可达(只验端点连通,不验鉴权与模型)"
                                             : "连不上 " + host + ":" + std::to_string(port);
            }
            return app_server::MakeResult(request.id, std::move(result));
        });
}

// initialize 结果的助理扩展(能力声明区分,W0):additive 字段,老前端
// 零感知;独立 app-server 的 initialize 不带这些。
nlohmann::json ExtendInitializeResult(nlohmann::json result) {
    if (!result.contains("capabilities") || !result["capabilities"].is_object()) {
        result["capabilities"] = nlohmann::json::object();
    }
    nlohmann::json& capabilities = result["capabilities"];
    capabilities["mode"] = "assistant";
    capabilities["workLifetime"] = "detached";
    if (!capabilities.contains("methods") || !capabilities["methods"].is_array()) {
        capabilities["methods"] = nlohmann::json::array();
    }
    capabilities["methods"].push_back(kMethodAssistantStatus);
    capabilities["methods"].push_back(kMethodConfigStatus);
    capabilities["methods"].push_back(kMethodConfigModelSet);
    capabilities["methods"].push_back(kMethodConfigProviderSwitch);
    capabilities["methods"].push_back(kMethodConfigTest);
    // W2:任务/审批/补账方法面(方法在;任务面不可用时回稳定错误,
    // 页面对 pending 方法不画可点控件——可用性走 assistant/status)。
    capabilities["methods"].push_back(kMethodTaskCreate);
    capabilities["methods"].push_back(kMethodTaskRunNow);
    capabilities["methods"].push_back(kMethodTaskList);
    capabilities["methods"].push_back(kMethodTaskRead);
    capabilities["methods"].push_back(kMethodTaskCancel);
    capabilities["methods"].push_back(kMethodTaskPause);
    capabilities["methods"].push_back(kMethodTaskResume);
    capabilities["methods"].push_back(kMethodApprovalList);
    capabilities["methods"].push_back(kMethodApprovalRespond);
    capabilities["methods"].push_back(kMethodEventsRead);
    // W3/W4:渠道面(只读投影 + 配对转发)与系统托管只读投影。
    capabilities["methods"].push_back(kMethodChannelList);
    capabilities["methods"].push_back(kMethodChannelStatus);
    capabilities["methods"].push_back(kMethodChannelPairingRespond);
    capabilities["methods"].push_back(kMethodServiceStatus);
    // 分布式 Control/Node、ExperimentRunner、全文同步与审批最小材料方法面。
    capabilities["methods"].push_back(kMethodNodeList);
    capabilities["methods"].push_back(kMethodNodeEnrollToken);
    capabilities["methods"].push_back(kMethodNodeRegister);
    capabilities["methods"].push_back(kMethodNodeHeartbeat);
    capabilities["methods"].push_back(kMethodRemoteSessionOpen);
    capabilities["methods"].push_back(kMethodRemoteSessionList);
    capabilities["methods"].push_back(kMethodRemoteTurnStart);
    capabilities["methods"].push_back(kMethodRemoteTurnInterrupt);
    capabilities["methods"].push_back(kMethodRemoteStreamRead);
    capabilities["methods"].push_back(kMethodRemoteApprovalList);
    capabilities["methods"].push_back(kMethodRemoteApprovalRespond);
    capabilities["methods"].push_back(kMethodExperimentList);
    capabilities["methods"].push_back(kMethodExperimentStart);
    capabilities["methods"].push_back(kMethodExperimentGet);
    capabilities["methods"].push_back(kMethodExperimentCancel);
    capabilities["methods"].push_back(kMethodExperimentLogs);
    capabilities["methods"].push_back(kMethodResultReadFull);
    capabilities["methods"].push_back(kMethodApprovalExtractMaterial);
    capabilities["methods"].push_back(kMethodWorkspaceList);
    capabilities["methods"].push_back(kMethodWorkspaceAdd);
    capabilities["methods"].push_back(kMethodWorkspaceRemove);
    capabilities["methods"].push_back(kMethodWorkspaceRename);
    capabilities["methods"].push_back(kMethodWorkspaceInspect);
    capabilities["methods"].push_back(kMethodWorkspaceFiles);
    capabilities["methods"].push_back(kMethodWorkspaceFileRead);
    capabilities["methods"].push_back(kMethodThreadActive);
    capabilities["methods"].push_back(kMethodThreadPolicySet);
    capabilities["methods"].push_back(kMethodPermissionRespond);
    for (const char* method : AssistantCompanionMethodNames()) {
        capabilities["methods"].push_back(method);
    }
    for (const char* method : AssistantUpdateMethodNames()) {
        capabilities["methods"].push_back(method);
    }
    return result;
}

// ---------------------------------------------------------------------------
// 信号:Ctrl+C 宽限收口(§四)。第一阶段进程随终端退出本就允许,这里
// 给手动 Ctrl+C 一条干净路:置旗→停收新活→收口→落账→释放监听与锁。
// ---------------------------------------------------------------------------

std::atomic<bool>& AssistantStopFlag() {
    static std::atomic<bool> flag{false};
    return flag;
}

void HandleAssistantSignal(int) {
    AssistantStopFlag().store(true);
}

}  // namespace

int RunAssistantMode(const AssistantCliArgs& args) {
    // ---- 1. 根与参数裁决(§四) ----
    const auto state_root = config::StateRootDir();
    if (!state_root.has_value()) {
        std::fprintf(stderr, "assistant: 状态根不可用(应用根变量坏或找不到主目录)\n");
        return 1;
    }
    const std::string profile = args.profile.empty() ? std::string("default") : args.profile;
    if (!gateway::IsValidGatewayProfileName(profile)) {
        std::fprintf(stderr, "assistant: profile 名须是单段名(不带路径): %s\n", profile.c_str());
        return 1;
    }
    const std::filesystem::path profile_dir =
        tools::Utf8ToPath(*state_root) / "assistant" / tools::Utf8ToPath(profile);
    const std::filesystem::path lock_file = profile_dir / "assistant.lock";

    const std::string boot_id = MakeBootId();
    const std::int64_t started_at_ms = WallClockMs();

    // ---- 2. 配置装载(自己的路,与 gateway run 同款;缺模型不拦启动——
    // 首配流程在页内走,§五) ----
    const auto config_result = config::LoadFromEnv();
    if (!config_result.has_value()) {
        std::fprintf(stderr, "assistant: 配置装载失败——%s\n", config_result.error().c_str());
        return 1;
    }
    auto config_state = std::make_shared<AssistantConfigState>(*config_result);

    // ---- 3. 随包网页资源定位(发布包:exe 旁 web/assistant;开发/测试:
    // LUBANCODE_ASSISTANT_WEB 指源码树副本;再退当前目录) ----
    bool studio_mode = args.studio;
    if (!studio_mode) {
        if (const char* env_studio = std::getenv("LUBANCODE_ASSISTANT_STUDIO");
            env_studio != nullptr) {
            const std::string val(env_studio);
            studio_mode = (val == "1" || val == "true");
        }
    }
    std::filesystem::path assets_root;
    if (studio_mode) {
        if (const char* env_studio_web = std::getenv("LUBANCODE_ASSISTANT_STUDIO_WEB");
            env_studio_web != nullptr && *env_studio_web != '\0') {
            assets_root = tools::Utf8ToPath(env_studio_web);
        } else if (const auto executable = platform::ExecutablePath(); executable.has_value()) {
            const std::filesystem::path release_web = executable->parent_path() / "web" / "studio";
            const std::filesystem::path beside_exe =
                (executable->parent_path() / ".." / "apps" / "desktop" / "dist").lexically_normal();
            std::error_code ec;
            if (std::filesystem::exists(release_web, ec) && !ec) {
                assets_root = release_web;
            } else {
                ec.clear();
                if (std::filesystem::exists(beside_exe, ec) && !ec) {
                    assets_root = beside_exe;
                } else {
                    assets_root = std::filesystem::path("apps") / "desktop" / "dist";
                }
            }
        } else {
            assets_root = std::filesystem::path("apps") / "desktop" / "dist";
        }
    } else if (const char* env_web = std::getenv("LUBANCODE_ASSISTANT_WEB");
               env_web != nullptr && *env_web != '\0') {
        assets_root = tools::Utf8ToPath(env_web);
    } else {
        if (const auto executable = platform::ExecutablePath(); executable.has_value()) {
            assets_root = executable->parent_path() / "web" / "assistant";
        } else {
            assets_root = std::filesystem::path("web") / "assistant";
        }
    }

    // ---- 4. WebAuthService + LocalWebServer(先起监听;端口在锁账里要
    // 写全,所以监听先于拿锁;锁撞活实例时这里的监听随进程退出释放) ----
    auto web_auth = std::make_shared<WebAuthService>(2 * 60 * 1000, 24 * 60 * 60 * 1000);
    // 端口汇:系统分配的端口要 Start 之后才知道,而 handle_open 闭包构造
    // 在前——闭包捕这个汇,Start 后填值。
    const std::shared_ptr<std::atomic<int>> port_sink = std::make_shared<std::atomic<int>>(0);
    app_server::LocalWebOptions web_options;
    web_options.port = args.port;
    web_options.assets_root = assets_root;
    if (studio_mode) {
        web_options.manifest = app_server::StudioWebManifest();
        web_options.max_asset_bytes = 8 * 1024 * 1024;
    } else {
        web_options.manifest = app_server::AssistantWebManifest();
    }
    web_options.validate_session = [web_auth](const std::string& value) {
        return web_auth->ValidateSession(value);
    };
    web_options.consume_bootstrap = [web_auth](const std::string& secret) {
        return web_auth->ConsumeBootstrap(secret);
    };
    web_options.handle_open = [web_auth, port_sink](
                                  const std::string& secret) -> std::optional<nlohmann::json> {
        if (!web_auth->ValidateControlSecret(secret)) {
            return std::nullopt;
        }
        const int port = port_sink->load();
        if (port <= 0) {
            return std::nullopt;  // 服务还没就绪(理论到不了,防御)
        }
        return nlohmann::json{{"url", web_auth->MakeBootstrapUrl(port)}};
    };
    web_options.health_body = [boot_id, profile]() {
        return nlohmann::json{{"ok", true},
                              {"service", "lubancode-assistant"},
                              {"bootId", boot_id},
                              {"profile", profile},
                              {"version", std::string(kVersion)},
                              {"pid", platform::CurrentProcessId()}};
    };
    if (const auto root = config::StateRootDir(); root.has_value()) {
        web_options.artifact_dir = *root + "/browser-artifacts";
    }
    const std::string artifact_dir = web_options.artifact_dir;  // move 前留底

    app_server::LocalWebServer web_server(std::move(web_options));
    if (!web_server.Start()) {
        std::fprintf(stderr, "assistant: %s\n", web_server.last_error().c_str());
        return 1;
    }
    port_sink->store(web_server.actual_port());

    // ---- 5. 拿 profile 锁(端口已知,锁账写全) ----
    AssistantLock lock;
    {
        AssistantLockRecord self;
        self.pid = platform::CurrentProcessId();
        self.boot_id = boot_id;
        self.port = web_server.actual_port();
        self.control_secret = web_auth->control_secret();
        self.started_at_ms = started_at_ms;
        const AssistantLock::Outcome lock_outcome = lock.TryAcquire(lock_file, self);
        if (lock_outcome.status == AssistantLock::Outcome::Status::AliveHolder) {
            // 撞活实例:验明正身(/healthz 的 bootId 对锁账)→控制口要新
            // 页面 URL→开页面→退。探测失败/锁不明:报错,不杀原进程、不
            // 复用可疑 URL。
            web_server.Stop();
            const AssistantLockRecord& holder = lock_outcome.holder;
            const HttpProbeResult health = HttpOnce(holder.port, "GET", "/healthz", "");
            nlohmann::json body = nlohmann::json::parse(health.body, nullptr, false);
            const bool verified = health.status == 200 && !body.is_discarded() && body.is_object() &&
                                  body.contains("bootId") && body["bootId"].is_string() &&
                                  body["bootId"].get<std::string>() == holder.boot_id;
            if (!verified) {
                std::fprintf(stderr,
                             "assistant: profile \"%s\" 已有实例持锁(pid %lu),但健康探测没对上"
                             "身份——不杀原进程、不复用可疑 URL。人工确认后处置锁文件:\n  %s\n",
                             profile.c_str(), holder.pid, platform::PathToUtf8(lock_file).c_str());
                return 3;
            }
            if (holder.control_secret.empty()) {
                std::fprintf(stderr,
                             "assistant: 旧实例(pid %lu)健康,但锁账缺控制口凭据——开不了它的"
                             "新页面;请直接用旧实例启动时打印的地址\n",
                             holder.pid);
                return 3;
            }
            const HttpProbeResult open =
                HttpOnce(holder.port, "POST", "/control/open", holder.control_secret);
            nlohmann::json open_body = nlohmann::json::parse(open.body, nullptr, false);
            if (open.status != 200 || open_body.is_discarded() || !open_body.is_object() ||
                !open_body.contains("url") || !open_body["url"].is_string()) {
                std::fprintf(stderr,
                             "assistant: 旧实例(pid %lu)健康,但控制口要不到新页面地址——不复用"
                             "可疑 URL。请直接用旧实例启动时打印的地址\n",
                             holder.pid);
                return 3;
            }
            const std::string url = open_body["url"].get<std::string>();
            std::fprintf(stderr, "assistant: profile \"%s\" 已在运行(pid %lu),打开它的页面\n",
                         profile.c_str(), holder.pid);
            if (!args.no_open) {
                OpenBrowserFor(url);
            } else {
                std::fprintf(stderr, "assistant: --no-open 下不自动开浏览器,它的页面地址:\n  %s\n",
                             url.c_str());
            }
            return 2;
        }
        if (lock_outcome.status != AssistantLock::Outcome::Status::Acquired) {
            web_server.Stop();
            std::fprintf(stderr, "assistant: 拿不到实例锁(%s)\n  %s\n",
                         lock_outcome.status == AssistantLock::Outcome::Status::BrokenLock
                             ? "锁账不明"
                             : "IO 错",
                         lock_outcome.detail.c_str());
            return 3;
        }
    }

    // ---- 6. AppServer(助理模式) ----
    class SharedBackendProxy final : public api::Backend {
    public:
        explicit SharedBackendProxy(std::shared_ptr<RebuildableBackend> shared)
            : shared_(std::move(shared)) {}

        std::expected<void, api::Error> send_stream(
            const api::Request& request,
            const std::function<void(const api::StreamEvent&)>& on_event,
            const std::atomic<bool>* cancel = nullptr) override {
            return shared_->send_stream(request, on_event, cancel);
        }
        std::string SerializeForDiagnostics(const api::Request& request) const override {
            return shared_->SerializeForDiagnostics(request);
        }
        std::expected<std::optional<api::ModelInputSnapshot>, std::string> PrepareModelInput(
            const api::Request& request) const override {
            return shared_->PrepareModelInput(request);
        }
        api::PreparedWireRequest PrepareWireRequest(const api::Request& request) const override {
            return shared_->PrepareWireRequest(request);
        }
        std::optional<api::WireMessageMap> BuildWireMessageMap(
            const api::Request& request) const override {
            return shared_->BuildWireMessageMap(request);
        }
        EffectiveOutputLimit GetEffectiveOutputLimit(const api::Request& request) const override {
            return shared_->GetEffectiveOutputLimit(request);
        }
        void ForceMaxOutputTokensOverride(api::Request& request, int tokens) const override {
            shared_->ForceMaxOutputTokensOverride(request, tokens);
        }

    private:
        std::shared_ptr<RebuildableBackend> shared_;
    };

    struct SubagentRegistryPool {
        std::mutex mutex;
        std::vector<std::unique_ptr<tools::ToolRegistry>> owned;

        tools::ToolRegistry* Adopt(std::unique_ptr<tools::ToolRegistry> reg) {
            std::lock_guard<std::mutex> lock(mutex);
            owned.push_back(std::move(reg));
            return owned.back().get();
        }
    };

    // Outlive app_server::Server so all active/subagent threads can safely borrow references.
    auto chat_backend = std::make_shared<RebuildableBackend>(config_state->Snapshot().config);
    auto subagent_pool = std::make_shared<SubagentRegistryPool>();

    app_server::ServerOptions server_options;
    server_options.workspaces_dir = *state_root + "/workspaces";
    server_options.cwd = platform::CurrentDirUtf8();
    server_options.session_wire = config::ProviderWireName(config_result->config.wire);
    server_options.session_model = config_result->config.model;
    // 助理模式不设 connection_snapshot:首配流程会改配置,启动冻结的快照
    // 会误导;当前连接真值走 config/status(活账)。
    server_options.session_provider =
        config::BoundProviderName(config_result->config, config_result->config.active_provider);
    server_options.max_steps_per_turn = app_server::ResolveMaxStepsPerTurn(*config_result);
    // W0 断线合同:Detached——关标签/刷新/断 WS 只撤订阅,不取消已受理
    // 工作;停止任务是 turn/interrupt,停止助理是 shutdown。
    server_options.work_lifetime = app_server::ServerOptions::WorkLifetime::Detached;
    // assembly_factory、before_turn_hook 与 after_turn_hook 在 §7f
    // (companion_face 构造后)统一装配,以便按 cwd 隔离伴侣专属工作区。
    server_options.live_turn_policy =
        [config_state](const std::string& model_override,
                       const std::optional<std::string>& effort_override) {
            const auto snap = config_state->SnapshotFull();
            const config::Config& cfg = snap.config_result.config;
            app_server::ServerOptions::LiveTurnPolicy policy;
            const std::string bound = config::BoundProviderName(cfg, cfg.active_provider);
            policy.provider = bound.empty() ? cfg.active_provider : bound;
            policy.wire = config::ProviderWireName(cfg.wire);
            policy.model = !model_override.empty() ? model_override : cfg.model;
            policy.reasoning_effort =
                effort_override.has_value() ? *effort_override : cfg.think;
            policy.approval_mode = snap.approval_mode;
            policy.context_window_tokens =
                cfg.context_window_tokens > 0 ? cfg.context_window_tokens
                                              : config::kDefaultContextWindowTokens;
            if (const auto* entry =
                    FindCatalogModelEntry(snap.model_catalog, policy.provider, policy.model);
                entry != nullptr) {
                policy.reasoning = config::AdaptReasoningForWire(entry->reasoning, cfg.wire);
                policy.model_instructions = entry->base_instructions;
                if (entry->context_window_tokens.has_value() &&
                    *entry->context_window_tokens > 0) {
                    policy.context_window_tokens = *entry->context_window_tokens;
                }
            }
            return policy;
        };
    const AssistantIdentity identity{boot_id, profile, web_server.actual_port(),
                                     platform::CurrentDirUtf8(), started_at_ms};

    // ---- 7. W2 任务底座:事件账 + 审批 broker + automation 泵(进程内
    // 直驱,详见 docs/features/assistant-web/README.md §三的并轨定案)。
    // 锁被同 profile gateway 占/账开不了 → 任务面禁用(方法回稳定错误,
    // 页面如实显示),聊天线照常。backend/registry 是泵的借用件,活到
    // 本函数栈收口(runtime 先于它们析构)。
    auto event_hub = std::make_shared<AssistantEventHub>(boot_id);
    const char* approval_timeout_env = std::getenv("LUBANCODE_ASSISTANT_APPROVAL_TIMEOUT_MS");
    const std::int64_t approval_timeout_ms =
        approval_timeout_env != nullptr && *approval_timeout_env != '\0' &&
                std::atoll(approval_timeout_env) > 0
            ? std::atoll(approval_timeout_env)
            : 120 * 1000;
    auto approval_broker =
        std::make_shared<AssistantApprovalBroker>(event_hub.get(), approval_timeout_ms);
    // 泵的 backend 用可换血壳(线程安全):首配模型后 config/model/set
    // 同步 Rebuild,新任务吃新连接;在飞请求持旧内芯跑到完,不撕流。
    auto automation_backend = std::make_shared<RebuildableBackend>(
        config_state->Snapshot().config);
    auto automation_registry = std::make_unique<tools::ToolRegistry>(
        BuildBaseToolRegistry({}, config_state->Snapshot().config.search));
    const gateway::GatewayProfilePaths gateway_paths =
        gateway::ResolveGatewayProfilePaths(gateway::DefaultGatewayRoot(), profile);
    auto task_face =
        std::make_shared<AssistantAutomationFace>(gateway_paths, event_hub.get(),
                                                   approval_broker.get());
    std::unique_ptr<AssistantAutomationRuntime> automation_runtime;
    {
        AssistantAutomationRuntime::Options automation_options;
        automation_options.paths = gateway_paths;
        automation_options.workspaces_root = tools::Utf8ToPath(*state_root) / "workspaces";
        automation_options.workspace_identity =
            workspace::ResolveWorkspaceIdentity(std::filesystem::current_path(),
                                                tools::Utf8ToPath(*state_root))
                .value_or(workspace::MakeFallbackIdentity(std::filesystem::current_path()));
        automation_options.cwd_utf8 = platform::CurrentDirUtf8();
        automation_options.lubancode_version = std::string(kVersion);
        automation_options.wire_name =
            config::ProviderWireName(config_state->Snapshot().config.wire);
        automation_options.model = config_state->Snapshot().config.model;
        automation_options.approval_timeout_ms = approval_timeout_ms;
        automation_options.max_steps_per_turn = 32;  // 与 gateway run 同款预算
        automation_options.max_wall_secs = 600;
        // 批次执行策略(只读并行单 P3 宿主接线):与聊天线(app-server 装配
        // 折 config)同一条解析轴,任务线也吃当时的活账快照。
        automation_options.tool_batch_strategy =
            agent::ParseToolBatchStrategy(config_state->Snapshot().config.agent.tool_execution)
                .value_or(agent::ToolBatchStrategy::Exclusive);
        automation_options.parallel_read_concurrency = agent::ClampParallelReadConcurrency(
            config_state->Snapshot().config.agent.parallel_read_concurrency);
        // 模型名走活账:首配/换配后新任务吃新模型(在飞不追改)。
        automation_options.model_provider = [config_state]() {
            return config_state->Snapshot().config.model;
        };
        auto opened = AssistantAutomationRuntime::Open(
            *automation_backend, *automation_registry, std::move(automation_options),
            event_hub.get(), approval_broker);
        if (opened.runtime != nullptr) {
            automation_runtime = std::move(opened.runtime);
            std::fprintf(stderr,
                         "  自动任务: 已接线(单次任务/审批/结果;关网页照跑,重开补账)\n");
        } else {
            task_face->set_available(false);
            task_face->set_unavailable_reason(opened.unavailable_reason);
            std::fprintf(stderr, "[assistant] 任务面不可用: %s(聊天线不受影响)\n",
                         opened.unavailable_reason.c_str());
        }
    }

    // ---- 7b. W3 渠道面 + W4 系统托管只读投影(全只读/转发,不占锁:
    // 渠道连接归 gateway run 持锁实例,助理只是读同一棵状态树;配对批准
    // 经 gateway 的 pairing 控制命令转发给那只实例)。 ----
    AssistantChannelFace::Options channel_options;
    channel_options.channels_state_root = channel::DefaultChannelsStateRoot();
    channel_options.gateway_paths = gateway_paths;
    if (const auto config_file = config::GlobalConfigFilePath(); config_file.has_value()) {
        channel_options.config_path = tools::Utf8ToPath(*config_file);
    }
    channel_options.model_probe = [config_state]() -> std::pair<bool, std::string> {
        const auto snapshot = config_state->Snapshot();
        const auto ready = config::RequireConfigured(snapshot);
        if (ready.has_value()) {
            return {true, std::string()};
        }
        return {false, ready.error()};
    };
    auto channel_face = std::make_shared<AssistantChannelFace>(std::move(channel_options));

    // ---- 7c. 分布式 Control/Node 门面、可选 ExperimentRunner 桥、两层全文同步与审批最小材料 ----
    std::shared_ptr<AssistantRemoteFacade> remote_facade;
    {
        AssistantRemoteFacade::Options remote_options;
        remote_options.state_dir = profile_dir / "remote_control";
        remote_options.default_project_path = platform::CurrentDirUtf8();
        std::string control_listen;
        if (const char* env_listen = std::getenv("LUBANCODE_ASSISTANT_CONTROL_LISTEN");
            env_listen != nullptr && *env_listen != '\0') {
            control_listen = env_listen;
        }
        if (const char* env_secret = std::getenv("LUBANCODE_ASSISTANT_CONTROL_SECRET");
            env_secret != nullptr && *env_secret != '\0') {
            remote_options.shared_node_secret = env_secret;
        }
        if (const char* runner_root = std::getenv("LUBANCODE_ASSISTANT_RUNNER_STATE_ROOT");
            runner_root != nullptr && *runner_root != '\0') {
            remote_options.runner_state_root = tools::Utf8ToPath(runner_root);
        }
        if (const char* runner_id = std::getenv("LUBANCODE_ASSISTANT_RUNNER_ID");
            runner_id != nullptr && *runner_id != '\0') {
            remote_options.runner_id = runner_id;
        }
        remote_options.event_sink = [event_hub](const std::string& method,
                                                const nlohmann::json& params) {
            event_hub->Push(method, params);
        };
        auto created_remote = AssistantRemoteFacade::Create(std::move(remote_options));
        if (created_remote.has_value()) {
            remote_facade = std::move(*created_remote);
            if (!control_listen.empty()) {
                auto started = remote_facade->StartControlHttpServer(control_listen);
                if (started.has_value()) {
                    std::fprintf(stderr, "  远端控制面: %s\n",
                                 remote_facade->control_listen_url().c_str());
                } else {
                    std::fprintf(stderr,
                                 "[assistant] 远端控制面监听启动失败: %s(本地聊天不受影响)\n",
                                 started.error().c_str());
                }
            }
        } else {
            std::fprintf(stderr, "[assistant] 远端节点门面不可用: %s(聊天线不受影响)\n",
                         created_remote.error().c_str());
        }
    }

    // ---- 7d. Studio multi-project workspace face ----
    auto server_holder = std::make_shared<std::atomic<app_server::Server*>>(nullptr);
    AssistantWorkspaceFace::Options workspace_options;
    workspace_options.workspaces_root = tools::Utf8ToPath(*state_root) / "workspaces";
    workspace_options.state_root = tools::Utf8ToPath(*state_root);
    workspace_options.profile_dir = profile_dir;
    workspace_options.event_sink = [event_hub](const std::string& method,
                                               const nlohmann::json& params) {
        event_hub->Push(method, params);
    };
    workspace_options.active_threads_provider = [server_holder]() {
        if (app_server::Server* srv = server_holder->load(std::memory_order_acquire);
            srv != nullptr) {
            return srv->GetActiveThreadsSnapshot();
        }
        return nlohmann::json{{"threads", nlohmann::json::array()}};
    };
    auto workspace_face = std::make_shared<AssistantWorkspaceFace>(std::move(workspace_options));

    // ---- 7e. Proactive signal & idea inbox face ----
    AssistantProactiveFace::Options proactive_options;
    proactive_options.state_root = tools::Utf8ToPath(*state_root);
    proactive_options.event_sink = [event_hub](const std::string& method,
                                               const nlohmann::json& params) {
        event_hub->Push(method, params);
    };
    auto proactive_face = std::make_shared<AssistantProactiveFace>(std::move(proactive_options));

    // ---- 7f. Digital-life companion face (isolated workspace, empty tools) ----
    AssistantCompanionFace::Options companion_options;
    companion_options.state_root = tools::Utf8ToPath(*state_root);
    companion_options.workspaces_dir = tools::Utf8ToPath(*state_root) / "workspaces";
    companion_options.companion_id = "default";
    companion_options.config_provider = [config_state]() { return config_state->Snapshot(); };
    companion_options.event_sink = [event_hub](const std::string& method,
                                               const nlohmann::json& params) {
        event_hub->Push(method, params);
    };
    auto companion_face = std::make_shared<AssistantCompanionFace>(std::move(companion_options));

    // ---- 7g. Studio & CLI update checker + protected CLI self-update face ----
    auto update_face = std::make_shared<AssistantUpdateFace>();

    // 活配置装配:shared RebuildableBackend 保证会话中途切 provider 立即生效;
    // 伴侣工作区使用空工具表与专属人设,其余开发会话包含 cwd 绑定的核心工具 +
    // web_fetch + todo_write + ask_user + agent(子代理)。
    server_options.assembly_factory =
        [config_state, chat_backend, subagent_pool, companion_face](const std::string& cwd_utf8) {
            const auto full_snap = config_state->SnapshotFull();
            auto snapshot = std::make_shared<config::Config>(full_snap.config_result.config);
            app_server::SessionAssemblyRequest request;
            request.cwd_utf8 = cwd_utf8;
            request.config = snapshot.get();
            request.backend_factory = [chat_backend]() {
                return std::make_unique<SharedBackendProxy>(chat_backend);
            };
            if (companion_face->IsCompanionWorkspace(cwd_utf8)) {
                request.registry_factory = [companion_face]() {
                    return companion_face->BuildCompanionToolRegistry();
                };
                request.system_prompt = companion_face->BuildBaseSystemPrompt();
                request.max_steps_per_turn = 6;
            } else {
                request.registry_factory = [cwd_utf8, chat_backend, subagent_pool, snapshot,
                                            full_snap]() {
                    auto main_reg = BuildSessionCwdToolRegistry(cwd_utf8);
                    if (auto wf = runtime::assembly::CreateLocalTool("web_fetch"); wf != nullptr) {
                        main_reg->Register(std::move(wf));
                    }
                    auto todo_state = std::make_shared<tools::TodoListState>();
                    main_reg->Register(std::make_unique<tools::TodoWriteTool>(todo_state));
                    main_reg->Register(
                        std::make_unique<tools::AskUserTool>(tools::AskUserHandler{}));

                    auto sub_reg_owned = BuildSessionCwdToolRegistry(cwd_utf8);
                    if (auto wf = runtime::assembly::CreateLocalTool("web_fetch"); wf != nullptr) {
                        sub_reg_owned->Register(std::move(wf));
                    }
                    sub_reg_owned->Register(std::make_unique<tools::TodoWriteTool>(
                        std::make_shared<tools::TodoListState>()));
                    tools::ToolRegistry* sub_reg_ptr =
                        subagent_pool->Adopt(std::move(sub_reg_owned));

                    // Explore subagents use sub_reg_ptr with AgentTool's built-in ExploreAllows
                    // read-only tool_filter, preserving SessionCwdTool cwd resolution for read_file & search.
                    const int sub_steps =
                        snapshot->subagent.max_steps_per_turn.value_or(
                            app_server::ResolveMaxStepsPerTurn(full_snap.config_result));
                    auto agent_tool = std::make_unique<tools::AgentTool>(
                        *chat_backend, *sub_reg_ptr, cwd_utf8, snapshot->model, sub_steps,
                        std::string());
                    agent_tool->SetContextWindowTokens(snapshot->context_window_tokens);
                    agent_tool->SetDispatchGovernance(
                        snapshot->subagent.max_active.value_or(config::kDefaultSubagentMaxActive),
                        snapshot->subagent.max_depth.value_or(config::kDefaultSubagentMaxDepth),
                        snapshot->subagent.max_children_per_task.value_or(0),
                        snapshot->subagent.max_tree_nodes.value_or(0));
                    sub_reg_ptr->Register(std::make_unique<tools::AgentDispatchTool>(*agent_tool));
                    main_reg->Register(std::move(agent_tool));
                    return main_reg;
                };
                request.system_prompt =
                    agent::DefaultPersona() +
                    "\n# Runtime Environment\n\n- Session working directory: " + cwd_utf8 + "\n";
                request.max_steps_per_turn =
                    app_server::ResolveMaxStepsPerTurn(full_snap.config_result);
            }
            return app_server::AssembleSession(std::move(request));
        };
    server_options.before_turn_hook =
        [companion_face](const std::string& thread_id, const std::string& cwd_utf8,
                         const std::string& user_text, agent::Agent& agent) {
            companion_face->OnBeforeTurn(thread_id, cwd_utf8, user_text, agent);
        };
    server_options.after_turn_hook =
        [companion_face](const std::string& thread_id, const std::string& cwd_utf8,
                         const std::string& turn_id, const std::string& user_text,
                         const std::string& assistant_text, bool succeeded) {
            companion_face->OnAfterTurn(thread_id, cwd_utf8, turn_id, user_text, assistant_text,
                                        succeeded);
        };

    server_options.extra_method_registrar =
        [config_state, identity, task_face, chat_backend, automation_backend,
         channel_face, remote_facade, workspace_face, proactive_face, companion_face,
         update_face, server_holder](app_server::Dispatcher& dispatcher) {
            RegisterAssistantMethods(dispatcher, config_state, identity, task_face,
                                     chat_backend, automation_backend, remote_facade);
            RegisterAssistantTaskMethods(dispatcher, task_face);
            RegisterAssistantChannelMethods(dispatcher, channel_face);
            RegisterAssistantRemoteMethods(dispatcher, remote_facade);
            RegisterAssistantWorkspaceMethods(dispatcher, workspace_face);
            RegisterAssistantProactiveMethods(dispatcher, proactive_face);
            RegisterAssistantCompanionMethods(dispatcher, companion_face);
            RegisterAssistantUpdateMethods(dispatcher, update_face);
            dispatcher.RegisterMethod(
                kMethodThreadActive,
                [server_holder](const app_server::IncomingRequest& request,
                                app_server::DispatchContext&) -> std::optional<nlohmann::json> {
                    if (!request.params.is_object()) {
                        return app_server::MakeError(request.id, app_server::kErrInvalidParams,
                                                     "thread/active: params 须是对象");
                    }
                    if (app_server::Server* srv = server_holder->load(std::memory_order_acquire);
                        srv != nullptr) {
                        return app_server::MakeResult(request.id, srv->GetActiveThreadsSnapshot());
                    }
                    return app_server::MakeResult(
                        request.id, nlohmann::json{{"threads", nlohmann::json::array()}});
                });
            dispatcher.RegisterMethod(
                kMethodPermissionRespond,
                [server_holder](const app_server::IncomingRequest& request,
                                app_server::DispatchContext&) -> std::optional<nlohmann::json> {
                    const nlohmann::json& params = request.params;
                    if (!params.is_object() || !params.contains("requestId") ||
                        !params["requestId"].is_string() ||
                        params["requestId"].get<std::string>().empty()) {
                        return app_server::MakeError(
                            request.id, app_server::kErrInvalidParams,
                            "permission/respond: params 须是对象且带非空 requestId");
                    }
                    app_server::Server* srv = server_holder->load(std::memory_order_acquire);
                    if (srv == nullptr) {
                        return app_server::MakeError(
                            request.id, app_server::kErrStaleRequestId,
                            "permission/respond: 服务未就绪或已收口",
                            nlohmann::json{{"code", "stale_request_id"}});
                    }
                    const app_server::InteractionResolution res = srv->RespondToInteraction(params);
                    if (!res.ok) {
                        if (res.error_code == "invalid_params") {
                            return app_server::MakeError(
                                request.id, app_server::kErrInvalidParams, res.error_message,
                                nlohmann::json{{"code", "invalid_params"}});
                        }
                        return app_server::MakeError(
                            request.id, app_server::kErrStaleRequestId,
                            res.error_message.empty() ? "stale_request_id" : res.error_message,
                            nlohmann::json{{"code", "stale_request_id"}});
                    }
                    std::string decision_str;
                    if (res.kind == app_server::PendingInteraction::Kind::Approval) {
                        switch (res.approval.decision) {
                            case runtime::InteractionDecision::Accept:
                                decision_str = std::string(app_server::kDecisionAccept);
                                break;
                            case runtime::InteractionDecision::AcceptForSession:
                                decision_str = std::string(app_server::kDecisionAcceptForSession);
                                break;
                            case runtime::InteractionDecision::Decline:
                                decision_str = std::string(app_server::kDecisionDecline);
                                break;
                            case runtime::InteractionDecision::Cancel:
                                decision_str = std::string(app_server::kDecisionCancel);
                                break;
                        }
                    } else {
                        decision_str = res.question.error.empty() ? "answered" : "cancel";
                    }
                    return app_server::MakeResult(
                        request.id, nlohmann::json{{"ok", true},
                                                   {"requestId", res.request_id},
                                                   {"decision", decision_str}});
                });
        };
    server_options.initialize_result_extender = [](nlohmann::json result) {
        return ExtendInitializeResult(std::move(result));
    };
    server_options.browser_artifact_dir = artifact_dir;

    app_server::Server server(
        std::move(server_options),
        [chat_backend]() { return std::make_unique<SharedBackendProxy>(chat_backend); },
        nullptr);
    server_holder->store(&server, std::memory_order_release);

    // 事件出口:hub 进账后推当前活连接(server 快照连接,线程安全);
    // 没人听就只进账,断线不丢——重连走 assistant/events/read 补账。
    app_server::Server* server_ptr = &server;
    event_hub->set_sink([server_ptr](const std::string& method, const nlohmann::json& params) {
        server_ptr->EmitHostEvent(method, params);
    });

    // ---- 7. 服务循环的架子先立起来(accept 线程/信号/看门狗),再开
    // 浏览器——"接口就绪才开浏览器"的接口含 accept 在跑。 ----
    struct ServeState {
        std::mutex queue_mutex;
        std::condition_variable cv;
        std::deque<std::unique_ptr<app_server::WsTransport::Session>> queue;
        std::mutex current_mutex;  // 守 current(接管/收口要跨线程 Close)
        app_server::WsTransport::Session* current = nullptr;
        std::mutex multiplex_mutex;
        std::vector<app_server::WsTransport::Session*> multiplex_sessions;
        std::vector<std::thread> multiplex_threads;
        bool done = false;
    };
    ServeState serve_state;

    std::thread accept_thread([&] {
        web_server.Run([&serve_state, &server](
                           std::unique_ptr<app_server::WsTransport::Session> session,
                           const app_server::ws::HttpRequestHead& head) {
            if (app_server::ws::QueryParam(head.query, "multiplex") == "1") {
                app_server::WsTransport::Session* session_ptr = session.get();
                std::lock_guard<std::mutex> mlock(serve_state.multiplex_mutex);
                if (AssistantStopFlag().load()) {
                    session_ptr->CloseGracefully();
                    return;
                }
                serve_state.multiplex_sessions.push_back(session_ptr);
                serve_state.multiplex_threads.emplace_back(
                    [&server, &serve_state, session_ptr,
                     owned = std::move(session)]() mutable {
                        const app_server::Server::WsServeOutcome outcome =
                            server.ServeWsSessionMultiplexed(owned);
                        {
                            std::lock_guard<std::mutex> lock(serve_state.multiplex_mutex);
                            auto& list = serve_state.multiplex_sessions;
                            list.erase(std::remove(list.begin(), list.end(), session_ptr),
                                       list.end());
                        }
                        owned.reset();
                        if (outcome == app_server::Server::WsServeOutcome::ExitRequested) {
                            AssistantStopFlag().store(true);
                        }
                    });
                return;
            }
            // 接管旗(?takeover=1):显式接管只换控制连接,不停后台任务
            //(§六);旧连接被 Close,在跑回合照旧(Detached)。
            const bool takeover = app_server::ws::QueryParam(head.query, "takeover") == "1";
            {
                std::lock_guard<std::mutex> lock(serve_state.current_mutex);
                if (serve_state.current != nullptr && !takeover) {
                    // 占用通报:一帧话 + 体面收线。页面显示"被占用,可接管"。
                    // 收线必须体面(CloseGracefully):对面升级完多半立刻发了
                    // initialize,这些字节躺在收端缓冲里,closesocket 带未读
                    // 数据在 Windows 上砸 RST,RST 把已排队未确认的通报帧
                    // 一并丢掉——页面/测试收不到通报就只剩"莫名断线"
                    //(macos 照交数据所以绿,windows 丢所以红)。单连接政策
                    // 一寸不放,只是把"拒绝的话"送到再收线。
                    const nlohmann::json notice = nlohmann::json{
                        {"method", "assistant/connection/occupied"},
                        {"params", {{"hint", "takeover"}, {"detail", "已有页面持有控制连接"}}}};
                    session->SendMessage(notice.dump());
                    session->CloseGracefully();
                    return;
                }
                if (serve_state.current != nullptr && takeover) {
                    serve_state.current->Close();  // 线程安全;服务线程随后收线换班
                }
            }
            {
                std::lock_guard<std::mutex> lock(serve_state.queue_mutex);
                serve_state.queue.push_back(std::move(session));
            }
            serve_state.cv.notify_one();
        });
        {
            std::lock_guard<std::mutex> lock(serve_state.queue_mutex);
            serve_state.done = true;
        }
        serve_state.cv.notify_all();
    });

    // Ctrl+C 收口:置旗后由看门狗停监听 + 断当前连接,主循环自然退出。
    std::signal(SIGINT, HandleAssistantSignal);
    std::signal(SIGTERM, HandleAssistantSignal);
    std::thread watchdog([&] {
        while (!AssistantStopFlag().load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
        web_server.Stop();
        {
            std::lock_guard<std::mutex> lock(serve_state.current_mutex);
            if (serve_state.current != nullptr) {
                serve_state.current->Close();
            }
        }
        {
            std::lock_guard<std::mutex> lock(serve_state.multiplex_mutex);
            for (app_server::WsTransport::Session* session_ptr : serve_state.multiplex_sessions) {
                if (session_ptr != nullptr) {
                    session_ptr->Close();
                }
            }
        }
    });

    // ---- 8. URL 就绪→开浏览器(监听/accept/健康都已就绪;打开失败
    // URL 已打印可复制) ----
    const std::string url = web_auth->MakeBootstrapUrl(web_server.actual_port());
    std::fprintf(stderr, "LubanCode 助理已就绪(profile=%s, 127.0.0.1:%d)\n", profile.c_str(),
                 web_server.actual_port());
    std::fprintf(stderr, "  打开地址: %s\n", url.c_str());
    std::fprintf(stderr,
                 "  (浏览器打不开就把上面整行复制到地址栏;关掉本窗口/终端,助理随进程停止"
                 "——关网页不影响在跑任务)\n");
    if (!args.no_open) {
        OpenBrowserFor(url);
    }

    int exit_code = 0;
    // ---- 9. 主循环:串行服务控制连接(单活跃控制连接,§六) ----
    while (true) {
        std::unique_ptr<app_server::WsTransport::Session> session;
        {
            std::unique_lock<std::mutex> lock(serve_state.queue_mutex);
            serve_state.cv.wait(lock, [&serve_state] { return serve_state.done || !serve_state.queue.empty(); });
            if (serve_state.queue.empty()) {
                break;  // 收摊:监听停了且没有后续连接
            }
            session = std::move(serve_state.queue.front());
            serve_state.queue.pop_front();
        }
        app_server::Server::WsServeOutcome outcome =
            app_server::Server::WsServeOutcome::Disconnected;
        {
            std::lock_guard<std::mutex> lock(serve_state.current_mutex);
            serve_state.current = session.get();
        }
        outcome = server.ServeWsSessionBorrowed(session);
        {
            std::lock_guard<std::mutex> lock(serve_state.current_mutex);
            serve_state.current = nullptr;
        }
        session.reset();  // 连接收线(Session 析构=close 尽力)
        if (outcome == app_server::Server::WsServeOutcome::ExitRequested) {
            std::fprintf(stderr, "[assistant] 收到 shutdown/exit,停止助理(在跑任务按打断收口)\n");
            break;
        }
        if (AssistantStopFlag().load()) {
            break;
        }
    }

    // ---- 9. 宽限收口:停收新活→收口→释放监听与锁(§四) ----
    web_server.Stop();
    accept_thread.join();
    AssistantStopFlag().store(true);
    {
        std::lock_guard<std::mutex> lock(serve_state.multiplex_mutex);
        for (app_server::WsTransport::Session* session_ptr : serve_state.multiplex_sessions) {
            if (session_ptr != nullptr) {
                session_ptr->Close();
            }
        }
    }
    {
        std::vector<std::thread> to_join;
        {
            std::lock_guard<std::mutex> lock(serve_state.multiplex_mutex);
            to_join.swap(serve_state.multiplex_threads);
        }
        for (std::thread& thread : to_join) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }
    if (watchdog.joinable()) {
        watchdog.join();
    }
    server_holder->store(nullptr, std::memory_order_release);
    server.Shutdown();
    // 任务底座收口:先摘事件出口(sink 捕的是 server 裸指针,不给晚到
    // 的 Push 悬空机会)→ 审批悬着的按拒绝醒 → 泵线程收 → 泵关账 →
    // 放 gateway 锁。
    workspace_face->SetActiveThreadsProvider(nullptr);
    workspace_face->SetEventSink(nullptr);
    if (remote_facade != nullptr) {
        remote_facade->StopControlHttpServer();
        remote_facade->SetEventSink(nullptr);
    }
    event_hub->set_sink(nullptr);
    automation_runtime.reset();
    lock.Release();
    std::fprintf(stderr, "[assistant] 已收口(profile=%s)\n", profile.c_str());
    return exit_code;
}

}  // namespace lubancode::app
