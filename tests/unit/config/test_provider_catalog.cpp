#include <doctest/doctest.h>

#include <algorithm>

#include "api/anthropic/client.hpp"
#include "api/chat/request.hpp"
#include "config/provider_catalog.hpp"
#include "embedded_provider_catalog.hpp"

using namespace lubancode;

namespace {
constexpr const char* kCatalog = R"({
  "schema_version": 2,
  "revision": "2026-07-25",
  "providers": {
    "demo": {
      "name": "Demo",
      "wire": "chat_completions",
      "base_url": "https://api.example.test/v1",
      "key_env": "DEMO_API_KEY",
      "default_model": "demo-1",
      "model_reasoning_effort": "high",
      "stream_usage": true,
      "reasoning_replay": "tool_episode",
      "extra_headers": {"X-Key": "${LUBANCODE_API_KEY}"},
      "extra_body": {"tool_stream": true},
      "models": {
        "demo-1": {
          "name": "Demo One",
          "context_window": "1m",
          "max_output": 128000,
          "default_think": "high",
          "capabilities": {"reasoning": true, "tools": true},
          "reasoning": {
            "controls": [{"kind": "effort", "values": ["low", "high"]}, {"kind": "toggle"}],
            "supportedEfforts": ["low", "high"]
          }
        }
      }
    }
  }
})";
}

TEST_CASE("provider catalog: 严格解析 provider、模型与 reasoning") {
    const auto catalog = config::ParseProviderCatalogJson(kCatalog, "catalog.json");
    REQUIRE(catalog.has_value());
    CHECK(catalog->revision == "2026-07-25");
    const auto* preset = catalog->FindProvider("demo");
    REQUIRE(preset != nullptr);
    CHECK(preset->wire == config::Wire::ChatCompletions);
    CHECK(preset->stream_usage);  // Chat 流式 usage chunk 的 capability
    CHECK(preset->reasoning_replay == "tool_episode");  // 工具段思考回传策略
    // preset -> 本地 provider 配置镜像到位。
    const auto provider = config::ProviderConfigFromPreset(*preset);
    CHECK(provider.stream_usage);
    CHECK(provider.reasoning_replay == "tool_episode");
    const auto* model = preset->FindModel("demo-1");
    REQUIRE(model != nullptr);
    CHECK(model->context_window_tokens == 1000000);
    CHECK(model->max_output_tokens == 128000);
    CHECK(model->capabilities.at("reasoning"));
    CHECK(model->reasoning.supports_effort);
    CHECK(model->reasoning.supports_toggle);
    CHECK(model->reasoning.supported_efforts == std::vector<std::string>{"low", "high"});
}

TEST_CASE("provider catalog: schema、地址、默认模型和字段类型坏了都拒绝整份") {
    CHECK_FALSE(config::ParseProviderCatalogJson("{}", "p").has_value());
    CHECK_FALSE(config::ParseProviderCatalogJson(
        R"({"schema_version":1,"revision":"2026-07-25","providers":{}})", "p").has_value());
    std::string bad = kCatalog;
    bad.replace(bad.find("https://"), 8, "http://");
    CHECK_FALSE(config::ParseProviderCatalogJson(bad, "p").has_value());
    bad = kCatalog;
    bad.replace(bad.find("\"demo-1\"", bad.find("default_model")), 8, "\"missing\"");
    CHECK_FALSE(config::ParseProviderCatalogJson(bad, "p").has_value());
}

TEST_CASE("ProviderConfigFromPreset: 默认模型的窗口和思考档位落进本地配置") {
    const auto catalog = config::ParseProviderCatalogJson(kCatalog, "p");
    REQUIRE(catalog.has_value());
    const auto provider = config::ProviderConfigFromPreset(*catalog->FindProvider("demo"));
    CHECK(provider.name == "demo");
    CHECK(provider.model == "demo-1");
    CHECK(provider.context_window_tokens == 1000000);
    CHECK(provider.model_reasoning_effort == "high");
    CHECK(provider.extra_body["tool_stream"] == true);
}

TEST_CASE("ResolveProviderHeaderTemplates: 只在发请求前替换 key 占位符") {
    const auto headers = config::ResolveProviderHeaderTemplates(
        {{"x-api-key", "${LUBANCODE_API_KEY}"}, {"X-Mix", "a-${LUBANCODE_API_KEY}-b"}}, "secret");
    CHECK(headers.at("x-api-key") == "secret");
    CHECK(headers.at("X-Mix") == "a-secret-b");
}

TEST_CASE("ResolveEffectiveProviderHeaders: user_agent 预设展开、自定义串与大小写去重") {
    // 1. user_agent 为空时保持模板展开结果原样(含 extra_headers 自带 User-Agent)
    const auto untouched = config::ResolveEffectiveProviderHeaders(
        {{"x-api-key", "${LUBANCODE_API_KEY}"}, {"user-agent", "legacy-ua/1.0"}}, "secret", "");
    CHECK(untouched.at("x-api-key") == "secret");
    CHECK(untouched.at("user-agent") == "legacy-ua/1.0");
    CHECK(untouched.count("User-Agent") == 0);

    // 2. 预设名展开并先清理小写异体键 user-agent,不留同名双键
    const auto preset_headers = config::ResolveEffectiveProviderHeaders(
        {{"x-api-key", "${LUBANCODE_API_KEY}"}, {"user-agent", "legacy-ua/1.0"}}, "secret", "kimi");
    CHECK(preset_headers.at("x-api-key") == "secret");
    CHECK(preset_headers.count("user-agent") == 0);
    CHECK(preset_headers.at("User-Agent") == "KimiCLI/1.12.0");

    // 3. 任意自定义字符串原样写入 User-Agent
    const auto custom_headers = config::ResolveEffectiveProviderHeaders(
        {}, "", "MyCustomIDE/3.2 (Windows NT 10.0)");
    CHECK(custom_headers.at("User-Agent") == "MyCustomIDE/3.2 (Windows NT 10.0)");
}

