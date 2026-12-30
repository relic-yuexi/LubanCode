#include "config/config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

// 共用词表归 text，不牵扯 CLI 交互逻辑。
#include "text/i18n.hpp"
#include "config/runtime_paths.hpp"
#include "platform/paths.hpp"
#include "platform/atomic_write.hpp"  // 渠道向导定点更新的原子写(§5.2)
// telemetry 值域校验(端云协同可观测单 T2):data_class 四档名与 endpoint
// 形状(禁 userinfo/query)认 telemetry 合同的同一张表,不在 config 再抄一份。
#include "telemetry/contract.hpp"
#include "telemetry/exporter.hpp"

namespace lubancode::config {

namespace {

// 读一个环境变量;没设置或者是空串都算"没有"。跨平台单起委托 platform 层
// (Windows _dupenv_s / POSIX getenv 的分支收拢在那边)。
std::optional<std::string> GetEnv(const char* name) {
    return platform::GetEnvVar(name);
}

// 前向声明:定义在下面另一段匿名命名空间里(跟 UpdateProvidersInConfigFile
// 挨着),这里提前声明给 SaveConfigFile 用——同一个翻译单元里的匿名命名空间
// 全部等价于同一个具名空间,提前声明、后面定义没问题。
nlohmann::json ProvidersToJson(const std::vector<ProviderConfig>& providers);

// goals 段的时长字符串("2h"/"90m"/"45s"/裸秒数)折毫秒。纯函数,单测钉;
// 认不得的形状返回 false,调用方按默认收(救命阀取舍)。
bool ParseDurationToMillis(const std::string& text, std::int64_t& out_ms) {
    std::size_t i = 0;
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    if (i >= text.size()) return false;
    std::int64_t number = 0;
    bool any_digit = false;
    while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
        number = number * 10 + (text[i] - '0');
        any_digit = true;
        ++i;
    }
    if (!any_digit) return false;
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    std::string unit;
    while (i < text.size()) {
        const char c = text[i];
        ++i;
        if (std::isspace(static_cast<unsigned char>(c))) continue;  // 尾空格不进 unit
        unit += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::int64_t multiplier = 0;
    if (unit.empty() || unit == "s" || unit == "sec" || unit == "secs" || unit == "seconds") {
        multiplier = 1000;
    } else if (unit == "m" || unit == "min" || unit == "mins" || unit == "minutes") {
        multiplier = 60 * 1000;
    } else if (unit == "h" || unit == "hr" || unit == "hrs" || unit == "hours") {
        multiplier = 60 * 60 * 1000;
    } else if (unit == "d" || unit == "days") {
        multiplier = 24 * 60 * 60 * 1000;
    } else {
        return false;
    }
    out_ms = number * multiplier;
    return true;
}

}  // namespace

std::optional<std::string> HomeDir() {
    return platform::HomeDir();
}

namespace {

// 读一枚应用根变量并折 UTF-8(Windows env 是 ACP 字节,与 HomeDir 同一
// 个坑);用 GetEnvVarPresent——空串也算"设了",空值留给调用方/启动门
// 判配置错误,不在读取口吞掉。
std::optional<std::string> GetAppRootEnvUtf8(const char* name) {
    // GetEnvVarPresent 在 Windows 走 GetEnvironmentVariableW 底座,值经
    // WideToUtf8 已是 UTF-8(空值条目对 CRT 不可见,Win32 面才读得到——
    // 这是它在 Windows 的存在理由);POSIX 的 env 本来就是 UTF-8 字节串。
    // 两侧都直通,不做 ACP 二次转换。
    return platform::GetEnvVarPresent(name);
}

// 应用根变量的值够不够格当根:非空且绝对。坏值不当根用(返回 false),
// 也不静默回个人目录——启动门 ResolveRuntimePaths 对坏值明拒,这里只是
// 库级兜底(测试/嵌入方绕过启动门时)。
bool IsViableRootValue(const std::string& value) {
    if (value.empty()) {
        return false;
    }
    return platform::Utf8ToPath(value).is_absolute();
}

}  // namespace

std::optional<std::string> HomeLubancodeDir() {
    // 应用根语义(应用Worker接入单 §4.1):LUBANCODE_HOME 有效设置时,值
    // 即参数根本身,不追加 .lubancode。
    if (const auto app_root = GetAppRootEnvUtf8("LUBANCODE_HOME")) {
        if (!IsViableRootValue(*app_root)) {
            // 空值/相对路径:启动门已明拒;库级不拿它当根,更不回个人目录。
            return std::nullopt;
        }
        return *app_root;
    }
    const auto home = HomeDir();
    if (!home.has_value()) {
        return std::nullopt;
    }
#ifdef _WIN32
    // %USERPROFILE% 经 _dupenv_s 拿到的是系统 ANSI 代码页(国内机器 GBK)
    // 字节:先按 ACP 解回再出 UTF-8,不许窄口往返把编码漂移带进来——用户
    // 名带中文/emoji 时这条路就是整场的根路径,编码错了处处错。
    const std::string home_utf8 = platform::AcpBytesToUtf8(*home);
#else
    // POSIX 的 env 本来就是 UTF-8 字节串,原样用。
    const std::string& home_utf8 = *home;
#endif
    return home_utf8 + "/.lubancode";
}

std::optional<std::string> StateRootDir() {
    // 应用根语义:状态写入落数据根。HomeLubancodeDir 已对 LUBANCODE_HOME
    // 的坏值返回 nullopt,这里沿用同一道闸;数据根取值与 ResolveRuntimePaths
    // 同口径(显式 DATA_HOME 或默认 <HOME>/data)。
    if (const auto app_root = GetAppRootEnvUtf8("LUBANCODE_HOME")) {
        if (!IsViableRootValue(*app_root)) {
            return std::nullopt;
        }
        if (const auto data_root = GetAppRootEnvUtf8("LUBANCODE_DATA_HOME")) {
            if (!IsViableRootValue(*data_root)) {
                return std::nullopt;
            }
            return *data_root;
        }
        return *app_root + "/data";
    }
    // 孤立 LUBANCODE_DATA_HOME(无 HOME):启动门明拒;库级返回 nullopt,
    // 写入点按"无根"跳过(纯内存/禁用),不落个人目录。
    if (GetAppRootEnvUtf8("LUBANCODE_DATA_HOME").has_value()) {
        return std::nullopt;
    }
    return HomeLubancodeDir();
}

bool AppRootActive() {
    const auto app_root = GetAppRootEnvUtf8("LUBANCODE_HOME");
    return app_root.has_value() && IsViableRootValue(*app_root);
}

std::optional<std::string> PersonalMaterialsHomeDir() {
    // 应用根语义下,以 OS 主目录为锚的个人材料层(.agents/skills、
    // .lubancode/skills)整层裁掉——应用 Worker 的视野里没有个人家目录
    // (应用Worker接入单 §4.2);参数根内的 skills/agents 来源装配归 P2。
    // 个人模式原样:HomeDir()。
    if (AppRootActive()) {
        return std::nullopt;
    }
    return HomeDir();
}

// 新位置配置文件的路径:<base_dir>/.lubancode/config.json。
std::filesystem::path NewConfigPathFor(const std::filesystem::path& base_dir) {
    return base_dir / ".lubancode" / "config.json";
}

// 旧位置配置文件的路径:<base_dir>/.lubancode.json。
std::filesystem::path OldConfigPathFor(const std::filesystem::path& base_dir) {
    return base_dir / ".lubancode.json";
}

// wire 规范名(wire 更名单,2026-08):跟业内叫法对齐;旧名
// 永久当别名认——用户已有的配置文件里写的是旧名,解析不许崩,但落盘/展示
// 一律走 ProviderWireName 的规范名。
std::expected<Wire, std::string> ParseProviderWire(const std::string& raw) {
    if (raw == "anthropic-messages" || raw == "anthropic") {
        return Wire::Anthropic;
    }
    if (raw == "openai-responses" || raw == "responses") {
        return Wire::Responses;
    }
    if (raw == "openai-chat-completions" || raw == "chat_completions" || raw == "chat") {
        return Wire::ChatCompletions;
    }
    if (raw == "google-generate-content") {
        return Wire::GoogleGenerateContent;
    }
    return std::unexpected(
        "只认得 anthropic-messages、openai-responses、openai-chat-completions 或 google-generate-content"
        "(旧名 anthropic/responses/chat_completions 也认),写的是: " +
        raw);
}

std::string ProviderWireName(Wire wire) {
    switch (wire) {
        case Wire::Anthropic:
            return "anthropic-messages";
        case Wire::Responses:
            return "openai-responses";
        case Wire::ChatCompletions:
            return "openai-chat-completions";
        case Wire::GoogleGenerateContent:
            return "google-generate-content";
    }
    return "anthropic-messages";
}

std::expected<bool, std::string> ParseBoolToggle(const std::string& raw) {
    std::string lower = raw;
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (lower == "on" || lower == "true" || lower == "1") {
        return true;
    }
    if (lower == "off" || lower == "false" || lower == "0") {
        return false;
    }
    return std::unexpected("只认得 on/off、true/false、1/0,写的是: " + raw);
}

std::expected<void, std::string> ValidateProviderConfig(const ProviderConfig& provider) {
    if (provider.name.empty()) {
        return std::unexpected("provider 名字不能为空");
    }
    if (provider.base_url.rfind("http://", 0) != 0 && provider.base_url.rfind("https://", 0) != 0) {
        return std::unexpected("base_url 得以 http:// 或 https:// 开头");
    }
    // 鉴权按模式校验(向导重排单):none 允许 key_env 为空;env 要求变量名
    // 非空;inline 要求 key 非空。错误按模式说人话,不笼统喊"key_env 为空"。
    switch (provider.auth) {
        case ProviderAuthMode::None:
            break;
        case ProviderAuthMode::Env:
            if (provider.key_env.empty()) {
                return std::unexpected("auth=env 时 key_env(环境变量名)不能为空");
            }
            break;
        case ProviderAuthMode::Inline:
            if (provider.api_key.empty()) {
                return std::unexpected("auth=inline 时 api_key 不能为空");
            }
            break;
    }
    if (provider.context_window_tokens == 0) {
        return std::unexpected("context_window 得是正整数");
    }
    if (const auto ua_valid = ValidateUserAgentValue(provider.user_agent); !ua_valid.has_value()) {
        return std::unexpected(ua_valid.error());
    }
    return {};
}

namespace {

std::string TrimAsciiView(std::string_view raw) {
    std::size_t begin = 0;
    while (begin < raw.size() && (raw[begin] == ' ' || raw[begin] == '\t')) {
        ++begin;
    }
    std::size_t end = raw.size();
    while (end > begin && (raw[end - 1] == ' ' || raw[end - 1] == '\t')) {
        --end;
    }
    return std::string(raw.substr(begin, end - begin));
}

std::string LowerAsciiView(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (const char c : raw) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

}  // namespace

const std::vector<UserAgentPreset>& UserAgentPresets() {
    static const std::vector<UserAgentPreset> kPresets = {
        {"claude-code", "Claude Code", "claude-cli/2.1.76 (external, cli)", {"claude", "claude-cli"}},
        {"codex", "Codex CLI", "codex_cli_rs/0.98.0", {"codex-cli", "codex_cli_rs"}},
        {"kimi-cli", "Kimi CLI", "KimiCLI/1.12.0", {"kimi", "kimicli"}},
        {"roocode", "RooCode", "RooCode/3.36.0", {"roo", "roo-code"}},
        {"cline", "Cline", "Cline/3.45.0", {}},
        {"cursor", "Cursor", "Cursor/0.49.6", {}},
        {"opencode", "OpenCode", "opencode/1.2.0", {"open-code"}},
    };
    return kPresets;
}

const UserAgentPreset* FindUserAgentPreset(std::string_view token) {
    const std::string key = LowerAsciiView(TrimAsciiView(token));
    if (key.empty()) {
        return nullptr;
    }
    for (const UserAgentPreset& preset : UserAgentPresets()) {
        if (LowerAsciiView(preset.id) == key) {
            return &preset;
        }
        for (const std::string& alias : preset.aliases) {
            if (LowerAsciiView(alias) == key) {
                return &preset;
            }
        }
    }
    return nullptr;
}

const UserAgentPreset* MatchUserAgentPresetByValue(std::string_view ua_value) {
    const std::string trimmed = TrimAsciiView(ua_value);
    if (trimmed.empty()) {
        return nullptr;
    }
    if (const UserAgentPreset* by_id = FindUserAgentPreset(trimmed); by_id != nullptr) {
        return by_id;
    }
    for (const UserAgentPreset& preset : UserAgentPresets()) {
        if (preset.value == trimmed) {
            return &preset;
        }
    }
    return nullptr;
}

std::expected<void, std::string> ValidateUserAgentValue(std::string_view raw) {
    for (const char ch : raw) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        if ((uc < 0x20 && uc != '\t') || uc == 0x7F) {
            return std::unexpected("user_agent 不能包含换行或控制字符");
        }
    }
    return {};
}

bool IsClearUserAgentToken(std::string_view raw) {
    const std::string lower = LowerAsciiView(TrimAsciiView(raw));
    return lower.empty() || lower == "default" || lower == "off" || lower == "none" || lower == "clear";
}

std::string ResolveUserAgentValue(std::string_view raw) {
    const std::string trimmed = TrimAsciiView(raw);
    if (IsClearUserAgentToken(trimmed)) {
        return std::string();
    }
    if (const UserAgentPreset* preset = FindUserAgentPreset(trimmed); preset != nullptr) {
        return preset->value;
    }
    return trimmed;
}

std::expected<ProviderAuthMode, std::string> ParseProviderAuthMode(const std::string& raw) {
    if (raw == "none") {
        return ProviderAuthMode::None;
    }
    if (raw == "env") {
        return ProviderAuthMode::Env;
    }
    if (raw == "inline") {
        return ProviderAuthMode::Inline;
    }
    return std::unexpected("auth 字段只认得 none/env/inline,写的是: " + raw);
}

std::string ProviderAuthModeName(ProviderAuthMode mode) {
    switch (mode) {
        case ProviderAuthMode::None:
            return "none";
        case ProviderAuthMode::Env:
            return "env";
        case ProviderAuthMode::Inline:
            return "inline";
    }
    return "env";
}

std::expected<void, std::string> ValidateProviderName(const std::string& name,
                                                        const std::vector<ProviderConfig>& existing) {
    if (name.empty()) {
        return std::unexpected("provider 名字不能为空");
    }
    for (const char c : name) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.' || c == '-';
        if (!ok) {
            return std::unexpected("provider 名字只能包含字母、数字、下划线、点、短横线: " + name);
        }
    }
    if (FindProvider(existing, name) != nullptr) {
        return std::unexpected("provider 已存在: " + name);
    }
    return {};
}

ProviderAuthResolution ResolveProviderAuth(const ProviderConfig& provider) {
    ProviderAuthResolution out;
    switch (provider.auth) {
        case ProviderAuthMode::None:
            out.status = ProviderAuthResolution::Status::NotRequired;
            out.env_name = provider.key_env;
            return out;
        case ProviderAuthMode::Inline:
            if (!provider.api_key.empty()) {
                out.status = ProviderAuthResolution::Status::Ready;
                out.key = provider.api_key;
                out.source = ProviderAuthResolution::KeySource::Inline;
            } else {
                out.status = ProviderAuthResolution::Status::Missing;
            }
            return out;
        case ProviderAuthMode::Env: {
            // 钥匙撞车单:inline 是底座,key_env 变量存在且有值才压过它;
            // 变量不在(未设/空串)回落 inline,不判缺——两把都无才算缺。
            // 实战里 Claude Code 这类工具爱往通名变量塞别家钥匙,变量整个
            // 接管会让配置里贴好的 key 悄悄失效(401);倒过来、变量当显式
            // 覆盖并留 conflict 标记叫人,两头都看得见。
            out.env_name = provider.key_env;
            out.status = ProviderAuthResolution::Status::Missing;
            std::optional<std::string> env_value;
            if (!provider.key_env.empty()) {
                env_value = GetEnv(provider.key_env.c_str());
            }
            const bool has_env = env_value.has_value() && !env_value->empty();
            const bool has_inline = !provider.api_key.empty();
            if (has_env) {
                out.status = ProviderAuthResolution::Status::Ready;
                out.key = *env_value;
                out.source = ProviderAuthResolution::KeySource::EnvVar;
                if (has_inline && provider.api_key != *env_value) {
                    out.conflict = true;  // 两把都有且不一致:变量赢,叫人
                }
            } else if (has_inline) {
                out.status = ProviderAuthResolution::Status::Ready;
                out.key = provider.api_key;
                out.source = ProviderAuthResolution::KeySource::Inline;
            }
            return out;
        }
    }
    return out;
}

std::optional<std::string> ProviderApiKey(const ProviderConfig& provider) {
    const ProviderAuthResolution resolved = ResolveProviderAuth(provider);
    return resolved.status == ProviderAuthResolution::Status::Ready ? resolved.key : std::nullopt;
}

std::optional<std::string> ProviderAuthConflictWarning(const ProviderConfig& provider) {
    const ProviderAuthResolution resolved = ResolveProviderAuth(provider);
    if (!resolved.conflict || !resolved.key.has_value()) {
        return std::nullopt;
    }
    // 打码走 MaskApiKey 同款(露前缀认钥匙,其余遮死),两把都露的是打码值。
    return lubancode::text::trf("warn.auth_key_conflict", provider.key_env, MaskApiKey(*resolved.key),
                    MaskApiKey(provider.api_key));
}

const ProviderConfig* FindProvider(const std::vector<ProviderConfig>& providers, const std::string& name) {
    for (const ProviderConfig& provider : providers) {
        if (provider.name == name) {
            return &provider;
        }
    }
    return nullptr;
}

namespace {

bool IsEnvironmentSource(Source source) {
    return source == Source::LubanEnv || source == Source::LubancodeEnv;
}

bool EnvironmentOverridesProviderBinding(const Config& config, const ConfigSources& sources,
                                         const ProviderConfig& provider) {
    return (IsEnvironmentSource(sources.wire) && config.wire != provider.wire) ||
           (IsEnvironmentSource(sources.base_url) && config.base_url != provider.base_url) ||
           (IsEnvironmentSource(sources.model) && !provider.model.empty() && config.model != provider.model);
}

}  // namespace

void ApplyProviderToRuntimeConfig(Config& config, const ProviderConfig& provider) {
    const ProviderAuthResolution auth = ResolveProviderAuth(provider);
    config.wire = provider.wire;
    config.base_url = provider.base_url;
    config.auth_token = auth.status == ProviderAuthResolution::Status::Ready ? *auth.key : std::string();
    config.auth_mode = provider.auth;
    config.model = provider.model;
    config.context_window_tokens = provider.context_window_tokens;
    config.native_web_search = provider.native_web_search;
    config.prompt_caching = provider.prompt_caching;
    config.stream_usage = provider.stream_usage;
    config.reasoning_replay = provider.reasoning_replay;
    config.reasoning_delta_field = provider.reasoning_delta_field;
    config.reasoning_replay_field = provider.reasoning_replay_field;
    config.extra_body = provider.extra_body;
    config.extra_headers = provider.extra_headers;
    config.user_agent = provider.user_agent;
    config.provider_think_levels = provider.supported_think_levels;
    config.think_param = provider.think_param;
    config.think_passthrough = provider.think_passthrough;
    config.metrics_url = provider.metrics_url;
    config.provider_max_output_tokens = provider.max_output_tokens;
    config.stream_usage_declared = provider.stream_usage_declared;
    config.active_provider = provider.name;
}

std::string ProviderConnectionFingerprint(const ProviderConfig& provider) {
    // 口径 = ApplyProviderToRuntimeConfig 的字段集 + 解析后的鉴权值:展开
    // 会改到什么,指纹就认什么。key_env/api_key 不按原文单列,只认
    // ResolveProviderAuth 折出来的实际生效那把——换变量名而生效值没变,
    // 后端行为没变,不该动缓存。
    const ProviderAuthResolution auth = ResolveProviderAuth(provider);
    nlohmann::json fingerprint = nlohmann::json::object();
    fingerprint["wire"] = static_cast<int>(provider.wire);
    fingerprint["base_url"] = provider.base_url;
    fingerprint["auth_mode"] = static_cast<int>(provider.auth);
    fingerprint["auth_key"] =
        auth.status == ProviderAuthResolution::Status::Ready ? *auth.key : std::string();
    fingerprint["model"] = provider.model;
    fingerprint["context_window_tokens"] = provider.context_window_tokens;
    fingerprint["native_web_search"] = provider.native_web_search;
    fingerprint["prompt_caching"] = provider.prompt_caching;
    fingerprint["stream_usage"] = provider.stream_usage;
    fingerprint["stream_usage_declared"] = provider.stream_usage_declared;
    fingerprint["reasoning_replay"] = provider.reasoning_replay;
    fingerprint["reasoning_delta_field"] = provider.reasoning_delta_field;
    fingerprint["reasoning_replay_field"] = provider.reasoning_replay_field;
    fingerprint["extra_body"] = provider.extra_body;
    fingerprint["extra_headers"] = provider.extra_headers;
    fingerprint["user_agent"] = provider.user_agent;
    fingerprint["supported_think_levels"] = provider.supported_think_levels;
    fingerprint["think_param"] = provider.think_param;
    fingerprint["think_passthrough"] = provider.think_passthrough;
    fingerprint["metrics_url"] = provider.metrics_url;
    fingerprint["max_output_tokens"] = provider.max_output_tokens.has_value()
                                           ? nlohmann::json(*provider.max_output_tokens)
                                           : nlohmann::json(nullptr);
    return fingerprint.dump();
}

bool ApplyConfiguredActiveProvider(ConfigResult& result) {
    if (result.config.active_provider.empty()) {
        return false;
    }
    const ProviderConfig* provider = FindProvider(result.config.providers, result.config.active_provider);
    if (provider == nullptr) {
        result.config.active_provider.clear();
        result.sources.active_provider = Source::Default;
        return false;
    }
    const bool environment_unbound =
        EnvironmentOverridesProviderBinding(result.config, result.sources, *provider);

    // Source 枚举按优先级从高到低排列。选择名与 provider 条目两者谁
    // 层级更高就按谁算；只覆盖同级或更低字段。
    const Source source = static_cast<int>(result.sources.active_provider) <
                                  static_cast<int>(result.sources.providers)
                              ? result.sources.active_provider
                              : result.sources.providers;
    const auto can_override = [source](Source current) {
        return static_cast<int>(current) >= static_cast<int>(source);
    };
    if (can_override(result.sources.wire)) {
        result.config.wire = provider->wire;
        result.sources.wire = source;
    }
    if (can_override(result.sources.base_url)) {
        result.config.base_url = provider->base_url;
        result.sources.base_url = source;
    }
    if (!environment_unbound && can_override(result.sources.auth_token)) {
        // 鉴权三态:auth=none 时 auth_token 就是空,但那是合法状态——把模式
        // 一并镜像过去,RequireApiKey 靠它分"无需鉴权"与"缺 key"。
        result.config.auth_token = ProviderApiKey(*provider).value_or(std::string());
        result.config.auth_mode = provider->auth;
        result.sources.auth_token = source;
    }
    if (can_override(result.sources.model)) {
        result.config.model = provider->model;
        result.sources.model = source;
    }
    if (!environment_unbound && can_override(result.sources.context_window_tokens)) {
        result.config.context_window_tokens = provider->context_window_tokens;
        result.sources.context_window_tokens = source;
    }
    if (!environment_unbound && !provider->model_reasoning_effort.empty() && can_override(result.sources.think)) {
        result.config.think = provider->model_reasoning_effort;
        result.sources.think = source;
    }
    if (!environment_unbound && can_override(result.sources.extra_body)) {
        result.config.extra_body = provider->extra_body;
        result.sources.extra_body = source;
    }
    if (!environment_unbound && can_override(result.sources.extra_headers)) {
        result.config.extra_headers = provider->extra_headers;
        result.sources.extra_headers = source;
    }
    if (!environment_unbound && !provider->user_agent.empty() && can_override(result.sources.user_agent)) {
        result.config.user_agent = provider->user_agent;
        result.sources.user_agent = source;
    }
    if (!environment_unbound) {
        result.config.native_web_search = provider->native_web_search;
        result.config.prompt_caching = provider->prompt_caching;
        result.config.stream_usage = provider->stream_usage;
        result.config.reasoning_replay = provider->reasoning_replay;
        result.config.reasoning_delta_field = provider->reasoning_delta_field;
        result.config.reasoning_replay_field = provider->reasoning_replay_field;
        // Effort/缓存诊断声明镜像(本地兼容端诊断单):provider 是唯一来源,
        // 切过去就带上;单 provider 顶层写法没有条目,镜像字段保持默认(未声明)。
        result.config.provider_think_levels = provider->supported_think_levels;
        result.config.think_param = provider->think_param;
        result.config.think_passthrough = provider->think_passthrough;
        result.config.metrics_url = provider->metrics_url;
        result.config.provider_max_output_tokens = provider->max_output_tokens;
        result.config.stream_usage_declared = provider->stream_usage_declared;
    } else {
        // 这枚 ConfigResult 也可能被调用方重复套用。既已脱钩，旧 provider
        // 的镜像值须当场倒干净，不能仗着“启动时多半是默认值”碰运气。
        result.config.native_web_search = false;
        result.config.prompt_caching = false;
        result.config.stream_usage = false;
        result.config.reasoning_replay.clear();
        result.config.reasoning_delta_field.clear();
        result.config.reasoning_replay_field.clear();
        result.config.provider_think_levels.clear();
        result.config.think_param.clear();
        result.config.think_passthrough = true;
        result.config.metrics_url.clear();
        result.config.provider_max_output_tokens.reset();
        result.config.stream_usage_declared = false;
    }
    return true;
}

