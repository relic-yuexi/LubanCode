// Agent(骨架拆解批四:从 loop.hpp 自立门户)。一台引擎加一张皮:皮 =
// AgentProfile,身份与请求策略全在皮上;环境接线(inbox、压力钩、发号器)
// 收进 AgentWiring;上下文管理(双历史/前缀账/sticky/压缩台账/artifact)
// 在 ContextManager。loop.hpp 只剩轮次推进器的家当(Callbacks、RunOutcome、
// AgentLoop、RunOneTool)。
//
// 门(病十二的收口):构造只留 profile 正门一只;兼容门(运行档案+提示、
// 裸参)已封——单测与既有调用方一律折成 AgentProfile 进来。构造后的活门
// 分三类,各有其名:
//   - 皮上的活字段:/model、/think 走 SetRequestProfile;/soul 走 SetSoul;
//     模型目录指令走 SetModelInstructions;/worktree 换目录重拼提示走
//     SetSystemPrompt(前缀缓存守恒单 §五 C:仅项目指令作用域真变时走,
//     目录切换本身不重拼——目录更新走宿主追加的目录通知);/context、
//     /model 改窗口走 SetContextWindowTokens。
//   - 接线:SetWiring 一只(inbox/压力钩/发号器整份换)。
//   - 上下文策略:经 context() 直改 ContextManager(压缩开关)。

#pragma once

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "accounting/purpose.hpp"  // RequestPurpose(Token 账本单 A1)
#include "agent/context.hpp"
#include "agent/context_events.hpp"
#include "agent/context_manager.hpp"
#include "agent/loop.hpp"
#include "agent/resolved_prompt_builder.hpp"  // ResolvedPromptBase(Token 账本单 A1)
#include "agent/runtime_profile.hpp"
#include "api/backend.hpp"
#include "api/model_request_recovery.hpp"
#include "api/types.hpp"
#include "tools/registry.hpp"
#include "tools/tool.hpp"

namespace lubancode::agent {

// 跨会话传话(0.25.x)的安全收件点:Run() 的工具循环每次"下一次请求尚未
// 发出"的边界(循环顶)会调一次 inbox;有信就注进 history,再发请求——
// 工具跑着不打断,正文收口后才收。注入规则(纯函数,单测钉):
//   - history 末条是 user(比如刚攒完的 tool_result 消息):把来信的文本块
//     追加到那条消息的末尾(保持 user/assistant 交替,三种 wire 都安全);
//   - 否则(末条是 assistant 等罕见边界):新起一条 user 消息。
// 来信的"来历"由调用方在文本里带清来源标识(不装成用户手敲),这里只管
// 结构;来信绝不会被当成确认、权限或命令——这条路由里根本没有那些口子。
using InboxPoll = std::function<std::optional<api::Message>()>;

// mid-turn 上下文安全点的压力通报回调(形状与语义见 agent/context.hpp 的
// ContextPressure)。
using OnContextPressure = std::function<void(const ContextPressure&)>;

// 系统提示的段落开关(骨架拆解批三·病十裁决):mcp/web/lsp/platforms 四段
// 从前只在主循环的 AssembleSystemPrompt 里按配置拼,子代理走 BuildSystemPrompt
// 薄壳不传——子代理天生缺这四段,无文档说是设计还是疏漏。裁决:补,写明补
// ——四段开关写进皮(显式声明),子代理默认与主代理同段;真要少的皮显式
// 关。皮上写不出的差别,就是还没想清的差别。
struct PromptSectionSwitches {
    bool mcp = true;   // features/mcp.md 段
    bool web = true;   // features/web.md 段
    bool lsp = true;   // features/lsp.md 段
    std::string wire;  // platforms/<wire>.md 段;空 = 不注平台段
};

// Agent 的完整装配档案(皮)。宿主只需换这份数据,便能得到 main、Explore、
// general-purpose 或 workflow agent;不靠继承分叉实现。
struct AgentProfile {
    std::string provider;
    // 请求档案:model/effort/reasoning 只此一份(批四·病十一其一:运行档案
    // 不再另存 model,请求整形归 RequestProfile,运行档案只管预算)。
    api::RequestProfile request;
    // 运行策略:输出/上下文预算、窗口、步数、length 续跑次数。
    AgentRuntimeProfile runtime;
    std::string system_prompt;
    // 病十:四段开关随皮走。main 的皮按实际配置填(config.mcp_servers/
    // search/lsp_servers/wire);子代理的皮从 main 派生时同段拷贝;旧调用
    // 方不填就是缺省全开(裁决:补)。
    PromptSectionSwitches prompt_sections;

