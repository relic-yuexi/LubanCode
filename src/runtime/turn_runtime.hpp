// TurnRuntime(显示系统剥离单第三步):一轮问答的纯逻辑核。
//
// 从 app/turn_runner.cpp 的 RunTurn/BuildCallbacks/ConfirmToolUse 里抽出
// "不碰画面"的那半:权限裁定、hooks 决策、usage 记账、取消旗、prompt 预
// 处理。footer、监听线程、ToolDisplay、分界线、统计行这些终端活留在
// turn_runner(第五步的 TerminalTurnView 现居所),只消费这里的决定。
//
// 依赖方向:合同头(event.hpp 一族)零依赖;本头是合同之上的编排层,认
// hooks/、config/、tools/、api/ 这些内核件,不 include cli/*、app/*、
// frontend/*——单子"Runtime 不碰界面"的编译边界从这里起步。
//
// 行为约定:本头里的每一枚函数都是从 turn_runner 原文逐句搬来的裁定,
// 语义一个字不改;单测(test_turn_runtime.cpp)钉三景——权限、取消、
// usage——全程不碰终端。

#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "runtime/interaction.hpp"  // ToolHookDecision:hooks 决策的中立表态
#include "api/types.hpp"       // UsageReport/Message:usage 与 prompt 的领域形状
#include "api/usage_totals.hpp"
#include "approval_mode.hpp"   // ApprovalMode:公共审批值域(收口审计单 P1)
#include "config/command_permission.hpp"  // ClassifyCommandByPermissions:permissions 叠加(问题 7 拆出,不再借 config.hpp)
#include "hooks/dispatcher.hpp"
#include "tools/tool.hpp"      // Tool::Result:PostToolUse 的载荷