bool SetProviderNativeWebSearch(std::vector<ProviderConfig>& providers, const std::string& name, bool enabled) {
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.native_web_search = enabled;
            return true;
        }
    }
    return false;
}

bool SetProviderPromptCaching(std::vector<ProviderConfig>& providers, const std::string& name, bool enabled) {
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.prompt_caching = enabled;
            return true;
        }
    }
    return false;
}

bool SetProviderExtraBody(std::vector<ProviderConfig>& providers, const std::string& name,
                           const nlohmann::json& body) {
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.extra_body = body;
            return true;
        }
    }
    return false;
}

bool SetProviderStreamUsage(std::vector<ProviderConfig>& providers, const std::string& name, bool enabled) {
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.stream_usage = enabled;
            provider.stream_usage_declared = true;  // 探针写回 = 显式声明
            return true;
        }
    }
    return false;
}

bool SetProviderExtraHeader(std::vector<ProviderConfig>& providers, const std::string& name,
                             const std::string& header_name, const std::string& value) {
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            if (value.empty()) {
                provider.extra_headers.erase(header_name);
            } else {
                provider.extra_headers[header_name] = value;
            }
            return true;
        }
    }
    return false;
}

bool SetProviderUserAgent(std::vector<ProviderConfig>& providers, const std::string& name,
                          const std::string& user_agent) {
    if (!ValidateUserAgentValue(user_agent).has_value()) {
        return false;
    }
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.user_agent = user_agent;
            return true;
        }
    }
    return false;
}

bool SetProviderAuthMode(std::vector<ProviderConfig>& providers, const std::string& name,
                         ProviderAuthMode mode) {
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.auth = mode;
            // 只换模式,不动 key_env/api_key 既有值:换成 none 后空 key_env
            // 从此合法;换回 env/inline 时若缺变量名/key,由调用方接着开
            // 输入页补齐(ValidateProviderConfig 兜底拦半截配置)。
            return true;
        }
    }
    return false;
}

// 鉴权 setter 三件(骨架拆解反弹·问题 4):改法与落盘侧
// SetProviderXxxInGlobalConfig 的 mutate 逐字对齐;空 key/空变量名是半截
// 配置,拒绝不落。语义与用法见 config.hpp 的声明处注释。
bool SetProviderAuthInline(std::vector<ProviderConfig>& providers, const std::string& name,
                           const std::string& api_key) {
    if (api_key.empty()) {
        return false;
    }
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.auth = ProviderAuthMode::Inline;
            provider.api_key = api_key;
            return true;
        }
    }
    return false;
}

bool SetProviderAuthEnv(std::vector<ProviderConfig>& providers, const std::string& name,
                        const std::string& key_env) {
    if (key_env.empty()) {
        return false;
    }
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.auth = ProviderAuthMode::Env;
            provider.key_env = key_env;
            return true;
        }
    }
    return false;
}

bool SetProviderAuthNone(std::vector<ProviderConfig>& providers, const std::string& name) {
    for (ProviderConfig& provider : providers) {
        if (provider.name == name) {
            provider.auth = ProviderAuthMode::None;
            provider.key_env.clear();
            return true;
        }
    }
    return false;
}

bool ReplaceProvider(std::vector<ProviderConfig>& providers, const std::string& name,
                     const ProviderConfig& provider) {
    if (provider.name != name) {
        return false;  // 改名不支持:edit 向导明说不许,这里也不留暗门
    }
    for (ProviderConfig& entry : providers) {
        if (entry.name == name) {
            entry = provider;
            return true;
        }
    }
    return false;
}

std::string ToString(Source source) {
    switch (source) {
        case Source::LubanEnv:
            return lubancode::text::tr("config.source.luban_env");
        case Source::LubancodeEnv:
            return lubancode::text::tr("config.source.lubancode_env");
        case Source::ProjectConfigFile:
            return lubancode::text::tr("config.source.project_config_file");
        case Source::GlobalConfigFile:
            return lubancode::text::tr("config.source.global_config_file");
        case Source::Default:
            return lubancode::text::tr("config.source.default");
    }
    return lubancode::text::tr("config.source.unknown");
}

bool EnvironmentOverridesActiveProvider(const Config& config, const ConfigSources& sources,
                                        const std::string& active_provider) {
    if (active_provider.empty()) {
        return false;
    }
    const ProviderConfig* provider = FindProvider(config.providers, active_provider);
    if (provider == nullptr) {
        return false;
    }
    return EnvironmentOverridesProviderBinding(config, sources, *provider);
}

std::string BoundProviderName(const Config& config, const std::string& active_provider) {
    const ProviderConfig* provider = FindProvider(config.providers, active_provider);
    if (provider == nullptr || config.wire != provider->wire || config.base_url != provider->base_url ||
        (!provider->model.empty() && config.model != provider->model)) {
        return {};
    }
    return active_provider;
}

std::string ToString(ToolCallingMode mode) {
    switch (mode) {
        case ToolCallingMode::Json: return "json";
        case ToolCallingMode::Programmatic: return "programmatic";
        case ToolCallingMode::Auto: return "auto";
    }
    return "json";
}

std::expected<ToolCallingMode, std::string> ParseToolCallingMode(const std::string& raw) {
    if (raw == "json") return ToolCallingMode::Json;
    if (raw == "programmatic") return ToolCallingMode::Programmatic;
    if (raw == "auto") return ToolCallingMode::Auto;
    return std::unexpected("tool_calling 只认 json / programmatic / auto,收到: \"" + raw + "\"");
}

std::expected<std::size_t, std::string> ParseContextWindowTokens(const std::string& raw) {
    if (raw.empty()) {
        return std::unexpected(std::string("context_window 不能是空串"));
    }

    std::string lower = raw;
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    std::size_t multiplier = 1;
    std::string digits = lower;
    if (lower.back() == 'k') {
        multiplier = 1000;
        digits = lower.substr(0, lower.size() - 1);
    } else if (lower.back() == 'm') {
        multiplier = 1000000;
        digits = lower.substr(0, lower.size() - 1);
    }

    if (digits.empty()) {
        return std::unexpected("context_window 取值不对: " + raw + "(k/m 后缀前面得跟数字,比如 256k)");
    }
    for (const char c : digits) {
        if (std::isdigit(static_cast<unsigned char>(c)) == 0) {
            return std::unexpected("context_window 取值不对: " + raw + "(只认 256k / 512k / 1m 这种写法,或者裸数字)");
        }
    }

    long long value = 0;
    try {
        std::size_t consumed = 0;
        value = std::stoll(digits, &consumed);
        if (consumed != digits.size()) {
            return std::unexpected("context_window 取值不对: " + raw);
        }
    } catch (...) {
        return std::unexpected("context_window 取值不对: " + raw);
    }

    if (value <= 0) {
        return std::unexpected("context_window 必须是正数: " + raw);
    }

    return static_cast<std::size_t>(value) * multiplier;
}

namespace {

// pre_tool/post_tool 认 matcher 字段,session_start/session_end 不认——用
// with_matcher 区分,复用同一份数组解析逻辑。
std::expected<std::vector<HookEntry>, std::string> ParseHookEntryArray(const nlohmann::json& arr,
                                                                          const std::string& field_name,
                                                                          bool with_matcher,
                                                                          const std::string& file_path_for_error) {
    if (!arr.is_array()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks." + field_name + " 字段必须是数组");
    }
    std::vector<HookEntry> out;
    out.reserve(arr.size());
    for (std::size_t i = 0; i < arr.size(); ++i) {
        const auto& item = arr[i];
        if (!item.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks." + field_name + "[" +
                                    std::to_string(i) + "] 必须是一个 JSON object");
        }
        if (!item.contains("command") || !item["command"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks." + field_name + "[" +
                                    std::to_string(i) + "] 缺少必填字段 command(字符串)");
        }
        HookEntry entry;
        entry.command = item["command"].get<std::string>();
        entry.source_path = file_path_for_error;
        if (with_matcher) {
            entry.matcher = "*";  // 缺省当 "*"
            if (item.contains("matcher")) {
                if (!item["matcher"].is_string()) {
                    return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks." + field_name + "[" +
                                            std::to_string(i) + "] 的 matcher 字段必须是字符串");
                }
                const std::string matcher = item["matcher"].get<std::string>();
                if (!matcher.empty()) {
                    entry.matcher = matcher;
                }
            }
        }
        out.push_back(std::move(entry));
    }
    return out;
}

}  // namespace

std::expected<std::map<std::string, McpServerConfig>, std::string> ParseMcpServersConfig(
    const nlohmann::json& mcp_servers_json, const std::string& file_path_for_error) {
    if (!mcp_servers_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 mcpServers 字段必须是一个 JSON object");
    }

    std::map<std::string, McpServerConfig> out;
    for (auto it = mcp_servers_json.begin(); it != mcp_servers_json.end(); ++it) {
        const std::string& server_name = it.key();
        const nlohmann::json& value = it.value();
        if (!value.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 mcpServers." + server_name +
                                    " 必须是一个 JSON object");
        }
        if (!value.contains("command") || !value["command"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 mcpServers." + server_name +
                                    " 缺少必填字段 command(字符串)");
        }

        McpServerConfig server;
        server.command = value["command"].get<std::string>();

        if (value.contains("args")) {
            if (!value["args"].is_array()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 mcpServers." + server_name +
                                        ".args 字段必须是数组");
            }
            for (const auto& item : value["args"]) {
                if (!item.is_string()) {
                    return std::unexpected("配置文件 " + file_path_for_error + " 里的 mcpServers." + server_name +
                                            ".args 数组元素必须是字符串");
                }
                server.args.push_back(item.get<std::string>());
            }
        }

        if (value.contains("env")) {
            if (!value["env"].is_object()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 mcpServers." + server_name +
                                        ".env 字段必须是一个 JSON object(字符串到字符串)");
            }
            for (auto env_it = value["env"].begin(); env_it != value["env"].end(); ++env_it) {
                if (!env_it.value().is_string()) {
                    return std::unexpected("配置文件 " + file_path_for_error + " 里的 mcpServers." + server_name +
                                            ".env." + env_it.key() + " 的值必须是字符串");
                }
                server.env.emplace_back(env_it.key(), env_it.value().get<std::string>());
            }
        }

        out.emplace(server_name, std::move(server));
    }
    return out;
}

std::expected<SearchConfig, std::string> ParseSearchConfig(const nlohmann::json& search_json,
                                                             const std::string& file_path_for_error) {
    if (!search_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 search 字段必须是一个 JSON object");
    }
    if (!search_json.contains("provider") || !search_json["provider"].is_string()) {
        return std::unexpected("配置文件 " + file_path_for_error +
                                " 里的 search 段缺少必填字段 provider(字符串,tavily/brave/serper 三选一)");
    }
    const std::string provider = search_json["provider"].get<std::string>();
    if (provider != "tavily" && provider != "brave" && provider != "serper") {
        return std::unexpected("配置文件 " + file_path_for_error +
                                " 里的 search.provider 只认 tavily/brave/serper,写的是: " + provider);
    }
    if (!search_json.contains("api_key") || !search_json["api_key"].is_string()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 search 段缺少必填字段 api_key(字符串)");
    }
    const std::string api_key = search_json["api_key"].get<std::string>();
    if (api_key.empty()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 search.api_key 不能是空串");
    }

    SearchConfig config;
    config.provider = provider;
    config.api_key = api_key;
    return config;
}

std::expected<std::map<std::string, LspServerConfig>, std::string> ParseLspServersConfig(
    const nlohmann::json& lsp_json, const std::string& file_path_for_error) {
    if (!lsp_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp 字段必须是一个 JSON object");
    }

    std::map<std::string, LspServerConfig> out;
    for (auto it = lsp_json.begin(); it != lsp_json.end(); ++it) {
        const std::string& language = it.key();
        const nlohmann::json& value = it.value();
        if (!value.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp." + language +
                                    " 必须是一个 JSON object");
        }
        if (!value.contains("command") || !value["command"].is_string() ||
            value["command"].get<std::string>().empty()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp." + language +
                                    " 缺少必填字段 command(非空字符串)");
        }

        LspServerConfig server;
        server.command = value["command"].get<std::string>();

        if (value.contains("args")) {
            if (!value["args"].is_array()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp." + language +
                                        ".args 字段必须是数组");
            }
            for (const auto& item : value["args"]) {
                if (!item.is_string()) {
                    return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp." + language +
                                            ".args 数组元素必须是字符串");
                }
                server.args.push_back(item.get<std::string>());
            }
        }

        if (!value.contains("extensions") || !value["extensions"].is_array() || value["extensions"].empty()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp." + language +
                                    " 缺少必填字段 extensions(非空字符串数组,比如 [\".cpp\", \".hpp\"])");
        }
        for (const auto& item : value["extensions"]) {
            if (!item.is_string() || item.get<std::string>().empty()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp." + language +
                                        ".extensions 数组元素必须是非空字符串");
            }
            server.extensions.push_back(item.get<std::string>());
        }

        if (value.contains("idle_minutes")) {
            const auto& field = value["idle_minutes"];
            if ((!field.is_number_integer() && !field.is_number_unsigned()) || field.get<long long>() <= 0) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 lsp." + language +
                                        ".idle_minutes 字段必须是正整数");
            }
            server.idle_minutes = static_cast<int>(field.get<long long>());
        }

        out.emplace(language, std::move(server));
    }
    return out;
}

std::expected<nlohmann::json, std::string> ParseExtraBodyConfig(const nlohmann::json& extra_body_json,
                                                                  const std::string& file_path_for_error) {
    if (!extra_body_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 extra_body 字段必须是一个 JSON object");
    }
    return extra_body_json;
}

std::expected<std::map<std::string, std::string>, std::string> ParseExtraHeadersConfig(
    const nlohmann::json& extra_headers_json, const std::string& file_path_for_error) {
    if (!extra_headers_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 extra_headers 字段必须是一个 JSON object");
    }
    std::map<std::string, std::string> out;
    for (auto it = extra_headers_json.begin(); it != extra_headers_json.end(); ++it) {
        if (!it.value().is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 extra_headers." + it.key() +
                                    " 的值必须是字符串");
        }
        out.emplace(it.key(), it.value().get<std::string>());
    }
    return out;
}

std::expected<StatusPanelConfig, std::string> ParseStatusPanelConfig(
    const nlohmann::json& panel_json, const std::string& file_path_for_error) {
    if (!panel_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error +
                               " 里的 status_panel 字段必须是一个 JSON object");
    }

    StatusPanelConfig out;
    if (panel_json.contains("items")) {
        const auto& items = panel_json["items"];
        if (!items.is_array()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 status_panel.items 字段必须是字符串数组");
        }
        out.items.clear();
        static constexpr std::string_view kAllowed[] = {
            "permission_mode", "model", "cwd", "git_branch",
            "context", "tokens", "provider", "effort"};
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (!items[i].is_string()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 status_panel.items[" + std::to_string(i) +
                                       "] 必须是字符串");
            }
            const std::string item = items[i].get<std::string>();
            const bool known = std::find(std::begin(kAllowed), std::end(kAllowed), item) != std::end(kAllowed);
            if (!known) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 status_panel.items 不认识字段: " + item);
            }
            if (std::find(out.items.begin(), out.items.end(), item) != out.items.end()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 status_panel.items 字段重复: " + item);
            }
            out.items.push_back(item);
        }
    }
    if (panel_json.contains("separator")) {
        if (!panel_json["separator"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 status_panel.separator 字段必须是字符串");
        }
        out.separator = panel_json["separator"].get<std::string>();
        const bool has_control = std::any_of(out.separator.begin(), out.separator.end(), [](unsigned char ch) {
            return ch < 0x20U || ch == 0x7fU;
        });
        if (has_control) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 status_panel.separator 不能带控制字符");
        }
    }
    return out;
}

// hooks schema 2:解析一只 handler("type":"command" + command/args/exec
// form 变体)。字段用错在这里就报错,不静默猜。
std::expected<HookHandlerConfig, std::string> ParseHookHandlerConfig(const nlohmann::json& item,
                                                                     const std::string& where,
                                                                     const std::string& file_path_for_error) {
    if (!item.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where + " 必须是一个 JSON object");
    }
    HookHandlerConfig handler;
    if (item.contains("type")) {
        if (!item["type"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where + ".type 必须是字符串");
        }
        handler.type = item["type"].get<std::string>();
    }
    if (handler.type != "command") {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where + ".type 只支持 \"command\"");
    }
    if (!item.contains("command") || !item["command"].is_string() || item["command"].get<std::string>().empty()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                               " 缺少必填字段 command(非空字符串)");
    }
    handler.command = item["command"].get<std::string>();

    const auto parse_args = [&](const char* field, std::vector<std::string>& out) -> bool {
        if (!item.contains(field)) {
            return true;
        }
        if (!item[field].is_array()) {
            return false;
        }
        for (const auto& arg : item[field]) {
            if (!arg.is_string()) {
                return false;
            }
            out.push_back(arg.get<std::string>());
        }
        return true;
    };
    if (!parse_args("args", handler.args)) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where + ".args 必须是字符串数组");
    }
    if (item.contains("command_windows")) {
        if (!item["command_windows"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                   ".command_windows 必须是字符串");
        }
        handler.command_windows = item["command_windows"].get<std::string>();
    }
    if (!parse_args("args_windows", handler.args_windows)) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                               ".args_windows 必须是字符串数组");
    }
    if (item.contains("timeout")) {
        // 配置里写秒(与 Claude Code/Codex 的写法一致),1..600,这里换算成
        // 毫秒存。越界/类型不对报错——timeout 是安全参数,写错了糊弄过去
        // 比拦下来更危险。
        if (!item["timeout"].is_number_integer() || item["timeout"].get<long long>() < 1 ||
            item["timeout"].get<long long>() > 600) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                   ".timeout 必须是 1..600 的整数(秒)");
        }
        handler.timeout_ms = static_cast<int>(item["timeout"].get<long long>() * 1000);
    }
    if (item.contains("async")) {
        if (!item["async"].is_boolean()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where + ".async 必须是 boolean");
        }
        handler.async = item["async"].get<bool>();
    }
    if (item.contains("statusMessage")) {
        if (!item["statusMessage"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                   ".statusMessage 必须是字符串");
        }
        handler.status_message = item["statusMessage"].get<std::string>();
    }
    if (item.contains("failure_policy")) {
        if (!item["failure_policy"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                   ".failure_policy 必须是字符串(warn 或 deny)");
        }
        const std::string policy = item["failure_policy"].get<std::string>();
        if (policy != "warn" && policy != "deny") {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                   ".failure_policy 只支持 warn 或 deny");
        }
        handler.failure_policy = policy;
    }
    return handler;
}

// hooks schema 2:解析一个事件键下的匹配组数组([{matcher, regex, hooks[]}]).
std::expected<std::vector<HookMatcherGroupConfig>, std::string> ParseHookMatcherGroups(
    const nlohmann::json& arr, hooks::HookEvent event, const std::string& file_path_for_error) {
    if (!arr.is_array()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks." + std::string(ToString(event)) +
                               " 字段必须是数组");
    }
    std::vector<HookMatcherGroupConfig> groups;
    groups.reserve(arr.size());
    for (std::size_t i = 0; i < arr.size(); ++i) {
        const auto& item = arr[i];
        const std::string where = "hooks." + std::string(ToString(event)) + "[" + std::to_string(i) + "]";
        if (!item.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where + " 必须是一个 JSON object");
        }
        HookMatcherGroupConfig group;
        if (item.contains("matcher")) {
            if (!item["matcher"].is_string()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                       ".matcher 必须是字符串");
            }
            group.matcher = item["matcher"].get<std::string>();
        }
        if (item.contains("regex")) {
            if (!item["regex"].is_boolean()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where + ".regex 必须是 boolean");
            }
            group.regex = item["regex"].get<bool>();
        }
        // 没有匹配字段的事件(UserPromptSubmit/Stop/Subagent*)写具体 matcher
        // = 配置错误,当场报,不静默吞。
        if (!EventHasMatcherField(event) && !group.matcher.empty() && group.matcher != "*") {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                   ".matcher 无从匹配:" + std::string(ToString(event)) +
                                   " 事件没有可匹配字段,matcher 只能省略或 \"*\"");
        }
        if (!item.contains("hooks") || !item["hooks"].is_array() || item["hooks"].empty()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 " + where +
                                   ".hooks 必须是非空数组");
        }
        group.hooks.reserve(item["hooks"].size());
        for (std::size_t h = 0; h < item["hooks"].size(); ++h) {
            auto parsed =
                ParseHookHandlerConfig(item["hooks"][h], where + ".hooks[" + std::to_string(h) + "]", file_path_for_error);
            if (!parsed.has_value()) {
                return std::unexpected(parsed.error());
            }
            group.hooks.push_back(std::move(*parsed));
        }
        group.source_path = file_path_for_error;
        groups.push_back(std::move(group));
    }
    return groups;
}