    // ---- 批四·病十一其三:五层请求改写后端退役,会话级请求策略归位皮上。
    // 从前 Model/Think/ModelInstructions/SoulOverlay/DeferredIndex 五只
    // Backend 包装层在传输侧现拼请求(model 换字、effort 覆盖、system 追
    // 段);现在全部在 Agent 拼请求的那一步就地生效,指纹与 cache epoch 的
    // 账也从此看得见这些改动(从前在指纹算完之后才改,账是瞎的)。----
    // 模型目录(models.json)base_instructions 的原文,随 /model 换;空 =
    // 不注。注入位置:延迟索引段之后、魂之前。
    std::string model_instructions;
    // 魂(SOUL.md / souls/)的原文,随 /soul 换;空 = 不注,注入时剥注释。
    // 永远压轴(system 的最后一段)。
    // Soul 会话冻结单 P0:这份 soul 自本会话首请求锁定后即快照,SetSoul
    // 不再能改写(§5.1 锁定边界);名称随行(manifest.soul.name 用)。
    std::string soul;
    std::string soul_name;  // "default"/"off"/具名;空按 "default" 展示
    // tool_search 的延迟工具索引段(活口):逐请求现查——tool_search 命中
    // 会在一次 Run() 中途改变 loaded 集合,下一份请求的索引段就得跟着变。
    // 空 = 不注。
    std::function<std::string()> deferred_index_provider;
    // 会话级 prompt_cache_key 的活口:逐请求现查(/clear 换新场后 id 跟着换)。
    // 空函数或返回空串 = 不发。子代理不继承,前缀与主会话不同,不共用分组。
    std::function<std::string()> prompt_cache_key_provider;

    // ---- 病十三的方向:工具可见性策略写进皮(实例仓与策略分家的第一步)。
    // 谓词不放行的工具不进请求的 tools 数组;模型调了"注册表里查得到、
    // 谓词不放行"的工具时,回 filter_denial 的文案(空 = "尚未挂载"的
    // 默认说法)。谓词由装配层注入(按 loaded 集合/角色过滤),AgentLoop
    // 自己不懂什么叫"延迟"。----
    // 动态工具 PromptCache 守恒单 P2(§8.2)起这只谓词易名为暴露策略
    //(ToolExposurePolicy):决定会话起手放哪些固定定义进 tools 数组,
    // 会话内必须恒定——goal_checkpoint/loop_control 一类条件工具的定义
    // 常驻,不随轮次进出(暴露面一抖,tools hash 断,前缀缓存跟着断)。
    // 会话级条件(features 开没开、角色 allow/deny、注册了没)可以进来;
    // 逐轮变化的生命周期状态不行,那归下面的 tool_turn_gate。
    std::function<bool(const tools::Tool&)> tool_filter;
    std::string tool_filter_denial;

