// 宿主侧执行器实现。tool 走 agent::RunOneTool,llm 走
// agent::SampleModel;agent 节点走 agent::DriveTurn。三条路都复用 Agent
// 的正式入口,免得 workflow 另养一套执行语义。

#include "workflow/host_executors.hpp"

#include <algorithm>
#include <chrono>
#include <set>
#include <utility>
#include <variant>

#include "agent/prompt_assembler.hpp"  // AssembleSystemPrompt:自定义 Agent 的同源拼装
#include "agent/sample_model.hpp"
#include "agent/tool_trace.hpp"  // kErrPermissionDeclined:旧稳定码的映射锚
#include "agent/turn_harness.hpp"  // DriveTurn:agent 节点的 turn 推进入口
#include "api/usage_totals.hpp"
#include "platform/wall_clock.hpp"  // trace 与批头事件须共用一枚墙钟
#include "runtime/async_tool_runtime.hpp"  // 异步工具 P2:llm/agent 节点请求边界消费同一 Planner
#include "runtime/trajectory_session.hpp"  // node attempt 账(workflow 会话归属统一单)
#include "runtime/turn_event_adapter.hpp"
#include "tools/instruction_scope.hpp"  // 写前作用域闸(AGENTS.md 作用域单 P0)
#include "tools/path_utils.hpp"         // Utf8ToPath:材料里的 cwd 串转路径

namespace lubancode::workflow {
namespace {

void AccumulateWorkflowTokens(std::int64_t& total, bool& overflow,
                              std::optional<std::int64_t> delta) noexcept {
    if (overflow) return;
    const auto next = delta ? api::usage_observation::CheckedAdd(total, *delta) : std::nullopt;
    if (next) total = *next;
    else overflow = true;
}

std::optional<std::int64_t> PayloadTotalTokens(const nlohmann::json& payload) {
    api::Usage usage;
    usage.input_tokens = payload.value("input_tokens", std::int64_t{0});
    usage.cache_read_tokens = payload.value("cache_read_tokens", std::int64_t{0});
    usage.cache_creation_tokens = payload.value("cache_creation_tokens", std::int64_t{0});
    usage.output_tokens = payload.value("output_tokens", std::int64_t{0});
    return api::CheckedTotalTokens(usage);
}

}  // namespace

// ---------------------------------------------------------------------------
// tool
// ---------------------------------------------------------------------------

ToolExecutor::ToolExecutor(Options options) : options_(std::move(options)) {}

ToolExecutor::ToolExecutor(tools::ToolRegistry* registry, ToolConfirmGate confirm) {
    options_.registry = registry;
    options_.confirm = std::move(confirm);
}

NodeExecResult ToolExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    if (options_.registry == nullptr) {
        result.error_code = "not_configured";
        result.error_message = "ToolRegistry 没装配";
        return result;
    }
    tools::Tool* tool = options_.registry->Find(request.node->tool);
    if (tool == nullptr) {
        // capability check 的运行时半边:定义列得出,跑时没有。
        // on_unavailable 由 runtime 按定义走 fail/skip/fallback/ask。
        result.error_code = "tool_unavailable";
        result.error_message = "工具未注册: " + request.node->tool;
        return result;
    }

    // 装配链:宿主带来的钩子/权限/trace 原样用;旧 confirm gate 只在宿主
    // 没给确认口时兜底(不越权覆盖正门装配)。
    agent::TurnWiring chain = options_.callbacks;
    if (!chain.on_tool_confirm && !chain.on_tool_confirm_async && options_.confirm) {
        chain.on_tool_confirm = [gate = options_.confirm](const std::string&, const std::string& name,
                                                          const nlohmann::json& input) {
            return gate(name, input);
        };
    }
    // 旧路的守门语义照旧:needs_confirm 的工具既没有宿主确认口也没有旧
    // gate 时,明拒 not_configured——RunOneTool 缺省放行,这里不许静默跟放。
    if (tool->needs_confirm() && !chain.on_permission_evaluate && !chain.on_tool_confirm &&
        !chain.on_tool_confirm_async) {
        result.error_code = "not_configured";
        result.error_message = "工具要确认,但没人管确认门: " + request.node->tool;
        return result;
    }

    // trace 上下文:发号口与事件口都装上才追踪(缺一 = 没装配,全空操作)。
    const bool trace_armed = options_.execution_id_issuer && chain.on_tool_trace;
    agent::ToolTraceContext trace_ctx;
    if (trace_armed) {
        trace_ctx.execution_id = options_.execution_id_issuer();
        trace_ctx.thread_id = options_.thread_id;
        trace_ctx.turn_id = !options_.turn_id.empty() ? options_.turn_id : request.run_id;
        trace_ctx.batch_id = request.node_run_id;
        trace_ctx.sequence_in_batch = 0;
        // 排队栅栏先落一枚(与 AgentLoop 的批次头同款):/trace 的批次账
        // 与恢复侧都靠它认批。
        agent::ToolTraceEvent scheduled;
        scheduled.kind = agent::ToolTraceEventKind::Scheduled;
        scheduled.execution_id = trace_ctx.execution_id;
        scheduled.item_id = trace_ctx.execution_id;
        scheduled.tool_use_id = request.node_run_id;
        scheduled.tool_name = request.node->tool;
        scheduled.batch_id = trace_ctx.batch_id;
        scheduled.sequence_in_batch = 0;
        scheduled.turn_id = trace_ctx.turn_id;
        scheduled.thread_id = trace_ctx.thread_id;
        // 批五:统一墙钟(口径不变,只收源)。
        scheduled.timestamp_ms = platform::WallClockNowMs();
        chain.on_tool_trace(scheduled);
    }

