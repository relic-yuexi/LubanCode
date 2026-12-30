// TerminalSessionController(原 InteractiveSession,显示系统剥离单第六步
// 更名):交互会话主循环的终端控制器。原先 main.cpp 的 InteractiveLoop
// 里那一把局部变量与大 lambda,全收成这里的成员与方法;头文件
// (interactive_session.hpp)只露 InteractiveSessionOptions 与
// RunInteractiveSession()。
//
// 寿命规矩写在成员声明旁:拥有者先声明(后析构),借用者后声明(先析
// 构)——AgentLoop 持 backend/registry 引用,必须先死;registry 背后的
// ToolRuntime 后死;peer 工具持 PeerRuntime 引用,PeerRuntime 又要活得比
// loop 久不了(见各成员注释)。回调注册(UI 面板、收件点)与 peer 起停
// 由构造函数开门、析构函数关门,异常退场也走同一条路。
//
// 依赖只认 agent/api/cli/config/memory/mcp/lsp/tools/platform 与 app
// 装配层;不反被任何层 include。

#include "app/interactive_session.hpp"
#include "app/interactive_session_controller.hpp"  // 控制器类声明(私头,会话终章)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <nlohmann/json.hpp>
#include "agent/btw_snapshot.hpp"
#include "agent/compact.hpp"
#include "agent/context_budget.hpp"
#include "agent/loop.hpp"
#include "agent/persistent_stop_gate.hpp"
#include "agent/unattended_guard.hpp"
#include "peers/peer_session.hpp"
#include "agent/prompts.hpp"
#include "skills/workflow_recorder.hpp"
#include "api/backend.hpp"
#include "api/models.hpp"
#include "app/backend_stack.hpp"
#include "app/turn_capabilities.hpp"  // 动工具 P2:条件工具的本轮能力段
#include "app/commands/command_registry.hpp"  // 命令注册制:47 案分派的注册表与路由
#include "app/session_stack.hpp"  // 组合根装配件(会话终章):控制器只收装好的件
// 骨架拆解反弹·问题 2 拆出的旁挂件:usage 折算(标题账/状态面板/通知口
// 经 interactive_session_controller.hpp 引入)。
#include "app/turn_usage_account.hpp"
// 子系统接线器(会话终章):goal/loop/plan/peer/录制各一只(状态+装配+
// 泵+恢复),控制器持句柄调;会话级状态(theme/config/标题活值)
// 留控制器。
#include "app/wirings/goal_session_wiring.hpp"
#include "app/wirings/loop_session_wiring.hpp"
#include "app/wirings/peer_session_wiring.hpp"
#include "app/wirings/plan_session_wiring.hpp"
#include "app/wirings/record_session_wiring.hpp"
#include "app/runtime_profile.hpp"
#include "app/tool_runtime.hpp"
#include "app/agent_panel_presenter.hpp"
#include "app/commands/memory_commands.hpp"
#include "app/commands/model_commands.hpp"
#include "app/commands/trace_commands.hpp"
#include "app/hook_runtime.hpp"
#include "app/turn_runner.hpp"
#include "app/commands/session_commands.hpp"
#include "app/commands/prompt_commands.hpp"
#include "app/commands/settings_commands.hpp"
#include "app/commands/workspace_commands.hpp"
#include "app/commands/background_commands.hpp"  // BuildBackgroundStatusSegment:底栏后台段折数
#include "app/commands/hook_commands.hpp"
#include "app/commands/peer_commands.hpp"
#include "app/commands/doctor_commands.hpp"
#include "app/commands/workflow_commands.hpp"
#include "workflow/host_executors.hpp"
#include "app/version.hpp"
#include "runtime/async_tool_runtime.hpp"  // 异步工具 P2:会话级异步运行时(终端宿主接线)
#include "runtime/command_service.hpp"
#include "runtime/event_sinks.hpp"
#include "runtime/plan_mode.hpp"
#include "runtime/session_runtime.hpp"
#include "runtime/session_service.hpp"  // AppServer 接 v3 第一棒:收口三端同路
#include "runtime/tool_trace_hub.hpp"
// 持久目标单:goal 状态机(coordinator)、GoalContext 注入、终端排版。
#include "app/commands/goal_commands.hpp"
#include "runtime/goal_context.hpp"
#include "runtime/goal_compact.hpp"
#include "runtime/goal_coordinator.hpp"
#include "runtime/goal_evaluator.hpp"
#include "runtime/goal_evidence.hpp"
#include "tools/goal_checkpoint_tool.hpp"
#include "tools/loop_control_tool.hpp"
// loop 单:会话定时循环(scheduler、空闲唤醒多路、终端排版)。
#include "app/commands/loop_commands.hpp"
#include "runtime/idle_wake.hpp"
#include "runtime/loop_scheduler.hpp"
#include "runtime/loop_types.hpp"
#include "runtime/session_work_scheduler.hpp"
#include "hooks/hash.hpp"  // Sha256Hex:PlanDocument 内容锚
#include "cli/agent_panel_host.hpp"
#include "cli/approval_channel.hpp"  // P3:换代/退场把悬着的审批按拒收口
#include "cli/console_input.hpp"
#include "cli/context_tracker.hpp"
#include "cli/diff.hpp"
#include "cli/divider.hpp"
#include "cli/format_utils.hpp"
#include "cli/global_notice.hpp"  // P3:显式全局通知区(换代清板/诊断不落正文)
#include "cli/line_editor.hpp"  // DisplayWidthUtf8:查看帧折行记账
#include "cli/i18n.hpp"
#include "cli/live_transcript.hpp"
#include "runtime/worktree.hpp"
#include "cli/markdown.hpp"
#include "cli/keymap.hpp"
#include "cli/mention_menu.hpp"
#include "cli/record_command.hpp"
#include "cli/slash_commands.hpp"
#include "cli/terminal_port.hpp"
#include "cli/spinner.hpp"
#include "cli/spinner_backend.hpp"
#include "cli/terminal_frame.hpp"
#include "cli/theme.hpp"
#include "cli/turn_renderer.hpp"
#include "cli/todo_render.hpp"
#include "cli/tool_display.hpp"
#include "cli/transcript.hpp"
#include "cli/transcript_controller.hpp"
#include "config/config.hpp"
#include "config/model_catalog.hpp"
#include "config/provider_catalog.hpp"
#include "config/prompt_files.hpp"
#include "config/project_instructions.hpp"
#include "tools/instruction_scope.hpp"  // MarkBaselineSeen/BuildScopeGateCallback(作用域单 P0)
#include "config/skill_store.hpp"
#include "lsp/manager.hpp"
#include "memory/memory_tool.hpp"
#include "memory/project_memory.hpp"
#include "app/memory_extract.hpp"
#include "app/mention_support.hpp"  // @ 提及支件(会话终章)
#include "app/model_router.hpp"
#include "app/session_title.hpp"
#include "mcp/client.hpp"
#include "mcp/mcp_tool.hpp"
#include "tools/agent_tool.hpp"
#include "tools/ask_user.hpp"
#include "tools/background_output.hpp"
#include "tools/background_tasks.hpp"
#include "tools/command_safety.hpp"
#include "tools/edit_file.hpp"
#include "tools/hooks.hpp"
#include "tools/lua_tool.hpp"
#include "tools/path_utils.hpp"
#include "tools/plugin_loader.hpp"
#include "tools/lsp_tool.hpp"
#include "tools/list_sessions_tool.hpp"
#include "tools/read_file.hpp"
#include "tools/registry.hpp"
#include "tools/run_command.hpp"
#include "tools/search.hpp"
#include "tools/send_session_message_tool.hpp"
#include "tools/skill_loader.hpp"
#include "tools/skill_tool.hpp"
#include "tools/todo_tool.hpp"
#include "tools/tool_search.hpp"
#include "tools/web_fetch.hpp"
#include "tools/web_search.hpp"
#include "tools/write_file.hpp"
#include "platform/console.hpp"
#include "platform/terminal_batch.hpp"
#include "platform/paths.hpp"
#include "platform/clipboard.hpp"

