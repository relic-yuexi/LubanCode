// turn_runner.hpp 的实现:PrintDivider/RunTurn 与控制面装配(BuildTurnWiring)
// 的函数体全在这只 translation unit 里,控制台读取、状态画板、分界线、图像
// 输入等终端依赖不往公开头漏。
//
// 骨架拆解反弹·问题 1:PromptAskUser(ask_user 问询)整段搬去
// cli/ask_user_prompt;确认的终端半边(参数详情/diff 预览/三档菜单/
// [y/a/N]/settings.local.json 持久化)搬去 cli/tool_confirm_ui。这里只剩
// 判断与拼单,不碰真终端 IO、不写配置文件。

#include "app/turn_runner.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <typeinfo>
#include <utility>

#include "agent/compact.hpp"
#include "agent/model_image_store.hpp"  // LandModelImage:on_model_image 落盘口的实现
#include "agent/token_calibrator.hpp"  // DefaultTokenCalibrator:token 估算校准的进程级实例
#include "agent/turn_harness.hpp"
#include "agent/unattended_guard.hpp"  // WallClockBudget:one-shot 墙钟看门狗的死线
#include "app/agent_view_registry.hpp"  // 按代理状态投影单 P1:收账/绘制分账
#include "app/hook_runtime.hpp"
#include "app/session_ui_dispatcher.hpp"  // 按代理状态投影单 P2:会话级 UI 调度
#include "app/terminal_turn_sink.hpp"
#include "app/tool_call_scope.hpp"  // ToolCallScopeTable:审批链中间产物的逐调用账(P1 拆槽)
#include "cli/approval_channel.hpp"  // 按代理状态投影单 P2:审批的独立响应通道(P3 补目标绑定)
#include "cli/console_input.hpp"
#include "cli/divider.hpp"
#include "cli/format_utils.hpp"
#include "cli/global_notice.hpp"  // P3:无法归属的诊断进显式全局通知区
#include "cli/i18n.hpp"
#include "cli/queue_model.hpp"
#include "cli/terminal_port.hpp"
#include "cli/tool_confirm_ui.hpp"
#include "config/model_catalog.hpp"
#include "platform/console.hpp"
#include "ptc/ptc_tool.hpp"
#include "runtime/async_tool_runtime.hpp"  // 异步工具 P2:批次闸门/投递规划接线(终端宿主)
#include "runtime/hook_host_services.hpp"
#include "runtime/middleware_runtime.hpp"
#include "runtime/middleware_v3_sink.hpp"
#include "runtime/plugin_tool.hpp"
#include "runtime/tool_trace_hub.hpp"
#include "runtime/scoped_turn_bindings.hpp"
#include "runtime/turn_runtime.hpp"
#include "tools/command_safety.hpp"
#include "tools/run_command.hpp"
#include "tools/undo_file_edit.hpp"
#include "tools/hooks.hpp"
#include "tools/lua_tool.hpp"

namespace lubancode::app {

// 终端接线收尾单:本文件的 stdout/stderr 写全走输出端口(TermOut/
// TermErr),散打清零——改道与锁规矩见 cli/terminal_port.hpp。
using lubancode::cli::TermOut;
using lubancode::cli::TermErr;

// M11(0.10.0):输入/输出分界线。用户回车提交、模型真要开始作答那一刻打
// 一条,回合结束的统计行之后再打一条,把一问一答从视觉上框出来——纯粹
// 是一条线,不带文字、不带花边。is_console 为假(管道/重定向)时直接
// 什么都不打,不污染被重定向的输出。宽度用 cli::DetectConsoleWidth()
// 现测,测不到就交给 cli::BuildDividerLine 自己按 80 列兜底。颜色用
// theme.stats(跟 token 统计行、cwd 提示同一档"淡色信息"),plain 主题下
// theme.stats 本来就是空串,着色形同虚设,不用另外判断。
void PrintDivider(const lubancode::cli::Theme& theme, bool is_console) {
    if (!is_console) {
        return;
    }
    const std::optional<int> width = lubancode::cli::DetectConsoleWidth();
    const bool plain = theme.reset.empty();
    // 0.21.x:分界线满终端宽——max_width 传终端宽自身,
    // min(console_width - 1, console_width) 恒等于 console_width - 1,去掉旧的
    // 80 列上限;探测失败按 80 兜底不变。
    const int detected = width.value_or(80);
    const std::string line = lubancode::cli::BuildDividerLine(detected, plain, detected);
    if (line.empty()) {
        return;
    }
    TermOut() << theme.stats << line << theme.reset << "\n";
    TermOut().flush();
}

// turn 尾分界线(终端回合视觉收束单):"──── Worked for 6m 41s ────"。
// 每个用户 turn 恰一枚,落在正文/错误/打断提示之后、下一只 composer 之前。
// tone 按终态挑:正常 Worked、打断 Stopped、失败/预算耗尽 Failed。墙钟
// 由调用方按 steady_clock 算好递进来(毫秒)。
// is_console 为假(管道/重定向)也落——只是退成纯文案(不带横线装饰):
// 这是回合的时间账,automation 的 stdout 契约里该有它;开头那条裸分界线
// 沿老规矩只在真控制台打,两者口径不同(那条是装饰,这条是账)。
void PrintTurnFooter(const lubancode::cli::Theme& theme, bool is_console, std::int64_t wall_ms,
                     lubancode::cli::TurnFooterTone tone, int retry_count) {
    const bool plain = theme.reset.empty() || !is_console;
    const std::optional<int> width = lubancode::cli::DetectConsoleWidth();
    const int detected = width.value_or(80);
    const std::string text =
        lubancode::cli::FormatTurnFooterText(wall_ms, tone) + lubancode::cli::FormatRetryNote(retry_count);
    const std::string line = lubancode::cli::BuildTurnFooterLine(text, detected, plain);
    if (line.empty()) {
        return;
    }
    // 正文末尾那枚 '\n' 只负责把光标送到下一行,不算空白行。真终端按
    // 区块间距表再垫一口气,免得 Worked/Stopped/Failed 横线贴住末句。
    // 管道输出守原契约,不额外插空行。
    if (is_console) {
        for (int gap = 0;
             gap < lubancode::cli::GapBetween(lubancode::cli::BlockRole::AssistantText,
                                               lubancode::cli::BlockRole::TurnFooter);
             ++gap) {
            TermOut() << "\n";
        }
    }
    TermOut() << theme.stats << line << theme.reset << "\n";
    TermOut().flush();
}

std::string FormatRequestRetryActivityLabel(const lubancode::api::ModelRequestAttempt& attempt,
                                            lubancode::api::RequestAttemptPhase phase) {
    using Phase = lubancode::api::RequestAttemptPhase;
    switch (phase) {
        case Phase::Retrying: {
            const long long backoff_secs = (attempt.backoff_ms.count() + 999) / 1000;
            if (!attempt.error_code.empty()) {
                return trf("spinner.retrying_backoff", attempt.attempt, lubancode::api::kMaxRequestRetries,
                           backoff_secs, attempt.error_code);
            }
            return trf("spinner.retrying_backoff_plain", attempt.attempt, lubancode::api::kMaxRequestRetries,
                       backoff_secs);
        }
        case Phase::Started:
            if (attempt.attempt > 1) {
                return trf("spinner.retrying", attempt.attempt - 1, lubancode::api::kMaxRequestRetries);
            }
            return tr("spinner.thinking");
        case Phase::Succeeded:
        case Phase::Exhausted:
            return tr("spinner.thinking");
    }
    return tr("spinner.thinking");
}

// 鲁班图标:启动、/clear 后各打一次,纯装饰,不承载信息(信息在紧跟着的
// PrintBanner 里)。边框版,四行,配色沿用 PrintBanner 同一套语义色——
// 标题行跟版本行一样用 theme.banner(主色),副标题跟 cwd 提示行一样用
// theme.stats(淡色信息),不新开配色。管道/重定向模式(调用方按
// spinner_enabled/is_console 判断)不该打这些装饰字符,由调用方决定

// ---------------------------------------------------------------------------
// P2(显示系统剥离单):确认问话的终端实现,包成 InteractionBroker 形状。
//
// ConfirmToolUse 是原来 BuildCallbacks 里那枚 on_tool_confirm 闭包的原文
// 搬家(一个字没改,注释一并随行):会话级确认档(yolo/auto/confirm)、
// settings.local.json 的 allow/deny 前缀、PreToolUse 归并决策、
// PermissionRequest 钩子、三档菜单/[y/a/N]、settings.local.json 追问,全
// 在这里。BuildCallbacks 的同步回调(async 缺位的回落路)与异步审批通道
// (async 主路)共用这一份——同一颗脑子,两条门。
//
// ReadyApprovalFuture 是"当场问完"的 future:结果在构造时就绪,WaitApproval
// 立即返回。远端前端(app-server/Web/Tauri)后续在同一枚
// on_tool_confirm_async 挂接点上换"登记 request_id、等 ResolveApproval"
// 的悬起实现,RunOneTool 与本文件都不用动。
// ---------------------------------------------------------------------------
namespace {

class ReadyApprovalFuture final : public lubancode::runtime::InteractionFuture {
public:
    explicit ReadyApprovalFuture(lubancode::runtime::ApprovalResponse response) : response_(std::move(response)) {}

    std::optional<lubancode::runtime::ApprovalResponse> WaitApproval() override { return response_; }
    // 审批路的 future 用不到提问(ask_user 走 Broker 的另一路):空实现
    // 返回悬空收口,合同允许(实现窄)。
    std::optional<lubancode::runtime::QuestionResponse> WaitQuestion() override { return std::nullopt; }

private:
    lubancode::runtime::ApprovalResponse response_;
};

// P2(按代理状态投影单:确认菜单改"提交审批请求→UI 显示→独立响应通道
// 返回决策"):通道版的悬起 future——工具线程在 future 上等,监听线程
// 出菜单、答完把裁定送回(ESC 打断时 DenyAllPending 收口,不悬死)。
class ChannelApprovalFuture final : public lubancode::runtime::InteractionFuture {
public:
    explicit ChannelApprovalFuture(std::future<bool> decision) : decision_(std::move(decision)) {}