    // 正门一发:PreToolUse(schema 复检)/Plan 闸/确认档/执行/PostToolUse/
    // 编码清洗/finished 栅栏全在这条链里。tool_use_id 用本 attempt 的
    // node_run_id 宿主合成(模型没给,与 PTC 的 "ptc-N" 同一作法)。
    api::ToolUseBlock call;
    call.id = !request.node_run_id.empty() ? request.node_run_id : "wf-" + request.node->id;
    call.name = request.node->tool;
    call.input = request.resolved_input;
    const tools::Tool::Result tool_result = agent::RunOneTool(
        *options_.registry, call, chain, /*tool_filter=*/nullptr, std::string(),
        trace_armed ? &trace_ctx : nullptr);
    if (tool_result.is_error) {
        // 稳定码映射:旧两码(permission_denied/tool_error)不动,新路才有
        // 的失败形态(钩子拦/Plan 拒/schema 打回)按 RunOneTool 给的稳定码
        // 透传,journal 与 on_error 边看得见细因。
        result.error_code =
            (tool_result.error_code == agent::kErrPermissionDeclined ||
             tool_result.error_code == agent::kErrPermissionNoPromptDenied)
                ? std::string("permission_denied")
                : (tool_result.error_code.empty() ? std::string("tool_error") : tool_result.error_code);
        result.error_message = tool_result.content.substr(0, 500);
        return result;
    }
    // 工具结果原是文本;能解析成 JSON 就按结构交下游,不能就包 content 字段。
    nlohmann::json parsed = nlohmann::json::object();
    bool parsed_ok = false;
    try {
        parsed = nlohmann::json::parse(tool_result.content);
        parsed_ok = true;
    } catch (...) {
    }
    result.output = parsed_ok ? parsed : nlohmann::json{{"content", tool_result.content}};
    result.ok = true;
    return result;
}

// ---------------------------------------------------------------------------
// agent
// ---------------------------------------------------------------------------

AgentExecutor::AgentExecutor(Options options) : options_(std::move(options)) {}

