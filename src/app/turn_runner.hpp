// 一轮问答的执行器:RunTurn(发一轮、起监听线程与状态画板、收排队消息、
// 打统计行)与分界线(PrintDivider)住在这。
//
// 骨架拆解批二余款:BuildCallbacks(显示回调装配)随 Callbacks 老路退役。
// 显示出水只剩一只口——轮内起(或宿主给)一只 TurnEventAdapter,终端画
// 屏的 TerminalTurnSink 从 sink 侧吃事件流;控制面(确认/钩子/Plan 闸/
// 逐枚追踪)在 RunTurn 里装配 agent::TurnWiring,递给引擎。
//
// 骨架拆解反弹·问题 1:ask_user 的控制台问询(PromptAskUser)整段搬去
// cli/ask_user_prompt;确认的终端半边(参数详情/diff 预览/三档菜单/
// [y/a/N]/"允许并记住"的 settings.local.json 持久化)搬去
// cli/tool_confirm_ui。这里只剩 ConfirmToolUse 的判断半边:裁定 + 拼单
// (ToolConfirmRequest),真终端 IO 一概不碰。
//
// 这一层只认 agent/cli/config/tools/platform 的既有抽象,不 include 会话
// 层的东西;Interactive 与 OneShot 共用。行为、文案、回调次序与搬家前
// 一致——实现住在 turn_runner.cpp(编译边界),公开头只放签名与结果类型。

#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/loop.hpp"
#include "agent/turn_harness.hpp"  // ContinuationSource:one-shot 收工前催验证的续投源
#include "approval_mode.hpp"  // ApprovalMode:公共审批值域(收口审计单 P1)
#include "skills/workflow_recorder.hpp"
#include "api/types.hpp"
#include "cli/context_tracker.hpp"
#include "cli/format_utils.hpp"  // TurnFooterTone(Worked/Stopped/Failed)
#include "cli/image_input.hpp"
#include "cli/live_transcript.hpp"
#include "cli/theme.hpp"
#include "cli/tool_display.hpp"
#include "cli/transcript.hpp"
#include "hooks/dispatcher.hpp"
#include "platform/paths.hpp"
#include "runtime/turn_collector.hpp"
#include "runtime/turn_event_adapter.hpp"
#include "runtime/turn_runtime.hpp"
#include "runtime/tool_trace_hub.hpp"
#include "tools/agent_tool.hpp"
#include "tools/registry.hpp"
#include "tools/todo_tool.hpp"

namespace lubancode::config {
struct ModelCatalog;
}

namespace lubancode::runtime {
class AsyncToolRuntime;  // 异步工具 P2:TurnContext.async_tool_runtime(会话级)
}  // namespace lubancode::runtime

namespace lubancode::app {
class AgentViewRegistry;  // 按代理状态投影单 P1:TurnContext.view_registry(会话级)
class SessionUiDispatcher;  // 按代理状态投影单 P2:TurnContext.ui_dispatcher(会话级)
}  // namespace lubancode::app

