// app-server 服务装配:把 Dispatcher、StdioConnection 与真家伙接起来。
// 阶段 3/4 接线的方法面:
//   - initialize/initialized/shutdown/exit(握手);
//   - thread/start、thread/list、thread/stop(会话账,走 Trajectory Journal);
//   - thread/archive、thread/unarchive、thread/delete(P9 收尾:走
//     runtime::SessionCommandService,server 不另写扫盘路);
//   - thread/resume、thread/read(轨迹 v3 P3 第二棒:只读旧史两法——
//     恢复视图预览与完整时间线详情,经 runtime 显示投影,零调用零重跑);
//   - turn/start(图片输入 + 文本;工具条目带中立 diff 行表;usage/
//     context 进度事件);
//   - turn/interrupt(阶段 2);
//   - workflow/query(wf 线的 run 快照 + 增量事件出口);
// 留位方法(steer/model/list/config/read/workflow/list)回
// kErrMethodNotFound——名字认识、执行链没有。
//
// 审批反向请求(permission/request、user/ask)与打断:阶段 2 已接线。
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/loop.hpp"
#include "api/backend.hpp"
#include "app_server/browser_service.hpp"
#include "app_server/connection.hpp"
#include "app_server/dispatcher.hpp"
#include "app_server/interaction.hpp"
#include "app_server/outbox.hpp"
#include "app_server/session_assembly.hpp"  // P1:会话级运行材料(G01/G02)
#include "app_server/ws_transport.hpp"
#include "app/btw_runner.hpp"
#include "app/version.hpp"
#include "config/config.hpp"
#include "runtime/command_service.hpp"
#include "runtime/goal_coordinator.hpp"
#include "runtime/interaction_broker.hpp"
#include "runtime/loop_scheduler.hpp"
#include "runtime/session_command_service.hpp"
#include "runtime/session_runtime.hpp"
#include "runtime/session_service.hpp"
#include "runtime/turn_runtime.hpp"
#include "tools/registry.hpp"