namespace lubancode::app {

using lubancode::app::kVersion;
using lubancode::platform::CurrentDirUtf8;
using lubancode::cli::tr;
using lubancode::cli::trf;
// 终端接线收尾单:本文件(会话控制器)的 stdout/stderr 写全走输出端口
// (TermOut/TermErr),散打清零——改道与锁规矩见 cli/terminal_port.hpp。
using lubancode::cli::TermOut;
using lubancode::cli::TermErr;
// 会话层排队消息账本(0.28.x):流式监听线程落队、会话泵投递,共用这一只。
using lubancode::cli::SessionSteeringQueue;

namespace {

}  // namespace














// 建档:首条文本做 slug 的旧建档路已删(P0-6);轨迹账在 SessionRuntime
// ctor 里已开。每轮重进这里全部幂等(hooks 只是重设)。
bool TerminalSessionController::EnsureSessionBegun(const std::string& first_text) {
    (void)first_text;
    // P0-2(Trajectory 升为唯一 Session):会话账在 SessionRuntime ctor 里
    // 已开——session id 与转录路径这一刻就齐,hooks 上下文随账开。
    if (session_runtime_.trajectory() != nullptr) {
        if (lubancode::app::HookRuntime() != nullptr) {
            lubancode::hooks::HookContext hook_context = lubancode::app::HookRuntime()->context();
            hook_context.session_id = session_runtime_.trajectory()->session_id();
            hook_context.transcript_path =
                (session_runtime_.trajectory()->session_dir() / "main.jsonl").generic_string();
            lubancode::app::UpdateHookRuntimeContext(hook_context);
        }
        // 异步工具 P2(终端宿主接线):会话级异步运行时挂进 SessionRuntime
        // ——批次闸门/投递规划/协调器共享会话 v3 写者。生产缺省零策略
        // (tools 白名单空 = 全 inline,权鉴 fail-closed,不派发),行为与
        // 从前一字不差;能力快照照实落 fail-closed 判定。开异步工具须装配
        // 层补白名单+权鉴桥+executor(P3 原生试点)。
        lubancode::runtime::AttachDefaultAsyncToolRuntime(session_runtime_,
                                                          session_runtime_.wire_name());
        return true;
    }
    // P0-6:旧 SessionStore 建档路已删;没有轨迹账本 = 装配层早已让会话
    // 启动失败,这里到不了。
    return false;
}

// ---- 两层会话标题(实测问题 7) ----------------------------------------------
//
// 病:标题要等主回合收尾才同步生成——十分钟的活就十分钟后才见标题;主答
// 出来了还得再等 cheap 6 秒才还提示符;cheap 未单配时还回落 normal,低价
// 值标题打了主模型。触发时机提前单前的老病另有一条:三道起飞门(账房/
// 模型/provider)全静默退,精炼压根没起飞用户也看不见,标题永远停在本地
// 档还以为模型懒。
//
// 修:两层。第一层本地标题,首问建档当场就位,零模型 token;第二层精修,
// v3 场(默认)发车即起飞——首问主回合 BeginTurn 铸号后立即异步发
//(旁路桥的 title_refine 账归首问主回合号,v3 无轮账互斥,与主 turn 并行
// 不撞;HTTP 走独占 detached backend),v2 场(逃生口)照旧收口后的空闲
// 边界发。三道门改亮:起飞拦下打一行诊断。完工由空闲唤醒收货,结果原子
// 替换,失败保留本地标题。

// 第一层:首条真实 query 建档成功当场起本地临时标题(清洗首行、截到合宜
// 长度),落 title 事件——/sessions 立刻有名字,session_title 非空后本场
// 不再动标题。已有人工标题(含待建档的 pending)、本场已试过、建档失败,
// 都直接回——失败时一个后台任务也不起,不留孤儿。
void TerminalSessionController::BeginSessionTitle(const std::string& first_query) {
    // 判定在 SessionTitleAccount(骨架拆解反弹·问题 2 拆出),这里只管
    // 打印与发第二层精炼。
    const auto result = titles_.BeginLocalTitle(first_query);
    switch (result) {
        case lubancode::app::SessionTitleAccount::LocalResult::Set:
            TermOut() << theme.stats << trf("cmd.title.local_set", session_title) << theme.reset << "\n";
            // 精修挂账:v3 场由 KickoffTitleRefinementNow 在首问主回合
            // BeginTurn 铸号后立即取走起飞(发车即起飞);v2 场一 stream
            // 一 open turn,回合内发必撞,留到收口后的空闲边界
            //(StartPendingTitleRefinementAfterTurn)再发。
            pending_title_refinement_query_ = first_query;
            break;
        case lubancode::app::SessionTitleAccount::LocalResult::WriteFailed:
            TermOut() << theme.error << tr("cmd.title.write_failed") << theme.reset << "\n";
            break;
        default:
            // 哑门一改亮(标题触发提前单):账房没开张(v2/v3 主写者都缺)
            // 拦下首问起名——此前静默,本地标题与精炼都不发生,用户无从
            // 知道。打一行说明,只打一次(每轮用户输入都进这里,不挂闸
            // 会打车轮)。人工 pending/已有标题的 NoNeed 照旧安静。
            if (!title_ledger_down_reported_ && session_title.empty() && !titles_.LedgerActive()) {
                TermOut() << theme.stats << tr("cmd.title.refine.no_ledger") << theme.reset << "\n";
                title_ledger_down_reported_ = true;
            }
            break;  // NoNeed/NoUsableText 其余缘由:安静,不打车轮
    }
}

// 第二层:起飞精修(2026-09-01 主人裁决:cheap/lao 未特殊配置时默认
// 走 normal——标题精修照发,不再因"回落 normal"短路。低价值标题不值得
// 打主模型的旧取舍作废)。只喂首问,与 normal 主请求各走各的独占
// client,不抢流式回调,不占主会话 context;v3 场由 Kickoff…Now 在首问
// 主回合铸号后立即调(发车即起飞),v2 场由 StartPending…AfterTurn 在
// 主回合收口后的空闲边界调,完工走空闲唤醒收货。
void TerminalSessionController::StartTitleRefinement(const std::string& first_query) {
    const auto info = model_router->RouteInfo(lubancode::agent::TaskKind::SessionTitle);
    if (info.model.empty()) {
        // 哑门二改亮(标题触发提前单):标题路由没有可用模型——cheap/normal
        // 都没配、会话模型也空。此前静默 return,精炼一直不起飞也没一行
        // 交代。一场只此一行:起飞点每场只到一次。
        TermOut() << theme.stats << tr("cmd.title.refine.no_model") << theme.reset << "\n";
        return;
    }
    // 独占裸 backend(RouteDetached):不与主会话共用 client,也不借同步
    // 路由的缓存 client 并发——标题线程自己持有、自己释放。
    auto detached = model_router->RouteDetached(lubancode::agent::TaskKind::SessionTitle);
    if (detached.backend == nullptr) {
        // 哑门三改亮(标题触发提前单):路由 provider 在配置里找不到条目
        //(配过 cheap 带 provider,后来条目改名/删除——回落表还抓着旧名),
        // detached backend 建不起来。此前同样静默。
        TermOut() << theme.stats << trf("cmd.title.refine.no_provider", detached.route.provider)
                  << theme.reset << "\n";
        return;
    }
    lubancode::app::SessionTitleRefiner::Inputs inputs;
    inputs.backend = std::move(detached.backend);
    inputs.model = std::move(detached.route.model);
    inputs.effort = std::move(detached.route.effort);
    inputs.reasoning = std::move(detached.reasoning);
    inputs.first_query = first_query;
    inputs.generation = titles_.generation();
    // Token 账本单 A1:精炼请求的旁路桥材料(purpose=title_refine)。
    inputs.trajectory = session_runtime_.trajectory();
    inputs.trajectory_wire = wire_str;
    inputs.provider = detached.route.provider;
    if (titles_.refiner().Start(std::move(inputs))) {
        // T11-A:Start 已接本次尝试，包括起飞失败终态；物理发送另看 prepared/sent。
        titles_.NoteTitleGenerationStarted(info.model, detached.route.provider);
    }
}

// resume 换场善后(实测问题 7):翻标题代数、取消在飞的精炼——上一场的
// 迟到结果不许落进新场子的存档。恢复的场子已有标题(存档里最后一条
// title 事件)不重复起;没标题的老档拿首条用户 query 补一枚本地标题,
// 零模型 token,不再为老档发精炼请求。
void TerminalSessionController::BackfillTitleOnResume() {
    // 档里首条用户消息的正文(图片消息拿文件名)——与落盘兜底同一条路。
    std::string first_text;
    for (const auto& message : MainAgent()->History()) {
        if (message.role != lubancode::api::Role::User) {
            continue;
        }
        for (const auto& block : message.content) {
            if (const auto* tb = std::get_if<lubancode::api::TextBlock>(&block)) {
                first_text = tb->text;
                break;
            }
            if (const auto* image = std::get_if<lubancode::api::ImageBlock>(&block)) {
                first_text = image->filename;
                break;
            }
        }
        break;
    }
    // 判定在 SessionTitleAccount(翻代/取消在飞精炼/补名),失败安静退不
    // 打扰人;补上了才报一行。
    if (titles_.BackfillOnResume(first_text) ==
        lubancode::app::SessionTitleAccount::LocalResult::Set) {
        TermOut() << theme.stats << trf("cmd.title.local_set", session_title) << theme.reset << "\n";
    }
}

// 发车即起飞(标题触发提前单):首问主回合 BeginTurn 铸号后、首模型请求
// 发出前的立即发货点(挂 RunTurn 的 after_turn_bridge_open 回调)。只在
// v3 场动身——旁路桥的 title_refine 账归首问主回合号
//(v3_books 的 active_main_turn_id,BeginTurn 起 EndTurn 不清),v3 无
// 轮账互斥,V3Writer 提交全程持锁,与主 turn 的落账在盘上串行,并行起飞
// 不撞;v2 状态机一 stream 一 open turn,回合内起飞桥必哑火
//(state.turn_overlap → prepared 落不住 → 采样停在发送边界),按兵不动,
// 收口后的老发货点照旧。非首问 pending 空,零开销即回。失败亮报即止:
// 一场只试一次,收口点不补发(哑门是配置问题,补发一样失败)。
void TerminalSessionController::KickoffTitleRefinementNow() {
    if (pending_title_refinement_query_.empty()) {
        return;
    }
    lubancode::runtime::TrajectorySessionLedger* ledger = session_runtime_.trajectory();
    if (ledger == nullptr || ledger->v3_main_writer() == nullptr) {
        return;  // v2 场(或没开账):等收口后的老发货点
    }
    const std::string query = std::move(pending_title_refinement_query_);
    pending_title_refinement_query_.clear();
    StartTitleRefinement(query);
}

// 主 turn 收口后的发货点(P0-2 + 通知时序缺陷单;触发时机提前单起降级为
// v2 兜底):挂账的首问现在起飞精修。v3 场已在回合内起飞过,pending 早已
// 空,此处天然 no-op;v2 场(一 stream 一 open turn,回合内发必撞)由此
// 起飞。只在会话空闲边界(主循环顶)调,这只口子不挪。发完不等:收货是
// DrainFinished 的事。
void TerminalSessionController::StartPendingTitleRefinementAfterTurn() {
    if (pending_title_refinement_query_.empty()) {
        return;
    }
    const std::string query = std::move(pending_title_refinement_query_);
    pending_title_refinement_query_.clear();
    StartTitleRefinement(query);
}

// 只读:有完工的精修结果待收。装配层把它挂成 IdleWakeCoordinator 的唤醒
// 源——空闲 composer 的 100ms 拍问一次,翻真就让 ReadLine 以空串让位,
// 主循环当场收货。Ready 只认"备好待收",运行中不醒(见 refiner 注释)。
bool TerminalSessionController::HasFinishedTitleRefinement() {
    return titles_.refiner().Ready();
}

// 收货点(实测问题 7):完工的精修结果记 cheap 账、对代采纳、同步 peer
// 名册。自动标题只属会话元数据,不往正文区插一行迟到通知。非阻塞——
// 没完工直接回,没有任何一步在等标题。
void TerminalSessionController::DrainFinishedTitleRefinement() {
    std::optional<lubancode::app::SessionTitleRefiner::Outcome> outcome =
        titles_.refiner().TakeFinished();
    if (!outcome.has_value()) {
        return;
    }
    // usage 分账:记 cheap 台账;context_tracker 一个字不碰——标题采样不
    // 混主会话 context 占用。迟到被弃也照记:token 是真花了的。
    (void)lubancode::app::RecordTitleRefinementCall(model_router->ledger(), *outcome);
    // 采纳判定(代数对上/档子活着/落盘成功才换)在 SessionTitleAccount。
    const auto adopted = titles_.AdoptRefined(*outcome);
    if (adopted == lubancode::app::SessionTitleAccount::AdoptResult::WriteFailed) {
        std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
        TermOut() << theme.error << tr("cmd.title.write_failed") << theme.reset << "\n";
        return;
    }
    if (adopted != lubancode::app::SessionTitleAccount::AdoptResult::Adopted) {
        // 采样真失败(网络/超时/空回)打一行,死因报明:Outcome.error 原样
        // 带回 RefineSessionTitle 的错误串,配 accounting.duration_ms 的耗时
        // ——三种病各报各的,不再一个死法笼统了事。迟到/取消是正常竞态,
        // 照旧口径。
        if (!outcome->ok) {
            TermOut() << theme.stats
                      << trf("cmd.title.refine.failed", outcome->error,
                             outcome->accounting.duration_ms)
                      << theme.reset << "\n";
        }
        return;  // 失败/迟到/场子没了:本地标题保住,不重试
    }
    {
        // 精炼标题采纳成功:补一行淡色提示(与失败行同口径加锁,不撕裂输入行)。
        std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
        TermOut() << theme.stats << trf("cmd.title.refined", session_title) << theme.reset << "\n";
    }
    // 跨会话名册同步改名(与人工 /title 同一条路)——采纳即改,不等通知。
    peer_wiring_.SetName(session_title);
}

// ---- /btw 旁路无痕顺带一问与 /fork 时间线分叉(会话控制三原语单) -----------

bool TerminalSessionController::DispatchBusyImmediateSlash(const std::string& line) {
    const lubancode::cli::ParsedSlashCommand parsed = lubancode::cli::ParseSlashCommand(line);
    if (parsed.command == lubancode::cli::SlashCommand::Btw) {
        (void)HandleBtwCommand(parsed.args, /*from_busy_listener=*/true);
        return true;
    }
    if (parsed.command == lubancode::cli::SlashCommand::Fork) {
        const lubancode::cli::ParsedForkCommand fork_cmd =
            lubancode::cli::ParseForkCommand(parsed.args);
        if (fork_cmd.valid && fork_cmd.stay) {
            (void)HandleForkCommand(parsed.args, /*from_busy_listener=*/true);
            return true;
        }
    }
    return false;
}

void TerminalSessionController::DrainFinishedBtw(bool /*from_busy_worker*/) {
    std::optional<lubancode::app::BtwRunner::Outcome> outcome = btw_runner_.TakeFinished();
    if (!outcome.has_value()) {
        return;
    }
    const std::uint64_t now_gen = btw_session_generation_.load(std::memory_order_acquire);
    if (model_router != nullptr && outcome->session_generation == now_gen) {
        model_router->ledger().Record(lubancode::agent::ModelRole::Normal, outcome->model,
                                      outcome->usage, outcome->duration_ms,
                                      outcome->usage_reported);
    }
    if (outcome->session_generation != now_gen) {
        return;  // 跨场(/clear /resume /fork)迟到结果不打印
    }
    bool already_printed = false;
    {
        std::lock_guard<std::mutex> lock(btw_print_mutex_);
        if (!outcome->btw_id.empty() && last_busy_printed_btw_id_ == outcome->btw_id) {
            already_printed = true;
            last_busy_printed_btw_id_.clear();
        }
    }
    if (!already_printed) {
        const std::string box = lubancode::app::FormatBtwOutcomeBox(*outcome, theme);
        std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
        TermOut() << box;
        TermOut().flush();
    }
}

CommandFlow TerminalSessionController::HandleBtwCommand(const std::string& args,
                                                        bool from_busy_listener) {
    const auto emit_line = [this, from_busy_listener](const std::string& line, bool is_error) {
        const std::string& color = is_error ? theme.error : theme.stats;
        if (from_busy_listener || turn_in_progress_.load(std::memory_order_acquire)) {
            lubancode::cli::RunUiSync([this, &line, &color]() {
                std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
                lubancode::cli::EraseStreamFooterLocked();
                TermOut() << "\n" << color << line << theme.reset << "\n";
                TermOut().flush();
                lubancode::cli::RunStreamScreenPrintHook();
                lubancode::cli::RedrawStreamFooterLocked();
            });
        } else {
            std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
            TermOut() << color << line << theme.reset << "\n";
            TermOut().flush();
        }
    };

    const lubancode::cli::ParsedBtwCommand parsed = lubancode::cli::ParseBtwCommand(args);
    if (parsed.action == lubancode::cli::BtwCommandAction::Invalid) {
        emit_line(tr("btw.usage"), /*is_error=*/true);
        return CommandFlow::Continue;
    }
    if (parsed.action == lubancode::cli::BtwCommandAction::Cancel) {
        if (btw_runner_.RequestCancel().has_value()) {
            emit_line(tr("btw.cancelled"), /*is_error=*/false);
        } else {
            emit_line(tr("btw.none_running"), /*is_error=*/false);
        }
        return CommandFlow::Continue;
    }

    if (btw_runner_.Busy()) {
        emit_line(tr("btw.busy"), /*is_error=*/true);
        return CommandFlow::Continue;
    }
    if (MainAgent() == nullptr || current_model == nullptr || current_model->empty()) {
        emit_line("[btw] 主会话尚未就绪,无法发起旁路提问。", /*is_error=*/true);
        return CommandFlow::Continue;
    }

    std::string artifact_dir;
    if (session_runtime_.trajectory() != nullptr) {
        artifact_dir =
            (session_runtime_.trajectory()->session_dir() / "artifacts" / "sha256").generic_string();
    }
    const bool turn_busy = from_busy_listener || turn_in_progress_.load(std::memory_order_acquire);
    lubancode::api::Request base_req =
        MainAgent()->SnapshotBypassBaseRequest(artifact_dir, turn_busy);
    lubancode::api::Request wire_req =
        lubancode::agent::BuildBtwRequestFromBase(std::move(base_req), wire_str, parsed.prompt);

    lubancode::app::BtwRunner::Inputs inputs;
    inputs.backend = lubancode::app::BuildBackend(config);
    inputs.wire_request = std::move(wire_req);
    inputs.question = parsed.prompt;
    inputs.model = *current_model;
    inputs.provider = active_provider;
    inputs.trajectory_wire = wire_str;
    inputs.trajectory = session_runtime_.trajectory();
    inputs.timeout_secs = (std::max)(30, config.request_timeout_secs);
    inputs.max_tokens = 2048;
    const std::uint64_t gen = btw_session_generation_.load(std::memory_order_acquire);
    inputs.session_generation = gen;
    inputs.on_finished = [this, gen](const lubancode::app::BtwRunner::Outcome& outcome) {
        // 若主回合正在奔跑,在 UI 同步锁内即时插打旁注框,用户无需等到主轮结束才看到结果;
        // 若主回合已空闲,交给 IdleWake -> 主线程 DrainFinishedBtw 打印与记账。
        if (!turn_in_progress_.load(std::memory_order_acquire) ||
            btw_session_generation_.load(std::memory_order_acquire) != gen) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(btw_print_mutex_);
            last_busy_printed_btw_id_ = outcome.btw_id;
        }
        const std::string box = lubancode::app::FormatBtwOutcomeBox(outcome, theme);
        lubancode::cli::RunUiSync([&box]() {
            std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
            lubancode::cli::EraseStreamFooterLocked();
            TermOut() << "\n" << box;
            TermOut().flush();
            lubancode::cli::RunStreamScreenPrintHook();
            lubancode::cli::RedrawStreamFooterLocked();
        });
    };

    const auto started = btw_runner_.Start(std::move(inputs));
    if (!started.has_value()) {
        emit_line(started.error() == "btw.busy" ? tr("btw.busy") : ("[btw] " + started.error()),
                  /*is_error=*/true);
        return CommandFlow::Continue;
    }
    emit_line(tr("btw.started"), /*is_error=*/false);
    return CommandFlow::Continue;
}

