// TerminalSessionController 的私头(会话终章):类声明自 interactive_
// session.cpp 拆出——控制器的"装配半边"(构造/析构/接线/材料包,定义在
// interactive_session_assembly.cpp)与"运行半边"(主循环/泵仲裁/回合入口,
// 定义在 interactive_session.cpp)共用这一份声明。对外仍只有
// app/interactive_session.hpp 的 RunInteractiveSession;本头不进任何
// controller 之外的层。
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/agent.hpp"
#include "agent/compact.hpp"
#include "agent/prompts.hpp"  // AR-10:WithDeferredToolsIndex/WithModelInstructions/WithSoul(主请求事实的 system 叠层)
#include "agent/prompt_assembler.hpp"
#include "app/agent_panel_presenter.hpp"
#include "app/agent_view_registry.hpp"  // 按代理状态投影单 P1:会话级视图登记簿
#include "app/btw_runner.hpp"           // /btw 旁路无痕顺带一问异步执行器
#include "app/session_ui_dispatcher.hpp"  // 按代理状态投影单 P2:会话级 UI 调度
#include "app/backend_stack.hpp"
#include "app/commands/command_flow.hpp"
#include "app/commands/command_registry.hpp"
#include "app/commands/goal_commands.hpp"
#include "app/commands/loop_commands.hpp"
#include "app/commands/memory_commands.hpp"  // SessionTailContext(会话尾款材料)
#include "app/commands/session_commands.hpp"
#include "workflow/host_executors.hpp"  // ToolExecutor::Options(BuildWorkflowToolOptions 的返回型;原先经注册表头捎带)
#include "app/interactive_session.hpp"
#include "app/memory_extract.hpp"
#include "app/turn_memory_extractor.hpp"  // TurnMemoryExtractor(回合总结异步化)
#include "app/mention_support.hpp"
#include "app/session_stack.hpp"
#include "app/session_notice.hpp"  // SessionNoticeSink(非 turn 事件的通知口)
#include "app/session_title_account.hpp"  // SessionTitleAccount(两层标题的账)
#include "app/status_panel_assembly.hpp"  // StatusPanelInputs(状态面板拼装材料)
#include "app/turn_runner.hpp"
#include "app/wirings/goal_session_wiring.hpp"
#include "app/wirings/loop_session_wiring.hpp"
#include "app/wirings/peer_session_wiring.hpp"
#include "app/wirings/plan_session_wiring.hpp"
#include "app/wirings/record_session_wiring.hpp"
#include "cli/context_tracker.hpp"
#include "cli/session_picker_panel.hpp"
#include "cli/theme.hpp"
#include "cli/transcript_controller.hpp"
#include "runtime/worktree.hpp"
#include "config/config.hpp"
#include "config/model_catalog.hpp"
#include "config/settings_local.hpp"
#include "telemetry/service.hpp"
#include "app/memory_ledger_bridge.hpp"
#include "memory/project_memory.hpp"
#include "peers/peer_session.hpp"
#include "runtime/event_sinks.hpp"
#include "runtime/execution_owner.hpp"
#include "runtime/idle_wake.hpp"
#include "runtime/session_runtime.hpp"
#include "runtime/session_soul.hpp"  // SessionSoulSnapshot:Soul 会话冻结单 P0
#include "runtime/tool_trace_hub.hpp"  // trace_hub_ 成员(HC-06:注册表头不再传递此头)
#include "runtime/session_work_scheduler.hpp"
#include "runtime/turn_ingress.hpp"
#include "tools/agent_tool.hpp"
#include "tools/registry.hpp"
#include "tools/tool_search.hpp"  // AR-10:BuildDeferredToolsIndexSegment(延迟索引段)

namespace lubancode::app {

// 一场交互会话:整场可变状态按所有权收成成员。构造 = 原先
// InteractiveLoop 进 while 之前的全部装配;Run() = 主循环;析构 = 原先
// 函数尾的手工收尾(摘收件点、停 peer、摘 UI 回调),异常退场同路。
//
// P6(显示系统剥离单):会话的"不碰画面"那半账本已搬去
// runtime::SessionRuntime(轨迹账/权限账/thread 身份/事件接线),本类
// 按引用续用;旧存档成员(session_store/session_meta/...)已随 P0-6 的
// SessionStore 删除退场,标题与压缩序号是本类活值。工具栈/backend 栈/
// peer/面板仍住本类,后续批次再搬。
//
// ---------------------------------------------------------------------------
// 剩余方法与职责清单(骨架拆解反弹·问题 2;与实际代码逐条对账,别再靠
// "曾经瘦身到过 N 行"自证):
//
// 装配半边(interactive_session_assembly.cpp)——"把零件接起来"与材料包:
//   - 构造/析构:组合根件接线(Host 五只/工具注册/钩子挂接/--continue
//     恢复/peer 起停)与对应收线;
//   - 工具窄口 11 只(registry()/session_agent_tool()/...):全指 stack_;
//   - BuildWorkflowToolOptions/BuildWorkflowAgentCallbacks:/workflow 的
//     工具执行器与审批口装配;
//   - RebuildLoop/SyncAgentRequestPolicy/RestoreThinkHistoryFrom/
//     RefreshSkills/RefreshWorkflowCompletions/ReloadPackages/
//     RefreshProjectInstructions:loop 重建与皮上刷新;
//   - AssembleDispatchContext/MakeSessionCommandState/BuildCompactOptions/
//     MakeCompactInputs/MakeTailContext:命令域与压缩路的材料包(内联)。
//
// 运行半边(interactive_session.cpp)——会话生命周期与主泵调度:
//   - Run():主循环(状态面板发布/标题收货/后台通知/排队泵/goal-loop 泵/
//     peer 来信/子代理回流/ReadLine 分派);
//   - ProcessLine/DispatchSlashCommand:一行输入的 slash 分流与注册表路由;
//   - RunSessionTurn:回合入口(User/Incoming 两路保真差异);
//   - PumpScheduledWork:goal continuation 与 due loop tick 的公平仲裁;
//   - 存档薄壳(EnsureSessionBegun/PersistNewMessages + steering 三只):
//     本体在 runtime::SessionRuntime 与 cli 队列层;
//   - 标题编排一组(BeginSessionTitle/StartTitleRefinement/
//     KickoffTitleRefinementNow/BackfillTitleOnResume/
//     StartPendingTitleRefinementAfterTurn/DrainFinishedTitleRefinement/
//     HasFinishedTitleRefinement):判定在
//     SessionTitleAccount,这里只管
//     打印/发精炼/同步 peer 名册;
//   - CollectPromptHistory/BuildTerminalTitleText:Ctrl+R 数据源与终端
//     标题模板;
//   - EnsureMemoryTool/SyncWorktreeDirectory/EmitSessionHook/
//     CleanupBackgroundAgents:工具注册/搬房善后/hooks 发射/清场。
//
// 已拆出的旁挂(本类持句柄调,不再自己实现):两层标题的账
// (SessionTitleAccount)、整轮 usage 记账(RecordTurnUsageSteps)、状态面板
// 拼装(BuildStatusPanelData)、非 turn 通知口(SessionNoticeSink)。
// ---------------------------------------------------------------------------
class TerminalSessionController {
public:
    explicit TerminalSessionController(const InteractiveSessionOptions& options, SessionStack& stack);
    ~TerminalSessionController();