    // ---- Token 账本单 A1(事实接线) ----
    // 这份 Agent 实例对应的请求用途:main_turn/subagent_turn/workflow_node/
    // …(§6.2 十二值枚举)。装配层按调用场合显式设(主会话/AgentTool 子
    // 代理/workflow agent 节点各自的构造点);默认 MainTurn 是主会话的
    // 真实值,不是"漏填的占位"。
    accounting::RequestPurpose purpose = accounting::RequestPurpose::MainTurn;
    // ResolvedPromptBuilder 的底账(§6.4):装配层用 BuildResolvedPromptBase
    // 替代裸调 AssembleSystemPrompt 时才有值,连同 system_prompt 一并从
    // 同一次拼装产出。空 = 这份皮的系统提示未接 ResolvedPromptBuilder
    //(旧调用方/未迁移路径),AgentLoop 落 model.request.prepared 时不带
    // manifest,文本组装退回原 With* 三连,行为与接线前逐字节一致。
    std::optional<ResolvedPromptBase> resolved_prompt_base;

    // ---- 动态工具 PromptCache 守恒单 P1(通用 ProxyReference)-------------
    // 代理引用三件套。空 resolver = 不做代理规范化(Disabled/LegacyExpand
    // 旧路,行为与从前一字不差);设了之后 AgentLoop 收到 name=="tool_invoke"
    // 的调用先解引用,只对真实目标走一次 RunOneTool(单子 §6.1)。
    // resolver 与 ledger 按代理侧绑定:main 一只、子代理侧一只,账不互通
    //(父亲的 ref 不给儿子当通行牌,单子 §5.5)。
    std::shared_ptr<tools::DeferredToolResolver> tool_ref_resolver;
    // 执行资格判(单子 §5.5 链里的"effective role/tool policy allows
    // target"):只对经 tool_invoke 解引用来的调用生效——直接按名调用仍走
    // 上面的 tool_filter(延迟工具照旧被拦,不许凭名字穿代理)。空 = 装配
    // 层没另给限制。denial 支持 "稳定码|人话" 两截(同 on_mode_policy 的
    // 口径),装配层在 proxy 模式给 proxy.tool_not_allowed 码。
    std::function<bool(const tools::Tool&)> tool_execution_policy;
    std::string tool_execution_denial;

    // ---- 动态工具 PromptCache 守恒单 P2(条件工具也守恒·§8.2)-------------
    // ToolExecutionPolicy 的生命周期半边:每次调用时现判"这一轮可不可用"
    //(goal iteration 活着?loop tick 在拍上?),直名调用与经 tool_invoke
    // 解引用来的调用同一道闸(RunOneTool 在暴露过滤之后、Plan 闸之前调)。
    // 与 tool_filter 的分工是 P2 的本命:定义常驻保 tools hash,执行资格
    // 另判——不是把开关藏进别处糊弄 hash。轮次变化给模型看的提示走 turn
    // context 尾部的短状态段(装配层拼),那段不是安全边界,硬拦全靠这枚
    // 谓词在调用当口验真实状态。空谓词 = 本 Agent 没有 turn 级条件工具
    //(子代理/单发/旧装配),行为与从前一字不差。denial 支持"稳定码|人话"
    // 两截,装配层给 turn.tool_not_active(单子 §十:等相应轮次或换路径)。
    std::function<bool(const tools::Tool&)> tool_turn_gate;
    std::string tool_turn_gate_denial;

