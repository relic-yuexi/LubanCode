// 中立层:把 Backend 吐出来的 StreamEvent 流,攒成一条完整的 assistant Message。
// StreamEvent 本身已经是与厂商无关的中立类型,这一层不关心事件是从 Anthropic
// 还是 Responses 翻译过来的——两个后端将来共用这一层。

#pragma once

#include <optional>
#include <string>
#include <vector>

#include "api/types.hpp"

namespace lubancode::api {

class MessageAssembler {
public:
    MessageAssembler() = default;
    explicit MessageAssembler(bool lenient_tool_args) : lenient_tool_args_(lenient_tool_args) {}

    // 喂一个事件:
    //   TextDelta         —— 拼进当前正在累积的文本块
    //   ThinkingDelta     —— 拼进当前正在累积的思考块(text + signature)
    //   ToolUseStart      —— 上一个块(多半是文本)先收尾,开一个新的 tool_use 块
    //   ToolUseInputDelta —— 拼进当前 tool_use 块的 input JSON 残片
    //   ContentBlockDone  —— 当前块收尾,追加进 content_
    //   MessageDone       —— 顺带把还没收尾的块也收个尾,再记下 stop_reason/usage
    //   MessageStart / StreamError —— 不影响攒出来的内容,静默忽略(StreamError
    //   如果调用方关心,自己在收到事件的时候另外处理,不劳这一层代传)
    void Feed(const StreamEvent& event);

    // 攒好的完整 assistant 消息,content 按内容块产生的先后顺序排列。
    Message BuildMessage() const;

    // 强制给还开着的块(文本或 tool_use)收尾,不等 ContentBlockDone/
    // MessageDone 事件到来。ESC 打断流式传输那种"半截话"场景专用:流被
    // cpr 从中间掐断,后面的收尾事件永远不会来了,调用方得手动催一下,
    // 不然半截文本会被 BuildMessage() 悄悄漏掉。正常收尾路径
    // (ContentBlockDone/MessageDone)不受影响,FinalizeCurrent() 本身
    // 对"没有任何开着的块"这种情况是空操作,重复调用安全。
    void FinalizeOpenBlock() { FinalizeCurrent(); }

    const std::string& stop_reason() const { return stop_reason_; }
    const Usage& usage() const { return usage_; }
    // provider 是否明报过 usage：取 UsageSnapshot 或 MessageDone 的
    // 显式位,与"五项是否非零"分开。老 wire 路径没置位便是 false,消费端
    // 要兼容就退回 usage() 的非零推断。
    bool usage_seen() const { return usage_seen_; }
    // 缓存读/写明报位(缓存用量按 Wire 归一单 C2):读取、写入各自分开,
    // 字段真在 wire 上出现过才算——只报写入不能证明读取为零,反之亦然。
    bool cache_read_seen() const { return cache_read_seen_; }
    bool cache_creation_seen() const { return cache_creation_seen_; }
    // provider 账目自相矛盾的人话(空 = 自洽):数字照攒,矛盾由消费端
    // 排除出精确比例并点名,不掩盖。
    const std::string& usage_anomaly() const { return usage_anomaly_; }
    const std::optional<::lubancore::usage::v1::Observation>& usage_observation() const {
        return usage_observation_;
    }
    const std::optional<std::string>& provider_response_id() const { return provider_response_id_; }

    // 入参兜底(开源模型坏 JSON 单):本地 tool_use 的入参先严格 parse,失败
    // 再宽松修补(tool_args_repair);修成的块带 input_repair,修不成的带
    // input_error(入参 {})。终帧 stop_reason 是长度截断时,修不成的与靠
    // 补齐末尾救回的块一律改判 input_error(截断),不许补齐执行。
    // 修补过/坏掉的块不进 completed_tool_uses()(不提前派发)。
    // tool_use 的 input JSON 拼完后解析失败时置位。就算解析失败,BuildMessage()
    // 依旧会给出可用的 Message——那个 tool_use 块的 input 会是个空对象,不会因为
    // 解析失败就丢数据、崩掉;调用方看 has_parse_error() 自己决定要不要额外报错。
    bool has_parse_error() const { return !parse_error_.empty(); }
    const std::string& parse_error() const { return parse_error_; }

    // 子代理空轨迹单 P0-F:收尾时仍无 id 的本地可执行 function call 被丢弃
    // 的枚数(终帧补 id 的合并在先,这里数的是补完仍缺的)。空 id 的调用
    // 不进 ToolUseBlock、不执行、不合成结果、不伪造 provider id——消费端
    // 见非零应把这份模型输出按畸形收口。
    int idless_tool_calls_dropped() const { return idless_tool_calls_dropped_; }

    // 流式提前档(异步工具单 P2 §7"后期提速"):到此刻已收尾(call_id 定型、
    // 参数 JSON 收齐)的本地可执行 tool_use 块,按完成序。批次闸门在
    // ContentBlockDone 的消费点查它,把完整 call item 交给闸门裁决"可不可
    // 提前派发"——JSON delta 半截、call_id 未定的块不在这份里,天然派
    // 不出去。重复终帧不会重复入列(块只收尾一次)。
    const std::vector<ToolUseBlock>& completed_tool_uses() const { return completed_tool_uses_; }

private:
    struct OpenText {
        std::string text;
    };
    struct OpenToolUse {
        int index = 0;  // wire 的 output/content block 下标(终帧按它合并身份)
        std::string id;
        std::string name;
        std::string partial_json;
        nlohmann::json caller = nullptr;
        // provider 标的 async 位(异步工具单 §3;responses 才有)。
        bool async_call = false;
        // 服务端工具搜索的调用(动态工具 P3):入参照走 input_json_delta 累积,
        // 收尾攒成 ServerToolUseBlock——那是 provider 执行过的事实,不是本地
        // 待执行的调用,与普通 ToolUseBlock 分家。
        bool is_server = false;
    };
    struct OpenThinking {
        std::string text;
        std::string signature;
        nlohmann::json responses_item = nullptr;
    };

    std::vector<ContentBlock> content_;
    std::vector<ToolUseBlock> completed_tool_uses_;
    std::optional<OpenText> open_text_;
    std::optional<OpenToolUse> open_tool_;
    std::optional<OpenThinking> open_thinking_;
    std::string stop_reason_;
    Usage usage_;
    bool usage_snapshot_seen_ = false;
    bool usage_seen_ = false;
    bool cache_read_seen_ = false;
    bool cache_creation_seen_ = false;
    std::string usage_anomaly_;
    std::optional<::lubancore::usage::v1::Observation> usage_observation_;
    std::optional<std::string> provider_response_id_;
    std::string parse_error_;
    // 截断嫌疑块(入参修不成,或靠补齐末尾才救回):content_ 下标 + 原文。
    // MessageDone 见长度截断即改判 input_error;收口即清。
    struct TruncationSuspect {
        std::size_t content_index = 0;
        std::string raw;
    };
    std::vector<TruncationSuspect> truncation_suspects_;
    int idless_tool_calls_dropped_ = 0;
    bool lenient_tool_args_ = true;

    void FinalizeCurrent();
};

}  // namespace lubancode::api