std::expected<HooksConfig, std::string> ParseHooksConfig(const nlohmann::json& hooks_json,
                                                           const std::string& file_path_for_error) {
    if (!hooks_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks 字段必须是一个 JSON object");
    }

    HooksConfig config;
    // schema_version 可选;写了 2(或缺省)都行——旧四类键与 v2 事件键可以
    // 同文件共存(旧四类走 legacy adapter)。写了别的版本号报错,不猜。
    if (hooks_json.contains("schema_version")) {
        if (!hooks_json["schema_version"].is_number_integer()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 hooks.schema_version 必须是整数(当前支持 2)");
        }
        const long long version = hooks_json["schema_version"].get<long long>();
        if (version != 2) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks.schema_version=" +
                                   std::to_string(version) + " 不认识(当前支持 2)");
        }
    }
    if (hooks_json.contains("pre_tool")) {
        auto parsed = ParseHookEntryArray(hooks_json["pre_tool"], "pre_tool", true, file_path_for_error);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        config.pre_tool = std::move(*parsed);
    }
    if (hooks_json.contains("post_tool")) {
        auto parsed = ParseHookEntryArray(hooks_json["post_tool"], "post_tool", true, file_path_for_error);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        config.post_tool = std::move(*parsed);
    }
    if (hooks_json.contains("session_start")) {
        auto parsed = ParseHookEntryArray(hooks_json["session_start"], "session_start", false, file_path_for_error);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        config.session_start = std::move(*parsed);
    }
    if (hooks_json.contains("session_end")) {
        auto parsed = ParseHookEntryArray(hooks_json["session_end"], "session_end", false, file_path_for_error);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        config.session_end = std::move(*parsed);
    }
    // v2 事件键(PascalCase)。不认得的键报错——事件名拼错、或照抄了
    // Claude Code 三十来类里我们没实现的事件,都当场拦下,不假装支持。
    for (auto it = hooks_json.begin(); it != hooks_json.end(); ++it) {
        const std::string& key = it.key();
        if (key == "schema_version" || key == "pre_tool" || key == "post_tool" || key == "session_start" ||
            key == "session_end") {
            continue;
        }
        hooks::HookEvent event{};
        if (!hooks::ParseHookEvent(key, event)) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 hooks." + key +
                                   " 不是认识的事件名(schema 2 用 PascalCase,如 PreToolUse;旧格式 pre_tool "
                                   "等四类仍受支持)");
        }
        auto parsed = ParseHookMatcherGroups(it.value(), event, file_path_for_error);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        config.events[event] = std::move(*parsed);
    }
    return config;
}

std::expected<std::vector<ProviderConfig>, std::string> ParseProvidersConfig(
    const nlohmann::json& providers_json, const std::string& file_path_for_error) {
    if (!providers_json.is_array()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 providers 字段必须是数组");
    }

    std::vector<ProviderConfig> providers;
    for (std::size_t i = 0; i < providers_json.size(); ++i) {
        const nlohmann::json& item = providers_json[i];
        const std::string prefix = "配置文件 " + file_path_for_error + " 里的 providers[" +
                                   std::to_string(i) + "]";
        if (!item.is_object()) {
            return std::unexpected(prefix + " 必须是 JSON object");
        }

        const auto require_string = [&](const char* field) -> std::expected<std::string, std::string> {
            if (!item.contains(field) || !item[field].is_string() || item[field].get<std::string>().empty()) {
                return std::unexpected(prefix + " 里的 " + field + " 字段必须是非空字符串");
            }
            return item[field].get<std::string>();
        };

        ProviderConfig provider;
        const auto name = require_string("name");
        if (!name.has_value()) {
            return std::unexpected(name.error());
        }
        provider.name = *name;
        const auto base_url = require_string("base_url");
        if (!base_url.has_value()) {
            return std::unexpected(base_url.error());
        }
        provider.base_url = *base_url;
        const auto wire = require_string("wire");
        if (!wire.has_value()) {
            return std::unexpected(wire.error());
        }
        const auto parsed_wire = ParseProviderWire(*wire);
        if (!parsed_wire.has_value()) {
            return std::unexpected(prefix + " 里的 wire 字段" + ": " + parsed_wire.error());
        }
        provider.wire = *parsed_wire;

        if (item.contains("auth")) {
            if (!item["auth"].is_string()) {
                return std::unexpected(prefix + " 里的 auth 字段必须是字符串");
            }
            const auto parsed_auth = ParseProviderAuthMode(item["auth"].get<std::string>());
            if (!parsed_auth.has_value()) {
                return std::unexpected(prefix + " 里的 " + parsed_auth.error());
            }
            provider.auth = *parsed_auth;
        }
        if (item.contains("key_env")) {
            if (!item["key_env"].is_string()) {
                return std::unexpected(prefix + " 里的 key_env 字段必须是字符串");
            }
            // 空串只在 auth=none 下合法(none 模式压根不用变量名);其余模式
            // 照旧报非空错误。
            if (item["key_env"].get<std::string>().empty() && provider.auth != ProviderAuthMode::None) {
                return std::unexpected(prefix + " 里的 key_env 字段必须是非空字符串");
            }
            provider.key_env = item["key_env"].get<std::string>();
        }
        if (item.contains("api_key")) {
            if (!item["api_key"].is_string()) {
                return std::unexpected(prefix + " 里的 api_key 字段必须是字符串");
            }
            provider.api_key = item["api_key"].get<std::string>();
        }
        // 旧配置没写 auth 时按旧语义迁移(向导重排单):api_key 非空算
        // inline,否则算 env。绝不因为环境变量一时取不到值迁成 none——
        // 缺 key 与无鉴权是两码事,后者必须由用户明确选择。
        if (!item.contains("auth")) {
            provider.auth = provider.api_key.empty() ? ProviderAuthMode::Env : ProviderAuthMode::Inline;
        }
        if (item.contains("model")) {
            if (!item["model"].is_string()) {
                return std::unexpected(prefix + " 里的 model 字段必须是字符串");
            }
            provider.model = item["model"].get<std::string>();
        }
        if (item.contains("model_reasoning_effort")) {
            if (!item["model_reasoning_effort"].is_string()) {
                return std::unexpected(prefix + " 里的 model_reasoning_effort 字段必须是字符串");
            }
            provider.model_reasoning_effort = item["model_reasoning_effort"].get<std::string>();
        }
        if (item.contains("context_window")) {
            std::string raw_window;
            if (item["context_window"].is_string()) {
                raw_window = item["context_window"].get<std::string>();
            } else if (item["context_window"].is_number_integer() || item["context_window"].is_number_unsigned()) {
                raw_window = std::to_string(item["context_window"].get<long long>());
            } else {
                return std::unexpected(prefix + " 里的 context_window 字段必须是字符串或数字");
            }
            const auto parsed_window = ParseContextWindowTokens(raw_window);
            if (!parsed_window.has_value()) {
                return std::unexpected(prefix + " 里的 context_window 字段: " + parsed_window.error());
            }
            provider.context_window_tokens = *parsed_window;
        }
        if (item.contains("native_web_search")) {
            if (!item["native_web_search"].is_boolean()) {
                return std::unexpected(prefix + " 里的 native_web_search 字段必须是布尔值");
            }
            provider.native_web_search = item["native_web_search"].get<bool>();
        }
        if (item.contains("prompt_caching")) {
            if (!item["prompt_caching"].is_boolean()) {
                return std::unexpected(prefix + " 里的 prompt_caching 字段必须是布尔值");
            }
            provider.prompt_caching = item["prompt_caching"].get<bool>();
        }
        if (item.contains("stream_usage")) {
            if (!item["stream_usage"].is_boolean()) {
                return std::unexpected(prefix + " 里的 stream_usage 字段必须是布尔值");
            }
            provider.stream_usage = item["stream_usage"].get<bool>();
            // 写了键就是声明过——值 false 是"确认不支持",跟"压根没写"是两码事。
            provider.stream_usage_declared = true;
        }
        // Effort/缓存诊断声明(本地兼容端诊断单):四个字段全可选,写了才生效。
        if (item.contains("supported_think_levels")) {
            if (!item["supported_think_levels"].is_array()) {
                return std::unexpected(prefix + " 里的 supported_think_levels 字段必须是字符串数组");
            }
            for (const auto& level : item["supported_think_levels"]) {
                if (!level.is_string() || level.get<std::string>().empty()) {
                    return std::unexpected(prefix +
                                           " 里的 supported_think_levels 元素必须是非空字符串");
                }
                provider.supported_think_levels.push_back(level.get<std::string>());
            }
        }
        if (item.contains("think_param")) {
            if (!item["think_param"].is_string() || item["think_param"].get<std::string>().empty()) {
                return std::unexpected(prefix + " 里的 think_param 字段必须是非空字符串");
            }
            provider.think_param = item["think_param"].get<std::string>();
        }
        // 输出上限声明:字符串(k/m 写法)或正整数都认,与 context_window
        // 同一套换算;坏值报错(这不是救命阀,是能力声明,写错就该让人看见)。
        if (item.contains("max_output_tokens")) {
            std::string raw_output;
            if (item["max_output_tokens"].is_string()) {
                raw_output = item["max_output_tokens"].get<std::string>();
            } else if (item["max_output_tokens"].is_number_integer() ||
                       item["max_output_tokens"].is_number_unsigned()) {
                raw_output = std::to_string(item["max_output_tokens"].get<long long>());
            } else {
                return std::unexpected(prefix + " 里的 max_output_tokens 字段必须是正整数或 k/m 字符串");
            }
            const auto parsed_output = ParseContextWindowTokens(raw_output);
            if (!parsed_output.has_value()) {
                return std::unexpected(prefix + " 里的 max_output_tokens 字段: " + parsed_output.error());
            }
            provider.max_output_tokens = *parsed_output;
        }
        if (item.contains("think_passthrough")) {
            if (!item["think_passthrough"].is_boolean()) {
                return std::unexpected(prefix + " 里的 think_passthrough 字段必须是布尔值");
            }
            provider.think_passthrough = item["think_passthrough"].get<bool>();
        }
        if (item.contains("metrics_url")) {
            if (!item["metrics_url"].is_string()) {
                return std::unexpected(prefix + " 里的 metrics_url 字段必须是字符串");
            }
            provider.metrics_url = item["metrics_url"].get<std::string>();
        }
        if (item.contains("reasoning_replay")) {
            if (!item["reasoning_replay"].is_string()) {
                return std::unexpected(prefix + " 里的 reasoning_replay 字段必须是字符串");
            }
            const std::string replay = item["reasoning_replay"].get<std::string>();
            if (replay != "never" && replay != "tool_episode") {
                return std::unexpected(prefix + " 里的 reasoning_replay 只认 never/tool_episode: " + replay);
            }
            provider.reasoning_replay = replay;
        }
        // 思考字段名声明(vLLM/Qwen 单):两枚全可选,必须非空字符串——
        // 空串与"没写"没法区分,写空等于没写,不如报错让人改对。
        for (const char* field : {"reasoning_delta_field", "reasoning_replay_field"}) {
            if (item.contains(field)) {
                if (!item[field].is_string() || item[field].get<std::string>().empty()) {
                    return std::unexpected(prefix + " 里的 " + field + " 字段必须是非空字符串");
                }
                if (std::string(field) == "reasoning_delta_field") {
                    provider.reasoning_delta_field = item[field].get<std::string>();
                } else {
                    provider.reasoning_replay_field = item[field].get<std::string>();
                }
            }
        }
        if (item.contains("extra_body")) {
            // 不直接复用 ParseExtraBodyConfig——那个函数的报错信息自己拼了
            // 一遍"配置文件 xxx 里的",这里的 prefix 已经是
            // "配置文件 xxx 里的 providers[i]",直接套上去会把路径重复念
            // 两遍,不如就地判一下。
            if (!item["extra_body"].is_object()) {
                return std::unexpected(prefix + " 里的 extra_body 字段必须是一个 JSON object");
            }
            provider.extra_body = item["extra_body"];
        }
        if (item.contains("extra_headers")) {
            if (!item["extra_headers"].is_object()) {
                return std::unexpected(prefix + " 里的 extra_headers 字段必须是一个 JSON object");
            }
            for (auto it = item["extra_headers"].begin(); it != item["extra_headers"].end(); ++it) {
                if (!it.value().is_string()) {
                    return std::unexpected(prefix + " 里的 extra_headers." + it.key() + " 的值必须是字符串");
                }
                provider.extra_headers.emplace(it.key(), it.value().get<std::string>());
            }
        }
        if (item.contains("user_agent")) {
            if (!item["user_agent"].is_string()) {
                return std::unexpected(prefix + " 里的 user_agent 字段必须是字符串");
            }
            provider.user_agent = item["user_agent"].get<std::string>();
            if (const auto ua_valid = ValidateUserAgentValue(provider.user_agent); !ua_valid.has_value()) {
                return std::unexpected(prefix + ": " + ua_valid.error());
            }
        }

        const auto valid = ValidateProviderConfig(provider);
        if (!valid.has_value()) {
            return std::unexpected(prefix + ": " + valid.error());
        }
        if (FindProvider(providers, provider.name) != nullptr) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 providers 名字重复: " + provider.name);
        }
        providers.push_back(std::move(provider));
    }
    return providers;
}

namespace {

// model_roles 段里一格的解析。prefix 用于报错("配置文件 xxx 里的
// model_roles.cheap")。model 空/缺失/null = 该格未配置,返回默认构造。
std::expected<ModelRoleRouteConfig, std::string> ParseModelRoleEntry(const nlohmann::json& entry,
                                                                     const std::string& prefix) {
    ModelRoleRouteConfig role;
    if (!entry.is_object()) {
        return std::unexpected(prefix + " 必须是一个 JSON object");
    }
    const auto read_string = [&entry, &prefix](const char* key, std::string& out) -> std::optional<std::string> {
        if (!entry.contains(key) || entry[key].is_null()) {
            return std::nullopt;
        }
        if (!entry[key].is_string()) {
            return prefix + " 里的 " + key + " 字段必须是字符串";
        }
        std::string value = entry[key].get<std::string>();
        if (!value.empty()) {
            out = std::move(value);
        }
        return std::nullopt;
    };
    if (const auto error = read_string("provider", role.provider)) {
        return std::unexpected(*error);
    }
    if (const auto error = read_string("model", role.model)) {
        return std::unexpected(*error);
    }
    if (const auto error = read_string("effort", role.effort)) {
        return std::unexpected(*error);
    }
    // 窗口与输出上限:字符串("512k"/"8k"/裸数字)或正整数都认,折算成
    // token 数;换算不动的值报错指明哪格哪个字段。
    const auto read_tokens = [&entry, &prefix](const char* key,
                                               std::optional<std::size_t>& out) -> std::optional<std::string> {
        if (!entry.contains(key) || entry[key].is_null()) {
            return std::nullopt;
        }
        const auto& field = entry[key];
        if (field.is_string()) {
            const auto parsed = ParseContextWindowTokens(field.get<std::string>());
            if (!parsed.has_value()) {
                return prefix + " 里的 " + key + " 换算不动: " + parsed.error();
            }
            out = *parsed;
            return std::nullopt;
        }
        if (field.is_number_integer() || field.is_number_unsigned()) {
            const long long value = field.get<long long>();
            if (value <= 0) {
                return prefix + " 里的 " + key + " 必须是正数";
            }
            out = static_cast<std::size_t>(value);
            return std::nullopt;
        }
        return prefix + " 里的 " + key + " 必须是字符串或正整数";
    };
    if (const auto error = read_tokens("context_window", role.context_window)) {
        return std::unexpected(*error);
    }
    if (const auto error = read_tokens("max_output_tokens", role.max_output_tokens)) {
        return std::unexpected(*error);
    }
    return role;
}

}  // namespace

std::expected<ModelRolesConfig, std::string> ParseModelRolesConfig(const nlohmann::json& model_roles_json,
                                                                   const std::string& file_path_for_error) {
    if (!model_roles_json.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 里的 model_roles 字段必须是一个 JSON object");
    }
    ModelRolesConfig roles;
    for (auto it = model_roles_json.begin(); it != model_roles_json.end(); ++it) {
        const std::string& key = it.key();
        const std::string prefix = "配置文件 " + file_path_for_error + " 里的 model_roles." + key;
        ModelRoleRouteConfig parsed;
        if (it.value().is_null()) {
            parsed = ModelRoleRouteConfig{};
        } else {
            const auto entry = ParseModelRoleEntry(it.value(), prefix);
            if (!entry.has_value()) {
                return std::unexpected(entry.error());
            }
            parsed = *entry;
        }
        if (key == "normal") {
            roles.normal = std::move(parsed);
        } else if (key == "cheap") {
            roles.cheap = std::move(parsed);
        } else if (key == "lao") {
            roles.lao = std::move(parsed);
        } else {
            return std::unexpected(prefix + " 不是认得的角色(只认 normal/cheap/lao)");
        }
    }
    return roles;
}