    std::optional<lubancode::runtime::ApprovalResponse> WaitApproval() override {
        const bool allowed = decision_.get();
        lubancode::runtime::ApprovalResponse response;
        response.decision = allowed ? lubancode::runtime::InteractionDecision::Accept
                                     : lubancode::runtime::InteractionDecision::Decline;
        return response;
    }
    std::optional<lubancode::runtime::QuestionResponse> WaitQuestion() override { return std::nullopt; }

private:
    std::future<bool> decision_;
};

}  // namespace

// ---------------------------------------------------------------------------
// P3(显示系统剥离单):终端装配的档位翻译。cli::CurrentConfirmMode() 读的
// 是 SharedEditor 那枚跨线程档位(Shift+Tab 流式切档),业务值域只有公共
// ApprovalMode 一枚——CLI 显示档过具名桥 cli::ToApprovalMode 进来,一处
// (收口审计单 P1:散落的五份 switch 与枚举间 static_cast 全数收口)。
// ---------------------------------------------------------------------------
namespace {

lubancode::runtime::TurnRuntime::Options BuildTurnRuntimeOptions(
    bool auto_confirm, std::set<std::string>& always_allowed_tools, const std::vector<std::string>& allow_commands,
    const std::vector<std::string>& deny_commands, lubancode::hooks::HookDispatcher* hook_dispatcher) {
    lubancode::runtime::TurnRuntime::Options options;
    options.auto_confirm = auto_confirm;
    options.permission_mode = lubancode::cli::ToApprovalMode(lubancode::cli::CurrentConfirmMode());
    options.always_allowed = &always_allowed_tools;
    options.allow_commands = allow_commands;
    options.deny_commands = deny_commands;
    options.hook_dispatcher = hook_dispatcher;
    return options;
}

}  // namespace

// 确认问话的判断半边(骨架拆解反弹·问题 1:判断与渲染分家)。
// P3(显示系统剥离单):档位/黑名单/钩子表态的裁定已抽去
// runtime::EvaluatePermission 与 runtime::EmitPermissionRequest(纯逻辑,
// 可脱离终端单测)。本轮整改再把"把决定落到画面上"的活——diff 预览、
// 三档菜单、[y/a/N]、settings.local.json 追问与持久化——整段搬去
// cli/tool_confirm_ui:这里只拼一份 ToolConfirmRequest 递过去,不直接碰
// ReadChoiceMenu/ReadLine/ShowDiffPreview,也不写配置文件。裁定次序的
// 完整注释见 runtime/turn_runtime.hpp。
bool ConfirmToolUse(const std::string& tool_use_id, bool auto_confirm,
                    std::set<std::string>& always_allowed_tools, const lubancode::cli::Theme& theme,
                    lubancode::cli::ToolDisplay& display, const std::vector<std::string>& allow_commands,
                    const std::vector<std::string>& deny_commands,
                    lubancode::hooks::HookDispatcher* hook_dispatcher, const lubancode::runtime::ToolHookDecision& pre,
                    bool has_permission_hooks, lubancode::tools::ApprovalClass approval_class,
                    const std::string& name, const nlohmann::json& input,
                    const std::function<void(bool asked, bool allowed)>& approval_observer,
                    std::optional<lubancode::ApprovalMode> permission_floor) {
    // 裁定(纯逻辑,runtime 层):档位 + permissions 叠加 + PreToolUse 表态
    // -> 放行还是问。auto_confirm/--yes 与 yolo 在里头一并判。档位翻译复
    // 用 BuildTurnRuntimeOptions(Confirm/Auto/Yolo 的映射一处定)。
    lubancode::runtime::TurnRuntime::Options core_options =
        BuildTurnRuntimeOptions(auto_confirm, always_allowed_tools, allow_commands, deny_commands, hook_dispatcher);
    // Resolver 已经求得有效五档；有 override 时直接使用，禁止再按枚举
    // ordinal 做 min。auto_confirm(--yes)仍是独立的显式全放。
    if (permission_floor.has_value()) {
        core_options.permission_mode = *permission_floor;
    }
    lubancode::runtime::PermissionContext permission;
    permission.auto_confirm = core_options.auto_confirm;
    permission.mode = core_options.permission_mode;
    permission.always_allowed = core_options.always_allowed;
    permission.allow_commands = &core_options.allow_commands;
    permission.deny_commands = &core_options.deny_commands;
    const lubancode::runtime::PermissionVerdict verdict =
        lubancode::runtime::EvaluatePermission(permission, pre, approval_class, name, input);

    if (verdict.action == lubancode::runtime::PermissionVerdict::Action::Allow) {
        // UI-C:自动放行(--yes/yolo/auto 档的文件工具/选过 a)先算统一
        // diff，存进条目；不再铺一块马上擦掉的临时预览,免得白滚视口、
        // 滚失 Running 锚点。工具完成后在原锚点一次画出留存 diff。
        // 管道模式内部直接返回,输出照旧是稳定纯文本。
        lubancode::cli::ShowAutomaticToolDiff(display, tool_use_id, name, input);
        return true;
    }

    // ---- 真要问用户了:PermissionRequest 钩子先表态(runtime 层发射)。----
    if (has_permission_hooks) {
        const lubancode::runtime::PermissionHookResult hook =
            lubancode::runtime::EmitPermissionRequest(hook_dispatcher, name, input);
        if (hook.reply == lubancode::runtime::PermissionHookReply::Deny) {
            std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
            TermOut() << theme.error << "[hook] PermissionRequest 钩子拒绝执行 " << name << ": " << hook.reason
                      << theme.reset << "\n";
            return false;
        }
        if (hook.reply == lubancode::runtime::PermissionHookReply::Allow) {
            lubancode::cli::ShowAutomaticToolDiff(display, tool_use_id, name, input);
            return true;
        }
        // 全不表态 -> 正常问用户(落下去)。
    }

    // 拼单,交终端半边(cli/tool_confirm_ui):铺详情/diff、三档菜单或
    // [y/a/N] 读行、答完收画面、"允许并记住"的追问与持久化全在那边。
    // "sink 收到用户选择后调 OnToolAllowedPersist"的接线也在那只文件里,
    // 本文件不再 include config/config.hpp 写 settings.local.json。
    lubancode::cli::ToolConfirmRequest request;
    request.tool_use_id = tool_use_id;
    request.name = name;
    request.input = input;
    request.auto_confirm = auto_confirm;
    request.always_allowed = &always_allowed_tools;
    request.theme = &theme;
    request.display = &display;
    request.approval_observer = approval_observer;
    return lubancode::cli::AskToolConfirm(request);
}

namespace {

// 一轮的控制面装配 + 本轮工具接线(骨架拆解批二余款:BuildCallbacks 退役
// 后的控制半;显示半在 TerminalTurnSink,sink 侧吃事件流)。确认逻辑本体在
// ConfirmToolUse(见上),这里只接两条门:同步回落(on_tool_confirm,子代理/
// PTC 转发与单测走的旧路)与异步审批(on_tool_confirm_async,当场问完的
// 同步短路)。registry 里注册了 "agent" 工具的话,顺带把这一轮现算好的确认/
// 记账/打印逻辑通过 SetHooks 灌给它,子代理被调用时就能用上同一套(详见
// tools/agent_tool.hpp 顶部注释);子代理自己的显示事件走 events 这只口
//(从路适配器在 agent_tool 里现起,原样并进宿主流)。PTC 工具同链。
lubancode::agent::TurnWiring BuildTurnWiring(TurnContext& ctx, ToolDisplay& display,
                                             lubancode::runtime::TurnUsageStats& usage_stats,
                                             const std::atomic<bool>& cancel_flag,
                                             lubancode::runtime::TurnEventAdapter& events,
                                             lubancode::runtime::TrajectoryTurnBridge* trajectory_bridge) {
    const bool auto_confirm = ctx.auto_confirm;
    std::set<std::string>& always_allowed_tools = *ctx.always_allowed_tools;
    const lubancode::cli::Theme& theme = ctx.theme;
    lubancode::tools::ToolRegistry& registry = *ctx.registry;
    lubancode::hooks::HookDispatcher* hook_dispatcher = ctx.hook_dispatcher;
    const std::vector<std::string>& allow_commands = ctx.allow_commands;
    const std::vector<std::string>& deny_commands = ctx.deny_commands;
    const std::atomic<bool>* cancel_flag_ptr = &cancel_flag;
    lubancode::runtime::ToolTraceHub* trace_hub = ctx.trace_hub;
    const std::function<std::string(const std::string&, const nlohmann::json&)>& mode_gate = ctx.mode_gate;
    const std::function<void(bool asked, bool allowed)>& approval_observer = ctx.approval_observer;
    lubancode::agent::TurnWiring wiring;

    // P0-2 轨迹接线:loop 的模型边界(request/usage/output)进本轮边界桥。
    // 空 = flag 关的旧路,一处不设。
    wiring.boundary_recorder = trajectory_bridge;

    // token 估算校准(token 估算校准单):主会话接进程级校准器——每请求
    // 记一对 (默认尺估算+字节, 实报完整输入),双闸/预检估算乘中位系数。
    // /context 的校准行读同一只实例,主会话与子代理同桶共享。
    wiring.token_calibrator = &lubancode::agent::DefaultTokenCalibrator();

    // Plan 模式(只读研究硬闸单):ModePolicy 接到 RunOneTool 的
    // on_mode_policy 挂点。空 gate = 没装 Plan 闸(单测/子代理旧路)。
    wiring.on_mode_policy = mode_gate;

    // 写前作用域闸(AGENTS.md 作用域单 P0):同一挂点族。闭包绑着本
    // Agent 的 resolver(共享一只)与已见指纹账(自持一份);空 = 没装,
    // 写工具照旧行为。
    wiring.on_scope_gate = ctx.scope_gate;

    // hooks:dispatcher 为空指针或没有工具事件的定义是常态(没配 hooks 的
    // 用户占多数),这时候干脆不设这些回调——跟"没有 hooks 系统"时行为
    // 完全一样。配了就全走 dispatcher:来源相加、信任审查、并发归并都在
    // 那一层,这里只发事件、领决策。P3 起 payload 组装与归并映射在
    // runtime::Emit* 一处(turn_runtime.cpp),这里只接线。
    const bool has_tool_hooks = lubancode::runtime::HasToolHooks(hook_dispatcher);
    const bool has_permission_hooks = lubancode::runtime::HasPermissionHooks(hook_dispatcher);
    // 四层生命周期单 P2:Step 层分层 Hook 的接线(与工具族同规矩——没配
    // 就不设回调,行为与"没有 hooks 系统"逐字节一致)。
    if (lubancode::runtime::HasStepHooks(hook_dispatcher)) {
        wiring.on_pre_step_hook = [hook_dispatcher](const std::string& step_id, const std::string& turn_id,
                                                    int step_index) {
            return lubancode::runtime::EmitPreStep(hook_dispatcher, step_id, turn_id, step_index);
        };
        wiring.on_post_step_hook = [hook_dispatcher](const lubancode::api::UsageReport& report) {
            lubancode::runtime::EmitPostStep(hook_dispatcher, report);
        };
    }
    // LuaHook 单 P0-B:PreRequest 中间件(§4.36,每次物理模型请求构建完成、
    // 上 wire 前)。三入口共用 runtime::RunPreRequestMiddleware——CLI/one-shot
    // 走这里的接线,app-server 走 AgentChannelEngine 的同一函数;没挂核或
    // PreRequest 零注册 = 不设回调,loop 一处不调,行为与从前逐字节一致。
    if (lubancode::runtime::HasPreRequestMiddleware(hook_dispatcher)) {
        wiring.on_pre_request_hooks = [hook_dispatcher](const std::string& step_id, const std::string& turn_id,
                                                        const nlohmann::json& frozen_request_snapshot,
                                                        const lubancode::runtime::PreRequestBudget& budget) {
            lubancode::runtime::MiddlewareHookContext context;
            context.turn_id = turn_id;
            context.step_id = step_id;
            context.purpose = "interactive";
            const lubancode::runtime::PreRequestStages stages =
                lubancode::runtime::RunPreRequestMiddleware(hook_dispatcher, frozen_request_snapshot, budget,
                                                            context);
            if (!stages.dispatched) {
                return std::string();  // 空核(装配中途被摘):不拦,老路照旧
            }
            if (stages.decision == "allow") {
                return std::string();
            }
            return "PreRequest 钩子拦下本次请求[" + stages.decision + "]: " + stages.reason;
        };
    }
    // PreToolUse 的归并决策与审批类别要在确认回调里继续用(allow 跳过用户
    // 确认、ask 强制问一句)——确认回调的签名不带它们,旧路靠两只跨调用共
    // 享槽(pre_decision_slot/approval_class_slot)偷渡:同批两枚调用裁决不
    // 同就会串槽。执行链拆分单 P1 起按 tool_use_id 记逐调用账:PreToolUse/
    // 权限预裁定各写自己那枚,确认口取走自己那枚(取走即清,不跨调用残留)。
    // 子代理/PTC 转发的是同一批 std::function(闭包随行),账照常可用;P2
    // 并行化时两只确认口可能同时在跑,表要加锁(见 tool_call_scope.hpp 的
    // 线程契约)——本批执行链仍是同线程串行,先保行为不变。
    auto call_scopes = std::make_shared<lubancode::app::ToolCallScopeTable>();
    if (has_tool_hooks) {
        wiring.on_pre_tool_use_hook = [hook_dispatcher, call_scopes](
                                          const std::string& tool_use_id, const std::string& name,
                                          const nlohmann::json& input) -> lubancode::runtime::ToolHookDecision {
            lubancode::runtime::ToolHookDecision decision =
                lubancode::runtime::EmitPreToolUse(hook_dispatcher, name, input);
            call_scopes->RecordPre(tool_use_id, decision);
            return decision;
        };

        wiring.on_post_tool_use_hook = [hook_dispatcher](
                                           const std::string& /*tool_use_id*/, const std::string& name,
                                           const nlohmann::json& input,
                                           const lubancode::tools::Tool::Result&
                                           result) -> std::vector<std::string> {
            return lubancode::runtime::EmitPostToolUse(hook_dispatcher, name, input, result);
        };

        // UI 相位:checking_hook/blocked 由 ToolDisplay 按 tool_use_id 路由到
        // 对应条目(P4;子代理工具的 id 在转发链上随行);等权限/运行的过渡
        // 由既有 OnConfirmRequest/终态渲染覆盖,不重复画。
        wiring.on_tool_phase = [&display](const std::string& tool_use_id, const std::string& /*name*/,
                                          lubancode::runtime::ToolPhase phase) {
            switch (phase) {
                case lubancode::runtime::ToolPhase::CheckingHook:
                    display.OnHookCheckingText(tool_use_id);
                    break;
                case lubancode::runtime::ToolPhase::Blocked:
                    display.OnHookMarkBlocked(tool_use_id);
                    break;
                case lubancode::runtime::ToolPhase::WaitingPermission:
                case lubancode::runtime::ToolPhase::Running:
                    break;
            }
        };
    }

    wiring.on_permission_evaluate =
        [auto_confirm, &always_allowed_tools, &allow_commands, &deny_commands, hook_dispatcher, &display,
         call_scopes](
            const std::string& tool_use_id, const std::string& name,
            lubancode::tools::ApprovalClass approval_class, const nlohmann::json& input,
            const lubancode::runtime::ToolHookDecision& pre) {
            call_scopes->RecordApprovalClass(tool_use_id, approval_class);
            const auto options = BuildTurnRuntimeOptions(auto_confirm, always_allowed_tools, allow_commands,
                                                         deny_commands, hook_dispatcher);
            lubancode::runtime::PermissionContext permission;
            permission.auto_confirm = options.auto_confirm;
            permission.mode = options.permission_mode;
            permission.always_allowed = options.always_allowed;
            permission.allow_commands = &options.allow_commands;
            permission.deny_commands = &options.deny_commands;
            const auto verdict = lubancode::runtime::EvaluatePermission(permission, pre, approval_class, name, input);
            if (verdict.action == lubancode::runtime::PermissionVerdict::Action::Allow) {
                lubancode::cli::ShowAutomaticToolDiff(display, tool_use_id, name, input);
            }
            return verdict;
        };

    wiring.on_tool_confirm = [auto_confirm, &always_allowed_tools, &theme, &display, &allow_commands,
                              &deny_commands, hook_dispatcher, call_scopes,
                              has_permission_hooks, approval_observer](const std::string& tool_use_id,
                                                                      const std::string& name,
                                                                      const nlohmann::json& input) -> bool {
        const lubancode::app::ToolCallScope scope = call_scopes->Take(tool_use_id);
        return ConfirmToolUse(tool_use_id, auto_confirm, always_allowed_tools, theme, display, allow_commands,
                              deny_commands, hook_dispatcher, scope.pre, has_permission_hooks,
                              scope.approval_class, name, input, approval_observer);
    };

    // P2(显示系统剥离单 + 按代理状态投影单:确认菜单走审批通道):同一份
    // 裁定与问话逻辑,问话半边不再由本线程占屏——presenter 提交进
    // cli::SessionApprovalChannel,监听线程(流式期间的键盘所有者)取走
    // 出菜单,答完经独立响应通道(future)把裁定送回;工具线程只等结果,
    // 一个终端字节不写。当前查看页不是 owner(main)时请求不显屏,底栏
    // 通知位标"待审批",切回那页才开。通道没服务者(单发/管道/监听未起)
    // Submit 落空,presenter 当场跑,行为与旧路一字不差。
    // on_tool_confirm_async 缺位的旧路(子代理/PTC 转发、单测)不走这里,
    // 照旧同步、不许多线程化。
    // P3 目标绑定:世代(/clear、/resume 换代后旧审批串不进来)+本轮
    // canonical turn id(回合收口按它收口)。ctx.turn_id_for_trace 在 RunTurn
    // 铸号后已写回 canonical 那枚;这里提局部量进捕获(lambda 捕获表本就
    // 逐项点名,不整只捕 ctx)。
    const std::uint64_t approval_session_generation =
        ctx.view_registry != nullptr ? ctx.view_registry->session_generation() : 0;
    const std::string approval_turn_id = ctx.turn_id_for_trace;
    wiring.on_tool_confirm_async =
        [auto_confirm, &always_allowed_tools, &theme, &display, &allow_commands, &deny_commands, hook_dispatcher,
         call_scopes, has_permission_hooks, approval_observer, approval_session_generation,
         approval_turn_id](const lubancode::runtime::ApprovalRequest& request)
        -> std::shared_ptr<lubancode::runtime::InteractionFuture> {
        const lubancode::app::ToolCallScope scope = call_scopes->Take(request.tool_use_id);
        auto presenter = [auto_confirm, &always_allowed_tools, &theme, &display, &allow_commands, &deny_commands,
                          hook_dispatcher, has_permission_hooks, approval_observer, scope,
                          request]() -> bool {
            return ConfirmToolUse(request.tool_use_id, auto_confirm, always_allowed_tools, theme, display,
                                  allow_commands, deny_commands, hook_dispatcher, scope.pre, has_permission_hooks,
                                  scope.approval_class, request.tool_name, request.input, approval_observer);
        };
        if (auto decision = lubancode::cli::SessionApprovalChannel().Submit(
                /*owner_task_id=*/0, request.tool_name, std::move(presenter),
                /*session_generation=*/approval_session_generation,
                /*turn_id=*/approval_turn_id)) {
            return std::make_shared<ChannelApprovalFuture>(std::move(*decision));
        }
        const bool allowed = presenter();
        lubancode::runtime::ApprovalResponse response;
        response.decision = allowed ? lubancode::runtime::InteractionDecision::Accept
                                    : lubancode::runtime::InteractionDecision::Decline;
        return std::make_shared<ReadyApprovalFuture>(std::move(response));
    };

    // 显示出水口(唯一):主轮回合直连这只适配器;终端画屏(TerminalTurnSink,
    // 见 RunTurn 的装配)与会话事件链都在 sink 侧。
    wiring.events = &events;

    // 模型输出图片的落盘口(ccmoon 巡检单 P0;P0-2 归拢):目录给了才挂
    // ——引擎拿到 ImageOutput 就解码验身、原子落 <会话目录>/artifacts/
    // sha256/,还引用入史;没给目录(单发路)不挂,图片来了引擎明败,
    // 不吞图。
    if (!ctx.model_images_dir.empty()) {
        const std::string images_dir = ctx.model_images_dir;
        wiring.on_model_image = [images_dir](const lubancode::api::ImageOutput& image) {
            return lubancode::agent::LandModelImage(images_dir, image);
        };
    }

    // MCP 富结果单 P0.5:工具二进制 artifact 目录——MCP 工具返回的图片/
    // 音频/blob 字节的落盘地。没开会话就不给,富二进制块由客户端按稳定
    // 错误收口(明败),不吞字节也不冒充落盘。
    wiring.tool_artifact_dir = ctx.tool_artifact_dir;
    // one-shot 墙钟预算:步顶闸/工具结果附注/工具死线三处认这一只;空 = 没预算。
    wiring.wall_budget = ctx.wall_budget;

    // agent 工具(注册了的话)需要这一轮现算好的转发逻辑:确认回调直接
    // 转发父级那份(三档确认模式照管子代理);usage 累进 usage_stats(统计
    // 行的请求次数、输入输出 token 都要算上子代理那几次请求)但不动
    // context_tracker、也不发布状态行——子代理是完全独立的上下文,它的
    // 用量跟"主对话历史占用多大"是两回事,冲进去反而会把 /context 的数字
    // 带偏成子代理那次请求的大小,而不是主对话真实占用;子代理结束后主
    // 模型带着它的结论发下一次请求,按那次的 usage 再更新。
    if (auto* agent_tool = dynamic_cast<lubancode::tools::AgentTool*>(registry.Find("agent"));
        agent_tool != nullptr) {
        lubancode::tools::AgentTool::Hooks hooks;
        // 子代理的显示事件并进宿主流(从路):agent_tool 现起一只本地适配器,
        // 台账吃一遍、宿主流原样转发(标 subordinate,画屏侧跳过)。给了
        // 这枚指针才并轨;没给(后台)零变化。
        hooks.events = &events;
        // P2(显示系统剥离单):确认转发走旧同步 on_tool_confirm——子代理
        // 的任务线程不该吃 async future(那要 Broker 悬起表配合,后台任务
        // "没人可问"的同步短路正是要保住的路径)。主轮回合有 async 就走
        // async,子代理转发保持同步,两不串。
        hooks.on_tool_confirm = wiring.on_tool_confirm;
        // P3(按代理状态投影单 §六,审批的 owner 绑定):前台子代理的确认
        // 经这枚路由口走审批通道——任务线程把"本任务号 + 已绑好档位的
        // presenter"递上来,这边提交通道(owner=任务页,世代随会话),用户
        // 看着那只子代理菜单才开,别页悬账进底栏通知位;通道没服务者
        //(单发/管道/监听未起)Submit 落空,当场跑 presenter,行为与旧路
        // 一字不差。tools 域不认终端件,路由口是纯 std 类型,通道本体
        // 住在这(宿主层)。
        hooks.on_tool_confirm_routed =
            [](int owner_task_id, std::function<bool()> presenter, const std::string& name) -> bool {
            if (auto decision = lubancode::cli::SessionApprovalChannel().Submit(
                    owner_task_id, name, presenter, lubancode::cli::CurrentAgentViewGeneration())) {
                return decision->get();
            }
            return presenter();
        };
        hooks.on_permission_evaluate = wiring.on_permission_evaluate;
        hooks.on_permission_evaluate_floored =
            [auto_confirm, &always_allowed_tools, &allow_commands, &deny_commands, hook_dispatcher, &display,
             call_scopes](const std::string& tool_use_id, const std::string& name,
                                  lubancode::tools::ApprovalClass approval_class, const nlohmann::json& input,
                                  const lubancode::runtime::ToolHookDecision& pre,
                                  lubancode::ApprovalMode effective) {
                call_scopes->RecordApprovalClass(tool_use_id, approval_class);
                auto options = BuildTurnRuntimeOptions(auto_confirm, always_allowed_tools, allow_commands,
                                                       deny_commands, hook_dispatcher);
                lubancode::runtime::PermissionContext permission;
                permission.auto_confirm = options.auto_confirm;
                permission.mode = effective;
                permission.always_allowed = options.always_allowed;
                permission.allow_commands = &options.allow_commands;
                permission.deny_commands = &options.deny_commands;
                const auto verdict = lubancode::runtime::EvaluatePermission(permission, pre, approval_class,
                                                                            name, input);
                if (verdict.action == lubancode::runtime::PermissionVerdict::Action::Allow) {
                    lubancode::cli::ShowAutomaticToolDiff(display, tool_use_id, name, input);
                }
                return verdict;
            };
        // 权限收窄执法(自定义 Agent 单·阶段 4):同一颗确认脑袋,多带一枚
        // 档位下限——自定义 Agent 定义比会话档严时(父 yolo 子 confirm),
        // 子代理 needs_confirm 的工具真把确认拉回(ConfirmToolUse 里把会话
        // 档向下并到下限),不因父会话开着 yolo 而免问。
        hooks.on_tool_confirm_floored =
            [auto_confirm, &always_allowed_tools, &theme, &display, &allow_commands, &deny_commands,
             hook_dispatcher, call_scopes, has_permission_hooks,
             approval_observer](const std::string& tool_use_id, const std::string& name,
                                 const nlohmann::json& input, lubancode::ApprovalMode floor) -> bool {
            const lubancode::ApprovalMode runtime_floor = floor;
            const lubancode::app::ToolCallScope scope = call_scopes->Take(tool_use_id);
            return ConfirmToolUse(tool_use_id, auto_confirm, always_allowed_tools, theme, display, allow_commands,
                                  deny_commands, hook_dispatcher, scope.pre, has_permission_hooks,
                                  scope.approval_class, name, input, approval_observer, runtime_floor);
        };
        // ESC/Ctrl+C 打断信号透传:没这一行,子代理内部工具循环永远拿到
        // nullptr,顶层怎么置位 cancel_flag 都传不进去——子代理会一路跑到
        // 自己的步数上限(max_steps_per_turn)或任务自然完成才停,ESC/Ctrl+C 对它形同虚设。
        hooks.cancel = cancel_flag_ptr;
        // MCP 富结果单:artifact 目录随派工下发,子代理与主回合落同一份
        // 会话 artifact 目录。
        hooks.tool_artifact_dir = wiring.tool_artifact_dir;
        // UI-B:子代理内层工具也走条目样式(前缀缩进四空格),状态同样原地
        // 更新——启动靠 on_sub_tool_start(台账 sink 在事件侧喂),终态靠
        // 下面包了一层的 post_tool 钩子(agent 工具没有单独的"子工具结束"
        // 回调,post_tool 正好在真执行完之后带着 Result 触发一次,借它回
        // 写;拒绝那条路在确认回调里已经定格)。
        hooks.on_sub_tool_start = [&display](const std::string& tool_use_id, const std::string& name,
                                             const nlohmann::json& input) {
            display.OnSubToolStart(tool_use_id, name, input);
        };
        hooks.on_usage = [&usage_stats, &display](const lubancode::api::UsageReport& report) {
            usage_stats.Add(report);
            display.agent_step_count += 1;  // 子代理每一次独立请求算一步,agent 条目终态摘要用
            // 子代理自己的 token/工具次数/耗时都记在 AgentTool 统一台账里,
            // 代理面板(footer 里那块)按修订号自己刷新,这里不再另记一本。
        };
        // hooks 第三步:控制回调原样转发(deny 定格由 phase(Blocked) 走
        // display 路由,这里不重复画)。
        hooks.on_pre_tool_use_hook = wiring.on_pre_tool_use_hook;
        hooks.on_permission_request = wiring.on_permission_request;
        hooks.on_tool_phase = wiring.on_tool_phase;
        // Plan 模式:子代理同过 ModePolicy(单子:Explore 子代理拿同一
        // Plan mode + 更窄 allowlist,不因独立 context 逃闸)。
        hooks.on_mode_policy = wiring.on_mode_policy;
        hooks.hook_dispatcher = hook_dispatcher;
        // 逐枚追踪单:子代理内层工具事件并轨进主会话的 trace hub。hub 的
        // OnTrace 自带锁与单 writer 落盘,子代理任务线程投递不会跟主
        // JSONL 交错(单子 agent/PTC 节)。parent_execution_id 延迟取值
        //(agent 工具真正开跑时才由 hub 钉)。
        if (trace_hub != nullptr) {
            hooks.on_tool_trace = [trace_hub](const lubancode::agent::ToolTraceEvent& event) {
                trace_hub->OnTrace(event);
            };
            hooks.parent_execution_id_getter = [trace_hub]() {
                return trace_hub->current_agent_execution();
            };
        }
        // P0-2 轨迹(§3.5/§15.6):子代理派工时向会话账本申请独立 JSONL。
        // 子 loop 的边界与工具事件落子账(RunTask 里改挂);父账只发边界
        // 引用(started/终态带 child_run_id 与子账 terminal hash)。空 =
        // flag 关的旧路,子事件照旧旁听进父账。
        if (ctx.trajectory_ledger != nullptr && trace_hub != nullptr && trajectory_bridge != nullptr) {
            lubancode::runtime::TrajectorySessionLedger* ledger = ctx.trajectory_ledger;
            lubancode::runtime::ToolTraceHub* hub = trace_hub;
            lubancode::runtime::TrajectoryTurnBridge* main_bridge = trajectory_bridge;
            // parent_run_id(递归派工单 P1-2 嵌套轨迹边):main 直派传空串
            // (SpawnSubagent 落回 main_run_id,行为不变);嵌套 headless 路
            // 传派工者自己的 agent_run_id——它的父亲是父任务的 run,不是
            // main。call-boundary 回填(AttachChildRun/NoteChildTerminal)
            // 仍只挂在 main_bridge 上——那是 main 自己 calls_ 表的 call_id
            // 命名空间,嵌套派工的 parent_call_id 出自派工者自己的表,挂错
            // 桥会污染 main 的账,故只在 main 直派(parent_run_id 为空)时
            // 才回填;嵌套层自己的调用边界回填是另一件未接的活,不在本单
            // 里顺手做错。
            hooks.trajectory_spawn = [ledger, hub, main_bridge](
                                         const std::string& task_label, const std::string& parent_run_id,
                                         lubancode::runtime::SubagentSpawnFailure* failure_out,
                                         lubancode::runtime::SubagentDispatchMode mode)
                                        -> std::unique_ptr<lubancode::runtime::TrajectorySubagentBridge> {
                const std::string parent_call_id = hub->current_agent_call_id();
                auto child = ledger->SpawnSubagent(parent_call_id, task_label, parent_run_id);
                if (!child.has_value()) {
                    // 子代理空轨迹单 P0-A/P0-B:失败事实不再吞掉——父账落
                    // subagent.run.start_failed typed 事件(阶段+稳定码+
                    // 引用边),agent 工具据此 fail closed,子代理不执行。
                    const std::string effective_parent_run =
                        parent_run_id.empty() ? std::string() : parent_run_id;
                    ledger->NoteSubagentStartFailed(child.error(), effective_parent_run, parent_call_id,
                                                    main_bridge->current_turn_id());
                    if (failure_out != nullptr) {
                        *failure_out = child.error();
                    }
                    return nullptr;
                }
                if (parent_run_id.empty() && mode == lubancode::runtime::SubagentDispatchMode::Foreground &&
                    main_bridge->ManagesToolResultPreviews()) {
                    auto attached = main_bridge->AttachChildRun(parent_call_id, (*child)->run_id(), (*child)->ParentSpawn());
                    if (!attached) {
                        lubancode::runtime::SubagentSpawnFailure failure;
                        failure.stage = "attach_parent";
                        failure.error_code = attached.error();
                        failure.detail = "父轮绑定未确认，孩子没有开跑";
                        failure.reserved_run_id = (*child)->run_id();
                        failure.cleanup_receipt = (*child)->Finish(
                            lubancode::runtime::SubagentExecutionOutcome::StartupRejected, attached.error());
                        ledger->NoteSubagentStartFailed(failure, parent_run_id, parent_call_id,
                                                        main_bridge->current_turn_id());
                        if (failure_out) *failure_out = std::move(failure);
                        return nullptr;
                    }
                } else if (parent_run_id.empty() && !parent_call_id.empty() && !main_bridge->ManagesToolResultPreviews()) {
                    // V2 keeps its existing boundary; background/nested V3 are
                    // explicitly outside this foreground observation capability.
                    (void)main_bridge->AttachChildRun(parent_call_id, (*child)->run_id());
                }
                return std::move(*child);
            };
            // Owned terminal evidence; V3 parent terminal observation/adoption
            // is a later gate. Legacy V2 reads only a complete handoff hash.
            hooks.trajectory_child_finished = [registry = main_bridge->child_terminal_registry()](
                const lubancode::runtime::SubagentTerminalReceipt& receipt) {
                registry->Store(receipt);
            };
        }
        if (wiring.on_post_tool_use_hook) {
            hooks.on_post_tool_use_hook = [&display, base = wiring.on_post_tool_use_hook](
                                              const std::string& tool_use_id, const std::string& name,
                                              const nlohmann::json& input,
                                              const lubancode::tools::Tool::Result&
                                              result) -> std::vector<std::string> {
                const std::vector<std::string> feedback = base(tool_use_id, name, input, result);
                display.OnSubToolResult(tool_use_id, name, input, result);
                return feedback;
            };
        }
        hooks.on_post_tool_hook = [&display](const std::string& tool_use_id, const std::string& name,
                                             const nlohmann::json& input,
                                             const lubancode::tools::Tool::Result& result) {
            // 事件流的收口走子代理自己的从路适配器(sub 工具的 on_tool_done
            // 在那条流上),这里只回写终端子条目终态。
            display.OnSubToolResult(tool_use_id, name, input, result);
        };
        agent_tool->SetHooks(std::move(hooks));
    }

    // PTC 工具(注册了的话):脚本里每一枚 stub 调用都要过这一轮的完整
    // 执行链——PreToolUse/权限/PostToolUse 原样转发(schema 复检与审计在
    // agent::RunOneTool 里),Esc 取消链透传。显示事件刻意走从路(events
    // 直连 + subordinate 标):规格 UI 节要求 PTC 只画一张卡、聚合行在
    // 结果文本里,不把 16 枚同构工具卡刷满屏;外层那枚
    // programmatic_tool_calling 调用照常走 display 的一条卡。
    if (auto* ptc_tool = dynamic_cast<lubancode::ptc::PtcTool*>(registry.Find("programmatic_tool_calling"));
        ptc_tool != nullptr) {
        lubancode::ptc::PtcTool::Hooks hooks;
        // P2:同 agent 工具,转发走旧同步回调(PTC 脚本线程不吃 async future)。
        hooks.on_tool_confirm = wiring.on_tool_confirm;
        hooks.on_permission_evaluate = wiring.on_permission_evaluate;
        hooks.on_pre_tool_use_hook = wiring.on_pre_tool_use_hook;
        hooks.on_permission_request = wiring.on_permission_request;
        hooks.on_tool_phase = wiring.on_tool_phase;
        hooks.on_post_tool_use_hook = wiring.on_post_tool_use_hook;
        // Plan 模式:stub 调用同过 ModePolicy(单子明令)。
        hooks.on_mode_policy = wiring.on_mode_policy;
        // 写前作用域闸(AGENTS.md 作用域单 P0):stub 调用过主 Agent 的闸。
        hooks.on_scope_gate = wiring.on_scope_gate;
        // stub 调用上事件流(从路):16 枚同构调用在 sink 账上逐枚有起止;
        // 终端画面照旧只画一张外层卡(规格"不刷满屏"是画面的规矩,不是
        // 账的规矩)。
        hooks.events = &events;
        hooks.subordinate_stream = true;
        hooks.cancel = cancel_flag_ptr;
        ptc_tool->SetHooks(std::move(hooks));
    }

    // 插件工具(plugins 单第 7 步的 ESC 链):process 插件的 adapter
    //(进程超时/取消同一落锤路)与 Lua 工具(hook 里查旗掐死循环)每轮
    // 灌这一轮的取消旗。registry 是本轮实际在用的表(main/sub 都从这走)。
    // run_command 同链(进程生命线单 P1:前台命令的取消通道——ESC 不再
    // 只能等 120 秒超时)。
    for (const auto& tool : registry.All()) {
        if (auto* plugin_adapter = dynamic_cast<lubancode::runtime::PluginToolAdapter*>(tool.get());
            plugin_adapter != nullptr) {
            plugin_adapter->SetCancel(cancel_flag_ptr);
        }
        if (auto* lua_tool = dynamic_cast<lubancode::tools::LuaTool*>(tool.get()); lua_tool != nullptr) {
            lua_tool->SetCancel(cancel_flag_ptr);
        }
        if (auto* run_command = dynamic_cast<lubancode::tools::RunCommandTool*>(tool.get()); run_command != nullptr) {
            run_command->SetCancel(cancel_flag_ptr);
        }
    }

    return wiring;
}

}  // namespace

std::string ImageInputErrorText(const lubancode::cli::ImageInputError& error) {
    using Kind = lubancode::cli::ImageInputErrorKind;
    switch (error.kind) {
        case Kind::MissingPath: return tr("error.image.missing_path");
        case Kind::NotFound: return trf("error.image.not_found", error.path);
        case Kind::NotRegularFile: return trf("error.image.not_regular", error.path);
        case Kind::UnsupportedType: return trf("error.image.unsupported", error.path);
        case Kind::TooLarge: return trf("error.image.too_large", error.path);
        case Kind::ReadFailed: return trf("error.image.read_failed", error.path);
        case Kind::InvalidImage: return trf("error.image.invalid", error.path);
    }
    return trf("error.image.read_failed", error.path);
}

// 发一轮用户输入(TurnContext 收参,骨架拆解批三):走 agent loop(可能
// 会有若干次工具调用来回),流式打字机打印回复,结束后按档打统计行。
// 循环本体、Stop 钩子续跑环、取消链、收场分型在 agent::TurnHarness(与
// 子代理 agent_tool 的 RunTask 同一份)——这一层只剩终端档的装饰:监听
// 线程、流式 footer、心跳、分界线、静默档台账、事件流适配器的起收。
//
// M10:这里起一条 TurnInputListener,存活区间正好是"发出请求到本轮 Run()
// 结束"——ESC 打断、消息排队都靠它。真控制台之外(管道/重定向)监听器
// 构造函数自己判断不起线程,行为跟 0.7.0 完全一致。
// is_console:M11(0.10.0)新增,决定要不要打输入/输出分界线(管道/重定向
// 模式恒为假,分界线完全不出现,不污染被重定向的输出)。todo_state 同样
// M11 新增,转发给终端事件 sink 给工具终态渲染用;留空指针表示这一轮
// 的 registry 没注册 todo_write(目前两个调用点都注册了,这个默认值只是
// 留个口子)。
// transcript:UI-B(0.12.0)新增,会话级工具条目存档(InteractiveLoop/
// AskOnce 各持有一份,跨多轮累积),UI-C/D 的 Ctrl+E 全文查看要用。
// transcript_expanded:UI-D(0.16.0)紧凑/详细会话级开关(Ctrl+O 翻转,
// InteractiveLoop 持有),详细态下新条目直接按展开版画;回合中切档还会
// 从线程安全快照把现有条目整组重打。AskOnce 不传(nullptr),恒紧凑。
// atomic<bool>:回合执行
// 期间监听线程(另一个线程)会写、Run() 所在的这个线程会读,真机驱动器
// 实测踩到过普通 bool 在这条跨线程路径上的可见性问题(写了但读的那一刻
// 还没看见),换成 atomic<bool> 用 load/store 的 acquire/release 语义堵上。
// allow_commands/deny_commands:settings.local.json 的 run_command 前缀白/黑
// 名单,原样递给 ConfirmToolUse 的权限叠加判定(缺省空表 = 无叠加)。
RunTurnResult RunTurn(TurnContext ctx) {
    // 批三收参后的字段别名:函数体与从前一字不差。
    lubancode::agent::Agent& loop = *ctx.loop;
    const std::string& user_input = ctx.user_input;
    const bool auto_confirm = ctx.auto_confirm;
    std::set<std::string>& always_allowed_tools = *ctx.always_allowed_tools;
    const lubancode::cli::Theme& theme = ctx.theme;
    lubancode::cli::ContextTracker& context_tracker = *ctx.context_tracker;
    lubancode::tools::ToolRegistry& registry = *ctx.registry;
    lubancode::hooks::HookDispatcher* hook_dispatcher = ctx.hook_dispatcher;
    const bool is_console = ctx.is_console;
    std::vector<lubancode::cli::TranscriptItem>& transcript = *ctx.transcript;
    std::shared_ptr<lubancode::tools::TodoListState> todo_state = ctx.todo_state;
    std::atomic<bool>* transcript_expanded = ctx.transcript_expanded;
    const std::vector<std::string>& allow_commands = ctx.allow_commands;
    const std::vector<std::string>& deny_commands = ctx.deny_commands;
    lubancode::tools::AgentTool* completion_agent = ctx.completion_agent;
    lubancode::skills::WorkflowRecorder* recorder = ctx.recorder;
    const bool silent = ctx.silent;
    lubancode::runtime::TurnUsageStats* usage_out = ctx.usage_out;
    lubancode::runtime::ToolTraceHub* turn_trace_hub = ctx.trace_hub;
    const std::string& thread_id_for_trace = ctx.thread_id_for_trace;
    const std::string& turn_id_for_trace = ctx.turn_id_for_trace;
    lubancode::runtime::TurnView* turn_view_out = ctx.turn_view_out;
    lubancode::runtime::TurnEventAdapter* turn_events = ctx.turn_events;
    lubancode::app::AgentViewRegistry* view_registry = ctx.view_registry;
    // P2(收拢写者):会话级 UI 调度。空(单发/单测)= sink 用本地泵,
    // 以下一切照旧;非空 = 事件提交调度、统一提交锁内落笔。
    lubancode::app::SessionUiDispatcher* ui_dispatcher = ctx.ui_dispatcher;

    auto prepared_input = lubancode::cli::PrepareImageInput(user_input, /*consume_binding=*/false);
    if (!silent) {
        // 查看帧跨读取账作废(查看态回流零扰动单):非静默轮的正文/工具画面
        // 会在屏上落笔,查看帧区的绝对行号从此不可信——静默轮零输出,不
        // 作废,重进 composer 时凭账"原处认账"。
        lubancode::cli::InvalidateViewFrameLedger();
    }
    if (!prepared_input.has_value()) {
        (void)lubancode::agent::DefaultUserImageStore().ConsumeSubmission(user_input);
        TermErr() << theme.error << tr("error.prefix") << ImageInputErrorText(prepared_input.error())
                  << theme.reset << "\n";
        return RunTurnResult{1};
    }
    // 能力前置拦截(MiniCPM5 真机巡检单 P2):目录声明纯文本的模型,图片
    // 附件在发送前拦住——服务端要等到回 500 才说"不是多模态模型",那已经
    // 晚了。目录没声明 = 未知,允许试探,错误分型那条路照旧兜底。/image
    // 与 @路径的附件都走这道闸;整轮不发,也不算半截错误轮。
    if (!prepared_input->attachments.empty() && ctx.model_catalog != nullptr && !ctx.model_id.empty()) {
        const auto* entry = ctx.model_catalog->FindByProviderAndSlug(ctx.active_provider, ctx.model_id);
        if (lubancode::config::ClassifyImageInputSupport(entry) ==
            lubancode::config::ImageInputSupport::TextOnly) {
            (void)lubancode::agent::DefaultUserImageStore().ConsumeSubmission(user_input);
            TermErr() << theme.error << tr("error.prefix") << "模型 " << ctx.model_id
                      << " 在目录里声明为纯文本,不吃图片输入,本轮未发送。"
                         "要改声明,编辑 ~/.lubancode/models.json 里该条目的 capabilities.image。"
                      << theme.reset << "\n";
            return RunTurnResult{1};
        }
    }
    for (std::size_t idx = 0; idx < prepared_input->attachments.size(); ++idx) {
        const auto& image = prepared_input->attachments[idx];
        if (!silent) {
            const int display_idx = image.index > 0 ? image.index : static_cast<int>(idx + 1);
            TermOut() << theme.stats
                      << trf("image.attached_indexed", display_idx, image.filename, image.width,
                             image.height)
                      << theme.reset << "\n";
        }
    }

    // canonical turn id(收口审计单 P0:Hook 的 turn_id 另造一本账):每轮只
    // mint 一枚,且必须在 UserPromptSubmit 之前定下——宿主(trace 口径)发
    // 过号的用那枚,没发的(one-shot/单测)从进程发号局现发,同一身份分配
    // 口。此后本轮所有账——hooks 上下文、事件流(TurnEventAdapter)、trace
    // hub、轨迹桥、视图账——只认这一枚,按 turn_id 联表不再裂账。
    // prompt Hook 阻断的轮:号已预留(payload 里看得见),但事件流不 Start
    //(不发 TurnStarted)、模型零请求,以 blocked 收口——不为抢 ID 先发一个
    // 永不收尾的 TurnStarted;预留号不回滚,下一轮开张前必换新。
    const std::string canonical_turn_id =
        turn_id_for_trace.empty() ? lubancode::runtime::ProcessIdAuthority().NextTurnId() : turn_id_for_trace;
    // P3(审批的 turn 绑定):canonical 号写回 ctx——BuildTurnWiring(稍后调)
    // 里提交审批通道时按它绑定;回合收口的 DenyPendingForTurn 也按它收口。
    // 宿主发过号时这是原值回写,零变化;现发的那枚由此对齐"本轮所有账只
    // 认这一枚"的口径。
    ctx.turn_id_for_trace = canonical_turn_id;

    // hooks 上下文:先换号,再发 UserPromptSubmit(session/cwd 等会话字段保持
    // 会话层设好的值),确认档可能被 Shift+Tab 切过,按当前值报。turn_id 只
    // 用 canonical 号——HookDispatcher::NextHookRunId 只许生成 hook_run_id
    //(每次发射一枚),不得再给 turn_id 代班。
    if (hook_dispatcher != nullptr && !hook_dispatcher->Empty()) {
        lubancode::hooks::HookContext turn_context = hook_dispatcher->context();
        turn_context.turn_id = canonical_turn_id;
        turn_context.permission_mode = lubancode::app::HookPermissionModeText();
        hook_dispatcher->UpdateContext(std::move(turn_context));
    }

    // LuaHook 单 P0-B:PreUser 中间件(§4.47 接纳顺序的首段)。经 SetMiddleware
    // 接线缝走 P0-A 执行核;没挂核/零注册 = dispatched=false,一个字节不动。
    // 阻断与老 UserPromptSubmit 同款收口(本轮不接纳,不算错误);改写被采
    // 用时按工作版本重解析输入(@引用/附件随新文本重走 PrepareImageInput)。
    // 三入口(CLI/one-shot/app-server)共用 runtime::RunPreUserMiddleware,
    // 这里只是终端路的接线。
    //
    // P0-B 遗留①(P1-C 补,一行通电):会话 v3 主写者挂进中间件事件账
    //(V3MiddlewareEventSink)与 hook 工具桥的子执行账。每轮重绑——
    // clear/resume 换场后写者指针会变;幂等(同写者不换 sink)。v2 场/
    // 未开卷传 null 解绑。
    lubancode::runtime::BindMiddlewareSessionWriter(
        hook_dispatcher, &lubancode::runtime::DefaultHookServiceCenter(),
        ctx.trajectory_ledger != nullptr ? ctx.trajectory_ledger->v3_main_writer() : nullptr);
    lubancode::runtime::MiddlewareHookContext middleware_context;
    middleware_context.turn_id = canonical_turn_id;
    middleware_context.origin = "human";
    middleware_context.purpose = "interactive";
    middleware_context.delivery_mode = "direct";
    std::string effective_user_input = user_input;
    const lubancode::runtime::PreUserGate pre_user = lubancode::runtime::RunPreUserMiddleware(
        hook_dispatcher, user_input, middleware_context);
    if (pre_user.blocked) {
        (void)lubancode::agent::DefaultUserImageStore().ConsumeSubmission(user_input);
        TermErr() << theme.error << tr("error.prefix") << "PreUser 钩子阻断本轮: " << pre_user.block_reason
                  << theme.reset << "\n";
        return RunTurnResult{0};
    }
    (void)lubancode::agent::DefaultUserImageStore().ConsumeSubmission(user_input);
    if (pre_user.dispatched && pre_user.rewritten) {
        effective_user_input = pre_user.prompt;
        auto reparsed =
            lubancode::cli::PrepareImageInput(effective_user_input, /*consume_binding=*/true);
        if (!reparsed.has_value()) {
            TermErr() << theme.error << tr("error.prefix")
                      << ImageInputErrorText(reparsed.error()) << theme.reset << "\n";
            return RunTurnResult{1};
        }
        prepared_input = std::move(reparsed);
    }

    // UserPromptSubmit:用户 prompt 送模型前。可阻断(continue=false/exit 2,
    // 这一轮不发模型、不算错误),可追加 developer context(原 prompt 不动,
    // 注入文本带来源标识单独成块,不串成一坨)。此刻 hooks 上下文已带着本轮
    // canonical 号,prompt Hook 的 stdin payload 与后续工具/Stop 钩子挂同一轮。
    // 老路保留给未迁移挂点;PreUser 中间件(新核)已在上面跑过,两池互不重放。
    // 注意:后台子代理完成通知必须在全部前置可阻断钩子(PreUser/UserPromptSubmit/
    // PostUser/PreTurn)放行之后才 Drain——否则钩子一拦早退,delivered 已被翻真,
    // 子代理结论会随栈变量无声遗失。
    const lubancode::runtime::PromptGate gate = lubancode::runtime::ApplyUserPromptSubmit(
        hook_dispatcher, effective_user_input, std::string(), prepared_input->message);
    if (gate.blocked) {
        TermErr() << theme.error << tr("error.prefix") << "UserPromptSubmit 钩子阻断本轮: " << gate.block_reason
                  << theme.reset << "\n";
        return RunTurnResult{0};
    }
    for (const std::string& hook_ctx : gate.additional_context) {
        prepared_input->message.content.push_back(lubancode::api::TextBlock{hook_ctx});
    }
    // PreUser 已采用的附加上下文(带来源前缀,单独成块;§4.47 追加隐藏
    // 上下文不回写原 user)。
    for (const std::string& hook_ctx : pre_user.additional_context) {
        prepared_input->message.content.push_back(
            lubancode::api::TextBlock{"[PreUser 钩子附加上下文,非用户手敲]\n" + hook_ctx});
    }

    // LuaHook 单 P0-B:PostUser(user 消息与接纳关系落稳后、模型请求准备前,
    // §4.47)。追加带来源的隐藏上下文;required 失败阻断本轮(原 user 保留)。
    const lubancode::runtime::PostUserAppend post_user = lubancode::runtime::RunPostUserMiddleware(
        hook_dispatcher, effective_user_input, middleware_context);
    if (post_user.blocked) {
        TermErr() << theme.error << tr("error.prefix") << "PostUser 钩子阻断本轮: " << post_user.block_reason
                  << theme.reset << "\n";
        return RunTurnResult{0};
    }
    for (const std::string& hook_ctx : post_user.context_appends) {
        prepared_input->message.content.push_back(
            lubancode::api::TextBlock{"[PostUser 钩子附加上下文,非用户手敲]\n" + hook_ctx});
    }

    // 四层生命周期单 P2:PreTurn——用户输入被接受(UserPromptSubmit 之后)、
    // 首个 Step 构建之前(§2.1)。可否决本 Turn(不发模型,不算错误,号已
    // 预留不回滚);additional_context 与 UserPromptSubmit 的口子同款拼进
    // 消息。改输入的决策权仍归 UserPromptSubmit(P0 落差清单记录在案)。
    if (hook_dispatcher != nullptr && !hook_dispatcher->Empty() &&
        hook_dispatcher->HasHandlersFor(lubancode::hooks::HookEvent::PreTurn)) {
        const lubancode::runtime::PromptGate pre_turn = lubancode::runtime::EmitPreTurn(
            hook_dispatcher, canonical_turn_id, effective_user_input);
        if (pre_turn.blocked) {
            TermErr() << theme.error << tr("error.prefix")
                      << "PreTurn 钩子否决本轮: " << pre_turn.block_reason << theme.reset << "\n";
            return RunTurnResult{0};
        }
        for (const std::string& hook_ctx : pre_turn.additional_context) {
            prepared_input->message.content.push_back(lubancode::api::TextBlock{hook_ctx});
        }
    }

    // 前置准入钩子已全部放行:本轮铁定开跑,此刻安全消费待投递的后台子代理结果。
    if (completion_agent != nullptr && completion_agent->HasUndeliveredCompletions()) {
        if (ctx.before_drain_completions) {
            ctx.before_drain_completions(/*mid_turn=*/false);
        }
        const std::string background_results = completion_agent->DrainCompletionNotices();
        if (!background_results.empty()) {
            prepared_input->message.content.push_back(
                lubancode::api::TextBlock{lubancode::runtime::FormatBackgroundCompletionNotice(background_results)});
        }
    }

    // 安全点(轮起):后台子代理投递的 hooks 记录在这里归并落账。P3 起交
    // 显式全局通知区——这类无法归属页面的系统侧提醒不落当前正文(单子
    // §六);非交互(管道/重定向)保持旧输出合同:可见档 stdout、否则
    // stderr,一字不差。
    for (const std::string& notice : lubancode::app::AdoptBackgroundHookRecordNotices()) {
        if (!lubancode::cli::ReportDiagnosticLine("[hooks] " + notice)) {
            if (!silent && (view_registry == nullptr || view_registry->MainVisibleForChrome())) {
                TermOut() << theme.stats << "[hooks] " << notice << theme.reset << "\n";
            } else {
                TermErr() << "[hooks] " << notice << "\n";
            }
        }
    }

    // (UserPromptSubmit 与背景回流声明已在上面 runtime::ApplyUserPromptSubmit
    // 一口收账,这里不再另发一遍。)

    lubancode::runtime::TurnUsageStats usage_stats;
    // 视图账(终端回合视觉收束单第 3 步:正文入账):TurnCollector 与
    // ToolDisplay 并行记账——屏上逐字不变(现有 painter 一根毛不动),
    // collector 攒 TurnView 给 Ctrl+L/resume 重放与将来的 TerminalTurnRenderer
    // 整轮重画。slash/本地校验失败的轮到不了这里,不造假账。turn id 认
    // canonical 那一枚(不再另 mint 一枚对不上账的)。
    lubancode::runtime::IdAuthority& view_ids = lubancode::runtime::ProcessIdAuthority();
    lubancode::runtime::TurnCollector view_collector(view_ids, canonical_turn_id);
    view_collector.StartTurn(
        user_input, std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
    // 轮级核(P3):cancel 旗挪进 runtime::TurnRuntime——监听线程写
    // (request_interrupt)、Run 线程读(interrupted),acquire/release 语义
    // 原文照搬。ToolDisplay/TerminalTurnSink/loop.Run 收它的地址,行为与
    // 从前那只裸 atomic<bool> 一字不差。
    lubancode::runtime::TurnRuntime turn_core(BuildTurnRuntimeOptions(auto_confirm, always_allowed_tools,
                                                                       allow_commands, deny_commands,
                                                                       hook_dispatcher));
    std::atomic<bool>& cancel_flag = turn_core.cancel;
    ToolDisplay display(transcript, theme, is_console, todo_state, &cancel_flag, transcript_expanded, silent);
    // markdown:正文两段式渲染的记账员。渲染只活在真控制台 + 彩色主题——
    // 管道/重定向(is_console 为假)和 plain 主题(theme.reset 空)全部
    // enabled=false,正文原样输出,一个字节不动。silent 档正文不上屏,
    // 只攒进台账(见 StreamBodyTracker 注释)。
    StreamBodyTracker body_tracker(theme, is_console && !theme.reset.empty(), silent);
    // (hooks 上下文已在 ApplyUserPromptSubmit 之前换好 canonical 号,见上。)
    // 事件流(骨架拆解批二余款:唯一出水口)。宿主给的(ctx.turn_events,
    // SessionRuntime 造,落点已挂会话事件链)旁边补挂终端画屏的 sink;没给
    //(单发/单测)就地起一只本地适配器,同一套接线。Start 的 turn_id 用
    // canonical 那枚(宿主给过就是 trace 口径同一枚,没给也是本轮开头 mint
    // 的那枚——Hook/事件/trace/轨迹四本账一号);收口在 finish_turn_chrome
    // 三条路共用的漏斗里 Finish。Stop 钩子续跑的那轮 Run 并进同一 turn 的账
    //(终端 footer 也只有一枚,口径一致)。终端渲染逐字节照旧——改的是水
    // 的来路,不是画的样子。
    lubancode::runtime::TurnEventAdapter local_turn_events("oneshot", lubancode::runtime::ProcessIdAuthority());
    lubancode::runtime::TurnEventAdapter& turn_event_stream =
        turn_events != nullptr ? *turn_events : local_turn_events;
    // P0-2 轨迹接线(flag 开的会话):一轮一只边界桥绑 main recorder,
    // 先于 BuildTurnWiring 造好(hooks.trajectory_spawn 要用它挂父子边)。
    std::unique_ptr<lubancode::runtime::TrajectoryTurnBridge> turn_trajectory;
    if (ctx.trajectory_ledger != nullptr) {
        lubancode::runtime::TrajectoryTurnBridge::Identity identity{ctx.trajectory_provider,
                                                                    ctx.trajectory_wire, "terminal"};
        turn_trajectory = ctx.trajectory_ledger->NewTurnBridge(std::move(identity));
    }
    TerminalTurnSink::Ingredients sink_ingredients;
    sink_ingredients.display = &display;
    sink_ingredients.body_tracker = &body_tracker;
    sink_ingredients.view_collector = &view_collector;
    sink_ingredients.usage_stats = &usage_stats;
    sink_ingredients.context_tracker = &context_tracker;
    sink_ingredients.recorder = recorder;
    sink_ingredients.trace_projection_installed = turn_trace_hub != nullptr;
    sink_ingredients.cancel_flag = &cancel_flag;
    sink_ingredients.view_registry = view_registry;
    sink_ingredients.ui_dispatcher = ui_dispatcher;
    TerminalTurnSink terminal_sink(std::move(sink_ingredients));
    // 按代理状态投影单 P1/P2:本轮的视图账在登记簿挂号(collector + 统一
    // 提交锁)。 RAII 收口——函数任何一路返回都摘号,登记簿绝不留悬垂指针。
    // 挂号后:收账经 ApplyToMainTurn 进锁,换页/重铺事务拿提交锁与在飞的
    // 绘制互斥,切回 main 重铺从 ledge 接水位。
    struct MainTurnRegistration {
        AgentViewRegistry* registry;
        ~MainTurnRegistration() {
            if (registry != nullptr) {
                registry->DetachMainTurn();
            }
        }
    } main_turn_registration{view_registry};
    if (view_registry != nullptr) {
        view_registry->BeginMainTurn(&view_collector, &terminal_sink.CommitMutex());
        // 查看页对账:空闲路 Esc 复位不经换页钩子,登记簿可能还停在旧页
        // ——起跑前按面板状态机现值同步,main 页不被误闸。
        view_registry->SyncViewed(lubancode::cli::CurrentAgentViewedTaskId());
    }
    // 收口 chrome 的页可见性(P1):静默档之外,还要看"此刻看的是不是
    // main"。查看子代理页时收口分界线/统计行/footer 不往别人的页上写;
    // 内容都在视图账与台账里,切回重铺看得见。每处现查——流式中途随时
    // 可能换页。
    const auto main_chrome_visible = [&]() -> bool {
        return !silent && (view_registry == nullptr || view_registry->MainVisibleForChrome());
    };
    turn_event_stream.AttachAlongside(
        [&terminal_sink](const lubancode::runtime::ServerEvent& event) { terminal_sink.Emit(event); });
    turn_event_stream.Start(canonical_turn_id);
    lubancode::agent::TurnWiring wiring;
    lubancode::runtime::ScopedTurnBindings turn_bindings(loop);
    wiring = BuildTurnWiring(ctx, display, usage_stats, cancel_flag, turn_event_stream, turn_trajectory.get());
    // 四层生命周期单 P1:本轮 canonical Turn 号钉进 wiring——本 Run 与
    // harness 拷贝续跑的每只 Run 都带同一枚,StepUsageRecord.turn_id 跨
    // Run 不裂。Stop 续跑环(TurnHarness)拷的就是这份 wiring,不用另钉。
    wiring.turn_id = canonical_turn_id;
    // 异步工具 P2:会话级异步运行时接线(终端宿主)。每轮把当前轮桥钉进
    // 运行时(证据/声明册/回合号查询走它),批次闸门与投递规划进 wiring;
    // 模型身份随轮刷新(能力快照 basis)。没装(旧装配/没开会话)= 全
    // inline,行为一字不差。
    lubancode::runtime::ScopedTurnBindings::Bindings bindings;
    bindings.hub = turn_trace_hub;
    if (turn_trajectory != nullptr) bindings.trajectory = turn_trajectory.get();
    bindings.thread_id = thread_id_for_trace;
    bindings.turn_id = canonical_turn_id;
    if (ctx.async_tool_runtime != nullptr && turn_trajectory != nullptr) {
        bindings.async_runtime = ctx.async_tool_runtime;
        ctx.async_tool_runtime->NoteModelIdentity(ctx.trajectory_provider, ctx.model_id);
    }
    if (turn_trace_hub != nullptr && recorder != nullptr) {
        bindings.projection = [recorder](const lubancode::agent::ToolTraceEvent& event) {
            if (event.kind == lubancode::agent::ToolTraceEventKind::Scheduled) {
                recorder->RecordToolCall(event.tool_name, nlohmann::json::object(), event.execution_id,
                                         event.tool_use_id);
            } else if (event.kind == lubancode::agent::ToolTraceEventKind::ExecutionFinished) {
                recorder->RecordToolResult(event.tool_name,
                                           event.outcome != lubancode::agent::ToolOutcome::Succeeded,
                                           event.fallback_message, lubancode::agent::ToString(event.outcome),
                                           event.error_code, event.execution_id);
            }
        };
    }
    // No recorder leaves any pre-existing session projection intact. Bind owns
    // the temporary override and all core borrows for the whole canonical turn.
    turn_bindings.Bind(wiring, std::move(bindings));
    if (turn_trace_hub != nullptr) {
        // 补偿关系边(单子第四期):undo_file_edit execute 后报"这枚补偿
        // 谁",finished 栅栏随账落 compensates。
        wiring.on_tool_compensates = [&registry](const std::string& /*execution_id*/,
                                                const std::string& tool_name) -> std::string {
            if (tool_name != "undo_file_edit") {
                return std::string();
            }
            const auto* tool = registry.Find(tool_name);
            if (tool == nullptr) {
                return std::string();
            }
            const auto* undo_tool = dynamic_cast<const lubancode::tools::UndoFileEditTool*>(tool);
            return undo_tool != nullptr ? undo_tool->last_compensates() : std::string();
        };
    }

    // 逐枚追踪单:hub 装进 callbacks(canonical 事件出口 + 消息落盘次序
    // 关口);recorder 挂成投影,只吃 execution_id/outcome/摘要。


    // markdown × M10:监听线程随时可能在流式正文当中插打 [已排队]/[已打断]
    // 整行——这几行不在 body_tracker 的行数账里,不通气的话收束重画会把
    // 排队回显擦掉、贴着缓冲区底时锚点还会错行。钩子在监听线程持
    // StdoutWriteMutex 时被调(跟 OnDelta 同一把锁),Stop()(join 完)之后
    // 立刻摘掉,绝不活过 body_tracker。
    lubancode::cli::SetStreamScreenPrintHook([&body_tracker] { body_tracker.InvalidateBlockAnchor(); });
    lubancode::cli::SetStreamScreenScrollHook([&display, &body_tracker](int rows) {
        display.OnScreenScrolledLocked(rows);
        body_tracker.OnScreenScrolledLocked(rows);
    });
    // 换页缓存作废钩子(P2:切页事务在统一提交锁内调)——旧页的画笔
    // 锚点账(ToolDisplay 原地改写)与正文块锚点整份作废,跨页坐标不
    // 复用;切回时重铺按登记簿快照另起。与 print hook 同款线程纪律:
    // 调用方持 StdoutWriteMutex,这里不再拿。
    lubancode::cli::SetViewSwitchInvalidateHook([&display, &body_tracker] {
        display.painter.ForgetAnchorsLocked();
        body_tracker.InvalidateBlockAnchor();
    });

    // 用户这一行已经提交、真要开始等模型作答了——分界线打在这儿,紧跟在
    // 提示符那一行之后、模型正文开始打字机输出之前。
    // 用户输入背景块(终端用户输入背景块单):真控制台的 user surface 已由
    // composer 收框那一笔落下(CollapseBoxOnSubmit 直接铺 FormatUserPromptBlock,
    // 与 resume/Ctrl+L 同源——同一笔 transaction 退 editing chrome、落背景,
    // 不先收成裸文本再回头涂),这里只按间距表垫一口块后气口(UserPrompt ->
    // 任意 = 1),信息收尾不贴脸。管道/重定向没有 composer 收框,保持稳定
    // 纯文本,不补这一口。
    PrintDivider(theme, is_console && main_chrome_visible());
    if (is_console && main_chrome_visible() && !user_input.empty()) {
        std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
        for (int g = 0;
             g < lubancode::cli::GapBetween(lubancode::cli::BlockRole::UserPrompt,
                                            lubancode::cli::BlockRole::Thinking);
             ++g) {
            TermOut() << "\n";
        }
        TermOut().flush();
    }

    // turn 墙钟(终端回合视觉收束单):起点是"用户输入过了本地校验、正式
    // 交给 turn runtime"那一刻(本函数顶上的 prepared/gate 都已过,这里就
    // 是起跑线);终点在 footer 落笔前。steady_clock,不受系统改钟影响;
    // 墙上时间只作日志字段。
    const std::chrono::steady_clock::time_point turn_wall_start = std::chrono::steady_clock::now();
    const bool stream_footer_enabled =
        is_console && lubancode::platform::SupportsScreenRepaint() && !silent;
    // 条 6(画面隔网):能力探测失败不再悄悄藏掉输入框——真控制台但原地
    // 重画探不到时明报一行降级,键入照收(TurnInputListener 不依赖 footer,
    // 排队/打断全在),别让用户以为程序哑了。
    if (is_console && main_chrome_visible() && !stream_footer_enabled) {
        std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
        TermOut() << theme.stats << lubancode::cli::tr("footer.repaint_unsupported") << theme.reset
                  << "\n";
        TermOut().flush();
    }

    // 先立 footer 的状态与画布,再点亮 turn 活动条。旧次序倒着调:
    // BeginTurnActivity 看见 footer 尚未启用便直接返回,随后 BeginStreamFooter
    // 又清空活动态,首个网络字节到来前便只剩一片空白。
    lubancode::cli::BeginStreamFooter(theme, stream_footer_enabled);

    // turn 级 Working 活动条:认整个 turn,不认单次模型请求(单子第六节)。
    // 正文流、工具批次、下一次模型请求、重试都不熄、不归零;EndTurnActivity
    // 在收口时熄,同一只钟交给 Worked footer。
    if (stream_footer_enabled) {
        lubancode::cli::BeginTurnActivity(
            lubancode::cli::tr("spinner.thinking"),
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
    }
    std::atomic<int> turn_retry_count{0};
    wiring.on_request_attempt = [&turn_retry_count, silent](const lubancode::api::ModelRequestAttempt& attempt,
                                                            lubancode::api::RequestAttemptPhase phase) {
        const bool activity_active = lubancode::cli::TurnActivityActive();
        if (phase == lubancode::api::RequestAttemptPhase::Retrying) {
            turn_retry_count.fetch_add(1, std::memory_order_relaxed);
            if (!activity_active && !silent) {
                const long long backoff_secs = (attempt.backoff_ms.count() + 999) / 1000;
                const std::string code = attempt.error_code.empty() ? std::string("unknown") : attempt.error_code;
                std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
                TermErr() << lubancode::cli::trf("spinner.retry_stderr", attempt.attempt,
                                                 lubancode::api::kMaxRequestRetries, code, backoff_secs)
                          << "\n";
                TermErr().flush();
            }
        }
        if (activity_active) {
            const std::string label = FormatRequestRetryActivityLabel(attempt, phase);
            lubancode::cli::PostUiCommand([label] { lubancode::cli::SetTurnActivityLabel(label); });
        }
    };

    // 0.21.x 流式脚注:流式期间在正文下方常驻一行"⎋ 打断 · 键入并回车 排队
    // 下一条",让用户看见能 ESC 打断、能键入排队(回归前屏上啥都没有)。只在
    // 能可靠定位光标的真终端才开。Windows 走控制台 API；POSIX 启动时
    // 用 DSR 真探，查询与监听共用输入锁，不再互吞 CPR/按键。静默档不起
    // footer：屏幕此刻归用户正看的查看帧，main 的回流轮一个字节不铺。
    // 子代理状态的心跳:旧 AgentStatusBoard/AgentStatusPainter 那套 400ms
    // ticker 已删,前台/后台子代理状态全在 AgentTool 统一台账里、由 footer
    // 的代理面板画。长工具调用期间没有正文增量、没有按键,footer 不会自己
    // 醒——这里起一只轻量心跳线程,200ms 一拍调 RedrawStreamFooterLocked
    // (内部自己看挂起/事务计数,菜单占屏时零输出),Running 的耗时与灯才
    // 会走。只活 loop.Run() 这一段,Run() 一返回就停。
    // 回合视觉收束:心跳同管 turn 活动条——秒数从 turn_wall_start 现算
    // (一秒一跳),走字扫光沿 "Working" 七个字母缓扫(帧率 200ms 一拍,
    // 字符数与显示宽恒不变,不拿 -\|/ 换字符引起抖动)。
    lubancode::cli::StreamFooterHeartbeat footer_heartbeat(
        stream_footer_enabled, turn_wall_start, &cancel_flag);

    // 监听线程:流式期间的面板按键、排队/打断都在它手里(键位优先级见
    // TurnInputListener::ThreadMain)。
    lubancode::cli::TurnInputListener listener(
        cancel_flag, theme, transcript_expanded,
        [&display](bool expanded) { return display.FormatSnapshotForToggleLocked(expanded); });

    // 回合级异常兜底(宽窄转换异常单):流式/工具链路里任何 std::exception
    // ——历史病灶是 path 窄转换的 system_error(1113),文案正是"No mapping
    // for the Unicode character..."——不再穿透顶层把整场会话掀了。转成本
    // 回合的失败收口:走下面共用的错误路径(listener 停、footer 收、错误
    // 上屏),交回 status=1;外层会话继续跑,prompt 回得来,已入 history
    // 的部分(用户消息)照常落盘。异常类型一并打出来,真机再出事有姓有名。
    // 循环本体走 TurnHarness(批三:与子代理同一份;主回合没有续投源,
    // 单轮即收,Stop 续跑环在终端 chrome 收妥后再跑)。
    std::expected<lubancode::agent::RunOutcome, std::string> result;
    lubancode::agent::DriveReport drive;
    // P0-2 轨迹:轮开张(turn.started + input.received 先于首请求,§6.2
    // 约束 3)。durable 输入用 prepared 后的消息(图片已解成附件账)。
    if (turn_trajectory != nullptr) {
        turn_trajectory->BeginTurn(canonical_turn_id, ctx.trajectory_trigger);
        turn_trajectory->RecordInput(prepared_input->message);
    }
    // 会话标题精炼·发车即起飞(标题触发提前单):主回合号此刻已铸
    //(BeginTurn),首问的标题精炼在主模型请求发出之前起飞——v3 场旁路
    // 桥归首问主回合号,与主 turn 并行不撞账;宿主回调里自按 v3 判定,
    // v2 场按兵不动(一 stream 一 open turn,回合内起飞必撞,照旧走收口
    // 后的老发货点)。非首问:宿主侧 pending 空,零开销即回。回调为空
    //(单发/单测)= 一字不变。
    if (ctx.after_turn_bridge_open) {
        ctx.after_turn_bridge_open();
    }
    // 墙钟看门狗(one-shot 墙钟预算单):死线前 10 秒仍在跑(多半是一次
    // 长请求在飞),置停止旗把流掐断——loop 按打断收场,本轮随后按预算
    // 耗尽交账,单发的 Close 与 --output 导出赶在评测侧杀进程前做完。
    // 没预算不起线程。
    std::atomic<bool> wall_deadline_fired{false};
    struct WallDeadlineWatchdog {
        std::mutex mutex;
        std::condition_variable wake;
        bool stop = false;
        std::optional<std::thread> worker;
        void Stop() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                stop = true;
            }
            wake.notify_all();
            if (worker.has_value() && worker->joinable()) {
                worker->join();
            }
            worker.reset();
        }
        ~WallDeadlineWatchdog() { Stop(); }
    } wall_watchdog;
    if (ctx.wall_budget != nullptr) {
        const auto fire_at =
            ctx.wall_budget->deadline() - std::chrono::milliseconds(lubancode::agent::kWallBudgetHardCancelReserveMs);
        wall_watchdog.worker.emplace([&wall_watchdog, &wall_deadline_fired, &cancel_flag, fire_at]() {
            std::unique_lock<std::mutex> lock(wall_watchdog.mutex);
            if (!wall_watchdog.wake.wait_until(lock, fire_at, [&wall_watchdog]() { return wall_watchdog.stop; })) {
                wall_deadline_fired.store(true, std::memory_order_release);
                cancel_flag.store(true, std::memory_order_release);
            }
        });
    }
    // 步间后台子代理回流(与子代理 sub_wiring.inbox 对称):主回合在跑期间若后台
    // 子代理完工,在下一个 step_index > 0 的安全请求边界当场 Drain 注入当前轮,
    // 不必苦等本轮结束再开新回合(解决模型调 agent_watch / background_output
    // 等到终态却始终收不到结论、误判重派 foreground 的病根)。通知条目先暂存本
    // 线程向量,待 StopUiPump 后与 transcript 单写者收口一并归档,零并发竞争。
    std::vector<std::vector<std::string>> midturn_completion_notices;
    struct RestoreAgentWiring {
        lubancode::agent::Agent& target;
        lubancode::agent::AgentWiring previous;
        bool active = false;
        ~RestoreAgentWiring() {
            if (active) {
                target.SetWiring(std::move(previous));
            }
        }
    } wiring_restore{loop, loop.wiring(), completion_agent != nullptr};
    if (completion_agent != nullptr) {
        lubancode::agent::AgentWiring turn_agent_wiring = wiring_restore.previous;
        const lubancode::agent::InboxPoll base_inbox = wiring_restore.previous.inbox;
        turn_agent_wiring.inbox = [base_inbox, completion_agent, &cancel_flag, &ctx, is_console, silent, &theme,
                                   &main_chrome_visible,
                                   &midturn_completion_notices]() -> std::optional<lubancode::api::Message> {
            if (base_inbox) {
                if (std::optional<lubancode::api::Message> incoming = base_inbox()) {
                    return incoming;
                }
            }
            // 当前轮已被打断或置"Esc 立即送":绝不把完成结论投进即将中止的请求,
            // 留在台账交给后续回合处理。
            if (cancel_flag.load(std::memory_order_acquire) ||
                lubancode::cli::SessionSteeringQueue().immediate_delivery_requested()) {
                return std::nullopt;
            }
            if (!completion_agent->HasUndeliveredCompletions()) {
                return std::nullopt;
            }
            const bool viewing = lubancode::cli::CurrentAgentViewedTaskId() != 0;
            std::string reflow_ids;
            if (viewing) {
                for (const int id : completion_agent->UndeliveredCompletionTaskIds()) {
                    if (!reflow_ids.empty()) {
                        reflow_ids += " ";
                    }
                    reflow_ids += "#" + std::to_string(id);
                }
            }
            const std::vector<std::string> notice_lines = completion_agent->CompletionNoticeLines();
            if (ctx.before_drain_completions) {
                ctx.before_drain_completions(/*mid_turn=*/true);
            }
            const std::string drained = completion_agent->DrainCompletionNotices();
            if (drained.empty()) {
                return std::nullopt;
            }
            midturn_completion_notices.push_back(notice_lines);
            if (is_console && !silent) {
                if (viewing) {
                    lubancode::cli::ShowPanelToast(trf("agent_panel.reflow_toast", reflow_ids));
                } else if (main_chrome_visible()) {
                    const std::string notice_title = tr("agent_panel.completion_notice");
                    lubancode::cli::RunUiSync([&notice_title, &notice_lines, &theme]() {
                        lubancode::cli::EchoDeliveredSubagentCompletions(notice_title, notice_lines, theme);
                    });
                }
            }
            lubancode::api::Message inject;
            inject.role = lubancode::api::Role::User;
            inject.content.push_back(
                lubancode::api::TextBlock{lubancode::runtime::FormatBackgroundCompletionNotice(drained)});
            return inject;
        };
        loop.SetWiring(std::move(turn_agent_wiring));
    }
    try {
        lubancode::agent::DriveOptions drive_options;
        drive_options.cancel = &cancel_flag;
        // 续投源(one-shot 收工前催验证):空 = 单轮即收(交互会话照旧)。
        drive_options.continuation = ctx.continuation;
        drive = lubancode::agent::DriveTurn(loop, wiring, std::move(prepared_input->message), drive_options);
        if (!drive.ok) {
            result = std::unexpected(drive.error);
        } else {
            // 还原 RunOutcome 视图(下游的打断/步数/length_empty 读的还是
            // 这只;末轮原始 outcome 存在 drive.final_round)。
            lubancode::agent::RunOutcome outcome;
            outcome.cancelled = drive.cancelled;
            outcome.hit_step_limit = drive.hit_step_limit;
            outcome.stop_reason = drive.stop_reason;
            outcome.steps_used = drive.steps_used;
            if (drive.final_round.has_value()) {
                outcome.length_empty_output = drive.final_round->length_empty_output;
                outcome.output_budget = drive.final_round->output_budget;
            }
            result = std::move(outcome);
        }
    } catch (const std::exception& e) {
        result = std::unexpected(trf("error.unexpected", e.what()) + std::string(" [") + typeid(e).name() + "]");
    }

    // Run() 已经返回,不管是不是被打断——先收输入线程，保证它不再碰转录
    // 快照；也保证下一次 ReadLine() 前不再抢控制台输入。心跳线程随后收。
    listener.Stop();
    wall_watchdog.Stop();  // 墙钟看门狗随 Run 段收(没起就是空过)
    // P3(审批的 turn 绑定收口):监听线程的尾账已 DenyAllPending,这里再
    // 按本轮 canonical 号收一次——防御别名路(续跑轮的 wiring 拷贝里还捏
    // 着旧闭包),本轮的悬账随本轮走,future 不悬死工具线程。
    lubancode::cli::SessionApprovalChannel().DenyPendingForTurn(canonical_turn_id);
    lubancode::cli::SetStreamScreenPrintHook(nullptr);  // 线程已 join,摘钩,别让它抓着局部引用过夜
    lubancode::cli::SetViewSwitchInvalidateHook(nullptr);  // 同上:换页作废钩子不活过本轮的 painter
    // 画面隔网先行批:收 UI 泵——停消费线程、把余下的流式事件在本线程排
    // 干。此后(收口 chrome、FinalizeRepaint、Stop 钩子续跑、统计行)的
    // 画面全回到本线程,与老路一字不差;续跑轮迟到的流式事件在停表之后,
    // 泵自动退化成就地画。收口事件(usage/Finish)本就只走就地路,不丢。
    terminal_sink.StopUiPump();
    for (const auto& notes : midturn_completion_notices) {
        transcript.push_back(lubancode::cli::MakeNoticeItem(
            static_cast<int>(transcript.size()) + 1, tr("agent_panel.completion_notice"),
            lubancode::cli::TranscriptStatus::Ok, notes));
    }
    // 收口 chrome 的提交护栏(P1 起,P2 换统一提交锁):StopUiPump 之后
    // 本线程就是唯一的写者,这把锁把"收口 chrome/FinalizeRepaint/统计行"
    // 与"换页事务(登记簿的 WithMainRenderLock)"串起来——收口途中切页,
    // 擦旧帧铺新帧不会插进半句 chrome。递归锁:Stop 钩子续跑环里 wiring
    // 的事件再进就地退化路同线程重入,合法。
    std::unique_lock<std::recursive_mutex> finish_render_hold(terminal_sink.CommitMutex());
    // streaming→idle 的交接是一笔事务,次序钉死不许倒:
    //   1) 收 streaming footer(EndStreamFooter 里的 EraseStreamFooterLocked,
    //      按上一帧的账整框擦净、光标拨回正文续写位);
    //   2) 写最终正文(body_tracker.FinalizeRepaint,markdown 收束重画);
    //   3) 统计行 + 尾分界线(顺序打印,窗口自然跟行);
    //   4) 主循环回到 ReadLine 画 idle composer/代理坞/状态栏,首帧经
    //      EnsureViewportRowsLocked(帧账的"保锚可见"原语)把整帧纳入可视区
    //      ——长缓冲平移视口、贴底滚内容,不许靠改字号/滚轮/Ctrl+End 救场。
    // 本函数只管前三步;第四步在 console_input 的 composer 首帧里,帧账
    // 一处收口(规格《多智能体真机回归_可视区重排与查看态》)。
    // 与开场相反:先让活动条收账,再拆 footer。旧次序先拆 footer,会把
    // turn_working 抹掉,随后 EndTurnActivity 只能误报“没起过”。
    const long long activity_seconds = lubancode::cli::EndTurnActivity();
    lubancode::cli::EndStreamFooter();
    lubancode::cli::SetStreamScreenScrollHook(nullptr);
    if (!silent) {
        // 查看帧跨读取账作废(收口侧,见开场侧同款注释):流式期间切看的帧
        // 记过账,但本轮余下的正文/工具画面还会继续写屏,帧区行号不可信。
        lubancode::cli::InvalidateViewFrameLedger();
    }

    RunTurnResult out;
    // 0.28.x:流式期间排队的消息不在这里搬运了——监听线程直接写会话层
    // SteeringQueue,投递由 InteractiveSession 的会话泵在安全点接手。

    // markdown 两段式的后一段:回合正常收束(没报错、没被 ESC 打断)才把
    // 最后一块正文按渲染版重画;半截话/报错现场保持原样,不赌。
    if (result.has_value() && !result->cancelled && main_chrome_visible()) {
        body_tracker.FinalizeRepaint();
    }

    // 静默档收尾:正文一个字都没上过屏,但一个字也不能丢——整段归档成一条
    // transcript 条目(工具条目与思考块本来就进了台账),回 main 重铺/Ctrl+E
    // 聚焦查看全都能看见。打断/报错的半截话照归,状态如实标。拼条目的活
    // 交公共工厂(cli::MakeAssistantArchiveItem:头两行 120 码点折摘要)。
    if (silent) {
        std::string silent_body = body_tracker.TakeSilentBody();
        if (!silent_body.empty()) {
            transcript.push_back(lubancode::cli::MakeAssistantArchiveItem(
                static_cast<int>(transcript.size()) + 1, std::move(silent_body),
                !result.has_value()
                    ? lubancode::cli::TranscriptStatus::Error
                    : result->cancelled ? lubancode::cli::TranscriptStatus::Interrupted
                                        : lubancode::cli::TranscriptStatus::Ok));
        }
    }

    if (main_chrome_visible()) {
        TermOut() << "\n";
    }

    // turn 收口的共用半段(终端回合视觉收束单):熄活动条、算墙钟、收
    // 视图账。三条路(错误早退/打断/正常)都从这里过——footer 恰一枚,
    // 不再从中途裸退。事件流(批二)也在这收口:tone 三档映射终态,错误
    // 文案随 Failed 带上;没收尾的条目由适配器按 Cancelled 兜底。
    std::string turn_error_text = result.has_value() ? std::string() : result.error();
    const auto finish_turn_chrome = [&](lubancode::cli::TurnFooterTone tone) {
        // P0-2 轨迹:轮收口走同一只漏斗(错误早退/步数满/正常三路都过这)。
        // tone 三档映射 turn.completed/cancelled/failed;Stop 钩子续跑轮在
        // 此之前已并入同一 turn 的账。
        if (turn_trajectory != nullptr) {
            turn_trajectory->EndTurn(tone == lubancode::cli::TurnFooterTone::Worked,
                                     tone == lubancode::cli::TurnFooterTone::Stopped,
                                     tone == lubancode::cli::TurnFooterTone::Failed ? turn_error_text
                                                                                    : std::string());
        }
        // All Stop continuations have finished before this canonical turn
        // closes. Restore bindings at the old detach boundary, before display.
        turn_bindings.Reset();
        turn_event_stream.Finish(tone == lubancode::cli::TurnFooterTone::Worked
                                     ? lubancode::runtime::Outcome::Succeeded
                                 : tone == lubancode::cli::TurnFooterTone::Stopped
                                     ? lubancode::runtime::Outcome::Cancelled
                                     : lubancode::runtime::Outcome::Failed,
                                 tone == lubancode::cli::TurnFooterTone::Failed ? turn_error_text
                                                                               : std::string());
        (void)activity_seconds;  // Working 秒数与 footer 同钟(同一只 steady 钟),
                                 // 单测钉口径;这里不再二次对账,免得双写。
        const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - turn_wall_start)
                                 .count();
        using lubancode::runtime::TurnItemViewState;
        TurnItemViewState view_status = TurnItemViewState::Succeeded;
        switch (tone) {
            case lubancode::cli::TurnFooterTone::Stopped:
                view_status = TurnItemViewState::Interrupted;
                break;
            case lubancode::cli::TurnFooterTone::Failed:
                view_status = TurnItemViewState::Failed;
                break;
            case lubancode::cli::TurnFooterTone::Worked:
                break;
        }
        const int total_retries =
            (std::max)(turn_retry_count.load(std::memory_order_relaxed), usage_stats.retry_count());
        // 收口对账(P1):FinishTurn 与会话存档一笔进登记簿的锁(修订号
        // 随收口 +1),终账钉进 ledge——切回 main 的重铺吃这份终账。
        const auto finish_view = [&] {
            view_collector.FinishTurn(view_status, wall_ms, /*approval_wait=*/0, total_retries);
            if (turn_view_out != nullptr) {
                *turn_view_out = view_collector.view();  // 会话层存档:Crtl+L/resume 重放用
            }
        };
        if (view_registry != nullptr) {
            view_registry->ApplyToMainTurn(finish_view);
            view_registry->EndMainTurn(view_collector.view());
        } else {
            finish_view();
        }
        // 静默档(查看态回流)不落:屏幕此刻归用户正看的查看帧;非静默但
        // 当前页不是 main 同样不落(P1 收口 chrome 按页让路)。
        if (main_chrome_visible()) {
            PrintTurnFooter(theme, is_console, wall_ms, tone, total_retries);
        }
    };

