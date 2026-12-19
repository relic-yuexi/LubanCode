// AnthropicBackend:对接 Anthropic Messages API(MiniMax 提供的兼容端点)。
// 拼 JSON、POST /v1/messages、边收边解析 SSE、逐个语义事件回调给上层。

#pragma once

#include <atomic>
#include <expected>
#include <functional>
#include <map>
#include <string>

#include <nlohmann/json.hpp>

#include "api/backend.hpp"
#include "api/types.hpp"
// FD-05:超时默认值(config::kDefault*)来自 config/model_protocol.hpp 这枚
// 零依赖小头,不再拖整份配置合同(Config/channels/hooks 都不进来)。
#include "config/model_protocol.hpp"

namespace lubancode::api::anthropic {

// 纯函数:把中立 Request 翻译成 Anthropic Messages API 的请求体 JSON
// (stream 恒为 true)。send_stream 内部就是调这个函数拼请求体——单独在头文件
// 里声明出来,只是为了让单测能直接调用、断言拼出来的 JSON 长什么样(比如
// M6.6 的 think 强度要不要出现在 "thinking" 字段里),不碰网络、不改变任何
// 线上行为。
// native_web_search:该端(ProviderConfig::native_web_search 镜像到
// Config::native_web_search)是否声明协议原生联网搜索,默认 false,跟
// Responses 那边的同名开关是同一个配置字段,这里各协议自己翻译成各自的
// tools 数组形状。
// extra_body:Config::extra_body(顶层单 provider 配置,或者切 provider 时
// 从 ProviderConfig::extra_body 镜像过来)——浅合并进请求体顶层,merge 点
// 在所有内置逻辑(thinking/native_web_search/messages/tools)拼完之后、
// 返回之前,键冲突时 extra_body 的值整个覆盖掉前面算出来的值,不做深合并。
// 默认空 object,等于不合并任何东西,现状行为零变化。
// prompt_caching:该端(ProviderConfig::prompt_caching 镜像到
// Config::prompt_caching)是否启用 Anthropic 显式前缀缓存断点
// (cache_control: {"type": "ephemeral"})。默认 false,保持纯字符串 system 与
// 无断点 messages,兼容不认 cache_control 的第三方端点与既有单测;置 true 时
// 在非空 system 与对话历史尾部/上轮边界打至多 3 枚断点(不超协议 4 枚上限)。
nlohmann::json BuildRequestJson(const Request& request, bool native_web_search = false,
                                 const nlohmann::json& extra_body = nlohmann::json::object(),
                                 WireMessageMap* wire_map = nullptr,
                                 bool prompt_caching = false);

// 内部消息序 -> wire messages 序的拍平对照(轨迹 v3 差距清单 §8.2 第 7
// 条)。与 BuildRequestJson 同一条拼装路产出(第四参传指针即得,不另写
// 影子逻辑):现行逐条对位——非 System 内部消息各落一条 wire 消息,
// System 顶置顶层 system 对照表里是空。供 v3 账 model.request.prepared
// 的 inputMessageRefs 对账/验尸,不假定内外数量一一相等。
WireMessageMap BuildMessageWireMap(const Request& request);

// 仅在“assistant(thinking + tool_use) -> user(tool_result)”这条续轮形状下
// 开原始 think 标签兼容门。纯函数，给单测钉住，免得兼容范围日后悄悄放宽。
bool ShouldRecoverTaggedThinking(const Request& request);

// 纯函数:把 extra_headers 覆盖/追加到一份基础 HTTP 头表里(key 精确匹配
// 大小写;真正发送时 cpr::Header 自身还会再做一层大小写不敏感的去重,这
// 里只管"配置里写的头名对不对得上基础头哪一条"这一步)。单独拆出来给
// 单测直接调用,不用真的发一次 HTTP 请求。
std::map<std::string, std::string> ApplyExtraHeaders(std::map<std::string, std::string> base,
                                                        const std::map<std::string, std::string>& extra_headers);

class AnthropicBackend : public Backend {
public:
    // base_url 形如 https://api.minimaxi.com/anthropic (不带结尾 /v1/messages);
    // auth_token 走 Authorization: Bearer 头(MiniMax 用这个,不是 x-api-key)。
    // M11(网络超时):connect_timeout_ms(连接超时,毫秒)、
    // stream_idle_timeout_secs(SSE 读空闲超时,秒,不是总时长上限)两个都有
    // 默认值,来自 config::kDefault*,main.cpp 用 Config 里实际生效的值调用。
    // request_hard_timeout_secs(cpr 并发挂死单):每枚请求的无进展墙(秒,
    // 0 = 不设)。connect/idle 两道闸只各管一段,真机现场出现过两道都不响、
    // 请求永挂的病(本机代理/TUN 截胡回环),这面墙是最后一道兜底——靠
    // ProgressCallback 对 steady_clock 比期限掐流,收到响应体字节即顺延
    // (长流不掐,见 NoProgressDeadline),不用 cpr::Timeout(那会把正常长流
    // 拦腰砍断)。默认值同样来自 config::kDefault*。
    // native_web_search:该端(ProviderConfig::native_web_search 镜像到
    // Config::native_web_search)是否声明协议原生联网搜索,默认 false。
    // extra_body/extra_headers:同上,从 Config 同名字段传进来,默认都是
    // 空(不合并/不加任何东西)。
    // prompt_caching:从 Config::prompt_caching 传入,控制是否注入显式
    // cache_control 断点,默认 false。
    AnthropicBackend(std::string base_url, std::string auth_token,
                      int connect_timeout_ms = config::kDefaultConnectTimeoutMs,
                      int stream_idle_timeout_secs = config::kDefaultStreamIdleTimeoutSecs,
                      bool native_web_search = false,
                      nlohmann::json extra_body = nlohmann::json::object(),
                      std::map<std::string, std::string> extra_headers = {},
                      int request_hard_timeout_secs = config::kDefaultRequestHardTimeoutSecs,
                      bool prompt_caching = false);

    std::expected<void, Error> send_stream(
        const Request& request,
        const std::function<void(const StreamEvent&)>& on_event,
        const std::atomic<bool>* cancel = nullptr) override;

    // 诊断模式的 wire 序列化(与 send_stream 同一条拼装路,见各 client.cpp)。
    std::string SerializeForDiagnostics(const Request& request) const override;

    // FD-02 窄口:最终出站状态一次拼成(出门体/有效上限/拍平映射同源),
    // 语义见 api/backend.hpp 的虚函数注释。上面三口与 send_stream 都从
    // 这份结果取数。
    PreparedWireRequest PrepareWireRequest(const Request& request) const override;

    // 拍平对照与 extra_body 覆盖后的有效输出上限(差距清单 §8.2 第 7/8
    // 条),语义见 api/backend.hpp 的虚函数注释。
    std::optional<WireMessageMap> BuildWireMessageMap(const Request& request) const override;
    EffectiveOutputLimit GetEffectiveOutputLimit(const Request& request) const override;
    void ForceMaxOutputTokensOverride(Request& request, int tokens) const override;

private:
    std::string base_url_;
    std::string auth_token_;
    int connect_timeout_ms_;
    int stream_idle_timeout_secs_;
    bool native_web_search_;
    nlohmann::json extra_body_;
    std::map<std::string, std::string> extra_headers_;
    int request_hard_timeout_secs_;
    bool prompt_caching_;
};

}  // namespace lubancode::api::anthropic