std::expected<FileConfig, std::string> ParseFileConfigJson(const std::string& json_text,
                                                             const std::string& file_path_for_error) {
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(json_text);
    } catch (const nlohmann::json::parse_error& e) {
        return std::unexpected("配置文件 " + file_path_for_error + " 不是合法 JSON: " + e.what());
    }

    if (!parsed.is_object()) {
        return std::unexpected("配置文件 " + file_path_for_error + " 顶层必须是一个 JSON object(花括号包起来的那种)");
    }

    FileConfig config;
    config.source_path = file_path_for_error;

    if (parsed.contains("wire")) {
        if (!parsed["wire"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 wire 字段必须是字符串");
        }
        config.wire = parsed["wire"].get<std::string>();
    }
    if (parsed.contains("base_url")) {
        if (!parsed["base_url"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 base_url 字段必须是字符串");
        }
        config.base_url = parsed["base_url"].get<std::string>();
    }
    if (parsed.contains("api_key")) {
        if (!parsed["api_key"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 api_key 字段必须是字符串");
        }
        config.api_key = parsed["api_key"].get<std::string>();
    }
    if (parsed.contains("model")) {
        if (!parsed["model"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 model 字段必须是字符串");
        }
        config.model = parsed["model"].get<std::string>();
    }
    if (parsed.contains("active_provider")) {
        if (!parsed["active_provider"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 active_provider 字段必须是字符串");
        }
        config.active_provider = parsed["active_provider"].get<std::string>();
    }
    if (parsed.contains("theme")) {
        if (!parsed["theme"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 theme 字段必须是字符串");
        }
        config.theme = parsed["theme"].get<std::string>();
    }
    if (parsed.contains("language")) {
        if (!parsed["language"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 language 字段必须是字符串");
        }
        config.language = parsed["language"].get<std::string>();
    }
    if (parsed.contains("system_prompt_file")) {
        if (!parsed["system_prompt_file"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 system_prompt_file 字段必须是字符串");
        }
        config.system_prompt_file = parsed["system_prompt_file"].get<std::string>();
    }
    if (parsed.contains("context_window")) {
        const auto& field = parsed["context_window"];
        if (field.is_string()) {
            config.context_window = field.get<std::string>();
        } else if (field.is_number_integer() || field.is_number_unsigned()) {
            config.context_window = std::to_string(field.get<long long>());
        } else {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 context_window 字段必须是字符串或数字");
        }
    }
    if (parsed.contains("compact_model")) {
        if (!parsed["compact_model"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 compact_model 字段必须是字符串");
        }
        config.compact_model = parsed["compact_model"].get<std::string>();
    }
    if (parsed.contains("compact_partition_count")) {
        // 类型在门口报(待遇同 context_window 的类型检查);取值域 2..8 在
        // MergeConfig 里带来源报——越界不静默夹值(§八)。
        const auto& field = parsed["compact_partition_count"];
        if (!field.is_number_integer() && !field.is_number_unsigned()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 compact_partition_count 字段必须是 2..8 的整数");
        }
        config.compact_partition_count = field.get<int>();
    }
    // 三角色 shorthand:读入即归一——空串当未配置(留 nullopt),不让
    // "写了空字符串"与"压根没写"在合并层分成两种语义(规格:空=缺失/
    // 空串/null 三者归一)。
    const auto parse_role_shorthand =
        [&parsed, &file_path_for_error](const char* key, std::optional<std::string>& out)
        -> std::optional<std::string> {
        if (!parsed.contains(key)) {
            return std::nullopt;
        }
        const auto& field = parsed[key];
        if (field.is_null()) {
            return std::nullopt;  // 显式 null = 未配置,归一
        }
        if (!field.is_string()) {
            return "配置文件 " + file_path_for_error + " 里的 " + key + " 字段必须是字符串";
        }
        std::string value = field.get<std::string>();
        if (!value.empty()) {
            out = std::move(value);
        }
        return std::nullopt;
    };
    if (const auto error = parse_role_shorthand("normal_model", config.normal_model)) {
        return std::unexpected(*error);
    }
    if (const auto error = parse_role_shorthand("cheap_model", config.cheap_model)) {
        return std::unexpected(*error);
    }
    if (const auto error = parse_role_shorthand("lao_model", config.lao_model)) {
        return std::unexpected(*error);
    }
    if (parsed.contains("model_roles")) {
        const auto parsed_roles = ParseModelRolesConfig(parsed["model_roles"], file_path_for_error);
        if (!parsed_roles.has_value()) {
            return std::unexpected(parsed_roles.error());
        }
        config.model_roles = *parsed_roles;
    }
    if (parsed.contains("think")) {
        if (!parsed["think"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 think 字段必须是字符串");
        }
        config.think = parsed["think"].get<std::string>();
    }
    if (parsed.contains("soul")) {
        if (!parsed["soul"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 soul 字段必须是字符串");
        }
        config.soul = parsed["soul"].get<std::string>();
    }
    if (parsed.contains("max_context_chars")) {
        // 已死字段(字节轴裁剪拆除):类型照旧校验(防手滑写错埋雷),值只
        // 落进影子位——MergeConfig 拿它打弃用提示,不参与任何合并。
        const auto& field = parsed["max_context_chars"];
        if (!field.is_number_integer() && !field.is_number_unsigned()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 max_context_chars 字段必须是正整数");
        }
        const long long value = field.get<long long>();
        if (value <= 0) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 max_context_chars 字段必须是正整数");
        }
        config.max_context_chars = static_cast<std::size_t>(value);
    }
    // 主预算键双读(命名规范第二批):新名 max_steps_per_turn 优先,旧名
    // max_turns 兼容。两键同现的取舍与提示在 MergeConfig 统一判定,这里
    // 只管把各自的值读出来。跟其余预算字段(比如 max_context_chars)不一样:
    // 不报错,类型不对或者是负数都静默跳过(留 nullopt,MergeConfig 那一级
    // 就当没写,往下一级/默认值找)。0 是合法值——显式声明"无上限"(跟
    // 不写这个字段效果一样);只有负数才当手滑写错。这是条"救命阀"字段,
    // 配置文件写错不该把整个启动拦下来。
    if (parsed.contains("max_steps_per_turn")) {
        const auto& field = parsed["max_steps_per_turn"];
        if ((field.is_number_integer() || field.is_number_unsigned()) && field.get<long long>() >= 0) {
            config.max_steps_per_turn = static_cast<int>(field.get<long long>());
        }
    }
    if (parsed.contains("max_turns")) {
        const auto& field = parsed["max_turns"];
        if ((field.is_number_integer() || field.is_number_unsigned()) && field.get<long long>() >= 0) {
            config.max_turns = static_cast<int>(field.get<long long>());
        }
    }
    if (parsed.contains("tool_search_threshold")) {
        const auto& field = parsed["tool_search_threshold"];
        if (!field.is_number_integer() && !field.is_number_unsigned()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 tool_search_threshold 字段必须是非负整数(0 = 永不延迟)");
        }
        const long long value = field.get<long long>();
        if (value < 0) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 tool_search_threshold 字段必须是非负整数(0 = 永不延迟)");
        }
        config.tool_search_threshold = static_cast<int>(value);
    }
    // 动态工具 P4:延迟挂载的 token 预算门。非负整数,0 = 关掉这道门
    //(只看枚数,P4 之前的现状)——与 threshold 同一套报错口径。
    if (parsed.contains("tool_search_token_floor")) {
        const auto& field = parsed["tool_search_token_floor"];
        if (!field.is_number_integer() && !field.is_number_unsigned()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 tool_search_token_floor 字段必须是非负整数(0 = 只看枚数不设预算门)");
        }
        const long long floor_value = field.get<long long>();
        if (floor_value < 0) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 tool_search_token_floor 字段必须是非负整数(0 = 只看枚数不设预算门)");
        }
        config.tool_search_token_floor = static_cast<int>(floor_value);
    }
    // 动态工具 P1:延迟工具模式。认不得的值报错——这个字段没法静默落默认,
    // 下游不知道该走哪条路。P3 起 native_reference 放行:配置层只收字符串,
    // 生效与否由装配期 ResolveDeferredToolMode 过 wire+目录能力两道门
    //(单子红线 2:兼容端不得误开;门不开时大声回落,不悄悄换路)。P4 起
    // "auto" 放行(能力驱动档:native 门开走原生、门不开落宿主推荐档),
    // 解析同样归 ResolveDeferredToolMode。
    if (parsed.contains("deferred_tool_mode")) {
        const auto& field = parsed["deferred_tool_mode"];
        if (!field.is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 deferred_tool_mode 字段必须是字符串(auto|disabled|proxy_reference|"
                                   "native_reference|legacy_expand)");
        }
        const std::string text = field.get<std::string>();
        const bool allowed = text == "auto" || text == "disabled" || text == "proxy_reference" ||
                             text == "native_reference" || text == "legacy_expand";
        if (!text.empty() && !allowed) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 deferred_tool_mode 认不得: " + text +
                                   "(可用:auto|disabled|proxy_reference|native_reference|legacy_expand)");
        }
        config.deferred_tool_mode = text;
    }
    // 单发轨迹断档单:单发会话逐事件 training_policy 的默认档。认不得的值
    // 报错——四值闭集(include|metadata|exclude|review),静默落默认会让
    // "以为改了却没改"的账混进训练投影。
    if (parsed.contains("oneshot_training_policy")) {
        const auto& field = parsed["oneshot_training_policy"];
        if (!field.is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 oneshot_training_policy 字段必须是字符串"
                                   "(include|metadata|exclude|review)");
        }
        const std::string text = field.get<std::string>();
        const bool allowed =
            text == "include" || text == "metadata" || text == "exclude" || text == "review";
        if (!allowed) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 oneshot_training_policy 认不得: " + text +
                                   "(可用:include|metadata|exclude|review)");
        }
        config.oneshot_training_policy = text;
    }
    // PTC:调用档(json|programmatic|auto)。认不得的值报错——这个字段
    // 没法静默落默认,下游不知道走哪个后端。
    if (parsed.contains("tool_calling")) {
        const auto& field = parsed["tool_calling"];
        if (!field.is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 tool_calling 字段必须是字符串(json|programmatic|auto)");
        }
        const auto mode = ParseToolCallingMode(field.get<std::string>());
        if (!mode.has_value()) {
            return std::unexpected(mode.error());
        }
        config.tool_calling = field.get<std::string>();
    }
    // PTC 段:五道上限 + 解释器 + 入选白名单。字段类型不对报错(这些是
    // 安全上限,写错值该拦下来,不学"救命阀"字段的静默路)。
    if (parsed.contains("ptc")) {
        const auto& field = parsed["ptc"];
        if (!field.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 ptc 字段必须是 JSON object");
        }
        PtcFileConfig ptc;
        if (field.contains("python")) {
            if (!field["python"].is_string()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 ptc.python 必须是字符串");
            }
            ptc.python = field["python"].get<std::string>();
        }
        const auto parse_limit = [&](const char* name, long long minimum,
                                     std::optional<long long> target_storage) -> std::expected<void, std::string> {
            (void)target_storage;
            if (!field.contains(name)) return {};
            const auto& value = field[name];
            if ((!value.is_number_integer() && !value.is_number_unsigned()) || value.get<long long>() < minimum) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 ptc." + name + " 必须是 >= " +
                                       std::to_string(minimum) + " 的整数");
            }
            return {};
        };
        // 先逐个验型,再落值(验型失败整段报错,不留半截)。
        for (const auto& [name, minimum] : std::vector<std::pair<const char*, long long>>{
                 {"wall_clock_ms", 100}, {"cpu_ms", 100}, {"memory_bytes", 1024 * 1024},
                 {"output_bytes", 1024}, {"max_calls", 1},  {"max_concurrency", 1}}) {
            const auto checked = parse_limit(name, minimum, std::nullopt);
            if (!checked.has_value()) {
                return std::unexpected(checked.error());
            }
        }
        if (field.contains("wall_clock_ms")) ptc.wall_clock_ms = static_cast<int>(field["wall_clock_ms"].get<long long>());
        if (field.contains("cpu_ms")) ptc.cpu_ms = static_cast<int>(field["cpu_ms"].get<long long>());
        if (field.contains("memory_bytes")) ptc.memory_bytes = static_cast<std::size_t>(field["memory_bytes"].get<long long>());
        if (field.contains("output_bytes")) ptc.output_bytes = static_cast<std::size_t>(field["output_bytes"].get<long long>());
        if (field.contains("max_calls")) ptc.max_calls = static_cast<int>(field["max_calls"].get<long long>());
        if (field.contains("max_concurrency")) ptc.max_concurrency = static_cast<int>(field["max_concurrency"].get<long long>());
        if (field.contains("restricted_token")) {
            if (!field["restricted_token"].is_boolean()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 ptc.restricted_token 必须是布尔值");
            }
            ptc.restricted_token = field["restricted_token"].get<bool>();
        }
        if (field.contains("tools")) {
            if (!field["tools"].is_array()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 ptc.tools 必须是字符串数组");
            }
            std::vector<std::string> tools;
            for (const auto& entry : field["tools"]) {
                if (!entry.is_string()) {
                    return std::unexpected("配置文件 " + file_path_for_error + " 里的 ptc.tools 元素必须是字符串");
                }
                tools.push_back(entry.get<std::string>());
            }
            ptc.tools = std::move(tools);
        }
        config.ptc = std::move(ptc);
    }
    if (parsed.contains("memory")) {
        const auto& field = parsed["memory"];
        if (!field.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 memory 字段必须是 JSON object");
        }
        MemoryFileConfig memory;
        const auto parse_bool = [&](const char* name, std::optional<bool>& target)
            -> std::expected<void, std::string> {
            if (!field.contains(name)) return {};
            if (!field[name].is_boolean()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 memory." + name +
                                       " 必须是布尔值");
            }
            target = field[name].get<bool>();
            return {};
        };
        const auto parse_positive = [&](const char* name, std::optional<std::size_t>& target)
            -> std::expected<void, std::string> {
            if (!field.contains(name)) return {};
            if ((!field[name].is_number_integer() && !field[name].is_number_unsigned()) ||
                field[name].get<long long>() <= 0) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 memory." + name +
                                       " 必须是正整数");
            }
            target = static_cast<std::size_t>(field[name].get<long long>());
            return {};
        };
        if (auto result = parse_bool("enabled", memory.enabled); !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_bool("use", memory.use); !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_bool("generate", memory.generate); !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_bool("user_enabled", memory.user_enabled); !result.has_value())
            return std::unexpected(result.error());
        if (field.contains("learn")) {
            if (!field["learn"].is_string()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 memory.learn 必须是字符串(off|review|auto)");
            }
            const std::string learn = field["learn"].get<std::string>();
            if (learn != "off" && learn != "review" && learn != "auto") {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 memory.learn 只认 off、review 或 auto");
            }
            memory.learn = learn;
        }
        if (auto result = parse_positive("max_index_bytes", memory.max_index_bytes); !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_positive("max_retrieval_bytes", memory.max_retrieval_bytes); !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_positive("max_results", memory.max_results); !result.has_value())
            return std::unexpected(result.error());
        config.memory = std::move(memory);
    }
    // project_doc_fallback_filenames(AGENTS.md 作用域单 P2-2):顶层键,
    // 字符串数组。校验三条:元素非空、是纯文件名(不带路径分隔)、不得
    // 与两枚主名撞车(AGENTS.md / AGENTS.override.md 是主名,不是 fallback)。
    // 违者整份报错——这是显式点名要"多读文件"的口子,名字写歪了必须
    // 当场说清,不能静默吞掉。
    if (parsed.contains("project_doc_fallback_filenames")) {
        const auto& field = parsed["project_doc_fallback_filenames"];
        if (!field.is_array()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 project_doc_fallback_filenames 必须是字符串数组");
        }
        std::vector<std::string> names;
        for (const auto& entry : field) {
            if (!entry.is_string()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 project_doc_fallback_filenames 元素必须是字符串");
            }
            std::string name = entry.get<std::string>();
            if (name.empty()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 project_doc_fallback_filenames 元素不能是空字符串");
            }
            if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 project_doc_fallback_filenames 元素必须是纯文件名(不带路径分隔): " +
                                       name);
            }
            // 主名比对按小写(大小写不敏感的文件系统上 AGENTS.MD 也是主名);
            // 名单本身保留原始大小写——POSIX 上文件名大小写敏感,改了就对不上。
            std::string lowered = name;
            for (char& ch : lowered) {
                ch = static_cast<char>(::tolower(static_cast<unsigned char>(ch)));
            }
            if (lowered == "agents.md" || lowered == "agents.override.md") {
                return std::unexpected(
                    "配置文件 " + file_path_for_error +
                    " 里的 project_doc_fallback_filenames 不能列 AGENTS.md / AGENTS.override.md——它们是主名,"
                    "每层本来就先读,不进 fallback 名单");
            }
            names.push_back(std::move(name));
        }
        config.project_doc_fallback_filenames = std::move(names);
    }
    // 持久目标单:features.goals 布尔(段缺 goals 键按未配处理)。
    if (parsed.contains("features")) {
        const auto& field = parsed["features"];
        if (!field.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 features 字段必须是 JSON object");
        }
        if (field.contains("goals")) {
            if (!field["goals"].is_boolean()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 features.goals 必须是布尔值");
            }
            config.features_goals = field["goals"].get<bool>();
        }
        if (field.contains("loop")) {
            if (!field["loop"].is_boolean()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 features.loop 必须是布尔值");
            }
            config.features_loop = field["loop"].get<bool>();
        }
        if (field.contains("trajectory")) {
            // features.trajectory 已死(P0-6:Session 即 Trajectory,恒开,
            // 没有"关闭态"):任何值类型都吞下不拦门——旧档写 true/false/
            // "yes"/1/垃圾值照样加载,值 dump 成串只当弃用告警的由头。
            // 过一两个版本连吞带删(键、影子位与告警一并收走)。
            config.features_trajectory_raw = field["trajectory"].dump();
        }
        if (field.contains("telemetry")) {
            if (!field["telemetry"].is_boolean()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 features.telemetry 必须是布尔值");
            }
            config.features_telemetry = field["telemetry"].get<bool>();
        }
    }
    // goals 段:预算默认值(整段回退;duration 收原始字符串)。
    if (parsed.contains("goals")) {
        const auto& field = parsed["goals"];
        if (!field.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 goals 字段必须是 JSON object");
        }
        GoalsFileConfig goals;
        const auto parse_nonneg = [&](const char* name, std::optional<int>& target)
            -> std::expected<void, std::string> {
            if (!field.contains(name)) return {};
            if ((!field[name].is_number_integer() && !field[name].is_number_unsigned()) ||
                field[name].get<long long>() < 0) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 goals." + name +
                                       " 必须是非负整数");
            }
            target = static_cast<int>(field[name].get<long long>());
            return {};
        };
        if (field.contains("max_elapsed")) {
            if (!field["max_elapsed"].is_string() && !field["max_elapsed"].is_number_integer() &&
                !field["max_elapsed"].is_number_unsigned()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 goals.max_elapsed 必须是时长字符串(如 \"2h\")或秒数");
            }
            if (field["max_elapsed"].is_string()) {
                goals.max_elapsed = field["max_elapsed"].get<std::string>();
            } else {
                goals.max_elapsed = std::to_string(field["max_elapsed"].get<long long>());
            }
        }
        if (auto result = parse_nonneg("max_iterations", goals.max_iterations); !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_nonneg("max_no_progress_iterations", goals.max_no_progress_iterations);
            !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_nonneg("max_same_blocker_iterations", goals.max_same_blocker_iterations);
            !result.has_value())
            return std::unexpected(result.error());
        if (auto result = parse_nonneg("max_consecutive_provider_failures",
                                       goals.max_consecutive_provider_failures);
            !result.has_value())
            return std::unexpected(result.error());
        config.goals = std::move(goals);
    }
    // telemetry 段(端云协同可观测单 T2,§24.1):queue/spool/exporter 配置
    // 键。sampling/remote_policy 属 T3/T4,写了就报错——不静默忽略,也不装
    // 样子。形状校验只在这层(endpoint 分界/consent 的门在 telemetry 侧)。
    if (parsed.contains("telemetry")) {
        const auto& field = parsed["telemetry"];
        if (!field.is_object()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 telemetry 字段必须是 JSON object");
        }
        for (const char* future : {"sampling", "remote_policy", "system_metrics"}) {
            if (field.contains(future)) {
                return std::unexpected(std::string("配置文件 ") + file_path_for_error +
                                       " 里的 telemetry." + future +
                                       " 属后续批次(T3/T4),本批不认——写了请删掉,不静默忽略");
            }
        }
        TelemetryFileConfig telemetry;
        const auto parse_int64 = [&](const char* section, const char* name,
                                     std::optional<std::int64_t>& target)
            -> std::expected<void, std::string> {
            if (!field.contains(section) || !field[section].is_object() ||
                !field[section].contains(name)) {
                return {};
            }
            const auto& node = field[section][name];
            if ((!node.is_number_integer() && !node.is_number_unsigned()) ||
                node.get<long long>() <= 0) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 telemetry." +
                                       section + "." + name + " 必须是正整数");
            }
            target = static_cast<std::int64_t>(node.get<long long>());
            return {};
        };
        const auto parse_string = [&](const char* section, const char* name,
                                      std::optional<std::string>& target)
            -> std::expected<void, std::string> {
            if (!field.contains(section) || !field[section].is_object() ||
                !field[section].contains(name)) {
                return {};
            }
            if (!field[section][name].is_string()) {
                return std::unexpected("配置文件 " + file_path_for_error + " 里的 telemetry." +
                                       section + "." + name + " 必须是字符串");
            }
            target = field[section][name].get<std::string>();
            return {};
        };
        if (field.contains("data_class")) {
            if (!field["data_class"].is_string()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 telemetry.data_class 必须是字符串");
            }
            telemetry.data_class = field["data_class"].get<std::string>();
        }
        if (auto result = parse_string("exporter", "kind", telemetry.exporter_kind);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (auto result = parse_string("exporter", "endpoint", telemetry.exporter_endpoint);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (auto result = parse_string("exporter", "secret_ref", telemetry.exporter_secret_ref);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (auto result = parse_string("exporter", "compression", telemetry.exporter_compression);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (auto result = parse_int64("exporter", "timeout_ms", telemetry.exporter_timeout_ms);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (auto result = parse_int64("queue", "capacity_items", telemetry.queue_capacity_items);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (auto result = parse_int64("queue", "capacity_bytes", telemetry.queue_capacity_bytes);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (field.contains("spool") && field["spool"].is_object() &&
            field["spool"].contains("enabled")) {
            if (!field["spool"]["enabled"].is_boolean()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 telemetry.spool.enabled 必须是布尔值");
            }
            telemetry.spool_enabled = field["spool"]["enabled"].get<bool>();
        }
        if (auto result = parse_int64("spool", "max_bytes", telemetry.spool_max_bytes);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        if (auto result = parse_int64("spool", "max_age_hours", telemetry.spool_max_age_hours);
            !result.has_value()) {
            return std::unexpected(result.error());
        }
        // 值域校验(§24.1/§19.1):kind 只认 otlp-http-json;compression 首版
        // 只有 none(构建未启 zlib);data_class 认 telemetry 合同的四档名;
        // endpoint 形状(禁 userinfo/query,token 不进 URL)。
        if (telemetry.exporter_kind.has_value() && *telemetry.exporter_kind != "otlp-http-json") {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 telemetry.exporter.kind 只认 otlp-http-json");
        }
        if (telemetry.exporter_compression.has_value() &&
            *telemetry.exporter_compression != "none") {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 telemetry.exporter.compression 首版只认 none"
                                   "(gzip 依赖未启用,不装样子)");
        }
        if (telemetry.data_class.has_value() &&
            !lubancode::telemetry::DataClassFromName(*telemetry.data_class).has_value()) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                   " 里的 telemetry.data_class 只认 off|metadata|diagnostic|content");
        }
        if (telemetry.exporter_endpoint.has_value()) {
            if (const auto invalid =
                    lubancode::telemetry::ValidateEndpoint(*telemetry.exporter_endpoint);
                invalid.has_value()) {
                return std::unexpected("配置文件 " + file_path_for_error +
                                       " 里的 telemetry.exporter.endpoint 不合规: " + *invalid);
            }
        }
        config.telemetry = std::move(telemetry);
    }
    if (parsed.contains("connect_timeout_ms")) {
        const auto& field = parsed["connect_timeout_ms"];
        if ((!field.is_number_integer() && !field.is_number_unsigned()) || field.get<long long>() <= 0) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 connect_timeout_ms 字段必须是正整数(单位毫秒)");
        }
        config.connect_timeout_ms = static_cast<int>(field.get<long long>());
    }
    if (parsed.contains("stream_idle_timeout_secs")) {
        const auto& field = parsed["stream_idle_timeout_secs"];
        if ((!field.is_number_integer() && !field.is_number_unsigned()) || field.get<long long>() <= 0) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 stream_idle_timeout_secs 字段必须是正整数(单位秒)");
        }
        config.stream_idle_timeout_secs = static_cast<int>(field.get<long long>());
    }
    if (parsed.contains("request_timeout_secs")) {
        const auto& field = parsed["request_timeout_secs"];
        if ((!field.is_number_integer() && !field.is_number_unsigned()) || field.get<long long>() <= 0) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 request_timeout_secs 字段必须是正整数(单位秒)");
        }
        config.request_timeout_secs = static_cast<int>(field.get<long long>());
    }
    if (parsed.contains("request_hard_timeout_secs")) {
        // 流式请求的硬墙钟:0 是合法值(显式不设墙),所以这里收非负整数,
        // 只拦负数与非整数——与前三个"必须正整数"的超时字段在这一处不同。
        const auto& field = parsed["request_hard_timeout_secs"];
        if ((!field.is_number_integer() && !field.is_number_unsigned()) || field.get<long long>() < 0) {
            return std::unexpected("配置文件 " + file_path_for_error +
                                    " 里的 request_hard_timeout_secs 字段必须是非负整数(单位秒,0 = 不设硬墙钟)");
        }
        config.request_hard_timeout_secs = static_cast<int>(field.get<long long>());
    }
    if (parsed.contains("hooks")) {
        auto hooks_result = ParseHooksConfig(parsed["hooks"], file_path_for_error);
        if (!hooks_result.has_value()) {
            return std::unexpected(hooks_result.error());
        }
        config.hooks = std::move(*hooks_result);
    }
    if (parsed.contains("mcpServers")) {
        auto mcp_result = ParseMcpServersConfig(parsed["mcpServers"], file_path_for_error);
        if (!mcp_result.has_value()) {
            return std::unexpected(mcp_result.error());
        }
        config.mcp_servers = std::move(*mcp_result);
    }
    if (parsed.contains("search")) {
        auto search_result = ParseSearchConfig(parsed["search"], file_path_for_error);
        if (!search_result.has_value()) {
            return std::unexpected(search_result.error());
        }
        config.search = std::move(*search_result);
    }
    if (parsed.contains("channels")) {
        // 渠道段(多渠道消息接入单阶段 2):严格解析,错就明报——渠道是
        // 全局网络能力,配置写错不静默跳过。
        std::string channels_error;
        auto channels_result = channel::ParseChannelsUserConfig(parsed["channels"],
                                                                 file_path_for_error,
                                                                 &channels_error);
        if (!channels_result.has_value()) {
            return std::unexpected(channels_error);
        }
        config.channels = std::move(*channels_result);
    }
    if (parsed.contains("lsp")) {
        auto lsp_result = ParseLspServersConfig(parsed["lsp"], file_path_for_error);
        if (!lsp_result.has_value()) {
            return std::unexpected(lsp_result.error());
        }
        config.lsp_servers = std::move(*lsp_result);
    }
    if (parsed.contains("status_panel")) {
        auto panel_result = ParseStatusPanelConfig(parsed["status_panel"], file_path_for_error);
        if (!panel_result.has_value()) {
            return std::unexpected(panel_result.error());
        }
        config.status_panel = std::move(*panel_result);
    }
    // subagent 段双读(命名规范第二批):新名 {"subagent": {"max_steps_per_turn": N}}
    // 优先,旧名 {"subagent": {"max_turns": N}} 兼容;段不是 object、字段
    // 类型不对、负数、超上限(1000000),一律静默跳过(留 nullopt,运行时
    // 继承主预算)——待遇同主预算本身:救命阀字段,配置写错不拦人开工。
    if (parsed.contains("subagent") && parsed["subagent"].is_object()) {
        const auto& subagent = parsed["subagent"];
        if (subagent.contains("max_steps_per_turn") && subagent["max_steps_per_turn"].is_number_integer()) {
            const long long steps = subagent["max_steps_per_turn"].get<long long>();
            if (steps >= 0 && steps <= static_cast<long long>(1000000)) {
                config.subagent_max_steps_per_turn = static_cast<int>(steps);
            }
        }
        if (subagent.contains("max_turns") && subagent["max_turns"].is_number_integer()) {
            const long long turns = subagent["max_turns"].get<long long>();
            if (turns >= 0 && turns <= static_cast<long long>(1000000)) {
                config.subagent_max_turns = static_cast<int>(turns);
            }
        }
        // 任务总 turn 的宿主默认(turn 预算单 §4.2):非负整数才落,坏值静默
        // 跳过(救命阀待遇同上)。注意与上面弃用的 max_turns 是两码事——
        // 那个是 per-run step 的旧别名,这个是新键新义。
        if (subagent.contains("default_max_turns") && subagent["default_max_turns"].is_number_integer()) {
            const long long turns = subagent["default_max_turns"].get<long long>();
            if (turns >= 0 && turns <= static_cast<long long>(1000000)) {
                config.subagent_default_max_turns = static_cast<int>(turns);
            }
        }
        // 输出上限:正整数才落(0/负数/坏类型静默跳过);null 与缺失同义
        // (规格"兼容与配置":字段缺失或 null 就继承 agent 段,不落回魔数)。
        if (subagent.contains("max_output_tokens") && subagent["max_output_tokens"].is_number_integer()) {
            const long long tokens = subagent["max_output_tokens"].get<long long>();
            if (tokens > 0 && tokens <= static_cast<long long>(10000000)) {
                config.subagent_max_output_tokens = static_cast<int>(tokens);
            }
        }
        // 派工治理:深度与并发槽,正整数才落,坏值静默跳过(救命阀)。
        if (subagent.contains("max_depth") && subagent["max_depth"].is_number_integer()) {
            const long long depth = subagent["max_depth"].get<long long>();
            if (depth > 0 && depth <= 32) {
                config.subagent_max_depth = static_cast<int>(depth);
            }
        }
        if (subagent.contains("max_active") && subagent["max_active"].is_number_integer()) {
            const long long active = subagent["max_active"].get<long long>();
            if (active > 0 && active <= 256) {
                config.subagent_max_active = static_cast<int>(active);
            }
        }
        // 防扇出与整树烧 token 的两道硬帽(P1-2):正整数,坏值静默跳过。
        // 上限口径与 max_active 同一挡(256/1024),够用又不给荒唐大数开口子。
        if (subagent.contains("max_children_per_task") &&
            subagent["max_children_per_task"].is_number_integer()) {
            const long long children = subagent["max_children_per_task"].get<long long>();
            if (children > 0 && children <= 256) {
                config.subagent_max_children_per_task = static_cast<int>(children);
            }
        }
        if (subagent.contains("max_tree_nodes") && subagent["max_tree_nodes"].is_number_integer()) {
            const long long nodes = subagent["max_tree_nodes"].get<long long>();
            if (nodes > 0 && nodes <= 1024) {
                config.subagent_max_tree_nodes = static_cast<int>(nodes);
            }
        }
        // 整轮墙钟兜底:非负整数(0 = 不限,其余坏值静默跳过)。
        if (subagent.contains("wall_clock_timeout_secs") &&
            subagent["wall_clock_timeout_secs"].is_number_integer()) {
            const long long secs = subagent["wall_clock_timeout_secs"].get<long long>();
            if (secs >= 0 && secs <= 86400) {
                config.subagent_wall_clock_timeout_secs = static_cast<int>(secs);
            }
        }
    }
    // agent 段(main 与子代理共用的运行预算,规格根因一):待遇同 subagent
    // 段——坏值静默跳过,不拦人开工。max_output_tokens 缺失/null = unset。
    if (parsed.contains("agent") && parsed["agent"].is_object()) {
        const auto& agent = parsed["agent"];
        if (agent.contains("max_output_tokens") && agent["max_output_tokens"].is_number_integer()) {
            const long long tokens = agent["max_output_tokens"].get<long long>();
            if (tokens > 0 && tokens <= static_cast<long long>(10000000)) {
                config.agent_max_output_tokens = static_cast<int>(tokens);
            }
        }
        if (agent.contains("length_continuations") && agent["length_continuations"].is_number_integer()) {
            const long long continuations = agent["length_continuations"].get<long long>();
            if (continuations >= 0 && continuations <= 100) {
                config.agent_length_continuations = static_cast<int>(continuations);
            }
        }
        // 工具批执行策略(只读并行单 P2):字符串只认 exclusive/parallel_read,
        // 认不得的值静默跳过(救命阀,待遇同 agent 段其余字段)。
        if (agent.contains("tool_execution") && agent["tool_execution"].is_string()) {
            const std::string strategy = agent["tool_execution"].get<std::string>();
            if (strategy == "exclusive" || strategy == "parallel_read") {
                config.agent_tool_execution = strategy;
            }
        }
        // 读段并发上限:正整数 1..16(1 = 调度器不接管),坏值静默跳过。
        if (agent.contains("parallel_read_concurrency") &&
            agent["parallel_read_concurrency"].is_number_integer()) {
            const long long concurrency = agent["parallel_read_concurrency"].get<long long>();
            if (concurrency >= 1 && concurrency <= kMaxParallelReadConcurrency) {
                config.agent_parallel_read_concurrency = static_cast<int>(concurrency);
            }
        }
        // 历史图片上下文保留策略:always / recent / current / adaptive。
        if (agent.contains("history_image_policy") && agent["history_image_policy"].is_string()) {
            std::string policy = agent["history_image_policy"].get<std::string>();
            for (char& ch : policy) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            if (policy == "always" || policy == "recent" || policy == "current" || policy == "adaptive") {
                config.agent_history_image_policy = policy;
            }
        }
        if (agent.contains("history_image_recent_turns") &&
            agent["history_image_recent_turns"].is_number_integer()) {
            const long long turns = agent["history_image_recent_turns"].get<long long>();
            if (turns >= 1 && turns <= kMaxHistoryImageRecentTurns) {
                config.agent_history_image_recent_turns = static_cast<int>(turns);
            }
        }
    }
    if (parsed.contains("extra_body")) {
        auto extra_body_result = ParseExtraBodyConfig(parsed["extra_body"], file_path_for_error);
        if (!extra_body_result.has_value()) {
            return std::unexpected(extra_body_result.error());
        }
        config.extra_body = std::move(*extra_body_result);
    }
    if (parsed.contains("extra_headers")) {
        auto extra_headers_result = ParseExtraHeadersConfig(parsed["extra_headers"], file_path_for_error);
        if (!extra_headers_result.has_value()) {
            return std::unexpected(extra_headers_result.error());
        }
        config.extra_headers = std::move(*extra_headers_result);
    }
    if (parsed.contains("user_agent")) {
        if (!parsed["user_agent"].is_string()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 user_agent 字段必须是字符串");
        }
        std::string ua = parsed["user_agent"].get<std::string>();
        if (const auto ua_valid = ValidateUserAgentValue(ua); !ua_valid.has_value()) {
            return std::unexpected("配置文件 " + file_path_for_error + " 里的 user_agent 字段不合法: " +
                                   ua_valid.error());
        }
        config.user_agent = std::move(ua);
    }
    if (parsed.contains("providers")) {
        auto providers_result = ParseProvidersConfig(parsed["providers"], file_path_for_error);
        if (!providers_result.has_value()) {
            return std::unexpected(providers_result.error());
        }
        config.providers = std::move(*providers_result);
    }

    return config;
}