    if (!result.has_value()) {
        // 错误必须让人看见(本地兼容端 Effort 诊断单:xhigh 那次瞬时 exit 1,
        // transport 错误被屏上重画搅得若有若无)。三道保险:拿
        // StdoutWriteMutex 跟 footer/心跳线程错开;两个流都 flush(stderr
        // 无缓冲但 Windows 终端重定向下未必);行前垫换行,别粘在残留帧上。
        {
            std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
            TermErr() << "\n"
                      << theme.error << tr("error.prefix") << result.error() << theme.reset << "\n";
            TermErr().flush();
            TermOut().flush();
        }
        out.status = 1;
        finish_turn_chrome(lubancode::cli::TurnFooterTone::Failed);  // Failed after Xs
        return out;
    }
    if (result->hit_step_limit) {
        // 主循环的步数硬闸(0.30.x 起从"报错"改为"预算耗尽"):loop 把它当
        // RunOutcome 而不是 error 交回来,这里按老口径打一行、记 status,不
        // 影响子代理那边按 budget_exhausted 收账带走部分结果。
        TermErr() << theme.error << tr("error.prefix")
                  << trf("error.step_limit", result->steps_used) << theme.reset << "\n";
        out.status = 1;
        finish_turn_chrome(lubancode::cli::TurnFooterTone::Failed);  // 预算耗尽也是 Failed
        return out;
    }
    if (drive.time_budget_exhausted || wall_deadline_fired.load(std::memory_order_acquire)) {
        // 墙钟预算耗尽(one-shot 墙钟预算单):步顶闸不再发请求,或看门狗
        // 掐断了在飞的那次。与步数闸同一口径——预算耗尽,不是用户中止;
        // 打一行、status=1、Failed 收口,单发随后照常 Close 与导出。
        TermErr() << theme.error << tr("error.prefix") << tr("error.time_budget") << theme.reset << "\n";
        out.status = 1;
        finish_turn_chrome(lubancode::cli::TurnFooterTone::Failed);
        return out;
    }
    out.cancelled = result->cancelled;
    // 输出预算耗尽也是失败收场(footer 词干用 Failed after),单立旗子
    // 免得跟 cancelled 互相盖。
    bool turn_failed = false;