    TerminalSessionController(const TerminalSessionController&) = delete;
    TerminalSessionController& operator=(const TerminalSessionController&) = delete;

    // 主循环:读一行、分派一行,exit/quit 或 EOF 返回。
    void Run();

    // /telemetry enable session(端云协同可观测单 T2,§24.2):当前进程内
    // 装遥测服务——不动配置文件,下场会话回到 features.telemetry 真值。
    // 回一组要打印的行(成没成、为什么)。
    std::vector<std::string> EnableTelemetryForSession();

private:
    // ---- 工具全栈的别名口(ToolRuntime 在构造函数体内 emplace,
    // 引用成员绑不了,统一走这几个窄口) ----
    lubancode::tools::ToolRegistry& registry();
    lubancode::tools::ToolRegistry& sub_registry();
    lubancode::tools::AgentTool* session_agent_tool();
    const std::shared_ptr<lubancode::tools::TodoListState>& todo_state();
    const std::shared_ptr<std::set<std::string>>& loaded_tools();
    const std::vector<McpServerRuntime>& mcp_servers();
    std::optional<lubancode::lsp::Manager>& lsp_manager();
    const std::vector<PluginMountInfo>& plugin_mounted();
    const std::vector<std::string>& plugin_warnings();
    const std::function<bool(const lubancode::tools::Tool&)>& main_tool_filter();
    const std::function<bool(const lubancode::tools::Tool&)>& sub_tool_filter();