namespace lubancode::runtime {

// ---------------------------------------------------------------------------
// 权限档位:不再另造中立镜像(收口审计单 P1:四套审批枚举收口)。公共
// lubancode::ApprovalMode 就是本层的值域——Confirm 档对应 ApprovalMode::
// Default(机读名 "default"/旧别名 "confirm")。CLI 显示档(cli::ConfirmMode)
// 到公共值域的映射只有 cli::ToApprovalMode 一组具名桥,枚举间 static_cast
// 禁绝;旧 runtime::PermissionMode(声明序与其余异序的那枚)已删。
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// 权限裁定(纯函数,原文自 ConfirmToolUse 搬来)
//
// 裁定次序(一条不许倒):
//   1. settings.local.json 的 permissions 叠加:run_command 先过
//      ClassifyCommandByPermissions——deny 命中即黑名单,压过 allow、压过
//      会话"总是允许";yolo/--yes 是显式全放,deny 不拦。
//   2. auto 档里 run_command 过 ClassifyCommand(tools/command_safety)自动
//      分析,Safe 或 allow 命中即放;PowerShell 脚本块({ } 体内是任意
//      代码)两条路都不放,拉回确认。
//   3. PreToolUse 钩子的表态参与裁决:deny_hit 最高;钩子 allow 只跳"问
//      用户"这一步;钩子 ask 把"本来自动放行"拉回确认。
//   4. auto_confirm(--yes)/yolo/auto 档文件工具/选过 a 的工具,放行。
//
// 输出 Action::Ask 不等于"弹终端菜单"——真要问用户之前还有一道
// PermissionRequest 钩子(见 EmitPermissionRequest),问话本身由前端实现。
// ---------------------------------------------------------------------------

struct PermissionContext {
    bool auto_confirm = false;  // --yes:显式全放,deny 也不拦
    ApprovalMode mode = ApprovalMode::Default;
    const std::set<std::string>* always_allowed = nullptr;  // 选过 a 的工具(会话级)
    const std::vector<std::string>* allow_commands = nullptr;  // settings.local.json 前缀白名单
    const std::vector<std::string>* deny_commands = nullptr;   // settings.local.json 前缀黑名单
};

struct PermissionVerdict {
    enum class Action { Allow, Ask, Deny };
    enum class Reason { None, CommandDenied, NoPrompt };
    Action action = Action::Ask;
    Reason reason = Reason::None;
    bool deny_hit = false;  // 黑名单命中(诊断/文案用;allow 时恒 false)
};

// 纯函数,可单测:档位 + 钩子表态 + 工具自报类别/名称/入参 -> 放行还是问。
PermissionVerdict EvaluatePermission(const PermissionContext& context, const runtime::ToolHookDecision& pre,
                                     tools::ApprovalClass approval_class, const std::string& name,
                                     const nlohmann::json& input);

// ---------------------------------------------------------------------------
// hooks 决策(发射 + 归并映射)
//
// payload 组装、HookEventResult -> runtime::ToolHookDecision 的映射、
// PostToolUse 反馈的提取,原先在 BuildCallbacks 的闭包与 agent_tool 的后台
// 路径里各写一份,现在归一处。发射会真跑钩子进程(副作用),映射本身纯。
// ---------------------------------------------------------------------------

// PreToolUse:deny -> 拦;ask -> 强制问;allow -> 跳用户确认(deny 规则照
// 走);updatedInput/additionalContext 随行。dispatcher 为空 = 没配 hooks,
// 返回全默认决策(与"没有 hooks 系统"逐字节一致)。
runtime::ToolHookDecision EmitPreToolUse(hooks::HookDispatcher* dispatcher, const std::string& name,
                                       const nlohmann::json& input,
                                       const std::string& tool_execution_id = std::string());

// PostToolUse:钩子反馈逐条交回,追加进模型所见的 tool_result。副作用已发
// 生,不能撤销,只许追加反馈。
std::vector<std::string> EmitPostToolUse(hooks::HookDispatcher* dispatcher, const std::string& name,
                                         const nlohmann::json& input, const tools::Tool::Result& result,
                                         const std::string& tool_execution_id = std::string());

// PermissionRequest:真要问用户前的那一票。deny -> 拒;allow -> 不弹;不表
// 态 -> 正常问。发射本体;文案上屏由前端负责。
enum class PermissionHookReply { None, Allow, Deny };
struct PermissionHookResult {
    PermissionHookReply reply = PermissionHookReply::None;
    std::string reason;  // deny 的理由,给用户与模型看
};
PermissionHookResult EmitPermissionRequest(hooks::HookDispatcher* dispatcher, const std::string& name,
                                           const nlohmann::json& input);

// 装配层用来决定挂不挂 hook 回调(空 dispatcher = 没配,行为与从前一致)。
bool HasToolHooks(const hooks::HookDispatcher* dispatcher);
bool HasPermissionHooks(const hooks::HookDispatcher* dispatcher);

// 纯映射:HookEventResult.permission -> ToolHookDecision(后台子代理的
// DetachedHookSession 路径与主路径共用同一颗映射脑袋,deny 理由拼法一处定)。
runtime::ToolHookDecision MapPreToolDecision(const hooks::HookEventResult& merged);

// ---------------------------------------------------------------------------
// usage 记账(原文自 app::UsageStats 搬来,语义一个字不改)
// ---------------------------------------------------------------------------

// 一次独立模型请求的 usage 流水账(前缀缓存守恒单第一期):on_usage 每响
// 一次落一笔,append-only,不拿整轮平均数盖过去。
struct StepUsageRecord {
    int step_index = 0;
    std::string provider_response_id;  // provider 的 response id,非本地 request id
    std::string model;
    int cache_epoch = 1;            // 请求落在哪个缓存 epoch(1 起)
    std::int64_t input_tokens = 0;
    std::int64_t cache_read_tokens = 0;
    std::int64_t cache_creation_tokens = 0;
    std::int64_t output_tokens = 0;
    std::int64_t reasoning_tokens = 0;  // output 里的 reasoning 拆账(含在 output_tokens)
    bool reported = false;             // provider 是否明报整份 usage
    // 读/写明报位分开(缓存用量按 Wire 归一单 C2):读取、写入各自记——
    // 只报写入不能证明读取为零;两位皆 false = 缓存明细未知。
    bool cache_read_reported = false;
    bool cache_creation_reported = false;
    // provider 账目自相矛盾(R>T、负数、hit+miss 与总数不符一类):数字
    // 保留原数,精确比例把这笔排除、点名——不截零不截到 100% 掩盖。
    bool anomalous = false;
    std::string anomaly_note;           // anomalous 时的人话(空串 = 自洽)
    std::string epoch_break_reason;     // 空 = 本步没断 epoch