CommandFlow TerminalSessionController::HandleForkCommand(const std::string& args,
                                                         bool from_busy_listener) {
    const auto emit_line = [this, from_busy_listener](const std::string& line, bool is_error) {
        const std::string& color = is_error ? theme.error : theme.stats;
        if (from_busy_listener || turn_in_progress_.load(std::memory_order_acquire)) {
            lubancode::cli::RunUiSync([this, &line, &color]() {
                std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
                lubancode::cli::EraseStreamFooterLocked();
                TermOut() << "\n" << color << line << theme.reset << "\n";
                TermOut().flush();
                lubancode::cli::RunStreamScreenPrintHook();
                lubancode::cli::RedrawStreamFooterLocked();
            });
        } else {
            std::lock_guard<std::mutex> stdout_lock(lubancode::cli::StdoutWriteMutex());
            TermOut() << color << line << theme.reset << "\n";
            TermOut().flush();
        }
    };

    const lubancode::cli::ParsedForkCommand cmd = lubancode::cli::ParseForkCommand(args);
    if (!cmd.valid) {
        const std::string msg =
            tr("fork.usage") + (cmd.error_hint.empty() ? std::string() : " (" + cmd.error_hint + ")");
        emit_line(msg, /*is_error=*/true);
        return CommandFlow::Continue;
    }

    const bool busy =
        from_busy_listener || turn_in_progress_.load(std::memory_order_acquire) ||
        lubancode::cli::SessionSteeringQueue().HasDeliverable(lubancode::cli::MessageTarget::Main()) ||
        (session_agent_tool() != nullptr && session_agent_tool()->HasRunningTasks());
    if (busy && !cmd.stay) {
        emit_line(tr("fork.busy"), /*is_error=*/true);
        return CommandFlow::Continue;
    }

    auto* ledger = session_runtime_.trajectory();
    if (ledger == nullptr) {
        emit_line(tr("session.no_home"), /*is_error=*/true);
        return CommandFlow::Continue;
    }

    lubancode::cli::ForkWorktree created_wt;
    if (cmd.use_worktree) {
        created_wt = lubancode::cli::CreateDetachedForkWorktree(std::filesystem::current_path());
        if (!created_wt.ok) {
            emit_line("fork --worktree 失败: " + created_wt.error, /*is_error=*/true);
            return CommandFlow::Continue;
        }
    }

    lubancode::trajectory::SessionManager::ForkRequest fork_req;
    fork_req.cut_turn_spec = cmd.cut_turn_spec;
    fork_req.title_override = cmd.title;
    fork_req.switch_active = !cmd.stay;
    if (cmd.use_worktree) {
        fork_req.launch_cwd_override = lubancode::tools::PathToUtf8(created_wt.room_path);
    }

    const auto summary = ledger->ForkSession(fork_req);
    if (!summary.outcome.error_code.empty()) {
        if (cmd.use_worktree) {
            lubancode::cli::RollbackDetachedForkWorktree(created_wt);
        }
        emit_line("fork 失败(" + summary.outcome.error_code + "): " + summary.outcome.message,
                  /*is_error=*/true);
        return CommandFlow::Continue;
    }

    const std::string cut_label =
        summary.outcome.cut_turn_id.empty() ? std::string("initial") : summary.outcome.cut_turn_id;

    if (cmd.stay) {
        emit_line(trf("fork.stayed", summary.outcome.new_session_id,
                      summary.outcome.source_session_id, cut_label, summary.history.size()),
                  /*is_error=*/false);
        if (cmd.use_worktree) {
            emit_line(trf("fork.worktree_bound", lubancode::tools::PathToUtf8(created_wt.room_path),
                          created_wt.branch),
                      /*is_error=*/false);
        }
        if (!summary.forked_goal_id.empty()) {
            emit_line(trf("fork.goal_paused", summary.forked_goal_id), /*is_error=*/false);
        }
        return CommandFlow::Continue;
    }

    // ---- 切入新分叉会话(!cmd.stay):剥离旧场瞬态句柄,接管新分支历史 ----
    btw_session_generation_.fetch_add(1, std::memory_order_acq_rel);
    (void)btw_runner_.RequestCancel();
    (void)lubancode::cli::SessionSteeringQueue().TakeAllForDisposal();
    (void)loop_wiring_.StopAllForEsc();

    if (cmd.use_worktree) {
        if (worktree_session.active()) {
            (void)worktree_session.Exit("keep");
        }
        (void)worktree_session.EnterByPath(created_wt.room_path);
        SyncWorktreeDirectory("fork --worktree");
    }

    MainAgent()->RestoreSessionHistory(summary.history);
    session_title = summary.outcome.control.title.value_or(std::string());
    peer_wiring_.SetName(session_title);
    titles_.BumpGeneration();
    titles_.refiner().RequestCancel();
    AdoptResumedSessionSoul(summary.soul_snapshot);
    if (summary.outcome.approval_mode.has_value()) {
        lubancode::cli::SetConfirmMode(
            lubancode::cli::ToConfirmMode(*summary.outcome.approval_mode));
    }
    if (summary.outcome.control.mode.has_value()) {
        lubancode::runtime::CollaborationMode target_mode =
            lubancode::runtime::CollaborationMode::Default;
        (void)lubancode::runtime::ParseCollaborationMode(*summary.outcome.control.mode,
                                                         target_mode);
        if (target_mode != session_runtime_.collaboration_mode()) {
            plan_wiring_.SwitchMode(target_mode, "fork");
        }
    }

    context_tracker.ResetSession();
    if (model_router != nullptr) {
        model_router->ledger().Clear();
    }
    last_compact_line.clear();
    ApplyResumedContextWindow(context_tracker, ledger, &model_catalog, active_provider,
                              *current_model, &summary.outcome.control, theme);
    if (auto* agent_tool = session_agent_tool(); agent_tool != nullptr) {
        agent_tool->SetContextWindowTokens(context_tracker.window_tokens());
    }
    if (project_memory != nullptr) {
        project_memory->set_source_session(ledger->session_id());
    }
    goal_wiring_.HandleSessionCleared();
    goal_wiring_.RestoreFromArchive();
    EmitSessionHook(lubancode::hooks::HookEvent::SessionStart, nlohmann::json{{"source", "fork"}},
                    "fork");

    emit_line(trf("fork.switched", summary.outcome.new_session_id,
                  summary.outcome.source_session_id, cut_label, summary.history.size()),
              /*is_error=*/false);
    if (cmd.use_worktree) {
        emit_line(trf("fork.worktree_bound", lubancode::tools::PathToUtf8(created_wt.room_path),
                      created_wt.branch),
                  /*is_error=*/false);
    }
    if (!summary.forked_goal_id.empty()) {
        emit_line(trf("fork.goal_paused", summary.forked_goal_id), /*is_error=*/false);
    }
    return CommandFlow::Continue;
}

// ---- 记忆回合总结的异步编排(回合总结异步化单) --------------------------
//
// 发货点(前台):前置门 + 起飞,任何一步都不碰网络等待。门拦/让位/路由
// 落空的回合,账已在前台记完,FinishTurn 即刻落袋;Dispatched 的回合账
// 悬起(SuspendTurn),迟到收账时补 outcome 落袋。
void TerminalSessionController::DispatchTurnMemory(
    const std::string& content, std::size_t history_before, const std::string& turn_id,
    std::chrono::steady_clock::time_point tail_started) {
    memory_tail_started_ = tail_started;
    lubancode::app::SessionTailContext tail = MakeTailContext();
    tail.turn_id = turn_id;  // 轮号随回合变,材料包之外的唯一活参
    const auto dispatch = lubancode::app::ExtractTurnMemory(tail, content, history_before);
    if (dispatch == lubancode::app::TurnMemoryDispatch::Dispatched) {
        memory_turns_.SuspendTurn();  // 悬账:迟到收账补 outcome 落袋
        return;
    }
    memory_turns_.FinishTurn(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - memory_tail_started_)
                                 .count());
}

// 只读:有完工的抽取结果待收(空闲唤醒的 ready 条件;运行中不醒)。
bool TerminalSessionController::HasFinishedTurnMemory() {
    return memory_extractor_.Ready();
}

// 收货点(非阻塞):完工的结果记 usage(分角色台账;context_tracker 一个
// 字不碰——抽取采样不混主会话 context 占用)、过世代门、对档落袋入队。
// 换代弃旧账:起飞时的世代对不上当前——迟到结果一票不落新场(候选/
// 检索词/回合台账全弃),悬账清掉不落盘;usage 照记,token 是真花了的。
void TerminalSessionController::DrainFinishedTurnMemory() {
    std::optional<lubancode::app::TurnMemoryExtractor::Outcome> outcome =
        memory_extractor_.TakeFinished();
    if (!outcome.has_value()) {
        return;
    }
    lubancode::app::RecordTurnMemoryCall(model_router->ledger(), *outcome);
    if (outcome->session_generation != view_registry_.session_generation()) {
        // 换代(/clear、/resume)后的迟到:旧场的回合账不写进新场的卷里,
        // 宁缺毋滥(世代拒旧账,先例:审批 DenyStaleGenerations、标题精炼
        // 换代弃迟到)。
        memory_turns_.AbandonSuspendedTurn();
        return;
    }
    lubancode::app::SessionTailContext tail = MakeTailContext();
    tail.turn_id = outcome->turn_id;
    const std::int64_t tail_wall_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                              memory_tail_started_)
            .count();
    lubancode::app::SettleTurnMemory(tail, *outcome, tail_wall_ms);
}

// (T17/V3-ADD-03:OpenArtifactStore——旧 ContextArtifactStore 的开仓口——已删;
// v3 会话的工具结果原文由 ResultStore 在提交边界落档(trajectory/v3/
// result_store),v2 会话超长结果退回内存全文照旧发送,不再落第二套仓。)

// (P0-6:PersistNewMessages——旧 SessionStore 的轮末补抄——已删;
// 消息事实由 model.output.completed/tool.result.committed typed 事件即时
// 落账,§15.3。)

// 子代理目标的排队消息转投任务 inbox(与面板定向介入同一条通道:
// AgentTool::SendTaskMessage——那只子代理自己的 AgentLoop 会在"当前工具
// 收尾、下一次请求未发"的边界收信)。终态明确拒收:标 TargetGone 留在
// 队列原位(屏上带"[目标已结束]"标记),等用户取回改目标或删掉,不改投
// main。只在主线程调(会话泵/轮次边界)。
void TerminalSessionController::PumpSteeringToSubagents() {
    bool queue_changed = false;
    for (const auto& item : SessionSteeringQueue().Snapshot()) {
        if (item.target.kind != lubancode::cli::MessageTarget::Kind::Subagent ||
            item.state != lubancode::cli::QueueItemState::Queued || item.edit_open) {
            continue;
        }
        // 问题二:本地 slash 命令没有子代理可执行——忙碌提交门已拦新条目,
        // 这里兜住旧档恢复进来的漏网:标 Failed 留在原位(屏上带原因),等
        // 用户取回改写或删除,绝不转投(转投就是喂给那只代理的模型)。
        if (lubancode::cli::IsQueuedSlashText(item.text)) {
            SessionSteeringQueue().MarkFailed(item.id, "本地命令不能投给子代理,请取回改写或删除");
            queue_changed = true;
            continue;
        }
        lubancode::tools::AgentTool* agent_tool = session_agent_tool();
        if (agent_tool == nullptr) {
            SessionSteeringQueue().MarkFailed(item.id, "当前会话没有可用的子代理通道");
            queue_changed = true;
            continue;
        }
        const lubancode::tools::TaskMessageStatus status =
            agent_tool->SendTaskMessage(item.target.task_id, item.text);
        if (status == lubancode::tools::TaskMessageStatus::Queued) {
            // 已进任务 inbox,活队列退场(那边轮次边界自会送达)。P0-4
            // 排队账:转投落锤,dequeued 在这进 Journal(Remove 不广播,
            // 投递成败只有调用方知道)。
            SessionSteeringQueue().Remove(item.id);
            if (session_runtime_.trajectory() != nullptr) {
                session_runtime_.trajectory()->NoteQueueDequeued(
                    lubancode::cli::QueueItemId(item.id), "forwarded_to_subagent");
            }
            queue_changed = true;
        } else {
            // 终态(Finished)或任务号认不出(NotFound):一律按"目标已结束"
            // 标注,原文留队,绝不改投 main(规格"队列按目标分账")。
            SessionSteeringQueue().MarkTargetGone(item.id, "目标子代理已结束");
            queue_changed = true;
        }
    }
    (void)queue_changed;
    // (P0-6:排队账的旧存档快照路已删;queue 持久账走 trajectory 的
    // control.queue.snapshot。)
}

// (P0-6:PersistSteeringQueue/RestoreSteeringQueueFrom——旧存档的排队
// 事件快照读写——已删;queue 的持久账走 trajectory 的
// control.queue.snapshot,由轮接线落。)

// Ctrl+R 提问历史搜索的数据源:只读 session 事件账 + 活历史的未落盘尾巴。
// ListSessions 按新→旧给场次,这里倒序遍历(整体旧→新,BuildHistorySearch
// Index 认这个序);每场内部 ExtractPromptHistory 本就是旧→新,每条带场内
// 事件序号。当前会话的提问以存档侧为准;活 history 只补 persisted_count
// 之后尚未落盘的尾巴(轮内提问、建档前/建不了档的场次),不把整场重抄
// 一遍。尾巴的序号按全场提问次序编,落盘后与存档侧同一事件同一身份,
// 索引层认得出;万一两边都见着同一事件(落盘账与实际文件短暂脱节),
// 也按身份合并成一条。
lubancode::cli::PromptHistoryDataset TerminalSessionController::CollectPromptHistory() {
    lubancode::cli::PromptHistoryDataset data;
    // P0-2(Trajectory 升为唯一 Session):提问历史读 workspace 索引的
    // 派生账(indexes/sessions.json 的 prompts 段,重建时单遍扫
    // main.jsonl 的 input.received)。本轮已问未收口的正文在 Journal 里
    // 即时落账,索引指纹跟着 main.jsonl 长度走,没有"活尾巴"要另补。
    if (session_runtime_.trajectory() != nullptr) {
        data.current_session_id = session_runtime_.trajectory()->session_id();
        data.current_project_key = session_runtime_.trajectory()->workspace_key();
        for (const lubancode::trajectory::PromptHistoryLine& line :
             session_runtime_.trajectory()->ReadPromptHistory(/*max_lines=*/2000)) {
            lubancode::cli::PromptHistoryEntry entry;
            entry.text = line.text;
            entry.ts = lubancode::trajectory::FormatMillisAsLocalTimestamp(line.ts_ms);
            entry.session_id = line.session_id;
            entry.title = line.title;
            entry.project_key = line.workspace_key;  // workspace 身份键(同 key 即同项目)
            entry.event_seq = static_cast<std::size_t>(line.seq);
            data.entries.push_back(std::move(entry));
        }
        return data;
    }
    return data;  // 没有轨迹账本(装配层早已失败启动):空账
    return data;
}