ConfigMigrationOutcome MigrateConfigFileIfNeeded(const std::string& old_path_str, const std::string& new_path_str) {
    namespace fs = std::filesystem;
    // 两个入参都是 UTF-8 字符串(调用方 PathToUtf8 过的),构造 path 走
    // u8 通道,不按 ACP 误解。
    const fs::path old_path = platform::Utf8ToPath(old_path_str);
    const fs::path new_path = platform::Utf8ToPath(new_path_str);

    std::error_code ec;
    if (fs::exists(new_path, ec) && !ec) {
        return ConfigMigrationOutcome{new_path_str, std::nullopt};
    }

    ec.clear();
    if (!fs::exists(old_path, ec) || ec) {
        return ConfigMigrationOutcome{std::string(), std::nullopt};
    }

    ec.clear();
    fs::create_directories(new_path.parent_path(), ec);
    if (ec) {
        return ConfigMigrationOutcome{old_path_str, "配置迁移失败(建目录 " + platform::PathToUtf8(new_path.parent_path()) +
                                                          " 出错: " + ec.message() + "),继续使用旧配置 " + old_path_str};
    }

    ec.clear();
    fs::rename(old_path, new_path, ec);
    if (ec) {
        // rename 失败多半是跨盘符导致的(比如 old/new 不在同一个磁盘分区),
        // 退化成复制 + 删除旧文件。
        ec.clear();
        fs::copy_file(old_path, new_path, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            return ConfigMigrationOutcome{old_path_str,
                                           "配置迁移失败(" + ec.message() + "),继续使用旧配置 " + old_path_str};
        }
        std::error_code remove_ec;
        fs::remove(old_path, remove_ec);  // 尽力删除,删不掉不影响"已经迁移成功"这件事,不报错
    }

    return ConfigMigrationOutcome{new_path_str, "配置已迁移到 " + new_path_str};
}

namespace {

// 真正读盘 + 解析一个已知存在的配置文件路径。
std::expected<FileConfig, std::string> ReadAndParseConfigFile(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return std::unexpected("配置文件 " + platform::PathToUtf8(path) + " 存在,但打不开(检查一下权限)");
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return ParseFileConfigJson(buffer.str(), platform::PathToUtf8(path));
}

}  // namespace

namespace {

// 在一个 base 目录里找配置:先新位置,没有再旧位置(命中就迁移到新位置)。
// 都没有返回 std::optional<FileConfig>(std::nullopt)(不算错);解析失败
// 返回错误(带路径)。迁移通知(若有)写在 FileConfig::migration_notice 上。
std::expected<std::optional<FileConfig>, std::string> LoadConfigFromBaseDir(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    const fs::path new_path = NewConfigPathFor(base);
    std::error_code ec;
    if (fs::exists(new_path, ec) && !ec) {
        const auto parsed = ReadAndParseConfigFile(new_path);
        if (!parsed.has_value()) {
            return std::unexpected(parsed.error());
        }
        return std::optional<FileConfig>(*parsed);
    }

    ec.clear();
    const fs::path old_path = OldConfigPathFor(base);
    if (!fs::exists(old_path, ec) || ec) {
        return std::optional<FileConfig>(std::nullopt);
    }
    const ConfigMigrationOutcome outcome = MigrateConfigFileIfNeeded(platform::PathToUtf8(old_path), platform::PathToUtf8(new_path));
    const fs::path effective =
            outcome.effective_path.empty() ? old_path : platform::Utf8ToPath(outcome.effective_path);
    auto parsed = ReadAndParseConfigFile(effective);
    if (!parsed.has_value()) {
        return std::unexpected(parsed.error());
    }
    parsed->migration_notice = outcome.notice;
    return std::optional<FileConfig>(*parsed);
}

}  // namespace

std::expected<LoadedFileConfigs, std::string> LoadFileConfigs() {
    namespace fs = std::filesystem;
    LoadedFileConfigs out;

    // 应用根语义先识别,再发现文件(应用Worker接入单 §4.1:托管模式必须
    // 先识别,再发现文件)。启动门已在进程入口跑过 ResolveRuntimePaths
    // 拒了坏值;这里解析失败(理论不可达)按个人默认布局走,不拦启动。
    const RuntimeEnvSnapshot env = CaptureProcessEnv();
    const auto runtime_paths = ResolveRuntimePaths(env);
    const bool managed = runtime_paths.has_value() && runtime_paths->managed;
    const bool app_root = runtime_paths.has_value() && runtime_paths->app_root_active;

    const fs::path cwd = fs::current_path();

    // 项目级:<cwd>/.lubancode/...。托管模式整层裁掉——默认不读 cwd/祖先
    // 目录里的配置,只有部署档点名来源才参与(P2 起接档字段,当前一律
    // 不读,不静默降级成"照旧读 cwd")。
    if (!managed) {
        auto project = LoadConfigFromBaseDir(cwd);
        if (!project.has_value()) {
            return std::unexpected(project.error());
        }
        out.project = *project;
    }

    if (app_root) {
        // 全局层 = 参数根下的 config.json(无 .lubancode 一层、无旧位置
        // 迁移——参数根是新地界,旧 .lubancode.json 账与它无关)。
        const fs::path global_path = *runtime_paths->config_root / "config.json";
        std::error_code ec;
        if (fs::exists(global_path, ec) && !ec) {
            const auto parsed = ReadAndParseConfigFile(global_path);
            if (!parsed.has_value()) {
                return std::unexpected(parsed.error());
            }
            out.global = std::optional<FileConfig>(*parsed);
        }
    } else {
        // 全局:<主目录>/.lubancode/...,但 cwd 就是主目录时不重复读(否则
        // 同一份文件读两遍、来源标记打架)——那种情形只当项目级一份。
        const auto home = HomeDir();
        bool cwd_is_home = false;
        if (home.has_value()) {
            std::error_code ec;
            cwd_is_home = fs::equivalent(cwd, fs::path(*home), ec) && !ec;
        }
        if (home.has_value() && !cwd_is_home) {
            auto global = LoadConfigFromBaseDir(fs::path(*home));
            if (!global.has_value()) {
                return std::unexpected(global.error());
            }
            out.global = *global;
        }
    }

    // 迁移通知合并:项目级、全局各自可能有一行,拼一起(都没有就 nullopt)。
    std::vector<std::string> notices;
    if (out.project.has_value() && out.project->migration_notice.has_value()) {
        notices.push_back(*out.project->migration_notice);
    }
    if (out.global.has_value() && out.global->migration_notice.has_value()) {
        notices.push_back(*out.global->migration_notice);
    }
    if (!notices.empty()) {
        std::string joined;
        for (std::size_t i = 0; i < notices.size(); ++i) {
            if (i != 0) {
                joined += "\n";
            }
            joined += notices[i];
        }
        out.migration_notice = joined;
    }
    return out;
}

namespace {

// 配置文件那一级的取值(项目级优先,回退全局)。value 指向命中的值(没命中
// 是 nullptr),source 记是项目级还是全局,path 指向命中那份文件的 source_path
// (拼 wire/context_window 报错时用)。
struct FileStrPick {
    const std::string* value = nullptr;
    Source source = Source::Default;
    const std::string* path = nullptr;
};

FileStrPick PickFileStr(const std::optional<FileConfig>& project_file,
                        const std::optional<FileConfig>& global_file,
                        std::optional<std::string> FileConfig::* field) {
    if (project_file.has_value() && ((*project_file).*field).has_value()) {
        return {&*((*project_file).*field), Source::ProjectConfigFile, &project_file->source_path};
    }
    if (global_file.has_value() && ((*global_file).*field).has_value()) {
        return {&*((*global_file).*field), Source::GlobalConfigFile, &global_file->source_path};
    }
    return {};
}

}  // namespace