namespace lubancode::app_server {

// 服务进程的平台标识(initialize 结果里的 platform 字段)。
std::string PlatformId();

// 配置缺省(哪一级都没写 max_steps_per_turn)时 app-server 回合的步数默认
// 闸。协议前端没有 ESC 可打断,不设闸会真跑飞,故缺省给正数——终端主会话
// 的对应默认是 0(不限,防跑飞靠用户打断),协议宿主没有这层保险。用户在
// 任何一级写了就吃什么,含显式 0(不限,那是用户自己的选择)。
inline constexpr int kAppServerDefaultMaxStepsPerTurn = 32;

// app-server 的最小人格(工业化多协议接入单 P1 起显式成档):协议宿主
// 没有终端人格/法文件可吃,这里写明它是什么。生产装配(部署档路)由
// cli_app 显式递进 SessionAssemblyRequest;这是缺省档的正文,不再散落
// 在回合驱动里当字面量(G02)。
inline constexpr const char* kAppServerDefaultSystemPrompt = "lubancode app-server";

// 步数闸的配置解析(装配层与单测共用同一份):sources 落 Default(四级合并
// 谁都没给)时用 kAppServerDefaultMaxStepsPerTurn,否则原样吃
// config.max_steps_per_turn——与终端主会话(app/runtime_profile 的
// BuildMainRuntimeProfile)同一条解析轴,不再自造默认硬盖。
int ResolveMaxStepsPerTurn(const config::ConfigResult& config_result);

// 一场 thread(协议层的一个会话)在服务侧的全部家当。
struct ThreadRecord {
    // P0-2:thread_id = workspace session id(Trajectory 唯一真账发号;
    // 旧 SessionStore 会话 id 退役)。
    std::string thread_id;
    std::string cwd;         // 本场工作目录
    std::atomic<bool> turn_running{false};
    // A timed-out thread/stop keeps this record and its writers alive. New
    // operations are refused until a later stop request completes the close.
    std::atomic<bool> stop_requested{false};
    std::string turn_id;     // 在跑/最近一轮的 id
    // 打断旗:turn/interrupt 置位,回合驱动线程在流式/工具边界收口。
    // 跨线程置位/读取,回合驱动读它传给 AgentLoop::Run 的 cancel 指针。
    std::atomic<bool> interrupt_requested{false};
    // 这一场打断过的回合(interrupt 只对"当前在跑的那一轮"生效,迟到的
    // interrupt 不追旧账:收口了的回合没有旗可拔)。
    std::string interrupted_turn;
    // 交互悬起件:审批/ask_user 的 pending 表 + 会话级放行账。
    // (构造时 thread_id 未定,先空着,thread_id 生成后 Reset。)
    std::unique_ptr<InteractionLedger> interactions = std::make_unique<InteractionLedger>(std::string());
    // 回合工作线程(一场同拍最多一轮,joinable 即在跑)。
    std::thread turn_worker;
    // 回合收尾信号(RunTurnToCompletion 末尾置位):interrupt 的硬时限
    // 等这条,等不到(join 前)按"卡死不退"收线处理。
    std::atomic<bool> turn_finished{false};
    std::mutex turn_completion_mutex;
    std::condition_variable turn_completion_cv;
    // 最近一轮的 turn/completed params(HandleTurnStart 同步口径取回)。
    nlohmann::json last_completed;
    // clientOperationId -> 受理时的 turnId(应用Worker接入单 P3:同键重发
    // 回原受理,turnId 是回执的一部分)。只归读线程读写(turn/start 的
    // 受理与预查都在读线程;回合工作线程不碰),无需加锁。resume 链上种
    // 来的旧键没有本进程的 turnId,查不到就回空——不猜。
    std::unordered_map<std::string, std::string> operation_turns;
    // 在跑回合消费的操作号(P3:operation/read 的 running 判定——活场
    // turn_running 旗 + 操作号对上才报 running,其余一律按账面事实报)。
    // 读线程受理时写,查询也走读线程,无锁;先看 turn_running 旗再用。
    std::string running_operation_id;
    // 本场主账的绝对路径(V3-GAP-04 两代兼容:v3 场是 <sessionId>.jsonl
    // ——504fddb1 定的主账名;旧场仍是 main.jsonl。开张成功后由 thread/
    // start 按场格式分派填,不硬拼)。
    std::string session_main_path;

    // goal 单合流批:typed 命令面(goal 六 + loop 七 + plan 三)的会话级
    // 状态。goal/loop 的状态机真值按 thread 各一本(一场 thread 一只
    // active goal/一组 loop task,与终端会话同规矩);Plan 走
    // SessionRuntime(mode 真值 + 计划成品账)。coordinator 的 goals_enabled
    // 与 scheduler 的 enabled 由装配层从 options.features_goal/loop 折。
    std::unique_ptr<runtime::goal::GoalCoordinator> goal_coordinator;
    std::unique_ptr<runtime::loop::LoopScheduler> loop_scheduler;
    // 工业化多协议接入单 P1(G01/G02):本场会话级运行材料——backend、
    // 工具表、MCP 子进程与 Agent 档案一场一份,同场多轮复用,不再每轮
    // 重建注册表(冻结合同 §7 RuntimeBundle 最小形状)。thread/start 时
    // 装配,thread 停场随 record 析构(注册表先亡,MCP 子进程后收)。
    std::unique_ptr<SessionAssembly> assembly;
    // Common execution owns Agent/resources/history. Declared after assembly:
    // Lua/plugin material borrowed by registry adapters survives execution
    // shutdown and destruction. Only the active turn worker uses its Agent.
    std::unique_ptr<runtime::SessionService> session_service;

    // Live Studio / app-server per-thread policy overrides (model, think effort,
    // approval/YOLO mode). Guarded by policy_mutex so read-thread RPCs and the
    // turn worker thread can inspect/update safely.
    mutable std::mutex policy_mutex;
    std::string model_override;
    std::optional<std::string> reasoning_effort_override;
    std::optional<lubancode::ApprovalMode> approval_mode_override;
    mutable std::mutex execution_init_mutex;
    // 放最后析构最先:在 session_service/assembly 释放前先收旁路问答线程。
    app::BtwRunner btw_runner;