    // ---- 原先的大 lambda,逐只升成方法 ----
    void CleanupBackgroundAgents(bool dispose_queue);
    void RebuildLoop(bool preserve_history = false);
    // 会话级请求策略的同步口(批四·病十一其三:五层后端退役,/model、
    // /think、/soul 改完会话状态后把皮上的 request 档案与叠层刷新一遍,
    // 下一份请求即时生效——从前这活是传输层包装器在 send_stream 里干的)。
    // Soul 会话冻结单 P0:魂的同步自此受锁定闸约束(已锁快照不许覆盖)。
    void SyncAgentRequestPolicy();
    // Soul 会话冻结单 P0:/clear 确实新建了 sessionId 之后,重置会话快照
    // 重读 configured 默认值(§5.3"只有确实创建新 sessionId 才重新读默认
    // 值");仅清上下文不新建场的路径不许调它。
    void ResetSoulSessionForNewSession();
    // Soul 会话冻结单 P0:首请求锁定那一刻的宿主善后(置位会话快照 locked
    // + 经轨迹账本持久化快照 blob,§5.1"宿主串行锁定并持久化快照")。
    void OnSessionSoulLocked();
    // Soul 会话冻结单 P0:resume 恢复源场已提交快照(§5.3;源场未锁定过
    // 就按当前默认起未锁定草稿)。
    void AdoptResumedSessionSoul(const std::optional<lubancode::runtime::SessionSoulSnapshot>& resumed);
    void RefreshSkills();
    void RefreshWorkflowCompletions();
    void RefreshProjectInstructions();
    // /package reload 的会话侧(统一封装单阶段 6):重折快照(折不动就
    // 一分不动)→ 原子换档 → 刷下游(技能清单/Profile 根/补全)。回执
    // 逐行带回,由命令层打印。
    std::vector<std::string> ReloadPackages();
    // 会话起手对齐(hooks 上下文的 session id/转录路径 + 上下文仓开张):
    // 轨迹账在 SessionRuntime ctor 里已开,这里只做幂等的对齐与开仓。
    bool EnsureSessionBegun(const std::string& first_text);
    // ---- 两层会话标题(实测问题 7;触发时机提前单重排) ----
    // 第一层:首问建档当场起本地临时标题(零模型 token),/sessions 立刻
    // 有名字。第二层精修的起飞点:v3 场(默认)发车即起飞——首问主回合
    // BeginTurn 铸号后立即走(KickoffTitleRefinementNow,挂 RunTurn 的
    // after_turn_bridge_open 回调);v2 场(逃生口)照旧收口后起飞
    //(StartPendingTitleRefinementAfterTurn 降级为兜底)。完工由空闲唤醒
    // 收货,不等用户再敲一行。
    void BeginSessionTitle(const std::string& first_query);
    void StartTitleRefinement(const std::string& first_query);
    // 发车即起飞(标题触发提前单):首问主回合铸号后的立即发货点。只在
    // v3 场动身——旁路桥的 title_refine 账归首问主回合号,无轮账互斥;
    // v2 场一 stream 一 open turn,回合内起飞必撞,按兵不动走老路。
    void KickoffTitleRefinementNow();
    // resume 换场善后:翻标题代数、取消在飞精炼;旧档没标题就补本地标题。
    void BackfillTitleOnResume();
    // 主 turn 收口后的发货点(只在会话空闲边界调):v2 场的起飞口;v3 场
    // 已在回合内起飞过,pending 早已空,此处天然 no-op。
    void StartPendingTitleRefinementAfterTurn();
    // 收货点:完工的精修结果记 usage、对代采纳、同步 peer 名册。自动标题
    // 只属会话元数据,不往对话正文插异步通知行。
    void DrainFinishedTitleRefinement();
    // 只读:有完工的精修结果待收(空闲唤醒的 ready 条件,主线程拍里问)。
    bool HasFinishedTitleRefinement();
    // P0-2:待发的标题精修首问。v3 场在首问主回合铸号后被
    // KickoffTitleRefinementNow 取走立即起飞;v2 场留到收口后的空闲边界。
    std::string pending_title_refinement_query_;
    // 哑门改亮(标题触发提前单):账房没开张拦下首问起名的那行诊断只打
    // 一次——BeginSessionTitle 每轮用户输入都进,不挂闸会打车轮。
    bool title_ledger_down_reported_ = false;
    // 外来消息轮:peer 来信是 user 语义(另一会话的用户正文);后台完成
    // 唤醒是宿主合成控制消息,传 BackgroundCompletion——检索整轮跳过,
    // 不在 trace 里留一串无意义词。
    // 双胞胎合一(会话终章):用户正文与外来消息共用 RunSessionTurn 一只
    // 回合入口,来源参数分档,原先的两只胞胎方法(RunUserTurn/RunPeerTurn)
    // 行为差异逐一保真(差异清单见实现处注释)。
    // 多渠道单阶段 3(§15.2):TurnSource 上移 runtime/turn_ingress.hpp(加
    // Channel 档),这里用别名续命;字符串重载折 TurnIngress 后走同一只
    // 结构体入口,行为逐字节不变。
    using TurnSource = lubancode::runtime::TurnSource;
    void RunSessionTurn(const std::string& content, TurnSource source,
                        bool* autosend_failed = nullptr, bool silent = false,
                        memory::QueryOrigin origin = memory::QueryOrigin::User,
                        bool* cancelled_out = nullptr);
    void RunSessionTurn(lubancode::runtime::TurnIngress ingress,
                        bool* autosend_failed = nullptr, bool silent = false,
                        memory::QueryOrigin origin = memory::QueryOrigin::User,
                        bool* cancelled_out = nullptr);
    // ---- 记忆回合总结的异步编排(回合总结异步化单) ----
    // 回合收尾的发货点(前台):ExtractTurnMemory 的前置门留前台(纯本
    // 地、微秒级),门过即后台起飞——收口即刻还输入框,learn 开着的每
    // 一场不再同步等 cheap 往返。tail_started 是尾延迟口径的起点(回合
    // 收口拍),Dispatched 的回合账悬起(SuspendTurn),迟到收账走
    // DrainFinishedTurnMemory。
    void DispatchTurnMemory(const std::string& content, std::size_t history_before,
                            const std::string& turn_id, std::chrono::steady_clock::time_point tail_started);
    // 收货点(空闲唤醒/主循环顶;非阻塞):完工的结果记 usage(分角色,
    // 迟到被弃也照记)、过世代门(换代弃旧账——候选/台账一票不落新
    // 场)、对档落袋入队。次序对齐标题精炼的 DrainFinished 先例。
    void DrainFinishedTurnMemory();
    // 只读:有完工的抽取结果待收(空闲唤醒的 ready 条件)。
    bool HasFinishedTurnMemory();
    void PumpSteeringToSubagents();
    // (P0-6:PersistSteeringQueue/RestoreSteeringQueueFrom——旧存档的排队
    // 事件快照路——已删;queue 的持久账走 trajectory 的
    // control.queue.snapshot。)
    // Ctrl+R 提问历史搜索的数据源(0.30.x 第二批):读 workspace 索引的
    // 派生提问账(indexes/sessions.json 的 prompts 段)。
    lubancode::cli::PromptHistoryDataset CollectPromptHistory();
    // 终端标题模板:项目短名 · 分支 · 状态(0.30.x 第四批)。
    std::string BuildTerminalTitleText(const std::string& state_word) const;
    // 会话尾款 memory 接线的材料包(终端接线收尾单:三只函数在
    // commands/memory_commands,这里只递材料)。
    // worktree 搬房善后(前缀缓存守恒单):reason 是搬房原因(模型工具/
    // slash 命令/resume 恢复),进宿主目录通知与轨迹账。
    void SyncWorktreeDirectory(const std::string& reason = std::string());
    // ---- 宿主目录通知(前缀缓存守恒单 §五 B)----
    // 一次成功切换只追加一次:搬房善后发现目录真变了,把通知材料挂账
    // (turn 内工具触发的先挂起,等工具结果提交后的合法消息边界——即
    // AgentWiring.inbox 的轮询点——再落账注入;slash 空闲路当场落)。
    // 失败/同目录不追加。
    struct PendingDirectoryNotice {
        std::string old_cwd_utf8;
        std::string new_cwd_utf8;
        std::string reason;
    };
    // 落账(RecordHostDirectoryNotice)+ 摘走挂账。落账失败:阻断本场
    // 后续模型请求(BlockV3Execution,复用 compact 的执行阻断门——"不能
    // 静默发送目录过期的下一请求")并回 false,调用方明报。
    bool CommitHostDirectoryNotice();
    // inbox 轮询点的取件口:有挂账且落账成功,折成一条带来源标识的注入
    // 消息(loop 的 InjectIncoming 会按消息边界规则入史);没挂账/落账
    // 失败给 nullopt。
    std::optional<lubancode::api::Message> TakePendingDirectoryNoticeAsMessage();
    // 空闲路(slash/善后)的立即注入:落账成功后直接进 main 内存史,
    // 下一请求(下一轮 RunSessionTurn 的首步)必见新目录,不为通知单独
    // 发请求。回 false = 落账失败(已阻断,调用方报错)。
    bool DeliverPendingDirectoryNoticeNow();
    // 压缩接线的材料包(终端接线收尾单:/compact 正戏与自动压缩路都在
    // commands/session_commands,这里只递材料)。
    // 压缩参数的现场收集(窗口预算认压缩路由声明/目录条目;活动待办守恒)。
    lubancode::agent::CompactOptions BuildCompactOptions();
    lubancode::app::CompactSessionInputs MakeCompactInputs() {
        lubancode::app::CompactSessionInputs in;
        in.agent = MainAgent();
        in.theme = &theme;
        in.spinner_enabled = spinner_enabled;
        in.session_compact_epoch = &session_compact_epoch;
        in.last_compact_line = &last_compact_line;
        in.hysteresis = &compact_hysteresis_;
        in.context_tracker = &context_tracker;
        in.build_compact_options = [this]() { return BuildCompactOptions(); };
        in.emit_session_hook =
            [this](lubancode::hooks::HookEvent event, nlohmann::json fields, const std::string& match_value) {
                EmitSessionHook(event, std::move(fields), match_value);
            };
        in.route_compact = [this]() { return model_router->Route(lubancode::agent::TaskKind::Compact); };
        in.route_repair = [this]() { return model_router->Route(lubancode::agent::TaskKind::CompactRepair); };
        in.normal_backend = &real_backend;
        // AR-10(采用门禁核完整主请求):主请求固定事实的现场收集——最终
        // system 与工具定义,同一来源拼装(与 /context、loop 实发同一口径:
        // AssembleSystemPrompt + 延迟索引段 + 目录指令 + 魂;暴露谓词过滤后
        // 的 tools 数组)。每次压缩现取,工具表/叠层刚变也吃当下这份。
        in.main_request_facts = [this]() {
            lubancode::app::MainRequestFacts facts;
            std::string system = lubancode::agent::AssembleSystemPrompt(prompt_options);
            if (main_deferral) {
                system = lubancode::agent::WithDeferredToolsIndex(
                    system,
                    lubancode::tools::BuildDeferredToolsIndexSegment(registry(), *loaded_tools()));
            }
            if (current_model_instructions != nullptr) {
                system = lubancode::agent::WithModelInstructions(system, *current_model_instructions);
            }
            if (soul_session != nullptr) {
                system = lubancode::agent::WithSoul(system, soul_session->content);
            } else if (current_soul != nullptr) {
                system = lubancode::agent::WithSoul(system, *current_soul);
            }
            facts.system = std::move(system);
            nlohmann::json tools = nlohmann::json::array();
            const std::function<bool(const lubancode::tools::Tool&)>& filter = main_tool_filter();
            for (const auto& tool : registry().All()) {
                if (filter && !filter(*tool)) {
                    continue;  // 延迟未挂载:不进 tools 数组,与实发同形
                }
                tools.push_back(nlohmann::json{{"name", tool->name()},
                                               {"description", tool->description()},
                                               {"input_schema", tool->input_schema()}});
            }
            facts.tools = std::move(tools);
            return facts;
        };
        in.current_model = current_model.get();
        in.record_usage = [this](lubancode::agent::ModelRole role, const lubancode::agent::ModelRoute& route,
                                 const lubancode::agent::BackgroundCallAccounting& accounting) {
            model_router->ledger().Record(role, route.model, accounting.usage, accounting.duration_ms,
                                          accounting.usage_reported);
        };
        in.record_fallback = [this](lubancode::agent::TaskKind kind, lubancode::agent::ModelRole from,
                                    lubancode::agent::ModelRole to, const std::string& reason) {
            model_router->ledger().RecordFallback(kind, from, to, reason);
        };
        // P0-2 轨迹:递账本,compact 走 typed 状态机。
        in.trajectory = session_runtime_.trajectory();
        // Token 账本单 A1:compact 子请求旁路桥的 wire(与主 turn 桥同源,
        // interactive_session.cpp 的 ctx.trajectory_wire)。
        in.trajectory_wire = wire_str;
        return in;
    }
    lubancode::app::SessionTailContext MakeTailContext() {
        lubancode::app::SessionTailContext tail;
        tail.project_memory = project_memory.get();
        tail.agent = MainAgent();
        tail.model_router = model_router.get();
        tail.prompts_dir = &prompts_dir;
        tail.theme = &theme;
        // Token 账本单 A1:回合收尾的抽取/按需摘要走旁路桥落轨迹。
        tail.trajectory = session_runtime_.trajectory();
        tail.trajectory_wire = wire_str;
        // 记忆写入调度单 P0:抽取前置门与收口都向这本账报数。
        tail.memory_turns = &memory_turns_;
        // 回合总结异步化单:门过起飞的后台执行器与起飞世代(轮号随回合
        // 变,由 DispatchTurnMemory 单独塞)。
        tail.extractor = &memory_extractor_;
        tail.session_generation = view_registry_.session_generation();
        return tail;
    }
    void EnsureMemoryTool();
    // 回合收尾的记忆抽取:learn 档位不在 off 才跑;失败只打一行,不影响
    // 主会话(用户基调 1/3:分型总结 + 检索扩展词)。
    // 会话起名(模型分工第一期,cheap 角色):新会话首轮收尾或 resume 进来
    // 一场没标题的旧档时,拿开头几条消息起一枚短标题,成功落 title 事件;
    // 失败安静降级(/sessions 继续用首句摘要)。一场只试一次,不追着重试。
    // autosend_failed(可空出参):这一行若是普通正文回合且以请求失败收场
    // (RunTurnResult.status != 0,含异常兜底),写给 true。会话泵的"排队
    // 消息自动发送失败退还"判定就吃这个——不空口猜,拿 RunTurn 真给的
    // 失败信号。
    CommandFlow ProcessLine(const std::string& content, bool* autosend_failed = nullptr);
    // slash 分派(命令注册制,会话终章):47 案 switch 已换成命令注册表
    // (commands/command_registry),这里只装材料(SlashDispatchContext,构造
    // 尾一次配齐)并经绑定单元折成命令表(HC-06);路由与门在
    // DispatchSessionSlashCommand。
    CommandFlow DispatchSlashCommand(const lubancode::cli::ParsedSlashCommand& parsed);
    void AssembleDispatchContext();
    // /workflow run 的 tool 执行器装配(骨架拆解批一·封暗道):工具节点走
    // agent::RunOneTool 正门,PreToolUse/PostToolUse 钩子、Plan 闸、逐枚
    // trace 与主回合同一条链,两处装配点(/workflow run 与 alias 直呼)共用。
    lubancode::workflow::ToolExecutor::Options BuildWorkflowToolOptions();
    // /workflow 的 agent 节点审批口:复用主回合的 ConfirmToolUse——档位
    // 映射、settings.local 前缀账、"总是允许"落会话账、三档菜单全同一套,
    // 不为 workflow 另造第二颗确认脑袋。tool 节点的确认门也借这一份。
    lubancode::agent::TurnWiring BuildWorkflowAgentCallbacks();
    // loop 单:compact 事件衡接 active loop 摘要(守恒面:task id/
    // prompt hash/间隔/状态/下一拍时间;不抄全 tick 日志进
    // summary,单子"tick 前走现有自动 compact 水位检查" + 摘要守恒)。
    // goal 生命周期进 hook 分发(goal 单"Hooks"节):全部只给审计与
    // additionalContext,没有 permission_decision(单子:Hook 不可直接写
    // Achieved)。fields 带 goal_id/revision 一类对账字段。
    // 状态栏的 goal/loop 段(goal 单合流):"goal <短码>·iter<N> · loop×<N>
    // next <差>"。两样都没有给空串(整段不挂)。短码不做状态机翻译的
    // 第二处——从 GoalState 现折,loop 用 scheduler 快照。
    // 子代理回流进 goal 的账(goal 单"预算与刹车/子代理"节):后台子代理
    // 完成时,它的结果折一枚二级证据(ToolResult,producer 标 subagent、
    // facts 带子任务 id——单子:仅"子代理说通过了"仍是二级证据,hard gate
    // 不凭它放行 achieved),usage 折进 goal 的 usage 账(子代理由该
    // iteration 派生,其消耗归 goal)。有 goal 在跑才记,没有零影响。
    // scheduler 攒的事件账落盘(append+flush);失败即 FailStore 熔断。
    // loop 事件 -> ServerEvent 投影(loop 单遗留:EventSink 面已立,这里
    // 灌)。sink 没挂零影响(终端老路);挂了(JsonEventSink/app-server)
    // 前端凭 payload 画状态栏与任务行。
    // /resume 后从存档 loop 事件账回放重建(默认 paused-on-resume 不自动
    // 烧 token,用户 /loop resume 显式续)。
    // ---- 上下文压缩的会话现场路(0.27.x 分层压缩第一期) ----
    // 压缩参数现场收集:窗口预算认压缩模型自己的目录条目,活动待办(未完
    // 成 todo 条目原文)进守恒校验——摘要漏一项 pending 就拒收,历史不动。
    // 自动(外层用户消息前)与 mid-turn(工具循环边界)压缩共用的一条路:
    // 压缩 → 校验 → 换历史 → 落盘事件 → 报数。midturn=true 时先补落盘再换
    // 史,这一轮攒下的消息先全量进 JSONL,真账一字不丢。
    // AgentLoop 每次模型请求前的压力通报:projected overflow 在安全点收一
    // 次历史;保命索真截了单条巨肥工具结果就显式告警,不静默降级。
    SessionCommandState MakeSessionCommandState();
    // hooks 框架第四五步:会话级事件发射(SessionStart 各来源/SessionEnd
    // 各原因/Pre/PostCompact)。没配该事件的 hooks 就空操作。
    void EmitSessionHook(lubancode::hooks::HookEvent event, nlohmann::json fields, const std::string& match_value);


