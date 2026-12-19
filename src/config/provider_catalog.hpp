#pragma once

#include <chrono>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "api/reasoning.hpp"
#include "config/config.hpp"

namespace lubancode::config {

inline constexpr int kProviderCatalogSchemaVersion = 2;
inline constexpr std::size_t kProviderCatalogMaxBytes = 2 * 1024 * 1024;
inline constexpr const char* kProviderCatalogUrl =
    "https://raw.githubusercontent.com/relic-yuexi/LubanCode/main/catalog/providers.json";

// 模型级原生引用能力(动态工具 P3·§四):目录 deferred_tools 段的解析体。
// 声明形状(providers.json / models.json 同一款):
//   "deferred_tools": {"mode": "native_reference", "tool_reference": true,
//                      "server_tool_search": "regex"}
// declared=true 才算声明了原生路(tool_reference=true 表示 wire 认
// defer_loading/tool_reference);server_tool_search 是搜索变体("regex"/
// "bm25",空 = 只声明引用能力、没声明服务端搜索)。目录不写 = 不声明,
// 装配层不开 native——不按厂名猜(单子红线 2)。
struct DeferredToolsCapability {
    bool declared = false;
    bool tool_reference = false;
    std::string server_tool_search;
};

// deferred_tools 段未知键的宽严(FD-08):providers.json 是能力事实源,
// additionalProperties=false,见未知键整段拒;用户 models.json 从宽,未知
// 键忽略不罚。至于坏段的失败范围(整份拒收 vs 只跳该条),那是入口的
// 上层政策,内核不管,由两侧各自保留。
enum class DeferredToolsUnknownKeys { Ignore, Reject };

// deferred_tools 能力段的共享解析内核(FD-08):providers.json 与用户
// models.json 同一份字段合同,此前两处手抄——一路 is_boolean() 先查再取,
// 一路 value() 直取,字段错形时一路受控报错、一路抛 nlohmann
// type_error,目录入口只在 JSON parse 周围接异常,后半段没人兜。收敛后
// 字段一律先查类型再取值,所有错形走同一错误通道,不再依赖 value() 的
// 类型转换。server_tool_search 空串按"只声明引用能力"放行(≡ 没写,
// 与 DeferredToolsCapability 的注释同一口径;providers.schema 的
// enum(regex|bm25)管源表更严,不冲突)。FD-05(模型协议窄合同从配置
// 总头剥离)的搬场接缝:本函数与 DeferredToolsCapability 自包含,不拖
// 本头里 Wire/ProviderConfig 那些配置总头类型。
std::expected<DeferredToolsCapability, std::string> ParseDeferredToolsCapability(
    const nlohmann::json& value, const std::string& where, DeferredToolsUnknownKeys unknown_keys);

struct ProviderCatalogModel {
    std::string id;
    std::string name;
    std::string description;
    std::optional<std::size_t> context_window_tokens;
    std::optional<std::size_t> max_context_window_tokens;  // 模型上限窗口(≠一般使用窗口)
    std::optional<std::size_t> max_output_tokens;
    std::string default_think;
    std::map<std::string, bool> capabilities;
    DeferredToolsCapability deferred_tools;
    lubancode::api::ReasoningConfig reasoning;
};

struct ProviderPreset {
    std::string id;
    std::string name;
    std::string description;
    Wire wire = Wire::Anthropic;
    std::string base_url;
    std::string key_env;
    std::string default_model;
    std::string model_reasoning_effort;
    bool native_web_search = false;
    bool prompt_caching = false;
    // stream_usage:该端支持 Chat 流式的 stream_options.include_usage(在
    // [DONE] 前多回一只完整 usage chunk)。有些兼容端不认 stream_options,
    // 所以按 provider 声明,默认不发;DeepSeek 等家置真。
    bool stream_usage = false;
    // reasoning_replay:Chat wire 的思考回传策略,"" / "never" / "tool_episode"
    // (语义见 api/chat/request.hpp)。DeepSeek 这类要求工具交互段回传
    // reasoning_content 的端配 "tool_episode";默认空 = never。
    std::string reasoning_replay;
    // reasoning_delta_field / reasoning_replay_field:Chat wire 思考字段的
    // 两枚名字声明(语义见 api/chat/request.hpp 的 ChatRequestOptions)。
    // 空 = 自动兼容(delta 侧两个别名都认) / 回传写 reasoning_content。
    // vLLM 0.27+/Qwen 这类端 delta 叫 reasoning、回传也只认 reasoning,
    // 两条都声明成 "reasoning"。
    std::string reasoning_delta_field;
    std::string reasoning_replay_field;
    // 落线方言(provider 级声明,模型级 reasoning.dialect 可逐字段覆写;
    // 语义见 api::ReasoningWireDialect)。空 = legacy 兼容路径(unverified)。
    lubancode::api::ReasoningWireDialect reasoning_dialect;
    std::string docs_url;
    nlohmann::json extra_body = nlohmann::json::object();
    std::map<std::string, std::string> extra_headers;
    std::vector<ProviderCatalogModel> models;

