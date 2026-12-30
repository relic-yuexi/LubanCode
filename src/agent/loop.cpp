// AgentLoop 与 RunOneTool 的实现。Agent 本体在 agent/agent.cpp,上下文账
// 在 agent/context_manager.cpp——这里只剩轮次推进:拼请求(皮上的叠层就
// 地生效)、发流、工具循环、收口。

#include "agent/loop.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <limits>
#include <type_traits>
#include <utility>
#include <variant>

#include "agent/agent.hpp"
#include "agent/compact.hpp"  // TakeStandaloneArchiveHead:存档头收编进 system(§〇.4)
#include "agent/context.hpp"
#include "agent/context_events.hpp"
#include "agent/prefix.hpp"
#include "agent/prompts.hpp"
#include "agent/resolved_prompt_builder.hpp"  // Token 账本单 A1:三层后叠 + manifest 同一次解析
#include "agent/token_calibrator.hpp"  // token 估算校准:真实 usage 反推的会话级系数
#include "agent/tool_result_images.hpp"  // 工具结果图片回喂:请求出门前的 base64 重灌
#include "agent/tool_batch_budget.hpp"
#include "agent/tool_batch_schedule.hpp"  // 只读并行单 P2:批次调度核心(策略/划批/有界执行器)
#include "api/assembler.hpp"
#include "api/usage_aggregation.hpp"
#include "api/model_input_snapshot.hpp"
#include "api/tool_args_repair.hpp"  // 入参兜底:稳定码 tool.input.*
#include "agent/unattended_guard.hpp"  // WallClockBudget:one-shot 墙钟预算(步顶闸/附注/死线)
#include "hooks/middleware_builtins.hpp"
#include "text/i18n.hpp"
#include "hooks/hash.hpp"  // Sha256Hex:trace 的入参/结果摘要锚
#include "platform/text_encoding.hpp"  // SanitizeExternalText:工具结果的第一道编码关口
#include "platform/wall_clock.hpp"     // trace 与计划动作须共用一枚墙钟
#include "runtime/middleware_runtime.hpp"  // LuaHook P0-B:PreRequest 快照投影(§4.36)
#include "runtime/plan_mode.hpp"       // kErrModeDenied:Plan 硬闸的稳定码
#include "tools/instruction_scope.hpp"  // 闸文案两档前缀:握手/超预算的分账
#include "tools/schema_check.hpp"      // updatedInput 改写后的 schema 复检
#include "platform/log_sink.hpp"

namespace lubancode::agent {

namespace {
constexpr std::size_t kContextPreflightHeadroomTokens = 512;

std::string FormatRecoveryElapsed(std::chrono::milliseconds elapsed) {
    const auto total_seconds = std::chrono::duration_cast<std::chrono::seconds>(elapsed).count();
    if (total_seconds < 60) {
        return std::to_string(total_seconds) + "s";
    }
    const auto minutes = total_seconds / 60;
    const auto seconds = total_seconds % 60;
    return std::to_string(minutes) + "m" + (seconds < 10 ? "0" : "") + std::to_string(seconds) + "s";
}

// 预检放不下时的应急输出预留(派工单 §四):常规预留(声明值/保守估)装
// 不下、当前消息自己装得下时启用——按窗口取一个小而正的值,让任务能在
// 同一上下文里收尾交出短交接,而不是当场死掉叫用户开新会话。
// clamp(window/16, 2k, 8k);窗口未知给 4096。
std::size_t EmergencyOutputReserveTokens(std::size_t window_tokens) {
    std::size_t reserve = window_tokens == 0 ? 4096 : window_tokens / 16;
    if (reserve < 2048) {
        reserve = 2048;
    }
    if (reserve > 8192) {
        reserve = 8192;
    }
    return reserve;
}

// 应急收窄时注入的一次性收尾交代(派工单 §4.2/§4.4):模型当轮立即收尾,
// 交出已跑命令、关键结果、未提交改动与后续建议——durable handoff 的正文
// 由模型按这段指引产出,现场(工具结果/检查点/隔离房)由宿主保住。
std::string BuildContextWrapupNudgeText(std::size_t emergency_reserve) {
    return "[宿主] 上下文将尽:本请求的输出预留已临时收窄至约 " + std::to_string(emergency_reserve) +
           " token。请立即收尾,不再发起新的工具调用;用一段简短交接写明:已执行的命令与其结果、关键结论、"
           "未提交的改动、建议的后续步骤。";
}

// Unix epoch 毫秒。chrono 不同 clock 不能混算;所有台账都从 platform
// 取墙钟,免得各自换算后留下不同口径。
std::int64_t NowMsEpoch() {
    return platform::WallClockNowMs();
}

// 发送前的保守尺。日常预算仍用全库统一的 EstimateUtf8Tokens；临出门再
// 给“空白隔开的短词”逐枚托底。`a a a ...` 在常见 tokenizer 里几乎一词
// 一 token，旧尺只按 4 ASCII/ token 会少算一半，正是 MiniCPM 真机越窗
// 的那副形状。取 max，不把普通长英文按一字一 token 粗暴拦掉。
// calibration(token 估算校准单):校准系数乘在取 max 之后的总量上——
// 真实分词比率把两把尺同比例带偏,托底尺的"取最坏"语义不因校准失序。
std::size_t EstimateTextTokensForPreflight(const std::string& text, double calibration = 1.0) {
    std::size_t whitespace_terms = 0;
    bool in_term = false;
    for (const unsigned char ch : text) {
        const bool separator = std::isspace(ch) != 0;
        if (!separator && !in_term) {
            ++whitespace_terms;
        }
        in_term = !separator;
    }
    return ApplyTokenCalibration(std::max(EstimateUtf8Tokens(text), whitespace_terms), calibration);
}

std::size_t EstimateMessageTokensForPreflight(const api::Message& message, double calibration = 1.0) {
    std::size_t total = 0;
    for (const auto& block : message.content) {
        total += std::visit(
            [](const auto& b) -> std::size_t {
                using T = std::decay_t<decltype(b)>;
                if constexpr (std::is_same_v<T, api::TextBlock>) {
                    return EstimateTextTokensForPreflight(b.text);
                } else if constexpr (std::is_same_v<T, api::ImageBlock>) {
                    // 图片按像素折 token(宽×高/750,anthropic 口径、各家
                    // 居中):块上宽高优先,缺了从 base64 读头,真读不出才
                    // 退字节口径——公共尺在 EstimateImageTokensForPreflight
                    // (工具结果图片回喂单),与工具图同一条。
                    return EstimateImageTokensForPreflight(b.width, b.height, b.data);
                } else if constexpr (std::is_same_v<T, api::ToolUseBlock>) {
                    return EstimateTextTokensForPreflight(b.name) + EstimateTextTokensForPreflight(b.id) +
                           EstimateTextTokensForPreflight(b.input.dump());
                } else if constexpr (std::is_same_v<T, api::ToolResultBlock>) {
                    // MCP 富结果单 P0.3:富块的 base64 从不进 durable history
                    // ——content 是 TextProjection,图片/音频只剩 artifact
                    // 短句,按短文本估。工具结果图片回喂单添的后账:请求副本
                    // 上重灌过的 wire_base64 会真上 wire,token 与用户贴图
                    // ImageBlock 同走像素口径公共尺(宽×高/750,读不出宽高
                    // 退字节口径)——老字节口径把 3MB 的 3072x1918 截图记成
                    // 65 万 token,真上 wire 只值八千,整轮被误报越窗。
                    std::size_t image_tokens = 0;
                    for (const auto& rich : b.blocks) {
                        if (const auto* image = std::get_if<tools::ImageContent>(&rich);
                            image != nullptr) {
                            image_tokens += EstimateImageTokensForPreflight(image->width, image->height,
                                                                           image->wire_base64);
                        }
                    }
                    return EstimateTextTokensForPreflight(b.tool_use_id) +
                           EstimateTextTokensForPreflight(b.content) + image_tokens;
                } else if constexpr (std::is_same_v<T, api::ThinkingBlock>) {
                    return EstimateTextTokensForPreflight(b.text) + EstimateTextTokensForPreflight(b.signature) +
                           (b.responses_item.is_null() ? 0 : EstimateTextTokensForPreflight(b.responses_item.dump()));
                } else if constexpr (std::is_same_v<T, api::RedactedThinkingBlock>) {
                    // 加密思考块(轨迹 v3 差距清单 §8.2 第 6 条):不透明载荷
                    // anthropic wire 原样回传,真占输入 token,按字节口径估。
                    return EstimateTextTokensForPreflight(b.data);
                } else {
                    return 0;
                }
            },
            block);
    }
    return ApplyTokenCalibration(total, calibration);
}

std::size_t EstimateRequestInputTokensForPreflight(const api::Request& request, double calibration = 1.0) {
    std::size_t total = EstimateTextTokensForPreflight(request.system);
    for (const auto& message : request.messages) total += EstimateMessageTokensForPreflight(message);
    for (const auto& tool : request.tools) {
        total += EstimateTextTokensForPreflight(tool.name) + EstimateTextTokensForPreflight(tool.description) +
                 EstimateTextTokensForPreflight(tool.input_schema.dump());
    }
    return ApplyTokenCalibration(total, calibration);
}

std::size_t EstimateHistoryTokensForPreflight(const std::vector<api::Message>& messages,
                                              double calibration = 1.0) {
    std::size_t total = 0;
    for (const auto& message : messages) total += EstimateMessageTokensForPreflight(message);
    return ApplyTokenCalibration(total, calibration);
}

bool ExceedsContextWindow(std::size_t input_tokens, std::size_t output_tokens, std::size_t window_tokens) {
    return input_tokens >= window_tokens || output_tokens >= window_tokens - input_tokens ||
           kContextPreflightHeadroomTokens >= window_tokens - input_tokens - output_tokens;
}

std::size_t SaturatingAddSize(std::size_t a, std::size_t b) {
    return a > std::numeric_limits<std::size_t>::max() - b
               ? std::numeric_limits<std::size_t>::max()
               : a + b;
}

std::size_t SaturatingMulSize(std::size_t a, std::size_t b) {
    return (b != 0 && a > std::numeric_limits<std::size_t>::max() / b)
               ? std::numeric_limits<std::size_t>::max()
               : a * b;
}

struct UserImageBudgetStripResult {
    api::Request request_without_user_images;
    std::size_t user_image_count = 0;
    std::size_t user_image_tokens = 0;
};

UserImageBudgetStripResult StripUserImagesForAdapterBudget(const api::Request& request) {
    UserImageBudgetStripResult result;
    result.request_without_user_images = request;
    for (auto& message : result.request_without_user_images.messages) {
        std::vector<api::ContentBlock> kept;
        kept.reserve(message.content.size());
        bool stripped_any = false;
        for (auto& block : message.content) {
            if (const auto* image = std::get_if<api::ImageBlock>(&block)) {
                stripped_any = true;
                ++result.user_image_count;
                result.user_image_tokens = SaturatingAddSize(
                    result.user_image_tokens,
                    EstimateImageTokensForPreflight(image->width, image->height, image->data));
                continue;
            }
            kept.push_back(std::move(block));
        }
        if (stripped_any) {
            if (kept.empty()) {
                kept.push_back(api::TextBlock{"[image]"});
            }
            message.content = std::move(kept);
        }
    }
    return result;
}

struct AdapterMeasuredInput {
    api::ModelInputSnapshot snapshot;
    api::UnestimatedDiagnosis unestimated;
    std::size_t text_utf8_bytes = 0;
    std::size_t text_tokens = 0;
    std::size_t user_image_count = 0;
    std::size_t user_image_tokens = 0;

    std::size_t total_tokens() const {
        return SaturatingAddSize(text_tokens, user_image_tokens);
    }

    std::size_t total_effective_bytes() const {
        return SaturatingAddSize(text_utf8_bytes, SaturatingMulSize(user_image_tokens, 4));
    }
};

std::expected<std::optional<AdapterMeasuredInput>, std::string> MeasureAdapterModelInput(
    api::Backend& backend, const api::Request& request) {
    auto raw_snapshot = backend.PrepareModelInput(request);
    if (!raw_snapshot) {
        return std::unexpected(raw_snapshot.error());
    }
    if (!*raw_snapshot) {
        return std::optional<AdapterMeasuredInput>{std::nullopt};
    }

    AdapterMeasuredInput out;
    out.snapshot = std::move(**raw_snapshot);

    bool has_user_image = false;
    for (const auto& message : request.messages) {
        for (const auto& block : message.content) {
            if (std::holds_alternative<api::ImageBlock>(block)) {
                has_user_image = true;
                break;
            }
        }
        if (has_user_image) break;
    }

    std::optional<api::ModelInputSnapshot> stripped_snapshot;
    const nlohmann::json* text_input_for_gate = &out.snapshot.input;
    if (has_user_image) {
        const UserImageBudgetStripResult stripped = StripUserImagesForAdapterBudget(request);
        out.user_image_count = stripped.user_image_count;
        out.user_image_tokens = stripped.user_image_tokens;
        auto prepared_stripped = backend.PrepareModelInput(stripped.request_without_user_images);
        if (!prepared_stripped) {
            return std::unexpected(prepared_stripped.error());
        }
        if (!*prepared_stripped) {
            return std::unexpected("tool_batch.adapter_snapshot_unavailable");
        }
        stripped_snapshot = std::move(**prepared_stripped);
        text_input_for_gate = &stripped_snapshot->input;
    }

    out.unestimated = api::DiagnoseUnestimatedInput(*text_input_for_gate);
    if (!out.unestimated.refused()) {
        const auto estimate = hooks::middleware::ComputeUtf8BytesDiv4Estimate(*text_input_for_gate);
        out.text_utf8_bytes = estimate.at("inputUtf8Bytes").get<std::size_t>();
        out.text_tokens = estimate.at("estimatedInputTokens").get<std::size_t>();
    }
    return std::optional<AdapterMeasuredInput>{std::move(out)};
}
}  // namespace

// ---------------------------------------------------------------------------
// 工具执行链拆分(只读工具并行与写入串行单 P1)--------------------------------
// RunOneTool 的内部抽成四只可复用阶段,原同步入口依序调同一套阶段——权限
// 链只有这一条,没有第二扇门:
//   阶段一 PrepareToolCall       主线程:解析目标与全部门禁(registry/暴露
//                                 过滤/turn 闸/Plan 闸/作用域闸/proxy schema/
//                                 PreToolUse 及改参复检/审批),产出"获准派
//                                 发的逐调用材料"或已收口的终态结果。
//   阶段二 MarkExecutionStarted  主线程:确认允许派发,持久发射
//                                 execution_started(先于真实执行),副作用闸
//                                 (started 落不住的副作用档在此拦执行)。
//   阶段三 ExecuteApprovedTool   worker:只执行获准工具,不碰 session/
//                                 history/终端 UI。本批仍是同步直调;P2 的
//                                 连续读段调度在这只口子上接管。
//   阶段四 CompleteToolCall      主线程:接完成信封——UTF-8 清洗、finished
//                                 栅栏(原始结果先落账)、结果捕获、Post
//                                 Hook、显示事件、结果回填。
// 逐调用材料(调用 ID、最终参数、审批表态、trace 上下文、artifact 目录、
// 取消源)全装在 ToolCallFrame:两枚并发调用各持一枚,不借任何跨调用共
// 享槽传递(P2 的前置边界,本批先立结构,行为一字不差)。
//
// 历史:M9 起 pre_tool/post_tool 钩子与确认问话在这条链上;PTC(P1)起
// RunOneTool 从匿名命名空间转正导出——programmatic_tool_calling 脚本里的
// 每一枚 stub 调用都要走这条完整链(schema 校验在钩子改写复检里、
// PreToolUse/权限/执行/PostToolUse/编码信任边界一个不少),不许另开一条
// 绕过 hooks 的暗门。JSON 与 PTC 两个后端共用同一份执行代码。
// ---------------------------------------------------------------------------
namespace {

// 单枚调用的逐调用账。引用成员由调用方(RunOneTool 的实参)保证活过整次
// 调用;阶段函数只经由这只结构取材料,不从彼此的闭包里偷渡。
struct ToolCallFrame {
    tools::ToolRegistry& registry;
    const api::ToolUseBlock& call;
    const TurnWiring& wiring;
    const std::function<bool(const tools::Tool&)>& tool_filter;
    const std::string& filter_denial;
    const ToolTraceContext* trace;
    const std::atomic<bool>* cancel;
    const tools::ProxyCallContext* proxy;
    const std::function<bool(const tools::Tool&)>& turn_gate;
    const std::string& turn_gate_denial;

    // 逐枚追踪的调用内账:started 时点与已越过 started 的载荷(finished
    // 复用,保住"执行前证据"那一半)。
    std::chrono::steady_clock::time_point started_at{};
    ToolTraceEvent fired_started;
    std::optional<ToolTraceEvent> fired_finished;
    bool crossed_start = false;

