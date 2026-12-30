// 会话类 slash 命令:/sessions 列档、/resume 恢复、/export 导出 Markdown。
// 底层账本自 P0-2 起是 workspace trajectory Journal;旧 sessions/ 读写
// 件已随 P0-6 删除,纯工具(截断/时间戳/引用消歧/Markdown 导出)在
// tools/session_utils。
//
// 搬家自 main.cpp,行为一字未改;依赖只认 agent/cli/platform。


#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <set>

#include "agent/compact.hpp"
#include "agent/context_budget.hpp"
#include "agent/agent.hpp"  // Agent/AgentProfile(批四自立门户)
#include "agent/context.hpp"  // EstimateHistory*:token 估算
#include "agent/token_calibrator.hpp"  // TokenCalibrationStatus:/context 的校准行材料
#include "agent/loop.hpp"
#include "agent/prompt_assembler.hpp"  // PromptOptions(/context 的系统提示估算)
#include "config/model_catalog.hpp"  // SessionQuery/Lifecycle 的目录(带参分支身份校验)
#include "runtime/session_runtime.hpp"  // SessionRuntime/CollaborationMode(生命周期面模式档)
#include "runtime/session_soul.hpp"  // SessionSoulSnapshot(查询面/魂恢复口)
#include "runtime/trajectory_session.hpp"  // TrajectorySessionLedger:P0-2 compact typed 状态机
#include "tools/session_utils.hpp"  // 时间戳/截断/引用消歧/Markdown 导出(P0-6 自 sessions 迁来)
#include "api/backend.hpp"
#include "app/commands/command_flow.hpp"
#include "cli/slash_commands.hpp"  // ParsedSlashCommand(分派注册制)
#include "cli/context_window_panel.hpp"  // /context-window 面板候选/校验材料(面板单)
#include "app/hook_runtime.hpp"
#include "app/model_router.hpp"
#include "config/config.hpp"
#include "cli/console_input.hpp"
#include "cli/context_tracker.hpp"
#include "cli/format_utils.hpp"  // ContextBreakdownDetail(/context 精细分类明细)
#include "cli/i18n.hpp"
#include "cli/theme.hpp"
#include "runtime/worktree.hpp"
#include "hooks/dispatcher.hpp"
#include "platform/paths.hpp"
#include "tools/tool.hpp"

namespace lubancode::tools {
class ToolRegistry;   // 查询面的能力表(指针借用,定义在 tools/registry.hpp)
class AgentTool;      // 生命周期面的子代理收口(定义在 tools/agent_tool.hpp)
}  // namespace lubancode::tools

#include <nlohmann/json.hpp>