// 终端标题模板:项目短名 · 分支 · 状态词。纯拼串,可单测可不测(肉眼可核)。
std::string TerminalSessionController::BuildTerminalTitleText(const std::string& state_word) const {
    std::string project;
    if (const auto root = lubancode::cli::FindRepositoryRoot(std::filesystem::current_path())) {
        project = lubancode::tools::PathToUtf8(root->filename());
    }
    if (project.empty()) {
        project = "lubancode";
    }
    const std::string branch = lubancode::cli::CurrentGitBranch(std::filesystem::current_path());
    std::string out = "lubancode · " + project;
    if (!branch.empty()) {
        out += " · " + branch;
    }
    out += " · " + state_word;
    return out;
}

void TerminalSessionController::EnsureMemoryTool() {
    // capability gate:全局未授权时 memory_save 不注册(双保险之一,另一道
    // 在 MemorySaveTool::execute 的运行时判定)。
    if (project_memory != nullptr && project_memory->generate_enabled() &&
        registry().Find("memory_save") == nullptr) {
        registry().Register(std::make_unique<lubancode::memory::MemorySaveTool>(project_memory));
    }
}

void TerminalSessionController::SyncWorktreeDirectory(const std::string& reason) {
    // 切 worktree 收面板:查看态目标跟着旧房的任务走,别把消息投去旧目标。
    lubancode::cli::ResetAgentPanelSession();
    // @ 提及索引跟着根走:根变了重扫(下一拍 Snapshot 自办)。
    mention_support_.Invalidate();
    // 前缀缓存守恒单 §五 A:prompt_options.cwd 是会话启动时冻结的基线,
    // 这里不再回写——目录一换就重拼 system,后续前缀整段作废(实测
    // 86%→30% 那场病理)。当前 cwd 的真值走 session_current_cwd_utf8_
    // 与进程 cwd(std::filesystem::current_path),读写/命令/路径解析/
    // 项目记忆/子代理启动参数照常跟它走。
    const std::string old_cwd = session_current_cwd_utf8_;
    const std::string new_cwd = lubancode::platform::CurrentDirUtf8();
    const bool directory_changed = old_cwd != new_cwd;
    session_current_cwd_utf8_ = new_cwd;
    // P0-1(§4.5):轨迹账按冻结身份对账——同一 common git dir 内进出房,
    // workspace 不变,落 cwd.changed + checkout 登记;真跨了 workspace 则
    // 封旧场开新场(交互面的 /worktree 只在同仓内动,跨场属 Gateway/多项目
    // 路的将来;这里机制同一条)。失败只打警告,不拦切房主流程。
    if (session_runtime_.trajectory() != nullptr) {
        if (const std::string switch_error = session_runtime_.NoteWorkingDirectoryChanged(
                std::filesystem::current_path());
            !switch_error.empty()) {
            TermOut() << trf("cmd.memory.switch_failed", switch_error) << "\n";
        }
    }
    if (project_memory != nullptr) {
        if (const auto updated = project_memory->SetWorkingDirectory(std::filesystem::current_path());
            !updated.has_value()) {
            TermOut() << trf("cmd.memory.switch_failed", updated.error()) << "\n";
        }
    }
    // 作用域单 P1 + 前缀缓存守恒单 §五 C:搬房后基线走会话那只 Resolver
    //(全局层/fallback 与启动同一口径),顺手带出逐 source 账。内容没变
    // 就一个字不动 system(仅目录变化不重拼);内容真变了,沿现有受管指
    // 令链换作用域——允许这一次明确、可追溯的 system 变更(下一请求的
    // V3EnsureSystem 会按 §4.3 三步落账),不谎称保前缀。
    const lubancode::config::InstructionChain moved_baseline =
        stack_.instruction_resolver->ResolveForPath(std::filesystem::current_path());
    const bool instructions_changed = moved_baseline.content != project_instructions;
    project_instructions = moved_baseline.content;
    project_instruction_sources.clear();
    for (const std::filesystem::path& source : moved_baseline.sources) {
        project_instruction_sources.push_back(lubancode::tools::PathToUtf8(source));
    }
    prompt_options.project_instructions = project_instructions;
    prompt_options.project_instruction_sources = project_instruction_sources;
    if (instructions_changed) {
        // 重拼吃的是冻结基线目录(prompt_options.cwd 未随切换改写),只有
        // 指令段换血。
        MainAgent()->SetSystemPrompt(lubancode::agent::AssembleSystemPrompt(prompt_options));
        std::string scope_line;
        for (const std::string& source : project_instruction_sources) {
            scope_line += scope_line.empty() ? source : ", " + source;
        }
        TermOut() << theme.stats
                  << trf("cmd.worktree.instructions_changed",
                         scope_line.empty() ? std::string("(无项目指令)") : scope_line)
                  << theme.reset << "\n";
    }
    // 作用域单 P0:搬房后基线换了一截——新 root->cwd 链重新预登记(旧指纹
    // 是内容寻址,留着无害);Resolver 本身无状态,不必换。
    lubancode::tools::MarkBaselineSeen(*stack_.instruction_resolver, *stack_.instruction_scope_state,
                                       std::filesystem::current_path(), project_instructions);
    if (auto* agent_tool = dynamic_cast<lubancode::tools::AgentTool*>(registry().Find("agent"));
        agent_tool != nullptr) {
        agent_tool->SetWorkingDirectory(new_cwd);
        agent_tool->SetProjectInstructions(project_instructions);
    }
    // cwd 的事实账在 trajectory(control.cwd.changed,SessionRuntime 的
    // NoteWorkingDirectoryChanged 路);旧存档 cwd 事件行已随 P0-6 删。
    RefreshWorkflowCompletions();
    // §五 B:宿主目录通知——一次成功切换只追加一次;同目录/失败不追加。
    if (!directory_changed) {
        return;
    }
    PendingDirectoryNotice notice;
    notice.old_cwd_utf8 = old_cwd;
    notice.new_cwd_utf8 = new_cwd;
    notice.reason = reason.empty() ? "宿主切换工作目录" : reason;
    pending_directory_notice_ = std::move(notice);
    // 主回合开着 = 工具触发的 enter/exit 正在 turn 里跑:通知不能抢在
    // tool_use/tool_result 配对提交之前,挂账等 AgentWiring.inbox 在下一
    // 请求边界(工具结果已入史)取走落账注入。slash 空闲路当场交付——
    // 下一轮 RunSessionTurn 的首步必见新目录,不为通知单独发请求。
    const bool turn_open =
        session_runtime_.trajectory() != nullptr && session_runtime_.trajectory()->OpenMainTurnId().has_value();
    if (!turn_open) {
        DeliverPendingDirectoryNoticeNow();
    }
}

bool TerminalSessionController::CommitHostDirectoryNotice() {
    if (!pending_directory_notice_.has_value()) {
        return false;  // 没挂账:无事可做,不是失败
    }
    const PendingDirectoryNotice notice = *pending_directory_notice_;
    lubancode::runtime::TrajectorySessionLedger* ledger = session_runtime_.trajectory();
    if (ledger == nullptr) {
        // 没有账本(装配失败的会话):如实报错并放弃通知——不静默让下一
        // 请求带着过期目录跑。
        pending_directory_notice_.reset();
        TermErr() << theme.error << tr("error.prefix")
                  << trf("cmd.worktree.notice_failed", "trajectory unavailable") << theme.reset << "\n";
        return false;
    }
    const std::string error = ledger->RecordHostDirectoryNotice(
        notice.old_cwd_utf8, notice.new_cwd_utf8, notice.reason);
    if (!error.empty()) {
        // 通知没落稳:不能静默发送目录过期的下一请求。复用 compact 的
        // 执行阻断门(T12-A)——本场后续所有轮桥的 prepared 一律拒发,
        // 换场(resume/clear)才解除;挂账保留,错误明说。
        ledger->BlockV3Execution("cwd_notice.commit_failed");
        TermErr() << theme.error << tr("error.prefix") << trf("cmd.worktree.notice_failed", error)
                  << theme.reset << "\n";
        return false;
    }
    pending_directory_notice_.reset();
    return true;
}

std::optional<lubancode::api::Message> TerminalSessionController::TakePendingDirectoryNoticeAsMessage() {
    if (!pending_directory_notice_.has_value()) {
        return std::nullopt;
    }
    const PendingDirectoryNotice notice = *pending_directory_notice_;
    if (!CommitHostDirectoryNotice()) {
        return std::nullopt;  // 落账失败:不注入,books 阻断门拦下一请求
    }
    lubancode::api::Message inject;
    inject.role = lubancode::api::Role::User;
    inject.content.push_back(lubancode::api::TextBlock{lubancode::runtime::FormatHostDirectoryNoticeText(
        notice.old_cwd_utf8, notice.new_cwd_utf8, notice.reason)});
    return inject;
}

bool TerminalSessionController::DeliverPendingDirectoryNoticeNow() {
    if (!pending_directory_notice_.has_value()) {
        return true;
    }
    const PendingDirectoryNotice notice = *pending_directory_notice_;
    if (!CommitHostDirectoryNotice()) {
        return false;
    }
    lubancode::api::Message inject;
    inject.role = lubancode::api::Role::User;
    inject.content.push_back(lubancode::api::TextBlock{lubancode::runtime::FormatHostDirectoryNoticeText(
        notice.old_cwd_utf8, notice.new_cwd_utf8, notice.reason)});
    if (MainAgent() != nullptr) {
        MainAgent()->context().InjectIncoming(std::move(inject));
    }
    return true;
}

// 处理"确定不是空行、不是裸词 exit/quit"的一行输入,不管这行是刚
// ReadLine() 读到的、还是从 pending_queue 里取出来的自动发送的——两条
// 路径共用这一份 slash 分支 + 自动 compact 检查 + RunTurn 调用,行为
// 完全一致(spec 要求"队列里是 slash 命令也认")。返回 false 表示这一行
// 触发了 /exit,外层循环该退出了。
CommandFlow TerminalSessionController::ProcessLine(const std::string& content, bool* autosend_failed) {
    const lubancode::cli::ParsedSlashCommand parsed = lubancode::cli::ParseSlashCommand(content);
    // 会话级兜底(宽窄转换异常单):slash 命令、普通回合、回合收尾的起名/
    // 记忆抽取,任何 std::exception 都不再穿透顶层把整场掀了——错误上屏、
    // history 里已有的落盘、循环继续。这不是"每层包一遍":回合执行的最内
    // 环已有 RunTurn 那道收口,这里是会话边界唯一的一道;再往外只剩启动
    // 期(cli_app 顶层 catch)才许退进程。
    try {
        if (parsed.command != lubancode::cli::SlashCommand::NotSlash &&
            parsed.command != lubancode::cli::SlashCommand::Image) {
            return DispatchSlashCommand(parsed);
        }
        // 普通正文(含 peer 来信组包后的文字):自动压缩检查 + 发一轮。
        RunSessionTurn(content, TurnSource::User, autosend_failed);
        return CommandFlow::Continue;
    } catch (const std::exception& e) {
        if (autosend_failed != nullptr) {
            *autosend_failed = true;  // 回合异常收场:排队消息按失败退还(路径一的兜底判定)
        }
        {
            std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
            TermErr() << "\n"
                      << theme.error << tr("error.prefix") << trf("error.unexpected", e.what()) << theme.reset
                      << "\n";
            TermErr().flush();
        }
        try {
        } catch (...) {
            // 落盘自己都失败了:报不出更多信息,会话仍续命
        }
        return CommandFlow::Continue;
    }
}

// slash 分派(命令注册制,会话终章):47 案 switch 换成命令注册表——各案
// handler 归各域文件(commands/*.cpp 的 HandleSlashXxx),注册表与查表路由
// 在 commands/command_registry;这里只把会话材料装进 SlashDispatchContext
// (构造尾一次配齐)递过去。
CommandFlow TerminalSessionController::DispatchSlashCommand(const lubancode::cli::ParsedSlashCommand& parsed) {
    // 真控制台下,收框后的 UserPrompt 块与命令回执之间按间距表留一口气
    // (与 turn_runner 的 UserPrompt -> Thinking 间距同口径),避免回执紧贴输入块。
    // Clear/Exit 自带清屏或退出语义,管道/重定向维持紧凑纯文本,都不额外插空行。
    if (spinner_enabled &&
        parsed.command != lubancode::cli::SlashCommand::Clear &&
        parsed.command != lubancode::cli::SlashCommand::Exit) {
        std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
        for (int g = 0;
             g < lubancode::cli::GapBetween(lubancode::cli::BlockRole::UserPrompt,
                                            lubancode::cli::BlockRole::SystemNotice);
             ++g) {
            TermOut() << "\n";
        }
        TermOut().flush();
    }
    // P0-2:统一过 TrajectoryCommandExecutor(flag 开的会话记 command
    // lifecycle;flag 关零变透传)。
    const CommandFlow flow =
        lubancode::app::ExecuteSessionCommand(slash_command_table_, dispatch_ctx_.trajectory, parsed);
    // 会话边界命令(按代理状态投影单 P1/P3):clear/resume 换代——旧
    // session_generation 的视图账、每页 UI 状态整册作废,任务号重用也
    // 串不到旧页。命令本身成功与否都换(边界过了就是新会话)。
    if (parsed.command == lubancode::cli::SlashCommand::Clear ||
        parsed.command == lubancode::cli::SlashCommand::Resume) {
        view_registry_.BeginNewSession();
        lubancode::cli::AgentUiStates().DropGeneration(view_registry_.session_generation() - 1);
        // P3 生命周期(§六"退出后回调不得串账"):旧世代的悬账随换代收口
        // ——审批通道里绑过世代的请求按拒收口(future 不悬死工具线程),
        // 全局通知区清板(旧会话的系统侧提醒不带到新会话的屏上)。
        lubancode::cli::SessionApprovalChannel().DenyStaleGenerations(view_registry_.session_generation());
        lubancode::cli::SessionGlobalNotices().Clear();
        // 回合总结异步化单:换代弃旧账——取消在飞的抽取(在途采样别再烧
        // token),悬账清掉;真迟到了也过不了收货点的世代门(usage 照记,
        // 候选/台账一票不落新场)。
        memory_extractor_.RequestCancel();
        memory_turns_.AbandonSuspendedTurn();
    }
    return flow;
}