    // ---- 借用:调用方在 RunInteractiveSession 返回前保证存活 ----
    const InteractiveSessionOptions& opts_;

    // 过渡材料袋(命令注册制,会话终章):HC-06 三小批后只剩 /insights 与
    // /prompt(audit 委托)两枚 FD-06 占件在吃——那两域文件在跑单占着,
    // 合入迁走后整束删除。其余各域经下表闭包捕获自己域头的窄材料。
    lubancode::app::SlashDispatchContext dispatch_ctx_;
    // 命令表(HC-06 材料收窄):构造尾由绑定单元(session_command_
    // bindings)从 dispatch_ctx_ 与各域窄材料构造,执行器闭包捕获借用。
    // 声明在 dispatch_ctx_ 之后 = 析构先于它,闭包里的借用不悬垂。
    std::vector<lubancode::app::SlashCommandSpec> slash_command_table_;

    // ---- 组合根装配件(会话终章):材料/后端栈/工具全栈在组合根装好
    //(cli_app 调 BuildSessionStack),控制器只收——下列引用别名指进
    // stack_,名字沿用原局部变量,方法体原样。会话级真值(theme/config/
    // 标题活值)里 theme 留本类,config 经别名指 stack_ 的唯一
    // 一份。 ----
    SessionStack& stack_;
    lubancode::config::ConfigResult& config_result;  // stack_ 那份(唯一真值)
    lubancode::config::Config& config;
    const lubancode::cli::Theme& theme;
    bool auto_confirm;
    std::string persona;
    bool spinner_enabled;
    const lubancode::config::ModelCatalog& model_catalog;
    const lubancode::config::SettingsLocal& settings_local;