    // 阶段一解析出的目标与注册元数据(本批内稳定;P2 的热卸载/切场所有
    // 权账另立,本批不动)。
    tools::Tool* tool = nullptr;
    ToolSourceKind source_kind = ToolSourceKind::Builtin;
    std::string source_instance;
    EffectClass effect_class = EffectClass::InProcessUnknown;
    // 最终参数(PreToolUse 改写并过 schema 复检后的 effective input)。
    nlohmann::json effective_input;
    // Resolve invocation identity on the main thread after durable started,
    // then send this owned snapshot to the worker. The final dispatch gate is
    // the explicit exception: it runs on that actual executing thread.
    tools::ToolInvocationIdentity invocation;
};

// 每条收尾路共用的分发口:先清洗,再 on_tool_done,清洗版随返回值交给
// 调用方(进 history / 下一轮请求)。日志只记字段名、长度、坏字节位置
// 与前后几个十六进制字节,不倒正文。
tools::Tool::Result DispatchDone(const ToolCallFrame& frame, tools::Tool::Result result) {
    if (!platform::IsValidUtf8(result.content)) {
        platform::LogSink::Instance().Warn(
            "loop", platform::DescribeUtf8Issue("tool_result:" + frame.call.name, result.content));
        // 富结果单:payload 的全部文本字段(含 structured JSON)一起洗,
        // content 投影随之重算——不洗块里的坏串,块进 history 后 dump()
        // 照样 316。
        result.SanitizeInPlace();
    }
    if (frame.wiring.events != nullptr) {
        frame.wiring.events->OnToolDone(frame.call.id, frame.call.name, result,
                                        frame.wiring.subordinate_stream);
    }
    return result;
}

// 工具状态机相位通报(没设回调 = 没配 hooks,行为与从前逐字节一致)。
void NotifyPhase(const ToolCallFrame& frame, runtime::ToolPhase p) {
    if (frame.wiring.on_tool_phase) {
        frame.wiring.on_tool_phase(frame.call.id, frame.call.name, p);
    }
}

// ---- 逐枚追踪:栅栏发射器(trace 缺席 = 没装配,全部空操作) -------------
// 领域事件只从这一个口出(单子"一份事件,两路消费"):Runtime 投影、持久
// 账、录制件、Hook 关联各取所需,执行链阶段不再多路手写。
void EmitTrace(ToolCallFrame& frame, ToolTraceEvent event) {
    if (frame.trace == nullptr) {
        return;
    }
    // 身份三件从 trace 上下文带(execution_id 宿主发号,batch/序号/
    // parent 由调用方钉);事件自己只管相位与载荷。
    event.execution_id = frame.trace->execution_id;
    event.item_id = frame.trace->execution_id;  // Runtime item id 同源(单子:不自造第二只计数器)
    event.tool_use_id = frame.call.id;
    event.tool_name = frame.call.name;
    event.batch_id = frame.trace->batch_id;
    event.sequence_in_batch = frame.trace->sequence_in_batch;
    event.turn_id = frame.trace->turn_id;
    event.thread_id = frame.trace->thread_id;
    event.provider_request_id = frame.trace->provider_request_id;
    event.parent_execution_id = frame.trace->parent_execution_id;
    event.retry_of = frame.trace->retry_of;
    event.blocked_by = frame.trace->blocked_by;
    // compensates 只补空:finish 侧问过装配层(undo 工具 execute 后报的
    // 动态关系)就不再被这里的静态空值抹掉。
    if (event.compensates.empty()) {
        event.compensates = frame.trace->compensates;
    }
    // trace 与其余台账须同用一枚墙钟,否则跨账对时会生偏差。
    event.timestamp_ms = NowMsEpoch();
    // 动态工具 P1:经 tool_invoke 代理调用的两层事实(单子 §6.2)。事件
    // 的一等字段 tool_name 画的是真实目标(协议证据的另一半),这里补
    // 的是 transport 那一层——两层都留,不拿 tool_invoke 糊账,也不丢
    // 引用与摘要的凭据。
    if (!frame.trace->transport_tool.empty()) {
        event.details["transport_tool"] = frame.trace->transport_tool;
        event.details["resolved_tool"] = frame.call.name;
        event.details["tool_ref"] = frame.trace->tool_ref;
        event.details["schema_digest"] = frame.trace->schema_digest;
    }
    if (event.kind == ToolTraceEventKind::ExecutionStarted) {
        frame.fired_started = event;
        frame.crossed_start = true;
    }
    if (frame.wiring.on_post_action && event.kind == ToolTraceEventKind::ExecutionFinished) frame.fired_finished = event;
    frame.wiring.on_tool_trace(event);
}

// 结果引用:小结果内联(过 kInlineResultCap),大结果标 Unavailable
// (artifact 卸载是装配层/artifact store 的活,执行链不重复落一份;恢复
// 侧拿不到正文就如实标,不冒充可恢复)。
ToolResultRef MakeResultRef(const std::string& content) {
    ToolResultRef ref;
    ref.sha256 = hooks::Sha256Hex(content);
    ref.bytes = content.size();
    if (content.size() <= kInlineResultCap) {
        ref.kind = ToolResultRef::Kind::Inline;
        ref.content = content;
    } else {
        ref.kind = ToolResultRef::Kind::Unavailable;
    }
    ref.preview = BuildTracePreview(content, 160, 160);
    return ref;
}

// 终态栅栏:拿到原始结果(UTF-8 规范化之后、PostToolUse 之前——原样
// outcome 先落账,免得 Hook 崩溃抹掉工具已完成的事实)。
void FinishTrace(ToolCallFrame& frame, const tools::Tool::Result& result) {
    if (frame.trace == nullptr) {
        return;
    }
    ToolTraceEvent event;
    event.kind = ToolTraceEventKind::ExecutionFinished;
    // outcome:工具自报的稳定字符串优先;没报的按失败形态投影
    //(succeeded 只在工具明确自报时才算,不拿 is_error=false 冒充)。
    if (!result.outcome.empty()) {
        if (!ParseToolOutcome(result.outcome, event.outcome)) {
            event.outcome = result.is_error ? ToolOutcome::ToolError : ToolOutcome::Succeeded;
        }
    } else {
        event.outcome = result.is_error ? ToolOutcome::ToolError : ToolOutcome::Succeeded;
    }
    event.error_code = result.error_code;
    event.fallback_message =
        result.content.size() <= 200
            ? result.content
            : result.content.substr(0, platform::Utf8PrefixBoundary(result.content, 200));
    event.details = result.details;
    // MCP 内层账(逐枚追踪单"MCP 外层 execution 要挂内层"):jsonrpc id
    // 与 transport generation 从 details 提升成一等字段,迟到响应事件
    // 凭这对关联原 execution,不投给新调用。
    if (result.details.contains("jsonrpc_request_id") && result.details["jsonrpc_request_id"].is_number_integer()) {
        event.jsonrpc_request_id = result.details["jsonrpc_request_id"].get<std::int64_t>();
    }
    event.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - frame.started_at)
                            .count();
    event.result_ref = MakeResultRef(result.content);
    event.source_kind = frame.source_kind;
    event.source_instance = frame.source_instance;
    // 本地文件条件式撤销(单子第四期):write/edit 带回的 undo token
    // 随 finished 栅栏落账;恢复侧凭它(加上当前文件内容的复检)给
    // "可撤销"建议,宿主不自动执行。
    if (!result.undo_path.empty()) {
        event.undo.path = result.undo_path;
        event.undo.preimage_sha256 = result.undo_preimage_sha256;
        event.undo.postimage_sha256 = result.undo_postimage_sha256;
        event.undo.created_new_file = result.undo_created_new_file;
        event.undo.preimage = result.undo_preimage;
    }
    if (frame.crossed_start) {
        event.effect_class = frame.fired_started.effect_class;
        event.effective_input_sha256 = frame.fired_started.effective_input_sha256;
    } else {
        event.effect_class = frame.effect_class;
    }
    // 补偿关系边(单子第四期):静态(context.compensates)优先;没有时
    // 问装配层(undo/补偿工具 execute 后才报得出自己补偿谁)。只补空不
    // 覆盖——原调用与已钉的边不动。
    if (event.compensates.empty() && frame.wiring.on_tool_compensates && frame.trace != nullptr) {
        event.compensates = frame.wiring.on_tool_compensates(frame.trace->execution_id, frame.call.name);
    }
    EmitTrace(frame, std::move(event));
}

// 阶段一的产物:allowed=false 时 done 已在阶段一内走完终态栅栏(finish)
// 与显示收口(dispatch_done),调用方原样返回,不补第二份终态。
struct ToolCallGate {
    bool allowed = false;
    tools::Tool::Result done;
};

// 阶段一(主线程):门禁与审批。终态路径(拒绝/拦下/确认不通过)与从前
// 逐字节同序——finish 先于 dispatch_done、钩子附注追加在 finish 之后。
ToolCallGate PrepareToolCall(ToolCallFrame& frame) {
    const api::ToolUseBlock& call = frame.call;
    const TurnWiring& wiring = frame.wiring;
    tools::ToolRegistry& registry = frame.registry;

    tools::Tool* tool = registry.Find(call.name);
    frame.tool = tool;
    // 来源/副作用档从注册元数据拿(逐枚追踪单:不靠 RTTI 猜);没带元数据
    // 的注册按 builtin 记,副作用档取工具自己的保守声明。tools 与 agent
    // 两侧 AR-08 起共用同一枚枚举(tool_semantics.hpp),这里按值直接
    // 递,不再逐项同义转换。
    const tools::ToolRegistration* registration = registry.RegistrationOf(call.name);
    ToolSourceKind source_kind = ToolSourceKind::Builtin;
    std::string source_instance;
    EffectClass effect_class = EffectClass::InProcessUnknown;
    if (registration != nullptr) {
        source_kind = registration->source_kind;
        source_instance = registration->source_instance;
        effect_class = registration->effect_class;
    } else if (tool != nullptr) {
        effect_class = tool->effect_class();
    }
    frame.source_kind = source_kind;
    frame.source_instance = source_instance;
    frame.effect_class = effect_class;

    // ---- 入参兜底(开源模型坏 JSON 单):assembler 判了坏 JSON/长度截断,
    // 或批次收口时 schema 浅检不过——不执行,病因原文合成 is_error 结果回
    // 喂模型(配对照旧,终态照落)。排在未知工具之前:tool_invoke 坏了参
    // 解不开引用,也得让模型看见真病因。
    if (!call.input_error.empty()) {
        NotifyPhase(frame, runtime::ToolPhase::Blocked);
        tools::Tool::Result rejected{call.input_error, true};
        rejected.outcome = ToString(ToolOutcome::SchemaRejected);
        rejected.error_code = call.input_error_code.empty() ? std::string(api::kErrToolInputInvalidJson)
                                                            : call.input_error_code;
        rejected.details["gate"] = "tool_input";
        FinishTrace(frame, rejected);
        return {false, DispatchDone(frame, std::move(rejected))};
    }

    if (tool == nullptr) {
        tools::Tool::Result unknown{"未知工具: " + call.name, true};
        unknown.outcome = ToString(ToolOutcome::UnknownTool);
        unknown.error_code = kErrRegistryUnknownTool;
        FinishTrace(frame, unknown);
        return {false, DispatchDone(frame, std::move(unknown))};
    }

    // tool_search(延迟挂载):注册表里查得到,但过滤谓词不放行——延迟工具
    // 还没挂载,或者这个角色用不上它(Explore 只读那类)。不当"未知工具"
    // 糊弄,给一条指路的友好错误:默认说"尚未挂载,先 tool_search";调用
    // 方另给了 filter_denial(角色限制)就照说——限制来自哪里,得看得见。
    // denial 支持 "稳定码|人话" 两截(动态工具 P1 起,proxy 模式用它报
    // tool_not_allowed 一类稳定码;老文案没有 '|' 走老口径,一字不差)。
    if (frame.tool_filter && !frame.tool_filter(*tool)) {
        std::string code = kErrRegistryNotMounted;
        std::string reason = frame.filter_denial;
        const std::size_t code_split = frame.filter_denial.find('|');
        if (code_split != std::string::npos && !frame.filter_denial.substr(0, code_split).empty()) {
            code = frame.filter_denial.substr(0, code_split);
            reason = frame.filter_denial.substr(code_split + 1);
        }
        const std::string denial =
            reason.empty()
                ? "工具 " + call.name + " 存在但尚未挂载:请先用 tool_search 检索挂载,再调用。"
                : "工具 " + call.name + ": " + reason;
        tools::Tool::Result unavailable{denial, true};
        unavailable.outcome = ToString(ToolOutcome::Unavailable);
        unavailable.error_code = code;
        FinishTrace(frame, unavailable);
        return {false, DispatchDone(frame, std::move(unavailable))};
    }

    // ---- 条件工具的 turn 级执行闸(动态工具 P2·§8.2):定义常驻 tools
    // 数组,不随轮次进出(tools hash 恒定);"这一轮可不可用"在此调用当口
    // 现判真实生命周期(goal iteration 活着?loop tick 在拍上?)。直名
    // 调用与经 tool_invoke 解引用来的调用同一道闸——工具不在暴露面之外
    // 不等于调用它会被放过。拒绝 = turn.tool_not_active 稳定码、终态
    // TurnGateDenied(单子 §十:等相应轮次或换路径,不得重试同一调用),
    // 不冒充"没挂载"、不冒充"用户拒绝"。空谓词 = 没有 turn 级条件工具
    //(子代理/单测/workflow/PTC/旧装配),行为与从前一字不差。
    if (frame.turn_gate && !frame.turn_gate(*tool)) {
        NotifyPhase(frame, runtime::ToolPhase::Blocked);
        std::string code = kErrTurnToolNotActive;
        std::string reason = frame.turn_gate_denial;
        const std::size_t gate_split = frame.turn_gate_denial.find('|');
        if (gate_split != std::string::npos && !frame.turn_gate_denial.substr(0, gate_split).empty()) {
            code = frame.turn_gate_denial.substr(0, gate_split);
            reason = frame.turn_gate_denial.substr(gate_split + 1);
        }
        if (reason.empty()) {
            reason = "工具 " + call.name + " 的定义常驻,但只在对应的执行轮次里可用;当前轮不是。";
        }
        tools::Tool::Result inactive{reason, true};
        inactive.outcome = ToString(ToolOutcome::TurnGateDenied);
        inactive.error_code = code;
        FinishTrace(frame, inactive);
        return {false, DispatchDone(frame, std::move(inactive))};
    }

    // ---- Plan 模式(只读研究硬闸单):ModePolicy 在 PreToolUse Hook 之前。
    // 拒绝时 Hook 不跑、确认不问、工具不执行——Plan 拒绝压过 Hook 与
    // Yolo(单子:先过 Plan capability gate,再过 Hook/schema,再过
    // permission)。终态 ModeDenied,错误码 mode.denied*(装配层给的稳定
    // 细码),不冒充"没挂载"也不冒充"用户拒绝"。
    if (wiring.on_mode_policy) {
        const std::string mode_denial = wiring.on_mode_policy(call.name, call.input);
        if (!mode_denial.empty()) {
            NotifyPhase(frame, runtime::ToolPhase::Blocked);
            // 回调交回的是"细码|人话"两截(细码给账,人话给模型与用户);
            // 只有一截就整段当人话,码退回通用 mode.denied。
            const std::size_t split = mode_denial.find('|');
            std::string code = runtime::kErrModeDenied;
            std::string reason = mode_denial;
            if (split != std::string::npos && !mode_denial.substr(0, split).empty()) {
                code = mode_denial.substr(0, split);
                reason = mode_denial.substr(split + 1);
            }
            tools::Tool::Result denied{reason, true};
            denied.outcome = ToString(ToolOutcome::ModeDenied);
            denied.error_code = code;
            denied.details = nlohmann::json{{"mode", "plan"}};
            FinishTrace(frame, denied);
            return {false, DispatchDone(frame, std::move(denied))};
        }
    }

    // ---- 写前作用域闸(AGENTS.md 作用域单 P0/P1):ModePolicy 之后、
    // PreToolUse Hook 与用户确认之前——比打开写句柄、建目录、写临时文件
    // 都早(单子 §7.3 的次序硬规)。返回非空 = 拦截文案,按前缀分两档:
    //   握手([instructions_required]):该目标的 instruction chain 本 Agent
    //     尚未确认,规则全文已随文案注入,tool_result 落进 history,下一份
    //     请求模型读后原样重试即放行。第一次拦住是协议握手,不是错误,
    //     终态 ScopeGatePending + 稳定码 scope.instructions_required——
    //     不冒充"用户拒绝"、不冒充工具失败。
    //   fail closed([instructions_over_budget],P1):链整份装不进预算,
    //     拒收明说——终态 ScopeGateOverBudget + scope.instructions_over_
    //     budget,重试不放行,须拆规则或调大预算。
    // 不设回调 = 没装闸(单测/旧装配),行为与从前一字不差。
    if (wiring.on_scope_gate) {
        const std::optional<std::string> scope_denial = wiring.on_scope_gate(call.name, call.input);
        if (scope_denial.has_value() && !scope_denial->empty()) {
            NotifyPhase(frame, runtime::ToolPhase::Blocked);
            tools::Tool::Result gated{*scope_denial, true};
            const bool over_budget =
                scope_denial->rfind(tools::kScopeGateOverBudgetPrefix, 0) == 0;
            gated.outcome = ToString(over_budget ? ToolOutcome::ScopeGateOverBudget
                                                 : ToolOutcome::ScopeGatePending);
            gated.error_code =
                over_budget ? kErrScopeInstructionsOverBudget : kErrScopeInstructionsRequired;
            gated.details = nlohmann::json{
                {"gate", over_budget ? "instructions_over_budget" : "instructions_required"}};
            FinishTrace(frame, gated);
            return {false, DispatchDone(frame, std::move(gated))};
        }
    }

    // ---- 动态工具 P1(proxy 调用的参数先验,单子 §5.5):tool_invoke 的
    // 顶层 schema 只声明 arguments 是个宽对象,细校验在这里做——拿目标工
    // 具当下那份真 schema 验一遍。不过 = invalid_target_arguments 稳定拒绝,
    // 不执行目标;模型该按发现结果里的 schema 修参数。普通调用不走这段
    //(工具自验的老合同不动),PreToolUse 改写后的复检也照旧在下面。
    if (frame.proxy != nullptr) {
        if (const auto schema_error = tools::ValidateInputAgainstSchema(call.input, tool->input_schema());
            schema_error.has_value()) {
            NotifyPhase(frame, runtime::ToolPhase::Blocked);
            tools::Tool::Result rejected{"tool_invoke 的 arguments 未通过目标工具的真实 schema,已拒绝执行: " +
                                             *schema_error + "\n请按 tool_search 结果里的 input_schema 修正参数后重试。",
                                         true};
            rejected.outcome = ToString(ToolOutcome::SchemaRejected);
            rejected.error_code = tools::kErrToolRefInvalidArguments;
            rejected.details["transport_tool"] = frame.proxy->transport_name;
            rejected.details["resolved_tool"] = call.name;
            rejected.details["tool_ref"] = frame.proxy->tool_ref;
            FinishTrace(frame, rejected);
            return {false, DispatchDone(frame, std::move(rejected))};
        }
    }

    // ---- PreToolUse:在 UI 标记"真执行"之前、权限确认之前。deny -> 拦;
    // ask -> 即使确认档放行也要问用户;allow -> 跳过用户确认(deny 规则
    // 与权限策略仍在确认回调里,钩子越不了权);updatedInput 只与 allow
    // 同返,先过一遍工具 schema,改写打回即拦。
    NotifyPhase(frame, runtime::ToolPhase::CheckingHook);
    TurnWiring::ActionPreDecision action;
    struct ActionReceipt {
        TurnWiring::ActionPreDecision& action;
        ToolCallFrame& frame;
        bool settled = false;
        ~ActionReceipt() {
            if (!settled && action.settle) try { action.settle(false, "Action was not admitted", frame.effective_input); } catch (...) {}
        }
        void Adopt() {
            if (action.settle) action.settle(true, {}, frame.effective_input);
            settled = true;
        }
    } action_receipt{action, frame};
    nlohmann::json hook_input = call.input;
    if (wiring.on_pre_action) {
        action = wiring.on_pre_action(call.id, call.name, call.input);
        if (action.hook.decision == runtime::ToolHookDecision::Decision::Deny) {
            NotifyPhase(frame, runtime::ToolPhase::Blocked);
            tools::Tool::Result denied{action.hook.reason, true};
            denied.outcome = ToString(ToolOutcome::HookDenied);
            denied.error_code = action.error_code.empty() ? "sdk.action.denied" : action.error_code;
            FinishTrace(frame, denied);
            return {false, DispatchDone(frame, std::move(denied))};
        }
        if (action.hook.updated_input) hook_input = *action.hook.updated_input;
    }
    runtime::ToolHookDecision pre;
    if (wiring.on_pre_tool_use_hook) {
        pre = wiring.on_pre_tool_use_hook(call.id, call.name, hook_input);
    } else if (wiring.on_pre_tool_hook) {
        // 旧回调兼容:非空 = deny。
        const std::optional<std::string> legacy_blocked = wiring.on_pre_tool_hook(call.id, call.name, hook_input);
        if (legacy_blocked.has_value()) {
            pre.decision = runtime::ToolHookDecision::Decision::Deny;
            pre.reason = *legacy_blocked;
        }
    }

    if (pre.decision == runtime::ToolHookDecision::Decision::Deny) {
        NotifyPhase(frame, runtime::ToolPhase::Blocked);  // 停在 blocked,不冒充"运行过又失败"
        tools::Tool::Result denied{pre.reason.empty() ? std::string("被 PreToolUse 钩子拦截") : pre.reason, true};
        denied.outcome = ToString(ToolOutcome::HookDenied);
        denied.error_code = kErrHookPreDenied;
        FinishTrace(frame, denied);
        for (const auto& ctx : pre.additional_context) {
            denied.AppendText("\n[钩子附注] " + ctx);
        }
        return {false, DispatchDone(frame, std::move(denied))};
    }

    const bool action_force_ask = wiring.on_pre_action &&
        (action.hook.decision == runtime::ToolHookDecision::Decision::Ask || pre.decision == runtime::ToolHookDecision::Decision::Ask);
    if (action_force_ask) pre.decision = runtime::ToolHookDecision::Decision::Ask;

    frame.effective_input = hook_input;
    if (pre.updated_input.has_value()) {
        const auto schema_error = tools::ValidateInputAgainstSchema(*pre.updated_input, tool->input_schema());
        if (schema_error.has_value()) {
            // 钩子明确想改参,改出来的形状这工具不认——按拦截处理,不悄悄
            // 拿原参数跑出去(那是绕 schema 的路)。
            NotifyPhase(frame, runtime::ToolPhase::Blocked);  // 改写打回也是拦,同样停在 blocked
            tools::Tool::Result rejected{"PreToolUse 钩子改写入参未通过工具 schema,已拦截: " + *schema_error, true};
            rejected.outcome = ToString(ToolOutcome::SchemaRejected);
            rejected.error_code = kErrHookUpdatedInputInvalid;
            FinishTrace(frame, rejected);
            for (const auto& ctx : pre.additional_context) {
                rejected.AppendText("\n[钩子附注] " + ctx);
            }
            return {false, DispatchDone(frame, std::move(rejected))};
        }
        frame.effective_input = *pre.updated_input;
    }

    // Only an actual new Action rewrite opens this new schema/policy checkpoint.
    // Older no-Action CLI input acceptance remains unchanged.
    if (wiring.on_pre_action && action.hook.updated_input) {
        const auto initial_error = tools::ValidateInputAgainstSchema(call.input, tool->input_schema());
        const auto final_error = tools::ValidateInputAgainstSchema(frame.effective_input, tool->input_schema());
        if (initial_error || final_error) {
            tools::Tool::Result rejected{"Action rewrite failed schema validation: " +
                (initial_error ? *initial_error : *final_error), true};
            rejected.outcome = ToString(ToolOutcome::SchemaRejected);
            rejected.error_code = "sdk.action.schema_rejected";
            FinishTrace(frame, rejected);
            return {false, DispatchDone(frame, std::move(rejected))};
        }
        const auto mode = wiring.on_mode_policy ? wiring.on_mode_policy(call.name, frame.effective_input) : std::string();
        const auto scope = wiring.on_scope_gate ? wiring.on_scope_gate(call.name, frame.effective_input) : std::nullopt;
        if (!mode.empty() || (scope && !scope->empty())) {
            tools::Tool::Result rejected{!mode.empty() ? mode : *scope, true};
            rejected.outcome = ToString(!mode.empty() ? ToolOutcome::ModeDenied : ToolOutcome::ScopeGatePending);
            rejected.error_code = !mode.empty() ? runtime::kErrModeDenied : kErrScopeInstructionsRequired;
            FinishTrace(frame, rejected);
            return {false, DispatchDone(frame, std::move(rejected))};
        }
    }

    if (tool->needs_confirm() || action_force_ask) {
        runtime::PermissionVerdict permission;
        if (wiring.on_permission_evaluate) {
            permission = wiring.on_permission_evaluate(call.id, call.name, tool->approval_class(),
                                                       frame.effective_input, pre);
        }
        if (permission.action == runtime::PermissionVerdict::Action::Deny) {
            NotifyPhase(frame, runtime::ToolPhase::Blocked);
            const bool command_denied = permission.reason == runtime::PermissionVerdict::Reason::CommandDenied;
            // 不询问档/策略黑名单在预裁定阶段直接拒绝时，也让装配层提供
            // 场景化文案。后台子代理借此如实说明“没有审批口、未预放行”，
            // 而不是退回通用的不询问档文案；结构化 outcome/error_code 不变。
            const std::string denial =
                wiring.on_tool_denial_text
                    ? wiring.on_tool_denial_text(call.id, call.name)
                    : (command_denied
                           ? (call.name + " 命中 deny_commands，已被权限策略直接拒绝，本次未执行。")
                           : ("当前为“不询问”档；" + call.name +
                              " 需要授权，本次未执行。请切回可询问档，或先在权限配置中明确放行。"));
            tools::Tool::Result declined{denial, true};
            declined.outcome = ToString(ToolOutcome::PermissionDeclined);
            declined.error_code = kErrPermissionNoPromptDenied;
            declined.details["gate"] = "permission";
            declined.details["reason"] = command_denied ? "deny_commands" : "no_prompt_denied";
            declined.details["mode"] = "dont_ask";
            declined.details["tool"] = call.name;
            declined.details["deny_hit"] = permission.deny_hit;
            FinishTrace(frame, declined);
            return {false, DispatchDone(frame, std::move(declined))};
        }
        if (action_force_ask) permission.action = runtime::PermissionVerdict::Action::Ask;
        if (wiring.on_pre_action && permission.action == runtime::PermissionVerdict::Action::Ask && wiring.on_permission_request) {
            const auto reply = wiring.on_permission_request(call.id, call.name, frame.effective_input);
            if (reply.decision == runtime::ToolHookDecision::Decision::Deny) {
                tools::Tool::Result denied{reply.reason, true};
                denied.outcome = ToString(ToolOutcome::PermissionDeclined); denied.error_code = kErrPermissionDeclined;
                FinishTrace(frame, denied);
                return {false, DispatchDone(frame, std::move(denied))};
            }
            if (reply.decision == runtime::ToolHookDecision::Decision::Ask) permission.action = runtime::PermissionVerdict::Action::Ask;
            else if (reply.decision == runtime::ToolHookDecision::Decision::Allow && !action_force_ask)
                permission.action = runtime::PermissionVerdict::Action::Allow;
        }
        if (permission.action == runtime::PermissionVerdict::Action::Allow) {
            // 显式预授权或档位自动放行，绝不进入 PermissionRequest/前端确认。
        } else {
        NotifyPhase(frame, runtime::ToolPhase::WaitingPermission);
        // P2(显示系统剥离单):异步审批通道优先——发 runtime::ApprovalRequest 拿
        // future,原地 Wait。终端前端的 future 实现是"当场问完再给结果"
        // (Wait 立即返回,与今日同步 on_tool_confirm 一字不差);远端前端
        // 的实现悬起 request_id,这里阻塞等,事件泵/连接线程不跟堵。
        // async 缺位回落到旧同步回调(子代理转发、单测、后台"没人可问"
        // 的短路都还在旧路上,不许变慢、不许多线程化)。
        bool allowed = true;
        if (wiring.on_tool_confirm_scoped || wiring.on_tool_confirm_async) {
            runtime::ApprovalLease lease;
            std::shared_ptr<runtime::ScopedApprovalFuture> scoped;
            if (wiring.on_tool_confirm_scoped) {
                try {
                    lease = wiring.on_tool_confirm_scoped(
                        runtime::ApprovalRequest{call.id, call.name, frame.effective_input, std::string()});
                    if (lease) scoped = lease.Future();
                } catch (...) {
                    // Host admission/publishing failure is a normal refusal.
                    // Any already-created lease has retired its own ticket.
                }
            }
            const std::shared_ptr<runtime::InteractionFuture> future =
                wiring.on_tool_confirm_scoped ? scoped : wiring.on_tool_confirm_async(
                    runtime::ApprovalRequest{call.id, call.name, frame.effective_input, std::string()});
            std::optional<runtime::ApprovalResponse> response;
            if (scoped) {
                try { response = scoped->WaitApproval(frame.cancel); }
                catch (...) { /* An explicit capability failure refuses this call. */ }
            } else if (future) response = future->WaitApproval();
            lease.Retire(); // A ticket ends here; child grants belong to the child scope.
            if (frame.cancel != nullptr && frame.cancel->load(std::memory_order_acquire)) {
                tools::Tool::Result cancelled{"本次调用已取消，该工具未执行。", true};
                cancelled.outcome = ToString(ToolOutcome::CancelledBeforeStart);
                cancelled.error_code = "runtime.tool.cancelled_before_start";
                FinishTrace(frame, cancelled);
                return {false, DispatchDone(frame, std::move(cancelled))};
            }
            if (!response.has_value()) {
                // 悬空收口(cancel):等价拒绝,拒绝文案照"没人可答"写,
                // 不冒充用户拒绝。
                const std::string denial =
                    wiring.on_tool_denial_text ? wiring.on_tool_denial_text(call.id, call.name)
                                               : std::string("审批请求悬空收口,未执行该工具");
                tools::Tool::Result cancelled{denial, true};
                cancelled.outcome = ToString(ToolOutcome::PermissionDeclined);
                cancelled.error_code = kErrPermissionDeclined;
                FinishTrace(frame, cancelled);
                return {false, DispatchDone(frame, std::move(cancelled))};
            }
            switch (response->decision) {
                case runtime::InteractionDecision::Accept:
                case runtime::InteractionDecision::AcceptForSession:
                    allowed = true;
                    break;
                case runtime::InteractionDecision::Decline:
                case runtime::InteractionDecision::Cancel:
                    allowed = false;
                    break;
            }
        } else {
            allowed =
                wiring.on_tool_confirm ? wiring.on_tool_confirm(call.id, call.name, frame.effective_input) : true;
        }
        if (!allowed) {
            // 拒绝文案可由回调层给(后台子代理的拒绝是"无法弹确认、未预放
            // 行",不是用户拒绝——缺省文案会把子代理的最终报告带偏成"均被
            // 用户拒绝")。
            const std::string denial = wiring.on_tool_denial_text
                                           ? wiring.on_tool_denial_text(call.id, call.name)
                                           : std::string("用户拒绝执行该工具");
            tools::Tool::Result declined{denial, true};
            declined.outcome = ToString(ToolOutcome::PermissionDeclined);
            declined.error_code = kErrPermissionDeclined;
            FinishTrace(frame, declined);
            return {false, DispatchDone(frame, std::move(declined))};
        }
        }
    }

    action_receipt.Adopt();
    return {true, tools::Tool::Result{}};
}

// 阶段二(主线程):确认允许派发,持久记录 execution_started(逐枚追踪单:
// durable started 在 Tool::execute 前发射,副作用边界之前;落不落得住由
// sink 决定——持久 sink append+flush,装配层对副作用工具会把"写不成就拦
// 执行"的闸装在 sink 里),随后副作用闸问话。返回 nullopt = 可派发;有值
// = 被 trace 闸拦下,已走显示收口(hub 侧已补终态栅栏,这里不发第二枚)。
std::optional<tools::Tool::Result> MarkExecutionStarted(ToolCallFrame& frame) {
    if (frame.wiring.action_receipt_failure_reason) {
        const auto error = frame.wiring.action_receipt_failure_reason();
        if (!error.empty()) {
            tools::Tool::Result failed{error, true}; failed.error_code = "sdk.action.trajectory_failed";
            failed.execution_control = tools::ExecutionControl::StopIndeterminate;
            FinishTrace(frame, failed); return DispatchDone(frame, std::move(failed));
        }
    }
    // The new locally cancellable approval capability owns this checkpoint.
    // Legacy direct RunOneTool calls still pass the flag to the tool, as before.
    if ((frame.wiring.on_tool_confirm_scoped || frame.wiring.on_pre_action) && frame.cancel != nullptr &&
        frame.cancel->load(std::memory_order_acquire)) {
        tools::Tool::Result cancelled{"本次调用已取消，该工具未执行。", true};
        cancelled.outcome = ToString(ToolOutcome::CancelledBeforeStart);
        cancelled.error_code = "runtime.tool.cancelled_before_start";
        FinishTrace(frame, cancelled);
        return DispatchDone(frame, std::move(cancelled));
    }
    NotifyPhase(frame, runtime::ToolPhase::Running);
    // The phase callback can cancel this very call. Recheck after it, directly
    // before the durable started boundary; this is still a checkpoint, not an
    // atomic cancellation guarantee against another thread's later write.
    if ((frame.wiring.on_tool_confirm_scoped || frame.wiring.on_pre_action) && frame.cancel != nullptr &&
        frame.cancel->load(std::memory_order_acquire)) {
        tools::Tool::Result cancelled{"本次调用已取消，该工具未执行。", true};
        cancelled.outcome = ToString(ToolOutcome::CancelledBeforeStart);
        cancelled.error_code = "runtime.tool.cancelled_before_start";
        FinishTrace(frame, cancelled);
        return DispatchDone(frame, std::move(cancelled));
    }
    {
        ToolTraceEvent started;
        started.kind = ToolTraceEventKind::ExecutionStarted;
        started.effective_input_sha256 = hooks::Sha256Hex(frame.effective_input.dump());
        started.effect_class = frame.effect_class;
        started.source_kind = frame.source_kind;
        started.source_instance = frame.source_instance;
        // 实际执行的入参原文(轨迹接线:tool.input.effective 需要正文,
        // 老路只吃摘要;is_object 守门——null(没改写的空入参)不落)。
        if (frame.effective_input.is_object()) {
            started.effective_arguments = frame.effective_input;
        }
        EmitTrace(frame, std::move(started));
    }
    // 副作用闸:started 落不住的副作用工具,这里拦(单子:写不成时,
    // 副作用工具不得继续执行)。拦下的以 result_store_failed 收尾——不
    // 冒充工具失败,也不冒充成功;模型与恢复账都看得出是宿主拦的。
    if (frame.trace != nullptr && frame.wiring.on_tool_trace_blocked &&
        frame.wiring.on_tool_trace_blocked(frame.trace->execution_id)) {
        tools::Tool::Result blocked_by_trace{"追踪账写盘失败,该工具未执行(副作用档默认拦截)", true};
        blocked_by_trace.outcome = ToString(ToolOutcome::ResultStoreFailed);
        blocked_by_trace.error_code = kErrSessionTraceAppendFailed;
        // finished 栅栏已在 hub 侧落过(拦截时补的 terminal 行),这里只
        // 走展示与返回,不再发第二枚。
        return DispatchDone(frame, std::move(blocked_by_trace));
    }
    if (frame.wiring.tool_invocation_identity) {
        auto identity = frame.wiring.tool_invocation_identity(frame.call.id);
        if (identity) frame.invocation = std::move(*identity);
    }
    return std::nullopt;
}

// 阶段三(worker,本批同步直调):只执行获准工具。取消旗随调用递进(子代
// 理 x 停止失效单):共享工具实例上没有"这一次"的取消源——SetCancel 灌的
// 是装配层那根(主回合 ESC),子代理的 CancelChain 合并旗到不了那里。不
// 肯合作取消的工具无视 context、行为不变;肯合作的(run_command/Lua/插
// 件)置位即收,不再等到超时。不碰 session/history/终端 UI——完成件由
// 阶段四在主线程收口。
tools::Tool::Result ExecuteApprovedTool(const ToolCallFrame& frame) {
    tools::ToolExecutionContext context{frame.cancel, frame.wiring.tool_artifact_dir};
    context.invocation = frame.invocation;
    if (frame.wiring.wall_budget != nullptr) {
        context.deadline = frame.wiring.wall_budget->deadline();  // 墙钟预算:run_command 据此封顶超时
    }
    if (frame.wiring.on_tool_dispatch_gate) {
        const auto cancelled = [&]() {
            return frame.cancel && frame.cancel->load(std::memory_order_acquire);
        };
        const auto cancellation_result = []() {
            tools::Tool::Result result{"runtime.tool.cancelled_before_start", true};
            result.outcome = ToString(ToolOutcome::CancelledBeforeStart);
            result.error_code = "runtime.tool.cancelled_before_start";
            return result;
        };
        if (cancelled()) return cancellation_result();
        std::expected<void, std::string> admission;
        bool threw = false;
        try {
            admission = frame.wiring.on_tool_dispatch_gate(
                frame.call.id, frame.call.name, frame.effective_input, context);
        } catch (...) {
            threw = true;
        }
        // A gate may observe/trigger cancellation while checking current policy.
        // Started is intent only; neither path pretends Tool::execute ran.
        if (cancelled()) return cancellation_result();
        if (threw || !admission) {
            const char* code = threw ? "tool.dispatch.gate_exception" : "tool.dispatch.denied";
            tools::Tool::Result result{code, true};
            result.outcome = ToString(ToolOutcome::PermissionDeclined);
            result.error_code = code;
            return result;
        }
    }
    return frame.tool->execute(frame.effective_input, context);
}

// 阶段四(主线程):接完成信封收口。
tools::Tool::Result CompleteToolCall(ToolCallFrame& frame, tools::Tool::Result result) {
    const api::ToolUseBlock& call = frame.call;
    const TurnWiring& wiring = frame.wiring;
    // PostToolUse(新):结果先清洗成合法 UTF-8 再给钩子;钩子的反馈追加进
    // 模型所见 tool_result,原始结果照旧进审计(副作用已发生,不能撤销,
    // 也不冒充撤销)。旧回调照旧吃它一贯拿到的结果。
    if (!platform::IsValidUtf8(result.content)) {
        result.SanitizeInPlace();
    }
    // finished 栅栏在 PostToolUse 之前:原始 outcome 与结果正文先落账,
    // Hook 崩溃抹不掉"工具已完成"的事实;钩子追加的文本只进模型所见,
    // trace 里的 result_ref 记的是追加前的原始结果(两份 digest 分得开,
    // 恢复时能判断 Hook 到底改了什么)。
    FinishTrace(frame, result);
    if (wiring.capture_tool_result) {
        api::ToolResultBlock captured{call.id, result.content, result.is_error,
                                     result.payload.content, result.payload.structured_content};
        // 不完整两种口径:旧 output_limit(超量被杀);新 details.output_truncated
        //(run_command 超量留首尾、命令照常跑完)。查键先 contains,不碰缺键。
        captured.capture_complete =
            result.outcome != "output_limit" &&
            !(result.details.is_object() && result.details.contains("output_truncated") &&
              result.details.at("output_truncated").is_boolean() &&
              result.details.at("output_truncated").get<bool>());
        if (!captured.capture_complete) captured.capture_reason = "quota";
        const auto receipt = wiring.capture_tool_result(captured);
        if (receipt.status == runtime::ToolResultsCommitReceipt::Status::Failed) {
            tools::Tool::Result failed{"Tool capture persistence failed: " + receipt.error_code, true};
            failed.outcome = ToString(ToolOutcome::ResultStoreFailed);
            failed.error_code = receipt.error_code;
            failed.execution_control = receipt.side_effect_indeterminate
                ? tools::ExecutionControl::StopIndeterminate : result.execution_control;
            return DispatchDone(frame, std::move(failed));
        }
    }
    if (wiring.on_post_action && frame.fired_finished) {
        result = wiring.on_post_action(call.id, call.name, frame.effective_input, result, frame.invocation,
                                       frame.fired_started, *frame.fired_finished);
        if (wiring.action_receipt_failure_reason) {
            const auto error = wiring.action_receipt_failure_reason();
            if (!error.empty()) { result.execution_control = tools::ExecutionControl::StopIndeterminate;
                result.error_code = "sdk.action.trajectory_failed"; result.AppendText("\n" + error);
                return DispatchDone(frame, std::move(result)); }
        }
    }
    if (wiring.on_post_tool_use_hook) {
        const std::vector<std::string> feedback =
            wiring.on_post_tool_use_hook(call.id, call.name, frame.effective_input, result);
        for (const auto& line : feedback) {
            result.AppendText("\n[post-tool-use hook 追加] " + line);
        }
    }
    if (wiring.on_post_tool_hook) {
        wiring.on_post_tool_hook(call.id, call.name, frame.effective_input, result);
    }
    // 入参兜底:修补/宽容转换过的入参,结果尾巴上明说,不静默——模型
    // 下回才知道该给什么形状。
    if (!call.input_repair.empty()) {
        result.AppendText("\n[宿主附注] 本次入参不合规,经宿主修补后执行: " + call.input_repair +
                          "。下次请直接给合法 JSON、符合 input_schema 的参数。");
    }
    // 墙钟预算(one-shot):剩余跨过 25%/120 秒两档时,结果尾巴追一行宿主
    // 附注催收尾——每档一次,不每步刷屏(档位账在 WallClockBudget 里)。
    if (wiring.wall_budget != nullptr) {
        if (const auto note = wiring.wall_budget->TakeToolResultNote(); note.has_value()) {
            result.AppendText("\n" + *note);
        }
    }
    return DispatchDone(frame, std::move(result));
}

// 入参兜底(开源模型坏 JSON 单):批次收口、执行之前,对照工具 input_schema
// 浅检 required 与顶层基本类型;数字字符串宽容转数(就地改这枚批内副本,
// history 里模型原话不动),说明记进 input_repair。不过 = 记进 input_error,
// 阶段一合成 is_error 结果回喂。未知工具/未挂载工具不检——原路的指路文案
// 更贴切;已判坏 JSON 的不再叠检。
void PrecheckModelToolCall(tools::ToolRegistry& registry,
                           const std::function<bool(const tools::Tool&)>& tool_filter, api::ToolUseBlock& call,
                           bool emit_log = true) {
    if (!call.input_error.empty()) {
        return;
    }
    tools::Tool* tool = registry.Find(call.name);
    if (tool == nullptr || (tool_filter && !tool_filter(*tool))) {
        return;
    }
    const tools::ModelInputPrecheck precheck =
        tools::PrecheckModelToolInput(call.input, tool->input_schema(), call.name);
    if (emit_log) {
        for (const std::string& entry : precheck.alias_logs) {
            platform::LogSink::Instance().Info(
                "loop", "[tool-input-alias] " + entry + (call.id.empty() ? std::string() : " call_id=" + call.id));
        }
    }
    if (precheck.error.has_value()) {
        call.input_error = "工具 " + call.name + " 的入参未通过 schema 预检,本次未执行: " + *precheck.error +
                           "\n请对照该工具的 input_schema 补齐/修正参数后重新调用。";
        call.input_error_code = api::kErrToolInputSchemaInvalid;
        return;
    }
    for (const std::string& note : precheck.coerced) {
        call.input_repair += (call.input_repair.empty() ? "" : "、") + note;
    }
}

}  // namespace