// 主循环泵(公平仲裁,goal 分流合流):goal ready continuation 与 due
// loop tick 不共用 trigger(evaluator 判终点 vs 时钟到点),共用这只泵
//(单飞:一场 session 同时只跑一枚主 turn)。先各问一句,凑候选表,
// PumpNextWork 按优先级 + 公平账(goal 连跑三轮让一枚 due loop tick)定
// 谁走;user queue / pending interaction 已在泵前面的主循环各分支消费过,
// 这里只收自动工作两类。每圈只消费一拍,回主循环顶重新检查高优先级来源
//(不一次把八枚 due 全倒进队列,用户按 stop 时还来得及)。
bool TerminalSessionController::PumpScheduledWork() {
    const auto now_ms = [] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }();
    // 前缀缓存守恒单 §五 B 的保险:goal continuation/loop tick 这类自动轮
    // 不经 RunSessionTurn,起轮前先把挂账的宿主目录通知交付掉——下一
    // 请求必见新目录。落账失败(已阻断)时这里带过,prepared 侧拦请求。
    DeliverPendingDirectoryNoticeNow();
    std::vector<lubancode::runtime::SessionWork> candidates;
    // 有 ready continuation:候选里放一枚占位,真取件(TakeReadyIteration
    // 落 started 事件)等选中后再做——没选中就不动 goal 的账。
    if (goal_wiring_.coordinator() != nullptr && goal_wiring_.work_source().ProbeWork().has_value()) {
        lubancode::runtime::SessionWork work;
        work.kind = lubancode::runtime::WorkKind::GoalContinuation;
        work.id = "goal-continuation";
        candidates.push_back(work);
    }
    if (loop_wiring_.SweepAndCheckDue(now_ms)) {
        lubancode::runtime::SessionWork work;
        work.kind = lubancode::runtime::WorkKind::LoopTick;
        work.id = "loop-tick";
        candidates.push_back(work);
    }
    const auto picked = lubancode::runtime::PumpNextWork(candidates, goal_wiring_.fairness());
    if (!picked.has_value()) {
        lubancode::app::FlushLoopEvents(loop_wiring_.MakeCommandWiring());
        return false;
    }
    if (picked->kind == lubancode::runtime::WorkKind::GoalContinuation) {
        goal_wiring_.PumpContinuation(now_ms);
        return true;
    }
    if (!loop_wiring_.HasActiveTasks()) {
        return false;
    }
    return loop_wiring_.PumpDueTick(now_ms);
}






// 双胞胎合一(会话终章):RunUserTurn/RunPeerTurn 收成这一只带来源参数的
// 回合入口。User 走全套(配置门/建档/窗口同步/自动压缩/提及账/标题铃/
// trace 与 usage 记账/计划与记忆收尾);Incoming(peer 来信、后台子代理
// 回流)走精简路:peer 名册亮忙,silent 档可静默(查看态回流不上屏),
// 不挂录制、不追 usage、不做提及与收尾抽取。两路差异逐一保真:
//   - User 拦空配置(欢迎页逻辑),Incoming 不拦(能起 peer 必已配好);
//   - User 的 turn_id 复 trace 那枚(两本账对得上),Incoming 由适配器现发;
//   - 排队账快照(PersistSteeringQueue)两路都收(轮内可能进队/送走过)。
void TerminalSessionController::RunSessionTurn(const std::string& content, TurnSource source,
                                               bool* autosend_failed, bool silent,
                                               memory::QueryOrigin origin, bool* cancelled_out) {
    // 多渠道单阶段 3(§15.2):字符串路折 TurnIngress 再进结构体入口。
    // 终端路的 provenance 按 origin 分档落账(User -> HumanTerminal,
    // Incoming -> PeerSession);渠道路(Channel)不经这里——headless 会话
    // 由 AgentChannelEngine 自己造 ingress。
    lubancode::runtime::TurnIngress ingress;
    ingress.source = source;
    ingress.provenance.origin =
        source == TurnSource::User ? lubancode::channel::MessageOrigin::HumanTerminal
                                   : lubancode::channel::MessageOrigin::PeerSession;
    ingress.message.role = api::Role::User;
    ingress.message.content.push_back(api::TextBlock{content});
    RunSessionTurn(std::move(ingress), autosend_failed, silent, origin, cancelled_out);
}