TEST_CASE("内置 Claude 5 档位直接写在模型 reasoning 里") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());
    const auto* anthropic = catalog->FindProvider("anthropic");
    REQUIRE(anthropic != nullptr);
    const auto* opus = anthropic->FindModel("claude-opus-5");
    REQUIRE(opus != nullptr);
    CHECK(opus->default_think == "high");
    CHECK(opus->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});

    const auto* sonnet = anthropic->FindModel("claude-sonnet-5");
    REQUIRE(sonnet != nullptr);
    CHECK(sonnet->default_think == "medium");
    CHECK(sonnet->capabilities.at("reasoning"));
    CHECK(sonnet->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "none"});
}

TEST_CASE("内置 GPT 5.6 与 GLM 5.3 各自声明不同 effort") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());
    const auto* terra = catalog->FindProvider("openai")->FindModel("gpt-5.6-terra");
    REQUIRE(terra != nullptr);
    // codex 口径对齐(2026-09-11):none 档去除,sol/terra 系至 ultra。
    CHECK(terra->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "ultra"});
    CHECK(terra->context_window_tokens == std::size_t{272000});
    CHECK(terra->max_context_window_tokens == std::size_t{872000});
    const auto* glm = catalog->FindProvider("zai")->FindModel("glm-5.3");
    REQUIRE(glm != nullptr);
    CHECK(glm->reasoning.supported_efforts == std::vector<std::string>{"low", "high", "max"});
}

TEST_CASE("provider catalog: 2026-09 新模型保留真实窗口与独立思考档位") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());

    const auto* openai = catalog->FindProvider("openai");
    REQUIRE(openai != nullptr);
    const auto* astra = openai->FindModel("gpt-6-astra");
    REQUIRE(astra != nullptr);
    CHECK(astra->context_window_tokens == 1050000);
    CHECK(astra->max_output_tokens == 128000);
    CHECK(astra->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "ultra"});
    CHECK(astra->max_context_window_tokens == std::size_t{1050000});
    CHECK(astra->capabilities.at("off_unsupported"));
    CHECK(astra->reasoning.dialect.effort_path == "reasoning.effort");
    CHECK_FALSE(astra->reasoning.dialect.verified);
    // OpenRouter 的 batch/Pro 名称不能冒充已核实的原厂 ID。
    CHECK(openai->FindModel("gpt-6-astra:batch") == nullptr);

    const auto* anthropic = catalog->FindProvider("anthropic");
    REQUIRE(anthropic != nullptr);
    const auto* fable = anthropic->FindModel("claude-fable-5-1");
    REQUIRE(fable != nullptr);
    CHECK(fable->context_window_tokens == 1000000);
    CHECK(fable->max_output_tokens == 128000);
    CHECK(fable->default_think == "high");
    CHECK(fable->capabilities.at("off_unsupported"));
    CHECK(fable->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});
    CHECK(fable->reasoning.dialect.effort_path == "output_config.effort");

    for (const auto* id : {"zai", "zhipu"}) {
        const auto* provider = catalog->FindProvider(id);
        REQUIRE(provider != nullptr);
        const auto* flash = provider->FindModel("glm-5.3-flash");
        REQUIRE(flash != nullptr);
        CHECK(flash->context_window_tokens == 1048576);
        CHECK(flash->max_output_tokens == 131072);
        CHECK(flash->capabilities.at("image"));
        CHECK(flash->capabilities.at("off_unsupported"));
        CHECK(flash->reasoning.supported_efforts == std::vector<std::string>{"low", "high", "max"});
    }
    for (const auto* id : {"zai", "zai-anthropic", "zai-coding", "zai-coding-anthropic", "zhipu"}) {
        const auto* provider = catalog->FindProvider(id);
        REQUIRE(provider != nullptr);
        const auto* glm = provider->FindModel("glm-5.3");
        REQUIRE(glm != nullptr);
        CHECK(glm->max_output_tokens == 131072);  // 不是旧目录的 12800。
    }
}

// ---------------------------------------------------------------------------
// Kimi 保留式思考单 P0:Moonshot 四枚模型不可混作一家(官方契约表逐行)。
// K3/K2.7 固定 always,K2.6 默认 tool_episode,K2.5 固定 never;controls
// 与 efforts 一道校正——K2.6 不认 reasoning_effort,K3 不认 none 与
// thinking 开关,K2.7 什么都不用发。
// ---------------------------------------------------------------------------