std::expected<OwnedPreparedToolInput, tools::Tool::Result> PrepareOwnedToolInput(
    tools::ToolRegistry& registry, const api::ToolUseBlock& call, const TurnWiring& wiring,
    const std::function<bool(const tools::Tool&)>& tool_filter, const std::string& filter_denial,
    const ToolTraceContext* trace, const std::atomic<bool>* cancel,
    const tools::ProxyCallContext* proxy, const std::function<bool(const tools::Tool&)>& turn_gate,
    const std::string& turn_gate_denial) {
    ToolCallFrame frame{registry, call, wiring, tool_filter, filter_denial, trace, cancel, proxy,
                        turn_gate, turn_gate_denial};
    frame.started_at = std::chrono::steady_clock::now();
    const auto checked = [&](tools::Tool::Result result) {
        if (wiring.action_receipt_failure_reason) {
            const auto error = wiring.action_receipt_failure_reason();
            if (!error.empty()) {
                result.is_error = true;
                result.execution_control = tools::ExecutionControl::StopIndeterminate;
                if (result.error_code.empty()) result.error_code = "job.admission.receipt_unconfirmed";
                result.AppendText("\n" + error);
            }
        }
        return result;
    };
    const auto reject = [&](tools::Tool::Result result) {
        FinishTrace(frame, result);
        // UI retirement also stays on this short host stack. Query after both
        // actual retirement callbacks so a failed refusal receipt cannot escape.
        return std::unexpected(checked(DispatchDone(frame, std::move(result))));
    };
    if (wiring.on_pre_action || wiring.on_post_action || wiring.on_post_tool_use_hook || wiring.on_post_tool_hook) {
        auto rejected = MissingOwnedJobAdmission();
        return reject(std::move(rejected.result));
    }
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        tools::Tool::Result rejected{"This call was cancelled before owned preparation.", true};
        rejected.outcome = ToString(ToolOutcome::CancelledBeforeStart);
        rejected.error_code = "runtime.tool.cancelled_before_start";
        return reject(std::move(rejected));
    }
    auto gate = PrepareToolCall(frame);
    // The existing host may report an unconfirmed receipt even on refusal.
    // Preserve that stop signal; never turn it into an ordinary denial.
    auto done = checked(std::move(gate.done));
    if (!gate.allowed || done.execution_control == tools::ExecutionControl::StopIndeterminate)
        return std::unexpected(std::move(done));
    if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
        tools::Tool::Result rejected{"This call was cancelled after owned preparation.", true};
        rejected.outcome = ToString(ToolOutcome::CancelledBeforeStart);
        rejected.error_code = "runtime.tool.cancelled_before_start";
        return reject(std::move(rejected));
    }
    return OwnedPreparedToolInput{call.id, call.name, std::move(frame.effective_input), frame.source_kind,
                                  std::move(frame.source_instance), frame.effect_class};
}

// 执行一枚工具调用的完整链(公开导出;阶段实现在上面,注释在那头):
// 找工具/延迟挂载谓词 -> PreToolUse(含 updatedInput 的 schema 复检) ->
// 确认档(needs_confirm + PermissionRequest)-> execution_started -> 执行
// -> PostToolUse -> 编码清洗 -> 工具终态上事件流。JSON 后端的工具循环与
// PTC 的每一枚 stub 调用共用这一条路,不许有第二条绕过 hooks/权限的暗门。
// 拆链(P1)后入口变薄:依序调四只阶段,终态与协议结果仍恰一份。
tools::Tool::Result RunOneTool(tools::ToolRegistry& registry, const api::ToolUseBlock& call, const TurnWiring& wiring,
                                const std::function<bool(const tools::Tool&)>& tool_filter,
                                const std::string& filter_denial,
                                const ToolTraceContext* trace,
                                const std::atomic<bool>* cancel,
                                const tools::ProxyCallContext* proxy,
                                const std::function<bool(const tools::Tool&)>& turn_gate,
                                const std::string& turn_gate_denial) {
    // 逐调用上下文:材料全在这里,阶段间不借共享槽。
    ToolCallFrame frame{registry,        call,           wiring,          tool_filter, filter_denial,
                        trace,           cancel,         proxy,           turn_gate,   turn_gate_denial};
    frame.started_at = std::chrono::steady_clock::now();

    if (wiring.events != nullptr) {
        wiring.events->OnToolStart(call.id, call.name, call.input, wiring.subordinate_stream);
    }

    // 阶段一:门禁与审批(拦下 = 终态已在阶段内收口,原样返回)。
    const ToolCallGate gate = PrepareToolCall(frame);
    if (!gate.allowed) {
        auto done = gate.done;
        // Prepare's receipt destructor has retired by now, including rejected
        // proposals. Check its real sink result before returning to the batch.
        if (wiring.action_receipt_failure_reason) {
            const auto error = wiring.action_receipt_failure_reason();
            if (!error.empty()) { done.execution_control = tools::ExecutionControl::StopIndeterminate;
                done.error_code = "sdk.action.trajectory_failed"; done.AppendText("\n" + error); }
        }
        return done;
    }
    // 阶段二:execution_started 先于真实执行;副作用闸拦下同理。
    const std::optional<tools::Tool::Result> blocked = MarkExecutionStarted(frame);
    if (blocked.has_value()) {
        return std::move(*blocked);
    }
    // 阶段三(worker,本批同步直调)-> 阶段四:收口回填。
    tools::Tool::Result result = ExecuteApprovedTool(frame);
    return CompleteToolCall(frame, std::move(result));
}

// ---------------------------------------------------------------------------
// 连续读段调度(只读工具并行与写入串行单 P2)--------------------------------
// 接管批次第二遍的派发次序:按声明序划连续读段与独占节点,读段经有界执行
// 器并行,独占节点照旧走原同步路(RunOneTool/逐枚直调,一字不差)。段与
// 独占节点互为屏障——读段全收口(阶段四跑完、结果入槽)才轮到独占节点,
// 独占收口才启下段;后面的 read 不提到前面的 write 之前。
//
// 阶段分工(§四):阶段一/二/四留主线程(门禁审批、execution_started、
// Post Hook/捕获/回填),只有阶段三(ExecuteApprovedTool)上 worker——
// worker 不碰 session/history/终端 UI,wiring 回调一个都不在 worker 上跑。
// 权限链仍是同一套阶段函数,没有第二扇门。
//
// 生命期(P2 所有权账):槽(slot)持有值拷的调用/代理证据/trace 上下文,
// 帧指向槽内成员;槽用 unique_ptr 压住地址,段内 worker 全数 join 后才出
// 段,注册表/工具实例/wiring 在段收口前恒有效(热卸载/切场不得与进行中
// 的批次并发,宿主合同)。worker 抛出的异常没有传播通道,由执行器存
// exception_ptr 交回,主线程折成 tool.execute.threw 稳定错误——串行路的
// 异常传播合同不变,并行路不吞、不冒充成功。
// ---------------------------------------------------------------------------
namespace {

// 批次槽位回填的统一形状(串行/并行两路同一份,配对 id 一律用 wire 那枚)。
api::ToolResultBlock MakeToolResultBlock(const std::string& tool_use_id, const tools::Tool::Result& result) {
    api::ToolResultBlock block;
    block.tool_use_id = tool_use_id;
    block.content = platform::SanitizeUtf8(result.content);
    block.is_error = result.is_error;
    // 同 CompleteToolCall:output_limit 或 details.output_truncated 为真都算不完整。
    block.capture_complete =
        result.outcome != "output_limit" &&
        !(result.details.is_object() && result.details.contains("output_truncated") &&
          result.details.at("output_truncated").is_boolean() && result.details.at("output_truncated").get<bool>());
    if (!block.capture_complete) block.capture_reason = "quota";
    if (!result.payload.empty()) {
        block.blocks = result.payload.content;
        block.structured_content = result.payload.structured_content;
    }
    return block;
}

// worker 异常 -> 稳定错误结果(不冒充成功;终态栅栏照常在阶段四落)。
tools::Tool::Result ResultFromWorkerException(std::exception_ptr failure) {
    std::string message = "工具在并行执行线程抛出异常";
    try {
        std::rethrow_exception(std::move(failure));
    } catch (const std::exception& e) {
        message += ": ";
        message += e.what();
    } catch (...) {
        // 非 std::exception 的抛出物:正文就到这里,账面码已经钉住。
    }
    tools::Tool::Result failed{std::move(message), true};
    failed.outcome = ToString(ToolOutcome::ToolError);
    failed.error_code = kErrToolExecuteThrew;
    return failed;
}

// 读段执行的材料(由 Run() 的一次批次现场装配;引用成员活到批次收口)。
struct ParallelReadSegmentRun {
    tools::ToolRegistry& registry;
    const TurnWiring& wiring;
    const std::vector<api::ToolUseBlock>& batch_calls;
    const std::vector<ParallelReadEligibility>& probes;  // 与 batch_calls 同序
    bool trace_armed = false;
    const std::string& batch_id;
    const std::string& stream_request_id;
    const std::vector<std::string>& scheduled_ids;
    const std::vector<std::size_t>& scheduled_slot;
    std::vector<std::optional<api::ToolResultBlock>>& ordered_results;
    const std::atomic<bool>* cancel = nullptr;
    bool& interrupted;
    bool& side_effect_indeterminate;
    std::string& side_effect_error;
    // 门禁材料:直呼与代理两路各自的过滤谓词与拒文(P1 拆链后的同一套)。
    const std::function<bool(const tools::Tool&)>& tool_filter;
    const std::string& filter_denial;
    const std::function<bool(const tools::Tool&)>& proxy_filter;
    const std::string& proxy_filter_denial;
    const std::function<bool(const tools::Tool&)>& turn_gate;
    const std::string& turn_gate_denial;
    int concurrency_limit = 1;
};

void RunParallelReadSegment(ParallelReadSegmentRun& ctx, std::size_t begin, std::size_t end) {
    // 槽:逐调用材料。call 是值拷(直呼=wire 调用,代理=解出的真实目标,
    // id 沿用 wire),frame 的引用全指向槽内/段外的稳定对象。
    struct Slot {
        std::size_t index = 0;
        api::ToolUseBlock call;
        bool via_proxy = false;
        tools::ProxyCallContext proxy;
        ToolTraceContext trace_ctx;
        std::unique_ptr<ToolCallFrame> frame;
        bool dispatch = false;                       // 越过 started、已交 worker
        bool cancelled_before_start = false;         // 未启动被取消,槽位已补合成结果
        std::optional<tools::Tool::Result> terminal; // 阶段一/二收口的终态
    };
    std::vector<std::unique_ptr<Slot>> slots;
    slots.reserve(end - begin);

    // ---- 阶段一/二(主线程,声明序):门禁审批 + 持久 started ----------------
    for (std::size_t k = begin; k < end; ++k) {
        auto slot = std::make_unique<Slot>();
        slot->index = k;
        const ParallelReadEligibility& probe = ctx.probes[k];
        slot->call = probe.eligible ? probe.resolved_call : ctx.batch_calls[k];
        slot->via_proxy = probe.via_proxy;
        slot->proxy = probe.proxy;
        if (ctx.trace_armed) {
            slot->trace_ctx.execution_id = ctx.scheduled_ids[ctx.scheduled_slot[k]];
            slot->trace_ctx.batch_id = ctx.batch_id;
            slot->trace_ctx.turn_id = ctx.wiring.turn_id;
            slot->trace_ctx.sequence_in_batch = static_cast<int>(k);
            slot->trace_ctx.provider_request_id = ctx.stream_request_id;
            if (slot->via_proxy) {
                slot->trace_ctx.transport_tool = ctx.batch_calls[k].name;
                slot->trace_ctx.tool_ref = slot->proxy.tool_ref;
                slot->trace_ctx.schema_digest = slot->proxy.schema_digest;
            }
        }
        // 取消检查与串行路同一道门:未启动补 cancelled_before_start,不冒充
        // 执行过(§五:取消后停派发,已启动的按真实终态)。
        if (ctx.interrupted || (ctx.cancel != nullptr && ctx.cancel->load())) {
            ctx.interrupted = true;
            slot->cancelled_before_start = true;
            if (ctx.trace_armed) {
                ToolTraceEvent cancelled;
                cancelled.kind = ToolTraceEventKind::ExecutionFinished;
                cancelled.outcome = ToolOutcome::CancelledBeforeStart;
                cancelled.batch_id = ctx.batch_id;
                cancelled.turn_id = ctx.wiring.turn_id;
                cancelled.sequence_in_batch = static_cast<int>(k);
                cancelled.execution_id = ctx.scheduled_ids[ctx.scheduled_slot[k]];
                cancelled.tool_use_id = ctx.batch_calls[k].id;
                cancelled.tool_name = ctx.batch_calls[k].name;
                cancelled.timestamp_ms = NowMsEpoch();
                ctx.wiring.on_tool_trace(cancelled);
            }
            ctx.ordered_results[k] =
                api::ToolResultBlock{ctx.batch_calls[k].id, "用户按 ESC 打断,该工具未执行", true};
            slots.push_back(std::move(slot));
            continue;
        }
        slot->frame = std::make_unique<ToolCallFrame>(ToolCallFrame{
            ctx.registry,
            slot->call,
            ctx.wiring,
            slot->via_proxy ? ctx.proxy_filter : ctx.tool_filter,
            slot->via_proxy ? ctx.proxy_filter_denial : ctx.filter_denial,
            ctx.trace_armed ? &slot->trace_ctx : nullptr,
            ctx.cancel,
            slot->via_proxy ? &slot->proxy : nullptr,
            ctx.turn_gate,
            ctx.turn_gate_denial});
        slot->frame->started_at = std::chrono::steady_clock::now();
        if (ctx.wiring.events != nullptr) {
            ctx.wiring.events->OnToolStart(slot->call.id, slot->call.name, slot->call.input,
                                           ctx.wiring.subordinate_stream);
        }
        const ToolCallGate gate = PrepareToolCall(*slot->frame);
        if (!gate.allowed) {
            slot->terminal = std::move(gate.done);  // 阶段一内已收口(含显示)
            slots.push_back(std::move(slot));
            continue;
        }
        const std::optional<tools::Tool::Result> blocked = MarkExecutionStarted(*slot->frame);
        if (blocked.has_value()) {
            slot->terminal = std::move(*blocked);  // 副作用闸拦下,已收口
            slots.push_back(std::move(slot));
            continue;
        }
        slot->dispatch = true;
        slots.push_back(std::move(slot));
    }

    // ---- 阶段三(worker,有界并行):只执行获准工具 --------------------------
    // 任务按声明序入队,结果同序回槽;取消旗随 frame 递进(不肯合作取消的
    // 工具照旧跑完,不假称终止)。
    std::vector<std::function<tools::Tool::Result()>> tasks;
    for (const auto& slot : slots) {
        if (!slot->dispatch) {
            continue;
        }
        ToolCallFrame* frame = slot->frame.get();
        tasks.push_back([frame] { return ExecuteApprovedTool(*frame); });
    }
    BoundedParallelExecutor executor;
    BoundedParallelExecutor::RunOutcome run =
        executor.RunAll(ctx.concurrency_limit, std::move(tasks));

    // ---- 阶段四(主线程,声明序):收口回填 ---------------------------------
    // 完成事件按声明序发(Post Hook/捕获/显示仍串行,与串行路同款);最终
    // 模型结果本就按槽位回填,完成先后不改排列。
    std::size_t dispatch_cursor = 0;
    for (const auto& slot : slots) {
        if (slot->cancelled_before_start) {
            continue;  // 槽位已在取消分支补齐
        }
        tools::Tool::Result result = [&]() -> tools::Tool::Result {
            if (slot->terminal.has_value()) {
                return std::move(*slot->terminal);  // 阶段一/二内已收口(含显示)
            }
            // worker 抛过的异常先折成结果,再走同一只收口口:finished 栅栏/
            // 捕获/Post Hook/显示一样不少——每枚调用恰一份终态与协议结果。
            const std::size_t task_index = dispatch_cursor++;
            tools::Tool::Result raw =
                run.failures[task_index] != nullptr
                    ? ResultFromWorkerException(std::move(run.failures[task_index]))
                    : std::move(run.results[task_index]);
            return CompleteToolCall(*slot->frame, std::move(raw));
        }();
        ctx.ordered_results[slot->index] = MakeToolResultBlock(ctx.batch_calls[slot->index].id, result);
        if (result.execution_control == tools::ExecutionControl::StopIndeterminate) {
            if (!ctx.side_effect_indeterminate) ctx.side_effect_error = result.error_code + ": " + result.content;
            ctx.side_effect_indeterminate = true;
        }
        if (ctx.cancel != nullptr && ctx.cancel->load()) {
            ctx.interrupted = true;
        }
    }
}

}  // namespace

namespace {

// 步数将尽提醒的正文:固定文案,不带倒计时数字。前缀缓存守恒单第五期起
// 不再改 system——提醒在"剩余步数第一次降到阈值"那一步,追加进当时尚未
// 发出的尾部 user/tool-result 消息,随 history 留住:后头不改数字、不撤
// 旧提醒,追加律不破。硬上限仍由循环计数执行,提示无需承担精确计数。
std::string BuildStepLimitNudgeText() {
    return "\n\n[系统提醒] 已进入轮数上限前的收尾区,请尽快收束:不要再开新的调查方向;"
           "把已经查到的事实、关键证据位置、排除掉的分支写成一个检查点,"
           "并给出部分结论与下一步建议。到限后检查点就是交回主会话的全部,别把它带进坟墓。";
}

// 输出预算耗尽时的续跑标记(规格根因四):宿主注入,要求模型收束思考、
// 先调工具或交检查点。明写"非用户输入"——不伪装成人话,也不原样重发
// 用户 prompt(那只是把同样的思考再烧一遍)。
std::string BuildLengthContinuationText() {
    return "[系统标记,非用户输入] 上一轮输出在预算上限处被截断(finish_reason=length),"
           "整轮只有思考、没有正文。请立即停止展开思考:要么调用下一枚该调的工具,"
           "要么用不超过五行给出检查点(已确认的事实、下一步)。不要再继续推理。";
}

// ---------------------------------------------------------------------------
// 服务端工具搜索(动态工具 P3):结果块内容 -> 显示卡的摘要与错误位。
// content 是 wire 的嵌套原文:tool_search_tool_search_result(tool_references
// 名单)或 tool_search_tool_result_error(error_code/error_message)。这里只折
// 给人看的一句,历史块本身一行不动(单子 §7.2 无损保存)。
// ---------------------------------------------------------------------------
std::string ServerToolSearchSummary(const nlohmann::json& content) {
    if (!content.is_object()) {
        return "服务端工具搜索完成";
    }
    const std::string type = content.value("type", std::string());
    if (type == "tool_search_tool_result_error") {
        return "服务端工具搜索失败: " + content.value("error_code", std::string("unknown")) + " " +
               content.value("error_message", std::string());
    }
    if (content.contains("tool_references") && content["tool_references"].is_array()) {
        std::string names;
        for (const auto& reference : content["tool_references"]) {
            if (reference.is_object() && reference.contains("tool_name") && reference["tool_name"].is_string()) {
                if (!names.empty()) {
                    names += ", ";
                }
                names += reference["tool_name"].get<std::string>();
            }
        }
        if (names.empty()) {
            return "服务端工具搜索:没有命中的工具";
        }
        return "服务端工具搜索发现 " + std::to_string(content["tool_references"].size()) + " 枚工具: " + names;
    }
    return "服务端工具搜索完成";
}

bool ServerToolSearchFailed(const nlohmann::json& content) {
    return content.is_object() && content.value("type", std::string()) == "tool_search_tool_result_error";
}

// 前缀 debug 开关(环境变量 LUBANCODE_DEBUG_PREFIX 任意非空值打开):
// 每次请求跟上一份比,打一行断因与追加律。只打断因、位置与 hash,不打
// system 正文、工具参数、记忆正文(前缀缓存守恒单"不做"节)。
bool PrefixDebugEnabled() {
#ifdef _WIN32
    char* buffer = nullptr;
    std::size_t size = 0;
    const errno_t err = _dupenv_s(&buffer, &size, "LUBANCODE_DEBUG_PREFIX");
    if (err != 0 || buffer == nullptr) {
        return false;
    }
    const bool enabled = buffer[0] != '\0';
    std::free(buffer);
    return enabled;
#else
    const char* raw = std::getenv("LUBANCODE_DEBUG_PREFIX");
    return raw != nullptr && raw[0] != '\0';
#endif
}

bool ImageDebugEnabled() {
#ifdef _WIN32
    char* buffer = nullptr;
    std::size_t size = 0;
    const errno_t err = _dupenv_s(&buffer, &size, "LUBANCODE_DEBUG_IMAGES");
    if (err != 0 || buffer == nullptr) {
        return false;
    }
    const bool enabled = buffer[0] != '\0';
    std::free(buffer);
    return enabled;
#else
    const char* raw = std::getenv("LUBANCODE_DEBUG_IMAGES");
    return raw != nullptr && raw[0] != '\0';
#endif
}

}  // namespace