void TerminalSessionController::RunSessionTurn(lubancode::runtime::TurnIngress ingress,
                                               bool* autosend_failed, bool silent,
                                               memory::QueryOrigin origin, bool* cancelled_out) {
    const TurnSource source = ingress.source;
    // 前缀缓存守恒单 §五 B 的保险:worktree 工具挂账的宿主目录通知若还没
    // 交付(比如工具成功后回合被 ESC 打断,inbox 轮询点没走到),在下一轮
    // 开跑前补上——下一次模型请求必须看见新目录,不为通知单独发请求。
    // 落账失败(已阻断)时这里如实带过,后续 V3RequestPrepared 会拦住
    // 请求,不会带着过期目录静默发出去。
    DeliverPendingDirectoryNoticeNow();
    // 终端老路只吃文本(渠道的媒体投影不进终端);取首个 TextBlock。
    std::string content;
    for (const auto& block : ingress.message.content) {
        if (const auto* text = std::get_if<api::TextBlock>(&block)) {
            content = text->text;
            break;
        }
    }
    const bool is_user_turn = source == TurnSource::User;
    if (!is_user_turn) {
        peer_wiring_.SetStatus("busy");
    }
    if (is_user_turn) {
        // 欢迎页允许空配置进主界面;slash 命令在 ProcessLine 上一层已先分流。
        // 普通正文到这里才拦,免得拿空 base_url 真发请求、落下一场假会话。
        if (!lubancode::config::RequireConfigured(config_result).has_value()) {
            TermOut() << theme.error << tr("setup.turn.blocked") << theme.reset << "\n";
            if (autosend_failed != nullptr) {
                *autosend_failed = true;
            }
            return;
        }
        // 建档提前到发轮之前(第二期):仓要拿 session id 开张,第一轮请求里
        // 的超长结果才有地方落盘。失败不拦会话,只是没有 artifact 可追。
        EnsureSessionBegun(content);
        // 两层标题(实测问题 7;触发时机提前单):首问建档当场起本地临时
        // 标题;模型精修挂账——v3 场在本回合 BeginTurn 铸号后由
        // KickoffTitleRefinementNow 立即起飞(发车即起飞),v2 场留到收口后
        // 的空闲边界。完工由空闲唤醒收货,不等用户再敲一行。
        BeginSessionTitle(content);
        // 窗口同步(0.27.x):/context、/model 改的是 tracker 的窗口,loop 与
        // 子代理的 mid-turn 评估用同一份,发轮前对齐一次。
        MainAgent()->SetContextWindowTokens(context_tracker.window_tokens());
        if (auto* agent_tool = session_agent_tool(); agent_tool != nullptr) {
            agent_tool->SetContextWindowTokens(context_tracker.window_tokens());
        }
        // 自动压缩:发真正的用户输入前,占用超过触发线(窗口×80% − 4k 压缩
        // 指令 − 8k 摘要预留,§〇.1 用户定案)就先压一压。失败只警告不拦
        // ——超大工具结果的保命索(token 轴口径)还在,不会真的爆掉;
        // 工具循环中途的溢出由 loop 的压力通报(HandleContextPressure)另走
        // mid-turn 路。
        if (opts_.harness_spec.features.compact && context_tracker.ShouldAutoCompact()) {
            lubancode::app::TryRunCompact(/*midturn=*/false, MakeCompactInputs());
        }
    } else {
        if (MainAgent() != nullptr) {
            MainAgent()->SetContextWindowTokens(context_tracker.window_tokens());
        }
        if (auto* agent_tool = session_agent_tool(); agent_tool != nullptr) {
            agent_tool->SetContextWindowTokens(context_tracker.window_tokens());
        }
    }
    // 人在聚焦查看画面里直接敲了正文发送:视为离开聚焦态(新一轮输出
    // 马上往下铺,聚焦画面已经不是"当前画面"了),下次 Ctrl+E 是重新
    // 聚焦,不是"返回"。
    transcript_ui_.ExitFocusView();
    // T08(V3-GAP-03):trace 回合号提前到这里铸——v3 场 memory 落账桥要给
    // 召回注入的隐藏 user 消息署 turnId(schema:user 消息 turnId 必填),
    // 而召回发生在回合开跑之前,得先把将开这轮的号定下来。号仍是每轮
    // 只铸一枚,下面 memory_turns_/context_tracker/turn_id_for_trace 沿用
    // 同一枚,账不裂。外来信(Incoming)的回合号由 RunTurn 侧自铸,这里
    // 不预铸,召回落账遇空回合号走 writer 自家号池兜底。
    std::string trace_turn_id;
    if (is_user_turn) {
        trace_turn_id = session_runtime_.ids().NextTurnId();
    }
    std::string turn_suffix;
    if (is_user_turn) {
        // @ 提及校验(0.30.x 第三批):目标消失/越出项目根,明报错拦下这轮;
        // 活着的提及附账进 turn context(不进永久 history)。
        const auto [mention_error, mention_ledger] = mention_support_.BuildLedger(content);
        if (!mention_error.empty()) {
            TermOut() << theme.error << mention_error << theme.reset << "\n";
            if (autosend_failed != nullptr) {
                *autosend_failed = true;  // 这轮没发出去:自动发送的消息按"没送达"回队
            }
            return;
        }
        turn_suffix = mention_ledger;
    }
    turn_suffix += project_memory != nullptr
                       ? project_memory->BuildTurnContext(content, std::filesystem::current_path(),
                                                          origin, /*force_retrieval=*/false,
                                                          trace_turn_id)
                       : std::string();
    // 运行中子代理名册(规格第二节):每条外层用户消息/外来消息到来时给
    // main 一份动态重算的名册——task id + 真 title + 类型 + 待送数,不塞
    // prompt 与日志。走请求级 turn_context:不永久复制进 history,任务状态
    // 变了下轮重算,compact 后照常从台账重注入。主模型认得 task id,才知道
    // agent_message 该投给谁。
    if (session_agent_tool() != nullptr) {
        turn_suffix += session_agent_tool()->RunningTasksRoster();
    }
    // PTC 指南(PTC 单):当前已挂载 stub 的签名索引,随轮次请求视图走
    //(不进稳定的 system——前缀缓存守恒)。tool_search 中途挂载新工具,
    // 下一轮这里自动带上新签名。
    if (tool_runtime_->ptc_tool() != nullptr) {
        turn_suffix += tool_runtime_->ptc_tool()->GuideSegment();
    }
    // 条件工具的本轮能力段(动态工具 P2·§8.2):goal/loop 窄工具的定义
    // 常驻 tools(tools hash 恒定),"这一轮可不可用"给模型看的短状态从
    // 这走——随本轮 user 消息尾部追加,不进 system、不追改旧前缀。判
    // "在不在轮"的可用位与执行门同源(goal/loop 泵发轮前置、收口清);
    // 段本身明写"以执行门为准",不是安全边界。
    {
        lubancode::app::TurnCapabilities caps;
        caps.goal_checkpoint.shown = goal_wiring_.ToolExposed();
        caps.goal_checkpoint.available = goal_wiring_.HasActiveIteration();
        caps.goal_checkpoint.note = goal_wiring_.ActiveGoalId();
        caps.loop_control.shown = loop_wiring_.ToolExposed();
        caps.loop_control.available = loop_wiring_.TickActive();
        caps.loop_control.note = loop_wiring_.ActiveLoopTaskId();
        turn_suffix += lubancode::app::BuildTurnCapabilitiesSegment(caps);
    }
    MainAgent()->SetTurnContext(std::move(turn_suffix));
    std::size_t history_before = 0;
    lubancode::runtime::TurnUsageStats turn_usage;
    const auto turn_started = std::chrono::steady_clock::now();
    if (is_user_turn) {
        // 查看帧的 app 侧擦账已拆(见 PrintViewedTranscript 注释):新回合铺
        // 正文不再需要在这里复位什么行账,终端层那本 view_body_top 按读取段
        // 自生灭。终端标题(0.30.x 第四批):跑着/等输入两态,项目·分支跟
        // 着;拿不到焦点状态,不做"未聚焦才通知"的假判断,只在长轮收口时
        // 叫一声铃。
        history_before = MainAgent()->History().size();
        if (spinner_enabled) {
            lubancode::cli::SetTerminalTitle(BuildTerminalTitleText(tr("notify.state_busy")));
        }
        // usage 出账(模型分工第一期):整轮逐步 usage 带出来记进分角色台账
        // (普通 turn = normal 档);compact/抽取的后台采样在各自路径另记,
        // 不混进这里。trace_turn_id 已提前到召回之前铸好(T08,见上)。
        // 记忆写入调度单 P0(§6.1):本轮写入账开张——用户正文统计与
        // 回合号先落,写路回执与抽取调度随后进来。纯观测。
        memory_turns_.BeginTurn(
            session_runtime_.trajectory() != nullptr ? session_runtime_.trajectory()->session_id()
                                                     : std::string(),
            trace_turn_id, content);
        // 用户轮次登记(问题 5):turn_id 配一句人话标签(输入首行截断),
        // /context 的逐请求缓存表按它分组显示。只登记真实用户输入——
        // slash 命令在这层之上已分流,不会走到这。
        {
            std::string first_line = content.substr(0, content.find('\n'));
            context_tracker.BeginUserTurn(trace_turn_id,
                                          lubancode::tools::TruncateUtf8Chars(first_line, 24));
        }
        turn_views_.emplace_back();
    }
    // 批二:这轮的事件适配器(sink 已在 SessionRuntime 上配好;User 的
    // turn_id 复 trace 那枚,两本账对得上;Incoming 由适配器现发——这轮
    // 没有 trace 口径的现成号)。
    lubancode::runtime::TurnEventAdapter turn_events = session_runtime_.MakeTurnAdapter();
    // 批三:RunTurn 二十四参收成一只 TurnContext。
    lubancode::app::TurnContext turn;
    turn.loop = MainAgent();
    turn.user_input = content;
    turn.auto_confirm = auto_confirm;
    turn.always_allowed_tools = &always_allowed_tools;
    turn.theme = theme;
    turn.context_tracker = &context_tracker;
    turn.registry = &registry();
    turn.hook_dispatcher = lubancode::app::HookRuntime();
    turn.is_console = spinner_enabled;
    turn.transcript = &transcript_ui_.items();
    turn.todo_state = todo_state();
    turn.transcript_expanded = transcript_ui_.expanded_flag();
    turn.allow_commands = settings_local.allow_commands;
    turn.deny_commands = settings_local.deny_commands;
    turn.completion_agent = session_agent_tool();
    turn.before_drain_completions = [this, origin](bool mid_turn) {
        // 空闲回流轮(BackgroundCompletion, mid_turn=false)在起轮前已喂过一遭
        // goal 账,这里不双计;用户/排队轮捎带(mid_turn=false)与任意轮的步间
        // 回流(mid_turn=true)都在 Drain 置位前补记 goal 证据与 usage 账。
        if (mid_turn || origin != memory::QueryOrigin::BackgroundCompletion) {
            goal_wiring_.NoteSubagentCompletion();
        }
    };
    turn.recorder = is_user_turn ? record_wiring_.recorder() : nullptr;
    turn.silent = silent;
    turn.turn_events = &turn_events;
    // 按代理状态投影单 P1:本轮的收账/绘制分账挂进登记簿。
    turn.view_registry = &view_registry_;
    // 按代理状态投影单 P2:本轮的事件提交会话级 UI 调度(统一提交锁内
    // 落笔,产生事件的线程不碰终端)。
    turn.ui_dispatcher = &ui_dispatcher_;
    // 模型输出图片与工具二进制 artifact 的落盘口(P0-2 归拢):session
    // artifacts/sha256/ 内容寻址,同字节只落一份。账本没开(Run() 已拦,
    // 这里只剩极端竞态窗口)就不挂目录,引擎遇图明败,不吞图。
    if (session_runtime_.trajectory() != nullptr) {
        const std::filesystem::path dir =
            session_runtime_.trajectory()->session_dir() / "artifacts" / "sha256";
        turn.model_images_dir = dir.generic_string();
        turn.tool_artifact_dir = dir.generic_string();
    }
    // 输入图片前置拦截(MiniCPM5 真机巡检单 P2):目录与当前模型身份递给
    // RunTurn,纯文本模型的图片附件发送前就拦住。
    turn.model_catalog = &model_catalog;
    turn.model_id = *current_model;
    turn.active_provider = active_provider;
    if (is_user_turn) {
        turn.usage_out = &turn_usage;
        turn.trace_hub = &*trace_hub_;
        turn.thread_id_for_trace = session_runtime_.thread_id();
        turn.turn_id_for_trace = trace_turn_id;
        turn.turn_view_out = &turn_views_.back();
        // P0-2 轨迹:flag 开的会话把账本递进 RunTurn(模型边界/工具栅栏/
        // 子代理派工全接同一口);provider 名照实报当前激活端。
        turn.trajectory_ledger = session_runtime_.trajectory();
        turn.trajectory_provider = active_provider;
        turn.trajectory_wire = wire_str;
        // 异步工具 P2:会话级异步运行时递进 RunTurn(批次闸门/投递规划)。
        turn.async_tool_runtime = session_runtime_.async_tool_runtime();
        turn.mode_gate = [this](const std::string& tool_name, const nlohmann::json& input) {
            return plan_wiring_.EvaluateGate(tool_name, input);
        };
        // 写前作用域闸(AGENTS.md 作用域单 P0):主 Agent 的账在会话栈上,
        // Resolver 三路共用同一只。嵌套 AGENTS.md 首次写入前拦下注入,重试
        // 放行;root->cwd 基线已预登记,同 scope 不重复拦。
        if (opts_.harness_spec.features.project_docs) {
            turn.scope_gate = lubancode::tools::BuildScopeGateCallback(stack_.instruction_resolver,
                                                                       stack_.instruction_scope_state);
        }
        turn.approval_observer = [this](bool asked, bool allowed) {
            loop_wiring_.NotePermissionWait(asked, allowed);
        };
        // 会话标题精炼·发车即起飞(标题触发提前单):首问主回合 BeginTurn
        // 铸号后立即起飞精炼(HTTP 采样走独占 detached backend,与主 turn
        // 并行)。v2 判定在 Kickoff 里——一 stream 一 open turn,回合内起飞
        // 必撞,照旧走收口后的 StartPendingTitleRefinementAfterTurn。
        turn.after_turn_bridge_open = [this]() { KickoffTitleRefinementNow(); };
    }
    // Persistent 模式(持续实施档:"这一轮先别停"):在 DriveTurn 内挂同轮防早停守门器,
    // 监听线程(ESC/Steer//btw)全程在线;真人 Steer 排队消息优先让路;与 Goal 外循环叠乘。
    if (session_runtime_.collaboration_mode() == lubancode::runtime::CollaborationMode::Persistent) {
        const int max_nudges = plan_wiring_.max_persistent_nudges();
        lubancode::agent::PersistentGateOptions gate_opts;
        gate_opts.agent = MainAgent();
        gate_opts.todo_state = todo_state();
        gate_opts.history_turn_start = history_before;
        gate_opts.max_nudges = max_nudges;
        gate_opts.chinese = lubancode::agent::UnattendedPrefersChinese(prompt_options.language);
        gate_opts.primary_continuation = std::move(turn.continuation);
        gate_opts.yield_to_external = []() {
            return lubancode::cli::SessionSteeringQueue().HasDeliverable(
                       lubancode::cli::MessageTarget::Main()) ||
                   lubancode::cli::SessionSteeringQueue().immediate_delivery_requested();
        };
        gate_opts.on_nudge = [this, silent, max_nudges](int nudge_index,
                                                        lubancode::agent::PersistentGateReason reason,
                                                        const std::string& prompt) {
            if (auto* ledger = session_runtime_.trajectory()) {
                (void)ledger->RecordSyntheticTurnUserMessage(prompt);
            }
            if (!silent) {
                const std::string line =
                    (reason == lubancode::agent::PersistentGateReason::ContinueOpenTodos)
                        ? trf("persistent.nudge_todo", nudge_index, max_nudges)
                        : trf("persistent.nudge_verify", nudge_index, max_nudges);
                lubancode::cli::RunUiSync([this, &line]() {
                    std::lock_guard<std::mutex> lock(lubancode::cli::StdoutWriteMutex());
                    lubancode::cli::EraseStreamFooterLocked();
                    TermOut() << "\n" << theme.stats << line << theme.reset << "\n";
                    TermOut().flush();
                    lubancode::cli::RunStreamScreenPrintHook();
                    lubancode::cli::RedrawStreamFooterLocked();
                });
            }
        };
        turn.continuation = lubancode::agent::BuildPersistentContinuationSource(std::move(gate_opts));
    }
    struct TurnBusyScope {
        std::atomic<bool>& flag;
        explicit TurnBusyScope(std::atomic<bool>& f) : flag(f) {
            flag.store(true, std::memory_order_release);
        }
        ~TurnBusyScope() { flag.store(false, std::memory_order_release); }
    };
    const lubancode::app::RunTurnResult turn_result = [&]() {
        TurnBusyScope busy_scope(turn_in_progress_);
        return RunTurn(std::move(turn));
    }();
    DrainFinishedBtw();
    // 四层生命周期单 P2:PostTurn——终局收口(恰好一次)。RunTurn 返回时
    // Stop 续跑环已在其内收束:Stop 判续跑则此刻还没到(续跑轮跑完才回到
    // 这里),终局即此处。取消/失败轮也是 Turn 的终局,照发(cancelled 带
    // 真);PreTurn 否决的轮根本没进 RunTurn,不发。子代理的轮不经这里
    //(各有各的账,SubagentStop 那族照旧)。
    if (is_user_turn) {
        lubancode::hooks::HookDispatcher* post_turn_dispatcher = lubancode::app::HookRuntime();
        if (post_turn_dispatcher != nullptr && !post_turn_dispatcher->Empty() &&
            post_turn_dispatcher->HasHandlersFor(lubancode::hooks::HookEvent::PostTurn)) {
            // 汇总从现账拼:Step 数 = usage 流水笔数;Action 数 = 本轮历史
            // 段里的 tool_use 块数(一只 Action 一次工具调用);最终回复 =
            // 本轮段末条 assistant 的首个文本块。
            int turn_actions = 0;
            std::string final_text;
            const auto& history = MainAgent()->History();
            for (std::size_t i = history_before; i < history.size(); ++i) {
                if (history[i].role != lubancode::api::Role::Assistant) {
                    continue;
                }
                for (const auto& block : history[i].content) {
                    if (std::holds_alternative<lubancode::api::ToolUseBlock>(block)) {
                        ++turn_actions;
                    } else if (final_text.empty()) {
                        if (const auto* text = std::get_if<lubancode::api::TextBlock>(&block)) {
                            final_text = text->text;
                        }
                    }
                }
            }
            lubancode::runtime::EmitPostTurn(
                post_turn_dispatcher, trace_turn_id, final_text, turn_usage.request_count(), turn_actions,
                turn_usage.total_input_tokens(), turn_usage.output_tokens(),
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                      turn_started)
                    .count(),
                turn_result.cancelled);
        }
    }
    // 唤醒识死(§4.3):本轮一次应急都没走过的才算健康——连续计数清零;
    // 走过的保留累计,后台回流据此暂停自动续轮(语义见 ContextExhaustionGate)。
    context_exhaustion_gate_.NoteTurnFinished();
    // 取消与轮末收尾处置:
    //   1) goal 侧的 Esc 停止意图(§4.67 G3)从这一拍取值;
    //   2) 若本轮在未请求"Esc 打断并立即送"(immediate_delivery_requested)的
    //      情况下被取消(如工具审批框里取消/PreStep 否决),把尚未消费的非 slash
    //      排队条目打上暂停标注留在队里,避免空闲唤醒误触发自动续轮,也不堵死
    //      子代理回流;若用户正是按"Esc 打断并立即送"打断本轮,则不暂停,紧接
    //      着由轮末会话泵立即送出;
    //   3) 仅编程面显式指定 deadline==NextStep 的 steer 在本轮正常收尾仍未消费
    //      时打过期标注;用户正常忙碌排队(TurnEnd)直接由轮末会话泵自动发送。
    if (cancelled_out != nullptr) {
        *cancelled_out = turn_result.cancelled;
    }
    const bool immediate_requested = SessionSteeringQueue().immediate_delivery_requested();
    if (immediate_requested) {
        // 本轮已收口(无论是被"Esc 打断并立即送"中断,还是恰在按下 Esc 的毫秒间隙自然完成):
        // 消费掉本次立即送标志,避免下一轮流式期间队列标题一直卡在"正在打断并送达"或跨轮污染。
        SessionSteeringQueue().ClearImmediateDelivery();
    }
    if (turn_result.cancelled && !immediate_requested) {
        const std::vector<lubancode::cli::QueueId> held =
            SessionSteeringQueue().HoldUnconsumedOnCancel("previous_turn_cancelled");
        if (!held.empty()) {
            TermOut() << theme.stats << tr("queue.followup_suppressed") << theme.reset << "\n";
        }
    } else if (!turn_result.cancelled) {
        const std::vector<lubancode::cli::QueueId> expired =
            SessionSteeringQueue().MarkExpiredUnconsumedSteers("turn_end_no_next_step");
        if (!expired.empty()) {
            TermOut() << theme.stats << trf("queue.steer_expired_head", expired.size()) << theme.reset << "\n";
            if (session_runtime_.trajectory() != nullptr) {
                for (const lubancode::cli::QueueId id : expired) {
                    session_runtime_.trajectory()->NoteQueueExpired(lubancode::cli::QueueItemId(id),
                                                                    "turn_end_no_next_step");
                }
            }
        }
    }
    // 记忆写入调度单 P0(§10.3):前台尾延迟的起点——回合收尾(RunTurn
    // 返回)到抽取终态的墙钟(回合总结异步化后口径并档:门拦回合 = 前台
    // 门的耗时,门过回合 = 收口到迟到收账完成),量完交给账本。
    const auto memory_tail_started =
        is_user_turn ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (is_user_turn) {
        // 轮次视图存档封顶(最近 N 轮,重铺够用;不无界攒)。
        if (turn_views_.size() > kMaxArchivedTurnViews) {
            turn_views_.erase(turn_views_.begin());
        }
        if (autosend_failed != nullptr) {
            *autosend_failed = turn_result.status != 0;  // 取走即消费单:失败信号原样递给会话泵
        }
        // usage 出账(模型分工第一期):整轮逐步 usage 折进分角色台账
        // (普通 turn = normal 档);折算在 RecordTurnUsageSteps(骨架拆解
        // 反弹·问题 2 拆出),compact/抽取的后台采样在各自路径另记。
        lubancode::app::RecordTurnUsageSteps(model_router->ledger(), turn_usage.steps, *current_model);
        if (spinner_enabled) {
            lubancode::cli::SetTerminalTitle(BuildTerminalTitleText(tr("notify.state_idle")));
            const auto elapsed = std::chrono::steady_clock::now() - turn_started;
            if (elapsed > std::chrono::seconds(30)) {
                lubancode::cli::NotifyUserAttention();  // 长轮跑完叫一声,每轮至多一次
            }
        }
    }
    // 每轮结束(成功/出错/ESC 打断都算)把新增消息逐条追加落盘。
    if (is_user_turn) {
        // Plan 模式(只读研究硬闸单):turn 正常收口后扫本轮 assistant 正文,
        // <proposed_plan> 完整则记 PlanDocument 并弹审阅框(单子:不在解析到
        // </proposed_plan> 的同一次 Provider response 内直接执行——工具表、
        // 提示词、mode event 与 UI 都在半新半旧状态时不动手)。
        if (turn_result.status == 0 && !turn_result.cancelled) {
            plan_wiring_.CollectProposal(history_before, trace_turn_id);
        }
        // (会话起名原先也在这收尾处同步等 cheap——实测问题 7 后搬到发轮
        // 前:首问建档当场起本地标题,精炼异步跑,轮末这条路不碰标题。)
        // 回合收尾总结与候选抽取(learn off 时是空操作):前置门留前台
        //(纯本地、微秒级),门过即后台起飞——收口即刻还输入框,不再
        // 同步等 cheap 路由的网络往返(learn 开着的每一场都卡,同一病症
        // 的先例就是上面的会话起名)。Dispatched 的回合账悬起,迟到收账
        // 在空闲拍(DrainFinishedTurnMemory)。
        DispatchTurnMemory(content, history_before, trace_turn_id, memory_tail_started);
    }
    // 排队账快照落档(路径二):轮内可能进过队/边界注入送走过,趁收尾把
    // 最新一份快照追进存档,/exit 或崩掉后 resume 接得回来。
    if (!is_user_turn) {
        peer_wiring_.SetStatus("idle");
    }
}
// ---------------------------------------------------------------------------
// 上下文压缩的会话现场路(0.27.x 分层压缩第一期)
// ---------------------------------------------------------------------------