TEST_CASE("内置 Moonshot 四枚模型:controls/efforts/dialect/replay 逐行对官方契约") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());
    const auto* moonshot = catalog->FindProvider("moonshot");
    REQUIRE(moonshot != nullptr);

    const auto* k3 = moonshot->FindModel("kimi-k3");
    REQUIRE(k3 != nullptr);
    CHECK(k3->reasoning.supports_effort);
    CHECK_FALSE(k3->reasoning.supports_toggle);  // 始终思考,不该发送 thinking
    CHECK(k3->reasoning.supported_efforts == std::vector<std::string>{"low", "high", "max"});
    CHECK(k3->reasoning.dialect.toggle == "none");
    CHECK(k3->reasoning.dialect.replay == "always");
    CHECK(k3->reasoning.dialect.verified);

    for (const char* id : {"kimi-k2.7-code", "kimi-k2.7-code-highspeed"}) {
        const auto* code = moonshot->FindModel(id);
        REQUIRE(code != nullptr);  // 两枚各自核:找不着 model 当场红
        CHECK_FALSE(code->reasoning.supports_effort);
        CHECK_FALSE(code->reasoning.supports_toggle);
        CHECK_FALSE(code->reasoning.budget_min.has_value());
        CHECK_FALSE(code->reasoning.budget_max.has_value());
        // 什么都不用发:服务端固定思考,请求里不带 thinking/effort/budget。
        CHECK(code->reasoning.dialect.toggle == "none");
        CHECK(code->reasoning.dialect.effort_path.empty());
        CHECK(code->reasoning.dialect.budget_path.empty());
        CHECK(code->reasoning.dialect.replay == "always");
        CHECK(code->reasoning.dialect.verified);
    }

    const auto* k26 = moonshot->FindModel("kimi-k2.6");
    REQUIRE(k26 != nullptr);
    CHECK(k26->reasoning.supports_toggle);       // thinking.type enabled/disabled
    CHECK_FALSE(k26->reasoning.supports_effort);  // 官方不认 reasoning_effort
    CHECK_FALSE(k26->reasoning.budget_min.has_value());
    CHECK_FALSE(k26->reasoning.budget_max.has_value());
    CHECK(k26->reasoning.supported_efforts.empty());
    CHECK(k26->reasoning.dialect.toggle == "thinking_type");
    CHECK(k26->reasoning.dialect.effort_path.empty());
    CHECK(k26->reasoning.dialect.replay == "tool_episode");  // 本 Turn 工具循环回传
    CHECK(k26->reasoning.dialect.verified);
    CHECK(k26->default_think.empty());  // 不再默认 high,免得顶层发 reasoning_effort

    const auto* k25 = moonshot->FindModel("kimi-k2.5");
    REQUIRE(k25 != nullptr);
    CHECK(k25->reasoning.supports_toggle);
    CHECK_FALSE(k25->reasoning.supports_effort);
    CHECK_FALSE(k25->reasoning.budget_min.has_value());
    CHECK(k25->reasoning.dialect.replay == "never");  // 不支持 Preserved Thinking
    CHECK(k25->reasoning.dialect.verified);
}

TEST_CASE("Moonshot 四枚模型的请求 golden:该发的发,不该发的一概不发") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());
    const auto* moonshot = catalog->FindProvider("moonshot");
    REQUIRE(moonshot != nullptr);

    // 造一份"上一轮带思考的 assistant + 本轮 user"的历史,四枚模型共用。
    const auto build_request = [&moonshot](const char* model_id, const std::string& effort) {
        api::Request request;
        const auto* model = moonshot->FindModel(model_id);
        REQUIRE(model != nullptr);
        request.model = model_id;
        request.reasoning = model->reasoning;
        request.reasoning_effort = effort;
        api::Message user;
        user.role = api::Role::User;
        user.content.push_back(api::TextBlock{"你好"});
        request.messages.push_back(user);
        api::Message assistant;
        assistant.role = api::Role::Assistant;
        assistant.content.push_back(api::ThinkingBlock{"上一轮的思考", ""});
        assistant.content.push_back(api::TextBlock{"上一轮的答"});
        request.messages.push_back(assistant);
        api::Message next;
        next.role = api::Role::User;
        next.content.push_back(api::TextBlock{"再问"});
        request.messages.push_back(next);
        return request;
    };

    // K3:reasoning_effort 落顶层;thinking 整个不发;历史 reasoning 原样在。
    const auto k3_body = api::chat::BuildRequestJson(build_request("kimi-k3", "high"));
    CHECK(k3_body["reasoning_effort"] == "high");
    CHECK_FALSE(k3_body.contains("thinking"));
    CHECK_FALSE(k3_body.contains("thinking_budget"));
    CHECK(k3_body["messages"][1]["reasoning_content"] == "上一轮的思考");

    // K2.7 Code:服务端固定思考——effort/toggle/budget 三样全不发;历史
    // reasoning 照回(Preserved Thinking 是客户端责任,与请求参数无关)。
    const auto k27_body = api::chat::BuildRequestJson(build_request("kimi-k2.7-code", "high"));
    CHECK_FALSE(k27_body.contains("reasoning_effort"));
    CHECK_FALSE(k27_body.contains("thinking"));
    CHECK_FALSE(k27_body.contains("thinking_budget"));
    CHECK(k27_body["messages"][1]["reasoning_content"] == "上一轮的思考");

    // K2.6:只发 thinking.type;官方不认的 reasoning_effort/budget 不发。
    // 纯对话段的思考不回传(tool_episode 只认工具段)。
    const auto k26_body = api::chat::BuildRequestJson(build_request("kimi-k2.6", "high"));
    CHECK(k26_body["thinking"]["type"] == "enabled");
    CHECK_FALSE(k26_body.contains("reasoning_effort"));
    CHECK_FALSE(k26_body.contains("thinking_budget"));
    CHECK(k26_body["messages"][1].contains("reasoning_content"));
    // none 档:关思考的请求照发(生效与否服务端说了算)。
    const auto k26_off = api::chat::BuildRequestJson(build_request("kimi-k2.6", "none"));
    CHECK(k26_off["thinking"]["type"] == "disabled");

    // K2.5:thinking.type 可开关;不支持 Preserved Thinking——历史 reasoning
    // 不回传,thinking.keep 一概不发。
    const auto k25_body = api::chat::BuildRequestJson(build_request("kimi-k2.5", "high"));
    CHECK(k25_body["thinking"]["type"] == "enabled");
    CHECK_FALSE(k25_body["thinking"].contains("keep"));
    CHECK(k25_body["messages"][1].contains("reasoning_content"));
}

// ---------------------------------------------------------------------------
// Kimi 保留式思考单 P1:跨轮保留的服务端历史控制(history_control)。
// K2.6 声明 thinking_keep(可选跨轮保留);K3/K2.7/K2.5 显式 none(同
// provider 里与 K2.6 分家的那道闸)。history all 的请求 golden:keep 与
// type 同发、历史 reasoning 原字节回传。
// ---------------------------------------------------------------------------