bool ShouldNudgeStepLimit(int step_index, int max_steps_per_turn) {
    // max_steps_per_turn <= 0 = 无上限,压根没有"步数将尽"这回事,永不触发。
    if (max_steps_per_turn <= 0) {
        return false;
    }
    // step_index 是 for 循环里"即将发起的这一步"的 0-based 下标,
    // max_steps_per_turn - step_index 就是含当步在内还能走几步。收口提示只
    // 注入一次:落在"剩余步数第一次降到阈值(含)以下"的那一步——即剩余数
    // 恰等于 min(max_steps_per_turn, 阈值)。预算本来就小于阈值时第一步就
    // 提醒,之后各步不再重复。
    return (max_steps_per_turn - step_index) == (std::min)(max_steps_per_turn, kStepLimitNudgeThreshold);
}

// 预算软线催办(真机实测 P2-1:只读审查 34 次工具调用仍停在"等首字节"):
// 任一成本硬线跨过软线时注入一次,要求模型基于现有证据收尾。与步数将尽
// 提醒同一注入点、同一份追加律;两条共用一面"已催"旗,一次 Run 至多一条。
std::string BuildBudgetSoftNudgeText() {
    return "\n\n[系统提醒] 本任务的预算已过大半,请基于现有证据收尾:不要再开新的调查方向;"
           "把已经查到的事实与关键证据位置整理成结论交回;确有未尽事项,作为后续建议列出,"
           "不要继续展开。";
}

// 三根硬线任一跨过软线?(纯函数,单测钉)各硬线 0 = 未设该线,不参与。
bool CrossesBudgetSoftLine(int steps_used, int max_steps_per_turn, std::int64_t tokens_seen,
                           std::int64_t max_total_tokens, std::int64_t elapsed_ms, std::int64_t max_wall_ms,
                           int soft_percent) {
    if (soft_percent <= 0) {
        return false;  // 不催:只留硬闸
    }
    if (max_steps_per_turn > 0 &&
        static_cast<std::int64_t>(steps_used) >= BudgetSoftLine(max_steps_per_turn, soft_percent)) {
        return true;
    }
    if (max_total_tokens > 0 && tokens_seen >= BudgetSoftLine(max_total_tokens, soft_percent)) {
        return true;
    }
    if (max_wall_ms > 0 && elapsed_ms >= BudgetSoftLine(max_wall_ms, soft_percent)) {
        return true;
    }
    return false;
}

