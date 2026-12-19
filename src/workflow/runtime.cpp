// WorkflowRuntime 实现(自然语言编排单第 2 批)。
//
// 首版引擎:按 outcome 边走的解释器。ready 队列就是"当前节点",顺序图
// 天然单线程;parallel(第 3 批)在同一只调度循环里开线程池。取消经
// cancel_token 逐节点检查;预算(步数/tool_calls/tokens/时限)每节点
// 终态后对账,越帽收成 budget_exhausted,不悄悄续跑。

#include "workflow/runtime.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <thread>
#include <utility>

#include "api/usage_observation.hpp"
#include "hooks/hash.hpp"  // Sha256Hex:编排事实的 input/output 内容寻址
#include "platform/paths.hpp"
#include "platform/wall_clock.hpp"
#include "runtime/budget_gate.hpp"
#include "runtime/id_authority.hpp"
#include "runtime/retry_backoff.hpp"
#include "runtime/trajectory_session.hpp"  // 编排账桥(workflow 会话归属统一单)
#include "schema/validate.hpp"  // AR-09:入参/产物合同校验的扫描核心与档位
#include "workflow/node_sessions.hpp"  // 节点独立 v3 场(GAP-05)
#include "workflow/validator.hpp"

namespace lubancode::workflow {

namespace {

std::string DefaultRunId() {
    // run id 的形状不动(时间戳前缀是 ListRuns 倒序的排序键);钟批五起
    // 读 platform 统一墙钟(口径不变,只收源)。
    const std::int64_t ms = platform::WallClockNowMs();
    const int millis = static_cast<int>(ms % 1000);
    std::tm tm_buf{};
    const std::time_t tt = platform::WallClockToTimeT(ms);
#if defined(_WIN32)
    localtime_s(&tm_buf, &tt);
#else
    localtime_r(&tt, &tm_buf);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm_buf);
    std::ostringstream id;
    id << "run-" << stamp;
    char suffix[16];
    std::snprintf(suffix, sizeof(suffix), "%03d", millis);
    id << "-" << suffix;
    std::random_device rd;
    id << "-" << (rd() & 0xffff);
    return id.str();
}

// 输入对账(ValidateInputs):required 缺字段、类型不合在开跑前报,
// 不跑到一半才炸(单子"运行时"测试清单)。AR-09:扫描原语与 null-当
// 缺失口径收在 schema 核心(WorkflowScanProfile),这里只排 workflow
// 的人话(浅档顶层 path 即键名)。
std::optional<std::string> ValidateInputsAgainstSchema(const nlohmann::json& values,
                                                       const nlohmann::json& schema) {
    if (!schema.is_object() || schema.empty()) return std::nullopt;
    const auto findings = schema::CollectObjectFindings(values, schema, schema::WorkflowScanProfile());
    if (findings.empty()) return std::nullopt;
    const schema::Finding& first = findings.front();
    switch (first.code) {
        case schema::Finding::Code::MissingRequired:
            return "inputs." + first.field + " 缺必填字段";
        case schema::Finding::Code::TypeMismatch:
            return "inputs." + first.path + " 期望 " + first.expected + ",给的是 " + first.actual;
        default:
            return std::nullopt;  // 本档只开 required/type,不会有别的码
    }
}

nlohmann::json ApplyInputDefaults(const nlohmann::json& values, const nlohmann::json& schema) {
    nlohmann::json result = values.is_object() ? values : nlohmann::json::object();
    if (!schema.is_object()) return result;
    const auto properties = schema.find("properties");
    if (properties == schema.end() || !properties->is_object()) return result;
    for (auto it = properties->begin(); it != properties->end(); ++it) {
        if (result.contains(it.key()) || !it->is_object()) continue;
        const auto fallback = it->find("default");
        if (fallback != it->end()) result[it.key()] = *fallback;
    }
    return result;
}

// 模型节点(设计 §一/§六):实际向模型发消息的节点才开独立 v3 session;
// tool/template/transform/switch/approval 一类宿主计算节点不伪造会话。
bool IsModelNodeKind(NodeKind kind) {
    return kind == NodeKind::Llm || kind == NodeKind::Agent || kind == NodeKind::Skill;
}

// 节点产物合同校验(§五):声明 output_schema(JSON Schema 子集,与
// ValidateInputsAgainstSchema 同口径)时,候选不是对象、缺必填字段、字段
// 类型不合都判失败——"候选非空、JSON 能解析、工具退出码为 0"都不能代替
// 完整产物合同;解析失败/截断的 content 外壳冒充不了合格产物。未声明
// schema 的纯文本节点按声明输出文本,直接过。AR-09:扫描收在 schema 核心
// (WorkflowScanProfile,与入参同一档);checks 全收不只报首个,顺序
// required 先于 type(核心产出序即此序)。
OutputValidation ValidateNodeOutput(const WorkflowNode& node, const nlohmann::json& candidate) {
    OutputValidation out;
    const nlohmann::json& schema = node.output_schema;
    if (!schema.is_object() || schema.empty()) return out;
    if (!candidate.is_object()) {
        out.passed = false;
        out.checks.push_back(nlohmann::json{{"code", "output_not_object"},
                                            {"field", std::string()},
                                            {"expected", "object"},
                                            {"actual", std::string(candidate.type_name())}});
        return out;
    }
    for (const schema::Finding& finding : schema::CollectObjectFindings(candidate, schema,
                                                                       schema::WorkflowScanProfile())) {
        if (finding.code == schema::Finding::Code::MissingRequired) {
            out.passed = false;
            out.checks.push_back(nlohmann::json{{"code", "missing_required_field"},
                                                {"field", finding.field},
                                                {"expected", "必填"},
                                                {"actual", "缺字段"}});
        } else if (finding.code == schema::Finding::Code::TypeMismatch) {
            out.passed = false;
            out.checks.push_back(nlohmann::json{{"code", "type_mismatch"},
                                                {"field", finding.path},
                                                {"expected", finding.expected},
                                                {"actual", finding.actual}});
        }
    }
    return out;
}

// AR-03(Workflow 并行项共写同一节点执行记录)提交口:account.nodes 降为
// 派生投影——事实源是各执行自己的本地账与磁盘 execution 身份。全仓对共享
// 槽的写都走这道门,持 nodes_mutex 整笔落(last write wins);map 并发项
// 各交各的完整一笔,不再互相踩字段。锁为空(headless 单线程构造)不付
// 锁钱。读侧规矩:调度线程在 worker 汇合(join)后读,或与写同锁。
void PublishNodeRecord(WorkflowRunSummary& account, std::mutex* nodes_mutex,
                       const std::string& node_id, const NodeRunRecord& record) {
    if (nodes_mutex == nullptr) {
        account.nodes[node_id] = record;
        return;
    }
    std::lock_guard<std::mutex> lock(*nodes_mutex);
    account.nodes[node_id] = record;
}

// 控制节点(AR-04):end/checkpoint/switch 与 loop/async/parallel/map/
// foreach/reduce 容器。它们的访问步数在派发口(主循环 / RunLoop 的
// parallel body 派发)记;真实节点的步数由 RunNode 的预算准入口按
// attempt 预留——一本账,两个收口。
bool IsControlNodeKind(NodeKind kind) {
    switch (kind) {
        case NodeKind::End:
        case NodeKind::Checkpoint:
        case NodeKind::Switch:
        case NodeKind::Loop:
        case NodeKind::Async:
        case NodeKind::Parallel:
        case NodeKind::Join:
        case NodeKind::Map:
        case NodeKind::Foreach:
        case NodeKind::Reduce:
            return true;
        default:
            return false;
    }
}

// 总时限文案(AR-04 同码收口):主图准入口与 async 等待监察同一句。
std::string TotalTimeoutMessage(const WorkflowLimits& limits) {
    return "总时限越过 " + std::to_string(limits.timeout_secs) + "s";
}

}  // namespace

// ---- 状态机 -----------------------------------------------------------------

std::string ToString(RunState state) {
    switch (state) {
        case RunState::Created: return "created";
        case RunState::Validating: return "validating";
        case RunState::Ready: return "ready";
        case RunState::Running: return "running";
        case RunState::WaitingInput: return "waiting_input";
        case RunState::WaitingApproval: return "waiting_approval";
        case RunState::WaitingIo: return "waiting_io";
        case RunState::Paused: return "paused";
        case RunState::Succeeded: return "succeeded";
        case RunState::Failed: return "failed";
        case RunState::Cancelled: return "cancelled";
        case RunState::BudgetExhausted: return "budget_exhausted";
    }
    return "created";
}

bool ParseRunState(const std::string& s, RunState& out) {
    if (s == "created") { out = RunState::Created; return true; }
    if (s == "validating") { out = RunState::Validating; return true; }
    if (s == "ready") { out = RunState::Ready; return true; }
    if (s == "running") { out = RunState::Running; return true; }
    if (s == "waiting_input") { out = RunState::WaitingInput; return true; }
    if (s == "waiting_approval") { out = RunState::WaitingApproval; return true; }
    if (s == "waiting_io") { out = RunState::WaitingIo; return true; }
    if (s == "paused") { out = RunState::Paused; return true; }
    if (s == "succeeded") { out = RunState::Succeeded; return true; }
    if (s == "failed") { out = RunState::Failed; return true; }
    if (s == "cancelled") { out = RunState::Cancelled; return true; }
    if (s == "budget_exhausted") { out = RunState::BudgetExhausted; return true; }
    return false;
}

bool IsTerminalRunState(RunState state) {
    return state == RunState::Succeeded || state == RunState::Failed || state == RunState::Cancelled ||
           state == RunState::BudgetExhausted;
}

std::string ToString(NodeState state) {
    switch (state) {
        case NodeState::Pending: return "pending";
        case NodeState::Ready: return "ready";
        case NodeState::Running: return "running";
        case NodeState::RetryWait: return "retry_wait";
        case NodeState::WaitingInput: return "waiting_input";
        case NodeState::WaitingApproval: return "waiting_approval";
        case NodeState::WaitingIo: return "waiting_io";
        case NodeState::Succeeded: return "succeeded";
        case NodeState::Skipped: return "skipped";
        case NodeState::Failed: return "failed";
        case NodeState::Cancelled: return "cancelled";
        case NodeState::Interrupted: return "interrupted";
    }
    return "pending";
}

bool ParseNodeState(const std::string& s, NodeState& out) {
    if (s == "pending") { out = NodeState::Pending; return true; }
    if (s == "ready") { out = NodeState::Ready; return true; }
    if (s == "running") { out = NodeState::Running; return true; }
    if (s == "retry_wait") { out = NodeState::RetryWait; return true; }
    if (s == "waiting_input") { out = NodeState::WaitingInput; return true; }
    if (s == "waiting_approval") { out = NodeState::WaitingApproval; return true; }
    if (s == "waiting_io") { out = NodeState::WaitingIo; return true; }
    if (s == "succeeded") { out = NodeState::Succeeded; return true; }
    if (s == "skipped") { out = NodeState::Skipped; return true; }
    if (s == "failed") { out = NodeState::Failed; return true; }
    if (s == "cancelled") { out = NodeState::Cancelled; return true; }
    if (s == "interrupted") { out = NodeState::Interrupted; return true; }
    return false;
}

bool IsTerminalNodeState(NodeState state) {
    return state == NodeState::Succeeded || state == NodeState::Skipped || state == NodeState::Failed ||
           state == NodeState::Cancelled;
}

bool IsValidRunTransition(RunState from, RunState to) {
    if (from == to) return false;
    if (IsTerminalRunState(from)) return false;  // 终态不出
    switch (from) {
        case RunState::Created:
            return to == RunState::Validating || to == RunState::Failed || to == RunState::Cancelled;
        case RunState::Validating:
            return to == RunState::Ready || to == RunState::Failed || to == RunState::Cancelled;
        case RunState::Ready:
            return to == RunState::Running || to == RunState::Failed || to == RunState::Cancelled;
        case RunState::Running:
            return to == RunState::WaitingInput || to == RunState::WaitingApproval || to == RunState::WaitingIo ||
                   to == RunState::Paused ||
                   to == RunState::Succeeded || to == RunState::Failed || to == RunState::Cancelled ||
                   to == RunState::BudgetExhausted;
        case RunState::WaitingInput:
        case RunState::WaitingApproval:
        case RunState::WaitingIo:
        case RunState::Paused:
            return to == RunState::Running || to == RunState::Succeeded || to == RunState::Failed ||
                   to == RunState::Cancelled || to == RunState::BudgetExhausted;
        default:
            return false;
    }
}