    // 输出预算耗尽且正文为空(reasoning 吃光 max_tokens):明报,不留一片
    // 空白。规格根因四:结构化失败页——实际上限、已续次数、usage 是否
    // 报告、思考检查点、四条去路。usage 拆账顺带摆出来——output 里
    // reasoning 占多少一目了然;provider 没拆账(reasoning 字段缺席)就按
    // "未拆账"说,不猜 0。
    if (result->length_empty_output) {
        const auto reasoning_total = usage_stats.reasoning_tokens();
        TermOut() << theme.error << trf("agent_outcome.output_budget.head", result->output_budget.continuations_used)
                  << theme.reset << "\n";
        if (result->output_budget.limit_tokens > 0) {
            TermOut() << theme.stats << trf("agent_outcome.output_budget.limit", result->output_budget.limit_tokens)
                      << theme.reset << "\n";
        } else {
            TermOut() << theme.stats << tr("agent_outcome.output_budget.limit_unset") << theme.reset << "\n";
        }
        TermOut() << theme.stats
                  << trf("agent_outcome.output_budget.continuations", result->output_budget.continuations_used)
                  << theme.reset << "\n";
        TermOut() << theme.stats
                  << tr(result->output_budget.usage_reported ? "agent_outcome.output_budget.usage_reported"
                                                             : "agent_outcome.output_budget.usage_not_reported")
                  << theme.reset << "\n";
        if (result->output_budget.thinking_bytes > 0) {
            TermOut() << theme.stats
                      << trf("error.length_empty_reasoning_bytes", result->output_budget.thinking_bytes)
                      << theme.reset << "\n";
        }
        TermOut() << theme.stats
                  << (!reasoning_total ? std::string("推理 token 未知（溢出）") : *reasoning_total > 0
                          ? trf("error.length_empty_reasoning", *reasoning_total)
                          : tr("error.length_empty_no_split"))
                  << theme.reset << "\n";
        TermOut() << theme.stats << tr("agent_outcome.output_budget.escapes") << theme.reset << "\n";
        TermOut().flush();
        out.status = 1;  // 一个字都没回,按失败收场——但话说清楚了,不是哑巴 1
        turn_failed = true;  // 收口 tone 用 Failed after,不用 Worked 糊
    }