void TerminalSessionController::EmitSessionHook(lubancode::hooks::HookEvent event, nlohmann::json fields,
                                         const std::string& match_value) {
    lubancode::hooks::HookDispatcher* dispatcher = lubancode::app::HookRuntime();
    if (dispatcher == nullptr || dispatcher->Empty() || !dispatcher->HasHandlersFor(event)) {
        return;
    }
    // SessionStart 的两个来源(startup 已在 cli_app 发过、这里管 resume/clear/
    // compact)都要把转录路径与 session id 对齐——账本在场就给 main.jsonl
    // 的真路径,resume 换场后这份才是真的。
    if (event == lubancode::hooks::HookEvent::SessionStart) {
        lubancode::hooks::HookContext ctx = dispatcher->context();
        if (session_runtime_.trajectory() != nullptr) {
            ctx.session_id = session_runtime_.trajectory()->session_id();
            ctx.transcript_path =
                (session_runtime_.trajectory()->session_dir() / "main.jsonl").generic_string();
        }
        lubancode::app::UpdateHookRuntimeContext(ctx);
    }
    lubancode::hooks::HookPayload payload;
    payload.event = event;
    payload.fields = std::move(fields);
    payload.match_value = match_value;
    dispatcher->Emit(event, payload);
}

// /clear 与退出共用的清场:停全部子代理、收面板。排队消息分两档
// (取走即消费单):
//   - dispose_queue=true(/clear):用户明说清场——全数倒掉,落空快照,
//     醒目告知(条数 + 首条预览),"明确丢弃、不静默消失"。
//   - dispose_queue=false(退出/析构):队列**不倒**。账在 Run() 退场前已
//     落档(resume 接得回,验收"排队→/exit→resume 队列还在"),这里只
//     提示一句"已存档几条";倒掉反而把刚落的档废了。
void TerminalSessionController::CleanupBackgroundAgents(bool dispose_queue) {
    // 面板收场:查看态/收件目标整份收干净,不给已收场的任务留悬空目标。
    lubancode::cli::ResetAgentPanelSession();
    if (dispose_queue) {
        // 会话层排队消息:先倒账、再把"空快照"追进存档(resume 不复活已
        // 倒掉的账),醒目告知(路径三:条数 + 首条预览,淡字换醒目色)。
        const auto discarded = SessionSteeringQueue().TakeAllForDisposal();
        if (!discarded.empty()) {
            for (const std::string& row : lubancode::cli::BuildQueueDisposalRows(discarded)) {
                TermOut() << theme.error << row << theme.reset << "\n";
            }
        }
    } else if (!SessionSteeringQueue().empty()) {
        // 退场:排队账已在 Run() 落档,这里只说一句去处,别让人以为丢了。
        const auto snapshot = SessionSteeringQueue().Snapshot();
        for (const std::string& row : lubancode::cli::BuildQueueArchiveRows(snapshot)) {
            TermOut() << theme.stats << row << theme.reset << "\n";
        }
    }
    if (session_agent_tool() == nullptr) {
        return;
    }
    session_agent_tool()->CancelAllTasks();
    for (const auto& line : session_agent_tool()->TakeUndeliveredInboxReport()) {
        TermOut() << theme.stats << line << theme.reset << "\n";
    }
}