TEST_CASE("Moonshot history_control: K2.6 可选保留,其余三枚显式不清位") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());
    const auto* moonshot = catalog->FindProvider("moonshot");
    REQUIRE(moonshot != nullptr);

    const auto* k26 = moonshot->FindModel("kimi-k2.6");
    REQUIRE(k26 != nullptr);
    CHECK(k26->reasoning.dialect.history_control == "thinking_keep");
    CHECK(k26->reasoning.dialect.history_all_value.empty());  // 空 = "all"(官方唯一值)
    CHECK(api::ReasoningHistorySupportFor(k26->reasoning) ==
          api::ReasoningHistorySupport::RequestControl);

    for (const char* id : {"kimi-k3", "kimi-k2.7-code", "kimi-k2.7-code-highspeed"}) {
        const auto* model = moonshot->FindModel(id);
        REQUIRE(model != nullptr);
        // 显式 none 清位:就算 provider 级将来声明了 thinking_keep,这几枚
        // 也不继承。
        CHECK(model->reasoning.dialect.history_control.empty());
        CHECK(api::ReasoningHistorySupportFor(model->reasoning) ==
              api::ReasoningHistorySupport::ServerFixed);
    }

    const auto* k25 = moonshot->FindModel("kimi-k2.5");
    REQUIRE(k25 != nullptr);
    CHECK(k25->reasoning.dialect.history_control.empty());
    CHECK(api::ReasoningHistorySupportFor(k25->reasoning) ==
          api::ReasoningHistorySupport::None);  // replay=never,不认保留
}

TEST_CASE("Moonshot K2.6 history all 请求 golden: keep 与历史 reasoning 同发") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());
    const auto* moonshot = catalog->FindProvider("moonshot");
    REQUIRE(moonshot != nullptr);
    const auto* k26 = moonshot->FindModel("kimi-k2.6");
    REQUIRE(k26 != nullptr);

    api::Request request;
    request.model = "kimi-k2.6";
    request.reasoning = k26->reasoning;
    request.reasoning_effort = "high";
    request.reasoning_history = api::ReasoningHistoryMode::All;
    api::Message user;
    user.role = api::Role::User;
    user.content.push_back(api::TextBlock{"你好"});
    request.messages.push_back(user);
    api::Message assistant;
    assistant.role = api::Role::Assistant;
    assistant.content.push_back(api::ThinkingBlock{"上一轮的思考", ""});
    assistant.content.push_back(api::TextBlock{"上一轮的答"});
    request.messages.push_back(assistant);
    api::Message next;
    next.role = api::Role::User;
    next.content.push_back(api::TextBlock{"再问"});
    request.messages.push_back(next);

    const auto body = api::chat::BuildRequestJson(request);
    // 只发 keep、不带历史,或只带历史、不发 keep,都不算跨轮 Preserved
    // Thinking 已启用——两者必须同时在场。
    CHECK(body["thinking"]["type"] == "enabled");
    CHECK(body["thinking"]["keep"] == "all");
    CHECK(body["messages"][1]["reasoning_content"] == "上一轮的思考");
    CHECK_FALSE(body.contains("reasoning_effort"));
}

TEST_CASE("方言 history_control 的解析边界:拼错枚举、错 wire、模型级清继承") {
    // 拼错的枚举当场报错。
    CHECK_FALSE(config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-30",
      "providers": {"d": {"name": "D", "wire": "chat_completions",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"history_control": "keep_all"},
        "models": {"m": {"name": "M"}}}}})", "p").has_value());
    // 认不得的方言字段报错(schema additionalProperties=false 同一口径)。
    CHECK_FALSE(config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-30",
      "providers": {"d": {"name": "D", "wire": "chat_completions",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"history_kontroll": "thinking_keep"},
        "models": {"m": {"name": "M"}}}}})", "p").has_value());
    // 非 chat 家不认 thinking_keep:catalog parse 阶段就拒,不留到运行时。
    CHECK_FALSE(config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-30",
      "providers": {"d": {"name": "D", "wire": "anthropic_messages",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"history_control": "thinking_keep"},
        "models": {"m": {"name": "M"}}}}})", "p").has_value());
    // history_all_value 空串不是合法声明。
    CHECK_FALSE(config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-30",
      "providers": {"d": {"name": "D", "wire": "chat_completions",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"history_control": "thinking_keep", "history_all_value": ""},
        "models": {"m": {"name": "M"}}}}})", "p").has_value());

    // provider 级声明 thinking_keep,模型级 none 清掉继承(P1 分家闸)。
    const auto cleared = config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-30",
      "providers": {"d": {"name": "D", "wire": "chat_completions",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "keeps",
        "reasoning_dialect": {"history_control": "thinking_keep", "replay": "tool_episode"},
        "models": {
          "keeps": {"name": "K", "reasoning": {"controls": [{"kind": "toggle"}]}},
          "clears": {"name": "C", "reasoning": {"dialect": {"history_control": "none"}}}}}}})",
        "p");
    REQUIRE_MESSAGE(cleared.has_value(), cleared.error_or(std::string()));
    const auto* keeps = cleared->FindProvider("d")->FindModel("keeps");
    REQUIRE(keeps != nullptr);
    CHECK(keeps->reasoning.dialect.history_control == "thinking_keep");  // 继承
    const auto* clears = cleared->FindProvider("d")->FindModel("clears");
    REQUIRE(clears != nullptr);
    CHECK(clears->reasoning.dialect.history_control.empty());  // 显式清位
}

// ---------------------------------------------------------------------------
// vLLM 本地模型四 wire 支持勘察单 P1:chat_template_kwargs_enable_thinking
// 形状与本地端点的目录名分。
// ---------------------------------------------------------------------------

