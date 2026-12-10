#include "app/harness_spec.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hooks/hash.hpp"
#include "trajectory/canonical_json.hpp"

namespace lubancode::app {
namespace {

std::string TrimAscii(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

// 按逗号切分,过滤全空白段吗?不静默吞空段:"a,,b" 或空串报语法错,防命令行拼接漏参。
std::expected<std::vector<std::string>, std::string> SplitCommaTokens(std::string_view raw,
                                                                       std::string_view flag_label) {
    const std::string trimmed_whole = TrimAscii(raw);
    if (trimmed_whole.empty()) {
        return std::unexpected(std::string(flag_label) + " 不能为空");
    }
    std::vector<std::string> tokens;
    std::size_t start = 0;
    while (start <= trimmed_whole.size()) {
        const std::size_t comma = trimmed_whole.find(',', start);
        const std::string_view slice = comma == std::string::npos
                                           ? std::string_view(trimmed_whole).substr(start)
                                           : std::string_view(trimmed_whole).substr(start, comma - start);
        std::string token = TrimAscii(slice);
        if (token.empty()) {
            return std::unexpected(std::string(flag_label) + " 含空项: \"" + std::string(raw) + "\"");
        }
        tokens.push_back(std::move(token));
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return tokens;
}

const std::set<std::string_view>& KnownBuiltinTools() {
    static const std::set<std::string_view> kTools = {
        "read_file",
        "write_file",
        "edit_file",
        "undo_file_edit",
        "run_command",
        "background_output",
        "stop_background",
        "terminal",
        "search",
        "todo_write",
        "skill",
        "web_fetch",
        "web_search",
        "lsp",
        "agent",
        "agent_message",
        "agent_watch",
        "memory_save",
        "tool_search",
        "tool_invoke",
        "programmatic_tool_calling",
        "ask_user",
        "worktree",
        "goal_checkpoint",
        "loop_control",
        "list_sessions",
        "send_session_message",
        "job_get",
        "job_wait",
        "job_cancel",
    };
    return kTools;
}

// 某工具归哪枚特性总闸管(空 = 核心基础/宿主内置工具,无独立特性总闸)。
std::string_view RequiredFeatureForTool(std::string_view tool_name) {
    if (tool_name == "todo_write") {
        return "todo";
    }
    if (tool_name == "skill") {
        return "skills";
    }
    if (tool_name == "web_fetch" || tool_name == "web_search") {
        return "web";
    }
    if (tool_name == "lsp") {
        return "lsp";
    }
    if (tool_name == "agent" || tool_name == "agent_message" || tool_name == "agent_watch") {
        return "subagent";
    }
    if (tool_name == "memory_save") {
        return "memory";
    }
    if (tool_name == "tool_search" || tool_name == "tool_invoke") {
        return "tool_search";
    }
    if (tool_name == "programmatic_tool_calling") {
        return "ptc";
    }
    if (tool_name == "goal_checkpoint") {
        return "goal_verify";
    }
    if (tool_name.rfind("mcp__", 0) == 0 || tool_name.rfind("mcp:", 0) == 0) {
        return "mcp";
    }
    if (tool_name.rfind("plugin__", 0) == 0) {
        return "plugins";
    }
    return {};
}

bool GetFeatureFlag(const HarnessFeatures& features, std::string_view canonical_name) {
    if (canonical_name == "hermetic") return features.hermetic;
    if (canonical_name == "project_docs") return features.project_docs;
    if (canonical_name == "todo") return features.todo;
    if (canonical_name == "view_fold") return features.view_fold;
    if (canonical_name == "compact") return features.compact;
    if (canonical_name == "goal_verify") return features.goal_verify;
    if (canonical_name == "skills") return features.skills;
    if (canonical_name == "memory") return features.memory;
    if (canonical_name == "lsp") return features.lsp;
    if (canonical_name == "mcp") return features.mcp;
    if (canonical_name == "plugins") return features.plugins;
    if (canonical_name == "web") return features.web;
    if (canonical_name == "subagent") return features.subagent;
    if (canonical_name == "tool_search") return features.tool_search;
    if (canonical_name == "ptc") return features.ptc;
    return false;
}

void SetFeatureFlag(HarnessFeatures& features, std::string_view canonical_name, bool enabled) {
    if (canonical_name == "hermetic") {
        features.hermetic = enabled;
    } else if (canonical_name == "project_docs") {
        features.project_docs = enabled;
    } else if (canonical_name == "todo") {
        features.todo = enabled;
    } else if (canonical_name == "view_fold") {
        features.view_fold = enabled;
    } else if (canonical_name == "compact") {
        features.compact = enabled;
    } else if (canonical_name == "goal_verify") {
        features.goal_verify = enabled;
    } else if (canonical_name == "skills") {
        features.skills = enabled;
    } else if (canonical_name == "memory") {
        features.memory = enabled;
    } else if (canonical_name == "lsp") {
        features.lsp = enabled;
    } else if (canonical_name == "mcp") {
        features.mcp = enabled;
    } else if (canonical_name == "plugins") {
        features.plugins = enabled;
    } else if (canonical_name == "web") {
        features.web = enabled;
    } else if (canonical_name == "subagent") {
        features.subagent = enabled;
    } else if (canonical_name == "tool_search") {
        features.tool_search = enabled;
    } else if (canonical_name == "ptc") {
        features.ptc = enabled;
    }
}

// 当处于带 tool_allowlist 的预设(如 minimal/standard)且用户通过 +<feature> 打开某域时,
// 把该域对应的内置工具同步放进 allowlist(否则 +todo / +skills / +subagent 还要再敲一遍
// --harness-tools,违背单变量消融直觉);-<feature> 则由 RequiredFeatureForTool 总闸直接拦住。
void SyncAllowlistForEnabledFeature(HarnessSpec& spec, std::string_view canonical_feature) {
    if (!spec.tool_allowlist.has_value()) {
        return;
    }
    auto& allow = *spec.tool_allowlist;
    if (canonical_feature == "todo") {
        allow.insert("todo_write");
    } else if (canonical_feature == "skills") {
        allow.insert("skill");
    } else if (canonical_feature == "web") {
        allow.insert("web_fetch");
        allow.insert("web_search");
    } else if (canonical_feature == "lsp") {
        allow.insert("lsp");
    } else if (canonical_feature == "subagent") {
        allow.insert("agent");
        allow.insert("agent_message");
        allow.insert("agent_watch");
    } else if (canonical_feature == "memory") {
        allow.insert("memory_save");
    } else if (canonical_feature == "tool_search") {
        allow.insert("tool_search");
        allow.insert("tool_invoke");
    } else if (canonical_feature == "ptc") {
        allow.insert("programmatic_tool_calling");
    } else if (canonical_feature == "goal_verify") {
        allow.insert("goal_checkpoint");
    }
}

std::string FormatSupportedFeaturesList() {
    std::string out;
    const auto& names = AllCanonicalHarnessFeatureNames();
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        out += names[i];
    }
    return out;
}

std::expected<void, std::string> ApplyFeatureSpec(HarnessSpec& spec, std::string_view raw_spec,
                                                  std::string_view source_label) {
    const auto tokens = SplitCommaTokens(raw_spec, source_label);
    if (!tokens.has_value()) {
        return std::unexpected(tokens.error());
    }
    for (const std::string& token : *tokens) {
        if (token.size() < 2 || (token[0] != '+' && token[0] != '-')) {
            return std::unexpected(std::string(source_label) + " 项 \"" + token +
                                   "\" 须以 '+' 或 '-' 开头(如 +compact,-subagent)");
        }
        const bool enable = token[0] == '+';
        const std::string_view raw_name = std::string_view(token).substr(1);
        const auto canonical = CanonicalHarnessFeatureName(raw_name);
        if (!canonical.has_value()) {
            return std::unexpected(std::string(source_label) + " 认不得特性 \"" + std::string(raw_name) +
                                   "\":支持 " + FormatSupportedFeaturesList());
        }
        SetFeatureFlag(spec.features, *canonical, enable);
        if (enable) {
            SyncAllowlistForEnabledFeature(spec, *canonical);
        }
        spec.applied_feature_deltas.push_back((enable ? "+" : "-") + std::string(*canonical));
    }
    return {};
}

std::expected<void, std::string> ApplyToolSpec(HarnessSpec& spec, std::string_view raw_spec,
                                               std::string_view source_label,
                                               std::set<std::string>* explicitly_added_tools) {
    const auto tokens = SplitCommaTokens(raw_spec, source_label);
    if (!tokens.has_value()) {
        return std::unexpected(tokens.error());
    }
    bool saw_signed = false;
    bool saw_unsigned = false;
    for (const std::string& token : *tokens) {
        if (token[0] == '+' || token[0] == '-') {
            saw_signed = true;
        } else {
            saw_unsigned = true;
        }
    }
    if (saw_signed && saw_unsigned) {
        return std::unexpected(std::string(source_label) +
                               " 同一参数内不能混用精确白名单与 +/- 增减写法: \"" + std::string(raw_spec) + "\"");
    }

    if (saw_unsigned) {
        std::set<std::string> exact_allow;
        for (const std::string& name : *tokens) {
            if (!IsRecognizedHarnessToolName(name)) {
                return std::unexpected(std::string(source_label) + " 认不得工具名 \"" + name + "\"");
            }
            exact_allow.insert(name);
        }
        spec.tool_denylist.clear();
        explicitly_added_tools->clear();
        for (const std::string& name : *tokens) {
            explicitly_added_tools->insert(name);
            spec.applied_tool_deltas.push_back("=" + name);
        }
        spec.tool_allowlist = std::move(exact_allow);
        return {};
    }

    for (const std::string& token : *tokens) {
        if (token.size() < 2) {
            return std::unexpected(std::string(source_label) + " 工具项过短: \"" + token + "\"");
        }
        const bool add = token[0] == '+';
        const std::string name = token.substr(1);
        if (!IsRecognizedHarnessToolName(name)) {
            return std::unexpected(std::string(source_label) + " 认不得工具名 \"" + name + "\"");
        }
        if (add) {
            if (spec.tool_allowlist.has_value()) {
                spec.tool_allowlist->insert(name);
            }
            spec.tool_denylist.erase(name);
            explicitly_added_tools->insert(name);
            spec.applied_tool_deltas.push_back("+" + name);
        } else {
            if (spec.tool_allowlist.has_value()) {
                spec.tool_allowlist->erase(name);
            }
            spec.tool_denylist.insert(name);
            explicitly_added_tools->erase(name);
            spec.applied_tool_deltas.push_back("-" + name);
        }
    }
    return {};
}

}  // namespace

const char* HarnessPresetName(HarnessPreset preset) {
    switch (preset) {
        case HarnessPreset::Minimal:
            return "minimal";
        case HarnessPreset::Standard:
            return "standard";
        case HarnessPreset::Full:
            return "full";
    }
    return "full";
}

std::optional<HarnessPreset> ParseHarnessPreset(std::string_view text) {
    const std::string trimmed = TrimAscii(text);
    if (trimmed == "minimal") {
        return HarnessPreset::Minimal;
    }
    if (trimmed == "standard") {
        return HarnessPreset::Standard;
    }
    if (trimmed == "full") {
        return HarnessPreset::Full;
    }
    return std::nullopt;
}

const std::vector<std::string_view>& AllCanonicalHarnessFeatureNames() {
    static const std::vector<std::string_view> kNames = {
        "compact",
        "goal_verify",
        "hermetic",
        "lsp",
        "mcp",
        "memory",
        "plugins",
        "project_docs",
        "ptc",
        "skills",
        "subagent",
        "todo",
        "tool_search",
        "view_fold",
        "web",
    };
    return kNames;
}

std::optional<std::string_view> CanonicalHarnessFeatureName(std::string_view raw) {
    const std::string trimmed = TrimAscii(raw);
    if (trimmed == "hermetic") return "hermetic";
    if (trimmed == "project_docs" || trimmed == "agents_md") return "project_docs";
    if (trimmed == "todo") return "todo";
    if (trimmed == "view_fold" || trimmed == "structural_compact") return "view_fold";
    if (trimmed == "compact") return "compact";
    if (trimmed == "goal_verify" || trimmed == "verify_nudge" || trimmed == "goal") return "goal_verify";
    if (trimmed == "skills" || trimmed == "skill") return "skills";
    if (trimmed == "memory") return "memory";
    if (trimmed == "lsp") return "lsp";
    if (trimmed == "mcp") return "mcp";
    if (trimmed == "plugins" || trimmed == "plugin") return "plugins";
    if (trimmed == "web") return "web";
    if (trimmed == "subagent" || trimmed == "subagents") return "subagent";
    if (trimmed == "tool_search") return "tool_search";
    if (trimmed == "ptc") return "ptc";
    return std::nullopt;
}

bool IsRecognizedHarnessToolName(std::string_view name) {
    if (name.empty()) {
        return false;
    }
    if (KnownBuiltinTools().count(name) > 0) {
        return true;
    }
    if (name.rfind("mcp__", 0) == 0 && name.size() > 5) {
        return name.find("__", 5) != std::string_view::npos;
    }
    if (name.rfind("plugin__", 0) == 0 && name.size() > 8) {
        return name.find("__", 8) != std::string_view::npos;
    }
    return false;
}

HarnessSpec MakeHarnessSpecForPreset(HarnessPreset preset) {
    HarnessSpec spec;
    spec.configured = true;
    spec.preset = preset;
    // 显式选档默认开启 hermetic:屏蔽宿主机 ~/.lubancode 个人定制污染,控制跨机评测变量。
    spec.features.hermetic = true;

    switch (preset) {
        case HarnessPreset::Minimal:
            spec.prompt_profile = "minimal";
            spec.minimal_host_framing = true;
            spec.features.project_docs = false;
            spec.features.todo = false;
            spec.features.view_fold = false;
            spec.features.compact = false;
            spec.features.goal_verify = false;
            spec.features.skills = false;
            spec.features.memory = false;
            spec.features.lsp = false;
            spec.features.mcp = false;
            spec.features.plugins = false;
            spec.features.web = false;
            spec.features.subagent = false;
            spec.features.tool_search = false;
            spec.features.ptc = false;
            spec.tool_allowlist = std::set<std::string>{
                "read_file",
                "write_file",
                "edit_file",
                "run_command",
            };
            break;

        case HarnessPreset::Standard:
            spec.prompt_profile.clear();
            spec.minimal_host_framing = false;
            spec.features.project_docs = true;
            spec.features.todo = true;
            spec.features.view_fold = true;
            spec.features.compact = true;
            spec.features.goal_verify = true;
            spec.features.skills = false;
            spec.features.memory = false;
            spec.features.lsp = false;
            spec.features.mcp = false;
            spec.features.plugins = false;
            spec.features.web = false;
            spec.features.subagent = false;
            spec.features.tool_search = false;
            spec.features.ptc = false;
            spec.tool_allowlist = std::set<std::string>{
                "read_file",
                "write_file",
                "edit_file",
                "undo_file_edit",
                "run_command",
                "background_output",
                "stop_background",
                "terminal",
                "search",
                "todo_write",
                "goal_checkpoint",
                "ask_user",
                "worktree",
            };
            break;

        case HarnessPreset::Full:
            spec.prompt_profile.clear();
            spec.minimal_host_framing = false;
            // full 档全部正交特性默认开启,无内置工具白名单限制。
            spec.tool_allowlist = std::nullopt;
            break;
    }
    return spec;
}

bool HarnessSpec::AllowsTool(std::string_view tool_name) const {
    if (!configured) {
        return true;
    }
    const std::string key(tool_name);
    if (tool_denylist.count(key) > 0) {
        return false;
    }
    const std::string_view required_feature = RequiredFeatureForTool(tool_name);
    if (!required_feature.empty() && !GetFeatureFlag(features, required_feature)) {
        return false;
    }
    // MCP / Plugin 扩展工具由各自特性总闸控制;若用户显式给了精确白名单且名单里含非扩展或扩展名,
    // 对于 mcp__/plugin__ 只在名单存在时看是否显式被列或该域由 +mcp/+plugins 打开。
    if (tool_allowlist.has_value()) {
        if ((tool_name.rfind("mcp__", 0) == 0 && features.mcp) ||
            (tool_name.rfind("plugin__", 0) == 0 && features.plugins)) {
            // 若 allowlist 中未专门点名任何同前缀扩展工具,说明用户是在 minimal/standard 上
            // 通过 +mcp / +plugins 打开了整域扩展,应放行该域全部工具;若显式点名了具体 mcp__/plugin__,
            // 则按精确名单过滤。
            const std::string_view prefix = tool_name.rfind("mcp__", 0) == 0 ? "mcp__" : "plugin__";
            bool has_specific_prefix_entries = false;
            for (const std::string& allowed : *tool_allowlist) {
                if (allowed.rfind(prefix, 0) == 0) {
                    has_specific_prefix_entries = true;
                    break;
                }
            }
            if (!has_specific_prefix_entries) {
                return true;
            }
        }
        return tool_allowlist->count(key) > 0;
    }
    return true;
}

nlohmann::json HarnessSpec::ToJson() const {
    nlohmann::json features_json = {
        {"compact", features.compact},
        {"goal_verify", features.goal_verify},
        {"hermetic", features.hermetic},
        {"lsp", features.lsp},
        {"mcp", features.mcp},
        {"memory", features.memory},
        {"plugins", features.plugins},
        {"project_docs", features.project_docs},
        {"ptc", features.ptc},
        {"skills", features.skills},
        {"subagent", features.subagent},
        {"todo", features.todo},
        {"tool_search", features.tool_search},
        {"view_fold", features.view_fold},
        {"web", features.web},
    };

    nlohmann::json out = {
        {"configured", configured},
        {"preset", HarnessPresetName(preset)},
        {"prompt_profile", prompt_profile.empty() ? "default" : prompt_profile},
        {"minimal_host_framing", minimal_host_framing},
        {"features", std::move(features_json)},
        {"feature_deltas", applied_feature_deltas},
        {"tool_deltas", applied_tool_deltas},
    };
    if (tool_allowlist.has_value()) {
        out["tool_allowlist"] = *tool_allowlist;
    } else {
        out["tool_allowlist"] = nullptr;
    }
    out["tool_denylist"] = tool_denylist;
    return out;
}

std::string HarnessSpec::SpecSha256() const {
    nlohmann::json canonical_material = ToJson();
    // 指纹只钉最终生效规格(preset + prompt_profile + features + allow/deny),不随写法次序抖动:
    // "+a,+b" 与 "+b,+a" 只要落到同一份有效 Harness,spec_sha256 就应当一致,方便消融聚合对账。
    canonical_material.erase("feature_deltas");
    canonical_material.erase("tool_deltas");
    if (const auto dumped = trajectory::CanonicalJsonDump(canonical_material); dumped.has_value()) {
        return hooks::Sha256Hex(*dumped);
    }
    return hooks::Sha256Hex(canonical_material.dump());
}

std::expected<HarnessSpec, std::string> ResolveHarnessSpec(const HarnessResolveInput& input) {
    if (input.cli_hermetic && input.cli_no_hermetic) {
        return std::unexpected("--hermetic 与 --no-hermetic 不能同时指定");
    }

    const bool has_env_profile = input.env_profile.has_value() && !TrimAscii(*input.env_profile).empty();
    const bool has_env_features = input.env_features.has_value() && !TrimAscii(*input.env_features).empty();
    const bool has_env_tools = input.env_tools.has_value() && !TrimAscii(*input.env_tools).empty();
    const bool any_configured = input.cli_profile.has_value() || !input.cli_feature_specs.empty() ||
                                !input.cli_tool_specs.empty() || input.cli_hermetic ||
                                input.cli_no_hermetic || has_env_profile || has_env_features ||
                                has_env_tools;

    if (!any_configured) {
        return HarnessSpec{};  // configured=false:日常全功能默认态,零改动
    }

    HarnessSpec spec;
    if (input.cli_profile.has_value()) {
        const auto preset = ParseHarnessPreset(*input.cli_profile);
        if (!preset.has_value()) {
            return std::unexpected("--harness-profile 认不得 \"" + *input.cli_profile +
                                   "\":只认 minimal、standard 或 full");
        }
        spec = MakeHarnessSpecForPreset(*preset);
    } else if (has_env_profile) {
        const auto preset = ParseHarnessPreset(*input.env_profile);
        if (!preset.has_value()) {
            return std::unexpected("LUBANCODE_HARNESS_PROFILE 认不得 \"" + *input.env_profile +
                                   "\":只认 minimal、standard 或 full");
        }
        spec = MakeHarnessSpecForPreset(*preset);
    } else {
        // 未选档但给了细粒度开关(如仅传 --harness-features -compact 或 --hermetic):
        // 在日常 full 基座上单点叠加;未显式要求 hermetic 时保持默认 false,只动用户点名的变量。
        spec.configured = true;
        spec.preset = HarnessPreset::Full;
        spec.features.hermetic = false;
    }

    if (has_env_features) {
        if (const auto applied =
                ApplyFeatureSpec(spec, *input.env_features, "LUBANCODE_HARNESS_FEATURES");
            !applied.has_value()) {
            return std::unexpected(applied.error());
        }
    }
    for (const std::string& raw_features : input.cli_feature_specs) {
        if (const auto applied = ApplyFeatureSpec(spec, raw_features, "--harness-features");
            !applied.has_value()) {
            return std::unexpected(applied.error());
        }
    }

    if (input.cli_hermetic) {
        spec.features.hermetic = true;
        spec.applied_feature_deltas.push_back("+hermetic");
    } else if (input.cli_no_hermetic) {
        spec.features.hermetic = false;
        spec.applied_feature_deltas.push_back("-hermetic");
    }

    std::set<std::string> explicitly_added_tools;
    if (has_env_tools) {
        if (const auto applied =
                ApplyToolSpec(spec, *input.env_tools, "LUBANCODE_HARNESS_TOOLS", &explicitly_added_tools);
            !applied.has_value()) {
            return std::unexpected(applied.error());
        }
    }
    for (const std::string& raw_tools : input.cli_tool_specs) {
        if (const auto applied =
                ApplyToolSpec(spec, raw_tools, "--harness-tools", &explicitly_added_tools);
            !applied.has_value()) {
            return std::unexpected(applied.error());
        }
    }

    // 依赖闭环校验:显式点名启用的工具不能被关闭的特性总闸静默掐死。
    for (const std::string& tool_name : explicitly_added_tools) {
        const std::string_view required_feature = RequiredFeatureForTool(tool_name);
        if (!required_feature.empty() && !GetFeatureFlag(spec.features, required_feature)) {
            return std::unexpected("--harness-tools 点名启用工具 \"" + tool_name +
                                   "\",但对应特性 \"" + std::string(required_feature) +
                                   "\" 当前处于关闭状态(请一并加上 --harness-features +" +
                                   std::string(required_feature) + ")");
        }
    }

    return spec;
}

}  // namespace lubancode::app
