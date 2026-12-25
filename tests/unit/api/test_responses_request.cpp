#include "api/assembler.hpp"
#include "api/responses/events.hpp"
// 中立 Request -> Responses JSON 的映射逐项验证:BuildRequestJson 是纯函数,
// 不碰网络,这里直接调用、断言拼出来的 JSON 长什么样。

#include <doctest/doctest.h>

#include "api/responses/client.hpp"
#include "api/responses/request.hpp"
#include "api/types.hpp"
#include <memory>
#include <set>

#include "tools/registry.hpp"
#include "tools/tool_search.hpp"

using namespace lubancode::api;
using lubancode::api::responses::BuildRequestJson;

TEST_CASE("system 映射成 instructions") {
    Request request;
    request.model = "MiniMax-M3";
    request.system = "你是一个有用的助手。";

    const auto body = BuildRequestJson(request);

    CHECK(body.at("instructions") == "你是一个有用的助手。");
    CHECK(body.at("model") == "MiniMax-M3");
}

TEST_CASE("system 为空时不写 instructions 字段") {
    Request request;
    request.model = "MiniMax-M3";

    const auto body = BuildRequestJson(request);

    CHECK_FALSE(body.contains("instructions"));
}

TEST_CASE("stream 恒为 true,store 恒为 false") {
    Request request;
    const auto body = BuildRequestJson(request);

    CHECK(body.at("stream") == true);
    CHECK(body.at("store") == false);
}

TEST_CASE("prompt_cache_key 非空才落线,extra_body 同名键仍可覆盖") {
    Request request;
    CHECK_FALSE(BuildRequestJson(request).contains("prompt_cache_key"));

    request.prompt_cache_key = "lubancode-sess-1";
    CHECK(BuildRequestJson(request).at("prompt_cache_key") == "lubancode-sess-1");

    request.extra_body = nlohmann::json{{"prompt_cache_key", "custom"}};
    CHECK(BuildRequestJson(request).at("prompt_cache_key") == "custom");
}

TEST_CASE("max_tokens 映射成 max_output_tokens") {
    Request request;
    request.max_tokens = 2048;

    const auto body = BuildRequestJson(request);

    CHECK(body.at("max_output_tokens") == 2048);
    CHECK_FALSE(body.contains("max_tokens"));
}

TEST_CASE("user 的纯文本消息映射成 message item,content 用 input_text") {
    Request request;
    Message user_msg;
    user_msg.role = Role::User;
    user_msg.content.push_back(TextBlock{"你好"});
    request.messages.push_back(user_msg);

    const auto body = BuildRequestJson(request);

    REQUIRE(body.at("input").size() == 1);
    const auto& item = body.at("input")[0];
    CHECK(item.at("type") == "message");
    CHECK(item.at("role") == "user");
    REQUIRE(item.at("content").size() == 1);
    CHECK(item.at("content")[0].at("type") == "input_text");
    CHECK(item.at("content")[0].at("text") == "你好");
}

TEST_CASE("assistant 的纯文本消息映射成 message item,content 用 output_text") {
    Request request;
    Message assistant_msg;
    assistant_msg.role = Role::Assistant;
    assistant_msg.content.push_back(TextBlock{"我来帮你查一下。"});
    request.messages.push_back(assistant_msg);

    const auto body = BuildRequestJson(request);

    REQUIRE(body.at("input").size() == 1);
    const auto& item = body.at("input")[0];
    CHECK(item.at("type") == "message");
    CHECK(item.at("role") == "assistant");
    CHECK(item.at("content")[0].at("type") == "output_text");
    CHECK(item.at("content")[0].at("text") == "我来帮你查一下。");
}

TEST_CASE("assistant 的 tool_use 块映射成 function_call item,call_id 原样带上 id") {
    Request request;
    Message assistant_msg;
    assistant_msg.role = Role::Assistant;
    assistant_msg.content.push_back(ToolUseBlock{"call_abc123", "read_file", nlohmann::json{{"path", "vcpkg.json"}}});
    request.messages.push_back(assistant_msg);

    const auto body = BuildRequestJson(request);

    REQUIRE(body.at("input").size() == 1);
    const auto& item = body.at("input")[0];
    CHECK(item.at("type") == "function_call");
    CHECK(item.at("call_id") == "call_abc123");
    CHECK(item.at("name") == "read_file");
    // arguments 是 JSON 字符串,不是内嵌对象
    REQUIRE(item.at("arguments").is_string());
    const auto parsed_args = nlohmann::json::parse(item.at("arguments").get<std::string>());
    CHECK(parsed_args.at("path") == "vcpkg.json");
}