namespace lubancode::app {

// main.cpp 原文里这些名字是不限定引用的;搬进 app 命名空间后对齐一下。
using lubancode::cli::StreamBodyTracker;
using lubancode::cli::ToolDisplay;
using lubancode::cli::tr;
using lubancode::cli::trf;

// M11(0.10.0):输入/输出分界线。用户回车提交、模型真要开始作答那一刻打
// 一条,回合结束的统计行之后再打一条,把一问一答从视觉上框出来——纯粹
// 是一条线,不带文字、不带花边。is_console 为假(管道/重定向)时直接
// 什么都不打,不污染被重定向的输出。
void PrintDivider(const lubancode::cli::Theme& theme, bool is_console);

// turn 尾分界线(终端回合视觉收束单):"──── Worked for 6m 41s ────"。
// 每个用户 turn 恰一枚;tone 三档(Worked/Stopped/Failed)对应完成/打断/
// 失败;wall_ms 是整轮墙钟(steady_clock 差,毫秒)。窄屏退化成纯文案。
void PrintTurnFooter(const lubancode::cli::Theme& theme, bool is_console, std::int64_t wall_ms,
                     lubancode::cli::TurnFooterTone tone, int retry_count = 0);

// 主回合活动条在请求恢复各相位的文案拼装(纯函数,单测可直验)。
std::string FormatRequestRetryActivityLabel(const lubancode::api::ModelRequestAttempt& attempt,
                                            lubancode::api::RequestAttemptPhase phase);

// 工具确认的判断半边(骨架拆解反弹·问题 1):裁定在
// runtime::EvaluatePermission(档位 + 权限叠加 + 钩子表态,纯逻辑),这里
// 只拼一份 cli::ToolConfirmRequest 交给终端半边(cli/tool_confirm_ui 的
// AskToolConfirm)——diff 预览、三档菜单、"总是允许"落会话账、
// settings.local.json 追问与持久化全在那边,本文件不碰真终端 IO、不写
// 配置。主回合之外,workflow 的 agent/tool 节点审批口也走这同一颗脑袋
//(见 interactive_session_assembly 的 BuildWorkflowAgentCallbacks),不另开
// 第二套确认逻辑。pre 是 PreToolUse 的归并决策(调用方没接钩子就给默认
// 空表态);has_permission_hooks 为假时跳过 PermissionRequest 钩子的发射。
// permission_floor 是子代理定义带来的档位下限(自定义 Agent 单·阶段 4:
// 只可收窄):会话档比它宽时向下并到它,该问就真问;缺省 Yolo = 没有
// 下限,行为与从前一字不差。档位值域 = 公共 lubancode::ApprovalMode(收口
// 审计单 P1:四套审批枚举收口,不再有 runtime 侧镜像枚举)。
bool ConfirmToolUse(const std::string& tool_use_id, bool auto_confirm,
                    std::set<std::string>& always_allowed_tools, const lubancode::cli::Theme& theme,
                    lubancode::cli::ToolDisplay& display, const std::vector<std::string>& allow_commands,
                    const std::vector<std::string>& deny_commands,
                    lubancode::hooks::HookDispatcher* hook_dispatcher, const runtime::ToolHookDecision& pre,
                    bool has_permission_hooks, tools::ApprovalClass approval_class,
                    const std::string& name, const nlohmann::json& input,
                    const std::function<void(bool asked, bool allowed)>& approval_observer = {},
                    std::optional<ApprovalMode> permission_floor = std::nullopt);

// ---------------------------------------------------------------------------
// TurnContext(骨架拆解批三:harness 合流):RunTurn 二十四参 +
// 回调装配十五参收成一只。三个装配点(交互会话、peer 轮、单发)从前
// 各抱一串位置参数,漏一位就是静默错位;现在填字段,名字自带说明。
// 渲染档位也在这只上表达:终端画(缺省,吃事件流的 TerminalTurnSink)、
// 静默(silent,查看态回流)。事件流适配器(turn_events)批二余款起是唯一
// 出水口:给了用宿主的,没给 RunTurn 自起一只。
// ---------------------------------------------------------------------------
struct TurnContext {
    // ---- 回合本体 ----
    lubancode::agent::Agent* loop = nullptr;      // 谁的轮
    std::string user_input;                       // 本轮用户输入(含图像附件语法)
    bool auto_confirm = false;                    // --yes/管道档:确认回调自动放行
    std::set<std::string>* always_allowed_tools = nullptr;  // 会话级"总是允许"账(调用方持有)
    lubancode::cli::Theme theme{};                // 配色(plain 主题下着色为空串)
    lubancode::cli::ContextTracker* context_tracker = nullptr;
    lubancode::tools::ToolRegistry* registry = nullptr;     // 本轮实际在用的工具表
    lubancode::hooks::HookDispatcher* hook_dispatcher = nullptr;

    // ---- 终端档 ----
    bool is_console = false;                      // 真控制台(管道/重定向恒假)
    std::vector<lubancode::cli::TranscriptItem>* transcript = nullptr;  // 会话级条目存档
    std::shared_ptr<lubancode::tools::TodoListState> todo_state;        // 本轮的 todo 板
    std::atomic<bool>* transcript_expanded = nullptr;  // 紧凑/详细档(跨线程)

    // ---- 确认叠加 ----
    std::vector<std::string> allow_commands;      // run_command 前缀白名单
    std::vector<std::string> deny_commands;       // run_command 前缀黑名单