    // ---- 四层生命周期单 P1:Step 身份、尝试与耗时明细 ----
    // step_id/turn_id:稳定身份("step-N"/"turn-N")。step_id 在 Agent 域
    //   单调跨 Run 不重号;step_index 只是 Run 内展示坐标,continuation 会
    //   重号——两本账并存,身份认 id,排序认 index+id 组合。
    // attempts:本 Step 物理尝试数(恢复环重试;1 = 一次过)。
    // api_duration_ms:首枚尝试发出到 assistant 落账的墙钟——Step 的 API
    //   耗时。与 Action 的工具耗时(tool trace 侧 execution 计时)分账,
    //   两笔不许混写(单子 §三.4)。0 = 未计时(旧调用方)。
    // stop_reason:本 Step 收口的模型 stop reason(空 = 没收口/没接)。
    // usage 归属链:logical request ↔ attempt ↔ trajectory request("req-N",
    //   v2 usage owner 主键)↔ Step(step_id)↔ owner——unknown usage 记
    //   unknown(reported=false),不写零、不重复计(单子 §三.3)。
    std::string step_id;
    std::string turn_id;
    int attempts = 0;
    std::int64_t api_duration_ms = 0;
    std::string stop_reason;

    std::optional<std::int64_t> total_input_tokens() const {
        return api::CheckedTotalInputTokens(api::Usage{input_tokens, output_tokens, cache_read_tokens,
            cache_creation_tokens, reasoning_tokens});
    }

    // 本步命中率(百分比);没实测(reported=false 或总输入 0)或账目自相
    // 矛盾(anomalous——负数、R>T 一类,比例算出来只会骗人)返回 -1,
    // 显示层写"服务端未回报/样本异常",不许拿 0 冒充真未命中。
    int cache_hit_percent() const {
        const auto input = total_input_tokens();
        if (!reported || anomalous || !input || *input <= 0 || cache_read_tokens < 0 || cache_read_tokens > *input) {
            return -1;
        }
        const double ratio =
            static_cast<double>(cache_read_tokens) / static_cast<double>(*input) * 100.0;
        return static_cast<int>(ratio + 0.5);
    }
};

// 一次 Run() 内(可能因为工具调用来回好几趟)的 token 用量台账:每笔
// usage 落成一条 StepUsageRecord,汇总从记录求和——不是只存整场平均数。
// 统计行的"输入"一律走 total_input_tokens(input+cache_read+cache_creation),
// 命中率分母只取输入,按 token 总和重算,不取各步百分比的算术平均。
struct TurnUsageStats {
    std::vector<StepUsageRecord> steps;

    void Add(const api::UsageReport& report) {
        StepUsageRecord record;
        record.step_index = report.step_index;
        record.provider_response_id = report.provider_response_id;
        record.model = report.model;
        record.cache_epoch = report.cache_epoch;
        record.input_tokens = report.usage.input_tokens;
        record.cache_read_tokens = report.usage.cache_read_tokens;
        record.cache_creation_tokens = report.usage.cache_creation_tokens;
        record.output_tokens = report.usage.output_tokens;
        record.reasoning_tokens = report.usage.output_reasoning_tokens;
        // 四层生命周期单 P1:Step 身份/尝试/耗时随流水落账(旧调用方缺省空/0)。
        record.step_id = report.step_id;
        record.turn_id = report.turn_id;
        record.attempts = report.attempts;
        record.api_duration_ms = report.api_duration_ms;
        record.stop_reason = report.stop_reason;
        // 显式位是主路；聚合初始化的旧测试/旧调用方仍可由非零数字兼容。
        record.reported = report.reported_by_provider || report.reported();
        // 读/写明报位各自分开(C2),各自留非零数字兜底:只报写入不能证明
        // 读取为零;明报零与没报靠显式位分家,数字推断只是旧路兜底。
        record.cache_read_reported = report.cache_read_reported_by_provider ||
                                     report.usage.cache_read_tokens > 0;
        record.cache_creation_reported = report.cache_creation_reported_by_provider ||
                                         report.usage.cache_creation_tokens > 0;
        // 异常账(C4):矛盾样本保留原数、精确比例排除。
        record.anomalous = !report.usage_anomaly.empty();
        record.anomaly_note = report.usage_anomaly;
        record.epoch_break_reason = report.epoch_break_reason;
        steps.push_back(std::move(record));
    }