NodeExecResult AgentExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    if (options_.registry == nullptr) {
        result.error_code = "not_configured";
        result.error_message = "agent 节点没有 ToolRegistry";
        return result;
    }

    // ---- 自定义 Agent(`agent: <name>`,阶段 5)---------------------------
    // 名字非空时先走统一解析:宿主查 AgentCatalog(canonical/裸名;包内
    // 短引用已在 Package 挂载层折成 canonical),解析不过(查无此名、
    // unavailable、定义或环境有错)在这里失败——运行时首知即报,不静默
    // 退回 default binding,也不悄悄换 general-purpose。
    std::optional<CustomAgentNodeResolution> custom;
    const bool is_custom = !request.node->agent.empty();
    if (is_custom) {
        if (!options_.custom_agent_resolver) {
            result.error_code = "not_configured";
            result.error_message = "agent 节点点名了自定义 Agent,但宿主没接解析口: " + request.node->agent;
            return result;
        }
        std::string resolve_error;
        custom = options_.custom_agent_resolver(*request.node, resolve_error);
        if (!custom.has_value()) {
            result.error_code = "agent_unresolved";
            result.error_message = "自定义 Agent 解析不过: " + request.node->agent +
                                   (resolve_error.empty() ? std::string("(查无此名,可用清单看 /agents)")
                                                          : ": " + resolve_error);
            return result;
        }
        if (!custom->resolved.ok()) {
            result.error_code = "agent_unresolved";
            result.error_message = "自定义 Agent \"" + request.node->agent + "\" 解析不过(定义或环境有错;先 " +
                                   "/agent doctor " + request.node->agent + " 看诊断):\n" +
                                   agent::FormatResolutionIssues(custom->resolved.issues);
            return result;
        }
        result.agent_name = custom->resolved_name;
    }

    std::optional<Binding> resolved;
    if (options_.resolve_binding) {
        resolved = options_.resolve_binding(*request.node);
    }
    Binding binding = resolved.has_value() ? std::move(*resolved) : options_.default_binding;
    if (binding.backend == nullptr) {
        result.error_code = "not_configured";
        result.error_message = "agent 节点没有 backend";
        return result;
    }
    if (is_custom) {
        // 统一解析的皮整份接管:provider/request/runtime/四段开关/工具谓词
        // 都在 Resolver 里合并完(与 agent 工具路同一只 AgentProfileResolver,
        // 两路逐字段一致的账钉在对账册)。backend 仍走宿主递的这条。
        binding.profile = custom->resolved.profile;
    }

    const std::string task_prompt = options_.task_loader ? options_.task_loader(request.node->task) : std::string();
    if (task_prompt.empty()) {
        result.error_code = "prompt_unreadable";
        result.error_message = "task 读不到: " + request.node->task;
        return result;
    }
    if (is_custom) {
        // 系统提示与 agent 工具路同源(阶段 5 的验收线):同一只
        // BuildSubagentPromptOptions + AssembleSystemPrompt + 预装技能段
        // ——Prompt Profile 五层回路、能力推导、AGENTS.md 继承、魂启停
        // 全按 Resolver 的决议走。task 是任务指令,不进系统提示(与
        // agent 工具路的用户 prompt 同位,进 user message)。
        const SubagentPromptMaterial& mat = options_.subagent_prompt_material;
        agent::ResolvedAgentProfile prompt_resolved = custom->resolved;
        if (!request.node->allowed_tools.empty()) {
            // 节点白名单压过 YAML 的 allow(契约 §4.8:调用方显式 > 定义
            // 缺省):谓词重设,effective_tools 同步收窄——prompt 的能力
            // 推导按交集算,文案不吹不存在的工具。
            std::set<std::string> allowed(request.node->allowed_tools.begin(), request.node->allowed_tools.end());
            std::vector<std::string> intersected;
            for (const std::string& name : prompt_resolved.effective_tools) {
                if (allowed.count(name) > 0) intersected.push_back(name);
            }
            prompt_resolved.effective_tools = std::move(intersected);
        }
        binding.profile.system_prompt =
            agent::AssembleSystemPrompt(tools::BuildSubagentPromptOptions(
                mat.cwd, custom->resolved_name, mat.prompts_dir, mat.project_prompts_dir,
                mat.project_instructions, mat.skills_segment, binding.profile, &custom->material,
                &prompt_resolved, mat.package_profile_roots)) +
            tools::AppendPreloadedSkills(custom->material.definition.skills_preload,
                                         custom->material.preloaded_skills);
    } else {
        binding.profile.system_prompt = task_prompt;
    }
    // Token 账本单 A1:agent 节点的请求用途是 workflow_node,不是从
    // default_binding/resolve_binding/自定义 Agent 解析继承来的默认值
    //(那些口径没人替 workflow 显式设过,恒是 AgentProfile 的默认
    // MainTurn)——显式覆盖。resolved_prompt_base 一并清:两条系统提示
    // 装配路(自定义走 AssembleSystemPrompt、非自定义直接拿 task 文件当
    // 提示)都不经 ResolvedPromptBuilder,没有底账可用,manifest 缺席。
    binding.profile.purpose = accounting::RequestPurpose::WorkflowNode;
    binding.profile.resolved_prompt_base.reset();
    if (!is_custom && request.node->step_limit > 0) {
        // 自定义路的步数在 Resolver 里并过(节点 step_limit 走 overrides
        // 三级:入参 > YAML > 父步数),这里不重设,免得两笔账打架。
        binding.profile.runtime.max_steps_per_turn = request.node->step_limit;
    }
    // ---- 任务总 turn 帽(turn 预算单 P0-3):与 agent 工具路同一本账 ----
    // 自定义路的数值在 Resolver 里并完(节点 turn_limit 走 overrides,只可
    // 收窄);非自定义路直接取节点的 turn_limit。装一枚节点寿命的本地
    // TurnBudgetAccount(engine 抽象,workflow 不认台账)——首轮与 steering
    // 续投共用,不重领;0 = 不设,不装门,行为与从前一字不差。
    const int node_turn_limit = is_custom ? custom->resolved.turn_budget.max_turns : request.node->turn_limit;
    std::optional<agent::TurnBudgetAccount> node_turn_account;
    if (node_turn_limit > 0) {
        node_turn_account.emplace(node_turn_limit);
    }
    // 工具可见性(病十三的方向):allowed_tools 的白名单写进皮,不再走
    // loop 级 setter。自定义路的 YAML allow/deny 已由 Resolver 装好,节点
    // 白名单(给了的话)压过它——同一道门,非自定义路行为一字不动。
    if (!request.node->allowed_tools.empty()) {
        const auto allowed = std::make_shared<const std::set<std::string>>(
            request.node->allowed_tools.begin(), request.node->allowed_tools.end());
        binding.profile.tool_filter = [allowed](const tools::Tool& tool) {
            return allowed->contains(tool.name());
        };
        binding.profile.tool_filter_denial = "此工具不在 workflow agent 节点的 allowed_tools 里。";
    } else if (is_custom && binding.profile.tool_filter == nullptr) {
        // Resolver 的 allow/deny 全空时旧语义是全放行(自定义 Agent 不吃
        // 装配层的延迟过滤)——与 agent 工具路同一笔账。
        binding.profile.tool_filter = [](const tools::Tool&) { return true; };
    }

    agent::Agent task_agent(*binding.backend, *options_.registry, std::move(binding.profile));

    std::string text;
    std::int64_t tokens = 0;
    bool tokens_overflow = false;
    // 事件流(批二余款:显示出水只有这只口)。适配器常起——结果要观察正文
    // 与 usage 记账(result 的 text/tokens 从流里取);装了 sink 的节点再把
    // 同一份流落会话 sink——turn_id 用本次 run 的 run_id(节点嵌套轮,与
    // ToolExecutor 的 trace 上下文同口径)。控制口(确认/钩子)原样走
    // TurnWiring。
    agent::TurnWiring wiring = options_.callbacks;
    // 异步工具 P2:节点尝试域的异步运行时(接线见下方 trajectory 块)。
    std::unique_ptr<runtime::AsyncToolRuntime> node_async_runtime;
    // node attempt 账(workflow 会话归属统一单):agent 节点的模型边界与
    // 工具事件落本 attempt 的 node stream(ownership 与子代理同款:声明
    // 才进、无主拒)。桥接管 boundary/trace/results 三口——父会话 sink 不
    // 再旁听节点内幕,父子文件只传边界引用(§3.5/§15.6)。没接账
    //(headless 测试)行为与从前一字不差。
    runtime::TrajectoryTurnBridge* node_turn = nullptr;
    if (request.trajectory != nullptr) {
        node_turn = &request.trajectory->turn_bridge();
        wiring.boundary_recorder = node_turn;
        wiring.on_tool_trace = [node_turn](const agent::ToolTraceEvent& event) {
            node_turn->OnToolTrace(event);
        };
        wiring.on_tool_results_committed = [node_turn](const std::string& batch_id,
                                                       const api::Message& results) {
            node_turn->OnToolResultsCommitted(batch_id, results);
        };
        // V3-REAL-05(真实会话审计棒一):模型历史预览钩子——workflow 节点
        // 不经 ToolTraceHub 的统一接线,这里直挂节点账桥(与 hub.Install
        // 同款):工具结果消息入节点历史前,超帽全文就地归仓换固定预览,
        // 节点实发与账上 tool 消息吃同一份(账实一致)。v2 桥默认穿透——
        // rewrite 钩子只挂 v3 在管预览的节点账(能力位判),钩子非空会把
        // loop 切进 adapter bytes/4 口径,v2 节点不挂,预检/校准器照旧。
        wiring.capture_tool_result = [node_turn](const api::ToolResultBlock& result) {
            return node_turn->CaptureToolResult(result);
        };
        if (node_turn->ManagesToolResultPreviews()) {
            wiring.rewrite_tool_results_for_history = [node_turn](api::Message& results) {
                return node_turn->RewriteToolResultsForHistory(results);
            };
        }
        wiring.configure_action_summary = [node_turn](api::Backend* backend, const runtime::ActionSummaryProfile& profile) {
            node_turn->ConfigureActionSummary(backend, profile);
        };
        // 异步工具 P2(Workflow llm/agent 节点接线):节点尝试域的异步运行
        // 时——请求边界消费同一只 ResultDeliveryPlanner(不另造)。寿命随
        // 本次节点尝试(单 §9 Workflow:依赖节点只在业务结果与 output.commit
        // 落稳后放行,接到 jobId 不等于节点完成——闸门接单不给节点放行,
        // 节点收口仍走原有 output.commit 链)。零策略 dormant:workflow 的
        // 异步工具白名单归后续装配(P3)。
        if (node_turn->v3_writer() != nullptr) {
            runtime::AsyncToolRuntime::Hooks async_hooks;
            async_hooks.writer = node_turn->v3_writer();
            async_hooks.writer_mutex = node_turn->v3_shared_mutex();
            runtime::AsyncToolRuntimeOptions async_options;
            node_async_runtime = runtime::AsyncToolRuntime::Create(std::move(async_hooks),
                                                                   std::move(async_options));
            if (node_async_runtime != nullptr) {
                node_async_runtime->InstallTurnBridge(node_turn);
                wiring.tool_batch_gate = node_async_runtime->gate();
                wiring.delivery_planner = node_async_runtime->planner();
            }
        }
    }
    // ---- 写前作用域闸(AGENTS.md 作用域单 P0,§7.6)-----------------------
    // 每枚 agent 节点执行时自起一份已见指纹账(节点跑完即弃,不与兄弟
    // 节点或主会话共享);Resolver 与主代理/agent 工具同一只。基线按
    // subagent_prompt_material 里那截串"逐字节对上"预登记。没接 resolver
    //(旧装配/单测)= 不过闸,行为照旧。
    if (options_.instruction_resolver != nullptr) {
        auto node_scope_state = std::make_shared<tools::InstructionScopeState>();
        tools::MarkBaselineSeen(*options_.instruction_resolver, *node_scope_state,
                                 tools::Utf8ToPath(options_.subagent_prompt_material.cwd),
                                 options_.subagent_prompt_material.project_instructions);
        wiring.on_scope_gate =
            tools::BuildScopeGateCallback(options_.instruction_resolver, std::move(node_scope_state));
    }
    runtime::TurnEventAdapter events(!options_.thread_id.empty() ? options_.thread_id : std::string("workflow"),
                                     options_.ids != nullptr ? *options_.ids : runtime::ProcessIdAuthority());
    {
        runtime::EventSink* sink = options_.event_sink;
        std::string* text_out = &text;
        std::int64_t* tokens_out = &tokens;
        bool* tokens_overflow_out = &tokens_overflow;
        const std::string node_run_id = request.node_run_id;
        const std::string node_id = request.node->id;
        const std::string node_label = request.node->label;
        events.Attach([sink, text_out, tokens_out, tokens_overflow_out, node_run_id, node_id,
                       node_label](const runtime::ServerEvent& event) {
            switch (event.kind) {
                case runtime::ServerEventKind::ItemDelta:
                    if (event.item_kind == runtime::ItemKind::Text) {
                        *text_out += event.text;
                    }
                    break;
                case runtime::ServerEventKind::UsageUpdated:
                    AccumulateWorkflowTokens(*tokens_out, *tokens_overflow_out,
                                             PayloadTotalTokens(event.payload));
                    break;
                default:
                    break;
            }
            if (sink != nullptr) {
                runtime::ServerEvent forwarded = event;
                if (!forwarded.payload.is_object()) forwarded.payload = nlohmann::json::object();
                forwarded.payload["workflow_node_run_id"] = node_run_id;
                forwarded.payload["workflow_node_id"] = node_id;
                forwarded.payload["workflow_node_label"] = node_label;
                sink->Emit(forwarded);
            }
        });
        events.Start(request.run_id);
    }
    wiring.events = &events;
    // 任务 turn 门(turn 预算单):本地账户造一枚窄门递给引擎,AgentLoop 在
    // 请求发出前原子准入,assistant 入 history 后确认完成。账户寿命盖过
    // DriveTurn(栈上,同函数)。
    agent::ModelTurnBudgetGate node_turn_gate;
    if (node_turn_account.has_value()) {
        node_turn_gate = agent::MakeLocalTurnBudgetGate(&*node_turn_account);
        wiring.turn_budget = &node_turn_gate;
    }
    // workflow 没接审批宿主时,危险工具明拒;不能因回调空着便默认放行。
    if (!wiring.on_permission_evaluate && !wiring.on_tool_confirm && !wiring.on_tool_confirm_async) {
        wiring.on_tool_confirm = [](const std::string&, const std::string&, const nlohmann::json&) {
            return false;
        };
        // 拒词也说明白:缺省那句"用户拒绝"是假话——根本没人可拒。
        wiring.on_tool_denial_text = [](const std::string&, const std::string& name) {
            return "workflow agent 节点未接审批宿主，已拒绝 " + name;
        };
    }
    // Resolver 已给出父子求交后的有效五档。预裁定与最终确认必须共用它：
    // 只包确认口会让父 Yolo 在更早的 evaluator 阶段直接 Allow。
    if (custom.has_value() && custom->permission_floor.has_value()) {
        const lubancode::ApprovalMode effective = *custom->permission_floor;
        if (wiring.on_permission_evaluate_floored) {
            auto floored_evaluate = wiring.on_permission_evaluate_floored;
            wiring.on_permission_evaluate =
                [floored_evaluate, effective](const std::string& tool_use_id, const std::string& name,
                                              tools::ApprovalClass approval_class,
                                              const nlohmann::json& input,
                                              const runtime::ToolHookDecision& pre) {
                    return floored_evaluate(tool_use_id, name, approval_class, input, pre, effective);
                };
        }
        if (wiring.on_tool_confirm_floored) {
            auto floored = wiring.on_tool_confirm_floored;
            wiring.on_tool_confirm = [floored, effective](const std::string& tool_use_id, const std::string& name,
                                                          const nlohmann::json& input) {
                return floored(tool_use_id, name, input, effective);
            };
        }
    }

    // turn 推进走 TurnHarness。面板补充只在一轮正常收口后取，取到便另开
    // 一轮；送不成由 batch.restore 退回原队列。
    api::Message task_input;
    task_input.role = api::Role::User;
    if (is_custom) {
        // 自定义路(阶段 5):task 是任务指令,与 agent 工具路的用户 prompt
        // 同位——正文在前、节点的 resolved input 在后,同一条 user message。
        std::string user_text = task_prompt;
        if (!request.resolved_input.empty()) {
            if (!user_text.empty()) user_text += "\n\n";
            user_text += request.resolved_input.dump();
        }
        task_input.content.push_back(api::TextBlock{std::move(user_text)});
    } else {
        task_input.content.push_back(api::TextBlock{request.resolved_input.dump()});
    }
    agent::DriveOptions drive_options;
    drive_options.cancel = request.cancel;
    // 任务 turn 帽的轮间闸(turn 预算单 §7.3):额度尽时不领 steering 批次,
    // 直接按 turn 预算耗尽收口(批次留在源队列,restore 语义归 steering 源)。
    if (node_turn_account.has_value()) {
        drive_options.turn_budget_exhausted = [&node_turn_account]() {
            return node_turn_account->SnapshotLock().Exhausted();
        };
        drive_options.turn_budget_snapshot = [&node_turn_account]() {
            return node_turn_account->SnapshotLock();
        };
    }
    int steering_round = 1;
    if (options_.steering) {
        drive_options.continuation = [this, &request, &events, &text,
                                      &steering_round]() -> std::optional<agent::ContinuationBatch> {
            // 先收当前文字条目，再把用户补充记进详情账；下一轮正文才会排
            // 在补充之后，不会倒插回上一张卡。
            events.Finish(runtime::Outcome::Succeeded);
            auto batch = options_.steering(request);
            if (!batch.has_value()) return std::nullopt;
            text.clear();  // workflow 输出认最后一轮，旧轮仍留在事件账里。
            ++steering_round;
            events.Start(request.run_id + "-r" + std::to_string(steering_round));
            agent::ContinuationBatch out;
            out.input = std::move(batch->input);
            out.restore = std::move(batch->restore);
            return out;
        };
    }
    // node 账开轮(§3.6:node attempt 的完整轨迹在 node JSONL):宿主编排
    // 派工,scheduled_host 小 turn;task 正文记作主输入。prepared 记不住
    // 时 DriveTurn 的模型边界自然停发(§7.4,fail closed)。
    if (node_turn != nullptr) {
        node_turn->BeginTurn("turn-1", "scheduled_host");
        node_turn->RecordInput(task_input);
    }
    const agent::DriveReport drive =
        agent::DriveTurn(task_agent, wiring, std::move(task_input), std::move(drive_options));

    // 事件流收口:DriveTurn 一返回就按收场分型 Finish(后面的早退分支各
    // 走各的 error_code,终态映射在这定死:报错/预算尽 = Failed,打断 =
    // Cancelled,其余 Succeeded)。
    const bool empty_output = drive.final_round.has_value() && drive.final_round->length_empty_output;
    events.Finish(!drive.ok || drive.hit_step_limit || drive.hit_turn_limit || empty_output
                      ? runtime::Outcome::Failed
                  : drive.cancelled ? runtime::Outcome::Cancelled
                                    : runtime::Outcome::Succeeded,
                  drive.ok ? std::string() : drive.error);
    // node 账收轮:与事件流同一分型(agent_tool 路同款——悬空调用由桥自己
    // 补 cancelled,不冒充执行过)。
    if (node_turn != nullptr) {
        const bool turn_ok =
            drive.ok && !drive.hit_step_limit && !drive.hit_turn_limit && !empty_output;
        node_turn->EndTurn(turn_ok, drive.cancelled, drive.ok ? std::string() : drive.error);
    }
    result.tokens_used = tokens;
    result.tokens_overflow = tokens_overflow;
    if (!drive.ok) {
        result.error_code = "agent_error";
        result.error_message = drive.error.substr(0, 500);
        return result;
    }
    if (drive.hit_step_limit) {
        result.error_code = "budget_exhausted";
        result.error_message = "agent 节点达到 step_limit";
        return result;
    }
    if (drive.hit_turn_limit) {
        // 任务总 turn 帽收口(turn 预算单 §7.2):首轮与 steering 续投合计到
        // 帽。部分结果不丢——已得正文照常带回 output,错误页写明账面。
        if (text.empty() && !task_agent.History().empty()) {
            for (const auto& block : task_agent.History().back().content) {
                if (const auto* body = std::get_if<api::TextBlock>(&block)) text += body->text;
            }
        }
        try {
            result.output = nlohmann::json::parse(text);
        } catch (...) {
            result.output = nlohmann::json{{"content", text}};
        }
        result.empty = text.empty();
        result.error_code = "budget_exhausted";
        if (drive.turn_budget.has_value()) {
            result.error_message = "agent 节点 turn 预算已用满(" +
                                   std::to_string(drive.turn_budget->attempted) + "/" +
                                   std::to_string(drive.turn_budget->limit) + " 次请求,完整返回 " +
                                   std::to_string(drive.turn_budget->completed) + " 次)";
        } else {
            result.error_message = "agent 节点 turn 预算已用满";
        }
        return result;
    }
    if (empty_output) {
        result.error_code = "output_budget_exhausted";
        result.error_message = "agent 节点输出预算耗尽，未产出正文";
        return result;
    }

    // 有的后端不逐段吐 TextDelta，只在历史收口；以 Agent 的真历史兜底。
    if (text.empty() && !task_agent.History().empty()) {
        for (const auto& block : task_agent.History().back().content) {
            if (const auto* body = std::get_if<api::TextBlock>(&block)) text += body->text;
        }
    }
    try {
        result.output = nlohmann::json::parse(text);
    } catch (...) {
        result.output = nlohmann::json{{"content", text}};
    }
    result.empty = text.empty();
    result.ok = true;
    return result;
}