TEST_CASE("user 的 tool_result 块映射成 function_call_output item,call_id 对应 tool_use_id") {
    Request request;
    Message user_msg;
    user_msg.role = Role::User;
    user_msg.content.push_back(ToolResultBlock{"call_abc123", "依赖: fmt, cpr", false});
    request.messages.push_back(user_msg);

    const auto body = BuildRequestJson(request);

    REQUIRE(body.at("input").size() == 1);
    const auto& item = body.at("input")[0];
    CHECK(item.at("type") == "function_call_output");
    CHECK(item.at("call_id") == "call_abc123");
    CHECK(item.at("output") == "依赖: fmt, cpr");
}

TEST_CASE("富工具结果降级:function_call_output 吃投影文本,artifact 短句明报降级(MCP 富结果单 P0.6)") {
    Request request;
    Message user_msg;
    user_msg.role = Role::User;
    ToolResultBlock rich;
    rich.tool_use_id = "call_shot";
    rich.content = "[图片 art-00112233.png image/png 640x480 2048字节 artifact=mcp-artifacts/art-00112233.png]";
    lubancode::tools::ImageContent image;
    image.mime_type = "image/png";
    image.width = 640;
    image.height = 480;
    image.bytes = 2048;
    image.artifact.filename = "art-00112233.png";
    image.artifact.path = "mcp-artifacts/art-00112233.png";
    image.artifact.stored = true;
    rich.blocks.push_back(std::move(image));
    rich.structured_content = nlohmann::json{{"sha256", "ab"}};
    user_msg.content.push_back(rich);
    request.messages.push_back(user_msg);

    const auto body = BuildRequestJson(request);
    REQUIRE(body.at("input").size() == 1);
    const auto& item = body.at("input")[0];
    CHECK(item.at("type") == "function_call_output");
    CHECK(item.at("call_id") == "call_shot");
    // 不假定原生图片输出:投影文本(带 artifact 引用的短句)就是降级口径。
    CHECK(item.at("output") == rich.content);
    CHECK(item.dump().find("base64") == std::string::npos);
}

TEST_CASE("一条 assistant 消息里 text + tool_use 混合,拆成两个 input item") {
    Request request;
    Message assistant_msg;
    assistant_msg.role = Role::Assistant;
    assistant_msg.content.push_back(TextBlock{"我来查一下。"});
    assistant_msg.content.push_back(ToolUseBlock{"call_1", "get_weather", nlohmann::json::object()});
    request.messages.push_back(assistant_msg);

    const auto body = BuildRequestJson(request);

    REQUIRE(body.at("input").size() == 2);
    CHECK(body.at("input")[0].at("type") == "message");
    CHECK(body.at("input")[1].at("type") == "function_call");
}

TEST_CASE("完整的 tool_use -> tool_result 一来一回,历史 messages 顺序不错") {
    Request request;

    Message user_ask;
    user_ask.role = Role::User;
    user_ask.content.push_back(TextBlock{"读一下 vcpkg.json"});
    request.messages.push_back(user_ask);

    Message assistant_call;
    assistant_call.role = Role::Assistant;
    assistant_call.content.push_back(ToolUseBlock{"call_xyz", "read_file", nlohmann::json{{"path", "vcpkg.json"}}});
    request.messages.push_back(assistant_call);

    Message tool_result;
    tool_result.role = Role::User;
    tool_result.content.push_back(ToolResultBlock{"call_xyz", "{\"dependencies\":[\"fmt\"]}", false});
    request.messages.push_back(tool_result);

    const auto body = BuildRequestJson(request);

    REQUIRE(body.at("input").size() == 3);
    CHECK(body.at("input")[0].at("type") == "message");
    CHECK(body.at("input")[1].at("type") == "function_call");
    CHECK(body.at("input")[1].at("call_id") == "call_xyz");
    CHECK(body.at("input")[2].at("type") == "function_call_output");
    CHECK(body.at("input")[2].at("call_id") == "call_xyz");
}