    explicit ThreadRecord(std::string id)
        : thread_id(std::move(id)) {}
};

// 装配选项。
struct ServerOptions {
    std::string workspaces_dir;   // P0-2:唯一持久化根(<home>/.lubancode/workspaces)
    std::string cwd;              // 服务进程当前目录(事件里回给前端)
    std::string lubancode_version = std::string(app::kVersion);
    // 会话档 meta 真值(阶段 3 冻结项:thread/start 的 meta 不再写占位)。
    // wire 是 "anthropic"/"responses"/"chat",model 是配置里的模型名;
    // 空串照写(纯内存/测试没有配置可读)。
    std::string session_wire;
    std::string session_model;
    // workflow run 账根目录(workflow/query 用;空 = 该法子报没有)。
    std::string workflow_runs_dir;
    // 出站队列容量(事件账的有界上限)。
    std::size_t outbox_capacity = 4096;
    // 审批悬停时限(毫秒)。0 = 不限(悬到断线/打断)。悬停不偷跑:时限
    // 到了按"没人可答"的悬空收口处理,不冒充用户拒绝。
    int approval_timeout_ms = 0;
    // 非终端宿主同样由 Runtime 权限核裁定；缺省仍为可询问。值域 = 公共
    // ApprovalMode(收口审计单 P1:runtime 侧镜像枚举已删)。
    lubancode::ApprovalMode permission_mode = lubancode::ApprovalMode::Default;
    // --yes(cli_app 折进来):显式全放,与终端同语义。P1 生产装配给了
    // headless 会话真工具(MCP),--yes 从前无工具可裁、折不折都一样;
    // 现在工具能真跑,旗标不折就成了"有工具但永远悬停"的哑场。
    bool auto_confirm = false;
    // turn/interrupt 的硬时限(毫秒)。打断旗置位后回合驱动最多再等这么
    // 久:AgentLoop 的 cancel 在流式/工具边界生效,工具跑完了才看旗;真
    // 有卡死不看的(长命令/卡住的外部进程),请求到期只回超时,不会冒充
    // 已停止或销毁在用材料。Server 析构仍须等它退出。0 = 不设时限。
    int interrupt_hard_deadline_ms = 15000;
    // goal/loop 的 feature 门(goal 单合流批):false 时 typed 命令面回
    // goal.disabled/loop.disabled 稳定码(不冒充成功);缺省关(与终端
    // 的 features.goals/features.loop 缺省一致,装配层显式开)。
    bool features_goal = false;
    bool features_loop = false;
    // 回合步数闸:装配层经 ResolveMaxStepsPerTurn 把配置轴
    // max_steps_per_turn 折进来(用户写了就吃什么);缺省
    // kAppServerDefaultMaxStepsPerTurn。单测直设此值注小闸验回路。
    int max_steps_per_turn = kAppServerDefaultMaxStepsPerTurn;
    // 浏览器面(阶段 3):sidecar 命令与参数、截图 artifact 目录。
    // sidecar_command 空 = browser/* 方法回 browser.not_configured(不冒充)。
    std::string browser_sidecar_command;
    std::vector<std::string> browser_sidecar_args;
    std::string browser_artifact_dir;
    // 镜像流(阶段 C):在飞待落盘帧的有界队列容量,0 = 用 BrowserService
    // 的缺省(8)。测试用小容量逼出"慢消费者丢帧"确定性地发生。
    int browser_screencast_queue_capacity = 0;
    // WS 承载(多前端外壳单阶段 A):有值 = Run() 走 WS 监听而不是 stdio
    // (两承载按需起一种,不并跑——stdio 的"EOF 即进程收线"与 WS 的
    // "断线只收连接、进程等重连"语义不同,混跑两头都拧巴)。
    std::optional<WsOptions> ws;
    // 助理模式断线合同(常驻助理 Web 主界面单 W0,冻结合同):
    //   SessionBound —— 旧语义,缺省。stdio/WS app-server 的既有合同:
    //       连接收线(EOF/断线/exit)即打断在跑回合,"停止连接 = 停止工作"。
    //   Detached —— 助理模式。连接收线只撤订阅(事件出口摘掉),已受理的
    //       回合照跑到终态、落账;重连/刷新走领域快照(thread/read、
    //       trace/query、operation/read)补账。停止任务(turn/interrupt)与
    //       停止助理(shutdown/进程收线)是两个操作,断线不是其中任何一个。
    //       只经 work_lifetime 与能力声明区分,不全局改旧客户端语义。
    enum class WorkLifetime { SessionBound, Detached };
    WorkLifetime work_lifetime = WorkLifetime::SessionBound;
    // 助理模式的扩展方法面(W0 接缝):每条连接的 dispatcher 铸好后调一次
    // (stdio 与 WS 两承载同路),宿主在这里挂自己的方法(assistant/*、
    // config/* 等)。空 = 独立 app-server 旧方法面,零变化。回调须可重复
    // 调用(每条连接一次),自己管好捕获件的线程归属。
    std::function<void(Dispatcher&)> extra_method_registrar;
    // initialize 结果的扩展口(W0 接缝):吃基线 MakeInitializeResult 的
    // 整份 result,返回扩展后的(宿主在这里加 capabilities.mode、
    // capabilities.workLifetime 与自家方法名)。空 = 基线原样。
    std::function<nlohmann::json(nlohmann::json)> initialize_result_extender;
    // 会话装配工厂(工业化多协议接入单 P1,G01/G02 的修复口):thread/
    // start/resume 时每场调一次，显式接收已解析的会话 cwd，产出本场材料。
    // 生产由 cli_app 递(部署档先解析、按计划起组件——session_assembly.
    // hpp);装配失败(缺授权/缺工具/依赖起服失败)thread/start 明拒。
    // 不递 = 旧注入形态(直驱单测):thread 开张不因装配拒,回合驱动里走
    // 同一条 AssembleSession 兜底,材料一场一份。
    std::function<SessionAssemblyResult(const std::string& cwd_utf8)> assembly_factory;
    // 应用Worker接入单 §八(本单切片):启动冻结的连接快照
    // (connection_snapshot.hpp)。RunAppServerMode 进程启动读一次配置、冻
    // 一份进程期内不变(单 Worker 连接冻结);thread/started 回执以
    // additive 字段 connection 原样带回。null/非 object = 未冻结(老注入
    // 形态的直驱单测),回执不带该字段,行为零变化。
    nlohmann::json connection_snapshot;
    // v3 请求账 identity.provider 的真值(cli_app 折 BoundProviderName)。
    // 空 = 老测试注入路,identity.provider 照旧空串,账面行为不变。
    std::string session_provider;
    // 可选回合前后钩子(伴侣模式用于低频刷新 system prompt、注入每轮动态
    // 上下文及回合后非阻塞记忆蒸馏)。缺省空 = 行为零变化。
    std::function<void(const std::string& thread_id, const std::string& cwd_utf8,
                       const std::string& user_text, agent::Agent& agent)> before_turn_hook;
    std::function<void(const std::string& thread_id, const std::string& cwd_utf8,
                       const std::string& turn_id, const std::string& user_text,
                       const std::string& assistant_text, bool succeeded)> after_turn_hook;