// ---------------------------------------------------------------------------
// llm
// ---------------------------------------------------------------------------

LlmExecutor::LlmExecutor(Options options) : options_(std::move(options)) {}

NodeExecResult LlmExecutor::Execute(const NodeExecRequest& request) {
    std::string system_prompt;
    if (options_.prompt_loader) {
        system_prompt = options_.prompt_loader(request.node->prompt);
    }
    return ExecuteWithPrompt(request, system_prompt);
}

NodeExecResult LlmExecutor::ExecuteWithPrompt(const NodeExecRequest& request, const std::string& prompt_text) {
    NodeExecResult result;
    std::optional<Binding> resolved;
    if (options_.resolve_binding) resolved = options_.resolve_binding(*request.node);
    Binding binding;
    if (resolved.has_value()) {
        binding = std::move(*resolved);
    } else {
        binding.backend = options_.backend;
        binding.model = options_.model;
        binding.reasoning_effort = options_.reasoning_effort;
        binding.reasoning = options_.reasoning;
    }
    if (binding.backend == nullptr) {
        result.error_code = "not_configured";
        result.error_message = "llm 节点没有 backend";
        return result;
    }
    if (prompt_text.empty()) {
        result.error_code = "prompt_unreadable";
        result.error_message = "prompt 读不到: " + request.node->prompt;
        return result;
    }

    // 采样走 SampleModel 原语(批一·病四):路只有一条,提示拼装仍在本层。
    // 旧路的语义原样:无看门狗、无取消;流错折 Api;Cancelled 单列。
    agent::SampleRequest sample;
    sample.model = binding.model;
    sample.reasoning_effort = binding.reasoning_effort;
    sample.reasoning = binding.reasoning;
    sample.system = prompt_text;
    if (options_.max_output_tokens > 0) {
        sample.max_tokens = static_cast<int>(options_.max_output_tokens);
    }
    api::Message user;
    user.role = api::Role::User;
    user.content.push_back(api::TextBlock{request.resolved_input.dump()});
    sample.messages.push_back(std::move(user));

    runtime::TurnEventAdapter events(!options_.thread_id.empty() ? options_.thread_id : std::string("workflow"),
                                     options_.ids != nullptr ? *options_.ids : runtime::ProcessIdAuthority());
    if (options_.event_sink != nullptr) {
        runtime::EventSink* sink = options_.event_sink;
        const std::string node_run_id = request.node_run_id;
        const std::string node_id = request.node->id;
        const std::string node_label = request.node->label;
        events.Attach([sink, node_run_id, node_id, node_label](const runtime::ServerEvent& event) {
            runtime::ServerEvent forwarded = event;
            if (!forwarded.payload.is_object()) forwarded.payload = nlohmann::json::object();
            forwarded.payload["workflow_node_run_id"] = node_run_id;
            forwarded.payload["workflow_node_id"] = node_id;
            forwarded.payload["workflow_node_label"] = node_label;
            sink->Emit(forwarded);
        });
    }

    agent::SampleOptions sample_options;
    sample_options.cancel = request.cancel;
    // node attempt 账(workflow 会话归属统一单):采样边界落本 attempt 的
    // node stream。宿主派工开 scheduled_host 小 turn,首条 user 消息记作
    // 主输入;prepared 记不住时 SampleModel 停在请求边界(§7.4,fail
    // closed)。没接账(headless 测试)采样行为与从前一字不差。
    runtime::TrajectoryTurnBridge* node_turn = nullptr;
    if (request.trajectory != nullptr) {
        node_turn = &request.trajectory->turn_bridge();
        sample_options.boundary_recorder = node_turn;
        node_turn->BeginTurn("turn-1", "scheduled_host");
        if (!sample.messages.empty()) {
            node_turn->RecordInput(sample.messages.front());
        }
    }
    std::string final_text;
    std::function<void()> inflight_restore;
    int round = 1;
    for (;;) {
        events.Start(round == 1 ? request.run_id : request.run_id + "-r" + std::to_string(round));
        events.OnModelStepStarted(round - 1);
        const agent::SampleResult sampled = agent::SampleModel(*binding.backend, sample, sample_options);
        AccumulateWorkflowTokens(result.tokens_used, result.tokens_overflow,
                                 api::CheckedTotalTokens(sampled.usage));
        if (sampled.usage_reported) {
            api::UsageReport usage;
            usage.usage = sampled.usage;
            usage.step_index = round - 1;
            usage.model = binding.model;
            events.OnUsage(usage);
        }
        if (!sampled.ok) {
            if (inflight_restore) inflight_restore();
            events.Finish(sampled.error.kind == api::ErrorKind::Cancelled
                              ? runtime::Outcome::Cancelled
                              : runtime::Outcome::Failed,
                          sampled.error.message);
            if (node_turn != nullptr) {
                node_turn->EndTurn(false, sampled.error.kind == api::ErrorKind::Cancelled,
                                   sampled.error.message);
            }
            result.error_code =
                sampled.error.kind == api::ErrorKind::Cancelled ? "cancelled" : "api_error";
            result.error_message = sampled.error.message.substr(0, 500);
            return result;
        }
        inflight_restore = nullptr;  // 这一批已经随模型请求送达。
        final_text = sampled.text;
        events.OnTextDelta(sampled.text);
        events.Finish(runtime::Outcome::Succeeded);

        auto steering = options_.steering ? options_.steering(request) : std::nullopt;
        if (!steering.has_value()) break;

        api::Message assistant;
        assistant.role = api::Role::Assistant;
        assistant.content.push_back(api::TextBlock{sampled.text});
        sample.messages.push_back(std::move(assistant));
        api::Message followup;
        followup.role = api::Role::User;
        followup.content.push_back(api::TextBlock{steering->input});
        sample.messages.push_back(std::move(followup));
        inflight_restore = std::move(steering->restore);
        ++round;

        if (request.cancel != nullptr && request.cancel->load(std::memory_order_acquire)) {
            if (inflight_restore) inflight_restore();
            if (node_turn != nullptr) {
                node_turn->EndTurn(false, true, "用户取消");
            }
            result.error_code = "cancelled";
            result.error_message = "用户取消";
            return result;
        }
    }
    if (node_turn != nullptr) {
        node_turn->EndTurn(true, false, std::string());
    }

    nlohmann::json parsed = nlohmann::json::object();
    bool parsed_ok = false;
    try {
        parsed = nlohmann::json::parse(final_text);
        parsed_ok = true;
    } catch (...) {
    }
    result.output = parsed_ok ? parsed : nlohmann::json{{"content", final_text}};
    result.ok = true;
    return result;
}