    // Stop:主回合正常收束(没被打断、没撞预算、没报错)准备停时触发。
    // 钩子 continue=false = "还不能停,再续一轮":续跑理由作为带标识的
    // continuation prompt 入账,不伪装成用户输入;stop_hook_active 防咬尾,
    // 最多续一次。续跑轮没有输入监听(ESC 打断靠外层循环兜底),如实注明。
    // 续跑环本体在 TurnHarness(批三:与子代理的 SubagentStop 环同一份)。
    if (hook_dispatcher != nullptr && !hook_dispatcher->Empty() &&
        hook_dispatcher->HasHandlersFor(lubancode::hooks::HookEvent::Stop) && !result->cancelled) {
        // 末条 assistant 文本冻结在环前(合流前主回合的语义:续跑轮不刷新
        // 它;子代理那边每轮现取——差别写在 harness 的 StopOptions 注释里)。
        const std::string last_assistant_text = [&loop]() {
            for (auto it = loop.history().rbegin(); it != loop.history().rend(); ++it) {
                if (it->role != lubancode::api::Role::Assistant) {
                    continue;
                }
                for (auto block = it->content.rbegin(); block != it->content.rend(); ++block) {
                    if (const auto* text = std::get_if<lubancode::api::TextBlock>(&*block)) {
                        return text->text;
                    }
                }
            }
            return std::string();
        }();
        lubancode::agent::StopOptions stop_options;
        stop_options.cancel = &cancel_flag;  // 监听线程已停,无写入者,与旧
                                             // 主路不传 cancel 等价
        stop_options.label = "[stop 钩子续跑,非用户输入] ";
        stop_options.final_text = [&last_assistant_text]() { return last_assistant_text; };
        stop_options.on_continue_request = [&theme](const std::string& reason) {
            TermOut() << theme.stats << "[stop 钩子] 要求再收口一轮: " << reason << theme.reset << "\n";
        };
        stop_options.emit = [hook_dispatcher](bool stop_hook_active, const std::string& last_text) {
            lubancode::hooks::HookPayload payload;
            payload.event = lubancode::hooks::HookEvent::Stop;
            payload.fields["stop_hook_active"] = stop_hook_active;
            payload.fields["last_assistant_message"] = last_text;
            return hook_dispatcher->Emit(lubancode::hooks::HookEvent::Stop, payload);
        };
        lubancode::agent::RunStopContinuation(loop, wiring, stop_options, drive);
        out.cancelled = out.cancelled || drive.cancelled;
        if (drive.side_effect_indeterminate) {
            // The Stop request really ran. Keep its unknown side effect and
            // fail this turn instead of publishing a successful footer/ledger.
            out.status = 1;
            turn_failed = true;
            turn_error_text = drive.error;
            std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
            TermErr() << "\n" << theme.error << tr("error.prefix") << turn_error_text
                      << theme.reset << "\n";
            TermErr().flush();
            TermOut().flush();
        }
    }