TEST_CASE("方言 toggle chat_template_kwargs_enable_thinking:chat 家认,别家 parse 阶段拒") {
    const auto chat_ok = config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-31",
      "providers": {"d": {"name": "D", "wire": "chat_completions",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"toggle": "chat_template_kwargs_enable_thinking",
          "toggle_on": "true", "toggle_off": "false"},
        "models": {"m": {"name": "M"}}}}})", "p");
    REQUIRE_MESSAGE(chat_ok.has_value(), chat_ok.error_or(std::string()));
    const auto& dialect = chat_ok->FindProvider("d")->reasoning_dialect;
    CHECK(dialect.toggle == "chat_template_kwargs_enable_thinking");
    CHECK(dialect.toggle_on == "true");
    CHECK(dialect.toggle_off == "false");

    // responses 家:勘察单明说未实测(同源推测不写死),parse 阶段就拒。
    const auto responses_bad = config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-31",
      "providers": {"d": {"name": "D", "wire": "responses",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"toggle": "chat_template_kwargs_enable_thinking"},
        "models": {"m": {"name": "M"}}}}})", "p");
    CHECK_FALSE(responses_bad.has_value());

    // anthropic 家:开关只认 thinking_type,同样拒。
    const auto anthropic_bad = config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-31",
      "providers": {"d": {"name": "D", "wire": "anthropic_messages",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"toggle": "chat_template_kwargs_enable_thinking"},
        "models": {"m": {"name": "M"}}}}})", "p");
    CHECK_FALSE(anthropic_bad.has_value());

    // toggle_on 拿 thinking_type 的值(非 true/false)也报错。
    const auto bad_value = config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-08-31",
      "providers": {"d": {"name": "D", "wire": "chat_completions",
        "base_url": "https://a.test/v1", "key_env": "D_KEY", "default_model": "m",
        "reasoning_dialect": {"toggle": "chat_template_kwargs_enable_thinking",
          "toggle_on": "enabled"},
        "models": {"m": {"name": "M"}}}}})", "p");
    CHECK_FALSE(bad_value.has_value());

    // 人话描述:chat_template_kwargs.enable_thinking=true/false。
    CHECK(config::DescribeReasoningDialect(dialect) ==
          "chat_template_kwargs.enable_thinking=true/false");
}

TEST_CASE("base_url 本地端点放行:localhost/127.0.0.1 回环可 http,假回环域名仍拒") {
    const auto body = [](const std::string& base_url) {
        return std::string(R"({"schema_version": 2, "revision": "2026-08-31",
      "providers": {"d": {"name": "D", "wire": "chat_completions",
        "base_url": ")") + base_url +
               R"(", "key_env": "D_KEY", "default_model": "m",
        "models": {"m": {"name": "M"}}}}})";
    };
    // 回环两种写法(带端口/带路径)都放行。
    CHECK(config::ParseProviderCatalogJson(body("http://localhost:8001/v1"), "p").has_value());
    CHECK(config::ParseProviderCatalogJson(body("http://127.0.0.1:11434/v1"), "p").has_value());
    CHECK(config::ParseProviderCatalogJson(body("http://localhost"), "p").has_value());
    // 假回环域名(localhost.evil.com)、普通明文 http、别的主机名仍拒。
    CHECK_FALSE(config::ParseProviderCatalogJson(body("http://localhost.evil.com/v1"), "p").has_value());
    CHECK_FALSE(config::ParseProviderCatalogJson(body("http://192.168.1.5:8001/v1"), "p").has_value());
    CHECK_FALSE(config::ParseProviderCatalogJson(body("http://api.example.test/v1"), "p").has_value());
}

TEST_CASE("内置 vLLM 双预设:chat 面模板开关方言,messages 面假签回传账") {
    const auto catalog = config::ParseProviderCatalogJson(
        config::embedded::kProviderCatalogJson, "<embedded>");
    REQUIRE(catalog.has_value());

    const auto* vllm = catalog->FindProvider("vllm");
    REQUIRE(vllm != nullptr);
    CHECK(vllm->wire == config::Wire::ChatCompletions);
    CHECK(vllm->base_url == "http://localhost:8001/v1");
    CHECK(vllm->stream_usage);
    CHECK(vllm->reasoning_replay == "tool_episode");
    CHECK(vllm->reasoning_delta_field == "reasoning");
    CHECK(vllm->reasoning_replay_field == "reasoning");
    CHECK(vllm->reasoning_dialect.toggle == "chat_template_kwargs_enable_thinking");
    CHECK(vllm->reasoning_dialect.delta == "reasoning");
    CHECK(vllm->reasoning_dialect.replay == "tool_episode");
    CHECK(vllm->reasoning_dialect.replay_field == "reasoning");
    CHECK(vllm->reasoning_dialect.verified);
    const auto* qwen = vllm->FindModel("qwen3.8-27b");
    REQUIRE(qwen != nullptr);
    CHECK(qwen->reasoning.supports_toggle);
    CHECK(qwen->reasoning.dialect.toggle == "chat_template_kwargs_enable_thinking");  // 继承
    CHECK(qwen->context_window_tokens == std::size_t{262144});
    // preset -> 本地配置镜像:回传策略与字段名一并带走。
    const auto provider = config::ProviderConfigFromPreset(*vllm);
    CHECK(provider.reasoning_replay == "tool_episode");
    CHECK(provider.reasoning_replay_field == "reasoning");
    CHECK(provider.reasoning_delta_field == "reasoning");
    CHECK(provider.stream_usage);

    const auto* messages = catalog->FindProvider("vllm-anthropic");
    REQUIRE(messages != nullptr);
    CHECK(messages->wire == config::Wire::Anthropic);
    CHECK(messages->base_url == "http://localhost:8001");
    CHECK(messages->reasoning_dialect.toggle == "none");  // thinking.type=disabled 端上无效,不声明
    CHECK(messages->reasoning_dialect.delta == "anthropic_thinking_block");
    CHECK(messages->reasoning_dialect.signature_required);  // hex 假签回传,实测走得通
    CHECK(messages->reasoning_dialect.replay == "always");  // 思考关不掉,服务端固定
    const auto* qwen_msg = messages->FindModel("qwen3.8-27b");
    REQUIRE(qwen_msg != nullptr);
    CHECK(qwen_msg->reasoning.dialect.signature_required);  // 继承
    // 服务端固定开启/关不掉:replay=always 且无请求控制 -> ServerFixed。
    CHECK(api::ReasoningHistorySupportFor(qwen_msg->reasoning) ==
          api::ReasoningHistorySupport::ServerFixed);
}