std::expected<RunOutcome, std::string> AgentLoop::Run(Agent& agent, api::Message user_message,
                                                       const TurnWiring& wiring,
                                                       const std::atomic<bool>* cancel,
                                                       bool input_already_admitted) {
    api::Backend& backend_ = agent.backend_;
    tools::ToolRegistry& registry_ = agent.registry_;
    const std::string& model_ = agent.profile_.request.model;
    std::string& system_prompt_ = agent.system_prompt_;
    std::string& active_turn_context_ = agent.active_turn_context_;
    bool& run_active_ = agent.run_active_;
    const AgentRuntimeProfile& profile_ = agent.profile_.runtime;
    ContextManager& context_ = agent.context_;
    const std::function<bool(const tools::Tool&)>& tool_filter_ = agent.profile_.tool_filter;
    const std::string& tool_filter_denial_ = agent.profile_.tool_filter_denial;
    // 动态工具 P1(通用 ProxyReference):代理引用的解引用器与执行资格。
    // resolver 为空 = 本 Agent 没开 proxy 模式,tool_invoke 调用照"未知/
    // 注册表里的壳工具"处理,行为与从前一字不差。
    const std::shared_ptr<tools::DeferredToolResolver>& tool_ref_resolver_ = agent.profile_.tool_ref_resolver;
    const std::function<bool(const tools::Tool&)>& tool_execution_policy_ = agent.profile_.tool_execution_policy;
    // 动态工具 P2(条件工具也守恒):turn 级执行闸。直名调用与代理解引用
    // 调用同一道;空 = 本 Agent 没有 turn 级条件工具,两处调用照旧。
    const std::function<bool(const tools::Tool&)>& tool_turn_gate_ = agent.profile_.tool_turn_gate;
    const std::string& tool_turn_gate_denial_ = agent.profile_.tool_turn_gate_denial;
    const AgentWiring& wiring_ = agent.wiring_;
    int& batch_counter_ = agent.batch_counter_;
    const auto BuildToolDefinitions = [&agent]() { return agent.BuildToolDefinitions(); };
    const auto issue_execution_id = [&agent]() { return agent.issue_execution_id(); };

    if (input_already_admitted ?
        (context_.durable_history().empty() || context_.durable_history().back().role != api::Role::User ||
         context_.durable_history().back().content.empty()) :
        (user_message.role != api::Role::User || user_message.content.empty())) {
        return std::unexpected("用户消息为空，无法发送。");
    }
    run_active_ = true;
    active_turn_context_ = agent.turn_context_;
    struct RunStateGuard {
        bool& active;
        std::string& context;
        ~RunStateGuard() {
            active = false;
            context.clear();
        }
    } run_state_guard{run_active_, active_turn_context_};

    // 一轮用户输入落双账:durable 是真输入;动态上下文(记忆召回/任务
    // 名册)只随本轮 user 进请求视图——发过即钉住,不再每回合改 system
    // 制造分叉点。持久 history_ 不收这块,session/export/compact/记忆抽取
    // 都只见用户真输入。
    if (input_already_admitted) {
        if (!active_turn_context_.empty()) context_.AppendToLastRequest(api::TextBlock{active_turn_context_});
    } else {
        api::Message durable_user_message = user_message;
        if (!active_turn_context_.empty()) {
            user_message.content.push_back(api::TextBlock{active_turn_context_});
        }
        context_.PushUserTurn(std::move(durable_user_message), std::move(user_message));
    }

    // 步数与 stop reason 的活账:每次模型请求(每个 step)各记一笔,收场时随
    // RunOutcome 交出去——上层(子代理)按它分型 budget_exhausted/no_final_text
    // 等,不再靠解析错误文案猜。
    int steps_used = 0;
    std::string last_stop_reason;
    // 成本刹车活账(真机实测 P2-6):本 Run 的墙钟起算点与累计 token(完整
    // 输入 + 输出,与台账/面板同一口径)。三根硬线(步数在上面 profile_ 里)
    // 每个步顶查一次,软线催办也吃这两笔账。
    const auto run_started = std::chrono::steady_clock::now();
    std::int64_t tokens_seen = 0;
    bool token_sum_overflow = false;
    const std::int64_t max_wall_ms =
        profile_.max_wall_secs > 0 ? static_cast<std::int64_t>(profile_.max_wall_secs) * 1000 : 0;
    // 催办只此一条:步数将尽提示与预算软线催办共用这面旗(规格"重复念叨
    // 只会把剩余步数也烧掉"同一笔账),一次 Run 至多注入一次。
    bool budget_nudged = false;
    // 应急收窄的收尾交代(派工单 §四)也只注入一次:预留收窄会持续生效到
    // Run 收口,念叨一遍够了。
    bool context_wrapup_nudged = false;
    // 回合视觉收束(终端回合视觉收束单):本 Run() 已发出的批次序号
    // (on_tool_batch_started 的 batch_index 用;每个含工具的 step 消耗
    // 一枚,跨 step 不重号)。
    std::size_t batches_emitted = 0;
    // 前缀记账(agent/prefix.hpp):本步请求与上一份的追加律判定结果,
    // 发请求前算好,报 usage 时随 UsageReport 交出去。诊断账(问题 9)
    // 在同一处攒:epoch/稳定前缀/指纹 hash,发 usage 时一并交出去。
    bool step_prefix_append_only = true;
    std::string step_epoch_break_reason;
    ContextManager::PrefixAccount step_prefix_account;
    // 输出预算活账(规格根因四):撞墙、续跑、usage 是否报告、思考检查点
    // 都在这一份上滚,收场时随 RunOutcome.output_budget 交出去。
    OutputBudgetReport budget_report;
    budget_report.limit_tokens = profile_.max_output_tokens.value_or(0);
    budget_report.continuation_limit = profile_.length_continuations;

    // profile_.max_steps_per_turn <= 0 = 无上限:循环条件里第一个子句恒真,第二个
    // 子句(步数比较)压根不会被求值,step_index 就一直往上涨,靠 end_turn
    // 或者用户 ESC/Ctrl+C(cancel)收场,不靠这里的硬闸。profile_.max_steps_per_turn > 0
    // 时才是"到点就停"的老行为。
    for (int step_index = 0; profile_.max_steps_per_turn <= 0 || step_index < profile_.max_steps_per_turn; ++step_index) {
        // 步顶取消闸(step_index > 0):上一批工具结果已在上一轮末尾完整入史配对;
        // 若用户在批次收口或即将跨步时按下 Esc("打断并立即送"或单纯取消),必须在
        // 拉取 inbox 前立即收场,否则会把排队消息提前注入并销账进一个即将被取消的
        // 请求,导致排队消息随取消轮一起消失。step_index==0 的首轮 user 消息刚入史,
        // 仍走下方请求恢复环统一补 "[用户按 ESC 打断了这条回答]" 保配对。
        if (step_index > 0 && cancel != nullptr && cancel->load()) {
            RunOutcome outcome{true, false, false, last_stop_reason, steps_used};
            outcome.output_budget = budget_report;
            return outcome;
        }

        // 成本硬线(真机实测 P2-6):时间/token 两根在步顶查——步数那根由
        // 循环条件执法。放在 inbox 与 delivery_planner 之前:本步不发模型请求,
        // 绝不提前消费排队消息或异步投递。
        if (profile_.max_wall_secs > 0 || profile_.max_total_tokens > 0) {
            const std::int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now() - run_started)
                                                .count();
            const bool over_wall = max_wall_ms > 0 && elapsed_ms >= max_wall_ms;
            const bool over_tokens = profile_.max_total_tokens > 0 &&
                                     (token_sum_overflow || tokens_seen >= profile_.max_total_tokens);
            if (over_wall || over_tokens) {
                RunOutcome outcome{false, false, false, last_stop_reason, steps_used};
                outcome.hit_time_budget = over_wall;
                outcome.hit_token_budget = over_tokens;
                outcome.output_budget = budget_report;
                return outcome;
            }
        }
        // 整场墙钟预算(one-shot 墙钟预算单):剩余不足保留余量(20 秒)就不
        // 再发新请求——一发出去多半等不到回话就被评测侧杀进程,Close 与
        // --output 导出全落空。按时间成本线同款收场(hit_time_budget →
        // budget_exhausted 分型),history 里到此为止的来回照常交账。
        if (wiring.wall_budget != nullptr && wiring.wall_budget->ShouldStopRequests()) {
            RunOutcome outcome{false, false, false, last_stop_reason, steps_used};
            outcome.hit_time_budget = true;
            outcome.output_budget = budget_report;
            return outcome;
        }

        // 回合视觉收束:step 边界。请求还没发,先报"这一拍开始了"——
        // 界面(工具批次分组)凭它知道上一批已换拍。没设回调零影响。
        if (wiring.events != nullptr) {
            wiring.events->OnModelStepStarted(step_index);
        }
        // 跨会话传话的安全收件点:工具结果已攒完、下一次请求尚未发出——
        // 正是"不打断工具、步边界收信"的那个缝。step_index==0 不收:这一步
        // 的用户消息刚落下,空闲路径(main.cpp)在起 Run 之前已经收过一趟,
        // 纯文本轮的信该"先排住,本 turn 收口后再开一轮"(规格),不抢跑。
        // 回调只在主线程这里被调,流式/确认当口绝不会碰它,来信自然
        // 不可能替用户答确认。
        if (wiring_.inbox && step_index > 0) {
            while (auto incoming = wiring_.inbox()) {
                context_.InjectIncoming(std::move(*incoming));
            }
        }

        // 异步工具 P2:请求边界选已提交结果(单 §7)——冻结输入前的唯一
        // 时点。规划器把选中的投递写成正式 tool 消息落账+接纳(native_
        // deferred 欠账的配对输出),这里只把消息入内存史,随本步请求发走
        // (inputMessageRefs 自然带上)。本次选取之后到的完成通知留在
        // mailbox,留给下一次边界——不修改已冻结输入。没装规划器一处不调,
        // 行为与从前一字不差。
        if (wiring.delivery_planner != nullptr) {
            for (api::Message& delivery : wiring.delivery_planner->SelectForRequestBoundary()) {
                context_.PushMessage(std::move(delivery));
            }
        }

        // 成本硬线(真机实测 P2-6):时间/token 两根在步顶查——步数那根由
        // 循环条件执法。断线即收场:不是错误,history 里留着到限为止的全部
        // 来回,部分结果由调用方按 budget_exhausted 带走,缘由写明哪根线断。
        if (profile_.max_wall_secs > 0 || profile_.max_total_tokens > 0) {
            const std::int64_t elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                std::chrono::steady_clock::now() - run_started)
                                                .count();
            const bool over_wall = max_wall_ms > 0 && elapsed_ms >= max_wall_ms;
            const bool over_tokens = profile_.max_total_tokens > 0 &&
                                     (token_sum_overflow || tokens_seen >= profile_.max_total_tokens);
            if (over_wall || over_tokens) {
                RunOutcome outcome{false, false, false, last_stop_reason, steps_used};
                outcome.hit_time_budget = over_wall;
                outcome.hit_token_budget = over_tokens;
                outcome.output_budget = budget_report;
                return outcome;
            }
        }
        // 整场墙钟预算(one-shot 墙钟预算单):剩余不足保留余量(20 秒)就不
        // 再发新请求——一发出去多半等不到回话就被评测侧杀进程,Close 与
        // --output 导出全落空。按时间成本线同款收场(hit_time_budget →
        // budget_exhausted 分型),history 里到此为止的来回照常交账。
        if (wiring.wall_budget != nullptr && wiring.wall_budget->ShouldStopRequests()) {
            RunOutcome outcome{false, false, false, last_stop_reason, steps_used};
            outcome.hit_time_budget = true;
            outcome.output_budget = budget_report;
            return outcome;
        }

        // Soul 会话冻结单 P0(§5.1 锁定边界):首个请求准备一开始就把
        // 会话魂快照锁死——此后 SetSoul/通用策略同步不再能改写;首请求
        // 失败、取消、零输出或结果未知都不解锁,重试沿用快照。幂等:已
        // 锁定的会话每步再调只是空过。宿主经 AgentWiring.
        // on_session_soul_locked 在首次翻真时串行持久化快照 blob。
        agent.LockSessionSoul();
        api::Request request;
        request.model = model_;
        request.system = system_prompt_;
        // 四层生命周期单 P1:Step 起——逻辑请求开始构建(steer 合批已在上头
        // 收完),先铸稳定身份。step_id 在 Agent 域单调:主会话活整场、子代理
        // 活一任务,续跑/接力跨 Run 不裂不重号;step_index 留作 Run 内展示
        // 坐标(continuation 会重号,身份不认它)。
        const std::string step_id = agent.NextStepId();
        // 四层生命周期单 P2:PreStep——请求构建前的准入口(§4.1:steer 注入
        // 合批之后)。additional_context 先入史(末条 user 追加/另起,与
        // inbox 来信同一规则),随本 Step 请求发走;blocked = 否决本 Step,
        // 语义是终止本 Turn——按收场交账,不冒充错误,也不跳过继续。
        if (wiring.on_pre_step_hook) {
            const runtime::PromptGate step_gate = wiring.on_pre_step_hook(step_id, wiring.turn_id, step_index);
            for (const std::string& context : step_gate.additional_context) {
                api::Message injected;
                injected.role = api::Role::User;
                injected.content.push_back(api::TextBlock{context});
                context_.InjectIncoming(std::move(injected));
            }
            if (step_gate.blocked) {
                RunOutcome outcome{false, false, false, last_stop_reason, steps_used};
                outcome.output_budget = budget_report;
                return outcome;
            }
        }
        // 皮上的会话级叠层就地生效(批四·病十一其三:五层请求改写后端
        // 退役):延迟索引段 -> 模型目录指令 -> 魂,拼装次序与从前传输层
        // 包装的次序一字不差(索引在前、指令居中、魂压轴)。从前这些改动
        // 发生在指纹算完之后,前缀账看不见;现在进了指纹,model/system 一
        // 动 epoch 如实断,账不再瞎。
        // Token 账本单 A1(ResolvedPromptBuilder):接了底账(construction/
        // /clear 重拼时一并算,见 agent/agent.hpp 的 AgentProfile.
        // resolved_prompt_base)且底账文本仍与 system_prompt_ 同步(没被
        // SetSystemPrompt 之类的活口越过 ResolvedPromptBuilder 直改),就
        // 走完整解析产 manifest;否则走原三行——不接线的路径、或底账已
        // 与当前系统提示错位的少数口(如项目指令作用域变更的重拼),文本
        // 与从前逐字节一致,只是没有 manifest。
        std::optional<PromptManifest> request_prompt_manifest;
        const bool resolved_prompt_in_sync = agent.profile_.resolved_prompt_base.has_value() &&
                                             agent.profile_.resolved_prompt_base->text == system_prompt_;
        if (resolved_prompt_in_sync) {
            const std::string deferred_index_segment =
                agent.profile_.deferred_index_provider ? agent.profile_.deferred_index_provider() : std::string();
            AssembledPrompt assembled = ResolveFinalPrompt(
                *agent.profile_.resolved_prompt_base, deferred_index_segment, agent.profile_.model_instructions,
                agent.profile_.soul, agent.profile_.soul_name);
            request.system = std::move(assembled.text);
            request_prompt_manifest = std::move(assembled.manifest);
        } else {
            if (agent.profile_.deferred_index_provider) {
                request.system =
                    WithDeferredToolsIndex(request.system, agent.profile_.deferred_index_provider());
            }
            request.system = WithModelInstructions(request.system, agent.profile_.model_instructions);
            request.system = WithSoul(request.system, agent.profile_.soul);
        }
        api::ApplyRequestProfile(request, agent.profile_.request);
        if (agent.profile_.prompt_cache_key_provider) {
            request.prompt_cache_key = agent.profile_.prompt_cache_key_provider();
        }
        // 每轮现拼:tool_search 可能刚在上一拍挂载新工具。压力预估与最终
        // 发送必须吃同一份定义，免得先估旧表、后发新表。
        request.tools = BuildToolDefinitions();
        bool adapter_budget = false;
        if (wiring.rewrite_tool_results_for_history) {
            const auto input = backend_.PrepareModelInput(request);
            if (!input) return std::unexpected(input.error());
            adapter_budget = input->has_value();
        }
        // token 估算校准(真实 usage 反推 byte 比率单):本步全部估算(固定
        // 账预检、A/B 双闸、preflight 三项账)乘当前系数——(provider,model)
        // 桶内最近 8 对 (默认尺估算, 实报完整输入) 样本的中位 real/est。
        // 逐 step 取:上一请求的样本刚记完,系数可能已更新。没接线(单测/
        // 旧路径)恒 1.0,行为与从前一字不差。
        const double token_calibration =
            wiring.token_calibrator != nullptr && !adapter_budget
                ? wiring.token_calibrator->Coefficient(agent.profile_.provider, model_)
                : 1.0;
        // 有效窗口(token 轴唯一裁剪的基准):profile 声明了用声明值,0(模型
        // 不在目录/窗口查不到)落 kFallbackContextWindowTokens 兜底——字节轴
        // 裁剪拆除后,窗口未知不许再裸奔,下面的预检与保命索全按这只口。
        const std::size_t window_tokens = EffectiveContextWindowTokens(profile_);
        // 主会话输出预留封顶(主会话输出预留占坑单 §4.1):能力级声明(模型
        // 目录/provider)是"最多能给",不是"每次都要留足"——整份当估算预留
        // 去撞窗口,256K 窗 × 128K 目录上限,输入过半(约 124K)预检必爆,
        // 窗还空着一半(子代理侧 SubagentOutputReserveCap 同款前科,主会话
        // 这条路当年漏戴)。帽只戴在"估算用的预留"上:下方固定账预检、
        // projected 压力预估、最终硬闸三处吃同一份数;实发 max_tokens 字段
        // 另账,在最终硬闸处优雅降级。ConfigFile 显式值不收——用户手笔,
        // 尊重原值(与子代理侧 BuildSubagentRuntimeProfile 同款例外)。帽的
        // 取尺走原始声明窗口(未知 = 0 → 给 32k),不走上面的有效兜底窗口。
        const OutputBudget output_budget{profile_.max_output_tokens, profile_.max_output_tokens_source};
        const std::size_t declared_output_reserve =
            static_cast<std::size_t>(output_budget.reserve_for_estimate());
        std::size_t estimate_output_reserve = declared_output_reserve;
        if (profile_.max_output_tokens_source != OutputBudgetSource::ConfigFile &&
            declared_output_reserve >
                static_cast<std::size_t>(MainSessionOutputReserveCap(profile_.context_window_tokens))) {
            estimate_output_reserve =
                static_cast<std::size_t>(MainSessionOutputReserveCap(profile_.context_window_tokens));
        }
        // 冻结预算快照(V3-REAL-07):本次请求的输出预算一次定形,容量 Hook、
        // 请求边界记账与 /context 展示从同一对象取数。final_reserve_tokens
        // 是容量判定实际用的预留——下面 extra_body 覆盖、应急收窄会改写
        // 它;policy_reserve_tokens 留着策略原值供对照。旧病:应急已把本
        // 请求收窄到 8k,Hook 还拿收窄前的 32k 旧预留判,把 loop 已放行的
        // 收尾请求拦下(request-000022 capacity 记 32768、prepared 记
        // 511635 的那场)。
        runtime::PreRequestBudget pre_request_budget;
        pre_request_budget.context_window_tokens = static_cast<std::uint64_t>(window_tokens);
        pre_request_budget.declared_max_output_tokens =
            profile_.max_output_tokens.has_value() ? static_cast<std::uint64_t>(*profile_.max_output_tokens) : 0;
        pre_request_budget.policy_reserve_tokens = static_cast<std::uint64_t>(estimate_output_reserve);
        pre_request_budget.final_reserve_tokens = static_cast<std::uint64_t>(estimate_output_reserve);
        pre_request_budget.protocol_headroom_tokens = kContextPreflightHeadroomTokens;
        // 第一拍的新消息不可压。system、工具表与它自己已加输出预留越窗时，
        // 先报错，连自动 compact 回调都不叫；压旧历史救不了这笔固定账。
        if (!adapter_budget && step_index == 0 && !context_.request_history().empty()) {
            std::size_t fixed_input_tokens =
                EstimateTextTokensForPreflight(request.system, token_calibration) +
                EstimateMessageTokensForPreflight(context_.request_history().back(), token_calibration);
            for (const auto& tool : request.tools) {
                fixed_input_tokens += EstimateTextTokensForPreflight(tool.name, token_calibration) +
                                      EstimateTextTokensForPreflight(tool.description, token_calibration) +
                                      EstimateTextTokensForPreflight(tool.input_schema.dump(), token_calibration);
            }
            // 预留吃上方封顶后的 estimate_output_reserve,不再各拿各的。
            const std::size_t output_tokens = estimate_output_reserve;
            if (ExceedsContextWindow(fixed_input_tokens, output_tokens, window_tokens)) {
                return std::unexpected(
                    "上下文预检未通过:当前消息与固定提示约 " + std::to_string(fixed_input_tokens) +
                    " token + 输出预留 " + std::to_string(output_tokens) + " + 协议余量 " +
                    std::to_string(kContextPreflightHeadroomTokens) + "，超过窗口 " +
                    std::to_string(window_tokens) +
                    "。当前消息本身已装不下，压缩旧历史也无济于事；请缩短输入或调低输出上限。");
            }
        }
        // 步数将尽提醒(第五期)+ 预算软线催办(P2-1/P2-6):固定文案,在触发
        // 条件第一次成立的那一步追加进尚未发出的尾部消息(user 输入或刚攒完
        // 的 tool result),随 history 留住——不改 system,不撤旧提醒,追加律
        // 不破。两条共用 budget_nudged:一次 Run 至多注入一条,先到先得。
        // turn 预算单 §9.2:装了任务级 turn 门的(子代理/workflow 节点),
        // 判定换成任务 remaining——认领口在预算账里,一任务恰一次,跨 Run
        // 不重发;没装门的(主会话/旧调用方)照旧按单轮 step 判,一字不动。
        if (!budget_nudged && !context_.durable_history().empty()) {
            const bool turn_gate_armed = wiring.turn_budget != nullptr && wiring.turn_budget->armed();
            const bool nudge_task_turns =
                turn_gate_armed && wiring.turn_budget->claim_turn_nudge && wiring.turn_budget->claim_turn_nudge();
            const bool nudge_run_steps =
                !turn_gate_armed && ShouldNudgeStepLimit(step_index, profile_.max_steps_per_turn);
            if (nudge_run_steps || nudge_task_turns) {
                const api::TextBlock nudge{BuildStepLimitNudgeText()};
                context_.AppendToLast(nudge);
                budget_nudged = true;
            } else if (CrossesBudgetSoftLine(steps_used, profile_.max_steps_per_turn, tokens_seen,
                                             profile_.max_total_tokens,
                                             std::chrono::duration_cast<std::chrono::milliseconds>(
                                                 std::chrono::steady_clock::now() - run_started)
                                                 .count(),
                                             max_wall_ms, profile_.budget_soft_percent)) {
                const api::TextBlock nudge{BuildBudgetSoftNudgeText()};
                context_.AppendToLast(nudge);
                budget_nudged = true;
            }
        }

        // mid-turn 安全点:先拼好真请求要发的那副工作视图(无损结构压缩 +
        // 保命索,全在 ContextManager;真截了东西的因它自己记进前缀账),
        // projected 就拿这副视图估——口径归一(压缩触发失衡单
        // §二.A):估的和发的是同一副牌,不再走 BuildPressureDryRunView 单独
        // 虚算。旧路的两笔账分家:P1-1 之前拿未压缩全量估(真请求 47k 估出
        // 189k);P1-1 之后虽与工作视图同样去重,但不走保命索,
        // 且量它的尺是"临出门"的保守托底尺——短词密集的工具输出(副作用
        // 工具的重复结果判重不开门,结构压缩收不走)逐词计数能虚出日常尺
        // 两倍,叠加按真实口径标定的 80% 参考线,触发线实际落在真实水位
        // ~25%:用户真机 61.5k/256k(24%)被喊溢出,压完"没有冷区榨不出
        // 收益"空跑收场。
        // 双闸(§二.B):projected 过参考线(§〇.1 用户定案后参考线 = 窗口×
        // 80% − 压缩提示词 4k − 压缩结果预留 8k;AutoCompactTriggerLine 与
        // ContextTracker 的 turn 间触发共用同一只,两路口径不漂移)之外,
        // 真实水位(同一副工作视图按日常尺 EstimateHistoryTokens,与 /context
        // 显示同一把)也须过 kRealOverflowPercent——虚算单独不触发;真实
        // 水位真到线上,该压的仍压。上层回调里可以同步做一次语义压缩
        // (ReplaceHistory 开新 epoch),返回后 epoch 断了就按新史重拼——
        // 发出去的仍是(可能已换短的)那份请求视图。没设回调时只拼视图
        // 不评估——这一步不发出任何请求。窗口未知走上面的兜底,不裸奔。
        ContextWorkingView working_view = context_.BuildWorkingView({window_tokens, token_calibration, static_cast<bool>(wiring.rewrite_tool_results_for_history)});
        if (wiring_.on_context_pressure) {
            // 输出上限纳入 projected 计算(规格根因一):声明了用声明值,
            // unset 用保守估计(kUnsetOutputReserveEstimateTokens)——服务端
            // 默认上限拿不到准数,宁可早压不撞墙。输出预留单独保留:那是
            // 真会占窗口的空间;防"下一轮工具结果再涨"也靠它,不再对整段
            // 历史做倍率虚算(重复结果的去重由工作视图的结构压缩负责)。
            // projected 的输出预留一并吃封顶后的口径,与最终硬闸同一份——
            // 虚算不再拿能力上限虚抬压力。
            std::size_t projected =
                EstimateTextTokensForPreflight(request.system, token_calibration) +
                EstimateHistoryTokensForPreflight(working_view.messages, token_calibration) +
                estimate_output_reserve;
            for (const auto& tool : request.tools) {
                projected += EstimateTextTokensForPreflight(tool.name, token_calibration) +
                             EstimateTextTokensForPreflight(tool.description, token_calibration) +
                             EstimateTextTokensForPreflight(tool.input_schema.dump(), token_calibration);
            }
            // B 闸的真实水位:同一副工作视图,换日常尺(全库统一的
            // EstimateUtf8Tokens 口径,无逐词托底)——projected 那把托底尺
            // 量"最坏情况放不放得下"是对的,量"现在真实用了多少"会把
            // 短词密集的历史虚抬两倍;水位与 /context 同尺,账才对得上。
            // 校准系数同一枚(token 估算校准单):双闸两把尺同乘,谁也不
            // 单独偏科;没接线时 1.0,双闸既有单测的数字一字不动。
            std::size_t working_view_tokens =
                EstimateHistoryTokens(working_view.messages, token_calibration);
            // !adapter_budget 路径下的 B 闸溢出判定须把 system 与工具定义按
            // 同口径日常尺计入,避免 system+tools 较大时 working_view.messages
            // 低于 60% 导致 PreRequest 不触发而紧随其后的 preflight 拒发。
            // working_view_tokens 字段本身维持消息工作视图口径不变。
            std::size_t real_request_tokens =
                working_view_tokens + EstimateUtf8Tokens(request.system, token_calibration);
            for (const auto& tool : request.tools) {
                real_request_tokens += EstimateUtf8Tokens(tool.name, token_calibration) +
                                       EstimateUtf8Tokens(tool.description, token_calibration) +
                                       EstimateUtf8Tokens(tool.input_schema.dump(), token_calibration);
            }
            if (adapter_budget) {
                auto candidate = request;
                candidate.messages = working_view.messages;
                candidate.max_tokens = profile_.max_output_tokens;
                const auto measured = MeasureAdapterModelInput(backend_, candidate);
                if (!measured) return std::unexpected(measured.error());
                if (!*measured) return std::unexpected("tool_batch.adapter_snapshot_unavailable");
                if (!(*measured)->unestimated.refused()) {
                    working_view_tokens = (*measured)->total_tokens();
                    real_request_tokens = working_view_tokens;
                    const auto limit = backend_.GetEffectiveOutputLimit(candidate);
                    const auto reserve = limit.overridden && limit.tokens && *limit.tokens > 0
                                             ? static_cast<std::size_t>(*limit.tokens)
                                             : estimate_output_reserve;
                    projected = working_view_tokens + reserve + kContextPreflightHeadroomTokens;
                } else {
                    // Text compression cannot establish a missing media/signature
                    // policy. The final adapter gate reports that specific cause.
                    projected = 0;
                    working_view_tokens = 0;
                    real_request_tokens = 0;
                }
            }
            const std::size_t projected_line = AutoCompactTriggerLine(window_tokens);
            const std::size_t real_line =
                window_tokens * static_cast<std::size_t>(kRealOverflowPercent) / 100;
            ContextPressure pressure;
            pressure.phase = ContextPressure::Phase::PreRequest;
            pressure.projected_tokens = projected;
            pressure.window_tokens = window_tokens;
            pressure.working_view_tokens = working_view_tokens;
            pressure.working_view_overflow = real_request_tokens >= real_line;
            pressure.projected_overflow = projected >= projected_line &&
                                          (adapter_budget || pressure.working_view_overflow);
            const int epoch_before = context_.cache_epoch();
            wiring_.on_context_pressure(pressure);
            if (context_.cache_epoch() != epoch_before) {
                // 回调里真换了史(midturn compact 走 ReplaceHistory):按新史
                // 重拼工作视图——ReplaceHistory 已清决策台账,重拼从头定形,
                // 与旧时序(压完再 BuildWorkingView)同一副牌。
                working_view = context_.BuildWorkingView({window_tokens, token_calibration, static_cast<bool>(wiring.rewrite_tool_results_for_history)});
            }
        }
        request.messages = working_view.messages;
        const TrimReport& trim_report = working_view.trim;
        // 编码关口(兜底前的主动闸):消息内容上 wire 前统一过一遍清洗,
        // 合法内容零成本原样返回。旧会话档/管道输入/外部文本带进来的
        // 坏串到这里就该被洗掉——四个 wire client 的 dump() 316 兜底
        // 只洗发往网络的拷贝,内存里的坏串留驻会每轮重打日志,这里才是
        // 治本的一刀。
        for (auto& message : request.messages) {
            api::SanitizeMessage(message);
        }
        // §〇.4 拼接规(compact 切分劈开工具原子组单,用户定案 2026-09-09):
        // 压缩产物自成历史头一条消息,请求拼装时收编进 system 之后——不再
        // 并入热区首条 user 消息。收编后 messages 从末轮豁免的 user 轮头起
        // 算,角色交替不受扰,豁免轮与后续消息原样照发。durable history 里
        // 的存档消息原样留存(持久档、/resume、下一次压缩剥旧档都不改形状);
        // 并入式的旧档不认(动它会偷走用户正文),照旧当普通消息发。
        if (auto archive_head = TakeStandaloneArchiveHead(request.messages)) {
            request.system += (request.system.empty() ? std::string() : "\n\n") + *archive_head;
        }
        // 工具结果图片回喂(工具结果图片回喂单):请求副本上把工具图从
        // artifact 落盘重灌成 base64,四家 wire 据此上原生图块。位置有讲
        // 究——必须在 sanitize(洗投影文本)之后、前缀记账(算请求指纹)
        // 之前:同 artifact 灌出的 base64 逐轮一致,指纹不因重灌而断 epoch;
        // durable history 不沾 base64(SanitizeMessage/存档都在副本之外),
        // 会话档案不膨胀。超帽/文件丢了的图自动留在文本降级路,不报错。
        if (!wiring.tool_artifact_dir.empty()) {
            const std::size_t rehydrated_images =
                RehydrateToolResultImages(request, wiring.tool_artifact_dir);
            if (rehydrated_images > 0 && PrefixDebugEnabled()) {
                platform::LogSink::Instance().Debug(
                    "loop", "[tool-image] 重灌 " + std::to_string(rehydrated_images) +
                                " 张工具图随请求上 wire");
            }
        }
        request.max_tokens = profile_.max_output_tokens;  // nullopt = unset,交服务端默认
        // 有损截断发生了(保命索真截了单条巨肥工具结果),显式通报——静默
        // 降级会让用户以为语义压缩已成功,模型其实已经看不到那段原文了。
        if (trim_report.truncated_results && wiring_.on_context_pressure) {
            ContextPressure pressure;
            pressure.phase = ContextPressure::Phase::AfterHardTrim;
            pressure.hard_truncated_results = trim_report.truncated_results;
            pressure.window_tokens = window_tokens;
            wiring_.on_context_pressure(pressure);
        }
        // 有损截断真出手了:下一份请求的工作视图换了形状,前缀记账给它
        // 点名(指纹 diff 只能报 old_message_changed,这里的因更准)。
        if (trim_report.truncated_results) {
            context_.NotePendingEpochBreak("hard_trim");
        }

        // 校准样本的本地账(token 估算校准单),在下方硬闸(应急收窄可能往
        // 尾部消息里注入收尾交代)与样本记录之间递:
        std::size_t calibration_est_tokens = 0;
        std::size_t calibration_request_bytes = 0;

        // token 窗口的最后一道硬闸。预留先经上方的封顶(能力上限不再整份
        // 占坑),回来后仍是“输入估算 + 封顶预留 + 协议余量 > 窗口”的,才
        // 是历史真满——先试应急预留(派工单 §四):当前消息自己装得下就把
        // 本请求的输出上限收窄到一个小而正的值放行,同任务继续跑,并注入
        // 一次收尾交代;应急也装不下(当前消息本身过大)才就地报错。封顶
        // 预留装得下、只是声明上限装不下的,走下面的优雅降级:实发
        // max_tokens 收到 window − 输入 − 协议余量,不进收尾禁令——窗还有
        // 余量,任务照常调工具。尤其是当前单条用户消息本身过大时，摘要压
        // 多少遍也救不了，不能再把同一份请求发给 provider 撞 500。窗口按
        // 上面的有效窗口算(未知落兜底),永不跳过。
        if (!adapter_budget) {
            const std::size_t input_tokens =
                EstimateRequestInputTokensForPreflight(request, token_calibration);
            const std::size_t current_turn_tokens = request.messages.empty()
                                                        ? 0
                                                        : EstimateMessageTokensForPreflight(request.messages.back(),
                                                                                            token_calibration);
            std::size_t output_tokens = estimate_output_reserve;
            // 差距清单 §8.2 第 8 条(单子 §1.18:容量判断采用本次请求实际
            // 生效的输出上限):输出预留读 extra_body 覆盖后的有效值——
            // wire 拼装的 extra_body 尾部合并发生在所有内置字段之后,用户
            // 写在 extra_body 里的输出上限键(anthropic/chat 的 max_tokens、
            // responses 的 max_output_tokens、gemini 的 generationConfig.
            // maxOutputTokens)才是真正出门的值;估在前、放行在后,就是
            // "覆盖前形状过了闸、覆盖后形状撞了墙"。用户手笔不受能力级
            // 封顶(与 ConfigFile 同款例外),降级判定也认同一份——没有
            // 覆盖时预留照旧吃封顶后的 estimate_output_reserve,占坑单
            // §4.1 的帽不因此失效。
            const api::Backend::EffectiveOutputLimit effective_output = backend_.GetEffectiveOutputLimit(request);
            std::size_t declared_output_reserve_for_degrade = declared_output_reserve;
            if (effective_output.overridden && effective_output.tokens.has_value()) {
                output_tokens = static_cast<std::size_t>(*effective_output.tokens);
                declared_output_reserve_for_degrade = output_tokens;
                // 冻结预算快照(V3-REAL-07):覆盖生效,判定预留同步换新值。
                pre_request_budget.final_reserve_tokens = static_cast<std::uint64_t>(output_tokens);
                pre_request_budget.output_limit_overridden = true;
            }
            // 三项账进可观测事件(派工单 §4.4):estimated_input + reserved_
            // output + protocol_margin,判定处当场发,不等问题发生后再翻账。
            const auto emit_preflight = [&](std::size_t used_reserve, bool clamped) {
                platform::LogSink::Instance().Info(
                    "loop", "[context-preflight] estimated_input=" + std::to_string(input_tokens) +
                                " reserved_output=" + std::to_string(used_reserve) +
                                " protocol_margin=" + std::to_string(kContextPreflightHeadroomTokens) +
                                " window=" + std::to_string(window_tokens) +
                                (clamped ? " action=reserve_clamped" : " action=exceeded"));
                ContextPressure pressure;
                pressure.phase = ContextPressure::Phase::PreflightExceeded;
                pressure.estimated_input_tokens = input_tokens;
                pressure.reserved_output_tokens = used_reserve;
                pressure.protocol_headroom_tokens = kContextPreflightHeadroomTokens;
                pressure.window_tokens = window_tokens;
                pressure.reserve_clamped = clamped;
                // trajectory 是当轮/当 run 的边界账，不能依赖宿主是否另接了
                // 长生命周期的压力回调；拒绝分支不会走 model.request.prepared，
                // 因此必须在判定当场独立落。
                if (wiring.boundary_recorder != nullptr) {
                    wiring.boundary_recorder->OnContextPressure(pressure);
                }
                if (wiring_.on_context_pressure) {
                    wiring_.on_context_pressure(pressure);
                }
            };
            if (ExceedsContextWindow(input_tokens, output_tokens, window_tokens)) {
                const std::size_t emergency = EmergencyOutputReserveTokens(window_tokens);
                if (!ExceedsContextWindow(current_turn_tokens, emergency, window_tokens) &&
                    !ExceedsContextWindow(input_tokens, emergency, window_tokens)) {
                    // 应急放行:本请求按小预留发,注入一次收尾交代(已跑命令/
                    // 关键结果/未提交改动/后续建议)——durable handoff 的正文
                    // 由模型产出,同任务续跑而不是叫用户开新会话。
                    request.max_tokens = static_cast<int>(emergency);
                    // 差距清单 §8.2 第 8 条写侧:extra_body 覆盖还在的话,窄值
                    // 只写 Request::max_tokens 出不了门(尾部合并会把宽的覆盖
                    // 值压回去),须写进合并序最后的请求级覆盖位。
                    backend_.ForceMaxOutputTokensOverride(request, static_cast<int>(emergency));
                    output_tokens = emergency;
                    // 冻结预算快照(V3-REAL-07):应急收窄后,容量 Hook 拿同一枚
                    // 收窄值判定——不再把收窄前的旧预留递给 Hook,把 loop 已
                    // 放行的收尾请求拦在最后一道闸外。
                    pre_request_budget.final_reserve_tokens = static_cast<std::uint64_t>(emergency);
                    pre_request_budget.output_limit_overridden = true;
                    emit_preflight(output_tokens, /*clamped=*/true);
                    if (!context_wrapup_nudged) {
                        const api::TextBlock nudge{BuildContextWrapupNudgeText(emergency)};
                        context_.AppendToLast(nudge);
                        if (!request.messages.empty()) {
                            request.messages.back().content.push_back(nudge);
                        }
                        context_wrapup_nudged = true;
                    }
                } else {
                    emit_preflight(output_tokens, /*clamped=*/false);
                    const bool current_turn_alone_overflows =
                        ExceedsContextWindow(current_turn_tokens, emergency, window_tokens);
                    return std::unexpected(
                        "上下文预检未通过:输入约 " + std::to_string(input_tokens) + " token + 输出预留 " +
                        std::to_string(output_tokens) + " + 协议余量 " +
                        std::to_string(kContextPreflightHeadroomTokens) +
                        "，超过窗口 " + std::to_string(window_tokens) +
                        (current_turn_alone_overflows
                             ? "。当前消息本身已装不下，压缩旧历史也无济于事；请缩短输入或调低输出上限。"
                             : "。自动压缩后仍装不下；请开新会话、缩短输入，或调低输出上限。") +
                        " 现场不丢:已完成的工具结果与最后检查点已随任务保留,可据此续派同一任务。");
                }
            } else if (ExceedsContextWindow(input_tokens, declared_output_reserve_for_degrade, window_tokens)) {
                // 实发 max_tokens 优雅降级(§4.1 另账):输入 + 声明上限超窗
                // 而输入 + 封顶预留不超——能力上限是"最多能给",不是"每次
                // 都要留足"。实发值收到 window − 输入 − 协议余量;下限自守
                //(封顶预留装得下 ⇒ 余量 ≥ 帽 ≥ 8k,再低只可能出现在上面
                // 的应急支)。不进收尾禁令、不发 PreflightExceeded——历史
                // 没满,模型照常调工具;降级事实走日志,不进轨迹的应急账。
                // extra_body 覆盖存在时降级判定认覆盖值(差距清单 §8.2 第 8
                // 条):覆盖装得下就不降,降了窄值也照写侧规矩穿覆盖出门。
                const std::size_t degraded = window_tokens - input_tokens - kContextPreflightHeadroomTokens;
                request.max_tokens = static_cast<int>(degraded);
                backend_.ForceMaxOutputTokensOverride(request, static_cast<int>(degraded));
                // 冻结预算快照(V3-REAL-07):实发限额降到 degraded,判定预留
                // 不动(放行判定本就按封顶预留做的);Hook 侧看得到两枚值各
                // 是什么,不再混一个数。
                platform::LogSink::Instance().Info(
                    "loop", "[context-preflight] estimated_input=" + std::to_string(input_tokens) +
                                " declared_output=" + std::to_string(declared_output_reserve) +
                                " protocol_margin=" + std::to_string(kContextPreflightHeadroomTokens) +
                                " window=" + std::to_string(window_tokens) +
                                " action=max_tokens_degraded to=" + std::to_string(degraded));
                // T11-E:降档裁决只发边界记录器(v3 落 context.pressure.
                // recorded 的 max_tokens_degraded;v2 桥按 phase 过滤丢弃,
                // 老账形状不变),不进宿主压力回调(UI/闸门行为不变)。
                if (wiring.boundary_recorder != nullptr) {
                    ContextPressure degraded_pressure;
                    degraded_pressure.phase = ContextPressure::Phase::PreflightDegraded;
                    degraded_pressure.estimated_input_tokens = input_tokens;
                    degraded_pressure.reserved_output_tokens = declared_output_reserve_for_degrade;
                    degraded_pressure.protocol_headroom_tokens = kContextPreflightHeadroomTokens;
                    degraded_pressure.window_tokens = window_tokens;
                    wiring.boundary_recorder->OnContextPressure(degraded_pressure);
                }
            }
        }

        // LuaHook 单 P0-B:PreRequest 中间件(§4.36)。请求已定形(预检/应急
        // 收窄完),按冻结快照跑 mutate→estimate→capacity;估算与容量都是
        // 注册池里的获选实现(内置 required 槽位或用户同名替换),引擎不另
        // 留绕开 hook 的估算路径。没配回调一处不调,行为与从前逐字节一致;
        // 拦下即整步明败(与预检未通过同款收口),mutate 采用改写时报
        // reprepare——本批不重建请求,明拦不暗发。
        std::optional<api::ModelInputSnapshot> adapter_input_snapshot;
        if (wiring.rewrite_tool_results_for_history) {
            auto measured = MeasureAdapterModelInput(backend_, request);
            if (!measured) return std::unexpected(measured.error());
            if (*measured) {
                const auto& unestimated = (**measured).unestimated;
                if (unestimated.refused()) {
                    // 安全诊断(QQBot 静默失败单 P0 刀一):适配器协议、触发
                    // 字段路径、块类型、预算策略名、计数——不记字段值、原始
                    // wire 或正文。日志与错误串同源,现场只读排查不再翻 JSONL。
                    platform::LogSink::Instance().Warn(
                        "loop", "[context-unestimated] wire=" + agent.profile_.prompt_sections.wire +
                                    " policy=adapter_bytes_div4 " + unestimated.Summary() +
                                    " messages=" + std::to_string(request.messages.size()) +
                                    " step=" + std::to_string(step_index));
                    return std::unexpected(
                        "context.unestimated_media_or_reasoning: explicit budget policy required (wire=" +
                        agent.profile_.prompt_sections.wire + " " + unestimated.Summary() +
                        ")。本轮请求含无法按文本预算的内容(图片等媒体或加密思考),已拦下未发往模型;"
                        "请改发纯文字内容;确需发送,请为该类内容配置明确的预算策略。");
                }
                const auto tokens = (**measured).total_tokens();
                const auto limit = backend_.GetEffectiveOutputLimit(request);
                const auto reserve = limit.overridden && limit.tokens && *limit.tokens > 0
                                         ? static_cast<std::size_t>(*limit.tokens)
                                         : estimate_output_reserve;
                if (ExceedsContextWindow(tokens, reserve, window_tokens)) {
                    return std::unexpected(
                        "context.adapter_input_exceeds_capacity: final UTF-8 bytes/4 input + output + margin"
                        " (step=" + std::to_string(step_index) +
                        " input_tokens=" + std::to_string(tokens) +
                        " messages=" + std::to_string(request.messages.size()) +
                        " output_reserve=" + std::to_string(reserve) +
                        " margin=" + std::to_string(kContextPreflightHeadroomTokens) +
                        " window=" + std::to_string(window_tokens) + ")");
                }
                const std::size_t declared_for_degrade =
                    limit.overridden && limit.tokens && *limit.tokens > 0
                        ? static_cast<std::size_t>(*limit.tokens)
                        : declared_output_reserve;
                if (ExceedsContextWindow(tokens, declared_for_degrade, window_tokens)) {
                    const std::size_t degraded = window_tokens - tokens - kContextPreflightHeadroomTokens;
                    request.max_tokens = static_cast<int>(degraded);
                    backend_.ForceMaxOutputTokensOverride(request, static_cast<int>(degraded));
                }
                // 冻结预算快照(V3-REAL-07):adapter 路的判定预留与最终硬闸
                // 同一枚(覆盖值优先,缺省吃封顶预留),Hook 与硬闸不再各拿
                // 各的账。
                pre_request_budget.final_reserve_tokens = static_cast<std::uint64_t>(reserve);
                if (limit.overridden) {
                    pre_request_budget.output_limit_overridden = true;
                }
                pre_request_budget.model_input_snapshot_scope = (**measured).snapshot.scope;
                pre_request_budget.output_limit_scope = (**measured).snapshot.output_limit_scope;
                adapter_input_snapshot = std::move((**measured).snapshot);
            }
        }
        // 实发生效的输出上限(冻结预算快照的最后一笔):请求已定形,降级/
        // 应急/覆盖全落在 request 上,这里取的就是真出门的值;unset(0)如实。
        {
            const api::Backend::EffectiveOutputLimit final_limit = backend_.GetEffectiveOutputLimit(request);
            if (final_limit.tokens.has_value() && *final_limit.tokens > 0) {
                pre_request_budget.effective_output_limit_tokens =
                    static_cast<std::uint64_t>(*final_limit.tokens);
            }
        }
        // 预算快照就此冻结(V3-REAL-07):Hook、请求边界记账与 /context 展示
        // 从同一对象取数——Agent 运行态留一份,/context 不再拿配置现算冒充
        // 最近请求(V3-REAL-08)。
        agent.last_request_budget_ = pre_request_budget;
        agent.last_request_budget_set_ = true;
        if (wiring.on_pre_request_hooks) {
            const nlohmann::json frozen_snapshot = adapter_input_snapshot
                                                       ? adapter_input_snapshot->input
                                                       : runtime::BuildRequestSnapshotJson(request);
            const std::string pre_request_blocked = wiring.on_pre_request_hooks(
                step_id, wiring.turn_id, frozen_snapshot, pre_request_budget);
            if (!pre_request_blocked.empty()) {
                return std::unexpected(pre_request_blocked);
            }
        }

        // 校准样本的本地账(token 估算校准单):请求已定形(应急收窄的收尾
        // 交代并入、图片重灌完),上 wire 前现算。口径两条:估算走默认尺
        // (不乘 token_calibration——系数的锚是默认尺,乘过再量就自我追尾);
        // 字节按 system + messages + 工具定义的文本字节累,与实报完整输入
        // (TotalInputTokens)同一份 prompt 对账。
        if (wiring.token_calibrator != nullptr && !adapter_budget) {
            calibration_est_tokens =
                EstimateUtf8Tokens(request.system) + EstimateHistoryTokens(request.messages);
            calibration_request_bytes = request.system.size() + EstimateHistoryBytes(request.messages);
            for (const auto& tool : request.tools) {
                const std::string schema_dump = tool.input_schema.dump();
                calibration_est_tokens += EstimateUtf8Tokens(tool.name) +
                                          EstimateUtf8Tokens(tool.description) +
                                          EstimateUtf8Tokens(schema_dump);
                calibration_request_bytes +=
                    tool.name.size() + tool.description.size() + schema_dump.size();
            }
        }

        // 前缀记账:与上一份请求比追加律。断了就开新 cache epoch,并点名
        // 断因——loop 自己知道的因(compact/hard trim)比指纹反推的准,
        // 优先用它;没有显式因就按 diff 点名(model/system/tools/旧消息)。
        // epoch 断不是失败,无名无姓地断才是失败(agent/prefix.hpp)。
        // 诊断模式(LUBANCODE_DEBUG_PREFIX)才把请求按 wire 序列化一份
        // 递进去量公共前缀字节;常态传 nullptr,不做全序列化。
        {
            std::string wire_dump;
            const std::string* wire_dump_ptr = nullptr;
            if (PrefixDebugEnabled()) {
                wire_dump = backend_.SerializeForDiagnostics(request);
                if (!wire_dump.empty()) {
                    wire_dump_ptr = &wire_dump;
                }
            }
            step_prefix_account = context_.AccountRequest(request, wire_dump_ptr);
            step_prefix_append_only = step_prefix_account.append_only;
            step_epoch_break_reason = step_prefix_account.break_reason;
            if (step_prefix_account.had_previous && PrefixDebugEnabled()) {
                // 诊断行:只带断因/位置/条数,不带任何正文与 hash 以外的东西。
                std::string prefix_diag = "[prefix] epoch " + std::to_string(step_prefix_account.cache_epoch) +
                                          " step " + std::to_string(step_index) + " append_only=" +
                                          (step_prefix_append_only ? "true" : "false");
                if (!step_prefix_append_only) {
                    prefix_diag += " reason=" + step_epoch_break_reason +
                                   " old_message_changed_at=" +
                                   std::to_string(step_prefix_account.old_message_changed_at);
                }
                prefix_diag += " appended_messages=" + std::to_string(step_prefix_account.appended_messages) +
                               " stable_prefix=" + std::to_string(step_prefix_account.stable_prefix_messages) +
                               "/" + std::to_string(step_prefix_account.total_messages) +
                               " system_hash=" + step_prefix_account.system_hash.substr(0, 8) +
                               " tools_hash=" + step_prefix_account.tools_hash.substr(0, 8);
                if (step_prefix_account.wire_common_prefix_bytes >= 0) {
                    prefix_diag += " wire_common_prefix_bytes=" +
                                   std::to_string(step_prefix_account.wire_common_prefix_bytes);
                }
                platform::LogSink::Instance().Debug("loop", prefix_diag);
            }
            if (ImageDebugEnabled()) {
                const auto& img_stats = context_.last_image_stats();
                if (img_stats.cached_images > 0 || img_stats.current_attached_images > 0 ||
                    img_stats.transmitted_images > 0 || img_stats.omitted_history_images > 0) {
                    platform::LogSink::Instance().Debug("image", FormatImageDebugStats(img_stats));
                }
            }
        }

        // ---- 任务级 turn 预算门(turn 预算单 P0-1/§3.2):请求发出前的原子准入 ----
        // 预留、发出、完成三步分开:先占一枚 permit(拒绝即按任务 turn 预算
        // 耗尽收场,请求不发);durable 请求边界写失败且请求未发则归还名额;
        // 边界落稳才 commit(reserved->attempted,从此 API 错/流断/取消都
        // 保留这笔账,设计单 §6.4);完整 assistant 入 history 后另记 completed。
        // backend 肚里的连接重试不回到这层,不重复扣 turn。没装门的会话
        // 一处不调,行为与从前一字不差。
        std::optional<ModelTurnPermit> turn_permit;
        if (wiring.turn_budget != nullptr && wiring.turn_budget->armed()) {
            const auto reserved_permit = wiring.turn_budget->try_reserve();
            if (!reserved_permit.has_value()) {
                // denied:不发请求。history 里留着到限为止的全部来回(上一拍
                // 的工具结果已照常落账),部分结果由调用方按 TurnLimitExhausted
                // 收口带走——不得冒充已有最终结论(设计单 §7.2)。
                RunOutcome outcome{false, false, false, last_stop_reason, steps_used};
                outcome.output_budget = budget_report;
                outcome.hit_turn_limit = true;
                return outcome;
            }
            turn_permit = *reserved_permit;
        }

        // 轨迹边界(P0-2)与 Token 账本 A1 的 prepared/sent 记账已并入下方
        // 恢复环(监督器单 P0-1):每枚尝试各记一笔——本层不再重复落账,
        // 预算 permit 的归还/提交同样跟环内的各尝试走(见环内注释)。
        std::string trajectory_request_id;
        bool turn_committed = false;  // 首枚尝试已提交预算,重试趟跳过(不靠状态机拒绝判)
        int committed_turn_index = 0;  // 首枚尝试 commit 拿到的 task_turn_index(重试趟复用,§11.1)

        // ---- 请求级恢复(监督器单 P0-1):尝试环 --------------------------------
        // 半截流永不落地:每次尝试重置 assembler 与显示闸,只有 send_stream
        // 归队且流无错的那份才往下走 BuildMessage(单子 §8.1 原子提交)。可
        // 安全重发的错(Network/408/429/502/503/504)按阶梯退避后从同一
        // history 提交边界原样重发——幂等;已提交的 ToolResult 不在重发范围,
        // 绝不重跑工具。用户取消与不可重试错误立即收口,退避等待中也可打断。
        // 主路与子路共用这一环:两路都经 AgentLoop::Run,不在 AgentTool 里
        // 另抄私货(单子 §8.2)。
        const bool lenient_tool_input = agent.profile_.lenient_tool_input;
        api::MessageAssembler assembler{lenient_tool_input};
        bool stream_error = false;
        std::string stream_error_message;
        std::string stream_error_code;
        // 模型输出图片(ccmoon 巡检单 P0):落盘成功的引用块按到达序攒着,
        // 流收口后并进 assistant 消息;同一 item id 只落一回(重复终帧——
        // output_item.done 与 response.completed 各到一次——只算头一回)。
        std::vector<api::ModelImageBlock> model_images;
        std::vector<std::string> landed_image_ids;
        // MessageStart 的身份(request id/model)单记一笔:usage 报告要带
        // 它,哪一步是哪个请求才有账可查(前缀缓存守恒单第一期)。
        std::string stream_request_id;
        std::string stream_model;
        const auto provider_response_identity = [&]() -> const std::string& {
            return assembler.provider_response_id() ? *assembler.provider_response_id() : stream_request_id;
        };
        // wire 边界闸门(宽窄转换异常单):中转把多字节序列劈在 delta 边界
        // 时,半截尾巴扣在闸内、下一块拼齐再放行——显示层永远只见完整合法
        // 的 UTF-8。history 侧 assembler 攒的是原始拼接(劈半自愈),不走
        // 闸;流收口后统一 Flush,残尾按 U+FFFD 放完。
        platform::Utf8DeltaGate text_delta_gate;
        platform::Utf8DeltaGate thinking_delta_gate;
        // 轨迹请求 id 与恢复账:每枚尝试各自重置(尝试内记 prepared/sent)。
        // trajectory_request_id 复用外层(轨迹边界 P0-2/A1)那枚声明——
        // 恢复环每趟 clear() 后由各尝试的 prepared 重新赋值,不再重声明。
        const std::string history_commit_hash = api::HistoryCommitHashOf(request);
        bool trajectory_write_failed = false;
        int recovery_attempts_used = 0;
        std::chrono::milliseconds recovery_elapsed{0};
        api::RequestRecoveryHooks recovery_hooks;
        recovery_hooks.wait_backoff = wiring.wait_request_backoff;
        recovery_hooks.on_attempt = [&wiring, &recovery_attempts_used, &recovery_elapsed](
                                        const api::ModelRequestAttempt& recovery_attempt,
                                        api::RequestAttemptPhase phase) {
            recovery_elapsed = recovery_attempt.elapsed;
            if (phase == api::RequestAttemptPhase::Started) {
                ++recovery_attempts_used;
            }
            if (wiring.on_request_attempt) {
                wiring.on_request_attempt(recovery_attempt, phase);
            }
        };
        const auto step_api_started = std::chrono::steady_clock::now();
        const auto build_usage_report = [&](bool succeeded) {
            api::UsageReport report;
            report.usage = assembler.usage();
            report.step_index = step_index;
            report.provider_response_id = provider_response_identity();
            report.model = stream_model;
            report.cache_epoch = step_prefix_account.cache_epoch;
            report.epoch_break_reason = step_epoch_break_reason;
            report.prefix_append_only = step_prefix_append_only;
            // provider 明报位(Token 账本单 A0):wire 见过 usage 帧才算,
            // 明报全零也是真,没报不许拿 0 冒充。缓存读/写明报位分开(C2):
            // 只报写入不能证明读取为零,两位各自随报告传递。
            report.reported_by_provider = assembler.usage_seen();
            report.cache_read_reported_by_provider = assembler.cache_read_seen();
            report.cache_creation_reported_by_provider = assembler.cache_creation_seen();
            report.usage_anomaly = assembler.usage_anomaly();
            // 每请求缓存诊断账(问题 9):本地前缀视角全量带出——epoch 首请
            // 求、system/tools/稳定前缀指纹与长度、wire 公共前缀字节(诊断
            // 模式才有,-1 = 不可得)。只留短 hash 与长度,不落正文。
            report.epoch_first_request = !step_prefix_account.had_previous;
            report.system_hash = step_prefix_account.system_hash;
            report.tools_hash = step_prefix_account.tools_hash;
            report.prefix_hash = step_prefix_account.prefix_hash;
            report.stable_prefix_messages = step_prefix_account.stable_prefix_messages;
            report.total_messages = step_prefix_account.total_messages;
            report.wire_common_prefix_bytes = step_prefix_account.wire_common_prefix_bytes;
            // 四层生命周期单 P1:Step 身份/尝试/耗时随 usage 流水带出——
            // StepUsageRecord 据此逐笔记账(attempts 用恢复环的 Started 计数,
            // 首尝试即 1;api_duration 从首枚尝试发出到此刻的墙钟)。
            report.step_id = step_id;
            report.turn_id = wiring.turn_id;
            report.attempts = recovery_attempts_used;
            report.api_duration_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                       step_api_started)
                    .count();
            report.stop_reason = succeeded ? assembler.stop_reason() : std::string{};
            report.usage_observation = assembler.usage_observation();
            report.trajectory_request_id = trajectory_request_id;
            report.request_purpose = accounting::PurposeName(agent.profile_.purpose);
            report.attempt_succeeded = succeeded;
            return report;
        };
        // 一次尝试:重置局部 -> 轨迹 prepared/sent -> 发流 -> 放闸尾巴。
        const auto run_one_attempt = [&](api::ModelRequestAttempt& recovery_attempt)
                                          -> std::expected<void, api::Error> {
            assembler = api::MessageAssembler{lenient_tool_input};
            stream_error = false;
            stream_error_message.clear();
            stream_error_code.clear();
            model_images.clear();
            landed_image_ids.clear();
            stream_request_id.clear();
            stream_model.clear();
            text_delta_gate = platform::Utf8DeltaGate{};
            thinking_delta_gate = platform::Utf8DeltaGate{};
            trajectory_request_id.clear();
            recovery_attempt.history_commit_hash = history_commit_hash;
            // 轨迹边界(P0-2):request prepared 记不住就不发模型(§7.4 耐久
            // 栅栏);落稳随即记 sent。没接轨迹的会话一字不加。写失败按 Api
            // 类错误退出尝试环(不可重发),环外按老文案收口。
            if (wiring.boundary_recorder != nullptr) {
                RequestPreparedContext prepared_ctx;
                prepared_ctx.purpose = agent.profile_.purpose;
                prepared_ctx.producer_step_id = step_id;
                if (request_prompt_manifest.has_value()) {
                    prepared_ctx.has_prompt_manifest = true;
                    prepared_ctx.prompt_manifest = *request_prompt_manifest;
                }
                prepared_ctx.has_prefix_account = true;
                prepared_ctx.system_hash = step_prefix_account.system_hash;
                prepared_ctx.tools_hash = step_prefix_account.tools_hash;
                prepared_ctx.cache_epoch = step_prefix_account.cache_epoch;
                prepared_ctx.prefix_append_only = step_prefix_account.append_only;
                // 前缀缓存守恒单 §五 D:断因随账(空 = 本步没断),v3 请求账
                // 的 prefixAccount 块从这带走,不再只留内存统计。
                prepared_ctx.epoch_break_reason = step_prefix_account.break_reason;
                // 差距清单 §8.2 第 7 条:内部消息序 -> wire 元素序的拍平
                // 对照随请求快照递给边界账(四家真后端提供,桩后端 nullopt),
                // v3 账 prepared 事件的 inputMessageRefs 对 wire 消息序靠它。
                prepared_ctx.wire_message_map = backend_.BuildWireMessageMap(request);
                prepared_ctx.model_input_snapshot = adapter_input_snapshot;
                trajectory_request_id = wiring.boundary_recorder->OnRequestPrepared(request, prepared_ctx);
                if (trajectory_request_id.empty()) {
                    // 轨迹账写盘失败,本枚请求不出门:归还预算 permit 名额
                    //(attempted 不加,turn 预算单 §6.4),退出尝试环不重试。
                    if (turn_permit.has_value() && wiring.turn_budget->abort_before_send) {
                        wiring.turn_budget->abort_before_send(*turn_permit);
                        turn_permit.reset();
                    }
                    trajectory_write_failed = true;
                    return std::unexpected(api::Error{api::ErrorKind::Api, "trajectory write failed", 0});
                }
                // 异步工具 P2:请求账已发号落稳,为本次选中的投递落
                // tool.delivery.prepared(每次发送尝试一条;重试新 requestId
                // 另立条目,P1 定案 5)。没装规划器/本次无投递是空操作。
                if (wiring.delivery_planner != nullptr) {
                    wiring.delivery_planner->NoteRequestPrepared(trajectory_request_id);
                }
            }
            if (wiring_.on_model_send_gate) {
                std::expected<void, std::string> admission;
                bool gate_threw = false;
                // Only the host gate call belongs to this catch. Recorder,
                // budget and error construction failures keep their own path.
                try {
                    admission = wiring_.on_model_send_gate(request, recovery_attempt);
                } catch (...) {
                    gate_threw = true;
                }
                const bool cancelled_before_send = cancel != nullptr && cancel->load();
                if (cancelled_before_send || gate_threw || !admission.has_value()) {
                    if (turn_permit.has_value() && !turn_committed &&
                        wiring.turn_budget->abort_before_send) {
                        wiring.turn_budget->abort_before_send(*turn_permit);
                        turn_permit.reset();
                    }
                    if (cancelled_before_send) {
                        return std::unexpected(api::Error{api::ErrorKind::Cancelled,
                                                          "请求发送前被取消", 0});
                    }
                    const char* code = gate_threw ? "model.send.gate_exception" : "model.send.denied";
                    return std::unexpected(api::Error{api::ErrorKind::Api, code, 0, code});
                }
            }
            // permit 从"占额"翻"已发"(reserved-=1,attempted+=1,turn 预算单
            // §3.2)——与轨迹解耦:没接 boundary_recorder 的会话照样提交(纯预
            // 算门单测即此形状);只在本请求首枚尝试提交,恢复重试不重复扣
            // turn(与 backend 肚内重试同口径)。提交不上按本地账错退出尝试环。
            // P1-1:commit 提到 sent 之前——sent 是"真的发出去"的事实,提交
            // 失败(本地账错)时不再先记一笔 sent 糊账;task_turn_index 也随
            // commit 返回,正好随 sent 边界交轨迹(§11.1)。
            if (turn_permit.has_value() && !turn_committed && wiring.turn_budget->commit_sent) {
                auto committed = wiring.turn_budget->commit_sent(*turn_permit);
                if (!committed.has_value()) {
                    turn_permit.reset();
                    return std::unexpected(api::Error{api::ErrorKind::Api,
                                                      "turn budget commit failed", 0});
                }
                turn_committed = true;
                committed_turn_index = *committed;
                // 不 reset permit:留到 assistant 入 history 后 mark_completed
                // 用(Turn 单 §3.2 三步账);重试趟由上面的旗子跳过,不重复扣。
            }
            if (wiring.boundary_recorder != nullptr && !trajectory_request_id.empty()) {
                bool sent_recorded = false;
                if (turn_committed) {
                    // 任务 turn 账随发随记(§11.1):started 边界带 index/limit/
                    // input round,收口三态(completed/failed/cancelled)由实现
                    // 侧按 request_id 对回这枚 turn。
                    sent_recorded = wiring.boundary_recorder->OnRequestSentWithTurn(
                        trajectory_request_id, committed_turn_index,
                        turn_permit.has_value() ? turn_permit->limit : 0, wiring.input_round_index);
                } else {
                    sent_recorded = wiring.boundary_recorder->OnRequestSent(trajectory_request_id);
                }
                if (!sent_recorded) {
                    // 发送前写账硬闸(失败与恢复单 P1-C/FA-03):sent 这笔本地
                    // 账没写稳,backend 不得被调用。按本地存储故障退出尝试环
                    //(Api 类不重试,不当 Network 错继续发),归还预算 permit
                    // 名额(attempted 未 commit,不加)。
                    if (turn_permit.has_value() && !turn_committed &&
                        wiring.turn_budget->abort_before_send) {
                        wiring.turn_budget->abort_before_send(*turn_permit);
                        turn_permit.reset();
                    }
                    trajectory_write_failed = true;
                    return std::unexpected(api::Error{api::ErrorKind::Api, "trajectory write failed", 0});
                }
            }
            const std::size_t thinking_bytes_at_attempt_start = budget_report.thinking_bytes;
            std::string thinking_tail_at_attempt_start = budget_report.thinking_tail;
            const auto usage_context = [&] {
                return runtime::UsageAttemptContext{trajectory_request_id,
                    assembler.provider_response_id() ? std::string_view(*assembler.provider_response_id()) : std::string_view(stream_request_id),
                    request.model, step_id, wiring.turn_id, accounting::PurposeName(agent.profile_.purpose), step_prefix_account.cache_epoch,
                    assembler.usage_seen(),
                    wiring.boundary_recorder ? wiring.boundary_recorder->UsageSourceSessionId() : std::string_view{},
                    wiring.boundary_recorder ? wiring.boundary_recorder->UsageSourceRunId() : std::string_view{}};
            };
            struct UnwoundUsage {
                api::MessageAssembler& assembler;
                runtime::TurnEventAdapter* events;
                LoopBoundaryRecorder* recorder;
                const std::string& request_id;
                const decltype(usage_context)& make_context;
                bool retired = false;
                ~UnwoundUsage() noexcept {
                    const auto& usage = assembler.usage();
                    const bool legacy_numbers = usage.input_tokens != 0 || usage.output_tokens != 0 ||
                        usage.cache_read_tokens != 0 || usage.cache_creation_tokens != 0 || usage.output_reasoning_tokens != 0;
                    if (retired ||
                        (!assembler.usage_seen() && !assembler.provider_response_id() && !legacy_numbers)) return;
                    try {
                        if (events) events->OnUsageFacts(assembler.usage(),
                            assembler.usage_observation() ? &*assembler.usage_observation() : nullptr, false, true, make_context());
                    } catch (...) {
                        // An observer must not replace the original transport
                        // exception. The SDK owner admits fixed-size facts only.
                    }
                    try {
                        if (recorder && !request_id.empty()) recorder->OnUsageObservation(request_id, assembler.usage(),
                            assembler.usage_observation() ? &*assembler.usage_observation() : nullptr,
                            assembler.usage_seen(), make_context().provider_response_id, true);
                    } catch (...) { /* Preserve the original transport exception. */ }
                }
            } unwound_usage{assembler, wiring.events, wiring.boundary_recorder, trajectory_request_id, usage_context};
            const auto attempt_result = backend_.send_stream(
                request,
                [&](const api::StreamEvent& event) {
                if (!recovery_attempt.saw_stream_event) {
                    recovery_attempt.saw_stream_event = true;  // 首枚流事件旁证
                    recovery_attempt.saw_headers = true;
                }
                assembler.Feed(event);
                std::visit(
                    [&](const auto& e) {
                        using T = std::decay_t<decltype(e)>;
                        if constexpr (std::is_same_v<T, api::MessageStart>) {
                            stream_request_id = e.id;
                            stream_model = e.model;
                            // 轨迹边(轨迹 v3 §4.43):响应开始——v3 桥预留
                            // messageId 并落 model.response.started。v2 桥与
                            // 未接线会话 no-op,零行为。
                            if (wiring.boundary_recorder != nullptr &&
                                !trajectory_request_id.empty()) {
                                wiring.boundary_recorder->OnResponseStarted(
                                    trajectory_request_id);
                            }
                        } else if constexpr (std::is_same_v<T, api::TextDelta>) {
                            if (wiring.events != nullptr ||
                                wiring.boundary_recorder != nullptr) {
                                const std::string gated = text_delta_gate.Feed(e.text);
                                if (!gated.empty()) {
                                    if (wiring.events != nullptr) {
                                        wiring.events->OnTextDelta(gated);
                                    }
                                    // 轨迹边(轨迹 v3 §4.43):正文片段进账
                                    //(v3 桥攒批落 model.response.delta)。
                                    if (wiring.boundary_recorder != nullptr &&
                                        !trajectory_request_id.empty()) {
                                        wiring.boundary_recorder->OnStreamDelta(
                                            trajectory_request_id, "text", gated);
                                    }
                                }
                            }
                        } else if constexpr (std::is_same_v<T, api::ThinkingDelta>) {
                            // 输出预算活账:思考字节与末段摘要(检查点证据,
                            // 截尾保留,不整段攒)。与回调分发同一处,流到即记。
                            budget_report.thinking_bytes += e.text.size();
                            budget_report.thinking_tail += e.text;
                            if (budget_report.thinking_tail.size() > 512) {
                                std::size_t start = budget_report.thinking_tail.size() - 512;
                                // 截尾不劈半个字:起点落在 UTF-8 续字节上就
                                // 推到下一个字符边界。
                                while (start < budget_report.thinking_tail.size() &&
                                       (static_cast<unsigned char>(budget_report.thinking_tail[start]) & 0xC0) ==
                                           0x80) {
                                    ++start;
                                }
                                budget_report.thinking_tail.erase(0, start);
                            }
                            if (wiring.events != nullptr ||
                                wiring.boundary_recorder != nullptr) {
                                const std::string gated = thinking_delta_gate.Feed(e.text);
                                if (!gated.empty()) {
                                    if (wiring.events != nullptr) {
                                        wiring.events->OnThinkingDelta(gated);
                                    }
                                    // 轨迹边(轨迹 v3 §4.43):思考片段进账。
                                    if (wiring.boundary_recorder != nullptr &&
                                        !trajectory_request_id.empty()) {
                                        wiring.boundary_recorder->OnStreamDelta(
                                            trajectory_request_id, "reasoning", gated);
                                    }
                                }
                            }
                        } else if constexpr (std::is_same_v<T, api::StreamError>) {
                            stream_error = true;
                            stream_error_message = e.message;
                            stream_error_code = e.code;
                        } else if constexpr (std::is_same_v<T, api::ImageOutput>) {
                            // 图片正文到站(Responses 的 image_generation_call。
                            // result):base64 只走到这里为止——落盘口还引用,
                            // 引用入历史,正文用完即弃,不进 assembler/session。
                            if (std::find(landed_image_ids.begin(), landed_image_ids.end(), e.id) !=
                                landed_image_ids.end()) {
                                return;  // 重复终帧:同 id 只落一回
                            }
                            if (stream_error) {
                                return;  // 已有错在身,别再落新盘
                            }
                            const auto close_image_card = [&](bool ok, const std::string& summary) {
                                if (wiring.events != nullptr) {
                                    wiring.events->OnBuiltinToolDone(e.id, "image_generation",
                                                                     nlohmann::json::object(), summary, !ok);
                                }
                            };
                            if (!wiring.on_model_image) {
                                stream_error = true;
                                stream_error_message = "服务端返回了图片,但本会话未接线图片落盘,结果未保存";
                                close_image_card(false, stream_error_message);
                                return;
                            }
                            const auto landing = wiring.on_model_image(e);
                            if (!landing.has_value()) {
                                stream_error = true;
                                stream_error_message = "图片未保存: " + landing.error();
                                close_image_card(false, stream_error_message);
                                return;
                            }
                            landed_image_ids.push_back(e.id);
                            model_images.push_back(std::move(landing->block));
                            {
                                const api::ModelImageBlock& block = model_images.back();
                                std::string meta;
                                if (block.width > 0 || block.height > 0) {
                                    meta += " " + std::to_string(block.width) + "x" + std::to_string(block.height);
                                }
                                close_image_card(true, "已保存 " + landing->display_path + meta);
                            }
                        } else if constexpr (std::is_same_v<T, api::BuiltinToolStart>) {
                            if (wiring.events != nullptr) {
                                wiring.events->OnBuiltinToolStart(e.id, e.name, e.input);
                            }
                        } else if constexpr (std::is_same_v<T, api::BuiltinToolDone>) {
                            if (wiring.events != nullptr) {
                                wiring.events->OnBuiltinToolDone(e.id, e.name, e.input, e.summary, e.is_error);
                            }
                        } else if constexpr (std::is_same_v<T, api::ServerToolUseStart>) {
                            // 服务端工具搜索(动态工具 P3):provider 执行的搜索,
                            // 复用服务端内置工具的显示卡——只画轨迹,绝不在本地
                            // 执行。入参还在后头的增量里,这里先起卡。
                            if (wiring.events != nullptr) {
                                wiring.events->OnBuiltinToolStart(e.id, e.name, nlohmann::json::object());
                            }
                        } else if constexpr (std::is_same_v<T, api::ServerToolResult>) {
                            if (wiring.events != nullptr) {
                                wiring.events->OnBuiltinToolDone(e.tool_use_id, "tool_search",
                                                                 nlohmann::json::object(),
                                                                 ServerToolSearchSummary(e.content),
                                                                 ServerToolSearchFailed(e.content));
                            }
                        } else if constexpr (std::is_same_v<T, api::ContentBlockDone>) {
                            // 异步工具 P2·流式提前档(单 §7 后期提速):单枚
                            // call item 完整——call_id 定型、参数 JSON 收齐
                            //(assembler 在 Feed 里刚收完尾,completed_tool_
                            // uses 只收完整块;半截 delta/call_id 未定的块
                            // 到不了这)——即问批次闸门可不可以提前派发。
                            // JSON delta 半截不开跑;重复终帧由闸门按 call
                            // id 幂等去重,只派发一次。流中断而工具已执行的
                            // 恢复归协调器账面(dispatched 无终态 → unknown_
                            // hold,不盲重跑)。
                            if (wiring.tool_batch_gate != nullptr &&
                                wiring.tool_batch_gate->admission_mode() == JobAdmissionMode::Legacy &&
                                !e.tool_use_id.empty()) {
                                for (const api::ToolUseBlock& completed : assembler.completed_tool_uses()) {
                                    if (completed.id != e.tool_use_id) {
                                        continue;
                                    }
                                    // 入参兜底:schema 浅检不过的不提前派发,留到批次
                                    // 收口按 inline 合成 is_error 结果(与收口时同一检)。
                                    api::ToolUseBlock done = completed;
                                    if (lenient_tool_input) {
                                        PrecheckModelToolCall(registry_, tool_filter_, done, /*emit_log=*/false);
                                        if (!done.input_error.empty()) {
                                            break;
                                        }
                                    }
                                    ToolBatchGate::StreamCallContext stream_context;
                                    stream_context.turn_id = wiring.turn_id;
                                    stream_context.step_id = step_id;
                                    stream_context.trajectory_request_id = trajectory_request_id;
                                    wiring.tool_batch_gate->OnCallItemComplete(done, stream_context);
                                    break;
                                }
                            }
                        }
                    },
                    event);
            },
                cancel);
            unwound_usage.retired = true;
            const bool source_observed =
                (assembler.usage_seen() || assembler.provider_response_id().has_value() ||
                 assembler.usage().input_tokens != 0 || assembler.usage().output_tokens != 0 ||
                 assembler.usage().cache_read_tokens != 0 || assembler.usage().cache_creation_tokens != 0 ||
                 assembler.usage().output_reasoning_tokens != 0 ||
                 (attempt_result.has_value() && !stream_error));
            const bool should_report_usage = wiring.events != nullptr && source_observed;
            // Own returned facts before flushing display tails or allocating a
            // UsageReport. Those operations can fail without erasing this bill.
            const bool incomplete_usage = !attempt_result.has_value() || stream_error || assembler.stop_reason().empty();
            const auto persist_observation = [&]() -> std::optional<bool> {
                if (!source_observed || !wiring.boundary_recorder || trajectory_request_id.empty()) return std::nullopt;
                return wiring.boundary_recorder->OnUsageObservation(trajectory_request_id, assembler.usage(),
                    assembler.usage_observation() ? &*assembler.usage_observation() : nullptr, assembler.usage_seen(),
                    provider_response_identity(), incomplete_usage);
            };
            bool usage_observed = false;
            try {
                usage_observed = should_report_usage && wiring.events->OnUsageFacts(assembler.usage(),
                    assembler.usage_observation() ? &*assembler.usage_observation() : nullptr, false, incomplete_usage, usage_context());
            } catch (...) {
                try { (void)persist_observation(); } catch (...) {}
                throw;
            }
            const auto observation_saved = persist_observation();
            if (observation_saved && !*observation_saved)
                return std::unexpected(api::Error{api::ErrorKind::Api, "usage observation persistence failed", 0});
            // 流收口:闸里扣着的尾巴拼不齐就是坏字节,按 U+FFFD 放完——错误/
            // 打断路径也要放,显示层与 history 的账对得上。轨迹边同样吃尾巴
            //(轨迹 v3 §4.43):收口前的最后一批片段先落账,终态事件才不越过
            // 片段水位。
            if (wiring.events != nullptr || wiring.boundary_recorder != nullptr) {
                const std::string text_tail = text_delta_gate.Flush();
                if (!text_tail.empty()) {
                    if (wiring.events != nullptr) {
                        wiring.events->OnTextDelta(text_tail);
                    }
                    if (wiring.boundary_recorder != nullptr &&
                        !trajectory_request_id.empty()) {
                        wiring.boundary_recorder->OnStreamDelta(trajectory_request_id, "text",
                                                                text_tail);
                    }
                }
                const std::string thinking_tail = thinking_delta_gate.Flush();
                if (!thinking_tail.empty()) {
                    if (wiring.events != nullptr) {
                        wiring.events->OnThinkingDelta(thinking_tail);
                    }
                    if (wiring.boundary_recorder != nullptr &&
                        !trajectory_request_id.empty()) {
                        wiring.boundary_recorder->OnStreamDelta(trajectory_request_id, "reasoning",
                                                                thinking_tail);
                    }
                }
            }
            const auto& attempt_usage = assembler.usage();
            budget_report.usage_reported = budget_report.usage_reported || assembler.usage_seen() ||
                attempt_usage.input_tokens != 0 || attempt_usage.output_tokens != 0 ||
                attempt_usage.cache_read_tokens != 0 || attempt_usage.cache_creation_tokens != 0 ||
                attempt_usage.output_reasoning_tokens != 0;
            // Budget arithmetic is separate from raw facts. Keep its last representable
            // prefix on overflow and close a configured token gate on the next step.
            if (!token_sum_overflow) {
                const auto input = api::usage_aggregation::TotalInput(attempt_usage);
                const auto cost = input ? api::usage_observation::CheckedAdd(*input, attempt_usage.output_tokens)
                                        : std::nullopt;
                const auto sum = cost ? api::usage_observation::CheckedAdd(tokens_seen, *cost) : std::nullopt;
                if (sum) tokens_seen = *sum;
                else token_sum_overflow = true;
            }
            // Report returned facts before retry/reset, cancellation, or output validation.
            // An absent failed reply does not fabricate a usage observation.
            if (should_report_usage) {
                wiring.events->OnUsage(build_usage_report(attempt_result.has_value() && !stream_error),
                                       false, usage_observed);
            }
            if (attempt_result.has_value() && stream_error) {
                // 兼容端常回 HTTP 200 + error 事件。必须在尝试边界折成 Api
                // 错误,恢复环才能按 provider code 判瞬时错并重发。
                api::Error error{api::ErrorKind::Api, stream_error_message, 0, stream_error_code};
                if (api::IsRetryableError(error)) {
                    budget_report.thinking_bytes = thinking_bytes_at_attempt_start;
                    budget_report.thinking_tail = std::move(thinking_tail_at_attempt_start);
                }
                return std::unexpected(std::move(error));
            }
            if (!attempt_result.has_value() && api::IsRetryableError(attempt_result.error())) {
                // 本次尝试攒进活账的思考字节回滚:重试会整段重来,不双记。
                budget_report.thinking_bytes = thinking_bytes_at_attempt_start;
                budget_report.thinking_tail = std::move(thinking_tail_at_attempt_start);
            }
            return attempt_result;
        };
        // 四层生命周期单 P1:Step 的 API 耗时从首枚尝试发出起算(含恢复环
        // 重试与退避),到 assistant 落账(usage 报告处)止——与 Action 的
        // 工具耗时分账,两笔不混写。
        const auto send_result = api::RunRequestWithRecovery(run_one_attempt, recovery_hooks, cancel);
        if (trajectory_write_failed) {
            return std::unexpected("轨迹账写盘失败,本轮停在请求边界,未发模型");
        }

        if (!send_result.has_value()) {
            const api::Error& err = send_result.error();
            if (err.kind == api::ErrorKind::Cancelled) {
                // ESC 打断:流被从中间掐断,ContentBlockDone/MessageDone 永远
                // 不会来了,手动把还开着的块(文本或 tool_use)收个尾,半截话
                // 也要照常攒进历史,不能悄悄丢掉。打断前已落盘的图片引用也
                // 一并带上——文件是真落了的,历史不留账就成了孤儿。
                assembler.FinalizeOpenBlock();
                api::Message assistant_message = assembler.BuildMessage();
                for (auto& image : model_images) {
                    assistant_message.content.push_back(std::move(image));
                }
                assistant_message.content.push_back(api::TextBlock{"[用户按 ESC 打断了这条回答]"});
                context_.PushMessage(std::move(assistant_message));

                // 半截流里如果混进了没走完的 tool_use 块(硬收尾出来的,
                // input 多半是空对象或者解析失败),必须给每一个都配一条
                // tool_result——不然这条 assistant 消息下一轮重放给模型时,
                // tool_use/tool_result 配对关系就破了,API 会直接拒绝整个
                // 请求。
                std::vector<api::ContentBlock> orphan_results;
                for (const auto& block : context_.durable_history().back().content) {
                    if (std::holds_alternative<api::ToolUseBlock>(block)) {
                        const auto& call = std::get<api::ToolUseBlock>(block);
                        orphan_results.push_back(
                            api::ToolResultBlock{call.id, "用户按 ESC 打断,该工具未执行", true});
                    }
                }
                if (!orphan_results.empty()) {
                    api::Message orphan_message;
                    orphan_message.role = api::Role::User;
                    orphan_message.content = std::move(orphan_results);
                    context_.PushMessage(std::move(orphan_message));
                }

                // 轨迹边界:打断也是一枚明确收口(output.cancelled;usage
                // 若报了先记 owner)。取消来源说真话(§4.2):取消链真被
                // 升起来才记 user_interrupt(全库升旗人就是交互层的按键
                // 监听);链没升却回取消分型的,按流侧异常记账,不冤枉用户。
                if (wiring.boundary_recorder != nullptr && !trajectory_request_id.empty()) {
                    wiring.boundary_recorder->OnUsageRecorded(
                        trajectory_request_id, assembler.usage(), assembler.usage_seen(), provider_response_identity(),
                        step_prefix_account.cache_epoch, step_prefix_account.append_only,
                        assembler.cache_read_seen(), assembler.cache_creation_seen(),
                        assembler.usage_anomaly());
                    const OutputCancelSource cancel_source =
                        cancel != nullptr && cancel->load() ? OutputCancelSource::UserInterrupt
                                                           : OutputCancelSource::StreamError;
                    wiring.boundary_recorder->OnOutputCancelled(trajectory_request_id, cancel_source);
                }
                // 异步工具 P2:取消收口——投递回执未明,落 uncertain。
                if (wiring.delivery_planner != nullptr && !trajectory_request_id.empty()) {
                    wiring.delivery_planner->NoteResponseOutcome(trajectory_request_id, false);
                }
                return RunOutcome{true, false, false, last_stop_reason, steps_used};
            }
            // 错误的人话收口(ccmoon 巡检单 P1):HTTP 非 2xx 把状态码与
            // 摘要后的错误体带上(抽 message/type/code、打码密钥、截短),
            // 不再把整段 JSON 原样糊脸;网络类人话(连接超时一类)过一遍
            // 同一道打码截短,原文不丢。
            {
                // 轨迹边界:请求失败是明确收口(output.failed),记的是打码
                // 截短后的人话,不落原始错误体。
                if (wiring.boundary_recorder != nullptr && !trajectory_request_id.empty()) {
                    std::string fail_reason = err.message;
                    if (err.kind == api::ErrorKind::HttpStatus && err.http_status != 0) {
                        fail_reason = "HTTP " + std::to_string(err.http_status);
                    }
                    wiring.boundary_recorder->OnOutputFailed(trajectory_request_id, fail_reason);
                }
                // 异步工具 P2:请求失败收口——投递回执丢失,落 uncertain
                //(重试新 requestId 另立条目,不把重试当 exactly-once)。
                if (wiring.delivery_planner != nullptr && !trajectory_request_id.empty()) {
                    wiring.delivery_planner->NoteResponseOutcome(trajectory_request_id, false);
                }
                // T12-D(V3-GAP-07):provider 确认输入超窗(context_overflow
                // 触发相,§4.37 三种 reason 的第三种)。本环不重发——overflow
                // 不在可重试表,重发同一份输入只会再被拒;宿主在 SendOverflow
                // 相收一次压缩,压不动就挂溢出门拦 goal 自动续轮的重发。
                if (api::IsInputContextOverflowCode(err.api_code) && wiring_.on_context_pressure) {
                    ContextPressure overflow;
                    overflow.phase = ContextPressure::Phase::SendOverflow;
                    overflow.window_tokens = window_tokens;
                    wiring_.on_context_pressure(overflow);
                }
                std::string message = err.message;
                if (err.kind == api::ErrorKind::HttpStatus && err.http_status != 0) {
                    message = "HTTP " + std::to_string(err.http_status) + ": " +
                              api::SummarizeErrorBodyForUser(message);
                } else {
                    message = api::SummarizeErrorBodyForUser(message);
                }
                if (recovery_attempts_used > 1) {
                    message += lubancode::text::trf("error.request.recovery_exhausted", recovery_attempts_used - 1,
                                        FormatRecoveryElapsed(recovery_elapsed));
                }
                return std::unexpected(lubancode::text::trf("error.request.failed", message));
            }
        }
        if (stream_error) {
            if (wiring.boundary_recorder != nullptr && !trajectory_request_id.empty()) {
                wiring.boundary_recorder->OnOutputFailed(trajectory_request_id, stream_error_message);
            }
            if (wiring.delivery_planner != nullptr && !trajectory_request_id.empty()) {
                wiring.delivery_planner->NoteResponseOutcome(trajectory_request_id, false);
            }
            return std::unexpected("模型返回错误: " + stream_error_message);
        }

        api::Message assistant_message = assembler.BuildMessage();
        // 模型输出的图片引用块并进消息(到达序在文本后):session/export/
        // resume 只见引用,base64 早已在落盘口换成文件。on_assistant_message_
        // ready 在下一行,落盘账(persist)拿到的就是这份带引用的消息。
        for (auto& image : model_images) {
            assistant_message.content.push_back(std::move(image));
        }
        const std::string stop_reason = assembler.stop_reason();
        ++steps_used;
        last_stop_reason = stop_reason;

        // 子代理空轨迹单 P0-F:provider 没给身份的 function call 已被
        // assembler 丢弃(终帧补 id 的合并也救不回的)。这份输出按畸形
        // 收口:已攒正文如实入史,落 model.output.failed,回合明败——
        // 不执行、不合成局部工具结果、不伪造 provider call id,也不带着
        // "声称 tool_use 却没有工具"的空转进入下一步。
        if (assembler.idless_tool_calls_dropped() > 0) {
            if (wiring.boundary_recorder != nullptr && !trajectory_request_id.empty()) {
                wiring.boundary_recorder->OnOutputFailed(
                    trajectory_request_id,
                    "malformed_tool_call_no_id: function call 缺 call_id(" +
                        std::to_string(assembler.idless_tool_calls_dropped()) + " 枚),已丢弃不执行");
            }
            context_.PushMessage(std::move(assistant_message));
            return std::unexpected("模型输出畸形: function call 缺 call_id(" +
                                   std::to_string(assembler.idless_tool_calls_dropped()) +
                                   " 枚),已丢弃不执行");
        }
        // 逐枚追踪:assistant 消息一入 history 就交装配层 append+flush 进
        // session(单子:provider assistant message 在执行工具前落盘)。
        // 老路(收口后 PersistNewMessages)照旧兜底——没装 trace 的会话
        // 一字不变;装了的,PersistNew 的只增不减账不会重复落(persisted
        // 基线此刻还没推进)。
        if (wiring.on_assistant_message_ready) {
            wiring.on_assistant_message_ready(assistant_message);
        }
        // 轨迹边界(P0-2):模型输出先记成事实才许跑工具(§15.1"模型输出
        // 必须先 Record 成功,才许跑工具");usage owner(v2)先行落账。输出
        // 记不住就明败,不执行工具(§7.4 耐久栅栏)。
        if (wiring.boundary_recorder != nullptr && !trajectory_request_id.empty()) {
            wiring.boundary_recorder->OnUsageRecorded(trajectory_request_id, assembler.usage(),
                                                      assembler.usage_seen(), provider_response_identity(),
                                                      step_prefix_account.cache_epoch,
                                                      step_prefix_account.append_only,
                                                      assembler.cache_read_seen(),
                                                      assembler.cache_creation_seen(),
                                                      assembler.usage_anomaly());
            if (!wiring.boundary_recorder->OnOutputCompleted(trajectory_request_id, assistant_message,
                                                             stop_reason, provider_response_identity())) {
                return std::unexpected("轨迹账写盘失败,模型输出未落账,不执行工具");
            }
        }
        // 异步工具 P2:响应收口——本次请求携带的投递按证据落 tool.delivery.
        // acknowledged(evidenceRef 由规划器从注入的证据解析取);失败/取消/
        // 流断走 uncertain(见各收口路)。没装规划器一处不调。
        if (wiring.delivery_planner != nullptr && !trajectory_request_id.empty()) {
            wiring.delivery_planner->NoteResponseOutcome(trajectory_request_id, true);
        }
        context_.PushMessage(std::move(assistant_message));
        // 任务级 turn 账的完成确认(设计单 §6.4):完整 assistant message 入
        // history 后 completed += 1。幂等——同一 permit 重复回调不加二次。
        // API 错/流断/用户取消不走这里,attempted 保留,completed 不加。
        if (turn_permit.has_value() && wiring.turn_budget->mark_completed) {
            wiring.turn_budget->mark_completed(*turn_permit);
        }
        // usage 是否报告(规格根因四):任一请求带回过非零 usage 就算报告过,
        // 之后失败页说"token 数未报告"只看这一位,不拿 0 糊。
        {
            const api::Usage& usage = assembler.usage();
            budget_report.usage_reported =
                budget_report.usage_reported || assembler.usage_seen() || usage.input_tokens > 0 ||
                usage.output_tokens > 0 || usage.cache_read_tokens > 0 ||
                usage.cache_creation_tokens > 0 || usage.output_reasoning_tokens > 0;
            // 成本刹车(P2-6):token 硬线按"完整输入 + 输出"累计,与台账/
            // 面板同口径——provider 漏 usage 只会晚触发,不会把闸拆了。
            // The returned-attempt boundary already charged this request, including
            // failed attempts. Do not charge the successful terminal a second time.
        }

        // token 估算校准(token 估算校准单):provider 明报了 usage 才记样本
        //(A0 显式位;全零输入过不了 Record 的实报>0 护栏)。对账口径是完整
        // 输入(TotalInputTokens = 非缓存 + 缓存读 + 缓存写):provider 的
        // 分词器数的就是整份 prompt,缓存只改计费不改计数——拿非缓存
        // input 对整份字节,cache 命中时必然虚低,样本全废,单子护栏点的
        // 就是这个坑;个别 provider 缓存计数失真的,落在异常带外进不了窗。
        // 漂移重置(分词口径真换了)打一行诊断,别让估算悄悄变了样。
        const auto calibration_input = api::usage_aggregation::ExactTotalInput(assembler.usage(),
            assembler.usage_observation() ? &*assembler.usage_observation() : nullptr);
        if (wiring.token_calibrator != nullptr && !adapter_budget && calibration_input) {
            TokenCalibrationSample calibration_sample;
            calibration_sample.request_bytes = calibration_request_bytes;
            calibration_sample.estimated_tokens = calibration_est_tokens;
            calibration_sample.reported_input_tokens = *calibration_input;
            const auto verdict =
                wiring.token_calibrator->Record(agent.profile_.provider, model_, calibration_sample);
            if (verdict == TokenCalibrator::RecordVerdict::WindowReset) {
                platform::LogSink::Instance().Info(
                    "loop", "[token-calibrator] 比率漂移超阈值,校准窗口已重置(provider=" +
                                agent.profile_.provider + " model=" + model_ + ")");
            }
        }

        // 四层生命周期单 P1/P2:Step 的完整账(usage + 身份/尝试/耗时)拼成
        // 一份 UsageReport——事件流(显示/台账侧)与 PostStep Hook 共用,
        // 拼法一处定。events 空(静默轮)也拼:PostStep 有配置就发。
        api::UsageReport report = build_usage_report(true);
        // 四层生命周期单 P2:PostStep——assistant 响应落账后、派生 Action
        // 执行前(§4.1)。只观察;API 耗时与 Action 的工具耗时在此分账可证。
        if (wiring.on_post_step_hook) {
            wiring.on_post_step_hook(report);
        }

        // 防御(双向"信块不信帧"):
        //   1) stop_reason 说的是 end_turn(或空——终止帧丢了),消息里却攒出了
        //      tool_use 块:照 tool_use 处理,把工具跑了、结果成对喂回去,避免历史
        //      留下无 tool_result 配对的 tool_use;
        //   2) stop_reason 说的是 tool_use,消息里却一枚可执行 ToolUseBlock 都没有:
        //      绝不能进入空批次工具循环再 continue 发下一轮请求,否则会话末尾停在
        //      assistant 消息上,不支持 assistant prefill 的模型(如 Claude 4.6+/5.5)
        //      会直接以 HTTP 400 拒绝请求。
        const api::Message& last_assistant = context_.durable_history().back();
        bool has_tool_use = false;
        for (const auto& block : last_assistant.content) {
            if (std::holds_alternative<api::ToolUseBlock>(block)) {
                has_tool_use = true;
                break;
            }
        }

        if (!has_tool_use) {
            if (stop_reason == "tool_use") {
                platform::LogSink::Instance().Warn(
                    "loop",
                    "stop_reason=tool_use 但响应不含可执行 tool_use 块;按无工具收口,不续发 assistant 尾消息");
            }
            // 输出预算耗尽且正文为空(本地兼容端实测过的现场:reasoning 吃光
            // max_tokens,finish_reason=length,一个正文字都没有)。规格根因四:
            // max_tokens 是独立状态,先给一次受控续跑——只有思考、没有正文和
            // 工具时,注入一条宿主标记(要求收束思考,先调工具或交检查点),
            // 再走一步。标记不是用户输入,文本里写明来历;绝不原样重发 prompt
            // (那只是再烧一遍同样的思考)。续跑次数有显式账
            // (profile_.length_continuations,默认 1),烧完仍空才收场。
            bool has_text = false;
            for (const auto& block : last_assistant.content) {
                if (const auto* text = std::get_if<api::TextBlock>(&block); text != nullptr && !text->text.empty()) {
                    has_text = true;
                    break;
                }
            }
            if (stop_reason == "max_tokens" && !has_text) {
                const bool can_continue = budget_report.continuations_used < profile_.length_continuations &&
                                          (cancel == nullptr || !cancel->load());
                if (can_continue) {
                    api::Message marker;
                    marker.role = api::Role::User;
                    marker.content.push_back(api::TextBlock{BuildLengthContinuationText()});
                    context_.PushMessage(std::move(marker));
                    ++budget_report.continuations_used;
                    continue;  // 下一步循环:不重发 prompt,只带标记续跑
                }
                budget_report.exhausted = true;
                RunOutcome outcome{false, false, true, stop_reason, steps_used};
                outcome.output_budget = budget_report;
                return outcome;
            }
            RunOutcome outcome{false, false, false, stop_reason, steps_used};
            outcome.output_budget = budget_report;  // 未撞墙也带走账(续跑过的轮次要可查)
            return outcome;
        }

        // 工具循环:逐个执行模型要的工具调用。cancel 中途被置位("工具已
        // 执行、结果还没发回"那个当口——正在跑的这个工具拿到取消旗后按各自
        // 能力收口:run_command 收进程树、Lua 掐指令钩子,不肯合作的照旧等它
        // 跑完;结果照常入历史;还没轮到的后续工具不再真的执行,补一条
        // "未执行"的合成结果)保住 tool_use/tool_result 的成对约束,再从
        // Run() 正常返回。
        //
        // 逐枚追踪(单子"消息落盘次序要改"):assistant message 入 history
        // 后先发批次头(装配层此刻把 assistant 消息 append+flush 进
        // session),再为每枚 tool use 写 scheduled,然后逐枚执行
        // (started -> finished),五枚结果收齐、合并的 user 消息入 history
        // 后再发批次尾(装配层补落 user 消息 + 各枚 result_committed)。
        // 审计按枚及时落,崩溃窗口从"整轮"缩到"当前这枚";wire 语义不变,
        // 五枚结果仍同一条 user message。
        const bool trace_armed = wiring.on_tool_trace != nullptr;
        // Canonical turn identity comes from the host. Carry it in raw events,
        // not only the UI projection; an unspecified identity stays unspecified.
        std::string batch_id;
        int sequence_in_batch = 0;
        if (trace_armed) {
            batch_id = "batch-" + std::to_string(++batch_counter_);
        }
        // 异步工具 P2:批次闸门 seam(单 §7)。本批调用先收拢、过"协议模式
        // 裁决"——inline 收齐续跑 / job_handle 接单即配 / native_deferred
        // 留欠账。没装闸门(或取消已在身)全 inline,行为与从前一字不差;
        // 非 inline 调用不走 bridge 内联链(协调器自落调用证据链),批次
        // 栅栏与 RunOneTool 都跳过。
        std::vector<api::ToolUseBlock> batch_calls;
        for (const auto& block : last_assistant.content) {
            if (std::holds_alternative<api::ToolUseBlock>(block)) {
                batch_calls.push_back(std::get<api::ToolUseBlock>(block));
                if (lenient_tool_input) {
                    // 入参兜底:schema 浅检与数字字符串宽容转换(批内副本)。
                    PrecheckModelToolCall(registry_, tool_filter_, batch_calls.back());
                }
            }
        }
        const bool gate_armed = wiring.tool_batch_gate != nullptr && batch_calls.size() > 0 &&
                                (cancel == nullptr || !cancel->load());
        std::vector<ToolCallAdjudication> adjudications(batch_calls.size());
        if (gate_armed) {
            adjudications = wiring.tool_batch_gate->AdjudicateBatch(batch_calls);
            // 入参不可用的调用一律 inline:不接单、不留欠账,阶段一就地合成
            // is_error 结果配对(坏参数派出去只会把病因藏进后台任务)。
            for (std::size_t i = 0; i < batch_calls.size() && i < adjudications.size(); ++i) {
                if (!batch_calls[i].input_error.empty()) {
                    adjudications[i] = ToolCallAdjudication{};
                }
            }
        }
        // Owned calls keep the actual parent declaration/Pending in this
        // bridge. Only an explicit typed adapter can register and adopt them.
        const bool owned_admission = gate_armed &&
            wiring.tool_batch_gate->admission_mode() != JobAdmissionMode::Legacy;
        const auto call_is_inline = [&adjudications](std::size_t index) {
            return index >= adjudications.size() ||
                   adjudications[index].mode == ToolProtocolMode::Inline;
        };
        std::vector<std::string> scheduled_ids;  // 本批各枚 execution_id(装 trace 时才有)
        std::vector<std::string> scheduled_tool_use_ids;
        std::vector<std::string> scheduled_names;
        // 调用下标 -> scheduled_ids 槽位(非 inline 调用不排栅栏,值为 size)
        std::vector<std::size_t> scheduled_slot(batch_calls.size(), 0);
        if (trace_armed && wiring.on_tool_trace) {
            for (std::size_t i = 0; i < batch_calls.size(); ++i) {
                const api::ToolUseBlock& call = batch_calls[i];
                if (!call_is_inline(i) && !owned_admission) {
                    scheduled_slot[i] = scheduled_ids.size();
                    continue;  // job_handle/native_deferred:协调器自落链,不占栅栏
                }
                ToolTraceEvent scheduled;
                scheduled.kind = ToolTraceEventKind::Scheduled;
                scheduled.batch_id = batch_id;
                scheduled.turn_id = wiring.turn_id;
                scheduled.sequence_in_batch = sequence_in_batch;
                scheduled.execution_id = issue_execution_id();
                scheduled.tool_use_id = call.id;
                scheduled.tool_name = call.name;
                scheduled.timestamp_ms = NowMsEpoch();
                // 动态工具 P1:scheduled 是 wire 事实——经代理壳发起的调用
                // 此刻只知道 transport 那层,解出的真实目标等执行事件报
                //(resolved 那层由 RunOneTool 的 emit 补),两层不混写。
                if (tool_ref_resolver_ != nullptr && call.name == "tool_invoke") {
                    scheduled.details["transport_tool"] = call.name;
                }
                wiring.on_tool_trace(scheduled);
                scheduled_slot[i] = scheduled_ids.size();
                scheduled_ids.push_back(scheduled.execution_id);
                scheduled_tool_use_ids.push_back(call.id);
                scheduled_names.push_back(call.name);
                ++sequence_in_batch;
            }
        }

        // 回合视觉收束:批次边界。遍历前把这一批的 tool_use id 按模型给
        // 的顺序交出去(界面先全登记 Pending,再逐枚推进);遍历后(含
        // 打断补账)报收。没设回调零影响;执行语义一字不动。
        int batch_index_for_this_step = -1;
        {
            std::vector<std::string> batch_ids;
            for (const auto& block : last_assistant.content) {
                if (std::holds_alternative<api::ToolUseBlock>(block)) {
                    batch_ids.push_back(std::get<api::ToolUseBlock>(block).id);
                }
            }
            if (!batch_ids.empty() && wiring.events != nullptr) {
                wiring.events->OnToolBatchStarted(step_index, static_cast<int>(batches_emitted), batch_ids);
            }
            if (!batch_ids.empty()) {
                batch_index_for_this_step = static_cast<int>(batches_emitted);
                ++batches_emitted;
            }
        }
        bool interrupted = false;
        bool side_effect_indeterminate = false;
        std::string side_effect_error;
        const auto stop_unknown = [&](const std::string& closing_error = std::string()) {
            RunOutcome stopped{false, false, false, last_stop_reason, steps_used};
            stopped.side_effect_indeterminate = true;
            stopped.side_effect_error = side_effect_error;
            if (!closing_error.empty()) {
                if (!stopped.side_effect_error.empty()) stopped.side_effect_error += "; ";
                stopped.side_effect_error += closing_error;
            }
            return stopped;
        };
        // 结果按声明序入账(声明序即配对序):接单块占其位,native 欠账
        // 留空(ToolBatchPairingMatches 认 async_call 位)。
        std::vector<std::optional<api::ToolResultBlock>> ordered_results(batch_calls.size());
        // ---- 第一遍:launch 先注册(单 §7"先注册所有 launch,再处理 wait")。
        // job_handle 接单即配(接单块 job_admission=true:v3 结果提交路径跳过
        // ——协调器已把接单链落稳);native_deferred 留欠账(无块,业务结果
        // 由规划器在下一次请求边界配原 call)。取不到单(拒绝/队满/落账
        // 失败)回空,该调用第二遍按 inline 真执行,不许悬空。
        if (gate_armed) {
            for (std::size_t i = 0; i < batch_calls.size(); ++i) {
                if (call_is_inline(i)) {
                    continue;
                }
                const api::ToolUseBlock& call = batch_calls[i];
                if (owned_admission) {
                    ToolTraceContext rejection_trace;
                    const ToolTraceContext* rejection_context = nullptr;
                    if (trace_armed && scheduled_slot[i] < scheduled_ids.size()) {
                        rejection_trace.execution_id = scheduled_ids[scheduled_slot[i]];
                        rejection_trace.batch_id = batch_id;
                        rejection_trace.sequence_in_batch = static_cast<int>(scheduled_slot[i]);
                        rejection_trace.turn_id = wiring.turn_id;
                        rejection_context = &rejection_trace;
                    }
                    ToolCallFrame frame{registry_, call, wiring, tool_filter_, tool_filter_denial_,
                                        rejection_context, cancel, nullptr, tool_execution_policy_, tool_filter_denial_};
                    frame.started_at = std::chrono::steady_clock::now();
                    if (const auto* registration = registry_.RegistrationOf(call.name)) {
                        frame.source_kind = registration->source_kind;
                        frame.source_instance = registration->source_instance;
                        frame.effect_class = registration->effect_class;
                    }
                    if (wiring.events != nullptr) wiring.events->OnToolStart(call.id, call.name, call.input, wiring.subordinate_stream);
                    const OwnedToolAdmissionContext admission_context{registry_, wiring, rejection_context,
                        cancel, tool_filter_, tool_filter_denial_, tool_execution_policy_, tool_filter_denial_};
                    auto receipt = wiring.tool_batch_gate->TakeOwnedJobOrder(call, admission_context);
                    if (receipt.state == OwnedJobAdmissionState::Rejected && !receipt.parent_retired) {
                        FinishTrace(frame, receipt.result);
                        receipt.result = DispatchDone(frame, std::move(receipt.result));
                    } else if (!receipt.parent_retired && wiring.events != nullptr) {
                        // Accepted receipt was persisted by the original bridge;
                        // Unconfirmed must not append a second parent terminal.
                        wiring.events->OnToolDone(call.id, call.name, receipt.result, wiring.subordinate_stream);
                    }
                    if (receipt.state == OwnedJobAdmissionState::Unconfirmed ||
                        receipt.result.execution_control == tools::ExecutionControl::StopIndeterminate) {
                        side_effect_indeterminate = true;
                        if (side_effect_error.empty()) side_effect_error = receipt.result.error_code.empty()
                            ? "job.admission.unconfirmed" : receipt.result.error_code;
                    }
                    if (wiring.action_receipt_failure_reason) {
                        const auto error = wiring.action_receipt_failure_reason();
                        if (!error.empty()) {
                            receipt.state = OwnedJobAdmissionState::Unconfirmed;
                            receipt.result.execution_control = tools::ExecutionControl::StopIndeterminate;
                            receipt.result.AppendText("\n" + error);
                            side_effect_indeterminate = true;
                            if (side_effect_error.empty()) side_effect_error = error;
                        }
                    }
                    api::ToolResultBlock block{call.id, receipt.result.content, receipt.result.is_error,
                                               receipt.result.payload.content, receipt.result.payload.structured_content};
                    block.job_admission = receipt.state == OwnedJobAdmissionState::Accepted;
                    ordered_results[i] = std::move(block);
                    continue;
                }
                const std::optional<tools::Tool::Result> admission =
                    wiring.tool_batch_gate->TakeJobOrder(call, adjudications[i]);
                if (admission.has_value() &&
                    adjudications[i].mode == ToolProtocolMode::JobHandle) {
                    // job_handle 接单即配:显示起止一对(接单已发生,不走
                    // RunOneTool 的生命周期)。
                    if (wiring.events != nullptr) {
                        wiring.events->OnToolStart(call.id, call.name, call.input,
                                                   wiring.subordinate_stream);
                    }
                    api::ToolResultBlock block;
                    block.tool_use_id = call.id;
                    block.content = platform::SanitizeUtf8(admission->content);
                    block.is_error = admission->is_error;
                    block.job_admission = true;
                    ordered_results[i] = std::move(block);
                    if (wiring.events != nullptr) {
                        wiring.events->OnToolDone(call.id, call.name, *admission,
                                                  wiring.subordinate_stream);
                    }
                } else if (wiring.events != nullptr &&
                           adjudications[i].mode == ToolProtocolMode::NativeDeferred) {
                    // native_deferred:工作已派,结果欠账——显示只起不收
                    //(收口归规划器投递那一拍)。
                    wiring.events->OnToolStart(call.id, call.name, call.input,
                                               wiring.subordinate_stream);
                }
                // 接单失败(job_handle):不发起止事件——第二遍 inline 真执行
                // 时 RunOneTool 自己发,不双发。
            }
        }
        // ---- 第二遍:按声明序执行 inline 调用(wait 也在其中——launch 已
        // 全部注册,次序纪律成立;job_wait 自己的执行经协调器泵,已完成的
        // job 结果排在 wait 自身状态结果前由工具结果形状保证)。
        // P2(只读并行单):ParallelRead 策略放行时,连续可并行只读段经有界
        // 执行器并行(段内阶段一/二/四仍主线程串行,只有阶段三上 worker),
        // 其余调用照旧逐枚串行——读段与独占节点互为屏障,声明序不动,后面
        // 的 read 不提到前面的 write 之前。整批回退串行(行为与从前一字不
        // 差)的三个条件:
        //   - 策略 Exclusive(默认)或并发上限 < 2(配置 1 = 完整串行语义);
        //   - 任一只 Pre/Post 工具 Hook 在场:Hook 可能改文件,把它摁在主
        //     线程不够——另一只 read 执行时它仍可能在改(单子 §四);
        //   - 本批混入 job_handle/native_deferred:保留既有异步协议,本次
        //     并行优化禁用(不等于串行化已在跑的后台任务,单子 §五)。
        const bool batch_has_non_inline = [&batch_calls, &call_is_inline] {
            for (std::size_t i = 0; i < batch_calls.size(); ++i) {
                if (!call_is_inline(i)) {
                    return true;
                }
            }
            return false;
        }();
        const bool tool_hooks_armed = wiring.on_pre_tool_hook != nullptr ||
                                      wiring.on_pre_action != nullptr || wiring.on_post_action != nullptr ||
                                      wiring.on_pre_tool_use_hook != nullptr ||
                                      wiring.on_post_tool_hook != nullptr ||
                                      wiring.on_post_tool_use_hook != nullptr;
        const int parallel_read_limit = ClampParallelReadConcurrency(profile_.parallel_read_concurrency);
        const bool parallel_reads_armed =
            profile_.tool_batch_strategy == ToolBatchStrategy::ParallelRead && parallel_read_limit >= 2 &&
            !tool_hooks_armed && !batch_has_non_inline;
        std::vector<ParallelReadEligibility> parallel_probes;
        if (parallel_reads_armed) {
            // 资格探针按声明序整批先算:直呼按名+注册来源判,tool_invoke 先
            // 解引用按真实目标判(解不开按独占收口,原错误路径在下面原样走;
            // Resolve 是 const 纯查账,独占路再解一次不生副作用)。
            parallel_probes.reserve(batch_calls.size());
            for (const api::ToolUseBlock& wire_call : batch_calls) {
                parallel_probes.push_back(
                    ProbeParallelReadEligibility(registry_, tool_ref_resolver_.get(), wire_call));
            }
        }
        // 代理调用的执行拒文(批内同值,提出来算一次;原逐枚算的同一份)。
        const std::string execution_denial_text =
            agent.profile_.tool_execution_denial.empty()
                ? std::string(tools::kErrToolRefNotAllowed) + "|该工具不在当前会话的执行策略内,不得重试同一调用。"
                : agent.profile_.tool_execution_denial;
        // 独占节点原路执行(与拆链前逐字节同序;continue 换 return,其余不动)。
        const auto run_exclusive_call_at = [&](std::size_t i) {
            const int tool_index = static_cast<int>(i);
            const api::ToolUseBlock& call = batch_calls[i];
            if (side_effect_indeterminate || interrupted || (cancel != nullptr && cancel->load())) {
                if (!side_effect_indeterminate) interrupted = true;
                // 未轮到便被 ESC 收掉:记 cancelled_before_start 终态栅栏
                // (单子生命周期规矩),不冒充执行过。
                if (trace_armed) {
                    ToolTraceEvent cancelled;
                    cancelled.kind = ToolTraceEventKind::ExecutionFinished;
                    cancelled.outcome = side_effect_indeterminate ? ToolOutcome::ToolError : ToolOutcome::CancelledBeforeStart;
                    if (side_effect_indeterminate) cancelled.error_code = "tool.not_started_after_indeterminate";
                    cancelled.batch_id = batch_id;
                    cancelled.turn_id = wiring.turn_id;
                    cancelled.sequence_in_batch = tool_index;
                    cancelled.execution_id = scheduled_ids[scheduled_slot[i]];
                    cancelled.tool_use_id = call.id;
                    cancelled.tool_name = call.name;
                    cancelled.timestamp_ms = NowMsEpoch();
                    wiring.on_tool_trace(cancelled);
                }
                ordered_results[i] =
                    api::ToolResultBlock{call.id, side_effect_indeterminate
                        ? "Previous side effect is unconfirmed; this tool was not executed."
                        : "用户按 ESC 打断,该工具未执行", true};
                return;
            }
            ToolTraceContext trace_ctx;
            if (trace_armed) {
                trace_ctx.execution_id = scheduled_ids[scheduled_slot[i]];
                trace_ctx.batch_id = batch_id;
                trace_ctx.turn_id = wiring.turn_id;
                trace_ctx.sequence_in_batch = tool_index;
                trace_ctx.provider_request_id = provider_response_identity();
            }
            // ---- 动态工具 P1(通用 ProxyReference):tool_invoke 的规范化
            //(单子 §6.1)。在进入 RunOneTool 之前把 wire 调用解引用成真实
            // 目标调用——只对 target_call 调一次 RunOneTool,tool_use_id 沿用
            // wire call 的 id,assistant tool call 与 user tool result 仍一一
            // 配对。解不开(伪拼/跨会话/stale/工具没了)就地落稳定错误码
            // 的 tool_result(仍用原 wire id),并补终态栅栏——不是无 id 的
            // assistant 文本。直接按名调用延迟工具不走这条:tool_filter 照拦
            //(发现不等于授权,模型不能凭名字穿代理)。
            if (tool_ref_resolver_ != nullptr && call.name == "tool_invoke" && call.input_error.empty()) {
                const auto resolved = tool_ref_resolver_->Resolve(registry_, call);
                if (!resolved.has_value()) {
                    const tools::DeferredToolResolver::Refusal& refusal = resolved.error();
                    if (trace_armed) {
                        ToolTraceEvent refused;
                        refused.kind = ToolTraceEventKind::ExecutionFinished;
                        refused.outcome = ToolOutcome::ToolError;
                        refused.error_code = refusal.code;
                        refused.fallback_message =
                            refusal.message.size() <= 200
                                ? refusal.message
                                : refusal.message.substr(0, platform::Utf8PrefixBoundary(refusal.message, 200));
                        refused.batch_id = batch_id;
                        refused.turn_id = wiring.turn_id;
                        refused.sequence_in_batch = tool_index;
                        refused.execution_id = scheduled_ids[scheduled_slot[i]];
                        refused.tool_use_id = call.id;
                        refused.tool_name = call.name;  // 解引用失败:只有 wire 那层可报
                        refused.details = nlohmann::json{{"transport_tool", call.name}};
                        refused.timestamp_ms = NowMsEpoch();
                        wiring.on_tool_trace(refused);
                    }
                    ordered_results[i] =
                        api::ToolResultBlock{call.id, platform::SanitizeUtf8(refusal.message), true};
                    return;
                }
                // 规范化后的真实目标调用:id 沿用 wire call 的,名字与入参
                // 换成解出来的那枚。执行资格经 tool_execution_policy(空 =
                // 装配层未给限制,各项闸照走);普通工具过滤不套在代理调用
                // 上——延迟工具本就不在顶层 tools,套了会把正路堵死。
                api::ToolUseBlock target_call = call;
                target_call.name = resolved->target_name;
                target_call.input = resolved->arguments;
                tools::ProxyCallContext proxy_ctx;
                proxy_ctx.transport_name = call.name;
                proxy_ctx.tool_ref = resolved->tool_ref;
                proxy_ctx.schema_digest = resolved->schema_digest;
                trace_ctx.transport_tool = call.name;
                trace_ctx.tool_ref = resolved->tool_ref;
                trace_ctx.schema_digest = resolved->schema_digest;
                const tools::Tool::Result result =
                    RunOneTool(registry_, target_call, wiring, tool_execution_policy_, execution_denial_text,
                               trace_armed ? &trace_ctx : nullptr, cancel, &proxy_ctx, tool_turn_gate_,
                               tool_turn_gate_denial_);
                // 配对的是 wire 那枚 tool_invoke 的 id;断言式兜底与富结果
                // 投影同下(见 MakeToolResultBlock)。
                ordered_results[i] = MakeToolResultBlock(call.id, result);
                if (result.execution_control == tools::ExecutionControl::StopIndeterminate) {
                    if (!side_effect_indeterminate) side_effect_error = result.error_code + ": " + result.content;
                    side_effect_indeterminate = true;
                }
                if (cancel != nullptr && cancel->load()) {
                    interrupted = true;
                }
                return;
            }
            const tools::Tool::Result result =
                RunOneTool(registry_, call, wiring, tool_filter_, tool_filter_denial_,
                           trace_armed ? &trace_ctx : nullptr, cancel, /*proxy=*/nullptr, tool_turn_gate_,
                           tool_turn_gate_denial_);
            // 断言式兜底:RunOneTool 出口已经规范化过(见它文件头的信任边界
            // 注释),这里再过一遍 SanitizeUtf8 只为防将来有人在 Run() 之外
            // 绕路改历史——已经合法的内容是原样穿透的空操作。
            // MCP 富结果单:payload 富块与 structuredContent 随投影一起入史
            //(文本结果 blocks 为空,行为与从前一字不差);投影里图片/音频
            // 是 artifact 短句,四家 wire 吃它作文本降级。
            ordered_results[i] = MakeToolResultBlock(call.id, result);
            if (result.execution_control == tools::ExecutionControl::StopIndeterminate) {
                if (!side_effect_indeterminate) side_effect_error = result.error_code + ": " + result.content;
                side_effect_indeterminate = true;
            }
            if (cancel != nullptr && cancel->load()) {
                interrupted = true;
            }
        };
        for (std::size_t i = 0; i < batch_calls.size();) {
            if (!call_is_inline(i)) {
                ++i;  // 第一遍已接单/留欠账
                continue;
            }
            if (!side_effect_indeterminate && parallel_reads_armed && parallel_probes[i].eligible) {
                // 连续读段:[i, segment_end) 全员可并行;段后头一枚必是独占
                // 节点或批次尾(§一调度合同:读段全收口才跑独占节点)。
                std::size_t segment_end = i;
                while (segment_end < batch_calls.size() && call_is_inline(segment_end) &&
                       parallel_probes[segment_end].eligible) {
                    ++segment_end;
                }
                ParallelReadSegmentRun segment{
                    registry_,
                    wiring,
                    batch_calls,
                    parallel_probes,
                    trace_armed,
                    batch_id,
                    provider_response_identity(),
                    scheduled_ids,
                    scheduled_slot,
                    ordered_results,
                    cancel,
                    interrupted,
                    side_effect_indeterminate,
                    side_effect_error,
                    tool_filter_,
                    tool_filter_denial_,
                    tool_execution_policy_,
                    execution_denial_text,
                    tool_turn_gate_,
                    tool_turn_gate_denial_,
                    parallel_read_limit};
                RunParallelReadSegment(segment, i, segment_end);
                i = segment_end;
                continue;
            }
            run_exclusive_call_at(i);
            ++i;
        }

        // 声明序收拢成批次消息:接单块/真实结果按模型给的调用序配对;
        // native_deferred 的欠账位留空(async_call 位是配对纪律的合法豁免)。
        std::vector<api::ContentBlock> tool_results;
        for (std::size_t i = 0; i < ordered_results.size(); ++i) {
            if (ordered_results[i].has_value()) {
                tool_results.push_back(std::move(*ordered_results[i]));
            }
        }

        api::Message tool_result_message;
        tool_result_message.role = api::Role::User;
        tool_result_message.content = std::move(tool_results);
        // 异步工具 P2:全批欠账(native_deferred 一枚结果都没有)不推空
        // user 消息——原调用按协议保持未配对,配对由规划器在下一次请求
        // 边界补。普通批次(含中断补账)恒非空,行为不变。
        if (tool_result_message.content.empty()) {
            if (wiring.tool_batch_gate != nullptr) {
                wiring.tool_batch_gate->PumpBatchBoundary();
            }
            if (batch_calls.empty()) {
                RunOutcome outcome{false, false, false, stop_reason, steps_used};
                outcome.output_budget = budget_report;
                return outcome;
            }
            continue;  // 下一步循环:不带空消息发请求
        }
        std::string batch_capacity_error;
        const auto action_error = wiring.action_failure_reason ? wiring.action_failure_reason() : std::string{};
        const auto action_receipt_error = wiring.action_receipt_failure_reason ? wiring.action_receipt_failure_reason() : std::string{};
        if (!action_receipt_error.empty()) { side_effect_indeterminate = true; side_effect_error = action_receipt_error; }
        bool unestimated_from_tool_result = false;
        api::Request batch_request = request;
        bool batch_measured = false;
        if (wiring.rewrite_tool_results_for_history) {
            if (wiring.configure_action_summary) {
                runtime::ActionSummaryProfile summary;
                summary.provider = agent.profile_.provider;
                summary.wire = agent.profile_.prompt_sections.wire;
                summary.model = model_;
                summary.window_tokens = std::min<std::size_t>(window_tokens, 32768);
                summary.cancel = cancel;
                if (side_effect_indeterminate || !action_error.empty()) wiring.configure_action_summary(nullptr, {});
                else wiring.configure_action_summary(&backend_, summary);
            }
            batch_request.messages = context_.request_history();
            batch_request.tools = BuildToolDefinitions();
            // Snapshot the closed group with empty bodies to charge fixed JSON,
            // history and tool IDs once. Media remains present and is classified
            // separately; it must never quietly consume zero tokens.
            auto shell = tool_result_message;
            bool unestimated_result_media = false;
            for (auto& block : shell.content) {
                if (auto* result = std::get_if<api::ToolResultBlock>(&block)) {
                    result->content.clear();
                    // Mirror the selected preview path: sanitation must not
                    // reconstruct an original rich-text projection into this
                    // empty shell, and Gemini will consume the adopted text.
                    result->preview_committed = true;
                    result->structured_content.reset();
                    for (const auto& rich : result->blocks) {
                        if (std::holds_alternative<tools::ImageContent>(rich) ||
                            std::holds_alternative<tools::AudioContent>(rich) ||
                            std::holds_alternative<tools::EmbeddedBlobResourceContent>(rich)) {
                            unestimated_result_media = true;
                        }
                    }
                }
            }
            batch_request.messages.push_back(std::move(shell));
            // Providers measure final wire input; SDK measures actual Generate
            // arguments. Unavailable legacy backends keep their own preflight.
            // A preparation error still traverses persistence: tools ran already.
            const auto measured_batch = MeasureAdapterModelInput(backend_, batch_request);
            if (!measured_batch) batch_capacity_error = measured_batch.error();
            batch_measured = measured_batch && measured_batch->has_value();
            if (batch_measured) {
                if (unestimated_result_media || (**measured_batch).unestimated.refused()) {
                    unestimated_from_tool_result = unestimated_result_media;
                    // 安全诊断同最终闸:结构与计数,不带字段值。
                    batch_capacity_error = "tool_batch.unestimated_media_or_reasoning (" +
                                           (**measured_batch).unestimated.Summary() + ")";
                } else {
                    const auto fixed_bytes = (**measured_batch).total_effective_bytes();
                    const auto limit = backend_.GetEffectiveOutputLimit(batch_request);
                    const auto reserve = limit.overridden && limit.tokens && *limit.tokens > 0
                                             ? static_cast<std::size_t>(*limit.tokens)
                                             : estimate_output_reserve;
                    std::size_t input_tokens = window_tokens;
                    for (auto charge : {reserve, kContextPreflightHeadroomTokens, std::size_t{1}}) {
                        input_tokens = charge >= input_tokens ? 0 : input_tokens - charge;
                    }
                    const auto input_bytes = input_tokens > std::numeric_limits<std::size_t>::max() / 4
                                                 ? std::numeric_limits<std::size_t>::max()
                                                 : input_tokens * 4;
                    const auto free_bytes = fixed_bytes < input_bytes ? input_bytes - fixed_bytes : 0;
                    // A JSON control byte can expand to six bytes (\\u00xx).
                    // This is an explicit serialization bound, not token scaling.
                    // The complete adopted input is measured again below.
                    const auto plan = PlanToolBatchBudget(tool_result_message, free_bytes / 6);
                    batch_capacity_error = plan.error;
                    if (batch_capacity_error.empty()) {
                        std::size_t index = 0;
                        for (auto& block : tool_result_message.content) {
                            auto& result = std::get<api::ToolResultBlock>(block);
                            result.preview_budget_bytes = plan.preview_bytes[index++];
                            result.action_summary_requested = plan.reduced && result.content.size() > result.preview_budget_bytes;
                        }
                    }
                }
                if (!ToolBatchPairingMatches(last_assistant, tool_result_message)) {
                    batch_capacity_error = "tool_batch.invalid_pairing";
                }
            }
            // Even an impossible budget still traverses persistence: these tools
            // already executed. Preserve their captured results before stopping.
        }
        if (wiring.rewrite_tool_results_for_history) {
            const auto receipt = wiring.rewrite_tool_results_for_history(tool_result_message);
            if (wiring.configure_action_summary) wiring.configure_action_summary(nullptr, {});
            if (receipt.status == runtime::ToolResultsCommitReceipt::Status::Failed) {
                const auto error = "Tool preview commit failed: " + receipt.error_code;
                if (side_effect_indeterminate || receipt.side_effect_indeterminate) return stop_unknown(error);
                return std::unexpected(error);
            }
            if (batch_measured) {
                if (!ToolBatchPairingMatches(last_assistant, tool_result_message)) {
                    batch_capacity_error = "tool_batch.preview_pairing_changed";
                }
                batch_request.messages.back() = tool_result_message;
                const auto measured_final = MeasureAdapterModelInput(backend_, batch_request);
                if (!measured_final) batch_capacity_error = measured_final.error();
                else if (!*measured_final) batch_capacity_error = "tool_batch.adapter_snapshot_unavailable";
                else if ((**measured_final).unestimated.refused()) {
                    batch_capacity_error = "tool_batch.unestimated_media_or_reasoning (" +
                                           (**measured_final).unestimated.Summary() + ")";
                } else {
                    const auto tokens = (**measured_final).total_tokens();
                    const auto limit = backend_.GetEffectiveOutputLimit(batch_request);
                    const auto reserve = limit.overridden && limit.tokens && *limit.tokens > 0
                                             ? static_cast<std::size_t>(*limit.tokens)
                                             : estimate_output_reserve;
                    if (ExceedsContextWindow(tokens, reserve, window_tokens)) {
                        batch_capacity_error =
                            "tool_batch.final_preview_exceeds_capacity"
                            " (input_tokens=" + std::to_string(tokens) +
                            " output_reserve=" + std::to_string(reserve) +
                            " margin=" + std::to_string(kContextPreflightHeadroomTokens) +
                            " window=" + std::to_string(window_tokens) + ")";
                    }
                }
            }
        }
        // 批次尾回调要在消息 move 进双账之前拿:回调里读的是五枚结果齐的
        // user message(装配层此刻 append+flush 它)。P1-A 的回执口与旧口
        // 同一触发点,两枚口任设其一都要备货。
        const bool results_callback_armed = wiring.on_tool_results_committed != nullptr ||
                                            wiring.on_tool_results_committed_receipt;
        api::Message message_for_callback = results_callback_armed ? tool_result_message : api::Message{};
        context_.PushMessage(std::move(tool_result_message));

        if (batch_index_for_this_step >= 0 && wiring.events != nullptr) {
            wiring.events->OnToolBatchFinished(batch_index_for_this_step, interrupted);
        }

        if (trace_armed) {
            // 批次尾:结果消息本体已入 history。先交装配层 append+flush user
            // 消息(设了回调的会话),再为每枚发 result_committed 栅栏——
            // 栅栏是 canonical 事件流的一部分,不依赖装配层是否监听消息
            // 落盘;若这里之前崩溃,resume 由 trace 重建:finished 的从
            // result ref 恢复,started 无 finished 的标 unknown,只有
            // scheduled 的标未执行(单子"消息落盘次序")。
            // P1-A(FA-01):回执口优先——持久提交的成败交回引擎;旧口只在
            // 没设回执口的装配上走(同一次触发只走一只口)。
            runtime::ToolResultsCommitReceipt results_receipt;
            if (wiring.on_tool_results_committed_receipt) {
                results_receipt = wiring.on_tool_results_committed_receipt(batch_id, message_for_callback);
            } else if (results_callback_armed) {
                wiring.on_tool_results_committed(batch_id, message_for_callback);
            }
            for (const std::string& execution_id : scheduled_ids) {
                ToolTraceEvent committed;
                committed.kind = ToolTraceEventKind::ResultCommitted;
                committed.batch_id = batch_id;
                committed.turn_id = wiring.turn_id;
                committed.execution_id = execution_id;
                committed.timestamp_ms = NowMsEpoch();
                wiring.on_tool_trace(committed);
            }
            if (results_receipt.status == runtime::ToolResultsCommitReceipt::Status::Failed) {
                // 硬失败:有结果的"模型可见 tool 消息"没写稳。结果已执行不可
                // 重做——撤回刚推进的内存 history(内存推进与持久接纳对齐,
                // 不得留一条盘上没有的"已提交输入"),本轮明败,不发下一份
                // 模型请求。降级(Degraded:主账正文已保住)放行,缺口由回执
                // 的 degraded_codes 与 doctor 另查。
                context_.PopMessageBack();
                const auto error = "轨迹账写盘失败,工具结果未落账: " + results_receipt.error_code +
                                   ",不发后续模型请求";
                if (side_effect_indeterminate || results_receipt.side_effect_indeterminate) return stop_unknown(error);
                return std::unexpected(error);
            }
        }

        // 异步工具 P2:完成信封回灌口(批次收口)——泵一把协调器,收割
        // worker 完成信封落账,新终态翻完成通知入规划器 mailbox(单 §7
        // "完成通知只入 mailbox";在途请求的结果留给下次边界)。放在批次
        // 收口的最后一步:结果链已提交,下一次步顶的请求边界就能选到。
        if (wiring.tool_batch_gate != nullptr) {
            wiring.tool_batch_gate->PumpBatchBoundary();
        }

        if (!batch_capacity_error.empty()) {
            const char* prefix =
                (batch_capacity_error.find("tool_batch.unestimated_media_or_reasoning") !=
                     std::string::npos &&
                 !unestimated_from_tool_result)
                    ? "会话历史或当前轮推理/媒体载荷超出可估算边界；工具结果已交持久化，不重跑、不发超限请求: "
                    : "新工具结果整批预算未通过；结果已交持久化，不重跑、不发超限请求: ";
            const auto error = std::string(prefix) + batch_capacity_error;
            if (side_effect_indeterminate) return stop_unknown(error);
            return std::unexpected(error);
        }
        if (side_effect_indeterminate) {
            return stop_unknown();
        }
        if (!action_error.empty()) return std::unexpected(action_error);
        if (interrupted || (cancel != nullptr && cancel->load())) {
            RunOutcome outcome{true, false, false, last_stop_reason, steps_used};
            outcome.output_budget = budget_report;
            return outcome;
        }
    }

    // 只有 profile_.max_steps_per_turn > 0(用户显式设了硬上限)才可能走到这里——无上限时
    // for 循环条件恒真,永远不会正常退出到这一行。预算耗尽不是错误:history
    // 里留着到限为止的全部来回,部分结果由调用方(子代理按 budget_exhausted
    // 收账)带走;主循环按老口径打一行"已达上限"。
    return RunOutcome{false, true, false, last_stop_reason, steps_used};
}

}  // namespace lubancode::agent