    // ---- 提示词材料/后端栈/工具全栈(别名,本体在 stack_) ----
    const std::optional<std::string>& home_dir;
    const std::optional<std::string>& official_skills_dir;
    std::vector<lubancode::tools::SkillMeta>& skills;
    std::string& skills_segment;
    const std::optional<std::string>& home_lubancode;
    const std::string& prompts_dir;
    std::shared_ptr<lubancode::memory::ProjectMemory>& project_memory;
    // 存储 v2 P0-3:memory 落账桥(召回快照+写入因果边)。轨迹账开着的
    // 会话在装配尾声构造并挂进 project_memory;没有轨迹账时保持空。
    std::unique_ptr<lubancode::app::MemoryLedgerBridge> memory_ledger_bridge_;
    std::string& project_instructions;
    // AGENTS.md 逐 source 账(作用域单 P1-2):本体在 stack_,与上面那截
    // 拼接串同源同刷,喂 prompt_options.project_instruction_sources。
    std::vector<std::string>& project_instruction_sources;
    const std::filesystem::path& global_skills_root;
    const std::filesystem::path& project_skills_root;
    RebuildableBackend& real_backend;
    const std::shared_ptr<std::string>& current_model;
    const std::shared_ptr<std::string>& current_think;
    // 跨轮保留选择(P1):/think history 的会话真值,本体在 stack_。
    const std::shared_ptr<lubancode::api::ReasoningHistoryMode>& current_think_history;
    std::string& active_provider;
    std::unique_ptr<lubancode::app::ModelRouterService>& model_router;
    const std::shared_ptr<std::string>& current_model_instructions;
    std::string& current_soul_name;
    const std::shared_ptr<std::string>& current_soul;
    // Soul 会话冻结单 P0:本会话采用的魂快照(别名,本体在 stack_;双状态
    // 的会话侧,见 session_stack.hpp 的注释)。
    const std::shared_ptr<lubancode::runtime::SessionSoulSnapshot>& soul_session;
    lubancode::cli::SpinnerBackend& wrapped_backend;
    lubancode::cli::ContextTracker& context_tracker;
    lubancode::cli::WorktreeSession& worktree_session;
    std::optional<lubancode::app::ToolRuntime>& tool_runtime_;
    bool main_deferral;
    bool sub_deferral;
    // 动态工具 P1:proxy_reference 开没开(两值拷贝自 SessionStack,装配
    // 与 /context 展示都吃这份)。
    bool main_proxy;
    bool sub_proxy;
    // 动态工具 P3:native_reference 开没开 + 服务端搜索变体(同源拷贝;
    // 皮上的 native_deferred_tools 与 request.server_tool_search 都从这份
    // 折)。
    bool main_native;
    bool sub_native;
    std::string native_server_tool_search;
    int tool_search_threshold;
    // 动态工具 P4:延迟挂载的 token 预算门(与 threshold 同一条灌线,
    // /tools 的"没延迟"缘由话术要看它)。
    int tool_search_token_floor;