// ---------------------------------------------------------------------------
// 动态工具 P3(Claude NativeReference):模型级 deferred_tools 能力声明。
// 字段形状严格(mode 只认 native_reference,server_tool_search 只认
// regex|bm25);写歪了整份拒收——目录是能力事实源,不带病生效。内置快照
// 里官方表确认的 Claude 模型带声明,第三方 Anthropic 兼容端不带(不按厂
// 名猜)。
// ---------------------------------------------------------------------------

TEST_CASE("provider catalog: deferred_tools 声明逐字段解析,坏形状整份拒绝(P3)") {
    const std::string base = R"({"schema_version":2,"revision":"2026-07-25","providers":{"a":{
      "name":"A","wire":"anthropic-messages","base_url":"https://api.a.test",
      "key_env":"A_KEY","default_model":"a-1",
      "models":{"a-1":{{MODEL}}}}}})";
    const auto with_model = [&base](const std::string& model) {
        std::string out = base;
        out.replace(out.find("{{MODEL}}"), 9, model);
        return out;
    };

    // 合规声明:逐字段进解析体。
    const auto good = config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":{"mode":"native_reference","tool_reference":true,"server_tool_search":"bm25"}})"), "p");
        REQUIRE(good.has_value());
    const auto* model = good->FindProvider("a")->FindModel("a-1");
    REQUIRE(model != nullptr);
    CHECK(model->deferred_tools.declared);
    CHECK(model->deferred_tools.tool_reference);
    CHECK(model->deferred_tools.server_tool_search == "bm25");

    // 不写 = 不声明(默认),这是兼容端的常态。
    const auto absent = config::ParseProviderCatalogJson(with_model(R"({"name":"A1"})"), "p");
    REQUIRE(absent.has_value());
    CHECK_FALSE(absent->FindProvider("a")->FindModel("a-1")->deferred_tools.declared);

    // 坏形状逐个拒:mode 不认 / server_tool_search 不认 / 类型不对 / 未知字段。
    CHECK_FALSE(config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":{"mode":"proxy"}})"), "p").has_value());
    CHECK_FALSE(config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":{"mode":"native_reference","server_tool_search":"向量"}})"), "p").has_value());
    CHECK_FALSE(config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":{"mode":"native_reference","tool_reference":"yes"}})"), "p").has_value());
    CHECK_FALSE(config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":{"mode":"native_reference","extra":1}})"), "p").has_value());
    CHECK_FALSE(config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":[]})"), "p").has_value());
}

TEST_CASE("provider catalog: deferred_tools 错形走 expected 不抛,空搜索串放行(FD-08)") {
    const std::string base = R"({"schema_version":2,"revision":"2026-07-25","providers":{"a":{
      "name":"A","wire":"anthropic-messages","base_url":"https://api.a.test",
      "key_env":"A_KEY","default_model":"a-1",
      "models":{"a-1":{{MODEL}}}}}})";
    const auto with_model = [&base](const std::string& model) {
        std::string out = base;
        out.replace(out.find("{{MODEL}}"), 9, model);
        return out;
    };

    // 此前 mode 走 value(std::string) 直取:mode=3、server_tool_search=3/null
    // 直接抛 nlohmann type_error 冲出 ParseProviderCatalogJson——入口只在
    // JSON parse 周围接异常。收敛进共享内核后一律受控拒收(整份)。
    for (const char* model : {
             R"({"name":"A1","deferred_tools":{"mode":3}})",
             R"({"name":"A1","deferred_tools":{"mode":"native_reference","server_tool_search":3}})",
             R"({"name":"A1","deferred_tools":{"mode":"native_reference","server_tool_search":null}})",
             R"({"name":"A1","deferred_tools":{"tool_reference":true}})",
         }) {
        CAPTURE(model);
        CHECK_FALSE(config::ParseProviderCatalogJson(with_model(model), "p").has_value());
    }

    // 空搜索串 ≡ 没写:只声明引用能力,不声明服务端搜索(与
    // DeferredToolsCapability 注释同一口径;schema 的 enum 管源表更严)。
    const auto empty_search = config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":{"mode":"native_reference","tool_reference":true,"server_tool_search":""}})"),
        "p");
    REQUIRE(empty_search.has_value());
    const auto* no_search = empty_search->FindProvider("a")->FindModel("a-1");
    REQUIRE(no_search != nullptr);
    CHECK(no_search->deferred_tools.declared);
    CHECK(no_search->deferred_tools.tool_reference);
    CHECK(no_search->deferred_tools.server_tool_search.empty());

    // 最小合规:只写 mode(schema required),tool_reference 缺省 false。
    const auto minimal = config::ParseProviderCatalogJson(
        with_model(R"({"name":"A1","deferred_tools":{"mode":"native_reference"}})"), "p");
    REQUIRE(minimal.has_value());
    const auto* minimal_model = minimal->FindProvider("a")->FindModel("a-1");
    REQUIRE(minimal_model != nullptr);
    CHECK(minimal_model->deferred_tools.declared);
    CHECK_FALSE(minimal_model->deferred_tools.tool_reference);
}

