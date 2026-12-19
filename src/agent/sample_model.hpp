// SampleModel 原语(骨架拆解单批一·病四):一次"无工具、单发"的模型采样。
//
// 六处同一个需求——goal evaluator、workflow llm 节点、会话起名、compact 的
// map/reduce、microcompact、记忆抽取——原先各自攒流、各自算 usage、各自兜
// 错,六份 send_stream 手稿只在提示拼装上不同。这册把"路"收成一份:拼
// api::Request -> (可选)看门狗 -> send_stream -> MessageAssembler 攒正文 ->
// usage/错误统一折算。提示拼装、输出校验、错误文案仍是各调用方的活——
// 重构的是路,不是行为。
//
// 放 agent/ 的理由:原语只依赖 api/(Backend/Assembler/Usage)加标准库;
// 六个调用方分布在 agent/app/runtime/workflow 四层,依赖方向
// workflow->agent、runtime->agent、app->agent 全部合法,放引擎屋人人够得
// 着。与 model_router.hpp 同屋正好成一对:那边管"该用谁"(路由决策纯
// 函数),这边管"怎么采"。
//
// 行为对账(六处旧口径逐一保留,改一处须回这里对账):
//   - usage 半截也出账:发送失败/流内错时 usage/text 照带回(旧路都是先
//     记账再判错,不许这里改成失败就丢账)。
//   - 流内 StreamError 折成 ErrorKind::Api + 原消息(compact/起名/抽取/
//     microcompact/evaluator 的旧折法);发送失败原样透传(kind 保留,
//     llm 节点靠 Cancelled 区分 cancelled/api_error)。
//   - 正文取 assembler 的 TextBlock 串,半截流(无收尾事件)先
//     FinalizeOpenBlock 再取——llm 节点旧路按裸 TextDelta 累加,半截文本
//     不许丢。
//   - duration_ms 从起跑(看门狗线程起前)量到收工(join 完),与起名/
//     抽取/microcompact 旧钟同一跨度;compact 的 map/reduce 不吃这份时长,
//     调用方自己按旧口径落账。

#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "accounting/purpose.hpp"  // RequestPurpose(Token 账本单 A1:旁路请求的用途)
#include "agent/loop.hpp"          // LoopBoundaryRecorder(Token 账本单 A1:公共 ModelRequestRecorder 口)
#include "agent/model_router.hpp"  // BackgroundCallAccounting:usage 出账的统一口径
#include "api/assembler.hpp"
#include "api/backend.hpp"
#include "api/types.hpp"