TEST_CASE("工具定义映射成 Responses 的 function 类型工具数组") {
    Request request;
    ToolDefinition def;
    def.name = "read_file";
    def.description = "读一个文件的内容";
    def.input_schema = nlohmann::json{
        {"type", "object"},
        {"properties", nlohmann::json{{"path", nlohmann::json{{"type", "string"}}}}},
        {"required", nlohmann::json::array({"path"})},
    };
    request.tools.push_back(def);

    const auto body = BuildRequestJson(request);

    REQUIRE(body.at("tools").size() == 1);
    const auto& tool = body.at("tools")[0];
    CHECK(tool.at("type") == "function");
    CHECK(tool.at("name") == "read_file");
    CHECK(tool.at("description") == "读一个文件的内容");
    CHECK(tool.at("parameters") == def.input_schema);
}

TEST_CASE("没有工具时不写 tools 字段") {
    Request request;
    const auto body = BuildRequestJson(request);
    CHECK_FALSE(body.contains("tools"));
}

TEST_CASE("reasoning_effort 为空串时不写 reasoning 字段") {
    Request request;
    request.reasoning_effort = "";
    const auto body = BuildRequestJson(request);
    CHECK_FALSE(body.contains("reasoning"));
}

TEST_CASE("reasoning_effort 非空时映射成 reasoning.effort") {
    Request request;
    request.reasoning_effort = "high";
    const auto body = BuildRequestJson(request);
    REQUIRE(body.contains("reasoning"));
    CHECK(body.at("reasoning").at("effort") == "high");
}

TEST_CASE("Responses request: GPT 模型档案仍落 reasoning.effort,不用 extra_body") {
    Request request;
    request.reasoning_effort = "xhigh";
    request.reasoning.supports_effort = true;
    const auto body = BuildRequestJson(request);
    CHECK(body["reasoning"]["effort"] == "xhigh");
    CHECK_FALSE(body.contains("reasoning_effort"));
    CHECK(request.extra_body.empty());
}

TEST_CASE("reasoning_effort 支持 none/low/medium/high 四档,原样透传不做限制") {
    for (const std::string level : {"none", "low", "medium", "high"}) {  // 按值:初始化列表元素是 const char*,引用绑临时会招 -Wrange-loop-construct
        Request request;
        request.reasoning_effort = level;
        const auto body = BuildRequestJson(request);
        CHECK(body.at("reasoning").at("effort") == level);
    }
}

// M10:档位放开成任意字符串——responses 这边压根不认字典,服务商定的档位
// 名字原样递过去,哪怕是 anthropic 那套映射表里没有的名字(xhigh)、或者
// 两边协议都没听过的生造词,都不在这层拦。
TEST_CASE("reasoning_effort 是任意字符串(含 anthropic 专属档位名、生造词)都原样透传") {
    for (const std::string level : {"xhigh", "max", "ultra-think-9000"}) {  // 同上,按值
        Request request;
        request.reasoning_effort = level;
        const auto body = BuildRequestJson(request);
        REQUIRE(body.contains("reasoning"));
        CHECK(body.at("reasoning").at("effort") == level);
    }
}

// M12(原生 web_search):provider 开了 native_web_search 时,tools 数组里
// 要追加 {"type":"web_search"} 一项——服务端原生联网搜索声明,跟本地
// function 工具是两码事。

TEST_CASE("native_web_search=false(默认)时不写 web_search 声明,行为跟现状一致") {
    Request request;
    const auto body = BuildRequestJson(request);
    CHECK_FALSE(body.contains("tools"));

    const auto body_explicit_false = BuildRequestJson(request, /*native_web_search=*/false);
    CHECK_FALSE(body_explicit_false.contains("tools"));
}

TEST_CASE("native_web_search=true 且本地工具表为空时,tools 数组只有 web_search 一项") {
    Request request;
    const auto body = BuildRequestJson(request, /*native_web_search=*/true);
    REQUIRE(body.contains("tools"));
    REQUIRE(body.at("tools").size() == 1);
    CHECK(body.at("tools")[0].at("type") == "web_search");
    CHECK_FALSE(body.at("tools")[0].contains("name"));
}