bool IsValidNodeTransition(NodeState from, NodeState to) {
    if (from == to) return false;
    if (IsTerminalNodeState(from)) return false;
    switch (from) {
        case NodeState::Pending:
            return to == NodeState::Ready || to == NodeState::Skipped || to == NodeState::Cancelled;
        case NodeState::Ready:
            return to == NodeState::Running || to == NodeState::Skipped || to == NodeState::Cancelled;
        case NodeState::Running:
            return to == NodeState::RetryWait || to == NodeState::WaitingInput ||
                   to == NodeState::WaitingApproval || to == NodeState::WaitingIo ||
                   to == NodeState::Succeeded || to == NodeState::Failed ||
                   to == NodeState::Cancelled;
        case NodeState::RetryWait:
            return to == NodeState::Ready || to == NodeState::Failed || to == NodeState::Cancelled;
        case NodeState::WaitingInput:
        case NodeState::WaitingApproval:
        case NodeState::WaitingIo:
            return to == NodeState::Running || to == NodeState::Succeeded || to == NodeState::Failed ||
                   to == NodeState::Cancelled;
        case NodeState::Interrupted:
            return to == NodeState::Ready || to == NodeState::Cancelled;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// WorkflowRuntime
// ---------------------------------------------------------------------------

WorkflowRuntime::WorkflowRuntime(RuntimeOptions options) : options_(std::move(options)) {}

bool WorkflowRuntime::WithinBudget(const WorkflowLimits& limits, const WorkflowRunSummary& account) const {
    // 预算对账(批五):tool_calls/tokens 两尺声明进公共预算闸,Overrun
    // 口径(已越帽才拦,严格 >)——与旧逐尺短路同序同文。
    runtime::BudgetGate gate(runtime::BudgetScales{
        .count = static_cast<std::int64_t>(limits.tool_calls),
        .tokens = limits.tokens,
    });
    if (account.tokens_overflow) {
        return false;
    }
    return !gate.OverrunCount(account.tool_calls) && !gate.OverrunTokens(account.tokens_used);
}

bool WorkflowRuntime::OverrunTotalTimeout(const WorkflowLimits& limits, std::int64_t started_ms) const {
    // 总时限(批五口径,AR-04 同码收口):elapsed 尺进公共预算闸,Overrun
    // 严格 >;timeout_secs <= 0 = 不设尺。
    const runtime::BudgetGate gate(runtime::BudgetScales{
        .elapsed_ms = limits.timeout_secs > 0
                          ? std::optional<std::int64_t>(limits.timeout_secs * 1000)
                          : std::nullopt,
    });
    const std::int64_t now_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
    return gate.OverrunElapsed(now_ms - started_ms);
}

void WorkflowRuntime::FlagAccountBudgetExhausted(WorkflowRunSummary& account, std::mutex* nodes_mutex,
                                                 const BudgetDenial& denial) const {
    const auto write = [&]() {
        account.state = RunState::BudgetExhausted;
        account.error_code = denial.code;
        account.error_message = denial.message;
    };
    if (nodes_mutex == nullptr) {
        write();
        return;
    }
    std::lock_guard<std::mutex> lock(*nodes_mutex);
    write();
}

std::optional<WorkflowRuntime::BudgetDenial> WorkflowRuntime::AdmitControlVisit(
    const ExecutionContext& ctx) {
    // 控制节点访问的步数闸:count 尺进公共预算闸,Overrun 口径(已越帽,
    // 严格 >)——与旧主循环闸逐字节同判。
    if (ctx.steps == nullptr) return std::nullopt;
    const WorkflowLimits& limits = ctx.definition->limits;
    const int used = ctx.steps->fetch_add(1) + 1;
    if (!runtime::BudgetGate(runtime::BudgetScales{
            .count = static_cast<std::int64_t>(limits.max_steps),
        }).OverrunCount(used)) {
        return std::nullopt;
    }
    BudgetDenial denial{"max_steps", "步数越过 max_steps(" + std::to_string(limits.max_steps) + ")"};
    FlagAccountBudgetExhausted(*ctx.account, ctx.nodes_mutex, denial);
    return denial;
}

std::optional<WorkflowRuntime::BudgetDenial> WorkflowRuntime::AdmitNodeAttempt(
    const ExecutionContext& ctx, const WorkflowNode& node) {
    WorkflowRunSummary& account = *ctx.account;
    const WorkflowLimits& limits = ctx.definition->limits;
    std::optional<BudgetDenial> denial;

    // 1) 步数:预留一步再对账(重试的每个 attempt 都预留——重试也消耗
    //    步数,不开免单账)。
    if (ctx.steps != nullptr) {
        const int used = ctx.steps->fetch_add(1) + 1;
        if (runtime::BudgetGate(runtime::BudgetScales{
                .count = static_cast<std::int64_t>(limits.max_steps),
            }).OverrunCount(used)) {
            denial = BudgetDenial{"max_steps",
                                  "步数越过 max_steps(" + std::to_string(limits.max_steps) + ")"};
        }
    }
    // 2) 总时限:所有入口同一把尺、同一个码(timeout)与同一句文案。
    if (!denial.has_value() && OverrunTotalTimeout(limits, ctx.started_ms)) {
        denial = BudgetDenial{"timeout", TotalTimeoutMessage(limits)};
    }
    // 3) run 级共账:读改写持 nodes_mutex(与收账口同一把锁——AR-03 留的
    //    接缝,AR-04 收编)。Tool 节点按 Headroom 口径预留一次工具调用
    //    (帽满即拦,不虚增账面;成功/失败/重试的 attempt 都计,由实际
    //    Tool 节点驱动);tokens 对已累计实际值对账——在飞请求的实际
    //    用量不预知,单次可越,下一项开跑前拦。
    const bool reserves_tool_call = node.kind == NodeKind::Tool;
    const auto judge_shared_account = [&]() {
        if (denial.has_value()) return;  // 早退的拒绝不动共账
        if (!WithinBudget(limits, account)) {
            denial = BudgetDenial{"budget_exhausted", "预算越帽(tool_calls/tokens)"};
            return;
        }
        if (!reserves_tool_call) return;
        if (runtime::BudgetGate(runtime::BudgetScales{
                .count = static_cast<std::int64_t>(limits.tool_calls),
            }).HeadroomCount(account.tool_calls)) {
            denial = BudgetDenial{"budget_exhausted", "预算越帽(tool_calls/tokens)"};
            return;
        }
        account.tool_calls += 1;
    };
    if (ctx.nodes_mutex != nullptr) {
        std::lock_guard<std::mutex> lock(*ctx.nodes_mutex);
        judge_shared_account();
    } else {
        judge_shared_account();
    }
    if (denial.has_value()) {
        FlagAccountBudgetExhausted(account, ctx.nodes_mutex, *denial);
    }
    return denial;
}

std::string WorkflowRuntime::NextNodeFor(const WorkflowDefinition& def, const std::string& node_id,
                                         const std::string& outcome) const {
    for (const auto& edge : def.edges) {
        if (edge.from == node_id && edge.outcome == outcome) return edge.to;
    }
    return std::string();
}

void WorkflowRuntime::EmitRunEvent(const WorkflowRunSummary& account, const char* payload_type,
                                   nlohmann::json payload) {
    if (options_.event_sink == nullptr) return;
    runtime::ServerEvent event;
    event.envelope.thread_id = options_.thread_id.empty() ? "workflow" : options_.thread_id;
    // 信封 seq(批五):发号局只此一家,本文件那只 static 计数器收编。
    // 默认进程级(单调跨 runtime 实例);装配层可注入专属局。
    runtime::IdAuthority& ids =
        options_.id_authority != nullptr ? *options_.id_authority : runtime::ProcessIdAuthority();
    event.envelope.seq = ids.NextSeq();
    event.envelope.timestamp_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
    event.kind = runtime::ServerEventKind::ItemDelta;
    event.item_kind = runtime::ItemKind::Command;
    event.item_id = account.run_id;
    payload["type"] = payload_type;
    payload["workflow_id"] = account.workflow_id;
    payload["run_id"] = account.run_id;
    event.payload = std::move(payload);
    options_.event_sink->Emit(event);
}

std::expected<nlohmann::json, ResolveError> WorkflowRuntime::BuildResult(const WorkflowDefinition& def,
                                                                          const Store& store) const {
    nlohmann::json out = nlohmann::json::object();
    if (!def.result.is_object()) return out;
    for (auto it = def.result.begin(); it != def.result.end(); ++it) {
        auto resolved = ResolveTemplate(store, it.value());
        if (!resolved.has_value()) {
            ResolveError err = resolved.error();
            err.path = "result." + it.key() + " " + err.path;
            return std::unexpected(err);
        }
        out[it.key()] = std::move(resolved->value);
    }
    return out;
}

std::string WorkflowRuntime::RunNode(const ExecutionContext& ctx, const WorkflowNode& node,
                                     nlohmann::json* committed_output, int item_index) {
    WorkflowRunSummary& account = *ctx.account;
    // AR-03(并行项共写同一节点执行记录):attempt/时间/错误收进本次调用的
    // 本地执行账,共享 account.nodes 降为派生投影,只在提交口持 nodes_mutex
    // 整笔落(PublishNodeRecord)。map 并发项共写同一 body.id 引用的旧账
    // 没了:Execute 窗口与事件闭包不再碰共享槽,node_run_id 的 -a<attempt>
    // 各跟各的执行,不串项。磁盘 execution 身份(node_run_id_base /
    // NodeExecutionIdentity)原样不动。
    NodeRunRecord local;
    local.node_id = node.id;
    const auto publish = [&]() { PublishNodeRecord(account, ctx.nodes_mutex, node.id, local); };
    // journal 是裸 ofstream,并发 Append 会踩:旧实现靠长持 nodes_lock 顺带
    // 串行,锁收短后由这道门接手——账本写仍串行,真活儿照旧锁外并发。
    const auto with_nodes_lock = [&](auto&& fn) {
        if (ctx.nodes_mutex == nullptr) {
            fn();
            return;
        }
        std::lock_guard<std::mutex> lock(*ctx.nodes_mutex);
        fn();
    };
    const std::string item_tag = item_index >= 0 ? "-i" + std::to_string(item_index) : std::string();
    // 派发序号(workflow 会话归属统一单):loop 重入同一 body 节点时 attempt
    // 恒从 1 起,无序号第二次派发撞名——node stream 独占创建当场失败。
    // 一次 RunNode = 一次派发,重试 attempt 共享同一序号、以 -aN 区分。
    const std::string dispatch_tag =
        ctx.dispatch_seq != nullptr
            ? "-d" + std::to_string(ctx.dispatch_seq->fetch_add(1) + 1)
            : std::string();
    const std::string node_run_id_base = account.run_id + "-" + node.id + item_tag + dispatch_tag;
    // 事件闭包只读本地账:显式 payload 的 attempt 优先,没有时用本次执行
    // 自己的 attempt(起步前失败 = 1)。旧版 value() 的默认参先求值,锁外
    // 读共享槽的 record.attempt——map 交错重试时事件身份串项,病灶在此。
    const auto emit_node_event = [&](const char* type, nlohmann::json payload) {
        int event_attempt = local.attempt > 0 ? local.attempt : 1;
        if (const auto it = payload.find("attempt"); it != payload.end() && it->is_number_integer()) {
            event_attempt = it->get<int>();
        }
        payload["node_id"] = node.id;
        payload["label"] = node.label;
        payload["kind"] = ToString(node.kind);
        payload["attempt"] = event_attempt;
        payload["node_run_id"] = node_run_id_base + "-a" + std::to_string(event_attempt);
        EmitRunEvent(account, type, std::move(payload));
    };

    const auto executor_it = options_.executors.find(node.kind);
    if (executor_it == options_.executors.end()) {
        local.state = NodeState::Failed;
        local.error_code = "no_executor";
        local.error_message = "节点种类 " + ToString(node.kind) + " 没配执行器";
        publish();
        if (ctx.trajectory != nullptr) {
            (void)ctx.trajectory->RecordNodeFailed(node.id, node_run_id_base + "-a1", 1,
                                                   local.error_code, local.error_message, 0, 0,
                                                   std::string());
        }
        if (ctx.v3_account != nullptr) {
            // 失败事实要落稳(没走到 reserve 的死路也铸个身份指认);落不住
            // = 账断,零派发(fail-closed)。
            const NodeExecutionIdentity identity =
                ctx.v3_account->MintExecutionId(node.id, item_index);
            if (!ctx.v3_account->RecordNodeFailed(identity, local.error_code, local.error_message,
                                                  0, 0)) {
                return kOutcomeLedgerBroken;
            }
        }
        emit_node_event(kEventNodeCompleted,
                        nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
        return "error";
    }
    NodeExecutor& executor = *executor_it->second;

    local.state = NodeState::Ready;
    publish();
    const int max_attempts = node.retry.has_value() ? std::max(1, node.retry->attempts) : 1;
    NodeExecResult result;
    // 末次 attempt 的 node 账终态 hash(成功/失败收口都引用它;attempt 循环
    // 外的 CommitOutput 段还要用)。
    std::string node_terminal_hash;
    // 末次 attempt 的节点场引用(GAP-05:编排账 terminal 事件带它;非模型
    // 节点/没接会话账时恒空)。
    NodeSessionRef node_session_ref;

    // 输入先解好(重试不换输入:backoff 等待期间 Store 不变),reserve 的
    // 输入快照也提前到执行之前(§五:reserve 携带输入)。
    auto resolved_input = ResolveTemplate(*ctx.store, node.input);
    if (!resolved_input.has_value()) {
        local.state = NodeState::Failed;
        local.error_code = "resolve_input";
        local.error_message = resolved_input.error().path + ": " + resolved_input.error().message;
        publish();
        if (ctx.journal != nullptr) {
            with_nodes_lock([&] {
                ctx.journal->Append(kEventNodeCompleted, node.id, 1,
                                    nlohmann::json{{"outcome", "error"},
                                                   {"code", local.error_code},
                                                   {"error", local.error_message}});
            });
        }
        if (ctx.trajectory != nullptr) {
            (void)ctx.trajectory->RecordNodeFailed(node.id, node_run_id_base + "-a1", 1,
                                                   local.error_code, local.error_message, 0,
                                                   0, std::string());
        }
        if (ctx.v3_account != nullptr) {
            const NodeExecutionIdentity identity =
                ctx.v3_account->MintExecutionId(node.id, item_index);
            if (!ctx.v3_account->RecordNodeFailed(identity, local.error_code, local.error_message,
                                                  0, 0)) {
                return kOutcomeLedgerBroken;
            }
        }
        emit_node_event(kEventNodeCompleted,
                        nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
        return "error";
    }

    // 编排账 v3:reserve nodeExecution 与输入快照 → dispatched(实际已派
    // 发)。写不住 = 节点不执行、零派发(fail-closed,§五 pipeline)。
    NodeExecutionIdentity identity;
    std::string adopt_output_id;
    if (ctx.v3_account != nullptr) {
        auto reserved = ctx.v3_account->ReserveNodeExecution(node.id, ToString(node.kind),
                                                             item_index, resolved_input->value);
        if (!reserved.has_value()) {
            local.state = NodeState::Failed;
            local.error_code = "account_reserve_failed";
            local.error_message = "编排账 reserve 落不稳[" + reserved.error().stage + "]: " +
                                   reserved.error().error_code;
            publish();
            emit_node_event(kEventNodeCompleted,
                            nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
            return kOutcomeLedgerBroken;
        }
        identity = std::move(*reserved);
        if (!ctx.v3_account->RecordNodeDispatched(identity)) {
            local.state = NodeState::Failed;
            local.error_code = "account_dispatch_failed";
            local.error_message = "编排账派发事实落不住,节点停跑(fail closed)";
            publish();
            emit_node_event(kEventNodeCompleted,
                            nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
            return kOutcomeLedgerBroken;
        }
        // 悬置候选(保存原件后崩溃):到达本节点时采纳,不重跑执行(§十)。
        if (ctx.dangling != nullptr) {
            const auto pending = ctx.dangling->find(node.id);
            if (pending != ctx.dangling->end()) {
                adopt_output_id = pending->second.output_id;
                result.ok = true;
                result.output = pending->second.payload;
            }
        }
    }
    const bool adopted_candidate = !adopt_output_id.empty();

    for (int attempt = 1; attempt <= max_attempts; ++attempt) {
        local.attempt = attempt;
        identity.attempt = attempt;
        // 取消检查:每个 attempt 之前看一眼。
        if (ctx.cancel != nullptr && ctx.cancel->load()) {
            local.state = NodeState::Cancelled;
            publish();
            if (ctx.v3_account != nullptr) {
                (void)ctx.v3_account->RecordNodeCancelled(node.id, identity.node_execution_id,
                                                          "cancelled");
            }
            emit_node_event(kEventNodeCompleted, nlohmann::json{{"outcome", "cancelled"}});
            return "cancelled";
        }
        // 预算准入(AR-04):每个真实 attempt 开跑前过同一道门——预留步数
        // (重试也计)、查总时限、Tool 身份预留工具调用、对账已累计
        // tokens。采纳的悬置候选是上个进程已付账的执行,只续校验与提交,
        // 不再审一次、不再收一遍额度。
        if (!adopted_candidate) {
            auto denial = AdmitNodeAttempt(ctx, node);
            if (denial.has_value()) {
                local.state = NodeState::Failed;
                local.error_code = denial->code;
                local.error_message = denial->message;
                publish();
                const std::string node_run_id = node_run_id_base + "-a" + std::to_string(attempt);
                if (ctx.journal != nullptr) {
                    with_nodes_lock([&] {
                        ctx.journal->Append(kEventNodeCompleted, node.id, attempt,
                                            nlohmann::json{{"outcome", "error"},
                                                           {"code", denial->code},
                                                           {"error", denial->message}});
                    });
                }
                if (ctx.trajectory != nullptr) {
                    (void)ctx.trajectory->RecordNodeFailed(node.id, node_run_id, attempt,
                                                           denial->code, denial->message, 0, 0,
                                                           std::string());
                }
                if (ctx.v3_account != nullptr) {
                    // 派发事实已落,拒绝事实也要落稳(fail closed)。
                    if (!ctx.v3_account->RecordNodeFailed(identity, denial->code, denial->message,
                                                          0, 0)) {
                        emit_node_event(kEventNodeCompleted,
                                        nlohmann::json{{"outcome", "error"},
                                                       {"code", denial->code}});
                        return kOutcomeLedgerBroken;
                    }
                }
                emit_node_event(kEventNodeCompleted,
                                nlohmann::json{{"outcome", "error"}, {"code", denial->code}});
                return "budget_exhausted";
            }
        }
        local.state = NodeState::Running;
        local.started_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
        publish();
        if (ctx.journal != nullptr) {
            nlohmann::json journal_payload{{"kind", ToString(node.kind)}};
            if (item_index >= 0) journal_payload["item"] = item_index;
            with_nodes_lock([&] {
                ctx.journal->Append(kEventNodeStarted, node.id, attempt, std::move(journal_payload));
            });
        }
        // Execute 不持账面锁:真活儿(工具/网络/模型)并发跑,账本写经
        // nodes_mutex 串行(提交口/收账口),本地执行账全程无锁。

        NodeExecRequest request;
        request.definition = ctx.definition;
        request.node = &node;
        request.run_id = account.run_id;
        request.node_run_id = node_run_id_base + "-a" + std::to_string(attempt);
        request.attempt = attempt;
        request.store = ctx.store;
        request.cancel = ctx.cancel;
        request.resolved_input = resolved_input->value;

        // 编排账:node attempt 账 + 派发事实(§15.6)。fail closed——开不
        // 出账的节点不执行,不一边断账一边调度(§3.6)。次序:先开卷再落
        // 派发——派发事实带 child 引用,子文件在场才不造孤儿边;两步之间
        // 崩溃时子账按后台派工核(有 parent_run_id、无 parent_call_id),
        // 账不裂。
        std::unique_ptr<runtime::TrajectoryWorkflowNodeBridge> node_trajectory;
        if (ctx.trajectory != nullptr) {
            auto spawned = ctx.trajectory->SpawnNodeStream(node.id, request.node_run_id, attempt,
                                                           ToString(node.kind), item_index);
            if (!spawned.has_value()) {
                local.state = NodeState::Failed;
                local.error_code = "trajectory_node_start_failed";
                local.error_message =
                    "node 账开张失败[" + spawned.error().stage + "]: " + spawned.error().error_code;
                publish();
                (void)ctx.trajectory->RecordNodeFailed(node.id, request.node_run_id, attempt,
                                                       local.error_code, local.error_message, 0,
                                                       0, std::string());
                emit_node_event(kEventNodeCompleted,
                                nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
                return "error";
            }
            node_trajectory = std::move(*spawned);
            request.trajectory = node_trajectory.get();
            if (!ctx.trajectory->RecordNodeDispatched(
                    node.id, request.node_run_id, attempt, ToString(node.kind), item_index,
                    hooks::Sha256Hex(request.resolved_input.dump()))) {
                local.state = NodeState::Failed;
                local.error_code = "trajectory_broken";
                local.error_message = "编排账写不住派发事实,节点停跑(fail closed)";
                publish();
                const std::string broken_hash =
                    node_trajectory->Finish(false, false, local.error_code);
                (void)ctx.trajectory->RecordNodeFailed(node.id, request.node_run_id, attempt,
                                                       local.error_code, local.error_message, 0,
                                                       0, broken_hash);
                emit_node_event(kEventNodeCompleted,
                                nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
                return "error";
            }
        }

        // 节点独立场 v3(GAP-05):模型节点(llm/agent/skill)本次 attempt 开
        // 自己的 v3 session——父 session 落 spawn 边、首行 systemMeta 带
        // nodeExecutionRef,usage 经会话树进 /usage 主账口径。fail closed:
        // 场开不出,节点不执行。采纳悬置候选不重开(上个进程已执行过)。
        std::unique_ptr<runtime::TrajectoryWorkflowNodeBridge> node_session;
        if (ctx.v3_account != nullptr && ctx.node_sessions != nullptr && !adopted_candidate &&
            IsModelNodeKind(node.kind)) {
            auto spawned = ctx.node_sessions->Open(identity, node, attempt);
            if (!spawned.has_value()) {
                local.state = NodeState::Failed;
                local.error_code = "node_session_start_failed";
                local.error_message = "节点场开张失败[" + spawned.error().stage + "]: " +
                                      spawned.error().error_code;
                publish();
                if (!ctx.v3_account->RecordNodeFailed(identity, local.error_code,
                                                      local.error_message, 0, 0)) {
                    emit_node_event(kEventNodeCompleted,
                                    nlohmann::json{{"outcome", "error"},
                                                   {"code", local.error_code}});
                    return kOutcomeLedgerBroken;
                }
                emit_node_event(kEventNodeCompleted,
                                nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
                return "error";
            }
            node_session = std::move(spawned->bridge);
            node_session_ref = std::move(spawned->ref);
            request.trajectory = node_session.get();
        }

        // 到这里，输入已解好、执行器也找着了；此刻才算真正交办。终端据
        // 这条回执告诉用户“中书省已经接到”，不拿预备状态冒充已发送。
        // 采纳悬置候选的执行不重发 started——派发事实在上个进程已落账。
        if (!adopted_candidate) {
            emit_node_event(kEventNodeStarted,
                            nlohmann::json{{"attempt", attempt},
                                           {"max_attempts", max_attempts},
                                           {"input", request.resolved_input}});
            result = executor.Execute(request);
        }
        // node attempt 账收口(在账本锁外;bridge 自带锁):终态 hash 回填
        // 编排事实,verifier 据此逐位对账。
        if (node_trajectory != nullptr) {
            node_terminal_hash = node_trajectory->Finish(result.ok, /*cancelled=*/false,
                                                         result.ok ? std::string()
                                                                   : result.error_code);
        }
        // 节点场收口:session.ended 落稳回末行 hash,编排账 terminal 事件
        // 引用它(与 v2 桥同一只口,对账口径不变)。
        if (node_session != nullptr) {
            node_terminal_hash = node_session->Finish(result.ok, /*cancelled=*/false,
                                                      result.ok ? std::string()
                                                                : result.error_code);
            node_session_ref.terminal_hash = node_terminal_hash;
        }
        local.ended_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
        if (result.tokens_overflow) {
            local.tokens_overflow = true;
        } else if (!local.tokens_overflow) {
            const auto next = api::usage_observation::CheckedAdd(local.tokens_used, result.tokens_used);
            if (next) local.tokens_used = *next;
            else local.tokens_overflow = true;
        }
        // 收账口(run 级共账,持锁):tokens 在此累计实际用量,节点投影
        // 一并整笔提交。AR-04 起 tool_calls 不在这记——旧账"失败的任意
        // 节点都冒充一次工具调用"删了;工具计数改由预算准入口按 Tool
        // 节点 attempt 预留(成功/失败/重试都计),与 tokens 的读改写
        // 同走这把锁。
        with_nodes_lock([&] {
            if (result.tokens_overflow) {
                account.tokens_overflow = true;
            } else if (!account.tokens_overflow) {
                const auto next = api::usage_observation::CheckedAdd(account.tokens_used, result.tokens_used);
                if (next) account.tokens_used = *next;
                else account.tokens_overflow = true;
            }
            account.nodes[node.id] = local;
        });

        if (result.ok) break;
        // 可重试判定:稳定 code 白名单;空白名单认默认可重试档(超时/
        // 限流/瞬时网络一类执行器报上来的)。采纳的悬置候选不走重试——
        // 它代表已完成的执行,只续校验与提交(§十)。
        bool retryable = false;
        if (!adopted_candidate && node.retry.has_value() && attempt < max_attempts) {
            if (node.retry->when.empty()) {
                retryable = result.error_code == "timeout" || result.error_code == "rate_limited" ||
                            result.error_code == "transient_network" || result.error_code == "transient";
            } else {
                retryable = std::find(node.retry->when.begin(), node.retry->when.end(), result.error_code) !=
                            node.retry->when.end();
            }
        }
        if (retryable) {
            local.state = NodeState::RetryWait;
            publish();
            if (ctx.journal != nullptr) {
                with_nodes_lock([&] {
                    ctx.journal->Append(kEventNodeRetrying, node.id, attempt,
                                        nlohmann::json{{"code", result.error_code},
                                                       {"attempt", attempt},
                                                       {"max_attempts", max_attempts}});
                });
            }
            // 编排账:重试是编排事实不是终态;本 attempt 的 node 账已自己
            // 收成 run.failed(新 attempt 新开文件,§3.6)。
            if (ctx.trajectory != nullptr) {
                ctx.trajectory->RecordNodeRetrying(node.id, request.node_run_id, attempt,
                                                   max_attempts, result.error_code);
            }
            emit_node_event(kEventNodeRetrying,
                            nlohmann::json{{"attempt", attempt},
                                           {"max_attempts", max_attempts},
                                           {"code", result.error_code}});
            // 编排账 v3:重试是编排事实不是终态(非关键投影)。
            if (ctx.v3_account != nullptr) {
                ctx.v3_account->RecordNodeRetrying(identity, max_attempts, result.error_code);
            }
            // backoff 等待:受取消打断。fake clock 下 wait 缩为 0(单测不
            // 靠 sleep 赌时序)。批五:阶梯与等待走公共退避件;定义里的
            // jitter 仍不启用(声明了未接线是现状,开了改节奏,另立一批)。
            if (node.retry.has_value()) {
                runtime::BackoffPolicy policy;
                policy.kind = node.retry->backoff == BackoffKind::Exponential
                                  ? runtime::BackoffPolicy::Kind::Exponential
                                  : runtime::BackoffPolicy::Kind::Fixed;
                policy.initial_ms = node.retry->initial_ms;
                policy.max_ms = node.retry->max_ms;
                policy.jitter = false;
                const auto wait = runtime::BackoffWaitMs(policy, static_cast<std::uint32_t>(attempt));
                if (wait.has_value()) {
                    // 取消打断只截断等待;收口由下一轮 attempt 顶上的取消
                    // 检查做(旧形状如此,不在这里提前 return)。
                    (void)runtime::WaitBackoffCancellable(*wait, ctx.cancel);
                }
            }
            local.state = NodeState::Ready;
            publish();
            continue;
        }
        local.state = NodeState::Failed;
        local.error_code = result.error_code;
        local.error_message = result.error_message;
        publish();
        if (ctx.journal != nullptr) {
            with_nodes_lock([&] {
                ctx.journal->Append(kEventNodeCompleted, node.id, attempt,
                                    nlohmann::json{{"outcome", "error"},
                                                   {"code", result.error_code},
                                                   {"error", result.error_message}});
            });
        }
        if (ctx.trajectory != nullptr) {
            (void)ctx.trajectory->RecordNodeFailed(
                node.id, request.node_run_id, attempt, result.error_code, result.error_message,
                result.duration_ms, result.tokens_used, node_terminal_hash);
        }
        if (ctx.v3_account != nullptr) {
            // 失败事实落稳是关键:落不住 = 账断,零派发。
            if (!ctx.v3_account->RecordNodeFailed(identity, result.error_code, result.error_message,
                                                  result.duration_ms, result.tokens_used,
                                                  &node_session_ref)) {
                emit_node_event(kEventNodeCompleted,
                                nlohmann::json{{"outcome", "error"}, {"code", result.error_code}});
                return kOutcomeLedgerBroken;
            }
        }
        emit_node_event(kEventNodeCompleted,
                        nlohmann::json{{"outcome", "error"},
                                       {"code", result.error_code},
                                       {"duration_ms", result.duration_ms},
                                       {"tokens", result.tokens_used}});
        return "error";
    }

    // CommitOutput:原子落账。循环迭代里同节点重入走覆写(meta 记轮次),
    // 首写与覆写都算落账成功——"半份 output"仍不可能:Execute 只产候选,
    // 这里一次性换入。
    if (result.ok) {
        // 编排账 v3 的提交门(§五):校验 → 原件落稳 → output.commit 落稳
        // → 才发布 Store、放行后继。校验不过:候选照常保存,不提交 success、
        // 不推进 success 边。
        if (ctx.v3_account != nullptr) {
            const OutputValidation validation = ValidateNodeOutput(node, result.output);
            if (!validation.passed) {
                ctx.v3_account->SaveRejectedCandidate(identity, result.output, validation,
                                                      adopt_output_id);
                local.state = NodeState::Failed;
                local.error_code = "output_validation_failed";
                local.error_message = "产物不合 output_schema(" + node.id + ")";
                publish();
                if (!ctx.v3_account->RecordNodeFailed(identity, local.error_code,
                                                      local.error_message, result.duration_ms,
                                                      result.tokens_used)) {
                    emit_node_event(kEventNodeCompleted,
                                    nlohmann::json{{"outcome", "error"},
                                                   {"code", local.error_code}});
                    return kOutcomeLedgerBroken;
                }
                emit_node_event(kEventNodeCompleted,
                                nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
                return "error";
            }
            auto commit = ctx.v3_account->CommitNodeOutput(identity, result.output, validation,
                                                           adopt_output_id);
            if (!commit.has_value()) {
                local.state = NodeState::Failed;
                local.error_code = "account_commit_failed";
                local.error_message = "产物提交落不稳[" + commit.error().stage + "]: " +
                                       commit.error().error_code;
                publish();
                emit_node_event(kEventNodeCompleted,
                                nlohmann::json{{"outcome", "error"}, {"code", local.error_code}});
                return kOutcomeLedgerBroken;  // 不发布成功、后继零派发
            }
            // 采纳件已消费:悬置候选出队,防 loop 重入误再采纳。
            if (ctx.dangling != nullptr && !adopt_output_id.empty()) {
                ctx.dangling->erase(node.id);
            }
        }
        ctx.store->CommitOutputOverwrite(node.id, result.output);
        // 本项产物当场交还调用方(map 并发用):store 的 body 键在并发下是
        // 共用垫,回头 GetOutput 取到的是"最后一只 commit 的",不是自己那份。
        if (committed_output != nullptr) *committed_output = result.output;
        local.state = NodeState::Succeeded;
        local.agent_name = result.agent_name;
        publish();
        // 回执身份(阶段 5):自定义 Agent 节点带 resolved 名,事件与
        // journal 不冒用户写的短名。
        if (ctx.journal != nullptr) {
            nlohmann::json completed = nlohmann::json{{"outcome", result.empty ? "empty" : "success"},
                                                      {"output", result.output},
                                                      {"tokens", result.tokens_used},
                                                      {"duration_ms", result.duration_ms}};
            if (!result.agent_name.empty()) completed["agent"] = result.agent_name;
            with_nodes_lock([&] {
                ctx.journal->Append(kEventNodeCompleted, node.id, local.attempt, completed);
            });
        }
        if (ctx.trajectory != nullptr) {
            (void)ctx.trajectory->RecordNodeCompleted(
                node.id, node_run_id_base + "-a" + std::to_string(local.attempt), local.attempt,
                result.empty ? "empty" : "success", result.duration_ms, result.tokens_used,
                result.agent_name, hooks::Sha256Hex(result.output.dump()), node_terminal_hash);
        }
        nlohmann::json event_payload = nlohmann::json{{"outcome", result.empty ? "empty" : "success"},
                                                      {"duration_ms", result.duration_ms},
                                                      {"tokens", result.tokens_used}};
        if (!result.agent_name.empty()) event_payload["agent"] = result.agent_name;
        if (ctx.v3_account != nullptr) {
            // 收口事实落稳:commit 已落(下游可消费),completed 落不住时账
            // 断、整场停明确失败态——恢复重放按 commit 判成功、补内存,不
            // 重跑副作用(§十)。
            if (!ctx.v3_account->RecordNodeCompleted(identity, result.empty ? "empty" : "success",
                                                     result.duration_ms, result.tokens_used,
                                                     &node_session_ref)) {
                emit_node_event(kEventNodeCompleted, event_payload);
                return kOutcomeLedgerBroken;
            }
        }
        emit_node_event(kEventNodeCompleted, event_payload);
        return result.empty ? "empty" : "success";
    }
    local.state = NodeState::Failed;
    publish();
    emit_node_event(kEventNodeCompleted, nlohmann::json{{"outcome", "error"}});
    return "error";
}

std::string WorkflowRuntime::RunAsync(const ExecutionContext& ctx, const WorkflowNode& node) {
    WorkflowRunSummary& account = *ctx.account;
    const auto body_it = ctx.definition->node_map.find(node.async_body);
    if (body_it == ctx.definition->node_map.end()) return "error";  // validator 已给细账

    {
        std::scoped_lock lock(*ctx.nodes_mutex);
        NodeRunRecord& record = account.nodes[node.id];
        record.node_id = node.id;
        record.attempt = 1;
        record.state = NodeState::WaitingIo;
        record.started_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
    }
    account.state = RunState::WaitingIo;
    if (ctx.journal != nullptr) {
        ctx.journal->Append(kEventNodeStarted, node.id, 1,
                            nlohmann::json{{"kind", "async"}});
        ctx.journal->Append(kEventNodeWaiting, node.id, 1,
                            nlohmann::json{{"kind", "io"}, {"body", node.async_body}});
    }
    if (ctx.trajectory != nullptr) {
        ctx.trajectory->RecordNodeWaiting(node.id, "io", node.async_body);
    }
    if (ctx.v3_account != nullptr) {
        ctx.v3_account->RecordNodeWaiting(node.id, "io", "等待 async body 完成", node.async_body);
    }

    // 步数/预算准入(AR-04):body 的 attempt 在 RunNode 的准入口过闸
    // (预留步数、查时限、对账共账),这里不再另设一道手动步数闸。

    std::atomic<bool> body_cancel{false};
    ExecutionContext body_ctx = ctx;
    body_ctx.cancel = &body_cancel;
    const WorkflowNode& body = body_it->second;
    auto future = std::async(std::launch::async, [this, body_ctx, &body]() {
        nlohmann::json output;
        const std::string outcome = RunNode(body_ctx, body, &output);
        return std::pair<std::string, nlohmann::json>{outcome, std::move(output)};
    });

    bool cancelled = false;
    bool timed_out = false;
    while (future.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
        if (ctx.cancel != nullptr && ctx.cancel->load()) {
            cancelled = true;
            body_cancel.store(true);
        }
        // 总时限(AR-04 同码收口):与所有准入口同一把尺、同一个码——
        // async 的等待边界不另立门户。
        if (OverrunTotalTimeout(ctx.definition->limits, ctx.started_ms)) {
            timed_out = true;
            body_cancel.store(true);
        }
    }
    auto [outcome, output] = future.get();
    account.state = RunState::Running;

    // 编排账断(body 侧已停零派发):等待节点同样收失败态,不吞。
    if (outcome == kOutcomeLedgerBroken) {
        std::scoped_lock lock(*ctx.nodes_mutex);
        NodeRunRecord& record = account.nodes[node.id];
        record.state = NodeState::Failed;
        record.error_code = "orchestration_ledger_broken";
        return kOutcomeLedgerBroken;
    }

    std::scoped_lock lock(*ctx.nodes_mutex);
    NodeRunRecord& record = account.nodes[node.id];
    record.ended_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
    if (cancelled) {
        record.state = NodeState::Cancelled;
        record.error_code = "cancelled";
        record.error_message = "async 等待被取消";
        return "cancelled";
    }
    if (timed_out) {
        record.state = NodeState::Failed;
        record.error_code = "timeout";
        record.error_message = TotalTimeoutMessage(ctx.definition->limits);
        account.state = RunState::BudgetExhausted;
        account.error_code = "timeout";
        account.error_message = record.error_message;
        return "budget_exhausted";
    }
    if (outcome == "success" || outcome == "empty") {
        ctx.store->CommitOutputOverwrite(node.id, output);
        record.state = NodeState::Succeeded;
        if (ctx.journal != nullptr) {
            ctx.journal->Append(kEventNodeCompleted, node.id, 1,
                                nlohmann::json{{"outcome", outcome}, {"output", output}});
        }
        return outcome;
    }
    if (outcome == "cancelled") {
        record.state = NodeState::Cancelled;
        record.error_code = "cancelled";
        return "cancelled";
    }
    if (outcome == "budget_exhausted") {
        // body 的预算准入口已把 run 共账收成 BudgetExhausted;等待壳在
        // future 汇合后那句 account.state = Running 别把终态盖掉,这里
        // 恢复(码与话沿用准入口落的)。
        record.state = NodeState::Failed;
        record.error_code = account.error_code;
        record.error_message = account.error_message;
        account.state = RunState::BudgetExhausted;
        return "budget_exhausted";
    }
    const NodeRunRecord& body_record = account.nodes.at(node.async_body);
    record.state = outcome == "skipped" ? NodeState::Skipped : NodeState::Failed;
    record.error_code = body_record.error_code;
    record.error_message = body_record.error_message;
    return outcome;
}

// ---------------------------------------------------------------------------
// 并行、map、reduce、switch(第 3 批)
// ---------------------------------------------------------------------------

namespace {

// ConditionOp 评估(纯函数,switch 用):只读结构化值,禁 eval。
bool EvaluateCondition(lubancode::workflow::ConditionOp op, const nlohmann::json* value,
                       const nlohmann::json& literal) {
    using CO = lubancode::workflow::ConditionOp;
    switch (op) {
        case CO::Exists:
            return value != nullptr && !value->is_null();
        case CO::NotExists:
            return value == nullptr || value->is_null();
        case CO::Equals:
            return value != nullptr && *value == literal;
        case CO::NotEquals:
            return value == nullptr || !(*value == literal);
        case CO::GreaterThan:
            return value != nullptr && value->is_number() && literal.is_number() &&
                   value->get<double>() > literal.get<double>();
        case CO::LessThan:
            return value != nullptr && value->is_number() && literal.is_number() &&
                   value->get<double>() < literal.get<double>();
        case CO::Contains:
            if (value == nullptr) return false;
            if (value->is_array()) {
                for (const auto& item : *value) {
                    if (item == literal) return true;
                }
                return false;
            }
            if (value->is_string() && literal.is_string()) {
                return value->get<std::string>().find(literal.get<std::string>()) != std::string::npos;
            }
            return false;
        case CO::StartsWith:
            return value != nullptr && value->is_string() && literal.is_string() &&
                   value->get<std::string>().rfind(literal.get<std::string>(), 0) == 0;
        case CO::NonEmpty:
            if (value == nullptr) return false;
            if (value->is_array()) return !value->empty();
            if (value->is_string()) return !value->get<std::string>().empty();
            return false;
    }
    return false;
}

// 从 ${...} 字符串剥出内层路径(非引用原样返回,当字面量路径走 store 下钻)。
std::string StripRefBraces(const std::string& path) {
    if (path.size() > 4 && path.front() == '$' && path[1] == '{' && path.back() == '}') {
        return path.substr(2, path.size() - 3);
    }
    return path;
}

}  // namespace

std::string WorkflowRuntime::EvaluateSwitch(const WorkflowDefinition& /*def*/, const WorkflowNode& node,
                                            const Store& store) const {
    for (const auto& c : node.conditions) {
        const std::string ref = StripRefBraces(c.path);
        // switch 条件只读 store(inputs/nodes/run);不中就落下一条。
        std::optional<nlohmann::json> resolved;
        if (auto r = ResolveRef(store, ref); r.has_value()) {
            resolved = std::move(*r);
        }
        const nlohmann::json* value = resolved.has_value() ? &*resolved : nullptr;
        if (EvaluateCondition(c.op, value, c.literal)) {
            return c.to;
        }
    }
    return node.default_to;  // 可空:都不中且无 default -> 空(主循环收 skipped)
}

std::string WorkflowRuntime::RunLoop(const ExecutionContext& ctx, const WorkflowNode& node) {
    WorkflowRunSummary& account = *ctx.account;
    const WorkflowDefinition& def = *ctx.definition;
    // AR-03:同 RunNode——本地执行账 + 提交口。body 若含 parallel/map,
    // worker 会并发经提交口写 account.nodes,这里不再长期持有共享槽引用。
    NodeRunRecord local;
    local.node_id = node.id;
    local.state = NodeState::Running;
    local.started_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
    const auto publish = [&]() { PublishNodeRecord(account, ctx.nodes_mutex, node.id, local); };
    publish();

    const auto fail = [&](const std::string& code, const std::string& message) {
        local.state = NodeState::Failed;
        local.error_code = code;
        local.error_message = message;
        publish();
        return std::string("error");
    };
    const auto resolve_bound = [&](const nlohmann::json& spec, const char* field)
        -> std::expected<int, std::string> {
        auto resolved = ResolveTemplate(*ctx.store, spec);
        if (!resolved.has_value()) {
            return std::unexpected(std::string(field) + " 解析失败: " + resolved.error().message);
        }
        if (!resolved->value.is_number_integer()) {
            return std::unexpected(std::string(field) + " 必须解析成整数");
        }
        const int value = resolved->value.get<int>();
        if (value <= 0) return std::unexpected(std::string(field) + " 必须大于 0");
        return value;
    };

    const auto min_iterations = resolve_bound(node.loop_min_iterations, "min_iterations");
    if (!min_iterations.has_value()) return fail("bad_loop_min", min_iterations.error());
    const auto max_iterations = resolve_bound(node.loop_max_iterations, "max_iterations");
    if (!max_iterations.has_value()) return fail("bad_loop_max", max_iterations.error());
    if (*min_iterations > *max_iterations) {
        return fail("loop_min_exceeds_max", "min_iterations 不能大于 max_iterations");
    }
    if (*max_iterations > node.loop_hard_limit) {
        return fail("loop_limit_exceeds_hard_limit",
                    "max_iterations 越过 hard_limit(" + std::to_string(node.loop_hard_limit) + ")");
    }

    int completed = 0;
    nlohmann::json history = nlohmann::json::array();
    nlohmann::json previous = nullptr;
    if (const auto saved = ctx.store->GetOutput(node.id); saved.has_value() && saved->is_object()) {
        completed = saved->value("completed_iterations", 0);
        if (const auto it = saved->find("history"); it != saved->end() && it->is_array()) history = *it;
        if (const auto it = saved->find("last"); it != saved->end()) previous = *it;
        if (saved->value("condition_met", false) && completed >= *min_iterations) {
            local.state = NodeState::Succeeded;
            publish();
            return "success";
        }
        if (saved->value("exhausted", false) || completed >= *max_iterations) {
            local.state = NodeState::Succeeded;
            publish();
            return "exhausted";
        }
    }

    while (completed < *max_iterations) {
        if (ctx.cancel != nullptr && ctx.cancel->load()) {
            local.state = NodeState::Cancelled;
            publish();
            return "cancelled";
        }
        const int iteration = completed + 1;
        nlohmann::json loop_context{{"iteration", iteration},
                                    {"completed_iterations", completed},
                                    {"previous", previous},
                                    {"history", history},
                                    {"condition_met", false},
                                    {"exhausted", false}};
        ctx.store->CommitOutputOverwrite(node.id, loop_context);
        ctx.store->UpdateMeta(node.id, nlohmann::json{{"iteration", iteration}, {"complete", false}});
        if (ctx.journal != nullptr) {
            ctx.journal->Append(kEventLoopIterationStarted, node.id, iteration,
                                nlohmann::json{{"iteration", iteration}});
        }
        if (ctx.trajectory != nullptr) {
            ctx.trajectory->RecordLoopIterationStarted(node.id, iteration);
        }
        if (ctx.v3_account != nullptr) {
            ctx.v3_account->RecordLoopIterationStarted(node.id, iteration);
        }

        nlohmann::json outputs = nlohmann::json::object();
        for (const auto& body_id : node.loop_body) {
            if (ctx.cancel != nullptr && ctx.cancel->load()) {
                local.state = NodeState::Cancelled;
                publish();
                return "cancelled";
            }
            // 预算准入(AR-04):body 的真实节点 attempt 在 RunNode 的
            // 准入口过闸(步数/时限/共账),这里不再另设手动闸;parallel
            // 容器的访问在派发口记步——与主循环同一本账。
            const auto body = def.node_map.find(body_id);
            if (body == def.node_map.end()) return fail("unknown_loop_body", "loop body 节点不存在: " + body_id);
            ctx.store->UpdateMeta(body_id, nlohmann::json{{"iteration", iteration}});
            nlohmann::json output;
            std::string outcome;
            if (body->second.kind == NodeKind::Parallel) {
                if (auto denial = AdmitControlVisit(ctx); denial.has_value()) {
                    local.state = NodeState::Failed;
                    local.error_code = denial->code;
                    local.error_message = denial->message;
                    publish();
                    return "budget_exhausted";
                }
                outcome = RunParallel(ctx, body->second);
                if (const auto joined = ctx.store->GetOutput(body_id); joined.has_value()) {
                    output = *joined;
                }
            } else {
                outcome = RunNode(ctx, body->second, &output);
            }
            if (outcome == kOutcomeLedgerBroken) {
                local.state = NodeState::Failed;
                local.error_code = "orchestration_ledger_broken";
                publish();
                return kOutcomeLedgerBroken;
            }
            if (outcome == "budget_exhausted") {
                // 码与话已由准入口落在 run 共账,loop 账如实引用。
                local.state = NodeState::Failed;
                local.error_code = account.error_code;
                local.error_message = account.error_message;
                publish();
                return "budget_exhausted";
            }
            if (outcome == "cancelled") {
                local.state = NodeState::Cancelled;
                publish();
                return "cancelled";
            }
            if (outcome == "error" || outcome == "skipped") {
                return fail("loop_body_failed", body_id + " 返回 " + outcome);
            }
            outputs[body_id] = std::move(output);
        }

        std::optional<nlohmann::json> resolved;
        if (auto value = ResolveRef(*ctx.store, StripRefBraces(node.loop_until->path)); value.has_value()) {
            resolved = std::move(*value);
        }
        const bool condition_met =
            EvaluateCondition(node.loop_until->op, resolved.has_value() ? &*resolved : nullptr,
                              node.loop_until->literal);
        completed = iteration;
        nlohmann::json last{{"iteration", iteration}, {"outputs", std::move(outputs)},
                            {"condition_met", condition_met}};
        history.push_back(last);
        previous = last;
        const bool exhausted = completed >= *max_iterations && !(condition_met && completed >= *min_iterations);
        nlohmann::json output{{"iteration", iteration},
                              {"completed_iterations", completed},
                              {"previous", history.size() > 1 ? history[history.size() - 2] : nlohmann::json(nullptr)},
                              {"last", last},
                              {"history", history},
                              {"condition_met", condition_met},
                              {"exhausted", exhausted}};
        ctx.store->CommitOutputOverwrite(node.id, output);
        ctx.store->UpdateMeta(node.id, nlohmann::json{{"iteration", iteration}, {"complete", true}});
        if (ctx.journal != nullptr) {
            ctx.journal->Append(kEventLoopIterationCompleted, node.id, iteration,
                                nlohmann::json{{"iteration", iteration},
                                               {"condition_met", condition_met},
                                               {"exhausted", exhausted},
                                               {"output", output}});
            ctx.journal->SaveCheckpoint(ctx.journal->last_seq(), ctx.store->ToJson());
        }
        if (ctx.trajectory != nullptr) {
            ctx.trajectory->RecordLoopIterationCompleted(node.id, iteration, condition_met);
            (void)ctx.trajectory->RecordCheckpointSaved(
                hooks::Sha256Hex(ctx.store->ToJson().dump()));
        }
        if (ctx.v3_account != nullptr) {
            ctx.v3_account->RecordLoopIterationCompleted(node.id, iteration, condition_met);
            // 轮末 checkpoint 是恢复水位:文件+提交事件都落稳才继续(§十)。
            auto checkpoint = ctx.v3_account->CommitCheckpoint(ctx.store->ToJson());
            if (!checkpoint.has_value()) {
                local.state = NodeState::Failed;
                local.error_code = "checkpoint_commit_failed";
                local.error_message = "轮末 checkpoint 落不稳[" + checkpoint.error().stage + "]: " +
                                       checkpoint.error().error_code;
                publish();
                return kOutcomeLedgerBroken;
            }
        }
        if (condition_met && completed >= *min_iterations) {
            local.state = NodeState::Succeeded;
            local.ended_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
            publish();
            if (ctx.journal != nullptr) {
                ctx.journal->Append(kEventNodeCompleted, node.id, completed,
                                    nlohmann::json{{"outcome", "success"}, {"output", output}});
            }
            return "success";
        }
    }

    local.state = NodeState::Succeeded;
    local.ended_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();
    publish();
    if (ctx.journal != nullptr) {
        ctx.journal->Append(kEventNodeCompleted, node.id, completed,
                            nlohmann::json{{"outcome", "exhausted"},
                                           {"output", ctx.store->GetOutput(node.id).value_or(nlohmann::json::object())}});
    }
    return "exhausted";
}

std::string WorkflowRuntime::RunParallel(const ExecutionContext& ctx, const WorkflowNode& node) {
    WorkflowRunSummary& account = *ctx.account;
    const WorkflowDefinition& def = *ctx.definition;

    const int global_cap = std::max(1, def.limits.max_concurrency);
    const int node_cap = node.max_concurrency > 0 ? node.max_concurrency : global_cap;
    // 全局、节点两层帽取最小(provider/tool 层帽由各执行器自己再收)。
    const int effective_cap = std::min(global_cap, node_cap);

    // AR-03:本地执行账 + 提交口(同 RunNode)。join 判定都在 worker 汇合
    // 之后,本地读即可;共享槽只在提交口碰。
    NodeRunRecord local;
    local.node_id = node.id;
    local.state = NodeState::Running;
    const auto publish = [&]() { PublishNodeRecord(account, ctx.nodes_mutex, node.id, local); };
    publish();
    if (ctx.journal != nullptr) {
        ctx.journal->Append(kEventBranchStarted, node.id, 0,
                            nlohmann::json{{"branches", node.branches}, {"cap", effective_cap}});
    }
    if (ctx.trajectory != nullptr) {
        ctx.trajectory->RecordBranchStarted(node.id, node.branches, effective_cap);
    }
    if (ctx.v3_account != nullptr) {
        ctx.v3_account->RecordBranchStarted(node.id, node.branches, effective_cap);
    }

    struct BranchOutcome {
        std::string outcome;
    };
    const std::size_t count = node.branches.size();
    std::vector<BranchOutcome> results(count);
    std::atomic<std::size_t> next_index{0};
    std::atomic<int> succeeded{0};
    std::atomic<int> failed{0};
    std::atomic<bool> cancelled{false};
    // 预算尽(AR-04):任一分支的 attempt 被全局准入口拦下即立旗——
    // worker 不再领新分支,只派已获额度的项。
    std::atomic<bool> budget_stopped{false};

    const auto worker = [&]() {
        while (true) {
            if (ctx.cancel != nullptr && ctx.cancel->load()) {
                cancelled.store(true);
                return;
            }
            if (budget_stopped.load()) return;
            const std::size_t index = next_index.fetch_add(1);
            if (index >= count) return;
            const std::string& branch_id = node.branches[index];
            const auto branch_it = def.node_map.find(branch_id);
            if (branch_it == def.node_map.end()) {
                // AR-03:worker 对共享槽的写同样走提交口——旧实现这里用
                // 一把本地 mutex,与 RunNode 的 nodes_mutex 各锁各的,守
                // 不住同一张 std::map。
                NodeRunRecord br;
                br.node_id = branch_id;
                br.state = NodeState::Failed;
                br.error_code = "unknown_node";
                br.error_message = "parallel 分支不存在";
                PublishNodeRecord(account, ctx.nodes_mutex, branch_id, br);
                results[index].outcome = "error";
                failed.fetch_add(1);
                continue;
            }
            // 分支可以是一条链:沿 success 边跑到头。AR-04:旧实现的分支
            // 自数 guard(max_steps 逐分支各数各的)删了——链上每个真实
            // 节点 attempt 都经 RunNode 的预算准入口进全局账,一把尺罩
            // 到底,环与长链也越不出 max_steps。
            std::string cursor = branch_id;
            std::string branch_outcome;
            while (!cursor.empty()) {
                const auto step_it = def.node_map.find(cursor);
                if (step_it == def.node_map.end()) {
                    branch_outcome = "error";
                    break;
                }
                const WorkflowNode& step = step_it->second;
                // RunNode 只碰自己名下的 Store 分区;account.nodes 的写经
                // 提交口(nodes_mutex)串行,分支间不互踩。
                const std::string outcome = RunNode(ctx, step);
                if (outcome == kOutcomeLedgerBroken) {
                    branch_outcome = outcome;
                    break;
                }
                if (outcome == "budget_exhausted") {
                    branch_outcome = outcome;
                    budget_stopped.store(true);
                    break;
                }
                if (outcome == "error" || outcome == "cancelled") {
                    branch_outcome = outcome;
                    break;
                }
                if (outcome == "skipped") {
                    branch_outcome = "skipped";
                    break;
                }
                cursor = NextNodeFor(def, cursor, outcome);
                if (cursor.empty()) {
                    branch_outcome = "success";
                    break;
                }
            }
            results[index].outcome = branch_outcome.empty() ? "success" : branch_outcome;
            if (branch_outcome == "success") succeeded.fetch_add(1);
            if (branch_outcome == "error") failed.fetch_add(1);
        }
    };

    const std::size_t threads = std::min<std::size_t>(static_cast<std::size_t>(effective_cap), count);
    std::vector<std::thread> pool;
    pool.reserve(threads);
    for (std::size_t i = 0; i < threads; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();

    // 汇合结果:按定义顺序收,不按谁先回来排(单子 Store 一节)。
    nlohmann::json outputs = nlohmann::json::array();
    nlohmann::json unavailable = nlohmann::json::array();
    for (std::size_t i = 0; i < count; ++i) {
        const std::string& branch_id = node.branches[i];
        nlohmann::json entry = nlohmann::json::object();
        entry["branch"] = branch_id;
        entry["outcome"] = results[i].outcome;
        if (auto output = ctx.store->GetOutput(branch_id)) {
            entry["output"] = *output;
        }
        if (results[i].outcome == "skipped" || results[i].outcome == "error") {
            unavailable.push_back(branch_id);
            if (results[i].outcome == "skipped") {
                account.unavailable_sources.push_back(branch_id);
            }
        }
        outputs.push_back(std::move(entry));
    }
    ctx.store->CommitOutputOverwrite(node.id, nlohmann::json{{"outputs", outputs}, {"unavailable", unavailable}});
    if (ctx.journal != nullptr) {
        ctx.journal->Append(kEventJoinCompleted, node.id, 0,
                            nlohmann::json{{"join", ToString(node.join)},
                                           {"succeeded", succeeded.load()},
                                           {"failed", failed.load()},
                                           {"unavailable", unavailable}});
    }
    if (ctx.trajectory != nullptr) {
        ctx.trajectory->RecordJoinCompleted(node.id, ToString(node.join), succeeded.load(),
                                            failed.load(), unavailable);
    }
    if (ctx.v3_account != nullptr) {
        ctx.v3_account->RecordJoinCompleted(node.id, ToString(node.join), succeeded.load(),
                                            failed.load(), unavailable);
    }

    // 编排账断(任一分支 zero-dispatch 收场):整图停,不进 join 判定。
    for (const auto& result : results) {
        if (result.outcome == kOutcomeLedgerBroken) {
            local.state = NodeState::Failed;
            local.error_code = "orchestration_ledger_broken";
            publish();
            return kOutcomeLedgerBroken;
        }
    }

    // join 政策(单子"并行与汇合规矩"五种)。预算尽在先:全局预算是
    // 硬墙,不是汇合态度问题,join 不判。
    if (cancelled.load()) {
        local.state = NodeState::Cancelled;
        publish();
        return "cancelled";
    }
    for (const auto& result : results) {
        if (result.outcome == "budget_exhausted") {
            local.state = NodeState::Failed;
            local.error_code = account.error_code;
            local.error_message = account.error_message;
            publish();
            return "budget_exhausted";
        }
    }
    switch (node.join) {
        case JoinPolicy::All:
            if (failed.load() > 0 || static_cast<int>(count) != succeeded.load()) {
                local.state = NodeState::Failed;
                publish();
                return "error";
            }
            local.state = NodeState::Succeeded;
            publish();
            return "success";
        case JoinPolicy::AllSettled:
            // 全等完,成功与失败一并交下游(论文多源检索缺一路的用法)。
            local.state = NodeState::Succeeded;
            publish();
            return "success";
        case JoinPolicy::Any:
            if (succeeded.load() > 0) {
                local.state = NodeState::Succeeded;
                publish();
                return "success";
            }
            local.state = NodeState::Failed;
            publish();
            return "error";
        case JoinPolicy::Quorum: {
            const int needed = std::max(1, node.join_quorum);
            if (succeeded.load() >= needed) {
                local.state = NodeState::Succeeded;
                publish();
                return "success";
            }
            local.state = NodeState::Failed;
            publish();
            return "error";
        }
        case JoinPolicy::Race:
            // 首个终态便过关,成功失败都算(实现上等全部回来再判;定义时
            // 明示用途窄,单子原文)。
            local.state = succeeded.load() > 0 ? NodeState::Succeeded : NodeState::Failed;
            publish();
            return succeeded.load() > 0 ? "success" : "error";
    }
    local.state = NodeState::Succeeded;
    publish();
    return "success";
}

std::string WorkflowRuntime::RunMap(const ExecutionContext& ctx, const WorkflowNode& node) {
    WorkflowRunSummary& account = *ctx.account;
    const WorkflowDefinition& def = *ctx.definition;

    // AR-03:本地执行账 + 提交口(同 RunNode)。map 节点自身跑在调度
    // 线程,但并发项的 RunNode 会经提交口写共享槽,这里不持裸引用。
    NodeRunRecord local;
    local.node_id = node.id;
    local.state = NodeState::Running;
    const auto publish = [&]() { PublishNodeRecord(account, ctx.nodes_mutex, node.id, local); };
    publish();

    // items 展开。
    auto items = ResolveRef(*ctx.store, StripRefBraces(node.items_ref));
    if (!items.has_value() || !items->is_array()) {
        local.state = NodeState::Failed;
        local.error_code = "bad_items";
        local.error_message = "map/foreach 的 items 不是数组: " + node.items_ref;
        publish();
        return "error";
    }
    const std::size_t count = items->size();
    // 展开上限(单子:展开后可能越过 max_nodes/max_steps,validator 已查
    // 静态形状;这里对运行时数据再收一道)。
    if (static_cast<int>(count) > def.limits.max_nodes) {
        local.state = NodeState::Failed;
        local.error_code = "map_too_large";
        local.error_message = "map 展开 " + std::to_string(count) + " 项,越过 max_nodes(" +
                              std::to_string(def.limits.max_nodes) + ")";
        publish();
        return "error";
    }
    const auto body_it = def.node_map.find(node.map_body);
    if (body_it == def.node_map.end()) {
        local.state = NodeState::Failed;
        local.error_code = "unknown_body";
        local.error_message = "map body 节点不存在: " + node.map_body;
        publish();
        return "error";
    }

    // 落位规矩(跨平台实锤过的一课):worker 不共写 store 键再读回——
    // RunNode 末尾的 CommitOutputOverwrite(body.id) 在并发下会互相覆写,
    // 随后 GetOutput(body.id) 取到的是"最后一只 commit 的",不是自己那份,
    // mapped 槽位就错。每只 worker 各写各的下标槽(slot.outputs),全 join
    // 完再按 items 顺序拼装;store 里那只 body 键只当最后一项的落账。
    struct MapSlot {
        nlohmann::json output;   // 本项产物(items 顺序落位,不按完成时间)
        bool done = false;       // 本项终态(success/empty)与否
    };
    std::vector<MapSlot> slots(count);  // 预分配,worker 只写自己的下标
    int failures = 0;
    bool ledger_broken = false;  // 编排账断:项级失败之外的单列旗(零派发)
    // 预算尽(AR-04):任一项的 attempt 被全局准入口拦下即立旗——
    // worker 不再领新项,只派已获额度的项。
    std::atomic<bool> budget_stopped{false};
    const bool sequential = node.kind == NodeKind::Foreach;
    std::mutex slots_mutex;  // failures 计数与诊断类共写互斥(json 非线程安全)

    const auto run_item = [&](std::size_t index) -> bool {
        if (ctx.cancel != nullptr && ctx.cancel->load()) return false;
        // 逐项把 item 塞进 body 的 input(item 字段),跑一遍 body 链。
        // body 拷贝只在 RunNode 期间有效:产物当场取走落进自己槽,
        // 不回头读 store(body 键在并发下是共用垫,读它会拿别人的)。
        WorkflowNode body = body_it->second;  // 拷一份:input 覆写 item
        nlohmann::json item_input = body.input.is_object() ? body.input : nlohmann::json::object();
        item_input["item"] = (*items)[index];
        item_input["index"] = index;
        body.input = item_input;
        const std::string outcome = RunNode(ctx, body, &slots[index].output, static_cast<int>(index));
        if (outcome == "success" || outcome == "empty") {
            slots[index].done = true;
            return true;
        }
        if (outcome == kOutcomeLedgerBroken) {
            std::lock_guard<std::mutex> lock(slots_mutex);
            ledger_broken = true;
            return false;
        }
        if (outcome == "budget_exhausted") {
            budget_stopped.store(true);
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(slots_mutex);
            failures += 1;
        }
        return false;
    };

    if (sequential || count <= 1) {
        for (std::size_t i = 0; i < count; ++i) {
            if (!run_item(i)) {
                if (ctx.cancel != nullptr && ctx.cancel->load()) {
                    local.state = NodeState::Cancelled;
                    publish();
                    return "cancelled";
                }
                break;  // foreach 顺次:一项败就停(有依赖的活)
            }
        }
    } else {
        // map 并发:线程池 + 全局帽。
        const int cap = std::min(std::max(1, def.limits.max_concurrency),
                                 node.max_concurrency > 0 ? node.max_concurrency
                                                          : std::max(1, def.limits.max_concurrency));
        std::atomic<std::size_t> next_index{0};
        std::vector<std::thread> pool;
        const std::size_t threads = std::min<std::size_t>(static_cast<std::size_t>(cap), count);
        const auto worker = [&]() {
            while (true) {
                if (ctx.cancel != nullptr && ctx.cancel->load()) return;
                if (budget_stopped.load()) return;
                const std::size_t index = next_index.fetch_add(1);
                if (index >= count) return;
                (void)run_item(index);
            }
        };
        pool.reserve(threads);
        for (std::size_t i = 0; i < threads; ++i) pool.emplace_back(worker);
        for (auto& t : pool) t.join();
    }

    if (ctx.cancel != nullptr && ctx.cancel->load()) {
        local.state = NodeState::Cancelled;
        publish();
        return "cancelled";
    }
    if (ledger_broken) {
        local.state = NodeState::Failed;
        local.error_code = "orchestration_ledger_broken";
        publish();
        return kOutcomeLedgerBroken;
    }
    if (budget_stopped.load()) {
        // 项级预算尽:码与话已由准入口落在 run 共账,map 账如实引用;
        // 不进 failures 判定(预算不是项失败)。
        local.state = NodeState::Failed;
        local.error_code = account.error_code;
        local.error_message = account.error_message;
        publish();
        return "budget_exhausted";
    }
    // join 后拼装:预分配的 array,逐槽按下标落——不靠 operator[] 的
    // 缺省插入语义(libstdc++/libc++ 行为虽同,显式 resize 更不给巧合留门)。
    nlohmann::json mapped = nlohmann::json::array();
    for (std::size_t i = 0; i < count; ++i) {
        mapped.push_back(slots[i].done ? std::move(slots[i].output) : nlohmann::json());
    }
    ctx.store->CommitOutputOverwrite(node.id,
                                     nlohmann::json{{"items", mapped}, {"failures", failures}});
    local.state = failures > 0 && node.kind == NodeKind::Foreach ? NodeState::Failed : NodeState::Succeeded;
    publish();
    return failures > 0 && node.kind == NodeKind::Foreach ? "error" : "success";
}

std::string WorkflowRuntime::RunReduce(const ExecutionContext& ctx, const WorkflowNode& node) {
    WorkflowRunSummary& account = *ctx.account;
    // AR-03:本地执行账 + 提交口(同 RunNode;reduce 顺次跑,账仍走同一
    // 道门,读写规矩全仓一致)。
    NodeRunRecord local;
    local.node_id = node.id;
    local.state = NodeState::Running;
    const auto publish = [&]() { PublishNodeRecord(account, ctx.nodes_mutex, node.id, local); };
    publish();

    // reduce 的 items:node.items_ref 没写就找 input.items(定义可以两处写)。
    std::string items_ref = node.items_ref;
    if (items_ref.empty() && node.input.is_object() && node.input.contains("items") &&
        node.input["items"].is_string()) {
        items_ref = node.input["items"].get<std::string>();
    }
    auto items = ResolveRef(*ctx.store, StripRefBraces(items_ref));
    if (!items.has_value() || !items->is_array()) {
        local.state = NodeState::Failed;
        local.error_code = "bad_items";
        local.error_message = "reduce 的 items 不是数组";
        publish();
        return "error";
    }
    const auto body_it = ctx.definition->node_map.find(node.reduce_body);
    if (body_it == ctx.definition->node_map.end()) {
        local.state = NodeState::Failed;
        local.error_code = "unknown_body";
        local.error_message = "reduce body 节点不存在: " + node.reduce_body;
        publish();
        return "error";
    }
    nlohmann::json acc = nlohmann::json();
    if (!node.initial_ref.empty()) {
        if (auto init = ResolveRef(*ctx.store, StripRefBraces(node.initial_ref)); init.has_value()) {
            acc = *init;
        }
    }
    // 稳定次序:items 顺序,不按完成时间(单子:reduce 按稳定次序汇总)。
    for (const auto& item : *items) {
        if (ctx.cancel != nullptr && ctx.cancel->load()) {
            local.state = NodeState::Cancelled;
            publish();
            return "cancelled";
        }
        WorkflowNode body = body_it->second;
        nlohmann::json body_input = body.input.is_object() ? body.input : nlohmann::json::object();
        body_input["acc"] = acc;
        body_input["item"] = item;
        body.input = body_input;
        const std::string outcome = RunNode(ctx, body);
        if (outcome == kOutcomeLedgerBroken) {
            local.state = NodeState::Failed;
            local.error_code = "orchestration_ledger_broken";
            publish();
            return kOutcomeLedgerBroken;
        }
        if (outcome == "budget_exhausted") {
            // 码与话已由准入口落在 run 共账,reduce 账如实引用。
            local.state = NodeState::Failed;
            local.error_code = account.error_code;
            local.error_message = account.error_message;
            publish();
            return "budget_exhausted";
        }
        if (outcome != "success") {
            local.state = NodeState::Failed;
            local.error_code = "reduce_step_failed";
            publish();
            return "error";
        }
        if (auto output = ctx.store->GetOutput(body.id)) {
            acc = *output;
        }
    }
    ctx.store->CommitOutputOverwrite(node.id, acc);
    local.state = NodeState::Succeeded;
    publish();
    return "success";
}

WorkflowRunSummary WorkflowRuntime::Run(const WorkflowDefinition& definition, const RunInputs& inputs,
                                         const std::atomic<bool>* cancel_token) {
    Store store;
    // 预置为空(新跑):全部节点从头跑。
    return RunWithStore(definition, inputs.values, std::move(store), {}, cancel_token, false);
}

std::expected<WorkflowRunSummary, std::string> WorkflowRuntime::Resume(
    const std::filesystem::path& run_dir, const std::atomic<bool>* cancel_token) {
    // 新编排账布局(segments/ 在场)走账路恢复;旧 events.jsonl 路照旧
    //(棒二 WorkflowService 收拢装配后统一入口)。
    std::error_code layout_ec;
    if (std::filesystem::exists(run_dir / "segments", layout_ec)) {
        return ResumeAccount(run_dir, cancel_token);
    }
    // 1) definition 快照:归一化定义必须还原得动(定义没了也续得上)。
    std::ifstream def_file(run_dir / "definition.json", std::ios::binary);
    if (!def_file) {
        return std::unexpected("run 目录没有 definition 快照: " + lubancode::platform::PathToUtf8(run_dir));
    }
    nlohmann::json def_json;
    try {
        def_json = nlohmann::json::parse(def_file);
    } catch (const std::exception& e) {
        return std::unexpected(std::string("definition 快照解析失败: ") + e.what());
    }
    WorkflowDefinition definition;
    try {
        definition = WorkflowDefinition::FromJson(def_json);
    } catch (const std::exception& e) {
        return std::unexpected(std::string("definition 快照还原失败: ") + e.what());
    }

    // 2) journal 重放:已完成节点(有 output)不重跑。
    const std::vector<JournalEvent> events = ReadJournalEvents(run_dir);
    const auto replayed = ReplayNodes(events);
    const auto checkpoint = ReadLatestCheckpoint(run_dir);
    nlohmann::json inputs_json = nlohmann::json::object();
    std::map<std::string, NodeRunRecord> precompleted;
    if (checkpoint.has_value() && checkpoint->is_object()) {
        if (const auto it = checkpoint->find("inputs"); it != checkpoint->end() && it->is_object()) {
            inputs_json = *it;
        }
        // checkpoint 里的节点 output 全部认账(它只在节点终态后写)。
        if (const auto nodes = checkpoint->find("nodes"); nodes != checkpoint->end() && nodes->is_object()) {
            for (auto node = nodes->begin(); node != nodes->end(); ++node) {
                NodeRunRecord record;
                record.node_id = node.key();
                record.state = NodeState::Succeeded;
                precompleted.emplace(node.key(), std::move(record));
            }
        }
    }
    // journal 事件比 checkpoint 新的部分也认(node_completed 有 output)。
    for (const auto& [node_id, node] : replayed) {
        if (node.state == "succeeded") {
            precompleted.insert_or_assign(node_id, NodeRunRecord{node_id, NodeState::Succeeded});
        }
    }
    // loop 自己要读 checkpoint 里的轮次再判续跑/收口,不能被普通的
    // "已有 output = 已完成"规则跳过。body 由 loop 直接调度,也不走主图跳过口。
    for (const auto& node : definition.nodes) {
        if (node.kind == NodeKind::Loop) precompleted.erase(node.id);
    }

    Store store;
    if (checkpoint.has_value()) {
        store = Store::FromJson(*checkpoint);
    } else {
        store.Initialize(inputs_json, nlohmann::json{{"run_id", std::string()}});
    }
    return RunWithStore(definition, inputs_json, std::move(store), precompleted, cancel_token, true);
}

// 新编排账的恢复(§十 顺序):验账重放 → 终态裁决 → Store/产物/悬置候选
// 恢复 → 开恢复段(链接源水位)→ 续跑。恢复不换 run 号,预算计数不归零。
std::expected<WorkflowRunSummary, std::string> WorkflowRuntime::ResumeAccount(
    const std::filesystem::path& run_dir, const std::atomic<bool>* cancel_token) {
    const std::string run_id = lubancode::platform::PathToUtf8(run_dir.filename());
    const std::filesystem::path runs_root = run_dir.parent_path();
    WorkflowRunAccount::Options account_options;
    account_options.clock = options_.clock;
    account_options.inject_io_failure = options_.account_fault;
    auto resumed = WorkflowRunAccount::Resume(runs_root, run_id, std::move(account_options));
    if (!resumed.has_value()) {
        const WorkflowAccountError& failure = resumed.error();
        return std::unexpected("编排账续不上[" + failure.stage + "]: " + failure.error_code +
                               (failure.detail.empty() ? std::string() : " (" + failure.detail + ")"));
    }
    WorkflowRunAccount& account = *resumed;
    const RecoveryState& recovery = account.recovery();

    // 终态 run 不复活:显式重跑另起新 run(新 workflowRunId),不改旧终态。
    if (!recovery.run_terminal.empty()) {
        return std::unexpected("run 已终态(" + recovery.run_terminal +
                               ");显式重跑请新开 workflowRunId");
    }

    WorkflowDefinition definition;
    try {
        definition = WorkflowDefinition::FromJson(recovery.definition);
    } catch (const std::exception& e) {
        return std::unexpected(std::string("定义快照还原失败: ") + e.what());
    }

    // Store:优先最后 committed checkpoint(无损,验过 hash);无 checkpoint
    // 从 inputs 起底,不初始化成空(§十)。
    Store store;
    if (recovery.checkpoint.has_value()) {
        store = Store::FromJson(recovery.checkpoint->store);
    } else {
        store.Initialize(recovery.inputs,
                         nlohmann::json{{"workflow_id", definition.id},
                                        {"workflow_version", definition.version},
                                        {"run_id", run_id}});
    }
    // 已提交产物回灌(按事件序):nodeId 投影 = 该节点最新一次 commit
    //(§三:node.id 只是当前作用域快捷投影)。commit 在、收口缺的也回灌
    //——commit 是下游可消费的唯一依据(§五)。
    std::map<std::string, NodeRunRecord> precompleted;
    for (const std::string& exec_id : recovery.execution_order) {
        const auto it = recovery.executions.find(exec_id);
        if (it == recovery.executions.end()) continue;
        const RecoveredExecution& exec = it->second;
        const bool consumable =
            exec.output_committed &&
            (exec.outcome == "success" || exec.outcome == "empty" || exec.outcome.empty());
        if (!consumable) continue;
        // nodeId 投影 = 最新一次 commit(后到的覆写;§三"node.id 只是当前
        // 作用域快捷投影")。历史产物本体按 executionId 分存在 outputs/,
        // 互不覆盖。
        store.CommitOutputOverwrite(exec.node_id, exec.committed_output);
        NodeRunRecord record;
        record.node_id = exec.node_id;
        record.state = NodeState::Succeeded;
        precompleted.insert_or_assign(exec.node_id, std::move(record));
    }
    // 失败/取消的节点不进 precompleted——outcome=error 绝不误跳成成功
    //(§十);副作用 reconcile 归棒三,本棒保守重跑未提交的失败节点。
    // loop 节点不按"有 output 即跳过"处理(loop 自读 checkpoint 续轮次)。
    for (const auto& node : definition.nodes) {
        if (node.kind == NodeKind::Loop) precompleted.erase(node.id);
    }

    // 悬置候选按 node 摆好:到达该节点时采纳,不重跑执行(§十)。
    AccountContext account_ctx;
    for (const auto& candidate : recovery.dangling_candidates) {
        account_ctx.dangling_by_node[candidate.node_id] = candidate;
    }
    // 开恢复段(链接源水位):开不出 = 恢复失败,如实报。
    auto segment = account.OpenSegment();
    if (!segment.has_value()) {
        return std::unexpected("恢复段开不成[" + segment.error().stage + "]: " +
                               segment.error().error_code);
    }
    account_ctx.account = &account;
    account_ctx.seed_tokens = recovery.tokens_used;
    account_ctx.seed_tokens_overflow = recovery.tokens_overflow;
    account_ctx.seed_steps = recovery.dispatch_count;
    return RunWithStore(definition, recovery.inputs, std::move(store), precompleted, cancel_token,
                        /*resuming=*/true, &account_ctx, run_id);
}

WorkflowRunSummary WorkflowRuntime::RunWithStore(const WorkflowDefinition& definition,
                                                  const nlohmann::json& inputs, Store&& preloaded,
                                                  const std::map<std::string, NodeRunRecord>& precompleted,
                                                  const std::atomic<bool>* cancel_token, bool resuming,
                                                  AccountContext* account_ctx,
                                                  const std::string& run_id_override) {
    WorkflowRunSummary account;
    // 恢复沿用逻辑 run 身份:普通暂停/恢复不换号,恢复段另发号(§二)。
    account.run_id = !run_id_override.empty()
                         ? run_id_override
                         : (options_.run_id_generator ? options_.run_id_generator() : DefaultRunId());
    account.workflow_id = definition.id;
    account.state = RunState::Created;
    // 预算恢复底数(计数不归零,§十):账路 resume 递进来。
    if (account_ctx != nullptr) {
        account.tokens_used = account_ctx->seed_tokens;
        account.tokens_overflow = account_ctx->seed_tokens_overflow;
    }
    for (const auto& [id, record] : precompleted) {
        account.nodes.emplace(id, record);
    }

    Store store = std::move(preloaded);
    const nlohmann::json effective_inputs = ApplyInputDefaults(inputs, definition.inputs);
    const std::int64_t started_ms = options_.clock ? options_.clock->NowMs() : JournalClock().NowMs();

    // 取消最先看:用户都撤了,校验也不必做。
    if (cancel_token != nullptr && cancel_token->load()) {
        account.state = RunState::Cancelled;
        account.error_code = "cancelled";
        account.error_message = "用户取消";
        account.duration_ms = (options_.clock ? options_.clock->NowMs() : JournalClock().NowMs()) - started_ms;
        return account;
    }

    // validating:输入 schema 对账。
    account.state = RunState::Validating;
    const ValidationResult validation = ValidateDefinition(definition, std::nullopt);
    if (!validation.ok()) {
        account.state = RunState::Failed;
        account.error_code = "invalid_definition";
        const ValidationIssue& issue = validation.issues.front();
        account.error_message = issue.path + ": " + issue.message;
        account.duration_ms = (options_.clock ? options_.clock->NowMs() : JournalClock().NowMs()) - started_ms;
        return account;
    }
    if (auto problem = ValidateInputsAgainstSchema(effective_inputs, definition.inputs)) {
        account.state = RunState::Failed;
        account.error_code = "invalid_inputs";
        account.error_message = *problem;
        account.duration_ms = (options_.clock ? options_.clock->NowMs() : JournalClock().NowMs()) - started_ms;
        return account;
    }

    if (!resuming) {
        store.Initialize(effective_inputs, nlohmann::json{
            {"workflow_id", definition.id},
            {"workflow_version", definition.version},
            {"run_id", account.run_id},
        });
    }
    account.state = RunState::Ready;

    // 定义身份(旧路 journal 与编排账共用一份,两处不各算各的)。
    const std::string content_hash = ContentHash(definition);
    const std::string definition_json = BuildNormalizedJson(definition).dump();
    const std::string cwd_text = lubancode::platform::PathToUtf8(std::filesystem::current_path());

    // 编排账 v3(Workflow 接入 v3 第一棒):account_root 非空即在新账下跑。
    // 单事实源——开了新账,旧 RunJournal 与旧 v2 编排桥都不启,不让两本
    // 账分别决定成功(§二)。开不出账 = run 停在明确失败态(fail closed)。
    // 续账(account_ctx 非空)账已由 Resume 开好段,这里只接指针。
    WorkflowRunAccount* v3_account = nullptr;
    std::optional<WorkflowRunAccount> owned_account;
    if (account_ctx != nullptr) {
        v3_account = account_ctx->account;
    } else if (!options_.account_root.empty()) {
        WorkflowRunAccount::DefinitionInfo def_info;
        def_info.workflow_id = definition.id;
        def_info.workflow_version = definition.version;
        def_info.content_hash = content_hash;
        def_info.cwd = cwd_text;
        def_info.definition_json = definition_json;
        WorkflowRunAccount::Options account_options;
        account_options.clock = options_.clock;
        account_options.inject_io_failure = options_.account_fault;
        auto started =
            WorkflowRunAccount::Start(options_.account_root, account.run_id, def_info,
                                      effective_inputs, std::move(account_options));
        if (!started.has_value()) {
            const WorkflowAccountError& failure = started.error();
            account.state = RunState::Failed;
            account.error_code = "account_start_failed";
            account.error_message = "编排账开张失败[" + failure.stage + "]: " + failure.error_code +
                                    (failure.detail.empty() ? std::string()
                                                            : " (" + failure.detail + ")");
            account.duration_ms =
                (options_.clock ? options_.clock->NowMs() : JournalClock().NowMs()) - started_ms;
            return account;
        }
        owned_account.emplace(std::move(*started));
        v3_account = &*owned_account;
    }

    // journal(可选;账路 v3 不启——单事实源)。
    std::optional<RunJournal> journal;
    if (!options_.runs_root.empty() && v3_account == nullptr) {
        RunJournal::StartInfo info;
        info.run_id = account.run_id;
        info.workflow_id = definition.id;
        info.workflow_version = definition.version;
        info.content_hash = content_hash;
        info.cwd = cwd_text;
        info.definition_json = definition_json;
        auto started = RunJournal::Start(options_.runs_root, info, options_.clock.get());
        if (started.has_value()) {
            journal.emplace(std::move(*started));
        } else {
            std::cerr << "[workflow] run journal 起不成,本跑不留档: " << started.error() << "\n";
        }
    }

    // 编排账(workflow 会话归属统一单):run 起动经 ReserveWorkflowRun 开
    // 轨迹 Journal。fail closed——开不出账,run 停在明确失败态,不回退
    // 旧写口(§3.6"写不住时,workflow 必须停在明确失败态")。账路 v3 不启
    // 旧桥(单事实源)。
    std::unique_ptr<runtime::TrajectoryWorkflowRunBridge> trajectory_bridge;
    if (options_.trajectory_ledger != nullptr && v3_account == nullptr) {
        runtime::TrajectoryWorkflowRunBridge::DefinitionInfo def_info;
        def_info.workflow_id = definition.id;
        def_info.workflow_version = definition.version;
        def_info.content_hash = content_hash;
        def_info.cwd = cwd_text;
        def_info.definition_json = definition_json;
        auto spawned = options_.trajectory_ledger->SpawnWorkflowRun(account.run_id, def_info);
        if (!spawned.has_value()) {
            if (journal.has_value()) {
                journal->Finish(
                    "failed",
                    nlohmann::json{{"error_code", "trajectory_start_failed"},
                                   {"stage", spawned.error().stage}});
            }
            account.state = RunState::Failed;
            account.error_code = "trajectory_start_failed";
            account.error_message = "编排账开张失败[" + spawned.error().stage + "]: " +
                                    spawned.error().error_code +
                                    (spawned.error().detail.empty()
                                         ? std::string()
                                         : " (" + spawned.error().detail + ")");
            account.duration_ms =
                (options_.clock ? options_.clock->NowMs() : JournalClock().NowMs()) - started_ms;
            return account;
        }
        trajectory_bridge = std::move(*spawned);
    }

    // 节点独立场(GAP-05):v3 账在跑且宿主有 v3 会话时,llm/agent/skill
    // 节点每次 attempt 开自己的 v3 session(父 session 持 spawn 边,/
    // usage 会话树递归可见)。v2 场/无会话账:节点照跑没有独立场,编排
    // 事实仍全在账上——如实降级,不伪造父场。
    std::optional<WorkflowNodeSessions> node_sessions;
    if (v3_account != nullptr && options_.trajectory_ledger != nullptr) {
        if (auto material = NodeSessionMaterial::FromLedger(options_.trajectory_ledger);
            material.has_value()) {
            node_sessions.emplace(std::move(*material), v3_account->paths().run_dir(),
                                  account.run_id);
        }
    }

    account.state = RunState::Running;
    EmitRunEvent(account, kEventRunStarted, nlohmann::json{{"state", ToString(account.state)}});

    std::atomic<int> steps(account_ctx != nullptr ? account_ctx->seed_steps : 0);
    std::atomic<std::uint64_t> dispatch_seq{0};
    ExecutionContext ctx;
    ctx.definition = &definition;
    ctx.account = &account;
    ctx.store = &store;
    ctx.journal = journal.has_value() ? &*journal : nullptr;
    ctx.trajectory = trajectory_bridge.get();
    ctx.v3_account = v3_account;
    ctx.node_sessions = node_sessions.has_value() ? &*node_sessions : nullptr;
    ctx.dangling = account_ctx != nullptr ? &account_ctx->dangling_by_node : nullptr;
    ctx.dispatch_seq = &dispatch_seq;
    ctx.cancel = cancel_token;
    ctx.steps = &steps;
    ctx.started_ms = started_ms;
    std::mutex nodes_mutex;  // 并行分支共写账本的那把锁
    ctx.nodes_mutex = &nodes_mutex;

    // 主循环:entry 起步,按 outcome 边走。
    const auto halt_ledger_broken = [&account]() {
        account.state = RunState::Failed;
        account.error_code = "orchestration_ledger_broken";
        account.error_message = "编排账写不住关键事实,run 停在明确失败态(后继零派发)";
    };
    std::string current = definition.entry;
    while (!current.empty()) {
        if (cancel_token != nullptr && cancel_token->load()) {
            account.state = RunState::Cancelled;
            account.error_code = "cancelled";
            account.error_message = "用户取消";
            break;
        }
        const auto node_it = definition.node_map.find(current);
        if (node_it == definition.node_map.end()) {
            account.state = RunState::Failed;
            account.error_code = "unknown_node";
            account.error_message = "走到的节点不存在: " + current;
            break;
        }
        const WorkflowNode& node = node_it->second;
        // 步数闸(AR-04 收口):控制节点(end/checkpoint/switch 与容器)的
        // 访问在派发口记步——count 尺进公共预算闸,Overrun 口径(已越帽,
        // 严格 >),与旧主循环闸逐字节同判。真实节点的步数由 RunNode 的
        // 预算准入口按 attempt 预留(重试也计):一本账,不再各数各的。
        if (IsControlNodeKind(node.kind) && AdmitControlVisit(ctx).has_value()) {
            break;  // 准入口已把 run 收成 BudgetExhausted(max_steps)
        }

        // end / checkpoint 是控制节点,不走执行器。
        if (node.kind == NodeKind::End) {
            auto result = BuildResult(definition, store);
            if (!result.has_value()) {
                account.state = RunState::Failed;
                account.error_code = "resolve_result";
                account.error_message = result.error().path + ": " + result.error().message;
                break;
            }
            account.result = std::move(*result);
            account.state = RunState::Succeeded;
            break;
        }
        if (node.kind == NodeKind::Checkpoint) {
            if (v3_account != nullptr) {
                auto checkpoint = v3_account->CommitCheckpoint(store.ToJson());
                if (!checkpoint.has_value()) {
                    account.state = RunState::Failed;
                    account.error_code = "checkpoint_commit_failed";
                    account.error_message = "checkpoint 落不稳[" + checkpoint.error().stage +
                                            "]: " + checkpoint.error().error_code;
                    break;
                }
            }
            if (journal.has_value()) {
                journal->SaveCheckpoint(journal->last_seq(), store.ToJson());
            }
            if (trajectory_bridge != nullptr) {
                (void)trajectory_bridge->RecordCheckpointSaved(
                    hooks::Sha256Hex(store.ToJson().dump()));
            }
            current = NextNodeFor(definition, node.id, "success");
            continue;
        }
        // switch:按结构化条件选路(受限表达式,禁 eval)。
        if (node.kind == NodeKind::Switch) {
            current = EvaluateSwitch(definition, node, store);
            if (current.empty()) {
                account.state = RunState::Succeeded;  // 都不中且无 default:skipped 收
            }
            continue;
        }
        // loop:body 每轮顺次跑,until 命中即走 success;撞 max 走 exhausted。
        if (node.kind == NodeKind::Loop) {
            const std::string loop_outcome = RunLoop(ctx, node);
            if (loop_outcome == "cancelled") {
                account.state = RunState::Cancelled;
                account.error_code = "cancelled";
                break;
            }
            if (loop_outcome == "budget_exhausted") break;
            if (loop_outcome == kOutcomeLedgerBroken) {
                halt_ledger_broken();
                break;
            }
            if (loop_outcome == "error") {
                account.state = RunState::Failed;
                account.error_code = "loop_failed";
                account.error_message = node.id + ": " + account.nodes[node.id].error_message;
                break;
            }
            current = NextNodeFor(definition, node.id, loop_outcome);
            if (current.empty()) {
                account.state = RunState::Failed;
                account.error_code = "loop_outcome_unhandled";
                account.error_message = node.id + " 的 " + loop_outcome + " 没接出边";
                break;
            }
            continue;
        }
        // async:body 在工作线程跑;外壳只等这一只 I/O 活,并非 fan-out。
        if (node.kind == NodeKind::Async) {
            const std::string async_outcome = RunAsync(ctx, node);
            if (async_outcome == "cancelled") {
                account.state = RunState::Cancelled;
                account.error_code = "cancelled";
                break;
            }
            if (async_outcome == "budget_exhausted") break;
            if (async_outcome == kOutcomeLedgerBroken) {
                halt_ledger_broken();
                break;
            }
            if (async_outcome == "error") {
                std::string next = NextNodeFor(definition, node.id, "error");
                if (next.empty()) {
                    account.state = RunState::Failed;
                    account.error_code = "async_failed";
                    account.error_message = node.id + ": " + account.nodes[node.id].error_message;
                    break;
                }
                current = next;
                continue;
            }
            current = NextNodeFor(definition, node.id, async_outcome);
            if (current.empty()) {
                auto result = BuildResult(definition, store);
                if (result.has_value()) {
                    account.result = std::move(*result);
                    account.state = RunState::Succeeded;
                } else {
                    account.state = RunState::Failed;
                    account.error_code = "resolve_result";
                    account.error_message = result.error().path + ": " + result.error().message;
                }
                break;
            }
            continue;
        }
        // parallel:分支齐跑,join 政策收束(第 3 批)。
        if (node.kind == NodeKind::Parallel || node.kind == NodeKind::Join) {
            const std::string join_outcome = RunParallel(ctx, node);
            if (join_outcome == kOutcomeLedgerBroken) {
                halt_ledger_broken();
                break;
            }
            if (join_outcome == "cancelled") {
                account.state = RunState::Cancelled;
                account.error_code = "cancelled";
                break;
            }
            if (join_outcome == "budget_exhausted") break;
            if (join_outcome == "error") {
                account.state = RunState::Failed;
                account.error_code = "join_failed";
                const NodeRunRecord* worst = nullptr;
                for (const auto& b : node.branches) {
                    const auto it = account.nodes.find(b);
                    if (it != account.nodes.end() && it->second.state == NodeState::Failed) {
                        if (worst == nullptr) worst = &it->second;
                    }
                }
                account.error_message = node.id + ": 分支失败(" +
                                        (worst != nullptr ? worst->error_code : std::string("?")) + ")";
                break;
            }
            current = NextNodeFor(definition, node.id, join_outcome.empty() ? "joined" : join_outcome);
            // 旧定义与 schema 文档把 parallel 的汇合边写作 joined，执行器
            // 内部则用 success 表示 join 策略通过。两种词都已流通过，先认
            // 执行器原词，再认 joined，免得图在汇合处无声断掉。
            if (current.empty() && join_outcome == "success") {
                current = NextNodeFor(definition, node.id, "joined");
            }
            continue;
        }
        // map/foreach:数组拆项,逐项跑 body(map 并发,foreach 顺次)。
        if (node.kind == NodeKind::Map || node.kind == NodeKind::Foreach) {
            const std::string map_outcome = RunMap(ctx, node);
            if (map_outcome == kOutcomeLedgerBroken) {
                halt_ledger_broken();
                break;
            }
            if (map_outcome == "cancelled") {
                account.state = RunState::Cancelled;
                account.error_code = "cancelled";
                break;
            }
            if (map_outcome == "budget_exhausted") break;
            if (map_outcome == "error") {
                account.state = RunState::Failed;
                account.error_code = "map_failed";
                account.error_message = node.id + ": map 展开或执行失败";
                break;
            }
            current = NextNodeFor(definition, node.id, map_outcome);
            continue;
        }
        // reduce:按定义顺序汇总(第 3 批:吃 map/parallel 的结果数组)。
        if (node.kind == NodeKind::Reduce) {
            const std::string reduce_outcome = RunReduce(ctx, node);
            if (reduce_outcome == kOutcomeLedgerBroken) {
                halt_ledger_broken();
                break;
            }
            if (reduce_outcome == "budget_exhausted") break;
            if (reduce_outcome == "error") {
                account.state = RunState::Failed;
                account.error_code = "reduce_failed";
                const NodeRunRecord& reduce_record = account.nodes[node.id];
                account.error_message =
                    node.id + ": " + reduce_record.error_code + " " + reduce_record.error_message;
                break;
            }
            current = NextNodeFor(definition, node.id, reduce_outcome);
            continue;
        }

        // 预算与时限对账(AR-04):主循环不再单独判——RunNode 的预算准入
        // 口按 attempt 收口(步数/总时限/tool_calls/tokens),容器内部
        // 的执行与控制节点同走那道门,没有旁路口。

        // 恢复路径:已成功的节点不再跑(副作用不重复做,单子"Run Journal"
        // 一节),沿 success 边直接过。
        if (resuming && account.nodes.count(node.id) > 0 &&
            account.nodes.at(node.id).state == NodeState::Succeeded) {
            current = NextNodeFor(definition, node.id, "success");
            continue;
        }
        const std::string outcome = RunNode(ctx, node);
        // 编排账断:不发布成功、后继零派发,整场停明确失败态(§十二验收)。
        if (outcome == kOutcomeLedgerBroken) {
            halt_ledger_broken();
            break;
        }
        // 预算尽:准入口已把 run 收成 BudgetExhausted(码与话在共账上)。
        if (outcome == "budget_exhausted") break;
        // skip 的节点(unavailable)计入缺失账(单子验收:报告明写缺了谁)。
        if (outcome == "skipped") {
            account.unavailable_sources.push_back(node.id);
        }
        if (outcome == "cancelled") {
            account.state = RunState::Cancelled;
            account.error_code = "cancelled";
            break;
        }
        if (outcome == "error") {
            // fallback 是一条明边(单子:fallback 是一条明边或一只明节点,
            // 不得在深处静默换工具)。节点字段 fallback_to 就是这条明边;
            // 其次才看 outcome=error 的边。
            std::string next;
            if (!node.fallback_to.empty() && definition.node_map.count(node.fallback_to) > 0) {
                next = node.fallback_to;
            } else {
                next = NextNodeFor(definition, node.id, "error");
            }
            if (next.empty()) {
                account.state = RunState::Failed;
                account.error_code = "node_failed";
                const NodeRunRecord& record = account.nodes[node.id];
                account.error_message = node.id + ": " + record.error_code + " " + record.error_message;
                break;
            }
            current = next;
            continue;
        }
        current = NextNodeFor(definition, node.id, outcome);
        if (current.empty()) {
            // 没有 success 出边:视为图走完(没写 end 节点的小图)。
            auto result = BuildResult(definition, store);
            if (result.has_value()) {
                account.result = std::move(*result);
                account.state = RunState::Succeeded;
            } else {
                account.state = RunState::Failed;
                account.error_code = "resolve_result";
                account.error_message = result.error().path + ": " + result.error().message;
            }
            break;
        }
    }

    if (account.state == RunState::Running) {
        // 结构节点(loop/parallel/map/reduce)可能把 current 走到空。不能只把
        // 状态改成成功而漏掉 result；统一在这里结算，引用断了也明白报错。
        auto result = BuildResult(definition, store);
        if (result.has_value()) {
            account.result = std::move(*result);
            account.state = RunState::Succeeded;
        } else {
            account.state = RunState::Failed;
            account.error_code = "resolve_result";
            account.error_message = result.error().path + ": " + result.error().message;
        }
    }

    account.duration_ms = (options_.clock ? options_.clock->NowMs() : JournalClock().NowMs()) - started_ms;
    EmitRunEvent(account, kEventRunCompleted,
                 nlohmann::json{{"state", ToString(account.state)},
                                {"error", account.error_message},
                                {"tokens", account.tokens_used},
                                {"duration_ms", account.duration_ms}});
    if (v3_account != nullptr) {
        // 终态前水位:checkpoint 先落稳,再落 run 终态事件。终态事件写不
        // 住时(如账断)本跑的执行事实已各自提交,summary 照实返回;恢复
        // 重放见不到终态即按未终态续,收口自愈(§十)。
        (void)v3_account->CommitCheckpoint(store.ToJson());
        bool terminal_ok = false;
        if (account.state == RunState::Succeeded) {
            terminal_ok = v3_account->RecordRunCompleted(account.result);
        } else if (account.state == RunState::Cancelled) {
            terminal_ok = v3_account->RecordRunCancelled(account.error_message.empty()
                                                             ? std::string("cancelled")
                                                             : account.error_message);
        } else {
            terminal_ok = v3_account->RecordRunFailed(
                account.error_code.empty() ? std::string("failed") : account.error_code,
                account.error_message);
        }
        if (!terminal_ok && account.error_code.empty()) {
            // 执行本身没报错、只是终态账没写住:如实带上,不装作全绿。
            account.error_code = "account_terminal_unwritten";
        }
    }
    if (journal.has_value()) {
        journal->SaveCheckpoint(journal->last_seq(), store.ToJson());
        journal->Finish(ToString(account.state),
                        nlohmann::json{{"result", account.result},
                                       {"tokens", account.tokens_used},
                                       {"duration_ms", account.duration_ms}});
    }
    if (trajectory_bridge != nullptr) {
        // 终态 checkpoint 事实 + run terminal(编排账收口;hash 由调用方
        // 酌情引用,这里至少把账关严)。等待态(waiting_*)不会走到这——
        // 同步 Run 的出口只有成功/失败/取消/预算尽四态。
        (void)trajectory_bridge->RecordCheckpointSaved(hooks::Sha256Hex(store.ToJson().dump()));
        const bool ok = account.state == RunState::Succeeded;
        const bool cancelled = account.state == RunState::Cancelled;
        std::string reason;
        if (!ok && !cancelled) {
            reason = account.error_code + ": " + account.error_message;
        }
        (void)trajectory_bridge->Finish(ok, cancelled, reason);
    }
    return account;
}

// ---------------------------------------------------------------------------
// 内建执行器
// ---------------------------------------------------------------------------

void TransformExecutor::Register(const std::string& operation, TransformFn fn) {
    transforms_[operation] = std::move(fn);
}

NodeExecResult TransformExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    const auto it = transforms_.find(request.node->operation);
    if (it == transforms_.end()) {
        result.error_code = "unknown_transform";
        result.error_message = "变换未注册: " + request.node->operation + "(不认魔法字符串)";
        return result;
    }
    try {
        result.output = it->second(request.resolved_input);
        result.ok = true;
    } catch (const std::exception& e) {
        result.error_code = "transform_failed";
        result.error_message = e.what();
    }
    return result;
}

namespace {

// {{path}} 点路径取值;缺字段空串。
std::string RenderTemplateText(const std::string& text, const nlohmann::json& data) {
    std::string out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t open = text.find("{{", pos);
        if (open == std::string::npos) {
            out += text.substr(pos);
            break;
        }
        out += text.substr(pos, open - pos);
        const std::size_t close = text.find("}}", open);
        if (close == std::string::npos) {
            out += text.substr(open);
            break;
        }
        std::string path = text.substr(open + 2, close - open - 2);
        // trim
        const auto not_space = [](char c) { return c != ' ' && c != '\t'; };
        const std::size_t b = std::find_if(path.begin(), path.end(), not_space) - path.begin();
        const std::size_t e = std::find_if(path.rbegin(), path.rend(), not_space).base() - path.begin();
        path = path.substr(b, e - b);

        const nlohmann::json* current = &data;
        std::size_t start = 0;
        bool found = true;
        while (start <= path.size() && !path.empty()) {
            const std::size_t dot = path.find('.', start);
            const std::string seg =
                path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
            if (current->is_object() && current->contains(seg)) {
                current = &(*current)[seg];
            } else {
                found = false;
                break;
            }
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        if (found && !path.empty()) {
            out += current->is_string() ? current->get<std::string>() : current->dump();
        }
        pos = close + 2;
    }
    return out;
}

}  // namespace

NodeExecResult TemplateExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    // 模板正文从 input.render 或 input.text 取(定义里 template: 路径指包内
    // 文件,由宿主在装配时读进来塞 input;这里不碰盘)。
    std::string text;
    if (request.resolved_input.is_object()) {
        if (const auto it = request.resolved_input.find("render"); it != request.resolved_input.end() && it->is_string()) {
            text = it->get<std::string>();
        } else if (const auto t = request.resolved_input.find("text");
                   t != request.resolved_input.end() && t->is_string()) {
            text = t->get<std::string>();
        }
    } else if (request.resolved_input.is_string()) {
        text = request.resolved_input.get<std::string>();
    }
    nlohmann::json data = nlohmann::json::object();
    if (request.resolved_input.is_object()) {
        if (const auto it = request.resolved_input.find("data"); it != request.resolved_input.end()) {
            data = *it;
        }
    }
    result.output = nlohmann::json{{"rendered", RenderTemplateText(text, data)}};
    result.ok = true;
    return result;
}

NodeExecResult EchoExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    result.output = request.resolved_input;
    result.ok = true;
    return result;
}

}  // namespace lubancode::workflow