    // ---- UI 状态 ----
    // transcript 接线收尾单:导航/查看态/条目账/展开档全归这只控制器
    // (cli/transcript_controller),本类只装配钩子(查看态视口、横幅重画、
    // ESC 急停、活历史、轮视图存档)并转发按键。条目账本体在它那——
    // ToolDisplay/RunTurn/通知入账共用同一份(transcript_ui_.items())。
    lubancode::cli::TranscriptUiController transcript_ui_;
    // 子代理面板 presenter(终端接线收尾单自大类搬出):条目列表与查看态
    // 视口的数据行在这拼(台账缓存跟实例走),导航坞布局/条目状态机是
    // 已拆好的 cli/agent_panel 组件。
    lubancode::app::AgentPanelPresenter agent_panel_presenter_;
    // 会话级视图登记簿(按代理状态投影单 P1):session_generation、当前
    // 查看页、main 活回合账(收账/绘制分家的那本)与每页 UI 状态册。
    // RunTurn 经 TurnContext 拿它,换页钩子经它切身份/取成对快照/钉水位,
    // /clear 与 /resume 在这换代。
    lubancode::app::AgentViewRegistry view_registry_;
    // 会话级 UI 调度(按代理状态投影单 P2:收拢写者):命令队列 + 消费
    // 线程 + 统一提交锁。sink 的事件、监听线程的换页事务/插行、确认
    // 菜单的显示半边全从这一个口过。声明在 view_registry_ 之后(逆序
    // 析构:先停线程,登记簿再走),命令不跨这二者引用。
    lubancode::app::SessionUiDispatcher ui_dispatcher_;
    // @ 提及支件(会话终章自大类搬出):索引缓存 + 提交前校验/账单。
    MentionSupport mention_support_;