    // ---- 动态工具 PromptCache 守恒单 P3(Claude NativeReference·§7.1)-----
    // 原生延迟声明:真时 BuildToolDefinitions 把 deferred() 工具的定义照发
    //(暴露过滤须放行),但标 load_mode=Deferred——anthropic wire 映成
    // defer_loading:true,provider 把这批定义排除在缓存前缀外,发现/调用
    // 都不断前缀;模型经服务端工具搜索发现后直接按名调用真实工具,本地照
    // 走 RunOneTool 正门(暴露过滤之外的一切闸都照过)。配套的服务端搜索
    // 声明在 request.server_tool_search(随请求档案走,/model 切档即随换)。
    // 假 = 本 Agent 不走原生路(Disabled/LegacyExpand/ProxyReference 行为
    // 与从前一字不差)。
    bool native_deferred_tools = false;
    // 工具入参宽松兜底(坏 JSON 修补 + 执行前顶层 schema 浅检与数字串宽容转换):
    // CLI/单发/网关等终端宿主默认开;LubanCore SDK 会话显式关掉,保留确定性
    // 非启发式入参契约(Action 钩子原样观测/改写,工具自验入参)。
    bool lenient_tool_input = true;
};

// 环境接线(批四·病十二:接线类的门收成一只)。这些都是"宿主把外面的
// 世界接进引擎"的钩子,不是皮上的策略:换皮不该动它们,所以单独一份、
// 单独一道门。
struct AgentWiring {
    // 跨会话收件点(见 InboxPoll 注释):空 = 没有来信要收,行为跟从前一致。
    InboxPoll inbox;
    // 上下文压力通报(PreRequest 评估与 hard trim 之后各来一次):回调里
    // 可以安全地做一次语义压缩并 ReplaceHistory。空 = 不通报,安全网照旧
    // 只是没人听见。
    OnContextPressure on_context_pressure;
    // execution_id 发号口:装配层(接了 Runtime 的会话)把它指到
    // IdAuthority::NextItemId 上——execution_id 与 Runtime item id 同源,
    // 不另开计数器。空 = 旧路兜底 "exec-N"(仅单测/未接 Runtime 的会话)。
    std::function<std::string()> execution_id_issuer;
    // Soul 会话冻结单 P0(§5.1):首个请求准备一开始,AgentLoop 调
    // Agent::LockSessionSoul,首次从假翻真的那一刻回调这里——宿主在
    // 主线程上串行置位会话快照的 locked 并持久化 blob,随后才允许发送。
    // 空 = 没接宿主的会话(单测/旁路)只锁自己的标志,零行为外溢。
    std::function<void()> on_session_soul_locked;
    // Internal host admission immediately before each AgentLoop send attempt,
    // including retries: after prepared, before committed budget/sent facts.
    // Capture the original initiating execution scope and recheck every call;
    // never substitute the current reader/caller or cache an earlier allow.
    // Failure text stays private; the loop emits only its fixed failure code.
    // Empty preserves trusted-local behavior. Other model-send paths are not
    // covered. Host captures must outlive Run; do not reenter or mutate Agent.
    std::function<std::expected<void, std::string>(const api::Request&, const api::ModelRequestAttempt&)>
        on_model_send_gate;
};

class Agent {
public:
    // 正门(唯一构造):吃一份 AgentProfile——身份(provider)、请求档案
    //(model/effort/reasoning)、运行策略(输出/上下文预算、窗口、步数、
    // length 续跑)、系统提示、段落开关、请求策略叠层与工具可见性全从这
    // 一份来。main、general-purpose 子代理、后台子代理、单发模式各自声明
    // 覆盖什么,其余继承,不再一串易漏的裸参数。
    Agent(api::Backend& backend, tools::ToolRegistry& registry, AgentProfile profile);