TEST_CASE("native_web_search=true 且本地工具表非空时,web_search 追加在本地工具后面") {
    Request request;
    ToolDefinition def;
    def.name = "read_file";
    def.description = "读一个文件的内容";
    def.input_schema = nlohmann::json{{"type", "object"}};
    request.tools.push_back(def);

    const auto body = BuildRequestJson(request, /*native_web_search=*/true);
    REQUIRE(body.contains("tools"));
    REQUIRE(body.at("tools").size() == 2);
    CHECK(body.at("tools")[0].at("type") == "function");
    CHECK(body.at("tools")[0].at("name") == "read_file");
    CHECK(body.at("tools")[1].at("type") == "web_search");
}

// ---------------------------------------------------------------------------
// extra_body:同 anthropic 那边的规则,merge 点在所有内置逻辑拼完之后、
// 返回之前,浅合并、键冲突整段覆盖,不做深合并。
// ---------------------------------------------------------------------------

TEST_CASE("extra_body 缺省(默认空 object)时,请求体跟不传这个参数一模一样") {
    Request request;
    request.reasoning_effort = "medium";
    const auto body_default = BuildRequestJson(request);
    const auto body_explicit_empty = BuildRequestJson(request, /*native_web_search=*/false, nlohmann::json::object());
    CHECK(body_default == body_explicit_empty);
}

TEST_CASE("extra_body 里的新键原样加到请求体顶层") {
    Request request;
    const auto extra_body = nlohmann::json::parse(R"({"reasoning_effort":"max"})");
    const auto body = BuildRequestJson(request, /*native_web_search=*/false, extra_body);
    CHECK(body.at("reasoning_effort") == "max");
}

TEST_CASE("extra_body 跟内置字段(reasoning)同名时,extra_body 的值整个覆盖内置算出来的值") {
    Request request;
    request.reasoning_effort = "high";  // 内置逻辑会算出 reasoning.effort=high
    const auto extra_body = nlohmann::json::parse(R"({"reasoning":{"effort":"max"}})");
    const auto body = BuildRequestJson(request, /*native_web_search=*/false, extra_body);
    CHECK(body.at("reasoning").at("effort") == "max");
}

TEST_CASE("模型 variant 的 request.extra_body 最后压过 provider extra_body") {
    Request request;
    request.extra_body = nlohmann::json{{"thinking", nlohmann::json{{"type", "disabled"}}}};
    const auto body = BuildRequestJson(
        request, false, nlohmann::json{{"thinking", nlohmann::json{{"type", "enabled"}}}});
    CHECK(body["thinking"]["type"] == "disabled");
}

TEST_CASE("extra_body 也能覆盖 native_web_search 拼出来的 tools 数组") {
    Request request;
    const auto extra_body = nlohmann::json::parse(R"({"tools":[]})");
    const auto body = BuildRequestJson(request, /*native_web_search=*/true, extra_body);
    CHECK(body.at("tools").empty());  // 内置拼出来的 web_search 声明被整段覆盖掉了
}

// ---------------------------------------------------------------------------
// ApplyExtraHeaders(responses 协议自己那份,逻辑跟 anthropic 那份一样,各自
// 小巧不共用):同名覆盖(含 Authorization),不同名追加。
// ---------------------------------------------------------------------------

TEST_CASE("responses::ApplyExtraHeaders: 为空时基础头原样不变,新头追加,同名覆盖") {
    const std::map<std::string, std::string> base{{"Content-Type", "application/json"},
                                                    {"Authorization", "Bearer old-token"}};

    const auto unchanged = lubancode::api::responses::ApplyExtraHeaders(base, {});
    CHECK(unchanged == base);

    const auto appended = lubancode::api::responses::ApplyExtraHeaders(base, {{"X-Api-Version", "2024-06-01"}});
    CHECK(appended.at("Content-Type") == "application/json");
    CHECK(appended.at("X-Api-Version") == "2024-06-01");

    const auto overridden = lubancode::api::responses::ApplyExtraHeaders(base, {{"Authorization", "Bearer new-token"}});
    CHECK(overridden.at("Authorization") == "Bearer new-token");
    CHECK(overridden.at("Content-Type") == "application/json");

    const auto removed = lubancode::api::responses::ApplyExtraHeaders(base, {{"Authorization", ""}});
    CHECK_FALSE(removed.contains("Authorization"));
}