    // Live turn policy supplier for Assistant/Studio mode so provider/model,
    // think reasoning effort, catalog reasoning dialect, context window limit,
    // and approval mode updates take effect on subsequent turns without
    // recreating existing threads.
    struct LiveTurnPolicy {
        std::string provider;
        std::string wire;
        std::string model;
        std::string reasoning_effort;
        std::size_t context_window_tokens = 0;
        api::ReasoningConfig reasoning;
        std::string model_instructions;
        lubancode::ApprovalMode approval_mode = lubancode::ApprovalMode::Default;
    };
    std::function<LiveTurnPolicy(const std::string& model_override,
                                 const std::optional<std::string>& effort_override)>
        live_turn_policy;
};

// 一台 app-server。一个进程一台;装配好后 Run() 进主循环(stdio 或 WS
// 承载,按 ServerOptions::ws 择一)。
class Server {
public:
    // backend_factory:回合驱动用的 api::Backend(生产是 cpr 后端,测试
    // 注入假 backend)。registry_factory:工具注册表(空 = 无工具的空表)。
    using BackendFactory = std::function<std::unique_ptr<api::Backend>()>;
    using RegistryFactory = std::function<std::unique_ptr<tools::ToolRegistry>()>;

    Server(ServerOptions options, BackendFactory backend_factory, RegistryFactory registry_factory);
    ~Server();