    const std::string& provider() const { return profile_.provider; }
    const api::RequestProfile& request_profile() const { return profile_.request; }
    // /model、/think 的会话级同步:整份请求档案换(model 归这一份,批四·
    // 病十一其一——不再有"运行档案里的 model 手工 if 同步"那条暗道)。
    void SetRequestProfile(api::RequestProfile request) { profile_.request = std::move(request); }
    // 模型目录 base_instructions 的会话级同步(/model 切目录内模型时随换)。
    void SetModelInstructions(std::string instructions) { profile_.model_instructions = std::move(instructions); }
    // 魂的会话级同步。Soul 会话冻结单 P0:只在尚未锁定(首请求还没
    // 准备)时生效;锁定后返回 false 且一字不动——通用策略同步
    //(SyncAgentRequestPolicy 一族)不得覆盖已锁快照,直接编辑 SOUL.md、
    // 切换名字、热重载插件都绕不过这道闸。
    bool SetSoul(std::string soul) {
        if (soul_locked_) {
            return false;
        }
        profile_.soul = std::move(soul);
        return true;
    }
    // 魂名称的会话级同步(与 SetSoul 同一道锁定闸)。
    bool SetSoulName(std::string name) {
        if (soul_locked_) {
            return false;
        }
        profile_.soul_name = std::move(name);
        return true;
    }
    // 首请求锁定口(AgentLoop 在请求构建点调,幂等):首次翻真时触发
    // wiring.on_session_soul_locked,宿主串行持久化快照。锁定后即使首
    // 请求失败、取消、零输出或结果未知也不解锁,重试沿用快照(§5.1)。
    void LockSessionSoul();
    bool soul_locked() const { return soul_locked_; }
    // 会话换场专用(resume 恢复已提交快照、/clear 重读默认):整份换
    // 名称/正文/锁定态,不受当前锁定挡——旧锁不跨场。与 SetSoul 的分工:
    // SetSoul 是"同一场内的策略同步"(锁定即拒),这是"换场即换魂"。
    void AdoptSessionSoul(std::string name, std::string soul, bool locked) {
        profile_.soul_name = std::move(name);
        profile_.soul = std::move(soul);
        soul_locked_ = locked;
    }
    // 原生延迟声明的会话级同步(动态工具 P3):/model 切到目录未声明
    // deferred_tools 能力的模型时,装配层关掉它——defer_loading 发给不认的
    // 模型是必 400 的空承诺;声明与能力随模型走,不做会话级钉死。
    void SetNativeDeferredTools(bool enabled) { profile_.native_deferred_tools = enabled; }

    // 只读访问:运行期诊断(/context、agent 查看态)要展示"这份 loop 实际
    // 吃到的预算与来源",不再让各处自己猜。
    const AgentRuntimeProfile& runtime_profile() const { return profile_.runtime; }

    // 最近一次物理模型请求的冻结预算快照(V3-REAL-07/08:/context 消费)。
    // 每次请求定形(覆盖/应急/降级之后、上 wire 之前)刷新;has=false 表示
    // 本会话尚未发过请求——/context 不得拿今天的配置现算冒充历史请求。
    const runtime::PreRequestBudget& last_request_budget() const { return last_request_budget_; }
    bool has_request_budget() const { return last_request_budget_set_; }

    // 窗口是运行档案里唯一的活字段(/context、/model 的目录窗口生效口)。
    void SetContextWindowTokens(std::size_t window_tokens) { profile_.runtime.context_window_tokens = window_tokens; }

    // 系统提示的会话级替换口。前缀缓存守恒单之后,/worktree 一类目录切换
    // 不再走这里(目录更新由宿主以追加消息通知,system 里的目录字段冻结
    // 为会话启动基线);只有项目指令作用域真变(§五 C)或 /clear 重建这类
    // 明确、可追溯的变更才换系统提示,已有聊天史照留。
    void SetSystemPrompt(std::string system_prompt) { system_prompt_ = std::move(system_prompt); }

    // ---- 接线(病十二:inbox/压力钩/发号器一只门) ----
    const AgentWiring& wiring() const { return wiring_; }
    void SetWiring(AgentWiring wiring) { wiring_ = std::move(wiring); }

    // ---- 上下文策略与台账(病六:上下文管理的手都在 ContextManager) ----
    ContextManager& context() { return context_; }
    const ContextManager& context() const { return context_; }
    int cache_epoch() const { return context_.cache_epoch(); }
    const StructuralCompressionStats& structural_stats() const { return context_.structural_stats(); }
    const ResultViewMemo& result_view_memo() const { return context_.result_view_memo(); }
    const ImageRequestStats& last_image_stats() const { return context_.last_image_stats(); }
    void SetHistoryImagePolicy(HistoryImagePolicy policy,
                               int recent_turns = kDefaultHistoryImageRecentTurns) {
        const int clamped = ClampHistoryImageRecentTurns(recent_turns);
        profile_.runtime.history_image_policy = policy;
        profile_.runtime.history_image_recent_turns = clamped;
        HistoryImageOptions opts = context_.history_image_options();
        opts.policy = policy;
        opts.recent_turns = clamped;
        if (opts.provider_key.empty()) {
            opts.provider_key = profile_.provider;
        }
        context_.set_history_image_options(std::move(opts));
    }