// ---------------------------------------------------------------------------
// approval / ask_user
// ---------------------------------------------------------------------------

ApprovalExecutor::ApprovalExecutor(runtime::InteractionBroker* broker) : broker_(broker) {}

NodeExecResult ApprovalExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    if (broker_ == nullptr) {
        result.error_code = "not_configured";
        result.error_message = "approval 节点没有 InteractionBroker(不挂死,明报)";
        return result;
    }
    runtime::ApprovalRequest approval;
    approval.tool_name = "workflow_approval:" + request.node->id;
    approval.input = request.resolved_input;
    approval.reason = "workflow 节点 " + request.node->id + " 请求审批";
    auto future = broker_->AskApproval(approval);
    const auto decision = future->WaitApproval();
    if (!decision.has_value()) {
        result.error_code = "cancelled";
        result.error_message = "审批悬空收口(没人可答)";
        return result;
    }
    switch (decision->decision) {
        case runtime::InteractionDecision::Accept:
        case runtime::InteractionDecision::AcceptForSession:
            result.output = nlohmann::json{{"approved", true}};
            result.ok = true;
            return result;
        case runtime::InteractionDecision::Decline:
            result.error_code = "approval_declined";
            result.error_message = decision->reason.empty() ? "用户拒绝" : decision->reason;
            return result;
        case runtime::InteractionDecision::Cancel:
            result.error_code = "cancelled";
            result.error_message = "审批被取消";
            return result;
    }
    result.error_code = "cancelled";
    return result;
}