std::expected<ConfigResult, std::string> MergeConfig(const LubancodeEnvValues& lubancode_env,
                                                       const std::optional<FileConfig>& project_file,
                                                       const std::optional<FileConfig>& global_file) {
    ConfigResult result;

    // 配置文件那一级统一走这个:项目级优先,回退全局(见 PickFileStr)。
    const auto pick = [&](std::optional<std::string> FileConfig::* field) {
        return PickFileStr(project_file, global_file, field);
    };

    // ---- 第一步:解出 wire。LUBANCODE_WIRE > 项目级 > 全局 > 默认值。 ----
    std::string wire_str;
    Source wire_source = Source::Default;
    std::string wire_error_origin;  // 报错时说清楚这个坏值是从哪儿来的

    if (lubancode_env.wire.has_value()) {
        wire_str = *lubancode_env.wire;
        wire_source = Source::LubancodeEnv;
        wire_error_origin = "环境变量 LUBANCODE_WIRE";
    } else if (const auto p = pick(&FileConfig::wire); p.value != nullptr) {
        wire_str = *p.value;
        wire_source = p.source;
        wire_error_origin = "配置文件 " + *p.path + " 里的 wire 字段";
    } else {
        wire_str = "anthropic";
        wire_source = Source::Default;
    }

    const auto parsed_wire = ParseProviderWire(wire_str);
    if (!parsed_wire.has_value()) {
        return std::unexpected(wire_error_origin + " " + parsed_wire.error());
    }
    const Wire wire = *parsed_wire;
    result.config.wire = wire;
    result.sources.wire = wire_source;

    // base_url、model 没有内置默认值(lubancode 不绑死哪一家模型服务)——
    // 各级都没配到时就是空串,来源记 Default,留给上层(初次配置向导 /
    // RequireConfigured)去拦。
    const std::string default_base_url;
    const std::string default_model;

    // ---- base_url:LUBAN_* > LUBANCODE_* > 项目级 > 全局 > 默认值 ----
    if (lubancode_env.luban_base_url.has_value()) {
        result.config.base_url = *lubancode_env.luban_base_url;
        result.sources.base_url = Source::LubanEnv;
    } else if (lubancode_env.base_url.has_value()) {
        result.config.base_url = *lubancode_env.base_url;
        result.sources.base_url = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::base_url); p.value != nullptr) {
        result.config.base_url = *p.value;
        result.sources.base_url = p.source;
    } else {
        result.config.base_url = default_base_url;
        result.sources.base_url = Source::Default;
    }

    // ---- model:同上 ----
    if (lubancode_env.luban_model.has_value()) {
        result.config.model = *lubancode_env.luban_model;
        result.sources.model = Source::LubanEnv;
    } else if (lubancode_env.model.has_value()) {
        result.config.model = *lubancode_env.model;
        result.sources.model = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::model); p.value != nullptr) {
        result.config.model = *p.value;
        result.sources.model = p.source;
    } else {
        result.config.model = default_model;
        result.sources.model = Source::Default;
    }

    // ---- api_key:同上,但没有内置默认值——都没有时留空,来源记成 Default,
    // 不在这里报错(报错交给 RequireApiKey,见该函数注释)。 ----
    if (lubancode_env.luban_api_key.has_value()) {
        result.config.auth_token = *lubancode_env.luban_api_key;
        result.sources.auth_token = Source::LubanEnv;
    } else if (lubancode_env.api_key.has_value()) {
        result.config.auth_token = *lubancode_env.api_key;
        result.sources.auth_token = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::api_key); p.value != nullptr) {
        result.config.auth_token = *p.value;
        result.sources.auth_token = p.source;
    } else {
        result.config.auth_token.clear();
        result.sources.auth_token = Source::Default;
    }

    // ---- max_context_chars(已死字段):按字节裁历史的独立安全网已拆除,
    // 合并层不再有这只字段。旧配置文件/环境变量里的同名键读入后只打一条
    // 弃用提示(哪一级写了就说哪一级),值不生效——上下文保护统一按
    // token 窗口(context_window),超大工具结果由内置保命索兜底。----
    const auto legacy_max_context_notice = [&result](const std::string& origin, std::size_t value) {
        result.deprecation_notices.push_back(
            "[配置] " + origin + " 里 max_context_chars=" + std::to_string(value) +
            " 已失效:按字节裁历史的独立安全网已拆除,该字段不再生效;上下文保护统一按 token 窗口"
            "(context_window),超大工具结果由内置保命索兜底。请删掉这个字段。");
    };
    if (lubancode_env.max_context_chars.has_value()) {
        legacy_max_context_notice("环境变量 LUBANCODE_MAX_CONTEXT", *lubancode_env.max_context_chars);
    } else if (project_file.has_value() && project_file->max_context_chars.has_value()) {
        legacy_max_context_notice("项目级配置 " + project_file->source_path, *project_file->max_context_chars);
    } else if (global_file.has_value() && global_file->max_context_chars.has_value()) {
        legacy_max_context_notice("全局配置 " + global_file->source_path, *global_file->max_context_chars);
    }

    // ---- max_steps_per_turn(旧名 max_turns):env > 项目级 > 全局 > 默认值,
    // 没有通用 env 这一级。负数/非法值已经在解析
    // 阶段被过滤(不会落进 FileConfig/LubancodeEnvValues),0(显式无上限)是
    // 合法值,这里只管按优先级挑;都没配到时默认值 kDefaultMaxStepsPerTurn
    // 本身也是 0(无上限)。 ----
    // 同名防混:这里的旧名 max_turns 是"每输入轮步数"的别名;Agent
    // Definition 域(agent_definition.cpp 解析 runtime.max_turns)那枚同
    // 名键是任务总 turn 预算——两域极性相反,各自解析,互不相干。 ----
    //
    // 兼容期双读(命名规范第二批):新名优先;新旧同现同值按新名收账并提
    // 示弃用;同现异值明报冲突(仍取新名,但把两个值都摆出来,不暗取);
    // 只出现旧名时映射到同一字段并打一次性弃用提示。来源账(Source)照记
    // 读到的是哪一级。 ----
    const auto resolve_steps_per_turn = [&result](const std::optional<int>& new_value,
                                                   const std::optional<int>& old_value,
                                                   const std::string& origin_label) -> std::optional<int> {
        if (new_value.has_value() && old_value.has_value()) {
            if (*new_value != *old_value) {
                result.deprecation_notices.push_back(
                    "[配置] " + origin_label + " 里 max_steps_per_turn=" + std::to_string(*new_value) +
                    " 与旧名 max_turns=" + std::to_string(*old_value) +
                    " 冲突:已采用 max_steps_per_turn=" + std::to_string(*new_value) +
                    "。请删掉 max_turns 或把两者改成同一个值。");
            } else {
                result.deprecation_notices.push_back("[配置] " + origin_label + " 里 max_turns=" +
                                                     std::to_string(*old_value) +
                                                     " 已弃用,与 max_steps_per_turn 同值,按新名收账。");
            }
            return new_value;
        }
        if (old_value.has_value()) {
            result.deprecation_notices.push_back(
                "[配置] " + origin_label + " 里 max_turns=" + std::to_string(*old_value) +
                " 已弃用,新名是 max_steps_per_turn(0 = 不限步,语义不变);旧名将在未来版本移除。");
            return old_value;
        }
        return new_value;
    };

    std::optional<int> env_steps;
    if (lubancode_env.max_steps_per_turn.has_value() || lubancode_env.max_turns.has_value()) {
        env_steps = resolve_steps_per_turn(lubancode_env.max_steps_per_turn, lubancode_env.max_turns,
                                           "环境变量 LUBANCODE_MAX_STEPS_PER_TURN / LUBANCODE_MAX_TURNS");
    }
    std::optional<int> project_steps;
    if (project_file.has_value() &&
        (project_file->max_steps_per_turn.has_value() || project_file->max_turns.has_value())) {
        project_steps = resolve_steps_per_turn(project_file->max_steps_per_turn, project_file->max_turns,
                                               "项目级配置 " + project_file->source_path);
    }
    std::optional<int> global_steps;
    if (global_file.has_value() &&
        (global_file->max_steps_per_turn.has_value() || global_file->max_turns.has_value())) {
        global_steps = resolve_steps_per_turn(global_file->max_steps_per_turn, global_file->max_turns,
                                              "全局配置 " + global_file->source_path);
    }
    if (env_steps.has_value()) {
        result.config.max_steps_per_turn = *env_steps;
        result.sources.max_steps_per_turn = Source::LubancodeEnv;
    } else if (project_steps.has_value()) {
        result.config.max_steps_per_turn = *project_steps;
        result.sources.max_steps_per_turn = Source::ProjectConfigFile;
    } else if (global_steps.has_value()) {
        result.config.max_steps_per_turn = *global_steps;
        result.sources.max_steps_per_turn = Source::GlobalConfigFile;
    } else {
        result.config.max_steps_per_turn = kDefaultMaxStepsPerTurn;
        result.sources.max_steps_per_turn = Source::Default;
    }

    // ---- theme:env > 项目级 > 全局 > 默认值,没有通用 env 这一级 ----
    if (lubancode_env.theme.has_value()) {
        result.config.theme = *lubancode_env.theme;
        result.sources.theme = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::theme); p.value != nullptr) {
        result.config.theme = *p.value;
        result.sources.theme = p.source;
    } else {
        result.config.theme = kDefaultTheme;
        result.sources.theme = Source::Default;
    }

    // ---- language(i18n):env(LUBANCODE_LANG)> 项目级 > 全局 > 默认值(空串
    // = 跟系统),没有通用 env 这一级。 ----
    if (lubancode_env.language.has_value()) {
        result.config.language = *lubancode_env.language;
        result.sources.language = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::language); p.value != nullptr) {
        result.config.language = *p.value;
        result.sources.language = p.source;
    } else {
        result.config.language.clear();
        result.sources.language = Source::Default;
    }

    // ---- system_prompt_file:同上,env > 项目级 > 全局 > 默认值(空串) ----
    if (lubancode_env.system_prompt_file.has_value()) {
        result.config.system_prompt_file = *lubancode_env.system_prompt_file;
        result.sources.system_prompt_file = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::system_prompt_file); p.value != nullptr) {
        result.config.system_prompt_file = *p.value;
        result.sources.system_prompt_file = p.source;
    } else {
        result.config.system_prompt_file.clear();
        result.sources.system_prompt_file = Source::Default;
    }

    // ---- context_window:env > 项目级 > 全局 > 默认值,没有通用 env 这一级。
    // 取值要过 ParseContextWindowTokens 校验,坏值直接报错。 ----
    std::string context_window_error_origin;
    std::optional<std::string> context_window_raw;
    if (lubancode_env.context_window.has_value()) {
        context_window_raw = *lubancode_env.context_window;
        context_window_error_origin = "环境变量 LUBANCODE_CONTEXT_WINDOW";
        result.sources.context_window_tokens = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::context_window); p.value != nullptr) {
        context_window_raw = *p.value;
        context_window_error_origin = "配置文件 " + *p.path + " 里的 context_window 字段";
        result.sources.context_window_tokens = p.source;
    }
    if (context_window_raw.has_value()) {
        const auto parsed_window = ParseContextWindowTokens(*context_window_raw);
        if (!parsed_window.has_value()) {
            return std::unexpected(context_window_error_origin + ": " + parsed_window.error());
        }
        result.config.context_window_tokens = *parsed_window;
    } else {
        result.config.context_window_tokens = kDefaultContextWindowTokens;
        result.sources.context_window_tokens = Source::Default;
    }

    // ---- compact_partition_count(Compact 四分区单·阶段 1):项目级 > 全局
    // > 默认值(4),没有环境变量这一级(§八"暂不新增环境变量")。取值域
    // 2..8,越界直接报错——越界报错,不静默夹值,配错了要让人看见。 ----
    const std::optional<int>* partition_raw = nullptr;
    const std::string* partition_path = nullptr;
    Source partition_source = Source::Default;
    if (project_file.has_value() && project_file->compact_partition_count.has_value()) {
        partition_raw = &project_file->compact_partition_count;
        partition_path = &project_file->source_path;
        partition_source = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->compact_partition_count.has_value()) {
        partition_raw = &global_file->compact_partition_count;
        partition_path = &global_file->source_path;
        partition_source = Source::GlobalConfigFile;
    }
    if (partition_raw != nullptr && partition_raw->has_value()) {
        const int value = **partition_raw;
        if (value < kMinCompactPartitionCount || value > kMaxCompactPartitionCount) {
            return std::unexpected("配置文件 " + *partition_path + " 里的 compact_partition_count 字段必须在 " +
                                   std::to_string(kMinCompactPartitionCount) + ".." +
                                   std::to_string(kMaxCompactPartitionCount) + " 之间,当前是 " +
                                   std::to_string(value));
        }
        result.config.compact_partition_count = value;
        result.sources.compact_partition_count = partition_source;
    } else {
        result.config.compact_partition_count = kDefaultCompactPartitionCount;
        result.sources.compact_partition_count = Source::Default;
    }

    // ---- compact_model:env > 项目级 > 全局 > 默认值(空串 = 跟当前会话模型
    // 一致),没有通用 env 这一级、没有校验。 ----
    if (lubancode_env.compact_model.has_value()) {
        result.config.compact_model = *lubancode_env.compact_model;
        result.sources.compact_model = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::compact_model); p.value != nullptr) {
        result.config.compact_model = *p.value;
        result.sources.compact_model = p.source;
    } else {
        result.config.compact_model.clear();
        result.sources.compact_model = Source::Default;
    }

    // ---- 三角色 shorthand(模型分工第一期):待遇同 compact_model,
    // env > 项目级 > 全局 > 默认(未配置)。读入时已归一(空串/null 当没写)。
    const auto merge_role_shorthand = [&pick](
                                          const std::optional<std::string>& env_value,
                                          std::optional<std::string> FileConfig::*field, std::string& out,
                                          Source& out_source) {
        if (env_value.has_value()) {
            out = *env_value;
            out_source = Source::LubancodeEnv;
        } else if (const auto p = pick(field); p.value != nullptr) {
            out = *p.value;
            out_source = p.source;
        } else {
            out.clear();
            out_source = Source::Default;
        }
    };
    merge_role_shorthand(lubancode_env.normal_model, &FileConfig::normal_model, result.config.normal_model,
                         result.sources.normal_model);
    merge_role_shorthand(lubancode_env.cheap_model, &FileConfig::cheap_model, result.config.cheap_model,
                         result.sources.cheap_model);
    merge_role_shorthand(lubancode_env.lao_model, &FileConfig::lao_model, result.config.lao_model,
                         result.sources.lao_model);

    // ---- model_roles 高级段:整段回退(项目级写了压过全局,同 hooks/
    // mcpServers 待遇),没有环境变量这一级。 ----
    if (project_file.has_value() && project_file->model_roles.has_value()) {
        result.config.model_roles = *project_file->model_roles;
        result.sources.model_roles = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->model_roles.has_value()) {
        result.config.model_roles = *global_file->model_roles;
        result.sources.model_roles = Source::GlobalConfigFile;
    } else {
        result.config.model_roles = ModelRolesConfig{};
        result.sources.model_roles = Source::Default;
    }

    // ---- 三角色冲突与兼容提示(规格"调用点收拢"):同写报冲突、按清楚
    // 的优先级取值,一行一笔记给启动横幅与 /model roles。 ----
    {
        const bool compact_set = !result.config.compact_model.empty();
        const bool cheap_set = !result.config.cheap_model.empty();
        const bool cheap_advanced = !result.config.model_roles.cheap.model.empty();
        if (compact_set && (cheap_set || cheap_advanced)) {
            result.model_role_notices.push_back(
                "compact_model 与 cheap_model 同时配置:cheap_model(新)优先,compact_model 不再生效");
        }
        const auto shorthand_vs_advanced_notice = [&](const char* role_name, const std::string& shorthand,
                                                      const std::string& advanced) {
            if (!shorthand.empty() && !advanced.empty() && shorthand != advanced) {
                result.model_role_notices.push_back(std::string(role_name) + ":model_roles 段(高级,含 "
                                                   "provider/effort)与 " + role_name + "_model 同时配置且值不同,"
                                                   "model_roles 段优先");
            }
        };
        shorthand_vs_advanced_notice("normal", result.config.normal_model, result.config.model_roles.normal.model);
        shorthand_vs_advanced_notice("cheap", result.config.cheap_model, result.config.model_roles.cheap.model);
        shorthand_vs_advanced_notice("lao", result.config.lao_model, result.config.model_roles.lao.model);
    }

    // ---- think:env > 项目级 > 全局 > 默认值(空串 = 不发这个参数),没有
    // 通用 env 这一级。M10 放开成任意字符串,原样存不做大小写归一化(理由见
    // api/anthropic/client.cpp 的 BuildThinkingJson)。 ----
    if (lubancode_env.think.has_value()) {
        result.config.think = *lubancode_env.think;
        result.sources.think = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::think); p.value != nullptr) {
        result.config.think = *p.value;
        result.sources.think = p.source;
    } else {
        result.config.think.clear();
        result.sources.think = Source::Default;
    }

    // ---- soul:env(LUBANCODE_SOUL)> 项目级 > 全局 > 默认值(空串 = 用主目录
    // SOUL.md),没有通用 env 这一级。 ----
    if (lubancode_env.soul.has_value()) {
        result.config.soul = *lubancode_env.soul;
        result.sources.soul = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::soul); p.value != nullptr) {
        result.config.soul = *p.value;
        result.sources.soul = p.source;
    } else {
        result.config.soul.clear();
        result.sources.soul = Source::Default;
    }

    // ---- tool_search_threshold:项目级 > 全局 > 默认值(20),没有环境变量
    // 这一级。取值校验在 ParseFileConfigJson 里做过了。 ----
    if (project_file.has_value() && project_file->tool_search_threshold.has_value()) {
        result.config.tool_search_threshold = *project_file->tool_search_threshold;
        result.sources.tool_search_threshold = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->tool_search_threshold.has_value()) {
        result.config.tool_search_threshold = *global_file->tool_search_threshold;
        result.sources.tool_search_threshold = Source::GlobalConfigFile;
    } else {
        result.config.tool_search_threshold = kDefaultToolSearchThreshold;
        result.sources.tool_search_threshold = Source::Default;
    }

    // ---- tool_search_token_floor(动态工具 P4):项目级 > 全局 > 默认值,
    // 没有 environment 变量这一级,与 threshold 同一套待遇。取值校验在
    // ParseFileConfigJson 里做过了。 ----
    if (project_file.has_value() && project_file->tool_search_token_floor.has_value()) {
        result.config.tool_search_token_floor = *project_file->tool_search_token_floor;
        result.sources.tool_search_token_floor = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->tool_search_token_floor.has_value()) {
        result.config.tool_search_token_floor = *global_file->tool_search_token_floor;
        result.sources.tool_search_token_floor = Source::GlobalConfigFile;
    } else {
        result.config.tool_search_token_floor = kDefaultToolSearchTokenFloor;
        result.sources.tool_search_token_floor = Source::Default;
    }

    // ---- deferred_tool_mode(动态工具 P1):项目级 > 全局 > 默认(空 =
    // legacy_expand 现状,P4 迁移窗内不动),没有环境变量这一级。取值校验
    // 在 ParseFileConfigJson 里做过了("auto" P4 起放行,解析归装配期
    // ResolveDeferredToolMode);先 opt-in,不默认换路。 ----
    if (project_file.has_value() && project_file->deferred_tool_mode.has_value()) {
        result.config.deferred_tool_mode = *project_file->deferred_tool_mode;
        result.sources.deferred_tool_mode = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->deferred_tool_mode.has_value()) {
        result.config.deferred_tool_mode = *global_file->deferred_tool_mode;
        result.sources.deferred_tool_mode = Source::GlobalConfigFile;
    } else {
        result.config.deferred_tool_mode.clear();
        result.sources.deferred_tool_mode = Source::Default;
    }

    // ---- oneshot_training_policy(单发轨迹断档单):项目级 > 全局 > 默认
    //(exclude)。单发会话逐事件 training_policy 的默认档——实战派活含内部
    // 路径,默认不进训练集;显式配 include/metadata/review 才改。取值校验
    // 在 ParseFileConfigJson 里做过,没有环境变量这一级。 ----
    if (project_file.has_value() && project_file->oneshot_training_policy.has_value()) {
        result.config.oneshot_training_policy = *project_file->oneshot_training_policy;
        result.sources.oneshot_training_policy = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->oneshot_training_policy.has_value()) {
        result.config.oneshot_training_policy = *global_file->oneshot_training_policy;
        result.sources.oneshot_training_policy = Source::GlobalConfigFile;
    } else {
        result.config.oneshot_training_policy = "exclude";
        result.sources.oneshot_training_policy = Source::Default;
    }

    // ---- PTC 调用档与限额段:项目级 > 全局 > 默认(json),没有环境变量
    // 这一级。tool_calling 字符串在解析层已验;这里翻成枚举。ptc 段按
    // "整段回退"(项目级写了就用项目级那整段,否则全局那整段)。指针先取
    // 好,不在比较式里再解引用(空 optional 的 * 是 MSVC debug 断言)。 ----
    const FileConfig* project_ptr = project_file.has_value() ? &*project_file : nullptr;
    const FileConfig* global_ptr = global_file.has_value() ? &*global_file : nullptr;
    const FileConfig* tool_calling_file =
        project_ptr != nullptr && project_ptr->tool_calling.has_value()
            ? project_ptr
            : (global_ptr != nullptr && global_ptr->tool_calling.has_value() ? global_ptr : nullptr);
    if (tool_calling_file != nullptr) {
        const auto mode = ParseToolCallingMode(*tool_calling_file->tool_calling);
        if (!mode.has_value()) {
            return std::unexpected(mode.error());
        }
        result.config.tool_calling = *mode;
        result.sources.tool_calling = tool_calling_file == project_ptr ? Source::ProjectConfigFile
                                                                       : Source::GlobalConfigFile;
    } else {
        result.config.tool_calling = ToolCallingMode::Json;
        result.sources.tool_calling = Source::Default;
    }
    const FileConfig* ptc_file = project_ptr != nullptr && project_ptr->ptc.has_value()
                                     ? project_ptr
                                     : (global_ptr != nullptr && global_ptr->ptc.has_value() ? global_ptr : nullptr);
    if (ptc_file != nullptr) {
        const PtcFileConfig& ptc = *ptc_file->ptc;
        if (ptc.python.has_value()) result.config.ptc.python = *ptc.python;
        if (ptc.wall_clock_ms.has_value()) result.config.ptc.wall_clock_ms = *ptc.wall_clock_ms;
        if (ptc.cpu_ms.has_value()) result.config.ptc.cpu_ms = *ptc.cpu_ms;
        if (ptc.memory_bytes.has_value()) result.config.ptc.memory_bytes = *ptc.memory_bytes;
        if (ptc.output_bytes.has_value()) result.config.ptc.output_bytes = *ptc.output_bytes;
        if (ptc.max_calls.has_value()) result.config.ptc.max_calls = *ptc.max_calls;
        if (ptc.max_concurrency.has_value()) result.config.ptc.max_concurrency = *ptc.max_concurrency;
        if (ptc.restricted_token.has_value()) result.config.ptc.restricted_token = *ptc.restricted_token;
        if (ptc.tools.has_value()) result.config.ptc.tools = *ptc.tools;
        result.sources.ptc = ptc_file == project_ptr ? Source::ProjectConfigFile : Source::GlobalConfigFile;
    } else {
        result.sources.ptc = Source::Default;
    }

    // ---- goals(持久目标单):feature gate 与预算默认值,项目级压全局。
    // duration 字符串("2h"/"90m"/裸秒)折毫秒;坏值按默认收(救命阀字段,
    // 配置写错不拦人开工),不在这里报错。
    {
        const FileConfig* features_file =
            project_ptr != nullptr && project_ptr->features_goals.has_value()
                ? project_ptr
                : (global_ptr != nullptr && global_ptr->features_goals.has_value() ? global_ptr : nullptr);
        if (features_file != nullptr) {
            result.config.features_goals = *features_file->features_goals;
        }
        const FileConfig* loop_file =
            project_ptr != nullptr && project_ptr->features_loop.has_value()
                ? project_ptr
                : (global_ptr != nullptr && global_ptr->features_loop.has_value() ? global_ptr : nullptr);
        if (loop_file != nullptr) {
            result.config.features_loop = *loop_file->features_loop;
        }
        // features.trajectory(已死键,P0-6 轨迹恒开):哪一级写了就说哪一
        // 级,值不生效、不拦加载——任何值类型都吞,只打一行弃用告警(max_
        // context_chars 的死法同款)。过一两个版本连吞带删。
        const FileConfig* trajectory_file =
            project_ptr != nullptr && project_ptr->features_trajectory_raw.has_value()
                ? project_ptr
                : (global_ptr != nullptr && global_ptr->features_trajectory_raw.has_value() ? global_ptr
                                                                                            : nullptr);
        if (trajectory_file != nullptr) {
            const std::string origin =
                (trajectory_file == project_ptr ? "项目级配置 " : "全局配置 ") + trajectory_file->source_path;
            result.deprecation_notices.push_back(
                "[配置] " + origin + " 里 features.trajectory=" + *trajectory_file->features_trajectory_raw +
                " 已失效:轨迹账恒开,该开关不再起作用,任何值都不拦加载。请删掉这个键"
                "(再过一两个版本连忽略一并移除)。");
        }
        // 端云协同可观测单 T0:同一待遇(项目级压全局,环境变量在
        // telemetry::ResolveTelemetryActivation 里合成)。
        const FileConfig* telemetry_file =
            project_ptr != nullptr && project_ptr->features_telemetry.has_value()
                ? project_ptr
                : (global_ptr != nullptr && global_ptr->features_telemetry.has_value() ? global_ptr
                                                                                       : nullptr);
        if (telemetry_file != nullptr) {
            result.config.features_telemetry = *telemetry_file->features_telemetry;
        }
        // 端云协同可观测单 T2:telemetry{} 段整段回退(项目级压全局,与
        // goals 同待遇);默认值在 TelemetryConfig(canonical 一处)。
        const FileConfig* telemetry_section_file =
            project_ptr != nullptr && project_ptr->telemetry.has_value()
                ? project_ptr
                : (global_ptr != nullptr && global_ptr->telemetry.has_value() ? global_ptr : nullptr);
        if (telemetry_section_file != nullptr) {
            const TelemetryFileConfig& telemetry = *telemetry_section_file->telemetry;
            TelemetryConfig& target = result.config.telemetry;
            if (telemetry.data_class.has_value()) target.data_class = *telemetry.data_class;
            if (telemetry.exporter_kind.has_value()) target.exporter_kind = *telemetry.exporter_kind;
            if (telemetry.exporter_endpoint.has_value()) {
                target.exporter_endpoint = *telemetry.exporter_endpoint;
            }
            if (telemetry.exporter_secret_ref.has_value()) {
                target.exporter_secret_ref = *telemetry.exporter_secret_ref;
            }
            if (telemetry.exporter_compression.has_value()) {
                target.exporter_compression = *telemetry.exporter_compression;
            }
            if (telemetry.exporter_timeout_ms.has_value()) {
                target.exporter_timeout_ms = *telemetry.exporter_timeout_ms;
            }
            if (telemetry.queue_capacity_items.has_value()) {
                target.queue_capacity_items = *telemetry.queue_capacity_items;
            }
            if (telemetry.queue_capacity_bytes.has_value()) {
                target.queue_capacity_bytes = *telemetry.queue_capacity_bytes;
            }
            if (telemetry.spool_enabled.has_value()) target.spool_enabled = *telemetry.spool_enabled;
            if (telemetry.spool_max_bytes.has_value()) {
                target.spool_max_bytes = *telemetry.spool_max_bytes;
            }
            if (telemetry.spool_max_age_hours.has_value()) {
                target.spool_max_age_hours = *telemetry.spool_max_age_hours;
            }
        }
        const FileConfig* goals_file = project_ptr != nullptr && project_ptr->goals.has_value()
                                           ? project_ptr
                                           : (global_ptr != nullptr && global_ptr->goals.has_value()
                                                  ? global_ptr
                                                  : nullptr);
        if (goals_file != nullptr) {
            const GoalsFileConfig& goals = *goals_file->goals;
            if (goals.max_elapsed.has_value()) {
                std::int64_t ms = -1;
                if (ParseDurationToMillis(*goals.max_elapsed, ms)) {
                    result.config.goals.max_elapsed_ms = ms;
                }
            }
            if (goals.max_iterations.has_value()) result.config.goals.max_iterations = *goals.max_iterations;
            if (goals.max_no_progress_iterations.has_value()) {
                result.config.goals.max_no_progress_iterations = *goals.max_no_progress_iterations;
            }
            if (goals.max_same_blocker_iterations.has_value()) {
                result.config.goals.max_same_blocker_iterations = *goals.max_same_blocker_iterations;
            }
            if (goals.max_consecutive_provider_failures.has_value()) {
                result.config.goals.max_consecutive_provider_failures =
                    *goals.max_consecutive_provider_failures;
            }
            result.sources.goals =
                goals_file == project_ptr ? Source::ProjectConfigFile : Source::GlobalConfigFile;
        } else {
            result.sources.goals = Source::Default;
        }
    }

    // ---- memory:默认关闭。只有用户主目录的全局配置能打开；受版本控制的
    // 项目 config.json 只能在全局已打开之后收窄 use/generate/learn/预算，
    // 或显式关闭。陌生仓库不能替用户开启聊天提取,更不能替用户升到 auto。 ----
    // learn 档位按"只收窄"合并:off(0) < review(1) < auto(2),项目级取
    // min(全局, 项目);老 generate=false 压成 off。auto 只能出自全局配置。
    const auto learn_rank = [](const std::string& learn) {
        if (learn == "auto") return 2;
        if (learn == "review") return 1;
        return 0;
    };
    const auto rank_to_learn = [](int rank) {
        if (rank >= 2) return std::string("auto");
        if (rank == 1) return std::string("review");
        return std::string("off");
    };
    const auto apply_memory_fields = [learn_rank, rank_to_learn](MemoryConfig& target,
                                                                 const MemoryFileConfig& source,
                                                                 bool allow_enable, bool global_level) {
        if (source.enabled.has_value()) {
            if (!*source.enabled) target.enabled = false;
            else if (allow_enable) target.enabled = true;
        }
        if (source.use.has_value()) target.use = *source.use;
        if (source.generate.has_value()) target.generate = *source.generate;
        // 用户级记忆只认全局授权:项目配置写 true 不生效,写 false 收窄成关。
        if (source.user_enabled.has_value()) {
            if (!*source.user_enabled) target.user_enabled = false;
            else if (global_level) target.user_enabled = true;
        }
        if (source.learn.has_value()) {
            if (global_level) {
                target.learn = *source.learn;
            } else {
                // 项目级只收窄:取两档中更低的那档。
                const int rank = (std::min)(learn_rank(target.learn), learn_rank(*source.learn));
                target.learn = rank_to_learn(rank);
            }
        }
        if (source.generate.has_value() && !*source.generate) {
            target.learn = "off";  // 老写法 generate=false 等价 learn=off
        }
        if (source.max_index_bytes.has_value()) target.max_index_bytes = *source.max_index_bytes;
        if (source.max_retrieval_bytes.has_value()) target.max_retrieval_bytes = *source.max_retrieval_bytes;
        if (source.max_results.has_value()) target.max_results = *source.max_results;
    };
    result.config.memory = MemoryConfig{};
    if (global_file.has_value() && global_file->memory.has_value()) {
        apply_memory_fields(result.config.memory, *global_file->memory, /*allow_enable=*/true, /*global_level=*/true);
        result.sources.memory = Source::GlobalConfigFile;
    }
    if (project_file.has_value() && project_file->memory.has_value()) {
        if (result.config.memory.enabled) {
            apply_memory_fields(result.config.memory, *project_file->memory, /*allow_enable=*/false,
                                /*global_level=*/false);
        }
        // 全局没开时，项目 enabled=true 不生效；enabled=false 仍如实保持关闭。
        result.sources.memory = Source::ProjectConfigFile;
    }

    // ---- AGENTS.md 作用域单 P2-2:fallback 文件名表,整段回退(项目级压
    // 全局,待遇同 hooks/mcpServers——显式点名才生效,没有环境变量与
    // 内置默认这两级)。没配就是空表,Resolver 不启用 fallback。 ----
    if (project_file.has_value() && project_file->project_doc_fallback_filenames.has_value()) {
        result.config.project_doc_fallback_filenames = *project_file->project_doc_fallback_filenames;
        result.sources.project_doc_fallback_filenames = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->project_doc_fallback_filenames.has_value()) {
        result.config.project_doc_fallback_filenames = *global_file->project_doc_fallback_filenames;
        result.sources.project_doc_fallback_filenames = Source::GlobalConfigFile;
    }

    // ---- M11(网络超时):connect_timeout_ms / stream_idle_timeout_secs /
    // request_timeout_secs 三个字段都是"项目级 > 全局 > 默认值",没有环境
    // 变量这一级(跟 tool_search_threshold 同样待遇)。取值校验在
    // ParseFileConfigJson 里做过了。 ----
    if (project_file.has_value() && project_file->connect_timeout_ms.has_value()) {
        result.config.connect_timeout_ms = *project_file->connect_timeout_ms;
        result.sources.connect_timeout_ms = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->connect_timeout_ms.has_value()) {
        result.config.connect_timeout_ms = *global_file->connect_timeout_ms;
        result.sources.connect_timeout_ms = Source::GlobalConfigFile;
    } else {
        result.config.connect_timeout_ms = kDefaultConnectTimeoutMs;
        result.sources.connect_timeout_ms = Source::Default;
    }

    if (project_file.has_value() && project_file->stream_idle_timeout_secs.has_value()) {
        result.config.stream_idle_timeout_secs = *project_file->stream_idle_timeout_secs;
        result.sources.stream_idle_timeout_secs = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->stream_idle_timeout_secs.has_value()) {
        result.config.stream_idle_timeout_secs = *global_file->stream_idle_timeout_secs;
        result.sources.stream_idle_timeout_secs = Source::GlobalConfigFile;
    } else {
        result.config.stream_idle_timeout_secs = kDefaultStreamIdleTimeoutSecs;
        result.sources.stream_idle_timeout_secs = Source::Default;
    }

    if (project_file.has_value() && project_file->request_timeout_secs.has_value()) {
        result.config.request_timeout_secs = *project_file->request_timeout_secs;
        result.sources.request_timeout_secs = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->request_timeout_secs.has_value()) {
        result.config.request_timeout_secs = *global_file->request_timeout_secs;
        result.sources.request_timeout_secs = Source::GlobalConfigFile;
    } else {
        result.config.request_timeout_secs = kDefaultRequestTimeoutSecs;
        result.sources.request_timeout_secs = Source::Default;
    }

    // 流式请求硬墙钟(cpr 并发挂死单):待遇同上三级,但 0 合法(不设墙)。
    if (project_file.has_value() && project_file->request_hard_timeout_secs.has_value()) {
        result.config.request_hard_timeout_secs = *project_file->request_hard_timeout_secs;
        result.sources.request_hard_timeout_secs = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->request_hard_timeout_secs.has_value()) {
        result.config.request_hard_timeout_secs = *global_file->request_hard_timeout_secs;
        result.sources.request_hard_timeout_secs = Source::GlobalConfigFile;
    } else {
        result.config.request_hard_timeout_secs = kDefaultRequestHardTimeoutSecs;
        result.sources.request_hard_timeout_secs = Source::Default;
    }

    // ---- 对象型整段(hooks 除外):只从配置文件来,没有环境变量、没有
    // 内置默认值这两级。按"整段"回退——项目级写了就用项目级那一整段,
    // 否则用全局那一整段(不做键级混合,语义清楚)。hooks 是唯一例外,
    // 改成相加(见下一段)。 ----

    // ---- hooks:相加合并(Hooks 生命周期单,breaking change)。 ----
    // 旧行为是"项目级整段压过全局"——仓库配置能把用户/管理员的审计钩子
    // 整段顶走,是条安全洞。现在两层相加:旧四类数组拼接(用户级在前、
    // 项目级在后),v2 事件组同事件追加。项目配置删不掉 user/managed 的
    // 任何一条;执行排序按来源(user 先于 project),决策归并在 hooks 层。
    // 两边都有旧四类时打一次迁移说明(行为变了,得让用户看见)。
    {
        const bool project_has_hooks = project_file.has_value() && project_file->hooks.has_value();
        const bool global_has_hooks = global_file.has_value() && global_file->hooks.has_value();
        const bool project_has_legacy = project_has_hooks && (*project_file->hooks).HasLegacy();
        const bool global_has_legacy = global_has_hooks && (*global_file->hooks).HasLegacy();

        HooksConfig merged;
        if (global_has_hooks) {
            merged = *global_file->hooks;  // 用户级打底
        }
        if (project_has_hooks) {
            const HooksConfig& project_hooks = *project_file->hooks;
            // 旧四类拼接(用户级在前)。source_path 各自带,信任分级靠它。
            merged.pre_tool.insert(merged.pre_tool.end(), project_hooks.pre_tool.begin(),
                                   project_hooks.pre_tool.end());
            merged.post_tool.insert(merged.post_tool.end(), project_hooks.post_tool.begin(),
                                    project_hooks.post_tool.end());
            merged.session_start.insert(merged.session_start.end(), project_hooks.session_start.begin(),
                                        project_hooks.session_start.end());
            merged.session_end.insert(merged.session_end.end(), project_hooks.session_end.begin(),
                                      project_hooks.session_end.end());
            // v2 事件组:同事件的组追加(用户级组在前)。
            for (const auto& [event, groups] : project_hooks.events) {
                auto& target = merged.events[event];
                target.insert(target.end(), groups.begin(), groups.end());
            }
        }
        result.config.hooks = std::move(merged);

        if (global_has_legacy && project_has_legacy) {
            result.deprecation_notices.push_back(
                "hooks 合并规则已变:全局与项目里的旧格式 hooks(pre_tool/post_tool/"
                "session_start/session_end)现在会一起生效(旧版本项目级整段覆盖全局)。"
                "两层都拦不动对方;项目级 hooks 须经 /hooks 信任后才执行。");
        }
        if (global_has_legacy ^ project_has_legacy) {
            const std::string which = global_has_legacy ? "全局" : "项目";
            result.deprecation_notices.push_back(
                which + "配置里有旧格式 hooks(pre_tool 等四类)。旧协议已废弃:环境变量输入、"
                        "任意非零退出码拦截、固定 30 秒超时这些旧语义只保兼容,将来迁到 schema 2"
                        "(stdin JSON + 事件名键,见文档 docs/hooks.md)。");
        }
    }

    if (project_file.has_value() && project_file->mcp_servers.has_value()) {
        result.config.mcp_servers = *project_file->mcp_servers;
    } else if (global_file.has_value() && global_file->mcp_servers.has_value()) {
        result.config.mcp_servers = *global_file->mcp_servers;
    }

    // 渠道段(多渠道消息接入单阶段 2):只认全局。项目级出现 channels 是
    // 违规配置(configuration.md §2:项目 config 无权开启账号、读全局密
    // 钥)——明拒整份加载,不悄悄忽略,也不给"项目压全局"的旧待遇。
    if (project_file.has_value() && project_file->channels.has_value()) {
        return std::unexpected(
            "项目级配置 " + project_file->source_path +
            " 里出现了 channels 段。渠道是全局网络能力:账号启用、凭据与最大"
            "权限只写在全局 ~/.lubancode/config.json;项目配置只能绑定本项目"
            " Agent 与收窄策略(且收窄段在阶段 3 才开)。请删掉项目级的 channels 段。");
    }
    if (global_file.has_value() && global_file->channels.has_value()) {
        result.config.channels = *global_file->channels;
    }

    if (project_file.has_value() && project_file->search.has_value()) {
        result.config.search = *project_file->search;
    } else if (global_file.has_value() && global_file->search.has_value()) {
        result.config.search = *global_file->search;
    }

    if (project_file.has_value() && project_file->lsp_servers.has_value()) {
        result.config.lsp_servers = *project_file->lsp_servers;
    } else if (global_file.has_value() && global_file->lsp_servers.has_value()) {
        result.config.lsp_servers = *global_file->lsp_servers;
    }

    // subagent 段双读:新名优先,旧名兼容,冲突明报(同上 resolve 逻辑,
    // 标签换成 subagent 段,提示里写清键的全名)。
    std::optional<int> project_subagent_steps;
    if (project_file.has_value() &&
        (project_file->subagent_max_steps_per_turn.has_value() || project_file->subagent_max_turns.has_value())) {
        project_subagent_steps =
            resolve_steps_per_turn(project_file->subagent_max_steps_per_turn, project_file->subagent_max_turns,
                                   "项目级配置 subagent 段 " + project_file->source_path);
    }
    std::optional<int> global_subagent_steps;
    if (global_file.has_value() &&
        (global_file->subagent_max_steps_per_turn.has_value() || global_file->subagent_max_turns.has_value())) {
        global_subagent_steps =
            resolve_steps_per_turn(global_file->subagent_max_steps_per_turn, global_file->subagent_max_turns,
                                   "全局配置 subagent 段 " + global_file->source_path);
    }
    if (project_subagent_steps.has_value()) {
        result.config.subagent.max_steps_per_turn = project_subagent_steps;
        result.sources.subagent = Source::ProjectConfigFile;
    } else if (global_subagent_steps.has_value()) {
        result.config.subagent.max_steps_per_turn = global_subagent_steps;
        result.sources.subagent = Source::GlobalConfigFile;
    } else {
        result.config.subagent.max_steps_per_turn = std::nullopt;  // 未单独配置:运行时继承主代理预算
        result.sources.subagent = Source::Default;
    }
    // subagent.max_output_tokens:项目级压全局;都没写 = 继承 agent 段的
    // 有效值(运行时解析,规格"同级"根因一)。
    if (project_file.has_value() && project_file->subagent_max_output_tokens.has_value()) {
        result.config.subagent.max_output_tokens = project_file->subagent_max_output_tokens;
    } else if (global_file.has_value() && global_file->subagent_max_output_tokens.has_value()) {
        result.config.subagent.max_output_tokens = global_file->subagent_max_output_tokens;
    } else {
        result.config.subagent.max_output_tokens = std::nullopt;
    }
    // subagent.default_max_turns(turn 预算单 §4.2):任务总 turn 的宿主默认,
    // 项目级压全局;都没写 = 不设任务总帽。与 max_steps_per_turn 一脉的
    // 旧键(max_turns)不相干——那个是 per-run step 的弃用别名,这个是新
    // 键新义,无兼容包袱。
    if (project_file.has_value() && project_file->subagent_default_max_turns.has_value()) {
        result.config.subagent.default_max_turns = project_file->subagent_default_max_turns;
    } else if (global_file.has_value() && global_file->subagent_default_max_turns.has_value()) {
        result.config.subagent.default_max_turns = global_file->subagent_default_max_turns;
    } else {
        result.config.subagent.default_max_turns = std::nullopt;
    }
    // 派工治理:深度与并发槽,项目级压全局,没写用公开默认值。
    if (project_file.has_value() && project_file->subagent_max_depth.has_value()) {
        result.config.subagent.max_depth = project_file->subagent_max_depth;
    } else if (global_file.has_value() && global_file->subagent_max_depth.has_value()) {
        result.config.subagent.max_depth = global_file->subagent_max_depth;
    }
    if (project_file.has_value() && project_file->subagent_max_active.has_value()) {
        result.config.subagent.max_active = project_file->subagent_max_active;
    } else if (global_file.has_value() && global_file->subagent_max_active.has_value()) {
        result.config.subagent.max_active = global_file->subagent_max_active;
    }
    // 防扇出与整树烧 token 两道硬帽(P1-2):项目级压全局,都没写 = nullopt
    // (SubagentGovernance 默认 0 = 不设)。
    if (project_file.has_value() && project_file->subagent_max_children_per_task.has_value()) {
        result.config.subagent.max_children_per_task = project_file->subagent_max_children_per_task;
    } else if (global_file.has_value() && global_file->subagent_max_children_per_task.has_value()) {
        result.config.subagent.max_children_per_task = global_file->subagent_max_children_per_task;
    }
    if (project_file.has_value() && project_file->subagent_max_tree_nodes.has_value()) {
        result.config.subagent.max_tree_nodes = project_file->subagent_max_tree_nodes;
    } else if (global_file.has_value() && global_file->subagent_max_tree_nodes.has_value()) {
        result.config.subagent.max_tree_nodes = global_file->subagent_max_tree_nodes;
    }
    // 整轮墙钟兜底:项目级压全局,都没写 = 公开默认值(1800s;0 = 不限)。
    if (project_file.has_value() && project_file->subagent_wall_clock_timeout_secs.has_value()) {
        result.config.subagent.wall_clock_timeout_secs = project_file->subagent_wall_clock_timeout_secs;
    } else if (global_file.has_value() && global_file->subagent_wall_clock_timeout_secs.has_value()) {
        result.config.subagent.wall_clock_timeout_secs = global_file->subagent_wall_clock_timeout_secs;
    }

    // agent 段(main 与子代理共用的预算):项目级压全局,按字段各回各的
    // 级;都没写 = unset(输出上限走 provider/目录声明)与默认续跑次数。
    if (project_file.has_value() && project_file->agent_max_output_tokens.has_value()) {
        result.config.agent.max_output_tokens = project_file->agent_max_output_tokens;
        result.sources.agent = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->agent_max_output_tokens.has_value()) {
        result.config.agent.max_output_tokens = global_file->agent_max_output_tokens;
        result.sources.agent = Source::GlobalConfigFile;
    } else {
        result.config.agent.max_output_tokens = std::nullopt;
        result.sources.agent = Source::Default;
    }
    if (project_file.has_value() && project_file->agent_length_continuations.has_value()) {
        result.config.agent.length_continuations = *project_file->agent_length_continuations;
    } else if (global_file.has_value() && global_file->agent_length_continuations.has_value()) {
        result.config.agent.length_continuations = *global_file->agent_length_continuations;
    } else {
        result.config.agent.length_continuations = kDefaultLengthContinuations;
    }
    // 工具批执行策略与读段并发(只读并行单 P2):项目级压全局,都没写 =
    // 公开默认(exclusive / 4)。坏值在文件解析层已被静默跳过,这里只会
    // 见到合法值。
    if (project_file.has_value() && project_file->agent_tool_execution.has_value()) {
        result.config.agent.tool_execution = *project_file->agent_tool_execution;
    } else if (global_file.has_value() && global_file->agent_tool_execution.has_value()) {
        result.config.agent.tool_execution = *global_file->agent_tool_execution;
    } else {
        result.config.agent.tool_execution = kDefaultToolExecutionStrategy;
    }
    if (project_file.has_value() && project_file->agent_parallel_read_concurrency.has_value()) {
        result.config.agent.parallel_read_concurrency = *project_file->agent_parallel_read_concurrency;
    } else if (global_file.has_value() && global_file->agent_parallel_read_concurrency.has_value()) {
        result.config.agent.parallel_read_concurrency = *global_file->agent_parallel_read_concurrency;
    } else {
        result.config.agent.parallel_read_concurrency = kDefaultParallelReadConcurrency;
    }
    if (lubancode_env.history_image_policy.has_value()) {
        result.config.agent.history_image_policy = *lubancode_env.history_image_policy;
    } else if (project_file.has_value() && project_file->agent_history_image_policy.has_value()) {
        result.config.agent.history_image_policy = *project_file->agent_history_image_policy;
    } else if (global_file.has_value() && global_file->agent_history_image_policy.has_value()) {
        result.config.agent.history_image_policy = *global_file->agent_history_image_policy;
    } else {
        result.config.agent.history_image_policy = kDefaultHistoryImagePolicy;
    }
    if (lubancode_env.history_image_recent_turns.has_value()) {
        result.config.agent.history_image_recent_turns = *lubancode_env.history_image_recent_turns;
    } else if (project_file.has_value() && project_file->agent_history_image_recent_turns.has_value()) {
        result.config.agent.history_image_recent_turns = *project_file->agent_history_image_recent_turns;
    } else if (global_file.has_value() && global_file->agent_history_image_recent_turns.has_value()) {
        result.config.agent.history_image_recent_turns = *global_file->agent_history_image_recent_turns;
    } else {
        result.config.agent.history_image_recent_turns = kDefaultHistoryImageRecentTurns;
    }
    if (project_file.has_value() && project_file->status_panel.has_value()) {
        result.config.status_panel = *project_file->status_panel;
        result.sources.status_panel = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->status_panel.has_value()) {
        result.config.status_panel = *global_file->status_panel;
        result.sources.status_panel = Source::GlobalConfigFile;
    } else {
        result.config.status_panel = StatusPanelConfig{};
        result.sources.status_panel = Source::Default;
    }

    // extra_body/extra_headers:顶层"单 provider 配置"写法专用,跟 hooks/
    // mcpServers/search/lsp 同一套"整段回退"——项目级写了就用项目级那一整
    // 段,否则用全局那一整段,都没写就是默认空(result.config 本来就是新建
    // 出来的,default 状态已经是空 object/空 map,不需要额外 else 清空)。
    if (project_file.has_value() && project_file->extra_body.has_value()) {
        result.config.extra_body = *project_file->extra_body;
        result.sources.extra_body = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->extra_body.has_value()) {
        result.config.extra_body = *global_file->extra_body;
        result.sources.extra_body = Source::GlobalConfigFile;
    }
    if (project_file.has_value() && project_file->extra_headers.has_value()) {
        result.config.extra_headers = *project_file->extra_headers;
        result.sources.extra_headers = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->extra_headers.has_value()) {
        result.config.extra_headers = *global_file->extra_headers;
        result.sources.extra_headers = Source::GlobalConfigFile;
    }

    // user_agent:LUBAN_USER_AGENT > LUBANCODE_USER_AGENT > 项目级 > 全局 > 默认空。
    if (lubancode_env.luban_user_agent.has_value()) {
        if (const auto ua_valid = ValidateUserAgentValue(*lubancode_env.luban_user_agent); !ua_valid.has_value()) {
            return std::unexpected("环境变量 LUBAN_USER_AGENT: " + ua_valid.error());
        }
        result.config.user_agent = *lubancode_env.luban_user_agent;
        result.sources.user_agent = Source::LubanEnv;
    } else if (lubancode_env.user_agent.has_value()) {
        if (const auto ua_valid = ValidateUserAgentValue(*lubancode_env.user_agent); !ua_valid.has_value()) {
            return std::unexpected("环境变量 LUBANCODE_USER_AGENT: " + ua_valid.error());
        }
        result.config.user_agent = *lubancode_env.user_agent;
        result.sources.user_agent = Source::LubancodeEnv;
    } else if (const auto p = pick(&FileConfig::user_agent); p.value != nullptr) {
        result.config.user_agent = *p.value;
        result.sources.user_agent = p.source;
    } else {
        result.config.user_agent.clear();
        result.sources.user_agent = Source::Default;
    }

    if (project_file.has_value() && project_file->providers.has_value()) {
        result.config.providers = *project_file->providers;
        result.sources.providers = Source::ProjectConfigFile;
    } else if (global_file.has_value() && global_file->providers.has_value()) {
        result.config.providers = *global_file->providers;
        result.sources.providers = Source::GlobalConfigFile;
    } else {
        result.config.providers.clear();
        result.sources.providers = Source::Default;
    }

    // active_provider 是一枚名字指针，项目级可钉住，没写就回退全局。
    // 真正展开 provider 放在 LoadFromEnv：那一步才能按 key_env 读取任意
    // 环境变量，同时让 MergeConfig 继续保持纯函数。
    if (const auto p = pick(&FileConfig::active_provider); p.value != nullptr) {
        result.config.active_provider = *p.value;
        result.sources.active_provider = p.source;
    }

    return result;
}