TEST_CASE("用户图片映射成 Responses input_image data URL") {
    Request request;
    Message user;
    user.role = Role::User;
    user.content.push_back(TextBlock{"看看报错"});
    user.content.push_back(ImageBlock{"image/png", "aGVsbG8=", "error.png", 640, 480});
    request.messages.push_back(user);

    const auto body = BuildRequestJson(request);
    REQUIRE(body.at("input").size() == 1);
    const auto& content = body.at("input").at(0).at("content");
    REQUIRE(content.size() == 2);
    CHECK(content.at(0).at("type") == "input_text");
    CHECK(content.at(1).at("type") == "input_image");
    CHECK(content.at(1).at("image_url") == "data:image/png;base64,aGVsbG8=");
}

// 工具 schema 归一化:空 schema 出门前兑成最小合法壳(缘起与四家共用的
// 兑法见 api/types.hpp 的 ToolSchemaForWire 注释)。
TEST_CASE("工具空 schema 兑成 type=object,合规的原样放行") {
    Request request;
    request.tools.push_back({"list_sessions", "列会话", nlohmann::json::object()});
    const auto good = nlohmann::json{{"type", "object"},
                                     {"properties", {{"path", {{"type", "string"}}}}},
                                     {"required", nlohmann::json::array({"path"})}};
    request.tools.push_back({"read_file", "读文件", good});

    const auto body = BuildRequestJson(request);
    CHECK(body.at("tools").at(0).at("parameters").at("type") == "object");
    CHECK(body.at("tools").at(0).at("parameters").at("properties").is_object());
    CHECK(body.at("tools").at(1).at("parameters") == good);
}


// ---------------------------------------------------------------------------
// 模型输出图片的引用块(ModelImageBlock)重放:四家 wire 一律翻短文本标记,
// base64 绝不回传(ccmoon 巡检单 P0 的"续聊不重放"账)。
// ---------------------------------------------------------------------------

TEST_CASE("ModelImageBlock 重放:翻 output_text 短标记,不带 base64") {
    Request request;
    request.model = "gpt-image-2";
    ModelImageBlock ref;
    ref.id = "ig_1";
    ref.filename = "img-abcd12.png";
    ref.path = "images/img-abcd12.png";
    ref.mime_type = "image/png";
    ref.width = 1024;
    ref.height = 1024;
    ref.bytes = 251596;
    ref.sha256 = std::string(64, '0');
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.content.push_back(TextBlock{"图好了"});
    assistant.content.push_back(ref);
    request.messages.push_back(assistant);

    const auto body = BuildRequestJson(request);
    const std::string dumped = body.dump();
    CHECK(dumped.find("[模型已生成图片: img-abcd12.png (1024x1024)]") != std::string::npos);
    // 引用块自身与 base64 都不许出现在请求体里。
    CHECK(dumped.find("images/img-abcd12.png") == std::string::npos);
    CHECK(dumped.find("input_image") == std::string::npos);
}



// ---------------------------------------------------------------------------
// ccmoon 巡检单 P2(推理档位边界):目录声明不吃推理(declined)的模型
// 停发推理参数;回到推理模型(档案不带 declined)照旧发。真机观察:
// ccmoon 家 gpt-image-1.5 的请求仍带 reasoning.effort=high 且 HTTP 200
// 被收下——那是"服务端容忍",不是"档位生效";目录声明 declined 后
// 这类模型的请求体里推理键整个缺席。
// ---------------------------------------------------------------------------

TEST_CASE("declined 档案:responses 请求不发 reasoning/thinking;回来恢复") {
    Request declined_request;
    declined_request.model = "gpt-image-1-5";
    declined_request.reasoning_effort = "high";
    declined_request.reasoning.declined = true;

    const auto declined_body = BuildRequestJson(declined_request);
    CHECK_FALSE(declined_body.contains("reasoning"));
    CHECK_FALSE(declined_body.contains("thinking"));
    CHECK_FALSE(declined_body.contains("enable_thinking"));

    // 同一用户档位切回推理模型(档案未声明 declined,legacy 路径):
    // 照旧落 reasoning.effort——偏好没被抹掉。
    Request normal_request;
    normal_request.model = "gpt-5.6-sol";
    normal_request.reasoning_effort = "high";
    const auto normal_body = BuildRequestJson(normal_request);
    REQUIRE(normal_body.contains("reasoning"));
    CHECK(normal_body["reasoning"]["effort"] == "high");
}