    // 装配方法表,跑主循环到收线:配了 ws 走 WS 监听,否则 stdio。返回
    // 退出码。
    int Run();

    // ---- WS 承载(阶段 A) ----
    // 一条连接服务完的分型:纯断线(进程活着等重连)、对端 exit/shutdown
    // (整场收线,stdio 同义)、监听收摊(叫停或监听层错,没有后续)。
    enum class WsServeOutcome { Disconnected, ExitRequested, ListenerStopped };

    // 接一条 WS 连接并服务到收线:每条连接自己的 Dispatcher(握手状态机
    // 不许跨连接复用)与 StdioConnection(WS 帧收发折成 writer/reader),
    // 收线后打断在跑的回合(浏览器会话与 thread 账不动——重连续用)。
    // 单测直驱也走它(一条一条喂连接,不进死循环)。
    WsServeOutcome ServeWsConnection(WsTransport& transport);

    // 服务一条已接好的 WS 会话(ServeWsConnection 的内核)。RunWsLoop 的
    // 专职 accept 线程把升级好的 Session 递进来——会话仍一条一条服务
    //(阶段 A 语义),但 accept 不再被在服务的会话堵死:参考前端(阶段 D)
    // 开着 WS 的同时经 HTTP 取 artifact 字节,两头并发。
    WsServeOutcome ServeWsSession(std::unique_ptr<WsTransport::Session> session);

    // 同上,借用式(助理宿主 W1):所有权留在调用方——宿主的接管逻辑要在
    // 连接服务期间对 Session 调 Close(线程安全),Session 须活到本函数
    // 返回之后。行为与 ServeWsSession 逐字同线。
    WsServeOutcome ServeWsSessionBorrowed(std::unique_ptr<WsTransport::Session>& session);

    // Serves a multiplexed WS session alongside primary/other multiplexed
    // sessions: broadcasts events to all connected sessions without overwriting
    // connection_ or interrupting turns on disconnect in Detached mode.
    WsServeOutcome ServeWsSessionMultiplexed(std::unique_ptr<WsTransport::Session>& session);

    // 喂给 ServeWsConnection 的 dispatcher 工厂:每条 WS 连接新铸一只,
    // 方法表与 stdio 那只同源(RegisterMethods + browser 面 + 能力表)。
    std::shared_ptr<Dispatcher> MakeWsDispatcher();

    // 收线:在跑的回合按打断收口(置旗 + 清悬起 + 等收尾),等不到就分离。
    // Run() 返回前与析构都会走;断管/exit 的"打断在跑回合,停后台任务"
    // 落在这里(单子协议底线第一节)。
    void Shutdown();

    // 宿主侧事件注入口(常驻助理 Web 主界面单 W2):任务/审批事件从
    // 宿主自己的线程(泵线程/事件线程)进来,快照当前活连接推出去——
    // 与回合工作线程的 EmitEventSafe 同一条出口,断线窗口里没人听就丢
    //(补账走宿主的事件账,assistant/events/read)。线程安全。
    void EmitHostEvent(std::string_view method, const nlohmann::json& params);

    // 单测直驱:注入假连接(假 writer/reader),不起进程、不碰 stdio。
    void AttachForTest(std::unique_ptr<StdioConnection> connection);

    // ---- 以下给单测直驱(不起进程、不碰 stdio) ----

    Dispatcher& dispatcher() { return *dispatcher_; }
    // 整只 dispatcher(测试自建连接时要 shared_ptr 形态)。
    const std::shared_ptr<Dispatcher>& dispatcher_handle() const { return dispatcher_; }
    StdioConnection& connection() { return *connection_; }