    // ---- 主 AgentLoop 与轮次材料 ----
    lubancode::agent::PromptOptions prompt_options;
    // 宿主目录通知的挂账(前缀缓存守恒单 §五 B):worktree enter/exit 在
    // 工具执行中途触发搬房善后,此刻工具结果尚未提交——通知不能抢在
    // tool_use/tool_result 配对收口之前入史,先挂在这,AgentWiring.inbox
    // 在下一请求边界的轮询点取走。slash 空闲路当场消化,不留挂账。只从
    // 主线程(slash 分派/loop 轮询)读写,无并发。
    std::optional<PendingDirectoryNotice> pending_directory_notice_;
    // 会话当前 cwd 的真值(UTF-8):与冻结基线 prompt_options.cwd 分家
    //(§五 A)。启动时初始化,每次搬房善后更新;宿主目录通知的"原目录"
    // 从这取。与 pending_directory_notice_ 同纪律:只主线程读写。
    std::string session_current_cwd_utf8_;
    // Package 快照镜像(阶段 6):prompt_options 包层 Profile 根借用的那份
    // 账的拥有者——reload 换档时先换镜像再重灌根。命令面的挂载账不再从
    // 这借(HC-06 第三小批改经 package_snapshot_provider 现取,与
    // stack_.package_snapshot 原子槽同折同换,由 ReloadPackages 维护)。
    std::shared_ptr<const lubancode::package::PackageSnapshot> package_snapshot_view_;
    std::function<void()> reapply_peer_inbox;  // loop 重建后重灌收件点
    // The owner borrows the original stack. Keep the old Agent member position
    // so the controller still retires execution before the host resources.
    std::unique_ptr<lubancode::runtime::ExecutionOwner> main_execution_;
    lubancode::agent::Agent* MainAgent() noexcept {
        return main_execution_ && main_execution_->has_agent() ? &main_execution_->agent() : nullptr;
    }
    const lubancode::agent::Agent* MainAgent() const noexcept {
        return main_execution_ && main_execution_->has_agent() ? &main_execution_->agent() : nullptr;
    }
    std::optional<std::string> config_file_path;  // /model、/language 可写回配置文件路径

    // ---- 会话存档与权限账(P6:本体在 runtime::SessionRuntime,这里引用) ----
    // 端云协同可观测单 T1:本地遥测服务(features.telemetry 激活才造;
    // 默认 nullptr,零线程零目录零副作用,§8.5)。声明在 session_runtime_
    // 之前 = 析构在后:账本里的 wake 裸指针先随账本退场,不悬垂。
    std::unique_ptr<lubancode::telemetry::TelemetryService> telemetry_service_;
    // runtime 声明在前(先析构引用别名,本体后析构),引用一律指它。
    lubancode::runtime::SessionRuntime session_runtime_;
    // 记忆写入调度单 P0:回合级调度账(漏斗/Token/尾延迟 + 四路写路
    // 回执)。声明在 session_runtime_ 之后——构造时账本已开张(或确定
    // 没开);装配尾声把收件口挂进 project_memory。
    lubancode::app::MemoryTurnLedger memory_turns_;
    // 回合总结异步化单:抽取的后台执行器(单飞;门过起飞、空闲拍收账)。
    // 声明在 memory_turns_/session_runtime_ 之后 = 逆序析构先走:析构里
    // 取消 + 有界等待 + detach,trajectory(session_runtime_ 持)还没死,
    // 迟归 worker 的旁路桥提交不悬垂。
    lubancode::app::TurnMemoryExtractor memory_extractor_;
    // 上一枚起飞回合的尾延迟起点(回合收口拍):迟到收账时折"收口到
    // 收账完成"的墙钟(MemoryTurnLedger 的并档口径)。只主线程读写。
    std::chrono::steady_clock::time_point memory_tail_started_{};
    // P6:本体在 SessionRuntime.always_allowed(),这里引用别名(按 a 落
    // 进来的同一本账,远端审批 accept_for_session 也写它)。声明在
    // session_runtime_ 之后——构造序先本体后引用,别名绑的是活对象
    //(原先排反了,clang -Wuninitialized 抓过正着:绑进生内存属 UB)。
    std::set<std::string>& always_allowed_tools;
    // 逐枚追踪单:canonical 工具事件的分线器(持久栅栏落 session、UI 投影
    // 待接 EventSink、录制投影由 RunTurn 挂)。与 session_runtime_ 同寿命。
    // 逐枚追踪单:hub 要抓 session_runtime_ 的 ids/store 引用,构造体里
    // 安家(初始化列表里绑引用不稳,成员序也保证不了先 runtime 后 hub)。
    std::optional<lubancode::runtime::ToolTraceHub> trace_hub_;
    // 事件流(骨架拆解批二:装配点配 sink 列表):会话级分线器。终端账本
    // (TerminalEventSink)先挂一只——事件照单全收逐条记账,渲染接线随
    // 显示剥离后续批次挂;app-server/脚本桥那路(JsonEventSink)以后往这
    // 串。SessionRuntime(TurnEventAdapter)与 TraceHub 的投影都落这里。
    // 声明序保证:fanout 先死、账本后死、再 hub、再 runtime(持裸指针的
    // 先退场)。
    lubancode::runtime::TerminalEventSink terminal_event_ledger_;
    lubancode::runtime::FanoutEventSink session_events_;
    // 每轮的 TurnView 存档(终端回合视觉收束单):Ctrl+L/resume 重放走
    // 同一颗渲染器,与实时画面同账。最近 N 轮,不无界攒。
    std::vector<lubancode::runtime::TurnView> turn_views_;
    static constexpr std::size_t kMaxArchivedTurnViews = 8;
    std::string wire_str;
    std::string session_start_ts;
    // P0-6:旧存档的引用成员(store/meta/persisted_count/store_broken/
    // title_pending/sessions_dir)随 SessionStore 删除;标题与压缩序号改
    // 本类本体(真账分别是 control.title.changed 与 compact.applied,
    // 这里只是会话层的活值)。
    int session_compact_epoch = 0;      // 本场第几次压缩(compact.applied 记序)
    std::string session_title;          // /title 设的标题;resume 时取折叠真值
    // 两层标题的"账"那半(骨架拆解反弹·问题 2 自本类拆出
    // app/session_title_account):一场一次/落账成功才占标题/代数弃迟到
    // 结果的判定都在它那,本类只留"打印、发精炼、同步 peer 名册"。代数
    // 在人工 /title、/clear、/resume 时翻号——在飞的精炼结果落地对代,
    // 对不上就弃(人工优先);精炼器持自己的后台线程,析构自带取消与
    // 有界收尾。标题真账自 P0-6 起唯一:control.title.changed。
    lubancode::app::SessionTitleAccount titles_;
    // 最近一次 compact 的台账(第四期 /context"最近一次 compact 所用角色、
    // 模型、前后 token、耗时和校验结果"):一行人话,由压缩路径写。
    std::string last_compact_line;
    // 压缩滞回的会话活账(P1-1 连环压缩):上次压缩收口(成功/反涨拒收/
    // 失败)的压力口径估算记在这,自动触发先过滞回带,同一轮无进展不连压。
    lubancode::app::CompactHysteresis compact_hysteresis_;