TEST_CASE("工具结果图片回喂: 重灌过的图上 input_image 数组,文本投影在首块(工具结果图片回喂单)") {
    Request request;
    request.model = "gpt-5.6-sol";
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.content.push_back(ToolUseBlock{"call_img", "gui_screenshot", nlohmann::json::object()});
    Message result_message;
    result_message.role = Role::User;
    ToolResultBlock rich;
    rich.tool_use_id = "call_img";
    rich.content = "已截图 640x480,证据文件落 gui-obs-1.png";
    lubancode::tools::ImageContent image;
    image.mime_type = "image/png";
    image.width = 640;
    image.height = 480;
    image.bytes = 9;
    image.wire_base64 = "iVBORw0KGgo=";
    image.artifact.filename = "art-00112233.png";
    image.artifact.path = "mcp-artifacts/art-00112233.png";
    image.artifact.stored = true;
    rich.blocks.push_back(std::move(image));
    result_message.content.push_back(rich);
    request.messages.push_back(assistant);
    request.messages.push_back(result_message);

    const auto body = BuildRequestJson(request);
    // function_call_output 是 input 数组里的末项(assistant 的 function_call
    // 在前)。
    const auto& output_item = body.at("input").back();
    REQUIRE(output_item.at("type") == "function_call_output");
    CHECK(output_item.at("call_id") == "call_img");
    REQUIRE(output_item.at("output").is_array());
    REQUIRE(output_item.at("output").size() == 2);
    CHECK(output_item.at("output")[0].at("type") == "input_text");
    CHECK(output_item.at("output")[0].at("text") == rich.content);
    const auto& wire_image = output_item.at("output")[1];
    CHECK(wire_image.at("type") == "input_image");
    CHECK(wire_image.at("image_url") == "data:image/png;base64,iVBORw0KGgo=");
}

TEST_CASE("工具结果图片: 未重灌的图照旧字符串投影,不硬造数组") {
    Request request;
    request.model = "gpt-5.6-sol";
    Message result_message;
    result_message.role = Role::User;
    ToolResultBlock rich;
    rich.tool_use_id = "call_img";
    rich.content = "[图片 art-00112233.png image/png 640x480 2048字节 artifact=mcp-artifacts/art-00112233.png]";
    lubancode::tools::ImageContent image;
    image.mime_type = "image/png";
    image.width = 640;
    image.height = 480;
    image.bytes = 2048;  // 无 wire_base64:未重灌
    image.artifact.filename = "art-00112233.png";
    image.artifact.stored = true;
    rich.blocks.push_back(std::move(image));
    result_message.content.push_back(rich);
    request.messages.push_back(result_message);

    const auto body = BuildRequestJson(request);
    const auto& output_item = body.at("input").back();
    REQUIRE(output_item.at("type") == "function_call_output");
    CHECK(output_item.at("output").is_string());
    CHECK(output_item.at("output") == rich.content);
}