    // 安全点(轮收):后台子代理这轮攒下的 hooks 记录归并落账,报信一行。
    for (const std::string& notice : lubancode::app::AdoptBackgroundHookRecordNotices()) {
        if (main_chrome_visible()) {
            TermOut() << theme.stats << "[hooks] " << notice << theme.reset << "\n";
        } else {
            // 静默档/离屏档都走 stderr:告警不进别人的页,也不许无声无息。
            TermErr() << "[hooks] " << notice << "\n";
        }
    }

    // 未收口提醒(P3-4,已落地):回合正常收口(没被打断、没撞预算)而清单里
    // 仍有 in_progress 项时,宿主给模型递一条提醒——经 InjectIncoming 落双账
    // (末条是 assistant 就另起一条 user;末条是 user 就并进去,三种 wire 都
    // 安全),模型在下一份请求里看得见;会话层的 PersistNewMessages 随后照常
    // 落盘。打断/失败轮不催——那轮本就没收完账,催了也是噪声。
    // 设计注记(清理批):实现就在下头 if 里(BuildUnclosedTodoReminder →
    // InjectIncoming),当初的 TODO 是许愿口,活早已干完——别再当欠账看。
    if (!out.cancelled && !turn_failed && todo_state != nullptr) {
        if (const auto reminder = lubancode::tools::BuildUnclosedTodoReminder(*todo_state);
            reminder.has_value()) {
            lubancode::api::Message notice;
            notice.role = lubancode::api::Role::User;
            notice.content.push_back(lubancode::api::TextBlock{*reminder});
            loop.context().InjectIncoming(std::move(notice));
        }
    }