    // ---- 周边接线 ----
    lubancode::tools::AgentTool* completion_agent = nullptr;  // 后台子代理结果回流口
    // 后台子代理结果即将被本轮 Drain 走前的旁听(轮起捎带 mid_turn=false 与步间
    // inbox 回流 mid_turn=true 共用;此刻 delivered 尚未置位,可读未投递任务号):
    // 交互会话在此折 goal 二级证据与 usage 账。
    std::function<void(bool mid_turn)> before_drain_completions;
    lubancode::skills::WorkflowRecorder* recorder = nullptr;   // 生成技能录制(旁听)
    // Plan 模式(只读研究硬闸):ModePolicy 闸,空 = 没装。
    std::function<std::string(const std::string&, const nlohmann::json&)> mode_gate;
    // 写前作用域闸(AGENTS.md 作用域单 P0):绑定本 Agent 的 resolver 与
    // 已见指纹账。空 = 没装(旧装配),写工具不过闸。
    std::function<std::optional<std::string>(const std::string&, const nlohmann::json&)> scope_gate;
    // 审批悬起旁听(loop 单遗留):真要问用户前 asked(true),答完 answered
    //(allowed)——装配层拿它推 loop scheduler 的 WaitingPermission 账。
    std::function<void(bool asked, bool allowed)> approval_observer;

    // ---- 台账/追踪 ----
    bool silent = false;                          // 静默档(查看态回流):装饰性输出不上屏
    lubancode::runtime::TurnUsageStats* usage_out = nullptr;   // 整轮 usage 出账
    lubancode::runtime::ToolTraceHub* trace_hub = nullptr;     // 逐枚追踪 hub
    std::string thread_id_for_trace;              // trace 口径的会话号
    std::string turn_id_for_trace;                // trace 口径的轮号(空 = 现发)
    lubancode::runtime::TurnView* turn_view_out = nullptr;     // 轮视图存档(Ctrl+L/resume)

    // ---- 轨迹账(P0-2,flag 开的会话才填;空 = 旧路,行为零变) ------
    // 会话轨迹账本(SessionRuntime 持有)。非空 = RunTurn 造一轮边界桥,
    // loop 模型边界与 hub 工具栅栏进同一本 Trajectory Journal(不写
    // SessionStore)。
    lubancode::runtime::TrajectorySessionLedger* trajectory_ledger = nullptr;
    // 异步工具 P2:会话级异步运行时(SessionRuntime 持有,装配层挂入)。
    // 非空且本轮有轮桥 = 批次闸门与投递规划钉进 TurnWiring(每轮换桥);
    // 空(旧装配/没开会话)= 全 inline,行为一字不差。
    lubancode::runtime::AsyncToolRuntime* async_tool_runtime = nullptr;
    // turn.started 的 trigger(§5.1):external_user | queued_user | peer_agent
    // | scheduled_host | goal_continuation。
    std::string trajectory_trigger = "external_user";
    // 身份字段(model.request.prepared 的 provider/wire 名)。
    std::string trajectory_provider;
    std::string trajectory_wire;

    // ---- 模型输出图片(ccmoon 巡检单 P0)----
    // 会话图片目录(<session-dir>/artifacts/sha256,P0-2 归拢)。非空 = 挂上
    // on_model_image 落盘口,模型出的图解码落盘、引用入史;空(单发/没
    // 开会话)= 不挂,图片真来了由引擎明败("未接线图片落盘"),不吞图。
    std::string model_images_dir;

    // ---- MCP 富结果单 P0.5:工具二进制 artifact 目录 ----
    // 会话 artifact 目录(<session-dir>/artifacts/sha256,P0-2 归拢)。非空
    // = 经 TurnWiring.tool_artifact_dir 递给每次工具调用,MCP 返回的图片/
    // 音频/blob 字节先落这里再入史;空(单发/没开会话)= 富二进制块按稳定
    // 错误收口,文本结果不受影响。
    std::string tool_artifact_dir;

    // ---- 输入图片前置拦截(MiniCPM5 真机巡检单 P2)----
    // 模型目录与当前模型身份:目录声明纯文本(capabilities.image=false 或
    // input_modalities 只列 text)的模型,带附件(/image、@路径)的输入在
    // 发送前拦住,不等服务端回 500。目录没声明 = 允许试探。catalog 可空
    //(调用方没接,行为回退现状);model_id 空 = 不查。
    const lubancode::config::ModelCatalog* model_catalog = nullptr;
    std::string model_id;
    std::string active_provider;