namespace lubancode::app {

using lubancode::cli::tr;
using lubancode::cli::trf;

// 粗略估算一段历史占用了多少"token"——统一口径在 agent/context.hpp
// (ASCII 4 字符 1 token,非 ASCII 1.5 token/字);这里只是转发,老调用点
// (/context 分类明细)不必各认一遍。数字带 ~ 提醒是估算值,真实用量以
// provider usage 为准。(字节账的转发 EstimateHistoryChars 零调用已拆。)
std::size_t EstimateHistoryTokens(const std::vector<lubancode::api::Message>& history);

// 压力口径估算(P1-1,手工/自动压缩共用):任意一份 history 过一遍 L1 无损
// 结构压缩(临时 memo/stats,不落盘不定形)后按统一 token 口径估。触发线、
// /context 对话历史、压缩前后账与反涨断言都拿这一把尺。
std::size_t PressureEstimateTokens(lubancode::agent::Agent& loop,
                                   const std::vector<lubancode::api::Message>& history);

// 反涨闸(0.26.84 治三,阶段 0 收口):压缩后的新史(压力口径)不比旧史小
// 时拒收——手工 /compact 与自动 TryRunCompact 共用同一只。返回 true = 拒收
// (回执已打,调用方就地收场,旧 history 一字不动)。
bool RejectGrownCompactHistory(const lubancode::cli::Theme& theme, std::size_t before_tokens,
                               std::size_t new_tokens);


// /context 命令:不带参数打分类占用分析(系统提示/工具定义/对话历史三类
// 统一口径 token 估算 + 条形图,拼装规则全在 FormatContextBreakdown,这里
// 只管收集与打印);带参数(256k/512k/1m/裸数字)临时改窗口大小,只本会话
// 生效,不改配置文件。sys_tokens/tools_tokens/history_tokens 由调用方在会话
// 现场按统一口径(agent/context.hpp)算好(裸敲才用得上,带参数分支忽略),
// 缓存命中/窗口/实测占用都从 context_tracker 拿。cache_epoch 是 loop 的
// 前缀记账序号(agent/prefix.hpp),有实测 usage 时多打一行前缀缓存账。
// main_profile(可空):当前 loop 实际吃到的运行策略,非空时多打一行输出
// 上限与来源(规格根因一:"本轮上限"看得见,unset 也说破)。
// /context 的分层占用与预算报告(第四期,规格"/context"节):由会话现场
// 收集——视图各层的枚数与字节、ContextBudgetPlan 总账、最近一次 compact
// 的台账。字段全可选/零值安全,没有就不打那一行。
struct ContextLayersReport {
    std::size_t inline_full_results = 0;      // 视图里全文的结果枚数(L0)
    std::size_t artifact_previews = 0;        // L1 预览枚数
    std::size_t reclaimable_bytes = 0;        // 结构压缩最近一次请求省下的字节
    std::optional<lubancode::agent::ContextBudgetPlan> budget;
    // 最近一次 compact:"cheap:m · 62k→18k · 3.2s · 校验通过";空 = 没压过。
    std::string last_compact_line;
};

// 动态工具 PromptCache 守恒单 P0(§十三):/context 的 deferred_tool_mode
// 展示位。enabled 对应 tools::DeferredToolModeLabel(disabled/legacy_expand);
// pending/total 是"待检索/全部延迟工具"枚数,由 RunContextCommand 现场扫
// registry 算。P1 起 mode_label 带 proxy 档;P3 起 native 档的提示行按
// mode_label=="native_reference" 分档。
struct DeferredToolModeSummary {
    bool enabled = false;
    // 动态工具 P1:模式标签(DeferredToolModeLabel 的产物);proxy/native/
    // legacy 的提示行按它分档。
    std::string mode_label;
    std::size_t pending = 0;
    std::size_t total = 0;
};

// /context 的会话事实(V3-REAL-03/07/08/A02):装配层一并递进来——v3 判定、
// 最近一次请求的冻结预算(loop 请求定形时刷新)、v3 结果仓统计。预算空指针
// = 本会话尚未发请求(卡片明说,不拿配置现算冒充);统计 absent = v2 会话
// 或 v3 结果仓未开(T17:旧 ContextArtifactStore 口径已退役,不再有
// fallback 统计行)。
struct ContextSessionFacts {
    bool v3_session = false;
    const lubancode::runtime::PreRequestBudget* last_request_budget = nullptr;
    bool has_result_store_stats = false;
    std::size_t result_store_results = 0;
    std::uint64_t result_store_bytes = 0;
};

// usage_ledger(可空,模型分工第一期):分角色 usage 台账,非空时列一节
// "模型调用分角色账"——普通 turn 归 normal,压缩/抽取/标题归 cheap,
// 回退另有留痕(规格"路由看得见")。roles_table(可空,问题 6):三角色
// 有效路由,非空时账目固定列全 cheap/normal/lao,零调用角色写明"本场
// 未触发 + 默认职责",回落关系与 /model roles 同一份 source 口径。
void HandleContextCommand(const std::string& args, lubancode::cli::ContextTracker& context_tracker,
                           std::size_t sys_tokens, std::size_t tools_tokens, std::size_t history_tokens,
                           const lubancode::cli::Theme& theme, int cache_epoch = 1,
                           const lubancode::agent::AgentRuntimeProfile* main_profile = nullptr,
                           const lubancode::agent::ModelUsageLedger* usage_ledger = nullptr,
                           const ContextLayersReport* layers = nullptr,
                           const lubancode::agent::ModelRouteTable* roles_table = nullptr,
                           int compact_partition_count = 0,
                           const DeferredToolModeSummary* deferred_tool_summary = nullptr,
                           const lubancode::agent::TokenCalibrationStatus* token_calibration = nullptr,
                           const ContextSessionFacts& session_facts = ContextSessionFacts{},
                           const lubancode::cli::ContextBreakdownDetail* breakdown_detail = nullptr);

// ---- /context 的会话现场收集(终端接线收尾单自大类搬出) ------------------
//
// 裸敲才现算三类 token(带参数走切窗口分支,收了也白收)与分层预算账,
// 收完递给上面那只 HandleContextCommand 打印。口径对齐"实际发出的请求",
// token 全按统一口径(agent/context.hpp)折算:系统提示 = 拼装结果 +
// 目录 base_instructions + 魂;工具定义 = 会真进 tools 数组的工具 +
// 延迟索引段;对话历史 = loop.History() 全量。
struct ContextEstimateInputs {
    const lubancode::agent::PromptOptions* prompt_options = nullptr;
    const std::string* model_instructions = nullptr;  // 目录 base_instructions
    const std::string* soul = nullptr;
    lubancode::tools::ToolRegistry* registry = nullptr;
    const std::function<bool(const lubancode::tools::Tool&)>* tool_filter = nullptr;  // 延迟挂载谓词
    bool tool_deferral = false;
    // 动态工具 P1:proxy_reference 开没开(deferred_tool_mode 展示与提示行
    // 按它分档;false = disabled/legacy_expand 两档老口径)。
    bool proxy_reference = false;
    // 动态工具 P3:native_reference 开没开(展示分档;false = 老口径)。
    bool native_reference = false;
    const std::set<std::string>* loaded_tools = nullptr;
    lubancode::agent::Agent* agent = nullptr;  // 活 loop(要能会话路由)
    lubancode::cli::ContextTracker* context_tracker = nullptr;
    const lubancode::agent::ModelUsageLedger* usage_ledger = nullptr;  // 可空
    // 三角色有效路由(问题 6:零调用角色列全 + 回落口径)。可空(单测/
    // 无路由路径,分角色账退回无模型名的裸账)。指向调用方栈上现算的
    // ModelRouterService::Table() 副本,本结构不拥有。
    const lubancode::agent::ModelRouteTable* roles_table = nullptr;
    // 轨迹账本(可空;V3-REAL-03/08/A02):v3 判定与 v3 结果仓统计从它取
    //(与 CompactSessionInputs 同款非 const——v3_main_writer 取用口非
    // const)。空指针 = 无轨迹现场(单测/旧路径),/context 走 v2 口径。
    lubancode::runtime::TrajectorySessionLedger* trajectory = nullptr;
    const std::string* last_compact_line = nullptr;
    // 上下文预算单(§三/§四):带参分支走统一预算入口——身份与目录(超限
    // 校验、写账)从这三样取。可空 = 单测/单发现场,退化为只改 tracker
    // 不写账(裸敲明细分支不用它们)。
    const std::string* active_provider = nullptr;
    const std::string* current_model = nullptr;
    const lubancode::config::ModelCatalog* model_catalog = nullptr;
    // compact_partition_count(§八,Compact 四分区单·阶段 1):/context 展示
    // "compact turn 策略"一行用;0 = 现场没带到(不打那一行)。
    int compact_partition_count = 0;
};
void RunContextCommand(const std::string& args, const ContextEstimateInputs& in,
                       const lubancode::cli::Theme& theme);

// 上下文预算单 §四:恢复预算的裁决 + 应用 + 落账(/resume 与 --continue
// 共用的同一处)。读控制态折出的会话预算,按"本次明确覆盖 > 匹配身份的
// 会话预算 > 当前配置"裁决;套用进 tracker(来路 Resumed,发首个请求前
// 完成,主 Agent 的窗口由发轮前同步点接上),并对落点场写一枚快照
//(applied → source=resumed;回落 → source=initial)。每条路都打一行
// 来源说明,回落不装恢复。control 为空(--continue 没恢复到旧场)时只写
// initial 快照。
void ApplyResumedContextWindow(lubancode::cli::ContextTracker& tracker,
                               lubancode::runtime::TrajectorySessionLedger* trajectory,
                               const lubancode::config::ModelCatalog* model_catalog,
                               const std::string& now_provider, const std::string& now_model,
                               const lubancode::trajectory::ReplayControlState* control,
                               const lubancode::cli::Theme& theme);

// ---- /compact 的会话接线(终端接线收尾单自大类搬出) ----------------------
//
// PreCompact 钩子闸 → cheap 路由 → HandleCompactCommand 正戏 → 分角色
// 记账 + 状态栏短闪 → 落盘基线收缩 + compact_v2 事件追加(goal/loop
// snapshot 由会话补)→ PostCompact/SessionStart 审计钩子。

// 压缩滞回的会话活账(P1-1 连环压缩):由会话控制器持有,随材料包递进
// TryRunCompact。上次压缩收口(成功换账、反涨拒收或失败收场都算)时的
// 压力口径估算记在 last_post_tokens;下次触发先问 ShouldSkipCompact-
// ForHysteresis——新增不足滞回带就不压,同一 turn 无进展不得连压。
// map_path_held(compact 切分劈开工具原子组单 §2.2):map 防线拒收一次后
// 挂起,本会话自动压缩不再立刻重试 map 路(真机事故:拒收 → 原史重发 →
// 预检再爆 → 再拒,死循环);手动 /compact 不受限,成功换账即解旗。
// AR-10(采用门禁核完整主请求):v3 compact 采用门禁的主请求固定事实——
// 与 loop 实发请求同一来源的最终 system 与工具定义(/context 的现场收集
// 口径)。快照的可变半边(新摘要 + 保留尾部)由运行时递出;这份固定半边
// 在接线层取,运行时不重复解释(跨组接口:FD-02 的最终出站快照在
// session_commands 消费,不再生一套容量真值)。
struct MainRequestFacts {
    // 最终 system(叠层次序与 loop 拼请求一致:基座 + 延迟索引段 + 模型
    // 目录指令 + 魂)。空串 = 没拼出来,评估口回退账本根 system。
    std::string system;
    // 会真进 tools 数组的工具定义(暴露谓词过滤后):{name, description,
    // input_schema} 三键,与 BuildRequestSnapshotJson 的 tools 元素同形。
    nlohmann::json tools = nlohmann::json::array();
};

struct CompactHysteresis {
    bool armed = false;                 // 本场是否已有一次压缩收口
    std::size_t last_post_tokens = 0;   // 上次收口时的压力口径估算
    bool map_path_held = false;         // map 防线拒收后的滞回旗(自动路专用)
    // ---- T12-D(V3-GAP-07):provider 确认输入超窗后的溢出门 ----
    // provider 报 context_overflow → 当场收一次压缩(reason=context_
    // overflow);压不动就置位本门——此后 goal 自动续轮不得开新 iteration
    //(那只会把同一份超限请求原样重发)。解除只有一条路:compact applied
    //(收益校验保证严格变小)或换场重建。用户显式输入不受此门(发轮前
    // 的 ShouldAutoCompact/pre-send 门照常把关)。
    bool overflow_held = false;
    std::string overflow_reason;  // 当次压缩收不了场的稳定原因(诊断/展示)
};
struct CompactSessionInputs {
    lubancode::agent::Agent* agent = nullptr;
    const lubancode::cli::Theme* theme = nullptr;
    bool spinner_enabled = false;
    int* session_compact_epoch = nullptr;          // 本场第几次压缩(递给正戏)
    std::string* last_compact_line = nullptr;      // /context 的台账行(写出)
    // 压缩滞回活账(可空 = 单测/无状态场景,不设防)。
    CompactHysteresis* hysteresis = nullptr;
    lubancode::cli::ContextTracker* context_tracker = nullptr;
    // AR-10(采用门禁核完整主请求):主请求固定事实的取用口——每次压缩
    // 现场取(工具表/叠层可能刚变)。v3 分支把它铸进 RunV3CompactInput
    // ::main_request_budget 的闭包,采用门禁据此核"完整主请求"而不是
    // bytes/4 的部分请求。空 = 该装配没有这份事实(单测/未接线路径),
    // 门禁走旧结构尺,行为一字不变。
    std::function<lubancode::app::MainRequestFacts()> main_request_facts;
    // 压缩参数现场收集(compact 的窗口预算/守恒校验材料)。BuildCompactOptions
    // 的现算(路由声明/目录条目/活动待办守恒)全在里面。
    std::function<lubancode::agent::CompactOptions()> build_compact_options;
    // PostCompact/SessionStart 审计钩子的会话级发射口。
    std::function<void(lubancode::hooks::HookEvent, nlohmann::json, const std::string&)> emit_session_hook;
    // 压缩路由:cheap 角色的 backend + route(会话侧的 ModelRouterService)。
    std::function<lubancode::app::ModelRouterService::Routed()> route_compact;
    // 修理路由(cheap 失败回退 normal 的那只)。
    std::function<lubancode::app::ModelRouterService::Routed()> route_repair;
    // normal 回退的落点(cheap 跨 provider 拿不到时的主 backend)。
    lubancode::api::Backend* normal_backend = nullptr;
    // 会话当前模型(判"配了独立 cheap 路由"用)。
    const std::string* current_model = nullptr;
    // 分角色记账(压缩用了谁)。
    std::function<void(lubancode::agent::ModelRole, const lubancode::agent::ModelRoute&,
                       const lubancode::agent::BackgroundCallAccounting&)>
        record_usage;
    // 回退留痕(cheap -> normal 的台账)。
    std::function<void(lubancode::agent::TaskKind kind, lubancode::agent::ModelRole from,
                       lubancode::agent::ModelRole to, const std::string& reason)>
        record_fallback;
    // 轨迹账本:compact 走 typed 状态机(compact.requested/applied/failed
    // 落 Journal)。空 = 单测/无账场景(只压不记账)。
    lubancode::runtime::TrajectorySessionLedger* trajectory = nullptr;
    // Token 账本单 A1:主会话的 wire 名(compact 子请求旁路桥的 identity;
    // 主 turn 桥的 ctx.trajectory_wire 同源)。trajectory 空 时不用。
    std::string trajectory_wire;
};
void RunCompactCommand(const std::string& args, const CompactSessionInputs& in);

// 自动(外层用户消息前)与 mid-turn(工具循环边界)压缩共用的一条路
//(终端接线收尾单自大类搬出):压缩 → 校验 → 换历史 → 落盘事件 → 报数。
// 返回 true = 压缩成功。正戏(HandleCompactCommand)之外还有 PreCompact
// auto 闸、cheap 失败回退 normal 修一次、分层压缩与 v2 事件。
// reason(T12-D,可空):v3 分支 compact.requested 的触发因;空 = 按旧口径
// (midturn ? pre_send_overflow : threshold)。递 "context_overflow" 的
// 是 provider 确认输入超窗的恢复路(HandleContextPressure 的 SendOverflow
// 相)——收不了场时挂 CompactHysteresis 溢出门。
bool TryRunCompact(bool midturn, const CompactSessionInputs& in,
                   const std::string& reason = std::string());

// 唤醒识死的小账本(主会话输出预留占坑单 §4.3):预检反复走应急支
//(封顶后仍装不下、收窄放行 + 收尾交代)的会话,历史真满——后台子代理
// 完成回流不再自动另起一轮,否则新 Run 再爆再注收尾交代,模型只写交接
// 不干活,死循环(事故单 §一的第三环)。计数只在"整轮收口时一次应急
// 都没走过"才清零——应急步之前也有 PreRequest 压力通报,按通报清零
// 永远攒不到阈值。用户显式输入照常开轮,不受这道闸影响。
struct ContextExhaustionGate {
    // 连续几次应急放行后暂停自动续轮(§4.3 建议 2:一次可能是偶发,
    // 两次就是历史真满)。
    static constexpr int kHoldThreshold = 2;