AskUserExecutor::AskUserExecutor(runtime::InteractionBroker* broker) : broker_(broker) {}

NodeExecResult AskUserExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    const auto answer_matches = [&request](const char* field,
                                           const std::vector<std::string>& answers) {
        const auto configured = request.resolved_input.find(field);
        if (configured == request.resolved_input.end() || !configured->is_array()) return false;
        for (const auto& candidate : *configured) {
            if (!candidate.is_string()) continue;
            if (std::find(answers.begin(), answers.end(), candidate.get<std::string>()) != answers.end()) {
                return true;
            }
        }
        return false;
    };
    const bool review_approved = request.resolved_input.value("review_approved", true);
    bool delegated_before = false;
    if (const auto previous = request.resolved_input.find("previous");
        previous != request.resolved_input.end() && previous->is_object()) {
        const auto outputs = previous->find("outputs");
        if (outputs != previous->end() && outputs->is_object()) {
            const auto prior = outputs->find(request.node->id);
            delegated_before = prior != outputs->end() && prior->is_object() &&
                               prior->value("delegated", false);
        }
    }
    // 皇帝已把余下细节交给规划者后，后续轮只走“修订 -> 独立复审”。
    // 复审没过便再修，不再把新问题一张张弹回御前。
    if (delegated_before) {
        result.output = nlohmann::json{{"answers", nlohmann::json::array()},
                                       {"skipped", true},
                                       {"delegated", true},
                                       {"approved", review_approved},
                                       {"complete", review_approved},
                                       {"overridden", false}};
        result.ok = true;
        return result;
    }
    // 澄清 loop 用：上游已经判明“信息够了”时，不再弹一张多余菜单。
    if (request.resolved_input.value("skip_when", false)) {
        result.output = nlohmann::json{{"answers", nlohmann::json::array()},
                                       {"skipped", true},
                                       {"delegated", false},
                                       {"approved", true},
                                       {"complete", true},
                                       {"overridden", false}};
        result.ok = true;
        return result;
    }
    if (broker_ == nullptr) {
        result.error_code = "not_configured";
        result.error_message = "ask_user 节点没有 InteractionBroker(不挂死,明报)";
        return result;
    }
    runtime::QuestionRequest question;
    question.question = request.resolved_input.value("question", std::string("请补充:"));
    if (const auto header = request.resolved_input.find("header");
        header != request.resolved_input.end() && header->is_string()) {
        question.header = header->get<std::string>();
    }
    if (const auto multi = request.resolved_input.find("multi_select");
        multi != request.resolved_input.end() && multi->is_boolean()) {
        question.multi_select = multi->get<bool>();
    }
    if (const auto options = request.resolved_input.find("options");
        options != request.resolved_input.end() && options->is_array()) {
        for (const auto& option : *options) {
            runtime::QuestionOption parsed;
            if (option.is_string()) {
                parsed.label = option.get<std::string>();
            } else if (option.is_object()) {
                parsed.label = option.value("label", std::string());
                parsed.description = option.value("description", std::string());
            }
            if (!parsed.label.empty()) question.options.push_back(std::move(parsed));
        }
    }
    auto future = broker_->AskQuestion(question);
    const auto answer = future->WaitQuestion();
    if (!answer.has_value() || answer->answers.empty()) {
        result.error_code = "cancelled";
        result.error_message = "提问悬空收口";
        return result;
    }
    const bool delegated = answer_matches("delegate_answers", answer->answers);
    // 墨敕(override_answers):门下已驳(review_approved=false)时皇帝仍可
    // 越权放行,命中即拍板,不掺和 approve 的账。
    const bool overridden = answer_matches("override_answers", answer->answers);
    const bool approved = overridden || (review_approved && answer_matches("approve_answers", answer->answers));
    result.output = nlohmann::json{{"answers", answer->answers},
                                   {"delegated", delegated},
                                   {"approved", approved},
                                   // 委托至少再过一轮规划与门下复审，不能当场越闸。
                                   {"complete", approved},
                                   // 恒在键:下游模板不判存在,直接读。
                                   {"overridden", overridden}};
    result.ok = true;
    return result;
}