TEST_CASE("内置目录快照: 官方表确认的 Claude 模型带 deferred_tools,兼容端不带(P3)") {
    const auto catalog = config::ParseProviderCatalogJson(config::embedded::kProviderCatalogJson, "embedded");
    REQUIRE(catalog.has_value());
    const auto* anthropic = catalog->FindProvider("anthropic");
    REQUIRE(anthropic != nullptr);
    // 官方 Model compatibility 表(Fable 5/Opus 5/4.8/4.7/4.6/Sonnet 4.6/
    // Opus 4.5/Sonnet 4.5/Haiku 4.5)确认支持,目录如实声明。
    for (const char* slug : {"claude-fable-5", "claude-opus-5", "claude-opus-4-8", "claude-opus-4-7",
                             "claude-opus-4-6", "claude-sonnet-4-6", "claude-opus-4-5",
                             "claude-sonnet-4-5", "claude-haiku-4-5"}) {
        const auto* model = anthropic->FindModel(slug);
        REQUIRE_MESSAGE(model != nullptr, slug);
        CHECK_MESSAGE(model->deferred_tools.declared, slug);
        CHECK_MESSAGE(model->deferred_tools.tool_reference, slug);
        CHECK_MESSAGE(model->deferred_tools.server_tool_search == "regex", slug);
    }
    // 表外的(Claude Opus 4.1 及更早)与第三方兼容端一律不声明——不按厂
    // 名猜,目录没写就是没声明。
    for (const char* slug : {"claude-opus-4-1", "claude-opus-4", "claude-3-haiku"}) {
        const auto* model = anthropic->FindModel(slug);
        REQUIRE_MESSAGE(model != nullptr, slug);
        CHECK_MESSAGE(!model->deferred_tools.declared, slug);
    }
}

TEST_CASE("内置 Claude 5.5 声明 adaptive output_config.effort,AdaptReasoningForWire 按协议收口") {
    const auto catalog = config::ParseProviderCatalogJson(config::embedded::kProviderCatalogJson, "embedded");
    REQUIRE(catalog.has_value());
    const auto* anthropic = catalog->FindProvider("anthropic");
    REQUIRE(anthropic != nullptr);

    const auto* sonnet55 = anthropic->FindModel("claude-sonnet-5-5");
    REQUIRE(sonnet55 != nullptr);
    CHECK(sonnet55->context_window_tokens == std::size_t{1000000});
    CHECK(sonnet55->max_output_tokens == std::size_t{128000});
    CHECK(sonnet55->default_think == "medium");
    CHECK(sonnet55->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max", "none"});
    CHECK(sonnet55->reasoning.wire_dialect == "effort");
    CHECK(sonnet55->reasoning.dialect.effort_path == "output_config.effort");
    CHECK(sonnet55->reasoning.dialect.toggle_on == "adaptive");
    CHECK(sonnet55->reasoning.dialect.toggle_off == "omit");
    CHECK(sonnet55->reasoning.dialect.verified);
    CHECK_FALSE(sonnet55->deferred_tools.declared);

    const auto* opus55 = anthropic->FindModel("claude-opus-5-5");
    REQUIRE(opus55 != nullptr);
    CHECK(opus55->default_think == "high");
    CHECK(opus55->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});
    CHECK(opus55->reasoning.dialect.effort_path == "output_config.effort");
    CHECK(opus55->reasoning.dialect.toggle_off == "omit");
    CHECK_FALSE(opus55->deferred_tools.declared);

    // Anthropic Messages(如本地自定义 anthropic-messages 端):medium 落 adaptive + output_config.effort,
    // 不退回旧版 thinking.budget_tokens=4096;none 档省略 thinking 与 output_config,不发 disabled。
    api::Request anthropic_req;
    anthropic_req.model = "claude-sonnet-5.5";
    anthropic_req.reasoning_effort = "medium";
    anthropic_req.reasoning = config::AdaptReasoningForWire(sonnet55->reasoning, config::Wire::Anthropic);
    const auto anthropic_body = api::anthropic::BuildRequestJson(anthropic_req);
    CHECK(anthropic_body["thinking"]["type"] == "adaptive");
    CHECK_FALSE(anthropic_body["thinking"].contains("budget_tokens"));
    CHECK(anthropic_body["output_config"]["effort"] == "medium");

    anthropic_req.reasoning_effort = "none";
    const auto anthropic_off_body = api::anthropic::BuildRequestJson(anthropic_req);
    CHECK_FALSE(anthropic_off_body.contains("thinking"));
    CHECK_FALSE(anthropic_off_body.contains("output_config"));

    // 跨协议借用:自定义 openai-chat-completions 端跑同名 Claude 时剥掉不兼容的
    // output_config.effort 方言,保留 supports_effort 让 chat 原生写顶层 reasoning_effort。
    api::Request chat_req;
    chat_req.model = "claude-sonnet-5.5";
    chat_req.reasoning_effort = "medium";
    chat_req.reasoning = config::AdaptReasoningForWire(sonnet55->reasoning, config::Wire::ChatCompletions);
    CHECK(chat_req.reasoning.dialect.empty());
    CHECK(chat_req.reasoning.supports_effort);
    const auto chat_body = api::chat::BuildRequestJson(chat_req);
    CHECK(chat_body["reasoning_effort"] == "medium");
}

TEST_CASE("内置目录快照: Anthropic 与百炼/OpenRouter Anthropic 预设启用 prompt_caching, 非布尔报错") {
    const auto catalog = config::ParseProviderCatalogJson(config::embedded::kProviderCatalogJson, "embedded");
    REQUIRE(catalog.has_value());
    for (const char* id : {"anthropic", "dashscope-anthropic", "openrouter-anthropic"}) {
        const auto* preset = catalog->FindProvider(id);
        REQUIRE_MESSAGE(preset != nullptr, id);
        CHECK_MESSAGE(preset->prompt_caching, id);
        const auto derived = config::ProviderConfigFromPreset(*preset);
        CHECK_MESSAGE(derived.prompt_caching, id);
    }
    const auto* vllm = catalog->FindProvider("vllm-anthropic");
    REQUIRE(vllm != nullptr);
    CHECK_FALSE(vllm->prompt_caching);

    CHECK_FALSE(config::ParseProviderCatalogJson(R"({
      "schema_version": 2, "revision": "2026-12-01",
      "providers": {"d": {"name": "D", "wire": "anthropic-messages",
        "base_url": "https://a.test", "key_env": "D_KEY", "default_model": "m",
        "prompt_caching": "on",
        "models": {"m": {"name": "M"}}}}})", "p").has_value());
}