    // 请求级动态上下文(项目记忆召回、运行中子代理名册)。前缀缓存守恒单
    // 第五期起不再塞 system 尾巴——那会让分叉点落在全部旧历史之前,每条
    // 外层用户消息都断一次前缀。现在它随本轮 user 消息进 request_history_
    // 的尾部 TextBlock,发过即钉住,后续请求原样重放;持久 history_ 不收
    // 这块,session/export/compact/记忆抽取都只见用户真输入。空串 = 不追加。
    void SetTurnContext(std::string context) { turn_context_ = std::move(context); }

    // 发一轮用户输入。内部可能会跑好几个来回(工具调用),直到模型给出
    // end_turn(或者别的非 tool_use 的 stop_reason)才返回。历史跨多次
    // Run() 调用保留,下一句问话会带着之前的上下文。
    // cancel 非空且流式/工具执行期间被外部(cli 层的 ESC 监听线程)置位:
    // 半截 assistant 文本(如果已经流出来了)照常攒进历史,末尾附一段打断
    // 标注;工具循环发现自己被打断,已经在执行的那个工具的结果照常入历史、
    // 还没轮到的补一条"未执行"的合成 tool_result(保住 tool_use/tool_result
    // 成对约束,不然下一轮重放历史会被 API 拒绝);两种情况都从 Run() 正常
    // 返回(RunOutcome::cancelled = true),不是 std::unexpected——打断不是错误。
    std::expected<RunOutcome, std::string> Run(const std::string& user_input, const TurnWiring& wiring,
                                                const std::atomic<bool>* cancel = nullptr);

    // 跟字符串入口同义,只是调用方已经把本地图片装进 user_message 了。图片
    // 也须原样入 history,下一轮、重发、会话恢复才能带得上。
    std::expected<RunOutcome, std::string> Run(api::Message user_message, const TurnWiring& wiring,
                                                const std::atomic<bool>* cancel = nullptr);

    // Internal host seam: append only after the durable context admission has
    // committed, then run that same history without admitting the user twice.
    // The host serializes these calls with Run; this does not reset cache epochs.
    void AppendAdmittedMessage(api::Message message) { context_.PushMessage(std::move(message)); }
    std::expected<RunOutcome, std::string> RunAdmittedHistory(const TurnWiring& wiring,
                                                const std::atomic<bool>* cancel = nullptr);

    const std::vector<api::Message>& history() const { return context_.durable_history(); }
    // M6.6:/compact 用。跟 history() 是同一份数据,单独起个大写名字是给
    // 老调用方对账用(名字沿用,签名不动)。
    const std::vector<api::Message>& History() const { return context_.durable_history(); }

    // 构建与主轮实发请求前缀完全同形的只读请求基座(供同 provider+model 的 Fork
    // 缓存复用 /compact 使用):完整对齐 system 叠层、tools(含 native_deferred_tools
    // 的 Deferred 标记)、request profile(model / effort / reasoning /
    // server_tool_search / extra_body / prompt_cache_key)与前 prefix_durable_messages
    // 条请求视图消息(含 SanitizeMessage / TakeStandaloneArchiveHead / 工具图重灌),
    // 不修改任何内部 memo 或 cache epoch。
    api::Request BuildForkedPrefixRequest(std::size_t prefix_durable_messages,
                                          bool preserve_committed_previews = true,
                                          const std::string& tool_artifact_dir = {}) const;