// ---------------------------------------------------------------------------
// skill
// ---------------------------------------------------------------------------

SkillExecutor::SkillExecutor(std::shared_ptr<LlmExecutor> llm, std::map<std::string, std::string> skill_bodies)
    : llm_(std::move(llm)), skill_bodies_(std::move(skill_bodies)) {}

NodeExecResult SkillExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    const auto it = skill_bodies_.find(request.node->skill);
    if (it == skill_bodies_.end()) {
        result.error_code = "unknown_skill";
        result.error_message = "skill 不存在: " + request.node->skill;
        return result;
    }
    if (llm_ == nullptr) {
        result.error_code = "not_configured";
        result.error_message = "skill 节点没有 llm 执行器托底";
        return result;
    }
    // 把 SKILL.md 装进执行上下文:不改图、不执行文本,只作为章法喂给
    // 单次模型调用(单子"Workflow 与 Skill":不把 Skill 文本当代码跑)。
    return llm_->ExecuteWithPrompt(request, it->second);
}

// ---------------------------------------------------------------------------
// subflow
// ---------------------------------------------------------------------------

SubflowExecutor::SubflowExecutor(DefinitionResolver resolver, RuntimeRunner runner)
    : resolver_(std::move(resolver)), runner_(std::move(runner)) {}

NodeExecResult SubflowExecutor::Execute(const NodeExecRequest& request) {
    NodeExecResult result;
    auto def = resolver_(request.node->subflow_id);
    if (!def.has_value()) {
        result.error_code = "unknown_subflow";
        result.error_message = "workflow 不存在: " + request.node->subflow_id;
        return result;
    }
    // 输入显式映射(单子:子 Workflow 只拿显式映射的输入,不默认继承)。
    const WorkflowRunSummary sub = runner_(*def, request.resolved_input);
    if (sub.state == RunState::Succeeded) {
        result.output = sub.result;
        result.ok = true;
        result.tokens_used = sub.tokens_used;
        result.tokens_overflow = sub.tokens_overflow;
        return result;
    }
    // 错误不能穿墙变成一串文本(单子 Edge 一节):稳定 code 交回父图。
    result.error_code = "subflow_" + ToString(sub.state);
    result.error_message = sub.error_code + ": " + sub.error_message;
    return result;
}

}  // namespace lubancode::workflow