    // 统计降噪(终端回合视觉收束单第七节):输入/缓存/输出/请求数/context
    // 长行不再每轮全摊——context 与缓存命中常驻底部状态栏(UpdateStatusLine
    // Context 已在 on_usage 局部发布),紧凑态 footer 只写总耗时;详细态
    // (Ctrl+O)才展开这行。管道/重定向(is_console 为假)没有状态栏,长行
    // 照打——稳定纯文本输出是 automation 的契约,不能静默吞。
    const bool stats_verbose = (transcript_expanded != nullptr && transcript_expanded->load()) || !is_console;
    if (usage_stats.request_count() > 0 && main_chrome_visible() && stats_verbose) {
        // 0.17.0:token 数字统一 k 化(cli::FormatTokenCount),超过 10k 的
        // 数字不再铺一长串数位。i18n:整行进表(stats.line),缓存那一节
        // 先拼好塞进 {1}。
        // 口径(前缀缓存守恒单):"输入"= TotalInputTokens(非缓存输入 +
        // 缓存读 + 缓存写)——DeepSeek 49k hit + 1k miss 显示为 50k 输入,
        // 不是 1k,也不是 99k。命中率分母只取输入,不带 output。
        // 缓存节按四态说话(缓存诊断单):not_reported / disabled /
        // enabled_no_hit / hit,同一个 0 不糊——"服务端未启用"只有
        // /doctor cache 从 metrics 读到 enable_prefix_caching=False 才说
        // (结论记在 ContextTracker),否则 0 命中如实带"是否启用未验证"。
        const std::string cache_part = [&]() {
            if (!usage_stats.any_reported()) {
                return tr("stats.usage_not_reported");
            }
            // 缓存口径修(2026-09-03):不再全有或全无——报了几笔按几笔说话。
            // n<m 且有命中时打"命中 X (P%,n/m 笔未报缓存)";全没报缓存明细
            // 才落"未报缓存"。一笔缺席不再把 83% 的命中说成零。
            const std::size_t rep = usage_stats.reported_count();
            const std::size_t crep = usage_stats.cache_reported_count();
            if (crep == 0) {
                return tr("stats.cache_not_reported");
            }
            const auto cached = usage_stats.cache_read_tokens();
            if (!cached) return std::string("缓存命中 未知（溢出）");
            if (*cached > 0) {
                const int hit_percent = usage_stats.cache_hit_percent();
                const std::string pct = hit_percent >= 0 ? std::to_string(hit_percent) : std::string("?");
                if (crep < rep) {
                    return trf("stats.cache_partial", lubancode::cli::FormatTokenCount(usage_stats.cache_read_tokens()),
                               pct, std::to_string(rep - crep), std::to_string(rep));
                }
                return trf("stats.cache", lubancode::cli::FormatTokenCount(usage_stats.cache_read_tokens()), pct);
            }
            const auto server_enabled = context_tracker.server_prefix_caching();
            if (server_enabled.has_value() && !*server_enabled) {
                return tr("stats.cache_disabled");
            }
            return server_enabled.has_value() ? tr("stats.cache_no_hit_enabled")
                                              : tr("stats.cache_no_hit_unverified");
        }();
        TermOut() << theme.stats
                  << trf("stats.line", lubancode::cli::FormatTokenCount(usage_stats.total_input_tokens()),
                         cache_part, lubancode::cli::FormatTokenCount(usage_stats.output_tokens()),
                         usage_stats.request_count(), context_tracker.UsagePercent() >= 0
                             ? std::to_string(context_tracker.UsagePercent()) : std::string("?"))
                  << theme.reset << "\n";
    }
    if (main_chrome_visible() && lubancode::platform::GetEnvVar("LUBANCODE_DEBUG_IMAGES").has_value()) {
        const auto& img_stats = loop.last_image_stats();
        if (img_stats.cached_images > 0 || img_stats.current_attached_images > 0 ||
            img_stats.transmitted_images > 0 || img_stats.omitted_history_images > 0) {
            TermOut() << theme.stats << lubancode::agent::FormatImageDebugStats(img_stats) << theme.reset
                      << "\n";
        }
    }
    // 回合正常结束(不是上面那条 !result.has_value() 的报错早退)——统计行
    // 之后再打一条分界线,跟开头那条首尾呼应,把这一问一答框完整。
    // usage 台账出账(模型分工第一期):整轮的逐步 usage 交给调用方记进
    // 分角色账本(normal 档),compact/抽取那几笔后台采样另走各处的
    // BackgroundCallAccounting,不混进这里。
    if (usage_out != nullptr) {
        *usage_out = usage_stats;
    }
    // turn 尾分界线(终端回合视觉收束单):Worked for X(正常)/ Stopped
    // after X(ESC 打断)/ Failed after X(输出预算耗尽)。tone 由 harness
    // 的收场分型定(批三:与子代理同一份分型;主回合不要文本结论,模型只
    // 回工具或空轮也按 Worked 收——差别写在 TurnEndgame.require_final_text)。
    // 早退路径(报错/步数满)已直接按 Failed 收过,这里的分型只管走到头的。
    lubancode::agent::TurnEndgame endgame;
    endgame.cancelled = drive.cancelled;
    endgame.hit_step_limit = drive.hit_step_limit;
    endgame.error = drive.ok ? std::string() : drive.error;
    endgame.history_empty = loop.history().empty();
    if (drive.final_round.has_value()) {
        endgame.output_budget_exhausted = drive.final_round->output_budget.exhausted;
    }
    endgame.require_final_text = false;
    const lubancode::agent::TurnVerdict verdict = lubancode::agent::ClassifyTurnEnd(endgame);
    finish_turn_chrome(turn_failed                        ? lubancode::cli::TurnFooterTone::Failed
                       : verdict.status == lubancode::agent::TurnVerdict::Status::Stopped
                           ? lubancode::cli::TurnFooterTone::Stopped
                           : lubancode::cli::TurnFooterTone::Worked);
    return out;
}

}  // namespace lubancode::app