void TerminalSessionController::Run() {
    // P0-2 轨迹(§十七"要么全走 Trajectory 要么启动失败"):flag 开了却
    // 开不出账,明败退出——不许回退旧 SessionStore 写口续命。
    if (session_runtime_.trajectory() == nullptr) {
        TermErr() << theme.error << tr("error.prefix")
                  << "轨迹账开张失败,会话不启动: " << session_runtime_.trajectory_open_error()
                  << theme.reset << "\n";
        return;
    }
    while (true) {
        // 状态面板数据(骨架拆解反弹·问题 2 拆出 BuildStatusPanelData):每圈
        // 刷新 goal/loop 两枚活字段再整份重折——cwd/Git 分支随之每圈重取,
        // /worktree、run_command 切目录/分支,或队列紧接着发下一条时,都不
        // 会挂着上一帧的旧值。段折叠规则见 app/status_panel_assembly.cpp。
        // REC 标记(P0-2):轨迹选段器活动时压过老录制器标记;flag 关照旧。
        if (session_runtime_.trajectory() != nullptr) {
            auto& selection = session_runtime_.trajectory()->record_selection();
            status_inputs_.rec_override =
                selection.active()
                    ? (selection.paused() ? std::string(tr("record.status.paused_marker"))
                                          : "REC · " + selection.record_id())
                    : std::string();
        } else {
            status_inputs_.rec_override.clear();
        }
        status_inputs_.goal = goal_wiring_.coordinator();
        status_inputs_.goal_v3 = goal_wiring_.v3_current_snapshot();
        status_inputs_.loop_scheduler = loop_wiring_.scheduler();
        lubancode::cli::SetStatusLineData(
            lubancode::app::BuildStatusPanelData(status_inputs_, config.tool_calling),
            config.status_panel.items, config.status_panel.separator);

        // 两层标题编排(实测问题 7;触发时机提前单):v3 场的精修已在首问
        // 主回合铸号后立即起飞(发车即起飞),此处只剩收货;v2 场(一
        // stream 一 open turn,回合内发必撞)的挂账精修仍在此起飞——这里
        // 是主 turn 收口后的空闲边界。已完工的结果当场收(记 cheap 账、
        // 对代采纳、改名)。非阻塞一眼——没落地就等空闲唤醒把主循环叫回来
        // 再收。
        StartPendingTitleRefinementAfterTurn();
        DrainFinishedTitleRefinement();
        // 记忆回合总结的迟到收账(回合总结异步化单):后台抽取完工(成功/
        // 失败/取消都算)当场记 usage、过世代门、对档落袋入队——不借下一
        // 次用户输入收货,空闲唤醒(Ready)把主循环叫回来。
        DrainFinishedTurnMemory();
        DrainFinishedBtw();

        // 后台命令完成通知:每圈开头取一次"新进入终态"的任务,折成
        // SessionNotice 走通知口(骨架拆解反弹·问题 2:原先直接 TermOut,
        // 现由 TerminalSessionNoticeSink 逐字节照旧画,app-server 那路往后
        // 挂第二只 sink 就能收到)。不插进对话流(不发给模型、不消耗
        // token)——只让人看见"后台那条命令跑完了";模型要是需要细节,
        // 自己调 background_output 工具查。跟 pending_queue 那条路分开:
        // 排队消息是用户自己键入的正文,要发给模型;后台通知是系统侧的
        // 状态播报,只给人看。
        if (const auto finished = lubancode::tools::BackgroundTaskRegistry::Instance().DrainCompleted();
            !finished.empty()) {
            for (const auto& t : finished) {
                lubancode::app::SessionNotice notice;
                notice.kind = lubancode::app::SessionNotice::Kind::BackgroundTaskDone;
                notice.task_id = t.task_id;
                notice.status = t.status;
                notice.exit_code = t.exit.exit_code;
                notice.command = t.command;
                notice_sink().Emit(notice);
            }
            // 同时把完成事实作为用户侧消息送给模型,否则 agent 感知不到后台
            // 命令已结束,只能干等或反复轮询。附退出状态与日志尾部,免得
            // 模型再多调一次 background_output。走回流同款来源(检索整轮跳过)。
            std::string message = "后台命令已完成(系统通知,非用户键入):\n";
            for (const auto& t : finished) {
                message += "- 任务 " + t.task_id + " [" +
                           lubancode::tools::BackgroundTaskStatusLabel(t.status) + "]";
                if (t.exit.exit_code) {
                    message += " 退出码 " + std::to_string(*t.exit.exit_code);
                } else if (t.exit.signal) {
                    message += " 信号 " + std::to_string(*t.exit.signal);
                }
                message += "\n  命令: " + t.command + "\n";
                std::string tail =
                    lubancode::tools::BackgroundTaskRegistry::Instance().ReadOutput(t.task_id, 20);
                constexpr std::size_t kMaxTail = 2000;
                if (tail.size() > kMaxTail) {
                    tail = "...(前部省略)\n" + tail.substr(tail.size() - kMaxTail);
                }
                if (!tail.empty()) {
                    message += "  输出尾部:\n" + tail + "\n";
                }
            }
            message += "请据此继续推进手头任务;如需完整日志可调用 background_output。";
            RunSessionTurn(message, TurnSource::Incoming, /*autosend_failed=*/nullptr,
                           /*silent=*/lubancode::cli::CurrentAgentViewedTaskId() != 0,
                           memory::QueryOrigin::BackgroundCompletion);
            continue;
        }

        // 记忆提交回执收账(记忆误报修复单 §五 C):"已入库"只认
        // lifecycle/result.json 回执——回执落地(operation_id/workspace/
        // outcome 都核对过)才报成功;pending 消失不冒充。经空闲唤醒源
        // (memory_receipts)让位到这,主线程收,去重靠 ProjectMemory 的
        // 排队记账(收一笔销一笔)。
        if (project_memory != nullptr) {
            for (const auto& completion : project_memory->DrainWriteCompletions()) {
                const std::string name =
                    completion.title.empty() ? completion.memory_id : completion.title;
                if (completion.outcome == "committed") {
                    TermOut() << theme.stats
                              << trf("memory.write.committed_notice", name, completion.memory_id)
                              << theme.reset << "\n";
                } else {
                    TermOut() << theme.stats
                              << trf("memory.write.failed_notice", name, completion.error)
                              << theme.reset << "\n";
                }
            }
        }

        // 0.28.x 会话泵:把流式期间排下的消息送上路。子代理目标先转投任务
        // inbox(SendTaskMessage 那套,共用面板定向介入的通道);main 目标取
        // 队头自动发送——本轮没再调工具自然收尾,或用户按了"Esc 打断并立即送"
        // 的场合,排队消息紧接着成为下一次请求的用户输入(slash 本地命令照常
        // 本地执行)。已暂停/过期的条目已在条目自身标明原因,ClaimFirstAuto-
        // Sendable 自动跳过。
        //
        // 状态机(路径一):ClaimFirstAutoSendable 把条目翻成 Claimed(留队
        // 窗口态)→ 成功收场 MarkCommittedOne(committed);以请求失败收场
        // 则 ReturnToFront 原样还回队首并带"已试过一次"的账(returned)——
        // 同一条最多自动重试一次,再失败留队列等用户手动(Shift+← 取回改写
        // 按 Enter 重发、或删掉),错误文案旁明写一句"没送达,已回队",不再无声吞掉。
        PumpSteeringToSubagents();
        const std::optional<lubancode::cli::QueuedMessage> head =
            SessionSteeringQueue().ClaimFirstAutoSendable(lubancode::cli::MessageTarget::Main());
        if (head.has_value()) {
            TermOut() << theme.prompt << "> " << theme.reset << head->text << "\n";
            peer_wiring_.SetStatus("busy");
            bool autosend_failed = false;
            const CommandFlow flow = ProcessLine(head->text, &autosend_failed);
            peer_wiring_.SetStatus("idle");
            if (autosend_failed) {
                // 失败退还:回队首(带 attempts+1),文案旁明说。还会再自动
                // 试一次(attempts < 2);到顶的那次退还后队列里留着,泵的
                // 防死循环闸跳过它,等用户处置。
                std::string preview = head->text;  // 先留底,ReturnToFront 会 move 走
                SessionSteeringQueue().ReturnToFront(std::move(*head));
                preview.erase(0, preview.find_first_not_of("\r\n\t "));
                const std::size_t preview_cut = preview.find('\n');
                if (preview_cut != std::string::npos) {
                    preview.resize(preview_cut);
                }
                TermOut() << theme.error << trf("queue.autosend_returned", preview) << theme.reset << "\n";
            } else {
                // P3 状态机:自动发送收场,committed 销账(出队);P0-4 排队
                // 账的 dequeued 同锤落(失败退还的那支不落——条目还在队里,
                // 账没终态)。
                SessionSteeringQueue().MarkCommittedOne(head->id);
                if (session_runtime_.trajectory() != nullptr) {
                    session_runtime_.trajectory()->NoteQueueDequeued(
                        lubancode::cli::QueueItemId(head->id), "end_of_turn_delivery");
                }
            }
            if (flow == CommandFlow::Exit) {
                break;
            }
            continue;
        }
        // main 目标都送空了:"打断并立即送"的状态旗收掉(队列区标题复位;
        // TargetGone/失败条目留在原位等用户处置,不算"没送完")。
        if (!SessionSteeringQueue().HasDeliverable(lubancode::cli::MessageTarget::Main())) {
            SessionSteeringQueue().ClearImmediateDelivery();
        }

        // loop 单:定时循环的泵。优先级在用户排队消息之后、peer 来信与
        // 子代理回流之前——用户输入最高,审批/peer/子代理完成次之,loop
        // 最后;每圈只消费一拍,回主循环顶重新检查高优先级来源(不一次把
        // 八枚 due 全倒进队列,用户按 stop 时还来得及)。泵只在会话空闲
        // (当前没有 loop 拍在跑)时取件;single-flight 由 scheduler 保证。
        if (loop_wiring_.scheduler() != nullptr && !loop_wiring_.TickActive() &&
            loop_wiring_.HasActiveTasks()) {
            if (PumpScheduledWork()) {
                continue;
            }
        }

        // 跨会话来信:空闲当口(不在 Run 里)收进来的信,经确认后直接
        // 另起一轮外来消息,不等用户再敲一行。用户自己的排队消息优先。
        peer_wiring_.CollectHeldMessages();
        const auto incoming_peer = peer_wiring_.TakeReadyMessage();
        if (incoming_peer.has_value() &&
            !SessionSteeringQueue().HasDeliverable(lubancode::cli::MessageTarget::Main())) {
            const lubancode::peers::PeerEnvelope envelope = *incoming_peer;
            TermOut() << theme.stats
                      << trf("cmd.peers.incoming_notice", envelope.sender_name, envelope.sender_id) << theme.reset
                      << "\n";
            RunSessionTurn(lubancode::app::FormatPeerText(envelope), TurnSource::Incoming);
            continue;
        }

        // 后台子代理结果回流:任务在会话空闲时跑完的,结果不能干等用户再敲
        // 一行才送达——面板只画"完成",真正让主循环动起来的是这里。检测到
        // 未投递的完成结果就另起一轮(同外来消息那条路,不落 slash),RunTurn
        // 开头会把 DrainCompletionNotices 拿到的结果原文附带进消息。用户自己
        // 排队的消息优先:队列非空时先让队头那条走,它起 RunTurn 一样能把
        // 结果捎上。
        // 完成通知(规格"现场二"):短进度行 + 归 main 的 transcript 事件,
        // 有且只有一条——旧底栏已在 wake 路正式退场(RetireIdleChrome),通知
        // 不再夹在两副 chrome 中间当一行来路不明的永久字;Ctrl+O/Ctrl+E 重铺
        // transcript 时它跟着回来。
        // 查看态(回流单规格第一节):用户正看某只子代理时,回流照常发生但
        // 一切终端影响收进后台——通知不打裸 cout(事件照进 main 台账),主轮
        // 走静默档(输出进台账、usage 照记、查看帧零扰动),收口后坞里那行
        // 退场,导航坞提示行给一枚短 toast。回 main 时新内容都在。
        if (session_agent_tool() != nullptr &&
            !SessionSteeringQueue().HasDeliverable(lubancode::cli::MessageTarget::Main()) &&
            session_agent_tool()->HasUndeliveredCompletions()) {
            if (context_exhaustion_gate_.ShouldHoldAutoReflow()) {
                // 唤醒识死(主会话输出预留占坑单 §4.3):连续应急放行的会话,
                // 历史真满——回流不再自动另起一轮(新 Run 只会再爆再注收尾
                // 交代,模型只写交接不干活,死循环)。完成通知照出、goal 的
                // 完成账照记,但去留交还用户:结果保留,用户下一次显式输入
                // 的那轮照常捎带(RunTurn 开头的 DrainCompletionNotices)。
                // 通知只打一道,健康轮清账前不重播;不 continue——落到下面
                // 的主提示符,等用户显式输入(/compact 或新会话也在那)。
                // goal 的完成账同一道闸:slash 空转会让本支反复进入,喂账
                // 不幂等,按"一遭一喂"收口。
                if (context_exhaustion_gate_.ConsumeNotice()) {
                    goal_wiring_.NoteSubagentCompletion();
                    const std::vector<std::string> notices = session_agent_tool()->CompletionNoticeLines();
                    {
                        auto& transcript = transcript_ui_.items();
                        lubancode::cli::TranscriptItem item = lubancode::cli::MakeNoticeItem(
                            static_cast<int>(transcript.size()) + 1, tr("session.context_exhaustion_hold"),
                            lubancode::cli::TranscriptStatus::Blocked, notices);
                        transcript.push_back(std::move(item));
                    }
                    // 查看态不打裸行(事件照进 main 台账,回 main 时可见),
                    // 与完成通知同一档规矩。P3:交互终端改走显式全局通知区
                    // ——系统侧提醒不落任何页的正文;管道/重定向保持旧合同。
                    if (!lubancode::cli::ReportDiagnosticLine(tr("session.context_exhaustion_hold"))) {
                        if (lubancode::cli::CurrentAgentViewedTaskId() == 0) {
                            TermOut() << theme.error << tr("session.context_exhaustion_hold") << theme.reset
                                      << "\n";
                            TermOut().flush();
                        }
                    }
                }
            } else {
                const bool viewing = lubancode::cli::CurrentAgentViewedTaskId() != 0;
                std::string reflow_ids;
                if (viewing) {
                    for (const int id : session_agent_tool()->UndeliveredCompletionTaskIds()) {
                        if (!reflow_ids.empty()) {
                            reflow_ids += " ";
                        }
                        reflow_ids += "#" + std::to_string(id);
                    }
                }
                const std::vector<std::string> notices = session_agent_tool()->CompletionNoticeLines();
                // goal 合流:子代理完成喂 goal 的证据/usage 账(没有活跃 goal
                // 零影响);在 RunPeerTurn 之前记,证据落在"消化回流"那轮的
                // 采证之前,checkpoint 引用得着。
                goal_wiring_.NoteSubagentCompletion();
                {
                    auto& transcript = transcript_ui_.items();
                    lubancode::cli::TranscriptItem item = lubancode::cli::MakeNoticeItem(
                        static_cast<int>(transcript.size()) + 1, tr("agent_panel.completion_notice"),
                        lubancode::cli::TranscriptStatus::Ok, notices);
                    // 短进度行走通知口(骨架拆解反弹·问题 2):终端画法在
                    // TerminalSessionNoticeSink,逐字节照旧;查看态(viewing)
                    // 不打裸行——事件照进 main 台账,静默轮零扰动。
                    if (!viewing) {
                        lubancode::app::SessionNotice notice;
                        notice.kind = lubancode::app::SessionNotice::Kind::SubagentCompletion;
                        notice.title = item.title;
                        notice.notes = notices;
                        notice_sink().Emit(notice);
                    }
                    transcript.push_back(std::move(item));
                }
                RunSessionTurn("后台子代理有新结果送达(资料附在本条消息里)。请阅读后继续推进手头任务;"
                               "若结论已够用,向用户简要汇报要点,不要重新摸排。",
                               TurnSource::Incoming, /*autosend_failed=*/nullptr,
                               /*silent=*/viewing, memory::QueryOrigin::BackgroundCompletion);
                if (viewing) {
                    // 坞行退场由 DrainCompletionNotices 的 TouchTasks + 下一帧带出;
                    // toast 替那行留一句人话,几秒自收,不抢屏。
                    lubancode::cli::ShowPanelToast(trf("agent_panel.reflow_toast", reflow_ids));
                }
                continue;
            }
        }

        std::string content;
        std::optional<int> composer_target;  // 这条话若出自查看态 composer,收件人是那只子代理
        // UI-A:主提示符是唯一开 composer 的读取点——Alt/Shift+Enter 插
        // 换行、Enter 全发、全空白不发送。别的 ReadLine 调用点(确认提示、
        // /model 编号选择、向导)保持单行语义。查看态里提交的话,收件
        // 目标由面板控制器记着(输入框上横线右端的短标题就是它)。
        const std::optional<std::string> line =
            lubancode::cli::ReadLine(theme.prompt + "> " + theme.reset, theme,
                                      /*esc_rejects=*/false, /*composer=*/true);
        // 两层标题的第二个收货点(实测问题 7):ReadLine 等键期间精修可能
        // 已完工——空闲唤醒以空串让位回来,当场静默落账改名。exit/EOF
        // 也先走这一步,迟到的标题不因退出被整笔丢掉(usage 也照记)。
        DrainFinishedTitleRefinement();
        // 记忆回合总结的同款第二收货点(回合总结异步化单):退出前把在途
        // 抽取的完工结果收掉——usage 照记、账落袋,不因退出整笔丢掉。
        DrainFinishedTurnMemory();
        DrainFinishedBtw();
        if (!line.has_value()) {
            if (lubancode::cli::ComposerStashHasContent()) {
                TermOut() << theme.stats << tr("stash.still_there") << theme.reset << "\n";
            }
            break;  // EOF:Ctrl+Z 或管道读尽
        }
        if (line->empty()) {
            continue;  // 空行不退出,重新给提示符
        }
        content = *line;
        composer_target = lubancode::cli::CurrentComposerAgentTarget();

        if (content == "exit" || content == "quit") {
            if (lubancode::cli::ComposerStashHasContent()) {
                TermOut() << theme.stats << tr("stash.still_there") << theme.reset << "\n";
            }
            break;
        }
        // 定向介入(规格第七节):查看态 composer 提交的话直接进那只子代理
        // 自己的 inbox,在"当前工具收尾、下一次请求未发"的边界注入它的
        // history——不经 main,不串台。slash 命令仍走会话主路(/exit 这类
        // 会话级动作不该被子代理视角扣下)。终态明确拒收,不改投 main。
        if (composer_target.has_value() && !content.empty() &&
            lubancode::cli::ParseSlashCommand(content).command == lubancode::cli::SlashCommand::NotSlash &&
            session_agent_tool() != nullptr) {
            const lubancode::tools::TaskMessageStatus status =
                session_agent_tool()->SendTaskMessage(*composer_target, content);
            TermOut() << theme.stats
                      << (status == lubancode::tools::TaskMessageStatus::Queued
                              ? trf("agent_panel.target_queued", *composer_target)
                              : trf("agent_panel.target_rejected", *composer_target))
                      << theme.reset << "\n";
            continue;
        }
        peer_wiring_.SetStatus("busy");  // 名册上亮"忙",对端知道别指望立刻回话
        const CommandFlow flow = ProcessLine(content);
        peer_wiring_.SetStatus("idle");
        if (flow == CommandFlow::Exit) {
            // 退出前把排队账最后一眼落档(路径二):/exit 这轮里可能还排着
            // 没送走的话,resume 要接得回来。CleanupBackgroundAgents 里那趟
            // 落的是清账后的空快照,先后次序就是"先留后清"。
            break;
        }
    }
    // P3 生命周期收口(单子 §六"退出、清会话、恢复会话"):按次序撤订阅、
    // 关投递入口、清悬账、最后才轮到成员析构释放终端——
    //   1. 处理剩余状态事件:调度队列排干(Flush 在统一提交锁内逐枚执行,
    //      事实账不丢);
    //   2. 悬账收口:审批通道整批拒收 + 服务者注销(future 不悬死工具线程),
    //      全局通知区清板;
    //   3. 关闭投递入口:cli 侧的调度/换页/世代槽位全部摘除——此后任何迟
    //      到的写屏请求都查无此口,不再有"析构补画复活旧页"的通路;面板
    //      提供者也摘(旧会话的代理台账不再对外供货);
    //   4. 成员逆序析构(调度器先停、登记簿后走,声明序已保证),终端最后
    //      释放。
    ui_dispatcher_.Flush();
    lubancode::cli::SessionApprovalChannel().DenyAllPending();
    lubancode::cli::SessionApprovalChannel().ClearServer();
    lubancode::cli::SessionGlobalNotices().Clear();
    lubancode::cli::AgentUiStates().Clear();
    lubancode::cli::SetAgentViewSwitchHook(nullptr);
    lubancode::cli::SetViewSwitchGuard(nullptr);
    lubancode::cli::SetUiDispatchEntrance(nullptr);
    lubancode::cli::SetUiCommandPoster(nullptr);
    lubancode::cli::SetLayoutInvalidationHook(nullptr);
    lubancode::cli::SetMainViewRevisionProvider(nullptr);
    lubancode::cli::SetAgentViewGenerationProvider(nullptr);
    lubancode::cli::SetBusyImmediateSlashHook(nullptr);
    (void)btw_runner_.RequestCancel();
    lubancode::cli::SessionAgentPanelHost().Reset();  // provider/actions/transcript 三清
    // P0-3 轨迹:退出即封口(§14.5 /exit 与 EOF——收口活动流、run terminal、
    // session.ended、session.json closed)。封不干净标 incomplete,不写
    // clean closed;这里的账面结果不打扰终端,要看得走 /doctor trajectory。
    // AppServer 接 v3 第一棒:收口走 SessionService 同一口(与 one-shot/
    // app-server 共用;reason="exit" 现行口径)。
    if (session_runtime_.trajectory() != nullptr) {
        (void)lubancode::runtime::SessionService::CloseRuntime(session_runtime_, "exit");
    }
    // 记忆 worker 有界收尾(记忆误报修复单 §五 A):正常退出给活 worker
    // 两秒自己跑完;超时不杀——pending 仍在盘上,原子写保证半途被收也
    // 一致,下次会话恢复消费。
    if (project_memory != nullptr) {
        project_memory->WaitForWorkersGracefully(2000);
    }
}

int RunInteractiveSession(const InteractiveSessionOptions& options) {
    // 同步输出能力(DEC 2026)开场一问(终端思考活动条单):此刻输入队列最
    // 静、监听线程未起,DECRQM 的应答不会被抢、也不会吞用户按键;结论进
    // 进程级缓存,后续 footer/重画直接拿,不为 200ms 探测窗付首帧延迟。
    // 误判方向安全:支持的终端被探成不支持,走的只是不包 2026 的降级路。
    lubancode::platform::ProbeSyncOutputSupport();
    // 组合根外迁(会话终章):装配由组合根(cli_app)调 BuildSessionStack
    // 完成并经 options.stack 递进来;没递(单测/旧调用点)就在这现装一份,
    // 两条路共用同一只装配,不走第二套逻辑。
    InteractiveSessionOptions session_options = options;
    std::unique_ptr<SessionStack> owned_stack;
    if (session_options.stack == nullptr) {
        owned_stack = BuildSessionStack(session_options);
        session_options.stack = owned_stack.get();
    }
    TerminalSessionController session(session_options, *session_options.stack);
    session.Run();
    return 0;
}

}  // namespace lubancode::app
