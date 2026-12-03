// model_request_recovery.hpp 的实现:错误分型 -> 稳定码、白名单判定、
// 抖动阶梯与尝试环。退避等待复用 runtime::WaitBackoffCancellable 的可取消
// 睡(10ms 粒度),用户取消一置位立刻返回 false。
#include "api/model_request_recovery.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <mutex>
#include <optional>
#include <random>
#include <string_view>
#include <type_traits>
#include <variant>

#include "hooks/hash.hpp"  // Sha256Hex:边界凭据只留短哈希
#include "runtime/retry_backoff.hpp"  // WaitBackoffCancellable:可取消等待

namespace lubancode::api {

std::string HistoryCommitHashOf(const Request& request) {
    std::string material;
    material.reserve(request.messages.size() * 16);
    for (const auto& message : request.messages) {
        material += std::to_string(static_cast<int>(message.role));
        material.push_back(':');
        std::size_t bytes = 0;
        for (const auto& block : message.content) {
            bytes += std::visit(
                [](const auto& b) -> std::size_t {
                    using T = std::decay_t<decltype(b)>;
                    if constexpr (std::is_same_v<T, TextBlock>) {
                        return b.text.size();
                    } else if constexpr (std::is_same_v<T, ThinkingBlock>) {
                        return b.text.size() + b.signature.size() +
                       (b.responses_item.is_null() ? 0 : b.responses_item.dump().size());
                    } else if constexpr (std::is_same_v<T, RedactedThinkingBlock>) {
                        // 加密思考块(轨迹 v3 差距清单 §8.2 第 6 条)计入
                        // 历史提交指纹——同一份历史换个载荷也算变了。
                        return b.data.size();
                    } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
                        return b.id.size() + b.name.size() + b.input.dump().size();
                    } else if constexpr (std::is_same_v<T, ToolResultBlock>) {
                        return b.tool_use_id.size() + b.content.size();
                    } else if constexpr (std::is_same_v<T, ImageBlock>) {
                        return b.data.size();
                    } else {
                        return 0;
                    }
                },
                block);
        }
        material += std::to_string(bytes);
        material.push_back(';');
    }
    return hooks::Sha256Hex(material).substr(0, 16);
}

std::string ReasonCodeOfError(const Error& error) {
    switch (error.kind) {
        case ErrorKind::Network:
            // 网络类不再细分文案:连接类/空闲类的原文留在 message 里给人看,
            // 稳定码只认一层(network.*)。
            return "network.error";
        case ErrorKind::HttpStatus:
            return "http." + std::to_string(error.http_status);
        case ErrorKind::Parse:
            return "protocol.parse";
        case ErrorKind::Api:
            return error.api_code.empty() ? "api.error" : "api." + error.api_code;
        case ErrorKind::Cancelled:
            return "cancelled";
    }
    return "unknown";
}

bool IsInputContextOverflowCode(std::string_view api_code) {
    // T12-D(V3-GAP-07):provider 输入超窗稳定码。只认明确说"输入太长"的
    // 码——HTTP 400 文案里提 context 一类模糊匹配不进表,宁可漏认走普通
    // 失败路,不冒充超窗触发恢复。
    static constexpr std::string_view kOverflowCodes[] = {
        "context_length_exceeded", "context_window_exceeded", "input_context_overflow",
    };
    return std::find(std::begin(kOverflowCodes), std::end(kOverflowCodes), api_code) !=
           std::end(kOverflowCodes);
}