    // ---- 事件流(骨架拆解批二;批二余款升唯一出水口)----
    // SessionRuntime::MakeTurnAdapter() 造的那只(落点已挂会话事件链)。
    // 给了就复用:Start(复用 trace 口径的 turn_id)→ 终端画屏的 sink 从
    // AttachAlongside 补挂 → 收口 Finish(三档 tone 映射终态),Stop 钩子
    // 续跑轮并入同一 turn 的账;缺省 nullptr(单发/单测)= RunTurn 就地起
    // 一只本地适配器,同一套接线。终端渲染照旧逐字节——改的是水的来路。
    lubancode::runtime::TurnEventAdapter* turn_events = nullptr;

    // ---- 会话标题精炼:发车即起飞(标题触发提前单)----
    // 主回合 BeginTurn 铸号、RecordInput 落完之后的首模型请求之前回调一次。
    // 宿主(终端会话)在此立即起飞标题精炼——v3 场旁路桥的 title_refine
    // 账归首问主回合号(active_main_turn_id,BeginTurn 起 EndTurn 不清),
    // 此刻起飞与主 turn 并行不撞账;HTTP 采样走独占 detached backend。
    // 空(单发/单测/没挂)= 不起飞,一字不变。
    std::function<void()> after_turn_bridge_open;

    // ---- 按代理状态投影单 P1:会话级视图登记簿 ----
    // 会话持有(InteractiveSession),空(单发/单测/旧装配)= 不分账:
    // sink 收账直走、绘制恒开,行为与从前一字不差。非空 = 本轮的视图账经
    // 登记簿进锁、修订号由它发号;main 离屏期间收账照走、绘制被闸,切回
    // 重铺按水位接续;收口 chrome 也按"当前页是不是 main"让路。
    lubancode::app::AgentViewRegistry* view_registry = nullptr;

    // ---- 按代理状态投影单 P2:会话级 UI 调度 ----
    // 会话持有(InteractiveSession),空(单发/单测/旧装配)= sink 用本地
    // 泵,行为与从前一字不差。非空 = sink 的事件(流内+控制路)一律提交
    // 调度命令、统一提交锁内落笔——产生事件的线程不碰终端;确认菜单的
    // 问话走审批通道(监听线程出菜单),换页事务/插行/重铺经 RunUiSync
    // 同一把提交锁。
    lubancode::app::SessionUiDispatcher* ui_dispatcher = nullptr;

    // ---- one-shot 墙钟预算与收工前催验证单 ----
    // 整场墙钟预算(单发持有,活过本轮)。非空 = 钉进 TurnWiring(步顶闸/
    // 附注/工具死线),并起一只看门狗:死线前 10 秒仍有请求在飞就置停止
    // 旗掐断,本轮按预算耗尽收场——Close 与 --output 导出还来得及做。
    // 空(交互/peer/单测)= 不钉不起,一字不变。
    lubancode::agent::WallClockBudget* wall_budget = nullptr;
    // 续投源(单发的收工前催验证):一轮正常收口后问它要不要再跑一轮,
    // 递进 DriveOptions.continuation;续跑消息走 Agent::Run 的字符串口,
    // 正规 user 消息落账。空 = 单轮即收(交互会话照旧)。
    lubancode::agent::ContinuationSource continuation;
};

// RunTurn() 的结果:status 沿用老语义(0 成功、非 0 出错);cancelled 标记
// 这一轮是不是被 ESC 打断的(打断不算错误,status 照样是 0)。
// 0.28.x 起,流式期间排下的消息不再经这里事后搬运——监听线程直接落进会话层
// SteeringQueue(cli/queue_model.hpp),由会话泵在安全点(工具边界/收场)
// 投递,queued_lines 字段随之废除。
struct RunTurnResult {
    int status = 0;
    bool cancelled = false;
};

std::string ImageInputErrorText(const lubancode::cli::ImageInputError& error);

// 发一轮用户输入(TurnContext 收参,批三):走 agent loop(可能会有若干次
// 工具调用来回),流式打字机打印回复,结束后按档打统计行。监听线程
//(TurnInputListener)、流式 footer、心跳、分界线的存废与从前同一套
//(见 TurnContext 字段注释与 turn_runner.cpp 内注)。循环本体、Stop 钩子
// 续跑环、取消链、收场分型在 agent::TurnHarness(与子代理同一份)。
RunTurnResult RunTurn(TurnContext ctx);

}  // namespace lubancode::app