    const ProviderCatalogModel* FindModel(const std::string& model_id) const;
};

struct ProviderCatalog {
    int schema_version = kProviderCatalogSchemaVersion;
    std::string revision;
    std::vector<ProviderPreset> providers;
    std::string source_path;
    std::vector<std::string> warnings;

    const ProviderPreset* FindProvider(const std::string& id) const;
};

std::expected<ProviderCatalog, std::string> ParseProviderCatalogJson(
    const std::string& text, const std::string& source_path);

// 内置快照打底；缓存存在且合法时压过内置。坏缓存只添警告，不拦启动。
ProviderCatalog LoadProviderCatalog();

std::optional<std::string> ProviderCatalogCachePath();
bool ProviderCatalogCacheIsStale(std::chrono::hours max_age = std::chrono::hours(24));

struct ProviderCatalogRefresh {
    bool updated = false;
    bool not_modified = false;
    std::string cache_path;
    std::string revision;
};

std::expected<ProviderCatalogRefresh, std::string> RefreshProviderCatalog(
    int connect_timeout_ms = 3000, int request_timeout_secs = 10);

// 方言的人话形状(模型协议兼容实录矩阵单 P1):/think 与 /doctor effort
// 都拿它打印"这个模型最终在 wire 上长什么样",不只报抽象档位。空方言
// 返回空串(调用方自行打"兼容形状"那条)。
std::string DescribeReasoningDialect(const lubancode::api::ReasoningWireDialect& dialect);

// 跨 provider 借用目录推理档案时按当前连接 wire 收口:方言与当前 wire
// 相容则原样保留(如自定义 anthropic-messages 端借用 Claude 的
// output_config.effort);不相容则剥掉跨协议方言与 wire_dialect,只保留
// 抽象档位能力(supports_effort / supported_efforts / declined),交给目标
// wire 走自家原生字段(如 chat 的 reasoning_effort、responses 的 reasoning.effort)。
lubancode::api::ReasoningConfig AdaptReasoningForWire(lubancode::api::ReasoningConfig reasoning,
                                                      Wire wire);

// 从预设生一条本地 provider 配置。目录只给默认值，落盘后用户仍可自由改。
ProviderConfig ProviderConfigFromPreset(const ProviderPreset& preset);

// extra_headers 可写 ${LUBANCODE_API_KEY}，真正发请求前才替换，不把密钥写进目录。
std::map<std::string, std::string> ResolveProviderHeaderTemplates(
    const std::map<std::string, std::string>& headers, const std::string& api_key);

// 组装出站额外 HTTP 头:先展开 extra_headers 里的密钥占位符,再在 user_agent
// 非空时写入归一化后的 User-Agent(预设名自动展开为对应软件 UA,并先清理同名的
// 大小写异体键如 user-agent)。user_agent 为空时原样返回模板展开结果。
std::map<std::string, std::string> ResolveEffectiveProviderHeaders(
    const std::map<std::string, std::string>& headers, const std::string& api_key,
    std::string_view user_agent = {});

}  // namespace lubancode::config