namespace {

// 超窗报文比对用的 ASCII 小写副本(各家文案大小写不一)。
std::string LowerAsciiCopy(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

}  // namespace

bool IsHttpContextOverflowBody(int http_status, std::string_view body) {
    // 自部署端点(vLLM/SGLang/llama.cpp/Ollama)超窗不发稳定码,只回
    // HTTP 400/413 + 一段人话。这里按状态码收口,再认几句各家固定文案;
    // 文案只收"明说上下文装不下"的句子,单提 context/token 的不算。
    if (http_status != 400 && http_status != 413) return false;
    static constexpr std::string_view kOverflowPhrases[] = {
        "context_length_exceeded",                // OpenAI 及照抄它的兼容端(400 体里的 code)
        "context_window_exceeded",
        "input_context_overflow",
        "maximum context length",                 // vLLM / OpenAI:maximum context length is N tokens
        "context length exceeded",                // SGLang / 各家转发层
        "exceeds the context window",
        "exceeds the available context size",     // llama.cpp server
        "exceed_context_size_error",              // llama.cpp server 的 type
        "longer than the model's context length", // SGLang:input (M tokens) is longer than ...
        "exceeds the context length",             // Ollama
        "prompt is too long",                     // Anthropic 系:prompt is too long: M tokens > N maximum
    };
    const std::string lowered = LowerAsciiCopy(body);
    for (const auto phrase : kOverflowPhrases) {
        if (lowered.find(phrase) != std::string::npos) return true;
    }
    return false;
}

std::optional<std::size_t> ParseContextLimitFromOverflowBody(std::string_view body) {
    // 能报出窗口数的三种写法:vLLM/OpenAI 的 "maximum context length is N",
    // SGLang 的 "model's context length (N tokens)",llama.cpp 错误体里的
    // "n_ctx": N。标记后只容空白/冒号,紧接的数字(允许千分位逗号)
    // 才算;读不出正整数就给空,不猜。
    static constexpr std::string_view kMarkers[] = {
        "maximum context length is",
        "model's context length (",
        "\"n_ctx\"",
    };
    const std::string lowered = LowerAsciiCopy(body);
    for (const auto marker : kMarkers) {
        std::size_t pos = lowered.find(marker);
        while (pos != std::string::npos) {
            std::size_t i = pos + marker.size();
            while (i < lowered.size() && (lowered[i] == ' ' || lowered[i] == ':' || lowered[i] == '\t')) ++i;
            std::size_t value = 0;
            bool any_digit = false;
            bool overflowed = false;
            while (i < lowered.size()) {
                const char c = lowered[i];
                if (c >= '0' && c <= '9') {
                    any_digit = true;
                    if (value > (static_cast<std::size_t>(1) << 40)) overflowed = true;
                    value = value * 10 + static_cast<std::size_t>(c - '0');
                } else if (c == ',' && any_digit && i + 1 < lowered.size() && lowered[i + 1] >= '0' &&
                           lowered[i + 1] <= '9') {
                    // 千分位:"131,072 tokens"
                } else {
                    break;
                }
                ++i;
            }
            if (any_digit && !overflowed && value > 0) return value;
            pos = lowered.find(marker, pos + marker.size());
        }
    }
    return std::nullopt;
}

void TagHttpContextOverflow(Error& error) {
    // 只给 HTTP 状态类错误补码:Api 类本就带 provider 稳定码,不覆写。
    // 补上 context_length_exceeded 后,下游(loop 的 SendOverflow 相、压缩
    // 客户端)认 IsInputContextOverflowCode 那一张表即可,不另开分支。
    if (error.kind != ErrorKind::HttpStatus || !error.api_code.empty()) return;
    if (IsHttpContextOverflowBody(error.http_status, error.message)) {
        error.api_code = "context_length_exceeded";
    }
}

bool IsRetryableError(const Error& error) {
    switch (error.kind) {
        case ErrorKind::Network:
            // DNS/连接被拒/复位/TLS 瞬断/首字节前超时/流空闲超时都归
            // Network(见 ClassifyNetworkError)。流空闲重发之所以安全:
            // assistant 消息只在 send_stream 归队后才提交,断流时永不落地。
            return true;
        case ErrorKind::HttpStatus:
            return error.http_status == 408 || error.http_status == 429 || error.http_status == 500 ||
                   error.http_status == 502 || error.http_status == 503 || error.http_status == 504;
        case ErrorKind::Api: {
            // 兼容端 HTTP 200 + error 事件的真实稳定码。只放瞬时上游/容量/
            // 内部故障；鉴权、无效请求、权限与不存在等确定性错误不在表中。
            static constexpr std::string_view kRetryableApiCodes[] = {
                "upstream_error", "server_error", "overloaded_error", "overloaded",
                "model_overloaded", "internal_error", "internal_server_error",
            };
            return std::find(std::begin(kRetryableApiCodes), std::end(kRetryableApiCodes), error.api_code) !=
                   std::end(kRetryableApiCodes);
        }
        case ErrorKind::Parse:
        case ErrorKind::Cancelled:
            return false;
    }
    return false;
}

bool IsCostlyNetworkFailure(const Error& error, bool saw_stream_event) {
    if (error.kind != ErrorKind::Network) {
        return false;
    }
    // 传输层旁证(收到过 2xx 正文/无进展墙落锤)与恢复环旁证(见过流事件)
    // 任一成立即算:前者认得"字节到了、事件还没拼出来"的半帧,后者兜住
    // 不经 PostSseStream 的后端。
    return error.stream_started || error.hard_timeout || saw_stream_event;
}

bool ShouldRetryAfterFailure(const Error& error, int attempt, int costly_failures) {
    if (attempt >= kMaxRequestAttempts || !IsRetryableError(error)) {
        return false;
    }
    return costly_failures <= kMaxCostlyFailureRetries;
}

std::chrono::milliseconds BackoffMsForAttempt(int attempt) {
    // 五档长退避:低高界内均匀抖动,同时断的多只任务不会齐步拥上去。
    // 表外也钳在最后一档,保证任何单次等待都不越过 2 分钟。
    static constexpr std::array<std::pair<int, int>, 5> kRangesMs{{
        {1000, 2000},
        {4000, 8000},
        {15000, 30000},
        {30000, 60000},
        {60000, 120000},
    }};
    static std::mutex rng_mutex;
    static std::mt19937_64 engine{std::random_device{}()};
    const std::size_t index = static_cast<std::size_t>(std::clamp(attempt, 1, 5) - 1);
    const auto [low_ms, high_ms] = kRangesMs[index];
    std::lock_guard<std::mutex> lock(rng_mutex);
    std::uniform_int_distribution<int> dist(low_ms, high_ms);
    return std::chrono::milliseconds(dist(engine));
}

namespace {

std::string NextLogicalRequestId() {
    // 逻辑请求号:进程内单调递增,拼一条足够对账的稳定 id。不用时间戳——
    // 多线程同毫秒会撞,单调计数天然唯一。
    static std::mutex id_mutex;
    static std::uint64_t next_id = 0;
    std::lock_guard<std::mutex> lock(id_mutex);
    return "req-" + std::to_string(++next_id);
}

}  // namespace

std::expected<void, Error> RunRequestWithRecovery(const AttemptSender& send_once,
                                                  const RequestRecoveryHooks& hooks,
                                                  const std::atomic<bool>* cancel) {
    ModelRequestAttempt attempt;
    attempt.logical_request_id = NextLogicalRequestId();
    const auto request_started_at = std::chrono::steady_clock::now();
    const auto emit = [&](RequestAttemptPhase phase) {
        attempt.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - request_started_at);
        if (hooks.on_attempt) {
            hooks.on_attempt(attempt, phase);
        }
    };
    // 代价高失败的累计账(流中途断/无进展墙落锤),封顶见 ShouldRetryAfterFailure。
    int costly_failures = 0;
    for (attempt.attempt = 1;; ++attempt.attempt) {
        attempt.saw_stream_event = false;
        attempt.saw_headers = false;
        attempt.error_code.clear();
        attempt.backoff_ms = std::chrono::milliseconds{0};
        emit(RequestAttemptPhase::Started);
        auto result = send_once(attempt);
        if (result.has_value()) {
            emit(RequestAttemptPhase::Succeeded);
            return result;
        }
        attempt.error_code = ReasonCodeOfError(result.error());
        const bool user_cancelled =
            result.error().kind == ErrorKind::Cancelled || (cancel != nullptr && cancel->load());
        if (user_cancelled) {
            // 用户停止压过自动恢复(单子不变量 10):立即停,原样交回。
            emit(RequestAttemptPhase::Exhausted);
            return result;
        }
        if (IsCostlyNetworkFailure(result.error(), attempt.saw_stream_event)) {
            ++costly_failures;
        }
        if (!ShouldRetryAfterFailure(result.error(), attempt.attempt, costly_failures)) {
            emit(RequestAttemptPhase::Exhausted);
            return result;
        }
        const auto wait = BackoffMsForAttempt(attempt.attempt);
        attempt.backoff_ms = wait;
        emit(RequestAttemptPhase::Retrying);
        const bool waited = hooks.wait_backoff ? hooks.wait_backoff(wait, cancel)
                                                : runtime::WaitBackoffCancellable(wait, cancel);
        if (!waited) {
            // 退避中被取消:按取消收口,不让"停了还在重试"穿透出去。
            return std::unexpected(Error{ErrorKind::Cancelled, "重试等待中被取消", 0});
        }
        if (cancel != nullptr && cancel->load()) {
            return std::unexpected(Error{ErrorKind::Cancelled, "重试等待中被取消", 0});
        }
    }
}

std::expected<void, Error> SendStreamWithRecovery(Backend& backend, const Request& request,
                                                  const std::function<void(const StreamEvent&)>& on_event,
                                                  const RequestRecoveryHooks& hooks,
                                                  const std::atomic<bool>* cancel) {
    return RunRequestWithRecovery(
        [&backend, &request, &on_event, cancel](ModelRequestAttempt& attempt) {
            return backend.send_stream(
                request,
                [&on_event, &attempt](const StreamEvent& event) {
                    // 首枚流事件即"到过字节"的旁证:恢复环每次尝试前重置,
                    // 这里见第一枚就记。
                    if (!attempt.saw_stream_event) {
                        attempt.saw_stream_event = true;
                        attempt.saw_headers = true;
                    }
                    on_event(event);
                },
                cancel);
        },
        hooks, cancel);
}

}  // namespace lubancode::api