    // thread/start 的处理体(单测直调)。
    nlohmann::json HandleThreadStart(const nlohmann::json& params, std::string& out_error_code);
    // thread/list 的处理体(查询参数透传 SessionCommandService)。
    nlohmann::json HandleThreadList(const nlohmann::json& params = nlohmann::json::object());
    // thread/stop 的处理体。超时回 thread.stop_pending,保留活场和账;
    // 调用方重试此方法收口,期间新操作回 thread.stopping。
    nlohmann::json HandleThreadStop(const std::string& thread_id, std::string& out_error_code);
    // thread/archive|unarchive|delete 的处理体(SessionCommandService 执行)。
    // accepted=false 时 out_error_code/out_error_message 有值(稳定码,
    // SessionCommandService 的错误码表)。out_state:archive 给
    // "archived",unarchive 给 "active",delete 给空。
    nlohmann::json HandleThreadLifecycle(const std::string& method, const std::string& thread_id,
                                         const nlohmann::json& params, std::string& out_error_code,
                                         std::string& out_error_message, std::string& out_state);
    // workflow/query 的处理体:快照 + lastSeq+1 起的增量事件(事件走
    // 返回值,不经 connection——协议 handler 拿去经 emit_event 出)。
    // 错误:out_error_code 稳定码("not_found"/"no_workflow_dir")。
    struct WorkflowQueryResult {
        nlohmann::json snapshot;
        std::vector<nlohmann::json> events; // 每条已是协议事件形状(method/params 内层)
    };
    WorkflowQueryResult HandleWorkflowQuery(const std::string& run_id, std::uint64_t last_seq,
                                             std::string& out_error_code,
                                             std::string& out_error_message);
    // turn/start 的处理体:同步跑完一整回合(假 backend 一趟即终),
    // 事件从 emit 出去。返回 turn/completed 的 params。images 是
    // CheckTurnStartParams 折出来的图片输入(空 = 纯文本)。
    // client_operation_id(应用Worker接入单 P3,可空):非空走幂等受理
    // ——同键同载荷回原受理(duplicate),同键异载荷报 operation_conflict。
    nlohmann::json HandleTurnStart(const std::string& thread_id, const std::string& text,
                                   const std::vector<nlohmann::json>& images, std::string& out_error_code,
                                   const std::string& client_operation_id = std::string());
    // turn/start 的受理体(协议路径):立工作线程跑整回合,立即回
    // {threadId, turnId, operationId, inputId}(P3 起带操作对账字段);
    // 终态走 turn/completed 事件。client_operation_id 语义同上,空 = 1.2
    // 旧行为(每发必纳)。
    nlohmann::json AcceptTurnStart(const std::string& thread_id, const std::string& text,
                                   const std::vector<nlohmann::json>& images, std::string& out_error_code,
                                   const std::string& client_operation_id = std::string());
    // turn/interrupt 的处理体:置打断旗。turn_id 空 = 该 thread 当前在跑
    // 的回合;回合不在跑(收口了/没这回合)报 stale,不追旧账。
    // 返回空串 = 受理;否则 out_error_code 记原因("stale" = 迟到)。
    nlohmann::json HandleTurnInterrupt(const std::string& thread_id, const std::string& turn_id,
                                       std::string& out_error_code);

    // operation/read 的处理体(应用Worker接入单 P3:重启后按操作查询)。
    // thread_id 定位场(活场从账本、冷场经 workspaces 索引);两枚定位键
    // 至少一枚非空(协议层已查,直驱同样要求)。纯读:零模型调用、零
    // 入队、零回合。out_error_code 非空 = 定位失败(没这场的账);操作
    // 本身查不到不是错误——result 里 status="not_found" 如实报。
    nlohmann::json HandleOperationRead(const std::string& thread_id,
                                       const std::string& client_operation_id,
                                       const std::string& operation_id, std::string& out_error_code);
    // 反向请求响应的处理体(审批/ask_user 的前端答复):对到 thread 的
    // 悬起件上。result 只在 ok 时有意义。
    InteractionResolution HandleInteractionResponse(const IncomingResponse& response);