// 动态工具 PromptCache 守恒单 P1:Responses wire 的 proxy_reference
// replay。顶层只见固定的 tool_search + tool_invoke;function_call 的
// arguments 是字符串化 JSON,解析回来逐字段无损。
TEST_CASE("Responses proxy replay: tool_search+tool_invoke 定义恒在,arguments 往返无损") {
    lubancode::tools::ToolRegistry dummy_registry;
    auto loaded = std::make_shared<std::set<std::string>>();
    lubancode::tools::ToolSearchTool search(dummy_registry, loaded);
    lubancode::tools::ToolInvokeTool invoke;

    Request request;
    request.model = "gpt-test";
    request.tools.push_back({"tool_search", search.description(), search.input_schema()});
    request.tools.push_back({"tool_invoke", invoke.description(), invoke.input_schema()});

    Message search_result;
    search_result.role = Role::User;
    const std::string discovery_json =
        nlohmann::json{{"catalog_revision", "sha256:abc"},
                       {"matches", nlohmann::json::array({nlohmann::json{
                                       {"tool_ref", "dt_0123456789_1"},
                                       {"name", "mcp__github__search_issues"},
                                       {"schema_digest", "sha256:def"},
                                       {"input_schema", nlohmann::json{{"type", "object"}}}}})}}
            .dump();
    search_result.content.push_back(ToolResultBlock{"call_search", discovery_json, false});

    Message proxy_call;
    proxy_call.role = Role::Assistant;
    proxy_call.content.push_back(ToolUseBlock{
        "call_invoke", "tool_invoke",
        nlohmann::json{{"tool_ref", "dt_0123456789_1"},
                       {"arguments", nlohmann::json{{"query", "repo:lubancode cache"}, {"per_page", 50}}}}});
    Message proxy_result;
    proxy_result.role = Role::User;
    proxy_result.content.push_back(ToolResultBlock{"call_invoke", "issue #42", false});
    request.messages.push_back(search_result);
    request.messages.push_back(proxy_call);
    request.messages.push_back(proxy_result);

    const auto body = BuildRequestJson(request);
    REQUIRE(body["tools"].size() == 2);
    CHECK(body["tools"][0]["name"] == "tool_search");
    CHECK(body["tools"][1]["name"] == "tool_invoke");
    CHECK(body["tools"][1]["parameters"]["additionalProperties"] == false);

    bool saw_discovery = false;
    bool saw_proxy = false;
    for (const auto& item : body["input"]) {
        const std::string type = item.value("type", std::string());
        if (type == "function_call" && item["name"] == "tool_invoke") {
            saw_proxy = true;
            CHECK(item["call_id"] == "call_invoke");
            const nlohmann::json parsed_args = nlohmann::json::parse(item["arguments"].get<std::string>());
            CHECK(parsed_args["tool_ref"] == "dt_0123456789_1");
            CHECK(parsed_args["arguments"]["query"] == "repo:lubancode cache");
            CHECK(parsed_args["arguments"]["per_page"] == 50);
        } else if (type == "function_call_output" && item["call_id"] == "call_search") {
            saw_discovery = item["output"].get<std::string>() == discovery_json;
        }
    }
    CHECK(saw_discovery);
    CHECK(saw_proxy);
}


TEST_CASE("Responses native reasoning survives stream assembly and both replay layouts") {
    const auto native = nlohmann::json::parse(R"({"type":"reasoning","id":"rs_1","summary":[{"type":"summary_text","text":"  exact\ntext "}],"encrypted_content":"opaque-payload"})");
    MessageAssembler assembler;
    assembler.Feed(ThinkingDelta{"  exact\ntext "});
    ThinkingDelta done;
    done.responses_item = native;
    assembler.Feed(done);
    assembler.Feed(TextDelta{"answer"});
    assembler.Feed(MessageDone{});
    Request request;
    request.model = "test";
    request.messages.push_back(assembler.BuildMessage());
    REQUIRE(request.messages[0].content.size() == 2);
    CHECK(std::get<ThinkingBlock>(request.messages[0].content[0]).responses_item == native);
    CHECK(BuildRequestJson(request)["input"][0] == native);
    request.messages[0].content.push_back(ImageBlock{"image/png", "AAAA", "x.png", 1, 1});
    CHECK(BuildRequestJson(request)["input"][0] == native);
    request.reasoning_history = ReasoningHistoryMode::Disabled;
    CHECK(BuildRequestJson(request).dump().find("opaque-payload") == std::string::npos);
    const auto events = responses::ExpandNonStreamResponse(nlohmann::json{{"output", nlohmann::json::array({native})}}.dump());
    REQUIRE_FALSE(events.empty());
    REQUIRE(std::holds_alternative<ThinkingDelta>(events[0]));
    CHECK(std::get<ThinkingDelta>(events[0]).responses_item == native);
}