namespace lubancode::agent {

// 一次采样的入参。messages 一般就一条 user(compact 的 map/reduce 与全量
// 压缩要带消息列表,这是唯一的多人场);system 即各调用方拼好的指令。
struct SampleRequest {
    std::string model;
    std::string system;
    std::vector<api::Message> messages;
    std::optional<int> max_tokens;
    std::string reasoning_effort;   // 空 = 请求不带(cheap 路由的 effort 档)
    api::ReasoningConfig reasoning; // 模型推理档案(经 wire 收口后的方言与能力;空走 legacy)
    bool disable_thinking = false;  // true = 显式剥离内置与 extra_body 的思考参数(compact/标题等)
    // 可选预构建完整 wire 请求基座(同 provider+model 的 Fork 缓存复用 /compact 等):
    // 置值时以它为 wire 底本(完整保留 tools / load_mode / server_tool_search /
    // prompt_cache_key / reasoning_history / extra_body 等前缀缓存敏感字段),
    // 再叠加 max_tokens 与 disable_thinking 规则。默认 nullopt,既有调用方零变化。
    std::optional<api::Request> wire_base;
    // 可选 output_schema:设了以后采样成功时本地复检正文——解析成 JSON 再
    // 过一遍 schema(与工具入参同一只校验器)。注意这不上 wire:api 层的
    // 中立 Request 没有 output_schema 字段(四家协议各异,批六 API 合流再
    // 议),六处旧口径都是"schema 拼进提示词 + 调用方自查",这里给的是
    // 调用方自查之后的第二道本地后手。复检结果见 SampleResult::schema_ok。
    nlohmann::json output_schema = nlohmann::json();
    bool enforce_output_limit = false;  // Capacity-checked auxiliary requests.
};

// 一次采样的执行选项。
struct SampleOptions {
    // 外部取消链只借到调用返回。无预算时直接传入，不建线程；
    // 有预算时看门狗合并两路旗，按先升一方归因。
    const std::atomic<bool>* cancel = nullptr;
    // > 0 起看门狗:到点拉本地取消旗(与旧六处同一形状:steady clock 差 +
    // 100ms 轮询)。0 = 不起(compact 两处的旧路)。外部链与预算同时在场
    // 时两头盯(合并取消,见 sample_model.cpp):任一升起都掐流——旧
    // "外部链在场时超时不抢断"的死档已废。
    int timeout_secs = 0;
    // 外部取消链的升旗人申报(取消误报 ESC 单 Bug 1:四分归因的"谁升的
    // 旗")。默认 UserInterrupt——全库把交互层按键监听的旗递进来的路是
    // 多数;升旗人其实是宿主自己(起名精炼的看门狗/会话拆除一类内部停
    // 止)的调用方须如实申报 Internal,不许借默认值冤枉用户按键。
    OutputCancelSource cancel_source = OutputCancelSource::UserInterrupt;
    // ---- Token 账本单 A1(公共 ModelRequestRecorder,§11.2) ----
    // 非空时本次采样按 AgentLoop 同一套边界落账:prepared(带 purpose)
    // -> sent -> usage owner -> output 三态。旁路请求(compact 的
    // map/reduce、记忆抽取、会话起名、doctor 探针)从前只有内存账,
    // Journal 里一笔没有;接了这只口,usage 与 purpose 才有真账可对。
    // recorder 归调用方所有(轨迹会话的旁路桥),采样只借不持。
    LoopBoundaryRecorder* boundary_recorder = nullptr;
    // 本采样的请求用途(§6.2 十二值枚举)。recorder 为空时不读;调用方
    // 不知道用途就不许接 recorder——没有"全塞 main_turn"的路。
    accounting::RequestPurpose purpose = accounting::RequestPurpose::OtherHostRequest;
};

// 一次采样的产物。失败(!ok)时 text/usage 也照带回——半截流的账不许丢。
struct SampleResult {
    bool ok = false;
    api::Error error;  // !ok 时:发送失败原样(kind 保留),流内错折成 Api
    std::string text;  // assistant 正文(TextBlock 串,半截也保留)
    api::Usage usage;  // assembler 的账(MessageDone 为准)
    // 明报位优先；旧 Backend 未置位时仍兼容五项非零推断。明报全零不算缺位。
    bool usage_reported = false;
    // provider 在 MessageStart 一类帧里回的外部号(§6.1.2;空 = 没回)。
    // 只作对账,不顶 local request id。
    std::string provider_response_id;
    std::string stop_reason;  // Provider finish reason; empty means not reported.
    // 起跑到收工的墙钟(含看门狗全程);不计时口径的调用方(compact 的
    // map/reduce)不吃它。
    std::int64_t duration_ms = 0;
    // output_schema 复检账(请求没带 schema 时恒 true/空):采样成功但正文
    // 解析不动 JSON 或过不了 schema 时为 false,schema_error 给人话。这只
    // 是复检后手,不影响 ok——失败怎么收场由调用方定(旧六处各有兜底)。
    bool schema_ok = true;
    std::string schema_error;
    bool cache_read_reported = false;
    bool cache_creation_reported = false;
    std::string usage_anomaly;
    std::optional<::lubancore::usage::v1::Observation> usage_observation;
};

// 同步采样。看门狗启动与 Backend 三口异常折成 SampleResult；线程先 join 再返回。
// recorder、自身分配和本地 schema 校验不新增 noexcept 保证。
SampleResult SampleModel(api::Backend& backend, const SampleRequest& request, const SampleOptions& options = {});

// BackgroundCallAccounting 出账的唯一写法(六处各自手抄的累加/首报收成
// 一份):五项检查溢出后累加,逐字段留 coverage;旧 usage_reported 只置不撤,
// 不拿它证明字段齐全。duration_ms 不在此落——
// 各处口径不一(map/reduce 不计时,其余首包覆盖),调用方按旧口径自己写。
void AddSampleAccounting(BackgroundCallAccounting* accounting, const SampleResult& result);

// 判断模型是否属于"省略 thinking/output_config 会回落服务端默认高档(如 high)、
// 且不接受 thinking.type=disabled"的 adaptive-only 档位模型(如 Claude 5.5 系)。
bool IsAdaptiveOmitOffReasoning(const api::ReasoningConfig& reasoning);

// 为纯文本投影路径的 compact 采样决定思考配置:
//   1. 路由显式配置了非 off 档位(如 model_roles.cheap.effort="low"/"medium")时照用;
//   2. 未显式配置档位(或配置为 off)时:若目标模型是 adaptive-only 省略型
//      (IsAdaptiveOmitOffReasoning),显式传最低非 off 档位(如 "low"),防止省略
//      output_config.effort 后被上游默认回落到 "high";其余可真正关思考的模型维持
//      disable_thinking=true。
void ApplyCompactPlainTextReasoning(SampleRequest& sample,
                                    const std::string& explicit_route_effort,
                                    const api::ReasoningConfig& reasoning);

}  // namespace lubancode::agent
