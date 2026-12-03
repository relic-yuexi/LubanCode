// 请求级恢复(《子代理监督器、agent_watch 与停滞恢复设计》P0-1):主路与
// 子路共用的 provider 重试链。此前主、子请求错一次就明败——上游 429 一阵
// 风,七只子代理全断,靠人手写 handoff 救(2026-09-01 的教训)。这里把
// "哪类错可以安全重发、隔多久重发、几轮放弃"抽成一份,两路一起吃。
//
// 安全合同(单子 §8.1/§8.3):
//   * 一轮模型输出先进临时 assembler,合法终止才原子提交进 history;
//     断在半途的正文/半截 tool JSON 永不落地——send_stream 不归,就没提交。
//   * 因此"流中途失败"永远发生在提交边界之前,从同一 history 提交边界
//     重发是幂等的;已提交的 ToolResult 绝不重跑,恢复只重发模型请求。
//   * 用户取消(Cancelled)压过一切重试;退避等待中也能被打断。
//   * 总墙钟不因重试放宽:重试消耗的时间落在墙钟之内(墙钟到点照收)。
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "api/backend.hpp"
#include "api/types.hpp"

namespace lubancode::api {

// 一次逻辑请求的一次尝试(单子 §8.1)。committed_assistant_message 由
// 调用方在消息真正入 history 后补记(P0-0 的台账账),本结构自身只在
// 尝试期内活动。
struct ModelRequestAttempt {
    std::string logical_request_id;
    int attempt = 1;
    std::string history_commit_hash;  // 重发边界:同一逻辑请求的各尝试相同
    bool saw_headers = false;         // Backend 层不见头,首枚流事件即旁证
    bool saw_stream_event = false;
    bool committed_assistant_message = false;
    std::string error_code;  // 稳定码(ReasonCodeOfError),成功时为空
    std::chrono::milliseconds elapsed{0};     // 本逻辑请求已耗时(含退避)
    std::chrono::milliseconds backoff_ms{0};  // Retrying 相位即将等待的退避毫秒数,其余相位为 0
};

// 尝试相位(恢复账的事件流)。
enum class RequestAttemptPhase {
    Started,    // 第 N 次尝试发出
    Retrying,   // 本次失败且判定可安全重发,退避后重来(显示层据此丢半截流)
    Exhausted,  // 重试用尽或不可重试,按错误收口
    Succeeded,  // 本次尝试流式收口成功
};

// 稳定错误码:监督账/agent_watch/遥测共用,不带错误正文(单子 §五·11)。
// 形如 "network.connect_failed" / "http.429" / "cancelled"。
std::string ReasonCodeOfError(const Error& error);

// 重发边界的凭据:对请求的消息序列(条数 + 角色 + 内容尺寸)取短哈希。
// 不哈希正文全文——边界身份要的是"同一份 history 提交",尺寸序列足够指认,
// 长会话也不为记账多烧一遍全量散列。
std::string HistoryCommitHashOf(const Request& request);

// 可自动重试白名单(单子 §8.2):DNS/connect reset/TLS 瞬断(Network 类)、
// 408/429/500/502/503/504、首字节前超时，以及白名单内的 Api 稳定码。
// Cancelled/Parse、其余 HTTP 状态和确定性 Api code 不重试。provider 的 Retry-After 目前不经过 Backend 接口,拿不到——尊重
// 它这件事记在案,后端若将来透出,再在阶梯上叠加(不越过总墙钟)。
bool IsRetryableError(const Error& error);

// provider"输入超窗"稳定码集合(T12-D,V3-GAP-07):服务端确认本次请求
// 的输入装不下模型窗口。这类错误与瞬时故障分账——重发同一份输入只会再
// 被拒一次,恢复必须走"输入严格更小"的路(compact/降档/裁输入)。loop
// 与压缩客户端(SampleModelV3CompactClient)共用这一张表,不各抄一份。
bool IsInputContextOverflowCode(std::string_view api_code);

// 自部署端点的 HTTP 超窗识别(Terminal-Bench 自部署单):vLLM/SGLang/
// llama.cpp/Ollama 超窗时不给稳定码,只回 400/413 + 人话。状态码须是
// 400/413,报文(大小写不敏感)含各家固定的"上下文装不下"句子才算;普通
// 400(参数错、鉴权错)不误认。
bool IsHttpContextOverflowBody(int http_status, std::string_view body);

// 从超窗报文里读出服务端的真窗口:"maximum context length is N"(vLLM/
// OpenAI)、"model's context length (N tokens)"(SGLang)、"n_ctx": N
// (llama.cpp)。读不出正整数给空。
std::optional<std::size_t> ParseContextLimitFromOverflowBody(std::string_view body);

// 后端出口的补码:HttpStatus 错误且 IsHttpContextOverflowBody 命中、api_code
// 尚空时,补成 "context_length_exceeded",让它与官方 provider 超窗走同一条
// 恢复路(IsInputContextOverflowCode 那张表)。其余错误原样不动。
void TagHttpContextOverflow(Error& error);

// 重试阶梯:前五次失败分别等 1~2s / 4~8s / 15~30s / 30~60s /
// 60~120s,后续失败钳在 60~120s,均匀抖动;单次等待不超过 2 分钟。
// attempt = 刚失败的那次尝试号(1 起)。
std::chrono::milliseconds BackoffMsForAttempt(int attempt);

// 一条逻辑请求最多自动重试几次(不含首发)。
constexpr int kMaxRequestRetries = 10;

// 一条逻辑请求最多几次尝试(含首发):首发 + 10 次重试。
constexpr int kMaxRequestAttempts = 1 + kMaxRequestRetries;

// 代价高的网络失败(Terminal-Bench 超时单):kind == Network,且断在流已
// 开始之后(error.stream_started,或本次尝试见过流事件 saw_stream_event),
// 或无进展墙落锤(error.hard_timeout)。这类失败重发等于从头重生成整段
// 长输出——开源长思考模型一步就是几百秒,走满六次长阶梯单步能耗三十多
// 分钟。连接前失败、429/5xx、Api 稳定码不算,照旧走满阶梯。
bool IsCostlyNetworkFailure(const Error& error, bool saw_stream_event);

// 一条逻辑请求里,代价高的失败之后至多再重发几次(累计,不按连续算):
// 第 1、2 次代价高的失败仍重发,第 3 次即收口。
constexpr int kMaxCostlyFailureRetries = 2;

// 恢复环的重发判据(纯函数,单测直接调):attempt = 刚失败的尝试号(1 起),
// costly_failures = 连同本次在内,这条逻辑请求累计的代价高失败次数。
// 不可重试、尝试用尽、代价高失败超出 kMaxCostlyFailureRetries 三者任一
// 即不再重发。用户取消不归这里管(环里先判,压过一切)。
bool ShouldRetryAfterFailure(const Error& error, int attempt, int costly_failures);

struct RequestRecoveryHooks {
    // 恢复账出水口(空 = 没人记账,恢复照跑)。在发送线程上同步调。
    std::function<void(const ModelRequestAttempt&, RequestAttemptPhase)> on_attempt;
    // 测试时可注入 fake clock:记录/推进等待而不睡真实分钟。空则走生产
    // WaitBackoffCancellable(10ms 取消粒度)。返回 false 表示取消打断。
    std::function<bool(std::chrono::milliseconds, const std::atomic<bool>*)> wait_backoff;
};

// 单次尝试的执行体:调用方(AgentLoop::Run)自备 assembler/gates 等局部,
// 每次进入先重置(半截流就这么丢掉,不拼两段正文);顺手把首枚流事件等
// 旁证写进 attempt 账(恢复环每次尝试前会重置这些位)。
using AttemptSender = std::function<std::expected<void, Error>(ModelRequestAttempt&)>;

// 恢复环本体:策略(分类/阶梯/相位账)在这,机械(发流/攒消息)在调用方。
// 主路与子路共用——两路都经 AgentLoop::Run,那里把 assembler 重置与显示
// 回滚挂进 on_attempt(Retrying)。cancel:贯穿发送与退避等待的用户取消链,
// 置位即停,不再重试。
std::expected<void, Error> RunRequestWithRecovery(const AttemptSender& send_once,
                                                  const RequestRecoveryHooks& hooks,
                                                  const std::atomic<bool>* cancel = nullptr);

// 直发便捷路(不经 assembler 的调用方与单测):Backend 的一次 send_stream
// 当一次尝试,on_event 原样转发。
std::expected<void, Error> SendStreamWithRecovery(Backend& backend, const Request& request,
                                                  const std::function<void(const StreamEvent&)>& on_event,
                                                  const RequestRecoveryHooks& hooks,
                                                  const std::atomic<bool>* cancel = nullptr);

}  // namespace lubancode::api