TEST_CASE("Responses 回传 reasoning 需要 encrypted_content,并按需索取 include") {
    const auto bare = nlohmann::json::parse(R"({"type":"reasoning","id":"rs_1","summary":[]})");
    Request request;
    request.model = "test";
    request.reasoning_effort = "medium";
    Message assistant;
    assistant.role = Role::Assistant;
    ThinkingBlock thinking{"t"};
    thinking.responses_item = bare;
    assistant.content.push_back(thinking);
    assistant.content.push_back(TextBlock{"answer"});
    request.messages.push_back(assistant);

    auto body = BuildRequestJson(request);
    REQUIRE(body["input"].size() == 1);  // 裸 rs_ 条目不回传
    CHECK(body["input"][0]["type"] == "message");
    REQUIRE(body.contains("include"));
    CHECK(body["include"][0] == "reasoning.encrypted_content");

    std::get<ThinkingBlock>(request.messages[0].content[0]).responses_item["encrypted_content"] = "blob";
    body = BuildRequestJson(request);
    REQUIRE(body["input"].size() == 2);
    CHECK(body["input"][0]["type"] == "reasoning");

    request.reasoning_history = ReasoningHistoryMode::Disabled;
    CHECK_FALSE(BuildRequestJson(request).contains("include"));
    request.reasoning_history = ReasoningHistoryMode::ProviderDefault;
    request.reasoning_effort.clear();
    CHECK_FALSE(BuildRequestJson(request).contains("include"));
}

TEST_CASE("Responses legacy text alone cannot fabricate a server reasoning item") {
    Request request;
    Message assistant;
    assistant.role = Role::Assistant;
    assistant.content.push_back(ThinkingBlock{"legacy text"});
    assistant.content.push_back(TextBlock{"answer"});
    request.messages.push_back(assistant);
    const auto body = BuildRequestJson(request);
    REQUIRE(body["input"].size() == 1);
    CHECK(body["input"][0]["type"] == "message");
    CHECK(std::get<ThinkingBlock>(request.messages[0].content[0]).text == "legacy text");
}

TEST_CASE("Responses places instructions in input[0] developer message for gpt-6.2 and gpt-6.3") {
    for (const char* model : {"gpt-6.2-sol", "gpt-6.3-astra", "GPT-6.3-Astra", "openai/gpt-6.2-astra"}) {
        Request request;
        request.model = model;
        request.system = "system root";
        Message sys_extra;
        sys_extra.role = Role::System;
        sys_extra.content.push_back(TextBlock{"extra system"});
        request.messages.push_back(sys_extra);
        Message user;
        user.role = Role::User;
        user.content.push_back(TextBlock{"hello"});
        request.messages.push_back(user);

        WireMessageMap wire_map;
        const auto body = BuildRequestJson(request, /*native_web_search=*/false, nlohmann::json::object(), &wire_map);
        CHECK_FALSE(body.contains("instructions"));
        REQUIRE(body["input"].size() == 2);
        CHECK(body["input"][0]["type"] == "message");
        CHECK(body["input"][0]["role"] == "developer");
        REQUIRE(body["input"][0]["content"].size() == 1);
        CHECK(body["input"][0]["content"][0]["type"] == "input_text");
        CHECK(body["input"][0]["content"][0]["text"] == "system root\nextra system");
        CHECK(body["input"][1]["role"] == "user");
        CHECK(wire_map.container == "input");
        CHECK(wire_map.wire_element_count == 2);
        REQUIRE(wire_map.message_to_wire.size() == 2);
        CHECK(wire_map.message_to_wire[0].empty());
        CHECK(wire_map.message_to_wire[1] == std::vector<std::size_t>{1});
    }
}

TEST_CASE("Responses keeps top-level instructions for models outside gpt-6.2/6.3") {
    for (const char* model : {"gpt-6.1-sol", "gpt-5.4", "gpt-6.30-preview", "claude-sonnet-5.5"}) {
        Request request;
        request.model = model;
        request.system = "system root";
        Message user;
        user.role = Role::User;
        user.content.push_back(TextBlock{"hello"});
        request.messages.push_back(user);

        WireMessageMap wire_map;
        const auto body = BuildRequestJson(request, /*native_web_search=*/false, nlohmann::json::object(), &wire_map);
        REQUIRE(body.contains("instructions"));
        CHECK(body["instructions"] == "system root");
        REQUIRE(body["input"].size() == 1);
        CHECK(body["input"][0]["role"] == "user");
        CHECK(wire_map.wire_element_count == 1);
        CHECK(wire_map.message_to_wire[0] == std::vector<std::size_t>{0});
    }
}