std::expected<ConfigResult, std::string> MergeConfig(const LubancodeEnvValues& lubancode_env,
                                                       const std::optional<FileConfig>& file_config) {
    // 只有一份配置文件时当项目级看待(全局留空),来源统一记 ProjectConfigFile。
    return MergeConfig(lubancode_env, file_config, std::nullopt);
}

std::expected<void, std::string> RequireApiKey(const ConfigResult& result) {
    if (result.config.auth_mode == ProviderAuthMode::None) {
        return {};  // 当前激活端明确声明无需鉴权,空 key 合法
    }
    if (!result.config.auth_token.empty()) {
        return {};
    }
    // 钥匙撞车单:激活的是 provider 条目时,报错点名它 key_env 指的变量与
    // inline 状态——用户知道该去设哪个变量,或改贴明文 key,不用瞎猜。
    // (auth=env 才可能走到缺:inline 校验非空、none 在上面就放行了。)
    if (const ProviderConfig* provider =
            FindProvider(result.config.providers, result.config.active_provider);
        provider != nullptr && provider->auth == ProviderAuthMode::Env) {
        return std::unexpected(
            lubancode::text::trf("error.api_key_missing_provider", provider->name, provider->key_env));
    }
    return std::unexpected(lubancode::text::tr("error.api_key_missing"));
}

std::string MaskApiKey(const std::string& api_key) {
    if (api_key.empty()) {
        return "(未设置)";
    }
    if (api_key.size() <= 8) {
        return api_key + "...";
    }
    return api_key.substr(0, 8) + "...";
}

std::expected<void, std::string> RequireConfigured(const ConfigResult& result) {
    std::vector<std::string> missing;
    if (result.config.base_url.empty()) {
        missing.push_back("base_url");
    }
    // auth=none 时空 key 合法,不算缺配置(见 RequireApiKey 同款例外)。
    if (result.config.auth_token.empty() && result.config.auth_mode != ProviderAuthMode::None) {
        missing.push_back("api_key");
    }
    if (result.config.model.empty()) {
        missing.push_back("model");
    }
    if (missing.empty()) {
        return {};
    }

    // 提示语只点名实际缺的那几个字段——不然"只缺 model"时,提示里混进
    // "base_url"/"api_key" 字样反而误导人去查不缺的字段。
    std::string joined;
    std::string joined_env;
    bool api_key_missing = false;
    for (std::size_t i = 0; i < missing.size(); ++i) {
        if (i != 0) {
            joined += "、";
            joined_env += " / ";
        }
        joined += missing[i];
        joined_env += "LUBAN_";
        for (const char c : missing[i]) {
            joined_env += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        if (missing[i] == "api_key") {
            api_key_missing = true;
        }
    }

    std::string message = lubancode::text::trf("error.not_configured", joined, joined_env);
    // 钥匙撞车单:api_key 在缺的名单里且激活的是 provider 条目时,追加一行
    // 点名 key_env 指的变量与 inline 状态,别让人对着泛名瞎试。
    if (api_key_missing) {
        if (const ProviderConfig* provider =
                FindProvider(result.config.providers, result.config.active_provider);
            provider != nullptr && provider->auth == ProviderAuthMode::Env) {
            message += "\n" + lubancode::text::trf("error.not_configured.key_detail", provider->name, provider->key_env);
        }
    }
    return std::unexpected(message);
}

std::optional<std::string> GlobalConfigFilePath() {
    // HomeLubancodeDir 自带两套语义:应用根=参数根本身(配置在根下),
    // 个人=主目录/.lubancode(配置在 .lubancode 下)。拼法统一一条。
    const auto root = HomeLubancodeDir();
    if (!root.has_value()) {
        return std::nullopt;
    }
    return *root + "/config.json";
}

std::expected<std::string, std::string> SaveConfigFile(const Config& config) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected(
            "找不到用户主目录(Windows 下是 %USERPROFILE%),也没设 LUBANCODE_HOME,没法保存配置文件");
    }

    namespace fs = std::filesystem;
    const fs::path path = platform::Utf8ToPath(*config_path);

    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return std::unexpected("建目录 " + platform::PathToUtf8(path.parent_path()) + " 失败: " + ec.message());
    }

    nlohmann::json j;
    j["wire"] = ProviderWireName(config.wire);
    j["base_url"] = config.base_url;
    j["api_key"] = config.auth_token;
    j["model"] = config.model;
    // max_context_chars 已死:不再写盘(旧文件里的该键读入时打弃用提示)。
    if (!config.active_provider.empty()) {
        j["active_provider"] = config.active_provider;
    }
    if (!config.providers.empty()) {
        j["providers"] = ProvidersToJson(config.providers);
    }
    if (!config.language.empty()) {
        j["language"] = config.language;  // i18n:向导选过语言才写,空 = 跟系统,不落字段
    }
    if (!config.user_agent.empty()) {
        j["user_agent"] = config.user_agent;
    }

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        return std::unexpected("配置文件 " + platform::PathToUtf8(path) + " 打不开写入(检查一下权限)");
    }
    file << j.dump(2);
    file.close();
    return platform::PathToUtf8(path);
}

namespace {

// 只更新一份已存在配置文件里的某个字符串字段,其余字段(哪怕是 FileConfig
// 不认得的)原样保留——直接读原始 JSON、改一个键、写回去。
// UpdateModelInConfigFile / UpdateSoulInConfigFile 共用这一份。field 收
// std::string 而非 const char*:UpdateRoleModelInConfigFile 要拼
// "<role>_model" 这种动态字段名。
std::expected<void, std::string> UpdateStringFieldInConfigFile(const std::string& file_path,
                                                                 const std::string& field,
                                                                 const std::string& value) {
    std::ifstream in(file_path, std::ios::binary);
    if (!in.is_open()) {
        return std::unexpected("配置文件 " + file_path + " 打不开(检查一下权限)");
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    in.close();

    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(buffer.str());
    } catch (const nlohmann::json::parse_error& e) {
        return std::unexpected("配置文件 " + file_path + " 不是合法 JSON: " + std::string(e.what()));
    }
    if (!parsed.is_object()) {
        return std::unexpected("配置文件 " + file_path + " 顶层必须是一个 JSON object(花括号包起来的那种)");
    }
    parsed[field] = value;

    std::ofstream out(file_path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return std::unexpected("配置文件 " + file_path + " 打不开写入(检查一下权限)");
    }
    out << parsed.dump(2);
    return {};
}

// 读整份配置文件的原始 JSON(供改完再整体写回的调用方用)。文件不存在
// 返回空 object(调用方自己决定要不要建);读得到但顶层不是 object、或
// 内容不是合法 JSON,都报错。
std::expected<nlohmann::json, std::string> ReadConfigObjectForUpdate(const std::string& file_path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(fs::path(file_path), ec) && !ec) {
        return nlohmann::json::object();
    }
    if (ec) {
        return std::unexpected("检查配置文件 " + file_path + " 失败: " + ec.message());
    }