TEST_CASE("provider catalog: 2026-12 补齐 Claude Haiku 5.5/Fable 5.2、GPT-6.2、Gemini 4 与多家旗舰") {
    const auto catalog = config::ParseProviderCatalogJson(config::embedded::kProviderCatalogJson, "embedded");
    REQUIRE(catalog.has_value());

    const auto* anthropic = catalog->FindProvider("anthropic");
    REQUIRE(anthropic != nullptr);
    const auto* haiku55 = anthropic->FindModel("claude-haiku-5-5");
    REQUIRE(haiku55 != nullptr);
    CHECK(haiku55->context_window_tokens == std::size_t{1000000});
    CHECK(haiku55->max_output_tokens == std::size_t{128000});
    CHECK(haiku55->default_think == "medium");
    CHECK(haiku55->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "max", "none"});
    CHECK(haiku55->reasoning.dialect.effort_path == "output_config.effort");

    const auto* fable52 = anthropic->FindModel("claude-fable-5-2");
    REQUIRE(fable52 != nullptr);
    CHECK(fable52->capabilities.at("off_unsupported"));
    CHECK(fable52->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});
    CHECK(fable52->reasoning.dialect.effort_path == "output_config.effort");

    const auto* openai = catalog->FindProvider("openai");
    REQUIRE(openai != nullptr);
    for (const char* id : {"gpt-6-luna", "gpt-6-sol", "gpt-6.1-sol", "gpt-6.1-terra",
                           "gpt-6.2-astra", "gpt-6.2-sol"}) {
        CAPTURE(id);
        const auto* m = openai->FindModel(id);
        REQUIRE(m != nullptr);
        CHECK(m->context_window_tokens == std::size_t{1050000});
        CHECK(m->max_output_tokens == std::size_t{128000});
        CHECK(m->reasoning.dialect.effort_path == "reasoning.effort");
        CHECK(m->reasoning.supported_efforts ==
              std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});
    }
    // OpenRouter 的 -pro 托管变体不冒充 OpenAI 原厂独立模型 ID。
    CHECK(openai->FindModel("gpt-6.2-sol-pro") == nullptr);

    const auto* gemini = catalog->FindProvider("gemini");
    REQUIRE(gemini != nullptr);
    for (const char* id : {"gemini-3.8-flash", "gemini-4-argon", "gemini-4-carbon",
                           "gemini-4-hydrogen", "gemini-4-neon"}) {
        CAPTURE(id);
        const auto* m = gemini->FindModel(id);
        REQUIRE(m != nullptr);
        CHECK(m->context_window_tokens == std::size_t{1048576});
        CHECK(m->max_output_tokens == std::size_t{65536});
        CHECK(m->reasoning.wire_dialect == "effort");
    }

    CHECK(catalog->FindProvider("dashscope")->FindModel("qwen4-max") != nullptr);
    CHECK(catalog->FindProvider("deepseek")->FindModel("deepseek-v4.1-flash") != nullptr);
    CHECK(catalog->FindProvider("grok")->FindModel("grok-4.7") != nullptr);
    CHECK(catalog->FindProvider("minimax")->FindModel("minimax-m3.1-flash") != nullptr);
    CHECK(catalog->FindProvider("mistral")->FindModel("mistral-large-4-0") != nullptr);
    CHECK(catalog->FindProvider("stepfun")->FindModel("step-5") != nullptr);

    const auto* openrouter = catalog->FindProvider("openrouter");
    REQUIRE(openrouter != nullptr);
    for (const char* id : {"amazon/ergo-1.0", "anthropic/claude-haiku-5.5", "anthropic/claude-fable-5.2",
                           "openai/gpt-6.2-astra", "openai/gpt-6.2-sol", "openai/gpt-6.2-sol-pro",
                           "google/gemini-4-carbon", "google/gemini-4-neon",
                           "moonshotai/kimi-k3.1-pro", "qwen/qwen4-max",
                           "minimax/minimax-m3.1-flash", "mistralai/mistral-large-4-0",
                           "stepfun/step-5"}) {
        CAPTURE(id);
        CHECK(openrouter->FindModel(id) != nullptr);
    }
    CHECK(openrouter->FindModel("openrouter/auto") == nullptr);

    const auto* bedrock = catalog->FindProvider("bedrock");
    REQUIRE(bedrock != nullptr);
    CHECK(bedrock->wire == config::Wire::ChatCompletions);
    CHECK(bedrock->key_env == "AWS_BEARER_TOKEN_BEDROCK");
    CHECK(bedrock->default_model == "global.amazon.ergo-1.0");
    for (const char* id : {"global.amazon.ergo-1.0", "us.amazon.ergo-1.0"}) {
        CAPTURE(id);
        const auto* ergo = bedrock->FindModel(id);
        REQUIRE(ergo != nullptr);
        CHECK(ergo->context_window_tokens == std::size_t{1048576});
        CHECK(ergo->max_output_tokens == std::size_t{131072});
        CHECK(ergo->capabilities.at("off_unsupported"));
        CHECK(ergo->reasoning.supported_efforts ==
              std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});
    }
    const auto* or_ergo = openrouter->FindModel("amazon/ergo-1.0");
    REQUIRE(or_ergo != nullptr);
    CHECK(or_ergo->capabilities.at("off_unsupported"));
    CHECK(or_ergo->reasoning.supported_efforts ==
          std::vector<std::string>{"low", "medium", "high", "xhigh", "max"});
    CHECK(catalog->FindProvider("gateway")->FindModel("amazon/ergo-1.0") != nullptr);
    CHECK(catalog->FindProvider("huggingface")->FindModel("Amazon-FMR/Ergo") != nullptr);
}
