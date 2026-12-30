#include "api/anthropic/client.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <optional>
#include <type_traits>
#include <utility>

#include <nlohmann/json.hpp>

#include "api/anthropic/events.hpp"
#include "api/http_stream_transport.hpp"  // 批六:PostSseStream/DumpRequestBody,四家共用的传输骨架
#include "api/model_request_recovery.hpp"  // TagHttpContextOverflow:自部署端点超窗 400 补码
#include "api/sse_framing.hpp"
#include "platform/log_sink.hpp"  // BuildThinkingJson 的档位警告仍在这边打

namespace lubancode::api::anthropic {

using nlohmann::json;

namespace {

// 四角色拍平(轨迹 v3 第一棒,§4.46 目标映射):wire 只有 user/assistant
// 两角。assistant 直传;user 与 tool 都落 user 容器——tool 角色的
// tool_result 块在协议里本就是 user 消息的内容块,相邻 tool 不合并
// (合同册钉死的现行基线)。system 不落 messages:BuildRequestJson 的
// 消息循环把它顶置到顶层 system;防御性到达这里也折 user,不造第三角。
std::string RoleToString(Role role) {
    return role == Role::Assistant ? "assistant" : "user";
}

json ContentBlockToJson(const ContentBlock& block) {
    return std::visit(
        [](const auto& b) -> json {
            using T = std::decay_t<decltype(b)>;
            if constexpr (std::is_same_v<T, TextBlock>) {
                return json{{"type", "text"}, {"text", b.text}};
            } else if constexpr (std::is_same_v<T, ImageBlock>) {
                if (!b.provider_file_ref.empty()) {
                    return json{{"type", "image"},
                                {"source", json{{"type", "file"}, {"file_id", b.provider_file_ref}}}};
                }
                return json{{"type", "image"},
                            {"source", json{{"type", "base64"}, {"media_type", b.media_type}, {"data", b.data}}}};
            } else if constexpr (std::is_same_v<T, ToolUseBlock>) {
                json j{{"type", "tool_use"}, {"id", b.id}, {"name", b.name}, {"input", b.input}};
                // PTC 的调用方标识(动态工具 P3·§7.2):wire 给过非缺省 caller 的照原样带回,
                // 没给或缺省 {"type":"direct"} 不造字段。
                if (HasReplayableToolCaller(b.caller)) {
                    j["caller"] = b.caller;
                }
                return j;
            } else if constexpr (std::is_same_v<T, ToolResultBlock>) {
                // 工具结果图片回喂(协议原生):tool_result 的 content 可以是
                // 块数组,内嵌 image 块——出处 platform.claude.com/docs/en/
                // agents-and-tools/tool-use/implement-tool-use("content ...
                // a list of nested content blocks ... can use the text, image,
                // or document types");computer use 的截图回喂就是走这条路。
                // 上限(vision 文档):单图 10MB base64、8000x8000、四 MIME,
                // 重灌侧的帽(5MiB/8000px)比它更紧,这里不再复查。
                // wire_base64 非空(重灌成功)才上数组,文本投影放第一块;
                // 空则走旧字符串投影——与未重灌的从前逐字节一致,老钉子不红。
                json images = json::array();
                for (const auto& rich : b.blocks) {
                    if (const auto* image = std::get_if<tools::ImageContent>(&rich);
                        image != nullptr && !image->wire_base64.empty()) {
                        images.push_back(json{
                            {"type", "image"},
                            {"source", json{{"type", "base64"},
                                             {"media_type", image->mime_type},
                                             {"data", image->wire_base64}}}});
                    }
                }
                json j{{"type", "tool_result"}, {"tool_use_id", b.tool_use_id}};
                if (images.empty()) {
                    j["content"] = b.content;
                } else {
                    json content = json::array();
                    content.push_back(json{{"type", "text"}, {"text", b.content}});
                    content.insert(content.end(), images.begin(), images.end());
                    j["content"] = std::move(content);
                }
                if (b.is_error) {
                    j["is_error"] = true;
                }
                return j;
            } else if constexpr (std::is_same_v<T, ThinkingBlock>) {
                // 续会话重放历史时 thinking 块必须带 signature,否则第二轮
                // 会被服务端以 400 拒掉。兼容端回的空签名照实回传(差距清单
                // §8.2 第 6 条),不虚构非空签名。
                return json{{"type", "thinking"}, {"thinking", b.text}, {"signature", b.signature}};
            } else if constexpr (std::is_same_v<T, RedactedThinkingBlock>) {
                // 加密思考块(差距清单 §8.2 第 6 条、单子 §4.42):不透明
                // data 原样回传,无损续会话——不解、不压文本、不丢块。
                return json{{"type", "redacted_thinking"}, {"data", b.data}};
            } else if constexpr (std::is_same_v<T, ModelImageBlock>) {
                // 模型输出图片的替身:引用翻短文本标记,base64 不回传。
                return json{{"type", "text"}, {"text", ModelImageReplayText(b)}};
            } else if constexpr (std::is_same_v<T, ServerToolUseBlock>) {
                // 服务端工具搜索(动态工具 P3·§7.2):provider 执行过的调用事实,
                // 下一轮原样回传(官方要求 assistant content 不改,含这对块)。
                // 绝不给它的 srvtoolu_ id 配 tool_result——服务端会 400。
                return json{{"type", "server_tool_use"}, {"id", b.id}, {"name", b.name}, {"input", b.input}};
            } else if constexpr (std::is_same_v<T, ServerToolResultBlock>) {
                // 搜索结果块:嵌套 content(含 tool_reference / error)原样回传,
                // 不压文本(单子红线 9:不把原生块压成普通文字假称支持)。
                return json{{"type", "tool_search_tool_result"},
                            {"tool_use_id", b.tool_use_id},
                            {"content", b.content}};
            }
        },
        block);
}

// M6.6/M10:think 档位 -> Anthropic 风格 thinking 参数。实测(MiniMax-M3 真实
// anthropic 兼容端点 /anthropic/v1/messages)确认支持
// {"type":"enabled","budget_tokens":N} / {"type":"disabled"},HTTP 200,
// 且 enabled 时真的返回 thinking 内容块——所以这里走"接受并映射"这条路,
// 不是"协议不支持,打警告跳过"那条路。
// M10:config/命令行层不再限死档位取值(responses wire 原样透传任意字符串,
// 由服务商自己判断合不合法);但 anthropic wire 走的是自家的 thinking 参数,
// 只认 budget_tokens 这个数字,没法"原样透传"一个任意字符串,所以内置一张
// 映射表:none/low/medium/high/xhigh/max。档位 -> budget_tokens 的具体数字
// 是任务明确交给这里自己定的一个设计选择(原话"档位→budget 映射你定"),
// 选的是 1k/4k/16k/32k/48k 这组常见量级,越往上思考预算越宽裕;唯一的硬
// 约束是 Anthropic 要求 budget_tokens 必须小于 max_tokens(不然思考预算比
// 整个回复上限还大,没意义、也可能被端点拒绝),所以这里按
// request.max_tokens 兜底夹一下,budget 超过 max_tokens 时退化成
// "max_tokens 留 256 给正文,剩下全给思考",绝不出现 budget >= max_tokens
// 的组合。映射表之外的档位名字(比如用户在 responses wire 下用惯了、后来
// 切到 anthropic wire 的自定义字符串):不报错、不崩,只打一行警告到
// stderr,当没设置处理(不发 thinking 字段),留给上层继续跑完这一轮。
// 新式 Claude Messages 用 adaptive thinking + output_config.effort(P1 起
// 由方言声明;旧目录的 wireDialect=="effort" 兼容折算)。
bool UsesAdaptiveEffort(const Request& request) {
    return request.reasoning.dialect.effort_path == "output_config.effort" ||
           request.reasoning.wire_dialect == "effort";
}

std::optional<json> BuildThinkingJson(const Request& request) {
    if (request.reasoning_effort.empty()) {
        return std::nullopt;
    }
    // 巡检单 P2:目录明说不吃推理的模型(纯生成类)不发 thinking——
    // legacy 路径(档案空)照旧,显式 declined 的整个字段缺席。
    if (request.reasoning.declined) {
        return std::nullopt;
    }
    const std::string lower = LowerReasoningEffort(request.reasoning_effort);
    if (ReasoningEffortIsOff(lower, request.reasoning)) {
        // Claude 5.5 等强制 adaptive 模型不认 thinking.type="disabled"(服务端明文
        // "requires adaptive thinking or thinking.type=between_tools; omit thinking
        // or use one of those modes"):方言显式 toggle_off="omit",或调用方自建
        // toggle_on="adaptive" 且未指定 disabled 时,关思考一律省略 thinking 键。
        if (request.reasoning.dialect.toggle_off == "omit" ||
            (request.reasoning.dialect.toggle_on == "adaptive" &&
             request.reasoning.dialect.toggle_off != "disabled")) {
            return std::nullopt;
        }
        return json{{"type", "disabled"}};
    }

    // output_config 在 BuildRequestJson 里写；这里先落 thinking 开关。
    if (UsesAdaptiveEffort(request)) {
        return json{{"type", "adaptive"}};
    }

    const bool known_legacy = lower == "low" || lower == "medium" || lower == "high" ||
                              lower == "xhigh" || lower == "extra" || lower == "max" ||
                              lower == "auto";
    if (request.reasoning.empty() && !known_legacy) {
        platform::LogSink::Instance().Warn(
            "anthropic", "协议下无此档映射,已忽略: " + request.reasoning_effort);
        return std::nullopt;
    }

    // max_tokens 必填(anthropic):unset 时落公开兜底(见
    // kRequiredMaxOutputTokensFallback 注释),预算夹逼拿兜底后的有效值算。
    const int effective_max_tokens = request.max_tokens.value_or(kRequiredMaxOutputTokensFallback);

    const int budget = ReasoningBudgetForEffort(request.reasoning, lower, effective_max_tokens);

    return json{{"type", "enabled"}, {"budget_tokens", budget}};
}

// 显式前缀缓存断点判定(Anthropic / 百炼 Messages 兼容规范):
//   - 允许挂 cache_control 的消息内容块:非空 text、tool_result、tool_use;
//   - 严禁挂 cache_control 的块:thinking / redacted_thinking(官方 400)、
//     空字符串 text(官方 400)、server_tool_use / tool_search_tool_result
//     (服务端自管块)、image(部分兼容端 schema 不收,且紧随其后的 user/
//     tool_result 断点一样能把前序图片卷进缓存前缀)。
bool IsCacheableMessageBlock(const json& block) {
    if (!block.is_object() || block.contains("cache_control")) {
        return false;
    }
    const std::string type = block.value("type", std::string());
    if (type == "text") {
        return !block.value("text", std::string()).empty();
    }
    return type == "tool_result" || type == "tool_use";
}

std::optional<std::pair<std::size_t, std::size_t>> FindLastCacheableBlock(const json& messages,
                                                                          std::size_t end_exclusive) {
    if (!messages.is_array()) {
        return std::nullopt;
    }
    const std::size_t bound = (std::min)(end_exclusive, messages.size());
    for (std::size_t i = bound; i > 0; --i) {
        const std::size_t msg_idx = i - 1;
        const auto& msg = messages[msg_idx];
        if (!msg.is_object()) {
            continue;
        }
        const auto content_it = msg.find("content");
        if (content_it == msg.end() || !content_it->is_array()) {
            continue;
        }
        for (std::size_t j = content_it->size(); j > 0; --j) {
            const std::size_t blk_idx = j - 1;
            if (IsCacheableMessageBlock((*content_it)[blk_idx])) {
                return std::pair{msg_idx, blk_idx};
            }
        }
    }
    return std::nullopt;
}

// 注入 Anthropic 显式前缀缓存断点(cache_control: {"type": "ephemeral"}):
//   1) system 非空时升格为单元素 text 块数组并挂断点(同时把前序 eager tools
//      一并封进首段缓存前缀,不直接碰 tools 数组,与 defer_loading 零冲突);
//   2) messages 至多挂两枚断点:
//      - 尾部断点:整段 messages 最后一个可缓存块,供下一轮请求命中;
//      - 上轮边界断点:若尾部断点前存在 assistant 消息,取最后一条 assistant
//        之前的最后一个可缓存块(精确对齐上一轮请求写下的尾部断点,兼容不自
//        动回溯 20 块的显式缓存实现);若尚无 assistant(如双消息固定前缀探
//        针),取尾部消息之前的最后一个可缓存块。
//   全请求至多 1 + 2 = 3 枚断点,严格低于协议 4 枚上限。
void ApplyPromptCaching(json& body) {
    const json ephemeral{{"type", "ephemeral"}};
    if (auto sys_it = body.find("system");
        sys_it != body.end() && sys_it->is_string() && !sys_it->get<std::string>().empty()) {
        std::string sys_text = sys_it->get<std::string>();
        *sys_it = json::array({json{
            {"type", "text"},
            {"text", std::move(sys_text)},
            {"cache_control", ephemeral},
        }});
    }

    auto msgs_it = body.find("messages");
    if (msgs_it == body.end() || !msgs_it->is_array() || msgs_it->empty()) {
        return;
    }
    json& messages = *msgs_it;
    const auto tail_pos = FindLastCacheableBlock(messages, messages.size());
    if (!tail_pos.has_value()) {
        return;
    }
    messages[tail_pos->first]["content"][tail_pos->second]["cache_control"] = ephemeral;

    std::size_t prev_search_end = tail_pos->first;
    for (std::size_t i = tail_pos->first; i > 0; --i) {
        const std::size_t idx = i - 1;
        if (messages[idx].is_object() && messages[idx].value("role", std::string()) == "assistant") {
            prev_search_end = idx;
            break;
        }
    }
    if (const auto prev_pos = FindLastCacheableBlock(messages, prev_search_end); prev_pos.has_value()) {
        messages[prev_pos->first]["content"][prev_pos->second]["cache_control"] = ephemeral;
    }
}

}  // namespace

// 拼出 Anthropic Messages API 的请求体(stream: true 恒开,M1 只走流式)。
// 声明在 client.hpp 里,单测用;线上代码路径(send_stream)也是调这个函数。
// wire_map 非空时,消息拍平的下标对照(差距清单 §8.2 第 7 条)随拼装
// 同路产出——只观察、不影响出口 JSON 一个字节。
json BuildRequestJson(const Request& request, bool native_web_search, const json& extra_body,
                      WireMessageMap* wire_map, bool prompt_caching) {
    json body;
    body["model"] = request.model;
    // max_tokens 是 anthropic 协议的必填字段:unset 时落公开兜底
    // (kRequiredMaxOutputTokensFallback,三级声明都缺席才轮到它),不藏
    // 魔数;想改上限走配置 agent.max_output_tokens 或目录声明。
    body["max_tokens"] = request.max_tokens.value_or(kRequiredMaxOutputTokensFallback);
    body["stream"] = true;

    // 四角色换骨(v3 第一棒):System 角色消息是上下文根,不落 messages,
    // 文本顶置进顶层 system(§4.46:当前有效 system 顶层一份,messages 里
    // 不重复注入)。Request::system 是现行两角色路径的唯一 system 入口,
    // 共存期它先行,System 消息按消息序接在其后("\n" 连接,空段不造)。
    // System 消息只取 TextBlock——v3 §1.2 的 system 就是 soul/规则文本,
    // 富块 system 后续棒次需要再扩,这里不悄悄丢也不硬造块数组。
    std::string system_text = request.system;
    for (const auto& message : request.messages) {
        if (message.role != Role::System) {
            continue;
        }
        for (const auto& block : message.content) {
            if (const auto* text = std::get_if<TextBlock>(&block);
                text != nullptr && !text->text.empty()) {
                if (!system_text.empty()) {
                    system_text += "\n";
                }
                system_text += text->text;
            }
        }
    }
    if (!system_text.empty()) {
        body["system"] = std::move(system_text);
    }

    if (!request.disable_thinking) {
        if (const auto thinking = BuildThinkingJson(request); thinking.has_value()) {
            body["thinking"] = *thinking;
        }
        if (!request.reasoning_effort.empty() && UsesAdaptiveEffort(request) &&
            !ReasoningEffortIsOff(request.reasoning_effort, request.reasoning)) {
            std::string effort = LowerReasoningEffort(request.reasoning_effort);
            if (effort == "extra") effort = "xhigh";
            body["output_config"] = json{{"effort", effort}};
        }
    }

    json messages = json::array();
    // 拍平对照(差距清单 §8.2 第 7 条):anthropic 现行逐条对位——每条
    // 非 System 内部消息恰落一条 wire 消息;System 顶置顶层 system,不占
    // messages 位(对照表里是空)。
    if (wire_map != nullptr) {
        wire_map->container = "messages";
        wire_map->message_to_wire.assign(request.messages.size(), {});
    }
    for (std::size_t message_index = 0; message_index < request.messages.size(); ++message_index) {
        const auto& message = request.messages[message_index];
        // System 角色已顶置到顶层 system,对话流里一条不落(不重复注入)。
        if (message.role == Role::System) {
            continue;
        }
        json content = json::array();
        for (const auto& block : message.content) {
            if ((std::holds_alternative<ThinkingBlock>(block) ||
                 std::holds_alternative<RedactedThinkingBlock>(block)) &&
                (!ShouldReplayThinking(request) || message.role != Role::Assistant)) continue;
            content.push_back(ContentBlockToJson(block));
        }
        // Tool 角色折 user 容器(协议无 tool 角);逐条对位、相邻不合并
        // ——合同册钉死的现行拍平形状,换骨不换皮。
        if (wire_map != nullptr) {
            wire_map->message_to_wire[message_index].push_back(messages.size());
        }
        messages.push_back(json{{"role", RoleToString(message.role)}, {"content", content}});
    }
    if (wire_map != nullptr) {
        wire_map->wire_element_count = messages.size();
    }
    body["messages"] = messages;

    // native_web_search 是服务端原生能力声明,跟 request.tools(本地函数
    // 工具)是两码事——就算本地工具表是空的,只要开关开着也要能声明,所以
    // 这里不能再用 "!request.tools.empty()" 当建不建 tools 字段的唯一门槛
    // (跟 Responses 那边 M12 的改法同一个道理)。server_tool_search(动态
    // 工具 P3)同一条道理:它是请求级的模型能力声明,空串 = 不声明。
    if (!request.tools.empty() || native_web_search || !request.server_tool_search.empty()) {
        json tools = json::array();
        std::size_t eager_tools = 0;
        for (const auto& tool : request.tools) {
            json item{
                {"name", tool.name},
                {"description", tool.description},
                {"input_schema", ToolSchemaForWire(tool.input_schema)},
            };
            // 动态工具 P3(§7.1):Deferred 定义照发全文(provider 要拿它跑搜索、
            // 展开 tool_reference),只标 defer_loading:true——服务端把这批定义
            // 排除在缓存前缀外,发现/调用都不破前缀。Eager 定义不带这个字段,
            // 与从前逐字节一致。官方约束:至少一枚非 deferred 工具(核心工具
            // 恒 eager,天然满足);deferred 定义不得再挂 cache_control——本仓
            // 从不在工具上发 cache_control,无冲突。
            if (tool.load_mode == ToolLoadMode::Deferred) {
                item["defer_loading"] = true;
            } else {
                ++eager_tools;
            }
            tools.push_back(std::move(item));
        }
        if (native_web_search) {
            // Anthropic 的 server tool 声明形状跟本地函数工具不一样:只有
            // type + name 两个字段,没有 description/input_schema。type 里
            // 那串数字是日期版本号——web_search_20260209 是 2026-02-09
            // 随 Claude 4.6 发布的当前 GA 版本(支持 dynamic filtering),
            // 官方文档确认基础用法(不启用 code execution 动态过滤)不需要
            // 额外 beta header,直接可用;旧版本 web_search_20250305 仍受
            // 支持,但新请求没有理由不用当前版本。
            tools.push_back(json{{"type", "web_search_20260209"}, {"name", "web_search"}});
            ++eager_tools;
        }
        if (!request.server_tool_search.empty()) {
            // 服务端工具搜索(动态工具 P3):regex 与 bm25 是同日发布的两个
            // 算法变体,不是新旧版(官方 Tool reference:Variant, not
            // version)。变体由模型目录声明(deferred_tools.server_tool_search),
            // 不在这头猜;声明形状与 web_search 同款(type + name,无
            // schema),搜索工具自身绝不 defer_loading(官方明令)。
            if (request.server_tool_search == "bm25") {
                tools.push_back(
                    json{{"type", "tool_search_tool_bm25_20251119"}, {"name", "tool_search_tool_bm25"}});
            } else {
                tools.push_back(
                    json{{"type", "tool_search_tool_regex_20251119"}, {"name", "tool_search_tool_regex"}});
            }
            ++eager_tools;
        }
        // 防御(官方 400 合同 "At least one tool must have defer_loading
        // =false. All tools cannot be deferred."):全表 deferred 时把首枚降回
        // eager——正常装配不会走到这(核心工具恒 eager),纯工具表被外部
        // 掏空的场合也别发一份必被拒的请求。
        if (eager_tools == 0 && !tools.empty()) {
            tools.front().erase("defer_loading");
        }
        body["tools"] = tools;
    }

    if (prompt_caching) {
        ApplyPromptCaching(body);
    }

    // extra_body 永远在最后合并:所有内置逻辑(thinking/native_web_search/
    // messages/tools)都拼完了,extra_body 里的值才浅合并进来、键冲突时
    // 整个覆盖掉前面算出来的值——这样用户才能靠它压过内置的 thinking 字段
    // (比如 GLM 那种既要 thinking.type 又要自定义 reasoning_effort 档位的
    // 写法)。只做顶层浅合并,不做深合并(嵌套 object 整个替换,不逐键钻
    // 进去比),保持行为简单、可预期。合并件与 chat/responses 同一枚
    //(api::MergeExtraBody,批六共用件)。
    MergeExtraBody(body, extra_body);
    MergeExtraBody(body, request.extra_body);
    if (request.disable_thinking) {
        body.erase("thinking");
        if (body.contains("output_config") && body["output_config"].is_object()) {
            body["output_config"].erase("effort");
            if (body["output_config"].empty()) {
                body.erase("output_config");
            }
        }
    }
    // FD-02:extra_body 覆盖了消息容器(messages)= 拍平对照不可得:出门
    // 的数组已换,映射不能还指替换前那套下标,也不能对着用户数组补造
    // 映射。置空 container 作不可得标记(Backend::PrepareWireRequest 侧
    // 转 nullopt);extra_body 原样出门,不拒绝、不删改。
    if (wire_map != nullptr && ExtraBodyHasKey(extra_body, request.extra_body, "messages")) {
        *wire_map = WireMessageMap{};
    }

    return body;
}

// 拍平对照(差距清单 §8.2 第 7 条):与 BuildRequestJson 同一条拼装路
// 产出(内部传指针共用,不另写影子逻辑),只读请求、不发网络。
// native_web_search 只动顶层键,动不了 messages 的条数与次序;
// Request::extra_body 覆盖 messages 容器时出门数组已换,对照不可得——
// BuildRequestJson 置空 container 标记(FD-02),这里原样带回,消费方按
// 不可得处理。provider 级 extra_body 不在本函数的职责里(签名只吃
// request),经 Backend::PrepareWireRequest 走完整路。
WireMessageMap BuildMessageWireMap(const Request& request) {
    WireMessageMap map;
    BuildRequestJson(request, /*native_web_search=*/false, json::object(), &map);
    return map;
}

bool ShouldRecoverTaggedThinking(const Request& request) {
    if (request.messages.size() < 2) {
        return false;
    }
    const Message& tool_result_message = request.messages.back();
    // 四角色换骨(v3 第一棒,差距清单 §8.2 第 3 条):末条是 tool 角色即
    // 工具续轮;旧两角色路径(ToolResultBlock 寄 User 容器)共存同认,
    // 两条路的判定都不许扫 wire role 倒推——这里看的是内部消息本身。
    const bool carries_tool_result =
        tool_result_message.role == Role::Tool ||
        (tool_result_message.role == Role::User &&
         std::any_of(tool_result_message.content.begin(), tool_result_message.content.end(),
                     [](const ContentBlock& block) { return std::holds_alternative<ToolResultBlock>(block); }));
    if (!carries_tool_result) {
        return false;
    }

    const Message& assistant = request.messages[request.messages.size() - 2];
    if (assistant.role != Role::Assistant) {
        return false;
    }
    // 思考块在场的判据把加密思考也算上(差距清单 §8.2 第 6 条):redacted_
    // thinking 与 thinking 同为"这轮 assistant 在思考"的证据,工具续轮的
    // 兼容门同样该开——门开了只多一道 <think> 探测,正规流零影响。
    const bool has_thinking = std::any_of(assistant.content.begin(), assistant.content.end(),
                                          [](const ContentBlock& block) {
                                              return std::holds_alternative<ThinkingBlock>(block) ||
                                                     std::holds_alternative<RedactedThinkingBlock>(block);
                                          });
    const bool has_tool_use =
        std::any_of(assistant.content.begin(), assistant.content.end(),
                    [](const ContentBlock& block) { return std::holds_alternative<ToolUseBlock>(block); });
    return has_thinking && has_tool_use;
}

std::map<std::string, std::string> ApplyExtraHeaders(std::map<std::string, std::string> base,
                                                        const std::map<std::string, std::string>& extra_headers) {
    for (const auto& [name, value] : extra_headers) {
        if (value.empty()) base.erase(name);
        else base[name] = value;
    }
    return base;
}

// 差距清单 §8.2 第 7 条:边界账对账用,从最终出站状态取(容器被
// extra_body 覆盖时如实 nullopt,不指替换前的旧数组)。
std::optional<WireMessageMap> AnthropicBackend::BuildWireMessageMap(const Request& request) const {
    return PrepareWireRequest(request).wire_map;
}

// 差距清单 §8.2 第 8 条(FD-02 收敛后):上限从最终 body 上解析——
// anthropic 的 max_tokens 必填,body 恒带(无覆盖时就是公开兜底或
// request.max_tokens,与 BuildRequestJson 同一枚),估算侧拿到的永远是
// wire 真带的值;覆盖成了非整数(null/字符串)时 unknown,不回退旧值。
Backend::EffectiveOutputLimit AnthropicBackend::GetEffectiveOutputLimit(const Request& request) const {
    const PreparedWireRequest prepared = PrepareWireRequest(request);
    return {prepared.output_limit, prepared.output_limit_overridden};
}

// 差距清单 §8.2 第 8 条写侧:extra_body 写过 max_tokens(值类型不限——
// 整数、null、字符串都算覆盖在场)才动请求级键,压过 provider 级;没写
// 过不造键,出口形状与从前逐字节一致。
void AnthropicBackend::ForceMaxOutputTokensOverride(Request& request, int tokens) const {
    if (ExtraBodyHasKey(extra_body_, request.extra_body, "max_tokens")) {
        request.extra_body["max_tokens"] = tokens;
    }
}

AnthropicBackend::AnthropicBackend(std::string base_url, std::string auth_token, int connect_timeout_ms,
                                    int stream_idle_timeout_secs, bool native_web_search,
                                    nlohmann::json extra_body, std::map<std::string, std::string> extra_headers,
                                    int request_hard_timeout_secs, bool prompt_caching)
    : base_url_(std::move(base_url)),
      auth_token_(std::move(auth_token)),
      connect_timeout_ms_(connect_timeout_ms),
      stream_idle_timeout_secs_(stream_idle_timeout_secs),
      native_web_search_(native_web_search),
      extra_body_(std::move(extra_body)),
      extra_headers_(std::move(extra_headers)),
      request_hard_timeout_secs_(request_hard_timeout_secs),
      prompt_caching_(prompt_caching) {}

std::expected<void, Error> AnthropicBackend::send_stream(
    const Request& request,
    const std::function<void(const StreamEvent&)>& on_event,
    const std::atomic<bool>* cancel) {
    Request sanitized_request = request;
    SanitizeRequest(sanitized_request);
    // FD-02:出门体从最终出站状态取——发送字节、有效上限、映射同源,
    // 不再另拼一份。sanitized_request 只留给下面的解析开关判定。
    const std::string body_str = DumpRequestBody("anthropic", PrepareWireRequest(request).body);
    // 动态工具 P3:本请求声明了 server_tool_search 才解析服务端搜索的原生块
    // (server_tool_use / tool_search_tool_result)——没声明的流照旧行为。
    const bool parse_server_tool_search = !sanitized_request.server_tool_search.empty();

    // 2xx 响应体 -> 分帧 -> 事件。终止事件/流错误两枚标志给收尾那段检查:
    // 流走完却一枚没见着,按协议错误报(见函数尾注释)。
    SseFramer framer;
    EventParser parser(ShouldRecoverTaggedThinking(sanitized_request), parse_server_tool_search);
    usage_wire::PendingUsageOnUnwind delivery(parser, on_event);
    bool saw_message_done = false;
    bool saw_stream_error = false;
    bool tagged_thinking_warning_logged = false;
    const StreamDataSink sink = [&](std::string_view data) -> bool {
        for (const SseFrame& frame : framer.feed(data)) {
            for (auto& event : parser.Consume(frame)) {
                if (std::holds_alternative<MessageDone>(event)) {
                    saw_message_done = true;
                } else if (std::holds_alternative<StreamError>(event)) {
                    saw_stream_error = true;
                }
                delivery.Emit(event);
            }
            if (parser.recovered_tagged_thinking() && !tagged_thinking_warning_logged) {
                tagged_thinking_warning_logged = true;
                platform::LogSink::Instance().Warn(
                    "anthropic",
                    "兼容端把工具续轮思考塞进了 text_delta；已隔离原始 <think> 段，只保留正文");
            }
        }
        // 单帧超过上限,协议已不可信:返回 false 让传输层掐断。
        return !framer.overflowed();
    };

    // extra_headers 覆盖/追加到基础头上(ApplyExtraHeaders 是纯函数,单测
    // 直接调);cpr::Header 本身大小写不敏感,同名 key 再赋值一次就是覆盖,
    // 包括 Authorization——用户自己对后果负责。鉴权三态:auth_token 空
    // (无鉴权)时基础头里压根没有 Authorization,不发空 Bearer。
    HttpStreamCall call;
    call.url = base_url_ + "/v1/messages";
    call.headers = ApplyExtraHeaders(RequestBaseHeaders(auth_token_), extra_headers_);
    call.body = body_str;
    call.connect_timeout_ms = connect_timeout_ms_;
    call.stream_idle_timeout_secs = stream_idle_timeout_secs_;
    call.request_hard_timeout_secs = request_hard_timeout_secs_;

    auto streamed = PostSseStream(call, sink, cancel);
    if (!streamed.has_value()) {
        // 动态工具 P3(§7.3 原生失败便明退):目录声明了能力、端点却不认
        // defer_loading / server tool search 时,错误信息里点名这两枚词——
        // 报清是端点能力缺失,不是请求拼坏;指路:换模型/端点,或把
        // deferred_tool_mode 退回 proxy_reference(下一轮生效,本轮不自动改
        // 发,免得一轮被执行两遍)。
        if (parse_server_tool_search) {
            api::Error err = std::move(streamed.error());
            const std::string& message = err.message;
            const bool mentions_capability =
                message.find("defer_loading") != std::string::npos ||
                message.find("tool_search_tool") != std::string::npos ||
                message.find("tool_reference") != std::string::npos ||
                message.find("server_tool_use") != std::string::npos;
            if (mentions_capability) {
                err.message = message + "\n[原生工具搜索] 端点(" + request.model +
                              ")拒绝 defer_loading/服务端工具搜索声明:目录声明与端点实际能力不符。"
                              "本次请求不自动改发;可换端点/模型,或将配置 deferred_tool_mode 改为 "
                              "proxy_reference(下一轮生效,切换会开新 cache epoch)。";
            }
            TagHttpContextOverflow(err);
            return std::unexpected(std::move(err));
        }
        // 超窗 400(prompt is too long 一类)补成超窗稳定码,走压缩恢复路。
        api::Error error = std::move(streamed.error());
        TagHttpContextOverflow(error);
        return std::unexpected(std::move(error));
    }

    for (auto& event : parser.Finish()) {
        if (std::holds_alternative<StreamError>(event)) {
            saw_stream_error = true;
        }
        delivery.Emit(event);
    }

    // 流"正常"走完却没等到 MessageDone(message_delta):终止帧丢了或被当坏帧
    // 跳过了。这时 assembler 攒出来的消息不完整(stop_reason 是空的),当成功
    // 返回的话,上层会把半截消息当 end_turn 入历史——里头若有 tool_use,下一轮
    // 请求就 400。宁可明确报错。saw_stream_error 时不报:错误事件本身已经把
    // "这条流失败了"传给上层了。
    if (!saw_message_done && !saw_stream_error) {
        return std::unexpected(Error{ErrorKind::Parse, "流意外结束:未收到消息终止事件,响应不完整", 0});
    }

    return {};
}

// 诊断模式的 wire 序列化(问题 9):与 send_stream 同一条拼装路
//(PrepareWireRequest)。只在 LUBANCODE_DEBUG_PREFIX 打开时被调用。
std::string AnthropicBackend::SerializeForDiagnostics(const Request& request) const {
    return DumpRequestBody("anthropic", PrepareWireRequest(request).body);
}

// FD-02:最终出站状态一次拼成——清洗、拼装(带映射指针)、extra_body
// 尾部合并、上限解析全在这条路上。send_stream 与三口诊断/预算/映射都
// 从这份结果取数,同一请求的出站事实只有这一个来源。
PreparedWireRequest AnthropicBackend::PrepareWireRequest(const Request& request) const {
    Request sanitized_request = request;
    SanitizeRequest(sanitized_request);
    PreparedWireRequest prepared;
    WireMessageMap map;
    prepared.body = BuildRequestJson(sanitized_request, native_web_search_, extra_body_, &map, prompt_caching_);
    // 容器被 extra_body 覆盖时 BuildRequestJson 把 map 置空(container 空
    // 串)——不可得,不冒充。
    if (!map.container.empty()) {
        prepared.wire_map = std::move(map);
    }
    prepared.output_limit = IntLimitFromBody(prepared.body, "max_tokens");
    prepared.output_limit_overridden = ExtraBodyHasKey(extra_body_, sanitized_request.extra_body, "max_tokens");
    return prepared;
}

}  // namespace lubancode::api::anthropic