    // 预检压力回调(与 HandleContextPressure 同源):只认
    // PreflightExceeded + reserve_clamped(应急放行)这一种。
    void NotePressure(const lubancode::agent::ContextPressure& pressure) {
        if (pressure.phase == lubancode::agent::ContextPressure::Phase::PreflightExceeded &&
            pressure.reserve_clamped) {
            ++consecutive_releases_;
            turn_had_release_ = true;
        }
    }

    // 一轮收口(RunSessionTurn 尾):本轮没走过应急才算健康,清零并允许
    // 重播通知;走过则保留累计,等 /compact 压掉历史或新会话后再清。
    void NoteTurnFinished() {
        if (!turn_had_release_) {
            consecutive_releases_ = 0;
            notice_shown_ = false;
        }
        turn_had_release_ = false;
    }

    // 是否暂停后台回流的自动续轮(上下文将尽的"待死"态)。
    bool ShouldHoldAutoReflow() const { return consecutive_releases_ >= kHoldThreshold; }

    // 通知只打一道(计数清零前不重播);返回 true = 这一遭该打。
    bool ConsumeNotice() {
        if (notice_shown_) {
            return false;
        }
        notice_shown_ = true;
        return true;
    }

private:
    int consecutive_releases_ = 0;
    bool turn_had_release_ = false;
    bool notice_shown_ = false;
};

// AgentLoop 每次模型请求前的压力通报接线:PreRequest 安全点撞线就
// mid-turn 收一次历史;HardTrim 真丢了东西就显式告警,不静默降级。
void HandleContextPressure(const lubancode::agent::ContextPressure& pressure, const CompactSessionInputs& in);


// /compact 命令的结果:applied = 压缩是否生效换账(P0-6 起 compact 的
// 持久账只有 trajectory 的 compact.applied,旧 compact_v2 事件行随
// SessionStore 删除)。before/after tokens 用统一估算口径;manifest_* 是
// 摘要 manifest 里守住的目标数,供成功提示带一句"保留了几条约束/待办"。
struct CompactCommandResult {
    bool applied = false;
    std::size_t before_tokens = 0;
    std::size_t after_tokens = 0;
    std::size_t manifest_constraints = 0;
    std::size_t manifest_open_items = 0;
};

// /compact 命令:分层压缩(装得下单次摘要;装不下按 episode 分块 map、
// 归并 reduce),顶替掉中间那段老对话,热区按 token 预算保留。backend 由
// 调用方按 ModelRouterService 的 Compact 路由取(可能是会话裸 backend,也
// 可能是跨 provider 的另一只 client)——CompactHierarchical() 自己把
// route.model 写进 request.model、route.effort 带上。args 是 /compact 的
// 重点文本(或 --dry-run);compact_epoch 进出两头用:进 = 本场已压过几次,
// 出 = 本次压完的序号(写进 v2 事件);options 携带窗口预算与必须守恒的
// 待办;accounting 非空时收回本次压缩的 usage/时长(分角色记账)。
// 压缩模型窗口装不下(分块也救不了)时明确拒绝、不静默截史;manifest
// 校验不过同样旧 history 不动。
CompactCommandResult HandleCompactCommand(const std::string& args, lubancode::agent::Agent& loop,
                                          lubancode::api::Backend& raw_backend,
                                          const lubancode::agent::ModelRoute& compact_route,
                                          const lubancode::cli::Theme& theme, bool spinner_enabled,
                                          const lubancode::agent::CompactOptions& options, int& compact_epoch,
                                          lubancode::agent::BackgroundCallAccounting* accounting = nullptr);

// P0-2:数据源换 workspace 可重建索引(经账本;默认只列当前 workspace,
// all 扫全部,archived 是归档只读入口)。
void PrintSessionsCommand(const lubancode::runtime::TrajectorySessionLedger* ledger,
                          const std::string& args);

// ---------------------------------------------------------------------------
// 归档与永久删除(会话管理器单第四、五步)。搬与删全经
// trajectory 的 SessionAdminOutcome 自由函数——这里是接活的人:解析引用、
// 列重名、走确认屏、报结果,不直接碰 filesystem。
// ---------------------------------------------------------------------------

// 引用解析 + 消歧的共用壳:candidates 出自 workspace 会话索引,消歧走
// tools::ResolveSessionRef;重名列短 id 叫用户点明,绝不猜一场。命中唯一
// 时填 out_id/out_title。返回 false = 没解出(人话已打好,调用方直接印)。
// include_archived 版
// 连归档场一起列候选(unarchive 的目标恰是归档场)。
bool ResolveSessionReference(const std::filesystem::path& workspaces_root, const std::string& ref,
                             const std::function<std::string()>& stdin_line, bool include_archived,
                             std::string& out_id, std::string& out_title, std::string& out_message,
                             bool& ambiguous);

// 顶层 `lubancode archive <SESSION>` / `unarchive <SESSION>` /
// `delete <SESSION> [--force]` 的执行体。stdin_line:读一行输入的回调
// (确认屏用;null = 非交互,delete 一律按缺确认拒绝)。force 只 delete 认。
// 返回进程退出码(0 = 成功)。
int HandleSessionManagementCommand(const std::filesystem::path& workspaces_root, int kind,
                                   const std::string& ref, bool force, const lubancode::cli::Theme& theme,
                                   const std::function<std::string()>& stdin_line);

// 会话内 /archive:只归档当前会话。先经 lifecycle 刷盘收柄再搬,成功后
// 调用方退场(返回 true = 该退出交互会话)。
bool ArchiveCurrentSession(lubancode::runtime::TrajectorySessionLedger* ledger,
                           const lubancode::cli::Theme& theme);

// 会话内 /delete:只删当前会话。回合在跑/工具在飞/审批悬着时拒绝
// (调用方先验);闲下来后走确认屏,再关柄、删文件。返回 true = 该退出。
bool DeleteCurrentSession(lubancode::runtime::TrajectorySessionLedger* ledger,
                          const lubancode::cli::Theme& theme, const std::string& title,
                          const std::string& cwd, const std::function<std::string()>& stdin_line);


// /resume 裸敲的弹选结果,三态分开(beta.1 反弹一:用户取消与弹不出
// 面板混作同一个 nullopt,Esc 后被 fallback 误恢复最近一场):
//   - Picked:用户 Enter 选中,session_id 有效,走 resume 七步;
//   - Cancelled:用户 Esc/Ctrl+C/EOF 主动退出——原地不动,不封场、不建
//     场、不发请求,调用方就此返回;
//   - Unavailable:面板开不了(非交互终端/没数据/查询失败)——调用方按
//     旧口径 fallback 最近一场(--continue 同款语义)或按空处理。
struct ResumeTargetChoice {
    enum class Outcome { Picked, Cancelled, Unavailable };
    Outcome outcome = Outcome::Unavailable;
    std::string session_id;  // Picked 时有效
    bool picked() const { return outcome == Outcome::Picked; }
    bool cancelled() const { return outcome == Outcome::Cancelled; }
};

// /resume 裸敲:全屏选择器。Enter 回选中的 id;Esc 三态分流见上。
ResumeTargetChoice PromptResumeTarget(const lubancode::runtime::TrajectorySessionLedger* ledger,
                                      const lubancode::cli::Theme& theme);


// (P0-6:旧 SessionStore 的 ResumeSession/HandleExportCommand 已删;
// /resume 走 trajectory 的 resume-as-new 七步,/export 走 ReplayState
// 折叠投影——两条新路都在本文件分派位里。旧声明的长注释随之退场。)

// ---------------------------------------------------------------------------
// 会话命令的窄状态:handler 只借引用干活,不拥有会话资源。
// ---------------------------------------------------------------------------

// /clear /title /resume 共用的会话侧状态。全部借用:会话
// (InteractiveSession)在命令执行期间保证存活。
struct SessionCommandState {
    std::function<void(bool)> rebuild_loop;  // /clear 传 false = 丢历史重建
    lubancode::agent::Agent& loop;        // /compact 用
    int& compact_epoch;                       // 压缩序号(/compact 进出两头用)
    std::string& title;
    std::string& start_ts;                   // /clear 翻新会话 id 时间戳
    std::function<void()> on_session_restarted;  // /clear 善后(project memory 源)
    std::function<void(const std::string&)> on_title_changed;  // peer 名册改名,可空
    // resume 搬房后的善后(参数 = 搬房原因,进宿主目录通知与轨迹账)。
    std::function<void(const std::string& reason)> sync_worktree_directory;
    // /clear 的子代理清场(0.28.x):停掉全部后台任务、把未送达的介入消息
    // 报给人看——面板规格"清场不能无声遗失"的一条。可空(单测不接)。
    std::function<void()> on_agents_cleanup;
    lubancode::cli::WorktreeSession* worktree_session = nullptr;  // 可空
    const std::string& wire_str;
    const std::shared_ptr<std::string>& current_model;
    // hooks 框架:/resume 成功后回调(SessionStart source=resume 的发射口,
    // 会话层接)。可空(单测不接)。
    std::function<void()> on_resumed;
};

// (P0-6:HandleClearCommand/HandleTitleCommand/HandleResumeCommand 的旧
// 存档实现已删——/clear /title /resume 的现行路都在本文件分派位里,
// 分别走 trajectory 的新场、control.title.changed 与 resume-as-new 七步;
// 旧存档字段 store/persisted_count/meta/title_pending/store_broken/
// sessions_dir 与 queue/mode/think 恢复回调一并退场。)

// ---------------------------------------------------------------------------
// 会话域窄材料(HC-06 第三小批:Session/Workflow 宽域收束)。按查询/运行/
// 生命周期三面拆开——handler 只见自己那面的材料,不再摸整束会话上下文。
// 全借用(指针/引用/回调),会话控制器在绑定期一次配齐;字段名与旧
// SlashDispatchContext 同名同型,分派位行为一字未改。
// ---------------------------------------------------------------------------

// 查询面:/context 与 /context-window。现场收集 token 估算与面板校验,
// 只读会话真值(改窗口/effort 经 tracker 与 current_think 的既有口,不是
// 这里的职责)。
struct SessionQueryContext {
    lubancode::config::Config* config = nullptr;
    const lubancode::cli::Theme* theme = nullptr;
    const lubancode::config::ModelCatalog* model_catalog = nullptr;
    std::string* active_provider = nullptr;
    std::shared_ptr<std::string> current_model;
    std::shared_ptr<std::string> current_think;
    std::shared_ptr<lubancode::api::ReasoningHistoryMode> current_think_history;
    std::shared_ptr<std::string> current_model_instructions;
    std::shared_ptr<std::string> current_soul;
    lubancode::runtime::SessionSoulSnapshot* soul_session = nullptr;
    lubancode::cli::ContextTracker* context_tracker = nullptr;
    lubancode::app::ModelRouterService* model_router = nullptr;
    lubancode::tools::ToolRegistry* registry = nullptr;
    const std::shared_ptr<std::set<std::string>>* loaded_tools = nullptr;
    const std::function<bool(const lubancode::tools::Tool&)>* main_tool_filter = nullptr;
    bool main_deferral = false;
    bool main_proxy_reference = false;
    bool main_native_reference = false;
    lubancode::agent::Agent* main_agent = nullptr;
    std::string* last_compact_line = nullptr;  // /context 的最近一次 compact 台账
    lubancode::agent::PromptOptions* prompt_options = nullptr;
    lubancode::runtime::TrajectorySessionLedger* trajectory = nullptr;
    // effort 落定后的皮上刷新(/context-window 保存时)。
    std::function<void()> sync_request_policy;
};

// 运行面:/compact 的接线材料与 /record 的录制接线器。
struct SessionRunContext {
    const lubancode::cli::Theme* theme = nullptr;
    class RecordSessionWiring* record_wiring = nullptr;  // /record(可空 = 没接录制)
    std::function<CompactSessionInputs()> make_compact_inputs;
};

// 生命周期面:/clear /sessions /archive /delete /resume /export /title
// /exit /help 与 /plan(正戏在 Plan 接线器,这里只递参数)。
struct SessionLifecycleContext {
    lubancode::config::Config* config = nullptr;
    const lubancode::cli::Theme* theme = nullptr;
    const lubancode::config::ModelCatalog* model_catalog = nullptr;
    bool spinner_enabled = false;
    std::string* active_provider = nullptr;
    std::shared_ptr<std::string> current_model;
    lubancode::agent::Agent* main_agent = nullptr;
    lubancode::tools::AgentTool* agent_tool = nullptr;  // 会话级 agent 工具(可空)
    lubancode::cli::ContextTracker* context_tracker = nullptr;
    lubancode::app::ModelRouterService* model_router = nullptr;
    lubancode::runtime::SessionRuntime* session_runtime = nullptr;  // 模式档/thread id
    lubancode::runtime::TrajectorySessionLedger* trajectory = nullptr;
    std::string* session_title = nullptr;
    std::string* last_compact_line = nullptr;
    lubancode::cli::WorktreeSession* worktree_session = nullptr;
    // /resume 的会话魂恢复口(§5.3):换场即换魂。
    std::function<void(const std::optional<lubancode::runtime::SessionSoulSnapshot>&)> adopt_resumed_soul;
    std::function<SessionCommandState()> make_session_command_state;
    // /plan、/persistent、/btw、/fork 的分派位:正戏在接线器/控制器。
    std::function<CommandFlow(const std::string&)> handle_plan_command;
    std::function<CommandFlow(const std::string&)> handle_persistent_command;
    std::function<CommandFlow(const std::string&)> handle_btw_command;
    std::function<CommandFlow(const std::string&)> handle_fork_command;
    std::function<void(lubancode::runtime::CollaborationMode, const std::string&)> switch_collaboration_mode;
    std::function<void()> reset_plan_review;  // /clear /plan off 的悬稿翻篇
};

CommandFlow HandleSlashHelp(const SessionLifecycleContext& ctx,
                            const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashClear(const SessionLifecycleContext& ctx,
                             const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashContext(const SessionQueryContext& ctx,
                               const lubancode::cli::ParsedSlashCommand& parsed);

// ---------------------------------------------------------------------------
// /context-window(ContextWindow交互面板单):同屏调当前模型的窗口预算与
// 思考强度。面板本体在 cli/context_window_panel(纯 core + TTY 宿主);
// 这里是分派位与应用校验。第一版只改当前会话、当前主模型,不写任何
// 持久化配置;窗口走 /context 同一只 tracker,effort 走 /think 同一只
// current_think,下一份请求经 sync_request_policy 生效。
// ---------------------------------------------------------------------------

// 面板确认后的选择(值,不是索引;应用前要过 ValidateContextWindow-
// PanelSelection 的重新校验)。
struct ContextWindowPanelSelection {
    bool window_changed = false;
    std::size_t window_tokens = 0;
    bool effort_changed = false;
    std::string effort_value;  // 新 effort;空串 = 未发送参数(Provider default)
};

// 应用校验的结果。error 为 i18n key(拒绝理由),ok 时为空;error_arg*
// 是该 key 的占位参数(model_changed 的身份对),无参 key 留空。
struct ContextWindowPanelValidation {
    bool ok = false;
    std::string error;
    std::string error_arg0;
    std::string error_arg1;
};

// 纯函数(单测钉):面板打开时的模型身份 vs 现在的身份、两项所选值是否
// 仍在最新候选里、关思考是否与 history all 冲突(与 HandleSlashThink 的
// 拦截同一谓词)。全过才允许应用——两项一起校验,不留半笔状态。
ContextWindowPanelValidation ValidateContextWindowPanelSelection(
    const std::string& opened_provider, const std::string& opened_model,
    const std::string& now_provider, const std::string& now_model,
    const lubancode::cli::ContextWindowCandidates& window_now,
    const lubancode::cli::ThinkEffortCapability& effort_now,
    const lubancode::config::ModelCatalogEntry* entry_now,
    lubancode::api::ReasoningHistoryMode think_history,
    const ContextWindowPanelSelection& selection);

CommandFlow HandleSlashContextWindow(const SessionQueryContext& ctx,
                                     const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashCompact(const SessionRunContext& ctx,
                               const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashRecord(const SessionRunContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashSessions(const SessionLifecycleContext& ctx,
                                const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashArchive(const SessionLifecycleContext& ctx,
                               const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashDelete(const SessionLifecycleContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashResume(const SessionLifecycleContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashExport(const SessionLifecycleContext& ctx,
                              const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashTitle(const SessionLifecycleContext& ctx,
                             const lubancode::cli::ParsedSlashCommand& parsed);
CommandFlow HandleSlashExit(const SessionLifecycleContext& ctx,
                            const lubancode::cli::ParsedSlashCommand& parsed);

}  // namespace lubancode::app