    // M6.6:/compact 压缩完之后,把内部存的完整历史换成压缩后的那份(archive
    // 消息 + 最近一轮完整对话)。agent/compact.cpp 里的 Compact() 本身不碰
    // Agent,只管算出新历史,真正替换由调用方拿到新历史后调这个方法完成。
    // 前缀记账:这是有意改前缀,不装无事发生——ContextManager 显式开新
    // cache epoch(history_compacted),清掉上一份请求的指纹;压缩后第一份
    // 请求就是新 epoch 的冷启动,后续再守追加律。
    void ReplaceHistory(std::vector<api::Message> new_history) {
        context_.ReplaceHistory(std::move(new_history));
        // mid-turn compact 在 Run() 的请求安全点同步换史。本轮动态上下文
        // 不该进 compact/session,却仍须给压缩后的下一次请求看;新 epoch
        // 已经开了,补在最新消息尾部即可,不追改旧请求。
        if (run_active_ && !active_turn_context_.empty()) {
            context_.AppendToLastRequest(api::TextBlock{active_turn_context_});
        }
    }

    // 会话恢复专用换史(动态工具 PromptCache 守恒单 P1·§9.2):与
    // ReplaceHistory 的差别只在 DiscoveryLedger——compact 换史不许动引用账
    //(单子 §9.3"宿主 ledger 不因 compact 丢账"),恢复从盘上读回历史时
    // 才从正式 discovery event(tool_search 的 tool_use/tool_result 对)重建。
    // 旧引用对应的工具未注册或 digest 已变时,记录留账、解析时报
    // unavailable/stale,不把旧 schema 反向注册成可执行工具。
    void RestoreSessionHistory(std::vector<api::Message> restored_history) {
        ReplaceHistory(std::move(restored_history));
        if (profile_.tool_ref_resolver != nullptr) {
            profile_.tool_ref_resolver->RebuildFromHistory(context_.durable_history());
        }
    }

private:
    friend class AgentLoop;

    api::Backend& backend_;
    tools::ToolRegistry& registry_;
    AgentProfile profile_;
    std::string system_prompt_;  // 皮上的活段(作用域变更时换;构造时从 profile 落)
    std::string turn_context_;
    std::string active_turn_context_;        // 只在 Run() 活着时给 mid-turn compact 重注入
    bool run_active_ = false;
    // Soul 会话冻结单 P0:首请求锁定标志(§5.1 锁定边界,见 LockSessionSoul)。
    bool soul_locked_ = false;
    ContextManager context_;
    AgentWiring wiring_;
    runtime::PreRequestBudget last_request_budget_;  // V3-REAL-07/08:最近请求的冻结预算
    bool last_request_budget_set_ = false;

    // 逐枚追踪:批次序号(execution_id 的兜底发号)。装配层接了 Runtime
    // 的会话在 wiring.execution_id_issuer 里换成 IdAuthority 的号——单子
    // 明言不可再造第二只计数器,这里只是没接 Runtime 的旧路(单测)兜底。
    int batch_counter_ = 0;
    std::uint64_t execution_counter_ = 0;
    std::string issue_execution_id() {
        if (wiring_.execution_id_issuer) {
            return wiring_.execution_id_issuer();
        }
        return "exec-" + std::to_string(++execution_counter_);
    }

    // 四层生命周期单 P1:Step 稳定身份的发号。Agent 寿命域内单调——主会话
    // Agent 活整场(session 域),子代理 Agent 活一任务(task 域),都天然
    // 盖过任意多次 Run():续跑/接力(同一 Turn 内的多次 AgentLoop::Run)
    // 与跨 input round 的多轮,step_id 都不裂不重号。Run 局部 step_index
    // (loop 的 for 下标)照旧留作展示坐标,continuation 会重号是既有病,
    // 身份一律认这里发的号。挂在 Agent 上而不是 session IdAuthority 上,
    // 是要子代理与主会话各记各账(单子 §六.5),不共享一本号簿。
    std::uint64_t step_counter_ = 0;
    std::string NextStepId() { return "step-" + std::to_string(++step_counter_); }

    std::vector<api::ToolDefinition> BuildToolDefinitions() const;
};

}  // namespace lubancode::agent