    const std::filesystem::path recordings_root;

    // ---- 排队消息 ----
    // 0.28.x:排队消息住会话层 SteeringQueue(cli/queue_model.hpp 的
    // SessionSteeringQueue)——流式监听线程只提交编辑动作,投递由会话泵
    // (PumpSteeringQueue,循环顶/轮次边界)执行。

    // ---- 子系统接线器(会话终章) ----
    // goal/loop/plan/peer/录制各一只:状态+装配+泵+存档恢复归接线器,
    // 控制器持句柄调;会话级状态(theme/config/标题活值)留本类。
    // idle_wakes 是会话级的(子代理/loop/后台命令/标题精修/记忆回执五路
    // 并存),loop 接线器借去挂源。
    lubancode::runtime::IdleWakeCoordinator idle_wakes_;
    lubancode::runtime::IdleWakeCoordinator::Subscription subagent_wake_token_;
    // 后台命令任务的唤醒源(background 管理面单):watcher 报终态那一刻
    // 让空闲主循环醒来,打完成通知 + 刷底栏计数,不等用户再敲一行。
    lubancode::runtime::IdleWakeCoordinator::Subscription background_wake_token_;
    // 标题精修完工的唤醒源(通知时序缺陷单):精修完成不借下一次用户输入
    // 收货——Ready 翻真就让空闲 composer 让位,主循环当场记账改名打通知。
    lubancode::runtime::IdleWakeCoordinator::Subscription title_wake_token_;
    // 记忆提交回执的唤醒源(记忆误报修复单 §五 C):本会话排的写入 job
    // 回执落地(或 job 悬在 pending 却无活 worker)那一刻让位,主循环顶
    // 收账打"已入库/写入失败"——不让后台线程直接打断输入区。
    lubancode::runtime::IdleWakeCoordinator::Subscription memory_receipts_wake_token_;
    // 记忆回合总结完工的唤醒源(回合总结异步化单):抽取在后台跑完
    //(成功/失败/取消都算——usage 是真花的)那一刻让位,主循环顶
    // DrainFinishedTurnMemory 收账;运行中不醒(Ready 才是唤醒条件)。
    lubancode::runtime::IdleWakeCoordinator::Subscription memory_extract_wake_token_;
    lubancode::runtime::IdleWakeCoordinator::Subscription btw_wake_token_;
    GoalSessionWiring goal_wiring_;
    LoopSessionWiring loop_wiring_;
    PlanSessionWiring plan_wiring_;
    PeerSessionWiring peer_wiring_;
    RecordSessionWiring record_wiring_;
    // 泵的公平仲裁(goal 分流合流):goal ready continuation 与 due loop
    // tick 共用一只泵(单飞),PumpNextWork 按优先级 + 公平账定谁走。
    bool PumpScheduledWork();

    // ---- /btw 与 /fork 会话控制原语(设计单 §四/§五) ----
    CommandFlow HandleBtwCommand(const std::string& args, bool from_busy_listener = false);
    CommandFlow HandleForkCommand(const std::string& args, bool from_busy_listener = false);
    bool DispatchBusyImmediateSlash(const std::string& line);
    void DrainFinishedBtw(bool from_busy_worker = false);

    // ---- 骨架拆解反弹·问题 2 拆出的旁挂件 ----
    // 非 turn 事件(后台命令完成/子代理回流)的通知口:控制器折 SessionNotice
    // 递进来,终端画法在 TerminalSessionNoticeSink;经 notice_sink() 拿
    // 基类引用调用,将来 app-server 挂第二只 sink 不用回改这里。
    lubancode::app::TerminalSessionNoticeSink notice_sink_terminal_;
    lubancode::app::SessionNoticeSink& notice_sink();
    // 唤醒识死(主会话输出预留占坑单 §4.3):连续应急放行的会话,后台
    // 子代理完成回流不再自动另起一轮——上下文将尽的通知打一道,去留
    // 交还用户;用户显式输入照常开轮。压力回调与轮收口两处记账。
    ContextExhaustionGate context_exhaustion_gate_;
    // 状态面板拼装材料(骨架拆解反弹·问题 2):指针字段构造尾绑一次,
    // goal/loop 两枚每圈在 Run() 顶刷新,折数在 app/status_panel_assembly。
    lubancode::app::StatusPanelInputs status_inputs_;

    // ---- 杂项 ----
    // 项目配置若显式钉了 active_provider,后续切换继续写回项目;没钉就
    // 记全局"上次使用",跨目录也能沿用。
    const std::optional<std::string> active_provider_write_path;
    // 后台任务 detached registry 的注册时点快照(原先 lambda 按值捕获,
    // 这里照抄成成员,后续 /skill 安装不追进来)。
    std::atomic<bool> turn_in_progress_{false};
    std::atomic<std::uint64_t> btw_session_generation_{1};
    std::mutex btw_print_mutex_;
    std::string last_busy_printed_btw_id_;
    // 必须排在控制器最末:析构时最先 join 旁路 worker,确保 worker 不会摸已销毁成员。
    lubancode::app::BtwRunner btw_runner_;
};

}  // namespace lubancode::app