    // Live thread snapshot: { threads: [{ threadId, cwd, turnRunning, turnId, pendingApprovals }] }.
    nlohmann::json GetActiveThreadsSnapshot();
    // Direct approval/question response entry point for host RPC methods.
    InteractionResolution RespondToInteraction(const nlohmann::json& result_payload);

    struct TurnPolicyOverrides {
        std::optional<std::string> model;
        std::optional<std::string> reasoning_effort;
        std::optional<lubancode::ApprovalMode> approval_mode;
    };
    nlohmann::json ApplyThreadPolicyOverrides(const std::string& thread_id,
                                              const TurnPolicyOverrides& overrides,
                                              std::string& out_error_code);

    // goal/loop/plan 的 typed 命令执行体(goal 单合流批):折成
    // ClientCommand 交 CommandService,回执折协议响应。线程模型:goal/
    // loop 的内存状态机自带锁(scheduler)/只归读线程碰(coordinator 与
    // 会话泵同线程——app-server 的会话泵就是读线程,turn 工作线程不碰
    // 它们)。error 时错误码走 data.reason 带稳定串(协议 v1 的错误码段
    // 没有 goal.*/loop.*/plan.* 专属号)。
    nlohmann::json HandleTypedDomainCommand(const IncomingRequest& request, bool& out_error,
                                            std::string& out_error_code, std::string& out_error_message);

    // thread/resume 的真恢复执行体(V3-GAP-04:startExecution=true 路)。
    // 冷场专用:经 SessionService 的 resume-at-launch 开张(与 CLI
    // --continue 同一条服务路,不另立恢复协议)——v3 源续接源场(同 id
    // 续写),v2 源开迁移新场。成功回 {threadId(恢复后的场 id),cwd,
    // active:true};失败 out_error_code 带稳定串(active_thread/
    // resume_source_rejected/trajectory.open_failed/assembly.failed 一类)。
    // 调用方负责把恢复视图字段一并拼进响应。
    nlohmann::json HandleThreadResumeExecution(const std::string& source_thread_id,
                                               const std::string& source_cwd, std::string& out_error_code);
    nlohmann::json HandleThreadResumeExecution(
        const std::string& source_thread_id, const std::string& source_cwd,
        const std::optional<workspace::WorkspaceIdentity>& source_identity, bool fork_if_locked,
        std::string& out_error_code, std::string& out_reject_reason, std::string& out_reject_detail,
        bool& out_forked_from_locked);

    // thread/fork 的处理体:对活 thread(含正在跑回合的忙态 thread)或冷 thread
    // 做按切点 V3 时间线分叉(可选建独立 git worktree),并作为活跃新 thread 挂入服务。
    nlohmann::json HandleThreadFork(const std::string& source_thread_id,
                                    const std::string& cut_turn_spec, const std::string& title,
                                    bool use_worktree, std::string& out_error_code,
                                    std::string& out_error_message);

    // turn/btw 与 turn/btw/cancel 的处理体:豁免主轮单飞锁,在独立旁路并发采样并推事件。
    nlohmann::json HandleTurnBtw(const std::string& thread_id, const std::string& prompt,
                                 int timeout_secs, std::string& out_error_code,
                                 std::string& out_error_message);
    nlohmann::json HandleTurnBtwCancel(const std::string& thread_id, const std::string& btw_id,
                                       std::string& out_error_code);

    // 当前活着的 thread 数(测试断言用)。
    std::size_t active_thread_count();

    // 测试直驱:一场 thread 的主账路径(V3-GAP-04 两代兼容断言用——v3 场
    // <id>.jsonl、旧场 main.jsonl)。场不在线内回空串。
    std::string ThreadMainPathForTest(const std::string& thread_id);