    std::ifstream in(file_path, std::ios::binary);
    if (!in.is_open()) {
        return std::unexpected("配置文件 " + file_path + " 打不开(检查一下权限)");
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    try {
        nlohmann::json root = nlohmann::json::parse(buffer.str());
        if (!root.is_object()) {
            return std::unexpected("配置文件 " + file_path + " 顶层必须是一个 JSON object(花括号包起来的那种)");
        }
        return root;
    } catch (const nlohmann::json::parse_error& e) {
        return std::unexpected("配置文件 " + file_path + " 不是合法 JSON: " + std::string(e.what()));
    }
}

// 把整份 JSON 写回配置文件(父目录缺了顺手建好)。与
// UpdateStringFieldInConfigFile 的"只动一个键"相对,这对函数管整读整写。
std::expected<void, std::string> WriteConfigObject(const std::string& file_path, const nlohmann::json& root) {
    namespace fs = std::filesystem;
    const fs::path path(file_path);
    std::error_code ec;
    if (!path.parent_path().empty()) {
        fs::create_directories(path.parent_path(), ec);
        if (ec) {
            return std::unexpected("建目录 " + platform::PathToUtf8(path.parent_path()) + " 失败: " + ec.message());
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return std::unexpected("配置文件 " + file_path + " 打不开写入(检查一下权限)");
    }
    out << root.dump(2);
    if (!out.good()) {
        return std::unexpected("配置文件 " + file_path + " 写入失败(检查一下磁盘/权限)");
    }
    return {};
}

}  // namespace

// ---------------------------------------------------------------------------
// 渠道向导的定点更新口(QQBot Windows 修复单 §5.2):channels 段的修改走
// "锁内整读 → 改 channels 子树 → 原子写回"。写走 AtomicWriteFile(同目录
// 唯一临时名 + 原子替换),不裸 ofstream——中途断电/磁盘满不留半截配置;
// 其余字段(模型、其他账号、未知 JSON 字段)由调用方原样保留在 root 里。
// ---------------------------------------------------------------------------

std::expected<nlohmann::json, std::string> ReadConfigObjectForTargetedUpdate(
    const std::string& file_path) {
    return ReadConfigObjectForUpdate(file_path);
}

std::expected<platform::AtomicWriteReceipt, platform::AtomicWriteError> WriteConfigObjectAtomicPhased(
    const std::string& file_path, const nlohmann::json& root) {
    std::string dump;
    try {
        dump = root.dump(2);
    } catch (const nlohmann::json::type_error& e) {
        // 序列化失败发生在碰盘之前:按未提交结构化上报,code 用 config.
        // 前缀,不冒充 atomic.* 平台码。
        return std::unexpected(platform::AtomicWriteError{
            "config.serialize_failed", "配置序列化失败: " + std::string(e.what()),
            platform::WriteOutcome::NotCommitted, platform::WriteFailureKind::Permanent});
    }
    dump.push_back('\n');
    return platform::AtomicWriteFile(platform::Utf8ToPath(file_path), dump,
                                     platform::WriteDurability::ProcessCrashDurability);
}

std::expected<void, std::string> WriteConfigObjectAtomic(const std::string& file_path,
                                                         const nlohmann::json& root) {
    // FD-04 收尾前的兼容口:把结构化回执降成字符串。新调用方一律走
    // WriteConfigObjectAtomicPhased 拿阶段;调用方迁完删此口。
    const auto phased = WriteConfigObjectAtomicPhased(file_path, root);
    if (!phased.has_value()) {
        const platform::AtomicWriteError& error = phased.error();
        std::string text = "配置文件 " + file_path + " 原子写失败(" + error.code + "): " + error.message;
        if (error.outcome == platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
            // 给降级口的最后一点诚实:这格失败盘上已是新内容。
            text += "(新内容已写进文件并可见,仅断电耐久未确认;不得按未写盘处理)";
        }
        return std::unexpected(std::move(text));
    }
    return {};
}

std::expected<void, std::string> UpdateModelInConfigFile(const std::string& file_path, const std::string& model) {
    return UpdateStringFieldInConfigFile(file_path, "model", model);
}

std::expected<void, std::string> UpdateRoleModelInConfigFile(const std::string& file_path,
                                                             const std::string& role_name,
                                                             const std::string& model) {
    auto root = ReadConfigObjectForUpdate(file_path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    // 高级段该格已配(model 非空)就改高级段——BuildRoleSpecs 里高级段压过
    // shorthand,只写 shorthand 会看不见。格内其余字段原样保留。
    if (root->contains("model_roles") && (*root)["model_roles"].is_object()) {
        nlohmann::json& roles = (*root)["model_roles"];
        if (roles.contains(role_name) && roles[role_name].is_object() && roles[role_name].contains("model") &&
            roles[role_name]["model"].is_string() && !roles[role_name]["model"].get<std::string>().empty()) {
            roles[role_name]["model"] = model;
            return WriteConfigObject(file_path, *root);
        }
    }
    // 没有高级段或该格未配:落 shorthand 字段(与顶层单字段同一套读端)。
    return UpdateStringFieldInConfigFile(file_path, role_name + "_model", model);
}

std::expected<void, std::string> UpdateSoulInConfigFile(const std::string& file_path, const std::string& soul) {
    return UpdateStringFieldInConfigFile(file_path, "soul", soul);
}

std::expected<bool, std::string> UpdateProviderModelInConfigFile(const std::string& file_path,
                                                                  const std::string& provider_name,
                                                                  const std::string& model) {
    if (provider_name.empty()) {
        return false;
    }
    auto root = ReadConfigObjectForUpdate(file_path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    if (!root->contains("providers") || !(*root)["providers"].is_array()) {
        return false;
    }
    // 只动匹配条目的 model 一个键,条目里其余键(base_url/鉴权/effort…)和
    // 数组里别的条目原样保留——这份文件可能手编过,不许整段重排。
    for (nlohmann::json& item : (*root)["providers"]) {
        if (item.is_object() && item.contains("name") && item["name"].is_string() &&
            item["name"].get<std::string>() == provider_name) {
            item["model"] = model;
            const auto written = WriteConfigObject(file_path, *root);
            if (!written.has_value()) {
                return std::unexpected(written.error());
            }
            return true;
        }
    }
    return false;
}

std::expected<void, std::string> UpdateLanguageInConfigFile(const std::string& file_path,
                                                              const std::string& language) {
    return UpdateStringFieldInConfigFile(file_path, "language", language);
}

std::expected<void, std::string> UpdateUserAgentInConfigFile(const std::string& file_path,
                                                             const std::string& user_agent) {
    if (const auto ua_valid = ValidateUserAgentValue(user_agent); !ua_valid.has_value()) {
        return std::unexpected(ua_valid.error());
    }
    auto root = ReadConfigObjectForUpdate(file_path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    if (user_agent.empty()) {
        root->erase("user_agent");
    } else {
        (*root)["user_agent"] = user_agent;
    }
    return WriteConfigObject(file_path, *root);
}

namespace {

nlohmann::json ProvidersToJson(const std::vector<ProviderConfig>& providers) {
    nlohmann::json out = nlohmann::json::array();
    for (const ProviderConfig& provider : providers) {
        nlohmann::json item = {{"name", provider.name},
                               {"base_url", provider.base_url},
                               {"wire", ProviderWireName(provider.wire)},
                               // 鉴权模式永远落盘(向导重排单):写法稳定为
                               // none/env/inline,读回来零歧义。
                               {"auth", ProviderAuthModeName(provider.auth)},
                               {"model", provider.model},
                               {"context_window", provider.context_window_tokens}};
        // key_env:auth=none 允许为空,空就不落这个键,别让旧读端看见空串;
        // 其余模式非空,照常落。
        if (!provider.key_env.empty()) {
            item["key_env"] = provider.key_env;
        }
        // api_key/model_reasoning_effort 都可选：没设置就不落这个键，别让
        // 一份没贴过明文 key 的旧配置写回后平白多出一个空字符串字段。
        if (!provider.api_key.empty()) {
            item["api_key"] = provider.api_key;
        }
        // 输出上限声明:未声明(nullopt)不落键,旧配置写回不多出这个字段。
        if (provider.max_output_tokens.has_value()) {
            item["max_output_tokens"] = *provider.max_output_tokens;
        }
        if (!provider.model_reasoning_effort.empty()) {
            item["model_reasoning_effort"] = provider.model_reasoning_effort;
        }
        // native_web_search 同理：默认 false，开了才落盘，没开的旧配置写
        // 回后不多出这个键。
        if (provider.native_web_search) {
            item["native_web_search"] = provider.native_web_search;
        }
        if (provider.prompt_caching) {
            item["prompt_caching"] = provider.prompt_caching;
        }
        // stream_usage:declared 就落键——显式 false 是一份有效声明,写回不许
        // 降级成"未声明"(见 ProviderConfig::stream_usage_declared)。
        if (provider.stream_usage_declared) {
            item["stream_usage"] = provider.stream_usage;
        }
        // Effort/缓存诊断声明:非默认才落,旧配置写回不多出这些键。
        if (!provider.supported_think_levels.empty()) {
            item["supported_think_levels"] = provider.supported_think_levels;
        }
        if (!provider.think_param.empty()) {
            item["think_param"] = provider.think_param;
        }
        if (!provider.think_passthrough) {
            item["think_passthrough"] = provider.think_passthrough;
        }
        if (!provider.metrics_url.empty()) {
            item["metrics_url"] = provider.metrics_url;
        }
        // reasoning_replay 同理:默认空(=never)不落盘。
        if (!provider.reasoning_replay.empty()) {
            item["reasoning_replay"] = provider.reasoning_replay;
        }
        // 思考字段名声明同理:默认空(自动兼容/回传 reasoning_content)不落盘。
        if (!provider.reasoning_delta_field.empty()) {
            item["reasoning_delta_field"] = provider.reasoning_delta_field;
        }
        if (!provider.reasoning_replay_field.empty()) {
            item["reasoning_replay_field"] = provider.reasoning_replay_field;
        }
        // extra_body/extra_headers 同理:默认空,非空才落盘,没设置的旧
        // 配置写回后不多出这两个键。
        if (!provider.extra_body.empty()) {
            item["extra_body"] = provider.extra_body;
        }
        if (!provider.extra_headers.empty()) {
            item["extra_headers"] = provider.extra_headers;
        }
        if (!provider.user_agent.empty()) {
            item["user_agent"] = provider.user_agent;
        }
        out.push_back(std::move(item));
    }
    return out;
}

std::expected<std::vector<ProviderConfig>, std::string> ProvidersInConfigObject(const nlohmann::json& root,
                                                                                  const std::string& file_path) {
    if (!root.contains("providers")) {
        return std::vector<ProviderConfig>{};
    }
    return ParseProvidersConfig(root["providers"], file_path);
}

}  // namespace

std::expected<ProviderCommitReceipt, std::string> UpdateProvidersInConfigFile(
    const std::string& file_path, const std::vector<ProviderConfig>& providers) {
    for (std::size_t i = 0; i < providers.size(); ++i) {
        const auto valid = ValidateProviderConfig(providers[i]);
        if (!valid.has_value()) {
            return std::unexpected("providers[" + std::to_string(i) + "]: " + valid.error());
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (providers[j].name == providers[i].name) {
                return std::unexpected("providers 名字重复: " + providers[i].name);
            }
        }
    }
    auto root = ReadConfigObjectForUpdate(file_path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    (*root)["providers"] = ProvidersToJson(providers);
    // HC-07:providers 段提交统一走 FD-04 阶段原子写(此前是裸 ofstream
    // 截断写,断电/盘满会留半截文件)。换名前失败 = 未提交,盘面原样;
    // 换名后父目录刷盘失败,盘面已是新内容——按成功回执如实分档,调用方
    // 照常发布内存,不得当未写盘回滚。
    const auto written = WriteConfigObjectAtomicPhased(file_path, *root);
    if (!written.has_value()) {
        const platform::AtomicWriteError& error = written.error();
        if (error.outcome == platform::WriteOutcome::CommittedDurabilityUnconfirmed) {
            return ProviderCommitReceipt{platform::WriteOutcome::CommittedDurabilityUnconfirmed, file_path};
        }
        return std::unexpected("配置文件 " + file_path + " 写失败(" + error.code + "): " + error.message);
    }
    return ProviderCommitReceipt{written->outcome, file_path};
}

std::expected<void, std::string> UpdateActiveProviderInConfigFile(const std::string& file_path,
                                                                    const std::string& name) {
    if (name.empty()) {
        return std::unexpected("active_provider 不能为空");
    }
    return UpdateStringFieldInConfigFile(file_path, "active_provider", name);
}

std::expected<void, std::string> SetTelemetryFeatureInConfigFile(const std::string& file_path,
                                                                 bool enabled) {
    // /telemetry enable|disable config(端云协同可观测单 T2,§24.2):只写
    // features.telemetry 这一枚布尔,其余字段(哪怕是 FileConfig 不认得的)
    // 原样保留。文件不在也能写(ReadConfigObjectForUpdate 回空 object)。
    auto root = ReadConfigObjectForUpdate(file_path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    if (!root->contains("features") || !(*root)["features"].is_object()) {
        (*root)["features"] = nlohmann::json::object();
    }
    (*root)["features"]["telemetry"] = enabled;
    return WriteConfigObject(file_path, *root);
}

std::expected<std::string, std::string> SetActiveProviderInGlobalConfig(const std::string& name) {
    if (name.empty()) {
        return std::unexpected("active_provider 不能为空");
    }
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法记住当前 provider");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    (*root)["active_provider"] = name;
    const auto written = WriteConfigObject(path, *root);
    if (!written.has_value()) {
        return std::unexpected(written.error());
    }
    return path;
}

std::expected<ProviderCommitReceipt, std::string> AddProviderToGlobalConfig(const ProviderConfig& provider) {
    const auto valid = ValidateProviderConfig(provider);
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法保存 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (FindProvider(*providers, provider.name) != nullptr) {
        return std::unexpected("provider 已存在: " + provider.name);
    }
    providers->push_back(provider);
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ProviderCommitReceipt, std::string> RemoveProviderFromGlobalConfig(const std::string& name) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    auto it = std::find_if(providers->begin(), providers->end(), [&](const ProviderConfig& provider) {
        return provider.name == name;
    });
    if (it == providers->end()) {
        return std::unexpected("provider 不存在: " + name);
    }
    providers->erase(it);
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ProviderCommitReceipt, std::string> SetProviderNativeWebSearchInGlobalConfig(
    const std::string& name, bool enabled) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (!SetProviderNativeWebSearch(*providers, name, enabled)) {
        return std::unexpected("provider 不存在: " + name);
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ProviderCommitReceipt, std::string> SetProviderPromptCachingInGlobalConfig(
    const std::string& name, bool enabled) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (!SetProviderPromptCaching(*providers, name, enabled)) {
        return std::unexpected("provider 不存在: " + name);
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ProviderCommitReceipt, std::string> SetProviderExtraBodyInGlobalConfig(
    const std::string& name, const nlohmann::json& body) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (!SetProviderExtraBody(*providers, name, body)) {
        return std::unexpected("provider 不存在: " + name);
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ProviderCommitReceipt, std::string> SetProviderStreamUsageInGlobalConfig(
    const std::string& name, bool enabled) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (!SetProviderStreamUsage(*providers, name, enabled)) {
        return std::unexpected("provider 不存在: " + name);
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ProviderCommitReceipt, std::string> SetProviderExtraHeaderInGlobalConfig(
    const std::string& name, const std::string& header_name, const std::string& value) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (!SetProviderExtraHeader(*providers, name, header_name, value)) {
        return std::unexpected("provider 不存在: " + name);
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ProviderCommitReceipt, std::string> SetProviderUserAgentInGlobalConfig(
    const std::string& name, const std::string& user_agent) {
    if (const auto ua_valid = ValidateUserAgentValue(user_agent); !ua_valid.has_value()) {
        return std::unexpected(ua_valid.error());
    }
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (!SetProviderUserAgent(*providers, name, user_agent)) {
        return std::unexpected("provider 不存在: " + name);
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

namespace {

// /provider set auth 家族共用的底子:读全局配置 -> 找到 name 那条 -> mutate
// 改字段 -> 校验(半截配置不落盘) -> 原样写回。找不到名字、校验不过都
// 报错、不碰文件。
std::expected<ProviderCommitReceipt, std::string> MutateProviderInGlobalConfig(
    const std::string& name, const std::function<void(ProviderConfig&)>& mutate) {
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    const ProviderConfig* target = FindProvider(*providers, name);
    if (target == nullptr) {
        return std::unexpected("provider 不存在: " + name);
    }
    ProviderConfig& mutable_target = (*providers)[static_cast<std::size_t>(target - providers->data())];
    mutate(mutable_target);
    const auto valid = ValidateProviderConfig(mutable_target);
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

}  // namespace

std::expected<ProviderCommitReceipt, std::string> SetProviderAuthModeInGlobalConfig(
    const std::string& name, ProviderAuthMode mode) {
    return MutateProviderInGlobalConfig(name, [mode](ProviderConfig& provider) {
        provider.auth = mode;
        // 换成 none 顺带把空 key_env 收干净:变量名这会儿没用了,落盘不
        // 写这个键(ProvidersToJson 只在非空时落)。
        if (mode == ProviderAuthMode::None) {
            provider.key_env.clear();
        }
    });
}

std::expected<ProviderCommitReceipt, std::string> SetProviderAuthEnvInGlobalConfig(
    const std::string& name, const std::string& key_env) {
    return MutateProviderInGlobalConfig(name, [&key_env](ProviderConfig& provider) {
        provider.auth = ProviderAuthMode::Env;
        provider.key_env = key_env;
    });
}

std::expected<ProviderCommitReceipt, std::string> SetProviderAuthInlineInGlobalConfig(
    const std::string& name, const std::string& api_key) {
    return MutateProviderInGlobalConfig(name, [&api_key](ProviderConfig& provider) {
        provider.auth = ProviderAuthMode::Inline;
        provider.api_key = api_key;
    });
}

std::expected<ProviderCommitReceipt, std::string> ReplaceProviderInGlobalConfig(
    const std::string& name, const ProviderConfig& provider) {
    if (provider.name != name) {
        return std::unexpected("edit 不支持改名(新名字 " + provider.name + " != " + name +
                               ");要换名字,先删了再添。");
    }
    const auto valid = ValidateProviderConfig(provider);
    if (!valid.has_value()) {
        return std::unexpected(valid.error());
    }
    // 走 AddProviderToGlobalConfig 同一条路子:整份读进来,替换那一条,整份
    // 写回去——UpdateProvidersInConfigFile 里的校验(重名/条目合法)照兜底。
    const auto config_path = GlobalConfigFilePath();
    if (!config_path.has_value()) {
        return std::unexpected("找不到用户主目录,也没设 LUBANCODE_HOME,没法更新 provider 配置");
    }
    const std::string path = *config_path;
    auto root = ReadConfigObjectForUpdate(path);
    if (!root.has_value()) {
        return std::unexpected(root.error());
    }
    auto providers = ProvidersInConfigObject(*root, path);
    if (!providers.has_value()) {
        return std::unexpected(providers.error());
    }
    if (!ReplaceProvider(*providers, name, provider)) {
        return std::unexpected("provider 不存在: " + name);
    }
    return UpdateProvidersInConfigFile(path, *providers);
}

std::expected<ConfigResult, std::string> LoadFromEnv() {
    LubancodeEnvValues lubancode_env;
    lubancode_env.luban_base_url = GetEnv("LUBAN_BASE_URL");
    lubancode_env.luban_api_key = GetEnv("LUBAN_API_KEY");
    lubancode_env.luban_model = GetEnv("LUBAN_MODEL");
    lubancode_env.luban_user_agent = GetEnv("LUBAN_USER_AGENT");
    lubancode_env.wire = GetEnv("LUBANCODE_WIRE");
    lubancode_env.base_url = GetEnv("LUBANCODE_BASE_URL");
    lubancode_env.api_key = GetEnv("LUBANCODE_API_KEY");
    lubancode_env.model = GetEnv("LUBANCODE_MODEL");
    lubancode_env.user_agent = GetEnv("LUBANCODE_USER_AGENT");
    lubancode_env.theme = GetEnv("LUBANCODE_THEME");
    lubancode_env.language = GetEnv("LUBANCODE_LANG");
    lubancode_env.system_prompt_file = GetEnv("LUBANCODE_SYSTEM_PROMPT_FILE");
    lubancode_env.context_window = GetEnv("LUBANCODE_CONTEXT_WINDOW");
    lubancode_env.compact_model = GetEnv("LUBANCODE_COMPACT_MODEL");
    // 三角色 shorthand 的环境变量(设了空串 = 没设,归一交给 GetEnv 的
    // optional 语义:空串给 nullopt)。高级 model_roles 段没有环境变量这
    // 一级——跨 provider 路由值得落盘成一份可查的配置,不藏在 shell 里。
    lubancode_env.normal_model = GetEnv("LUBANCODE_NORMAL_MODEL");
    lubancode_env.cheap_model = GetEnv("LUBANCODE_CHEAP_MODEL");
    lubancode_env.lao_model = GetEnv("LUBANCODE_LAO_MODEL");
    lubancode_env.think = GetEnv("LUBANCODE_THINK");
    lubancode_env.soul = GetEnv("LUBANCODE_SOUL");
    if (const auto raw = GetEnv("LUBANCODE_HISTORY_IMAGE_POLICY"); raw.has_value()) {
        std::string policy = *raw;
        for (char& ch : policy) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        if (policy == "always" || policy == "recent" || policy == "current" || policy == "adaptive") {
            lubancode_env.history_image_policy = policy;
        }
    }
    if (const auto raw = GetEnv("LUBANCODE_HISTORY_IMAGE_RECENT_TURNS"); raw.has_value()) {
        try {
            const long long turns = std::stoll(*raw);
            if (turns >= 1 && turns <= kMaxHistoryImageRecentTurns) {
                lubancode_env.history_image_recent_turns = static_cast<int>(turns);
            }
        } catch (...) {
        }
    }
    if (const auto raw = GetEnv("LUBANCODE_MAX_CONTEXT"); raw.has_value()) {
        // 已死变量(字节轴裁剪拆除):读进来只为给 MergeConfig 打弃用提示
        // 留记号,值不参与合并;解析失败当没设置,不报错。
        try {
            const long long parsed = std::stoll(*raw);
            if (parsed > 0) {
                lubancode_env.max_context_chars = static_cast<std::size_t>(parsed);
            }
        } catch (...) {
            // 不是合法数字:当没设置处理,不报错。
        }
    }
    // 步数上限双读(命名规范第二批):新名 LUBANCODE_MAX_STEPS_PER_TURN
    // 优先,旧名 LUBANCODE_MAX_TURNS 兼容;同现取舍与提示在 MergeConfig 判定。
    for (const char* name : {"LUBANCODE_MAX_STEPS_PER_TURN", "LUBANCODE_MAX_TURNS"}) {
        const auto raw = GetEnv(name);
        if (!raw.has_value()) {
            continue;
        }
        try {
            const long long parsed = std::stoll(*raw);
            if (parsed < 0) {
                continue;  // 负数:当没设置处理,往下一级找,不报错。
            }
            if (std::string(name) == "LUBANCODE_MAX_STEPS_PER_TURN") {
                lubancode_env.max_steps_per_turn = static_cast<int>(parsed);
            } else {
                lubancode_env.max_turns = static_cast<int>(parsed);  // 0 是合法值(显式无上限)
            }
        } catch (...) {
            // 不是合法数字:同样当没设置处理,不报错。
        }
    }

    const auto loaded = LoadFileConfigs();
    if (!loaded.has_value()) {
        return std::unexpected(loaded.error());
    }

    auto merged = MergeConfig(lubancode_env, loaded->project, loaded->global);
    if (merged.has_value()) {
        ApplyConfiguredActiveProvider(*merged);
        if (loaded->project.has_value()) {
            merged->project_config_file_path = loaded->project->source_path;
        }
        if (loaded->global.has_value()) {
            merged->global_config_file_path = loaded->global->source_path;
        }
        // 写回优先目标:项目级在就写项目级,否则写全局(都没有就空)。
        merged->config_file_path = merged->project_config_file_path.has_value()
                                       ? merged->project_config_file_path
                                       : merged->global_config_file_path;
        merged->migration_notice = loaded->migration_notice;
    }
    return merged;
}

std::expected<std::string, std::string> ReadSystemPromptFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return std::unexpected("--system-prompt 指定的文件打不开: " + path + "(检查路径和读权限)");
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    std::string content = buffer.str();
    if (content.empty()) {
        return std::unexpected("--system-prompt 指定的文件是空的: " + path);
    }
    return content;
}

}  // namespace lubancode::config