    std::size_t request_count() const { return steps.size(); }

    std::optional<std::int64_t> Sum(std::int64_t StepUsageRecord::* field) const {
        std::optional<std::int64_t> total = 0;
        for (const auto& step : steps) {
            total = api::usage_observation::CheckedAdd(*total, step.*field);
            if (!total) return std::nullopt;
        }
        return total;
    }

    int retry_count() const {
        int total = 0;
        for (const auto& step : steps) {
            if (step.attempts > 1) {
                total += step.attempts - 1;
            }
        }
        return total;
    }

    std::optional<std::int64_t> input_tokens() const { return Sum(&StepUsageRecord::input_tokens); }
    std::optional<std::int64_t> cache_read_tokens() const { return Sum(&StepUsageRecord::cache_read_tokens); }
    std::optional<std::int64_t> cache_creation_tokens() const { return Sum(&StepUsageRecord::cache_creation_tokens); }
    std::optional<std::int64_t> output_tokens() const { return Sum(&StepUsageRecord::output_tokens); }


    // 输出里 reasoning 的拆账合计(含在 output_tokens 里,不是另加的一笔;
    // provider 没拆账就是 0——与"reasoning 真为零"分不清,显示层措辞按
    // "未拆账"处理,不猜)。
    std::optional<std::int64_t> reasoning_tokens() const { return Sum(&StepUsageRecord::reasoning_tokens); }

    // 完整输入(input + cache_read + cache_creation)。
    std::optional<std::int64_t> total_input_tokens() const {
        const auto input = input_tokens(), read = cache_read_tokens(), write = cache_creation_tokens();
        if (!input || !read || !write) return std::nullopt;
        for (const auto& step : steps) if (!step.total_input_tokens()) return std::nullopt;
        return api::CheckedTotalInputTokens(api::Usage{*input, 0, *read, *write, 0});
    }

    // 整轮命中率(百分比,四舍五入);分母只取输入,按 token 总和重算。
    // 异常样本(anomalous,账目自相矛盾)不计入分子分母——比例只对自洽
    // 样本算,排除数另见 anomalous_count();一笔有效样本都没有返回 -1,
    // 显示层写"服务端未回报",不许拿 0 冒充真未命中。
    int cache_hit_percent() const {
        std::int64_t read = 0;
        std::int64_t input = 0;
        for (const auto& step : steps) {
            if (step.anomalous) {
                continue;
            }
            const auto step_input = step.total_input_tokens();
            if (!step_input || step.cache_read_tokens < 0 || step.cache_read_tokens > *step_input) return -1;
            const auto next_read = api::usage_observation::CheckedAdd(read, step.cache_read_tokens);
            const auto next_input = api::usage_observation::CheckedAdd(input, *step_input);
            if (!next_read || !next_input) return -1;
            read = *next_read;
            input = *next_input;
        }
        if (input <= 0) {
            return -1;
        }
        const double ratio = static_cast<double>(read) / static_cast<double>(input) * 100.0;
        return static_cast<int>(ratio + 0.5);
    }

    // 异常样本数(显示层列排除数,保留查账入口:原始数字都在 steps 里)。
    std::size_t anomalous_count() const {
        std::size_t n = 0;
        for (const auto& step : steps) {
            if (step.anomalous) {
                ++n;
            }
        }
        return n;
    }

    // 整轮里哪怕一笔 usage 是实测的就算 true——全没回报时统计行按
    // "usage 未报告"收场,不拿 0 命中糊(缓存诊断单四态里的 not_reported)。
    // 口径(C2):这里问的是"读取明细",读/写明报位分开后以读取为准。
    bool any_cache_reported() const {
        for (const auto& step : steps) {
            if (step.cache_read_reported) {
                return true;
            }
        }
        return false;
    }