    // ---- 测试直驱:browser 面的持有体(注入假 sidecar / 直查状态用) ----
    BrowserService& browser_service() { return *browser_; }

private:
    void RegisterMethods(Dispatcher& dispatcher);
    // WS 主循环(Run 的 ws 分支):起监听、逐条服务连接到整场收线。
    int RunWsLoop();
    // 反向请求响应的装配口(stdio 与 WS 同一份):HandleInteractionResponse
    // 的薄封,错误码口径见 connection.hpp。
    std::function<std::string(const IncomingResponse&)> MakeInteractionResolver();
    // 事件出水的安全口:快照当下活连接再发(WS 换连接的窗口里,回合工作
    // 线程不扑空)。没有活连接 = 丢弃(有界队列语义
    // 的极端版:没人听的事件不留)。
    void EmitEventSafe(std::string_view method, const nlohmann::json& params);
    // 在跑的回合一律按打断收口(WS 连接收线后调用:浏览器会话不动,只
    // 把回合从旧连接上摘下来)。Shutdown 的回合段就是它。
    // Connection cleanup may return at its deadline; the Server still owns the
    // joinable workers. Final shutdown joins every borrower before destruction.
    void InterruptRunningTurns(bool wait_for_completion = false);
    // 整回合驱动(工作线程体):审批/ask_user 悬停、打断旗、终态分型。
    // queued_input 是经 SessionService 接纳并出队的输入(AppServer 接 v3
    // 第一棒:文本+图片在服务层落过账;空 = 防御路径)。
    void RunTurnToCompletion(const std::shared_ptr<ThreadRecord>& record, const std::string& thread_id,
                             const std::string& turn_id,
                             std::optional<runtime::SessionService::QueuedInput> queued_input);

    // browser 动作的审批询问(browser_service 的 ApprovalAsk 落点):
    // 挂到 thread 的悬起件上,取消旗贯通(动作取消即悬空收口 + 擦账)。
    std::optional<BrowserService::ApprovalTicket> HandleBrowserApproval(const std::string& thread_id,
                                                                        const runtime::ApprovalRequest& request,
                                                                        const std::atomic<bool>* cancel);

    // 找一场 thread 的家当(锁内拷 shared_ptr)。
    std::shared_ptr<ThreadRecord> FindThread(const std::string& thread_id);

    ServerOptions options_;
    BackendFactory backend_factory_;
    RegistryFactory registry_factory_;
    std::shared_ptr<Dispatcher> dispatcher_;
    // 活连接(stdio 一条用到退场;WS 每条连接换一只)。回合工作线程经
    // EmitEventSafe 快照访问,换装由 Run/ServeWsConnection 独占做。
    std::shared_ptr<StdioConnection> connection_;
    std::vector<std::shared_ptr<StdioConnection>> multiplex_connections_;
    std::mutex connection_mutex_;
    // Serializes concurrent RPC handlers across multiplexed WS sessions.
    // Never held while blocking on WaitApproval/turn_worker.join() or Shutdown().
    std::recursive_mutex rpc_dispatch_mutex_;
    // P9 收尾:thread/list|archive|unarchive|delete 的执行体。server 不
    // 另写扫盘路,全从这里走(workspaces 根空 = 没建,搬删一律拒)。
    std::unique_ptr<runtime::SessionCommandService> session_commands_;
    // 服务进程默认 workspace 的 key(scope=cwd 的 thread/list 用;按
    // options_.cwd 四级裁决,thread 各自的 cwd 在各自账里)。
    std::string DefaultWorkspaceKey() const;
    // 浏览器面(阶段 3):sidecar 进程管理 + browser/* 方法与事件。
    std::unique_ptr<BrowserService> browser_;

    std::mutex threads_mutex_;
    std::map<std::string, std::shared_ptr<ThreadRecord>> threads_;

    // 旧会话档目录(P0-2 起不消费,P0-6 删)。
    // P0-2:唯一持久化根(~/.lubancode/workspaces)。
    std::string workspaces_dir_;
    // turnId/itemId 派生:P9 起统一走 runtime::ProcessIdAuthority(进程级
    // 单份,见 runtime/id_authority.hpp),这里的回合计数账已拆。
};

}  // namespace lubancode::app_server