    bool all_cache_reported() const {
        bool saw_usage = false;
        for (const auto& step : steps) {
            if (!step.reported) {
                continue;
            }
            saw_usage = true;
            if (!step.cache_read_reported) {
                return false;
            }
        }
        return saw_usage;
    }

    // ---- 缓存口径修(2026-09-03,第三棒 644 请求 83% 命中被打成"未报缓存")----
    // all_cache_reported 是全有或全无:644 笔里一笔缺席,整行不认账。实测
    // (轨迹 644 usage 事件全 cache_reported=true、28.3M cache_read,汇总行
    // 却报"未报缓存")证明统计里混有缺席笔——大概率是不落轨迹事件的辅助
    // 请求。显示层改为按报数说话:报了几笔、命中多少,如实打;n<m 时带
    // "n/m 笔未报",不再一笔缺席全盘不认。
    /// 报了 usage 的请求数(与 any_reported 同口径的可数版)。
    std::size_t reported_count() const {
        std::size_t n = 0;
        for (const auto& step : steps) {
            if (step.reported) {
                ++n;
            }
        }
        return n;
    }

    /// 报了 usage 且缓存读取明细在场的请求数(C2:读/写分开后按读取算)。
    std::size_t cache_reported_count() const {
        std::size_t n = 0;
        for (const auto& step : steps) {
            if (step.reported && step.cache_read_reported) {
                ++n;
            }
        }
        return n;
    }

    bool any_reported() const {
        for (const auto& step : steps) {
            if (step.reported) {
                return true;
            }
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// UserPromptSubmit(prompt 预处理的决策段)
//
// 用户 prompt 送模型前:可阻断(continue=false/exit 2,这一轮不发模型、
// 不算错误),可追加 developer context(原 prompt 不动,注入文本带来源标识
// 单独成块,不串成一坨)。原文自 RunTurn 搬来;背景回流通知的追加也在这。
// ---------------------------------------------------------------------------

struct PromptGate {
    bool blocked = false;              // UserPromptSubmit 拉了闸:本轮不发了
    std::string block_reason;          // 拉闸理由(给用户看)
    std::vector<std::string> additional_context;  // 钩子附加上下文(带标识注入)
};

// 纯编排:dispatcher 为空(没配)直接过,一个字段不动。
// background_notices:后台子代理回流结果(查看态回流单),非空时按
// "不可信参考资料"声明追加进消息尾部——声明原文与 RunTurn 一致。
PromptGate ApplyUserPromptSubmit(hooks::HookDispatcher* dispatcher, const std::string& user_input,
                                 const std::string& background_notices, api::Message& message);

// 后台子代理回流正文的统一包装:洗净外部编码并附"不可信参考资料"声明。
// 轮起捎带与步间 inbox 回流共用同一格式;空串原样返回空串。
std::string FormatBackgroundCompletionNotice(const std::string& background_notices);

// ---------------------------------------------------------------------------
// 四层生命周期单 P2:Turn/Step 层分层事件的发射口(§四矩阵)。
// 与工具族同规矩:payload 组装与归并映射归这里,发射本体走 dispatcher;
// 空 dispatcher = 没配,一口不发,行为与从前逐字节一致。
// ---------------------------------------------------------------------------

// PreTurn:用户输入被接受后、首个 Step 构建前。可否决本 Turn(blocked =
// 本轮不发模型,不算错误);additional_context 随本轮注入(调用方照
// UserPromptSubmit 的口子拼进消息)。改输入的决策权不在此(见 P0 落差)。
PromptGate EmitPreTurn(hooks::HookDispatcher* dispatcher, const std::string& turn_id,
                       const std::string& user_input);

// PostTurn:终局只观察(Stop 判续跑则本事件不触发——触发点在终局收口,
// 由装配层保证恰好一次)。summary 载荷由调用方拼好递进,这里只封包。
void EmitPostTurn(hooks::HookDispatcher* dispatcher, const std::string& turn_id, const std::string& final_text,
                  std::size_t steps, int actions, std::optional<std::int64_t> input_tokens, std::optional<std::int64_t> output_tokens,
                  std::int64_t duration_ms, bool cancelled);

// PreStep:每次 Step 请求构建前(steer 注入合批之后)。否决语义 = 终止本
// Turn(blocked),不是跳过继续;additional_context 经 InjectIncoming 随本
// Step 请求进史。
PromptGate EmitPreStep(hooks::HookDispatcher* dispatcher, const std::string& step_id, const std::string& turn_id,
                       int step_index);

// PostStep:assistant 响应落账后、派生 Action 执行前。只观察;载荷带
// Step 身份账(step_id/turn_id/attempts/API 耗时/stop reason)与 usage
// 摘要——API 耗时与工具耗时(PostAction 侧)分账可证。
void EmitPostStep(hooks::HookDispatcher* dispatcher, const api::UsageReport& report);

// 装配层挂不挂 Turn/Step 层回调的判据。
bool HasTurnHooks(const hooks::HookDispatcher* dispatcher);
bool HasStepHooks(const hooks::HookDispatcher* dispatcher);

// ---------------------------------------------------------------------------
// TurnRuntime:一轮的聚合核
//
// 每轮 RunTurn 建一份:cancel 旗是轮级(监听线程写、Run 线程读),usage
// 台账轮级(一问一答算一次统计),权限档按当轮快照。会话级状态(always_
// allowed_tools、确认档)由调用方持有,指针传入——轮对象不偷会话的账。
// ---------------------------------------------------------------------------
class TurnRuntime {
public:
    struct Options {
        bool auto_confirm = false;
        ApprovalMode permission_mode = ApprovalMode::Default;
        std::set<std::string>* always_allowed = nullptr;  // 会话级"总是允许"
        std::vector<std::string> allow_commands;
        std::vector<std::string> deny_commands;
        hooks::HookDispatcher* hook_dispatcher = nullptr;
    };

    explicit TurnRuntime(Options options);

    TurnRuntime(const TurnRuntime&) = delete;
    TurnRuntime& operator=(const TurnRuntime&) = delete;

    // ---- 权限 -------------------------------------------------------------
    // 档位裁定(纯);问话本身(菜单/[y/a/N]/悬起 future)在前端。
    PermissionVerdict EvaluatePermission(const runtime::ToolHookDecision& pre,
                                         tools::ApprovalClass approval_class, const std::string& name,
                                         const nlohmann::json& input) const;

    // ---- hooks ------------------------------------------------------------
    runtime::ToolHookDecision EmitPreToolUse(const std::string& name, const nlohmann::json& input);
    std::vector<std::string> EmitPostToolUse(const std::string& name, const nlohmann::json& input,
                                             const tools::Tool::Result& result);
    PermissionHookResult EmitPermissionRequest(const std::string& name, const nlohmann::json& input);
    bool has_tool_hooks() const;
    bool has_permission_hooks() const;

    // ---- prompt -----------------------------------------------------------
    PromptGate ApplyUserPromptSubmit(const std::string& user_input, const std::string& background_notices,
                                     api::Message& message);

    // ---- usage ------------------------------------------------------------
    TurnUsageStats usage;

    // ---- 取消 -------------------------------------------------------------
    // ESC/Ctrl+C 的轮级旗:监听线程(另一线程)store,Run 所在线程 load。
    // 原子语义不可省——真机驱动器实测踩过普通 bool 在这条跨线程路径上的
    // 可见性问题(见 turn_runner.hpp RunTurn 注释),acquire/release 堵上。
    std::atomic<bool> cancel{false};
    bool interrupted() const { return cancel.load(std::memory_order_acquire); }
    void request_interrupt() { cancel.store(true, std::memory_order_release); }

private:
    bool auto_confirm_ = false;
    ApprovalMode permission_mode_ = ApprovalMode::Default;
    std::set<std::string>* always_allowed_ = nullptr;
    std::vector<std::string> allow_commands_;
    std::vector<std::string> deny_commands_;
    hooks::HookDispatcher* hook_dispatcher_ = nullptr;
};

}  // namespace lubancode::runtime
