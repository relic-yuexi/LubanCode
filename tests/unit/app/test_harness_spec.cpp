// 分层 Coding Harness 配置与正交消融开关单元测试:
//   1. HarnessSpec 三档预设(minimal / standard / full)、正交特性增减、工具白/黑名单、
//      依赖闭环校验、环境变量与 CLI 优先级、SpecSha256 顺序无关指纹;
//   2. ParseCliArgs 对 --harness-profile / --harness-features / --harness-tools /
//      --hermetic / --no-hermetic / --print-harness 及 BadHarness 的解析门禁;
//   3. ToolRuntime 装配期门控(minimal 仅挂四件基础原语,零扩展探测与挂接);
//   4. minimal Prompt Profile 与 minimal_host_framing 拼装纯度(不泄露未挂载工具说明,
//      不禁 run_command 跑 grep/rg,默认未开启时零字节偏移);
//   5. 轨迹环境快照 AttachHarnessSnapshot 与 ExportSessionHarnessV1 端到端投影。
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/prompt_assembler.hpp"
#include "api/backend.hpp"
#include "app/cli_options.hpp"
#include "app/harness_spec.hpp"
#include "app/session_stack.hpp"
#include "app/tool_runtime.hpp"
#include "cli/theme.hpp"
#include "config/config.hpp"
#include "runtime/id_authority.hpp"
#include "runtime/tool_trace_hub.hpp"
#include "trajectory/blob_store.hpp"
#include "trajectory/environment.hpp"
#include "trajectory/harness_exporter.hpp"
#include "trajectory/v3/writer.hpp"

namespace {

using namespace lubancode::app;

class StubBackend final : public lubancode::api::Backend {
public:
    std::expected<void, lubancode::api::Error> send_stream(
        const lubancode::api::Request& /*request*/,
        const std::function<void(const lubancode::api::StreamEvent&)>& /*on_event*/,
        const std::atomic<bool>* /*cancel*/) override {
        return {};
    }
};

class FixedV3Clock final : public lubancode::trajectory::v3::V3Clock {
public:
    std::int64_t WallMs() const override { return 1765320000000LL; }
};

struct TempDirGuard {
    std::filesystem::path path;

    explicit TempDirGuard(const char* tag) {
        path = std::filesystem::temp_directory_path() / ("lubancode-harness-spec-" + std::string(tag));
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }

    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::set<std::string> RegisteredToolNames(const lubancode::tools::ToolRegistry& registry) {
    std::set<std::string> names;
    for (const auto& tool : registry.All()) {
        names.insert(tool->name());
    }
    return names;
}

}  // namespace

TEST_CASE("HarnessSpec: 未配置默认态保持零偏移且全工具放行") {
    const auto resolved = ResolveHarnessSpec(HarnessResolveInput{});
    REQUIRE(resolved.has_value());
    CHECK_FALSE(resolved->configured);
    CHECK(resolved->preset == HarnessPreset::Full);
    CHECK(resolved->prompt_profile.empty());
    CHECK_FALSE(resolved->minimal_host_framing);
    CHECK_FALSE(resolved->features.hermetic);
    CHECK(resolved->AllowsTool("read_file"));
    CHECK(resolved->AllowsTool("write_file"));
    CHECK(resolved->AllowsTool("agent"));
    CHECK(resolved->AllowsTool("skill"));
    CHECK(resolved->AllowsTool("mcp__demo__echo"));
    CHECK(resolved->AllowsTool("plugin__demo__echo"));

    // 未配置时不往脱敏配置快照里多塞 harness 键,保既有轨迹形状零漂移。
    lubancode::tools::ToolRegistry empty_registry;
    nlohmann::json snapshot = nlohmann::json{{"language", "zh-CN"}};
    AttachHarnessSnapshot(snapshot, *resolved, empty_registry);
    CHECK_FALSE(snapshot.contains("harness"));
}

TEST_CASE("HarnessSpec: minimal 预设只开四件基础原语(含 write_file)且默认 hermetic") {
    HarnessResolveInput in;
    in.cli_profile = "minimal";
    const auto resolved = ResolveHarnessSpec(in);
    REQUIRE(resolved.has_value());
    const HarnessSpec& spec = *resolved;

    CHECK(spec.configured);
    CHECK(spec.preset == HarnessPreset::Minimal);
    CHECK(spec.prompt_profile == "minimal");
    CHECK(spec.minimal_host_framing);
    CHECK(spec.features.hermetic);
    CHECK_FALSE(spec.features.project_docs);
    CHECK_FALSE(spec.features.todo);
    CHECK_FALSE(spec.features.view_fold);
    CHECK_FALSE(spec.features.compact);
    CHECK_FALSE(spec.features.goal_verify);
    CHECK_FALSE(spec.features.skills);
    CHECK_FALSE(spec.features.memory);
    CHECK_FALSE(spec.features.lsp);
    CHECK_FALSE(spec.features.mcp);
    CHECK_FALSE(spec.features.plugins);
    CHECK_FALSE(spec.features.web);
    CHECK_FALSE(spec.features.subagent);
    CHECK_FALSE(spec.features.tool_search);
    CHECK_FALSE(spec.features.ptc);

    // 核心四件原语(edit_file 只改既有文件,新建文件须靠 write_file)。
    CHECK(spec.AllowsTool("read_file"));
    CHECK(spec.AllowsTool("write_file"));
    CHECK(spec.AllowsTool("edit_file"));
    CHECK(spec.AllowsTool("run_command"));

    // 其余内置与扩展工具一律关闭。
    CHECK_FALSE(spec.AllowsTool("search"));
    CHECK_FALSE(spec.AllowsTool("undo_file_edit"));
    CHECK_FALSE(spec.AllowsTool("todo_write"));
    CHECK_FALSE(spec.AllowsTool("skill"));
    CHECK_FALSE(spec.AllowsTool("agent"));
    CHECK_FALSE(spec.AllowsTool("agent_message"));
    CHECK_FALSE(spec.AllowsTool("agent_watch"));
    CHECK_FALSE(spec.AllowsTool("web_fetch"));
    CHECK_FALSE(spec.AllowsTool("web_search"));
    CHECK_FALSE(spec.AllowsTool("lsp"));
    CHECK_FALSE(spec.AllowsTool("memory_save"));
    CHECK_FALSE(spec.AllowsTool("tool_search"));
    CHECK_FALSE(spec.AllowsTool("programmatic_tool_calling"));
    CHECK_FALSE(spec.AllowsTool("mcp__fs__read"));
    CHECK_FALSE(spec.AllowsTool("plugin__calc__add"));
}

TEST_CASE("HarnessSpec: standard 与 full 预设分层边界清晰") {
    const HarnessSpec standard = MakeHarnessSpecForPreset(HarnessPreset::Standard);
    CHECK(standard.configured);
    CHECK(standard.features.hermetic);
    CHECK(standard.features.project_docs);
    CHECK(standard.features.todo);
    CHECK(standard.features.view_fold);
    CHECK(standard.features.compact);
    CHECK(standard.features.goal_verify);
    CHECK_FALSE(standard.features.skills);
    CHECK_FALSE(standard.features.memory);
    CHECK_FALSE(standard.features.lsp);
    CHECK_FALSE(standard.features.mcp);
    CHECK_FALSE(standard.features.plugins);
    CHECK_FALSE(standard.features.web);
    CHECK_FALSE(standard.features.subagent);
    CHECK_FALSE(standard.features.tool_search);
    CHECK_FALSE(standard.features.ptc);

    CHECK(standard.AllowsTool("read_file"));
    CHECK(standard.AllowsTool("write_file"));
    CHECK(standard.AllowsTool("edit_file"));
    CHECK(standard.AllowsTool("undo_file_edit"));
    CHECK(standard.AllowsTool("run_command"));
    CHECK(standard.AllowsTool("search"));
    CHECK(standard.AllowsTool("todo_write"));
    CHECK(standard.AllowsTool("background_output"));
    CHECK(standard.AllowsTool("stop_background"));
    CHECK(standard.AllowsTool("goal_checkpoint"));
    CHECK_FALSE(standard.AllowsTool("agent"));
    CHECK_FALSE(standard.AllowsTool("skill"));
    CHECK_FALSE(standard.AllowsTool("web_fetch"));
    CHECK_FALSE(standard.AllowsTool("lsp"));
    CHECK_FALSE(standard.AllowsTool("mcp__srv__tool"));

    const HarnessSpec full = MakeHarnessSpecForPreset(HarnessPreset::Full);
    CHECK(full.configured);
    CHECK(full.features.hermetic);
    CHECK(full.features.skills);
    CHECK(full.features.memory);
    CHECK(full.features.lsp);
    CHECK(full.features.mcp);
    CHECK(full.features.plugins);
    CHECK(full.features.web);
    CHECK(full.features.subagent);
    CHECK(full.features.tool_search);
    CHECK(full.features.ptc);
    CHECK_FALSE(full.tool_allowlist.has_value());
    CHECK(full.AllowsTool("agent"));
    CHECK(full.AllowsTool("skill"));
    CHECK(full.AllowsTool("mcp__srv__tool"));
    CHECK(full.AllowsTool("plugin__pkg__tool"));
}

TEST_CASE("HarnessSpec: 正交特性增减、别名归一、白名单自动联动与环境变量优先级") {
    // 1) 在 minimal 上单开 +todo,+skills,+subagents,+mcp:对应域工具自动放行。
    {
        HarnessResolveInput in;
        in.cli_profile = "minimal";
        in.cli_feature_specs = {"+todo,+skill", "+subagents,+structural_compact,+agents_md,+mcp"};
        const auto resolved = ResolveHarnessSpec(in);
        REQUIRE(resolved.has_value());
        CHECK(resolved->features.todo);
        CHECK(resolved->features.skills);
        CHECK(resolved->features.subagent);
        CHECK(resolved->features.view_fold);
        CHECK(resolved->features.project_docs);
        CHECK(resolved->features.mcp);
        CHECK(resolved->AllowsTool("todo_write"));
        CHECK(resolved->AllowsTool("skill"));
        CHECK(resolved->AllowsTool("agent"));
        CHECK(resolved->AllowsTool("agent_message"));
        CHECK(resolved->AllowsTool("agent_watch"));
        CHECK(resolved->AllowsTool("mcp__git__status"));
        CHECK_FALSE(resolved->AllowsTool("web_fetch"));
    }

    // 2) 在 full 上单减 -compact,-subagent,-verify_nudge:其余保持全开。
    {
        HarnessResolveInput in;
        in.cli_profile = "full";
        in.cli_feature_specs = {"-compact,-subagent,-verify_nudge"};
        const auto resolved = ResolveHarnessSpec(in);
        REQUIRE(resolved.has_value());
        CHECK_FALSE(resolved->features.compact);
        CHECK_FALSE(resolved->features.subagent);
        CHECK_FALSE(resolved->features.goal_verify);
        CHECK(resolved->features.skills);
        CHECK(resolved->features.mcp);
        CHECK_FALSE(resolved->AllowsTool("agent"));
        CHECK_FALSE(resolved->AllowsTool("agent_message"));
        CHECK_FALSE(resolved->AllowsTool("agent_watch"));
        CHECK_FALSE(resolved->AllowsTool("goal_checkpoint"));
        CHECK(resolved->AllowsTool("skill"));
    }

    // 3) CLI 压过环境变量;--no-hermetic 压过预设默认 hermetic。
    {
        HarnessResolveInput in;
        in.env_profile = "minimal";
        in.env_features = "-compact,+web";
        in.env_tools = "read_file,todo_write";  // 环境变量残留了未开特性的工具
        in.cli_profile = "standard";
        in.cli_feature_specs = {"+compact,-web"};
        in.cli_tool_specs = {"read_file,edit_file,run_command"};  // CLI 精确名单整表覆盖 env_tools
        in.cli_no_hermetic = true;
        const auto resolved = ResolveHarnessSpec(in);
        REQUIRE(resolved.has_value());
        CHECK(resolved->preset == HarnessPreset::Standard);
        CHECK(resolved->features.compact);
        CHECK_FALSE(resolved->features.web);
        CHECK_FALSE(resolved->features.hermetic);
        CHECK(resolved->AllowsTool("read_file"));
        CHECK(resolved->AllowsTool("edit_file"));
        CHECK(resolved->AllowsTool("run_command"));
        CHECK_FALSE(resolved->AllowsTool("write_file"));
        CHECK_FALSE(resolved->AllowsTool("search"));
    }

    // 4) 未选档仅传单点特性开关时,基座为 full 且默认不强翻 hermetic。
    {
        HarnessResolveInput in;
        in.cli_feature_specs = {"-compact"};
        const auto resolved = ResolveHarnessSpec(in);
        REQUIRE(resolved.has_value());
        CHECK(resolved->configured);
        CHECK(resolved->preset == HarnessPreset::Full);
        CHECK_FALSE(resolved->features.hermetic);
        CHECK_FALSE(resolved->features.compact);
        CHECK(resolved->features.subagent);
    }
}

TEST_CASE("HarnessSpec: SpecSha256 对特性/工具书写顺序不敏感,对有效边界敏感") {
    HarnessResolveInput a_in;
    a_in.cli_profile = "minimal";
    a_in.cli_feature_specs = {"+todo,+compact"};
    a_in.cli_tool_specs = {"+search,+background_output"};

    HarnessResolveInput b_in;
    b_in.cli_profile = "minimal";
    b_in.cli_feature_specs = {"+compact,+todo"};
    b_in.cli_tool_specs = {"+background_output,+search"};

    HarnessResolveInput c_in;
    c_in.cli_profile = "minimal";
    c_in.cli_feature_specs = {"+compact,+todo"};
    c_in.cli_tool_specs = {"+search"};

    const auto a = ResolveHarnessSpec(a_in);
    const auto b = ResolveHarnessSpec(b_in);
    const auto c = ResolveHarnessSpec(c_in);
    REQUIRE(a.has_value());
    REQUIRE(b.has_value());
    REQUIRE(c.has_value());

    CHECK(a->SpecSha256().size() == 64);
    CHECK(a->SpecSha256() == b->SpecSha256());
    CHECK(a->SpecSha256() != c->SpecSha256());
}

TEST_CASE("HarnessSpec: 拼写错误、混写模式与特性总闸冲突一律 fail-closed") {
    // 未知档位。
    {
        HarnessResolveInput in;
        in.cli_profile = "ultra";
        CHECK_FALSE(ResolveHarnessSpec(in).has_value());
    }
    // 未知特性与漏 +/- 前缀。
    {
        HarnessResolveInput in;
        in.cli_feature_specs = {"+nonexistent"};
        CHECK_FALSE(ResolveHarnessSpec(in).has_value());
    }
    {
        HarnessResolveInput in;
        in.cli_feature_specs = {"compact"};
        CHECK_FALSE(ResolveHarnessSpec(in).has_value());
    }
    // 空项。
    {
        HarnessResolveInput in;
        in.cli_feature_specs = {"+todo,,+web"};
        CHECK_FALSE(ResolveHarnessSpec(in).has_value());
    }
    // --hermetic 与 --no-hermetic 冲突。
    {
        HarnessResolveInput in;
        in.cli_hermetic = true;
        in.cli_no_hermetic = true;
        CHECK_FALSE(ResolveHarnessSpec(in).has_value());
    }
    // 未知工具名。
    {
        HarnessResolveInput in;
        in.cli_profile = "minimal";
        in.cli_tool_specs = {"+read_files"};
        CHECK_FALSE(ResolveHarnessSpec(in).has_value());
    }
    // 同一参数混写无符号白名单与 +/- 增减。
    {
        HarnessResolveInput in;
        in.cli_profile = "minimal";
        in.cli_tool_specs = {"read_file,+search"};
        CHECK_FALSE(ResolveHarnessSpec(in).has_value());
    }
    // 显式点名受特性总闸控制的工具,但对应特性处于关闭态 -> 明拒,防静默失效。
    {
        HarnessResolveInput in;
        in.cli_profile = "minimal";
        in.cli_tool_specs = {"+skill"};
        const auto bad = ResolveHarnessSpec(in);
        CHECK_FALSE(bad.has_value());
        CHECK(bad.error().find("+skills") != std::string::npos);
    }
    {
        HarnessResolveInput in;
        in.cli_profile = "minimal";
        in.cli_tool_specs = {"+mcp__demo__ping"};
        const auto bad = ResolveHarnessSpec(in);
        CHECK_FALSE(bad.has_value());
        CHECK(bad.error().find("+mcp") != std::string::npos);
    }
}

TEST_CASE("ParseCliArgs: --harness-* / --hermetic / --print-harness 落位与坏参拦截") {
    const ParsedCliArgs ok = ParseCliArgs(
        {"lubancode", "--harness-profile", "minimal", "--harness-features", "+todo,-hermetic",
         "--harness-tools", "+search", "--no-hermetic", "--print-harness", "修好测试"});
    CHECK(ok.action == CliAction::Proceed);
    CHECK(ok.options.harness_profile_given);
    CHECK(ok.options.harness_profile == "minimal");
    REQUIRE(ok.options.harness_features.size() == 1);
    CHECK(ok.options.harness_features[0] == "+todo,-hermetic");
    REQUIRE(ok.options.harness_tools.size() == 1);
    CHECK(ok.options.harness_tools[0] == "+search");
    CHECK(ok.options.no_hermetic);
    CHECK_FALSE(ok.options.hermetic);
    CHECK(ok.options.print_harness);
    CHECK(ok.options.positional == "修好测试");

    CHECK(ParseCliArgs({"lubancode", "--harness-profile"}).action == CliAction::BadHarness);
    CHECK(ParseCliArgs({"lubancode", "--harness-profile", "bogus"}).action == CliAction::BadHarness);
    CHECK(ParseCliArgs({"lubancode", "--harness-features"}).action == CliAction::BadHarness);
    CHECK(ParseCliArgs({"lubancode", "--harness-features", "todo"}).action == CliAction::BadHarness);
    CHECK(ParseCliArgs({"lubancode", "--harness-tools"}).action == CliAction::BadHarness);
    CHECK(ParseCliArgs({"lubancode", "--harness-profile", "minimal", "--harness-tools", "+agent"}).action ==
          CliAction::BadHarness);
    CHECK(ParseCliArgs({"lubancode", "--hermetic", "--no-hermetic"}).action == CliAction::BadHarness);
}

TEST_CASE("ToolRuntime: minimal 装配期严格只挂四件基础原语,单点消融精确增减") {
    TempDirGuard temp("tool-runtime");
    StubBackend backend;

    lubancode::config::Config config;
    config.model = "test-model";
    config.search.provider = "tavily";
    config.search.api_key = "fake-search-key";
    config.tool_search_threshold = 2;
    config.tool_search_token_floor = 0;
    config.deferred_tool_mode = "proxy_reference";

    lubancode::tools::SkillMeta demo_skill;
    demo_skill.name = "demo-skill";
    demo_skill.description = "demo";
    demo_skill.dir_path = temp.path.string();
    const std::vector<lubancode::tools::SkillMeta> skills = {demo_skill};

    // 1) minimal:即便 config 配了 web_search、极低 tool_search 阈值且传入了 skills 与
    //    with_explore/with_ask_user,主表与子表仍严格只挂四件原语。
    {
        ToolRuntime::Options opts;
        opts.with_explore = true;
        opts.with_ask_user = true;
        opts.harness = MakeHarnessSpecForPreset(HarnessPreset::Minimal);

        ToolRuntime runtime(config, backend, skills, "skills-seg",
                            ToolAssemblyPlan{.cwd_utf8 = temp.path.string()}, opts);
        const std::set<std::string> expected = {"edit_file", "read_file", "run_command", "write_file"};
        CHECK(RegisteredToolNames(runtime.main_registry()) == expected);
        CHECK(RegisteredToolNames(runtime.sub_registry()) == expected);
        CHECK(runtime.explore_registry() == nullptr);
        CHECK(runtime.agent_tool() == nullptr);
        CHECK(runtime.ptc_tool() == nullptr);
        CHECK_FALSE(runtime.main_deferral());

        // 事后补挂口同样遵守 HarnessSpec 门禁。
        lubancode::runtime::IdAuthority ids;
        lubancode::runtime::ToolTraceHub trace_hub(ids);
        runtime.AttachUndoTool(&trace_hub);
        CHECK(runtime.main_registry().Find("undo_file_edit") == nullptr);
    }

    // 2) minimal + (+todo) + (+search):精确多出 todo_write 与 search 两枚工具。
    {
        HarnessResolveInput in;
        in.cli_profile = "minimal";
        in.cli_feature_specs = {"+todo"};
        in.cli_tool_specs = {"+search"};
        const auto spec = ResolveHarnessSpec(in);
        REQUIRE(spec.has_value());

        ToolRuntime::Options opts;
        opts.harness = *spec;
        ToolRuntime runtime(config, backend, skills, "skills-seg",
                            ToolAssemblyPlan{.cwd_utf8 = temp.path.string()}, opts);
        const std::set<std::string> expected = {
            "edit_file", "read_file", "run_command", "search", "todo_write", "write_file",
        };
        CHECK(RegisteredToolNames(runtime.main_registry()) == expected);
    }

    // 3) standard(单发形态):具备单 Agent 完整 Coding 内置集(含 search/todo_write/undo),
    //    但不挂 agent/skill/web/tool_search。
    {
        ToolRuntime::Options opts;
        opts.harness = MakeHarnessSpecForPreset(HarnessPreset::Standard);
        ToolRuntime runtime(config, backend, skills, "skills-seg",
                            ToolAssemblyPlan{.cwd_utf8 = temp.path.string()}, opts);
        lubancode::runtime::IdAuthority ids;
        lubancode::runtime::ToolTraceHub trace_hub(ids);
        runtime.AttachUndoTool(&trace_hub);

        const std::set<std::string> names = RegisteredToolNames(runtime.main_registry());
        CHECK(names.count("read_file") == 1);
        CHECK(names.count("write_file") == 1);
        CHECK(names.count("edit_file") == 1);
        CHECK(names.count("undo_file_edit") == 1);
        CHECK(names.count("run_command") == 1);
        CHECK(names.count("search") == 1);
        CHECK(names.count("todo_write") == 1);
        CHECK(names.count("background_output") == 1);
        CHECK(names.count("stop_background") == 1);
        CHECK(names.count("agent") == 0);
        CHECK(names.count("skill") == 0);
        CHECK(names.count("web_fetch") == 0);
        CHECK(names.count("web_search") == 0);
        CHECK(names.count("tool_search") == 0);
    }
}

TEST_CASE("AssembleSystemPrompt: minimal 薄提示词零混淆泄露,默认拼装逐字节守恒") {
    // 1) 未开启 minimal_host_framing / profile 时与传统默认拼装逐字节一致。
    {
        lubancode::agent::PromptOptions baseline;
        baseline.cwd = "D:/repo";
        baseline.current_date = "2026-12-09";
        baseline.unattended = true;
        baseline.auto_approve = true;
        baseline.language = "zh-CN";

        lubancode::agent::PromptOptions explicit_default = baseline;
        explicit_default.profile.clear();
        explicit_default.minimal_host_framing = false;

        CHECK(lubancode::agent::AssembleSystemPrompt(baseline) ==
              lubancode::agent::AssembleSystemPrompt(explicit_default));
    }

    // 2) minimal 档拼装:不提 lubancode-config/skill/todo_write/agent,不禁 run_command 跑 grep/rg,
    //    不注 Default 模式切换横幅与教练式收尾催测,但保留客观无人值守约束与墙钟预算。
    {
        TempDirGuard temp("prompt-minimal");
        StubBackend backend;
        lubancode::config::Config config;

        ToolRuntime::Options rt_opts;
        rt_opts.harness = MakeHarnessSpecForPreset(HarnessPreset::Minimal);
        ToolRuntime runtime(config, backend, {}, std::string(),
                            ToolAssemblyPlan{.cwd_utf8 = temp.path.string()}, rt_opts);

        lubancode::agent::PromptOptions opts;
        opts.cwd = "D:/repo";
        opts.current_date = "2026-12-09";
        opts.profile = rt_opts.harness.prompt_profile;
        opts.minimal_host_framing = rt_opts.harness.minimal_host_framing;
        opts.capabilities = BuildHarnessPromptCapabilities(runtime.main_registry());
        opts.unattended = true;
        opts.auto_approve = true;
        opts.language = "zh-CN";
        opts.time_budget_secs = 180;

        lubancode::agent::PromptSourceLedger ledger;
        const std::string prompt = lubancode::agent::AssembleSystemPrompt(opts, &ledger);

        CHECK(prompt.find("lubancode-config") == std::string::npos);
        CHECK(prompt.find("todo_write") == std::string::npos);
        CHECK(prompt.find("Default 模式已启用") == std::string::npos);
        CHECK(prompt.find("不要在 `run_command` 里跑 `grep`") == std::string::npos);
        CHECK(prompt.find("收尾前实测") == std::string::npos);

        CHECK(prompt.find("read_file") != std::string::npos);
        CHECK(prompt.find("write_file") != std::string::npos);
        CHECK(prompt.find("edit_file") != std::string::npos);
        CHECK(prompt.find("run_command") != std::string::npos);
        CHECK(prompt.find("180") != std::string::npos);

        const auto* id_entry = ledger.Find("core/10-identity.md");
        REQUIRE(id_entry != nullptr);
        CHECK(id_entry->origin == lubancode::agent::PromptModuleOrigin::EmbeddedProfile);
        CHECK(id_entry->profile == "minimal");

        // Plan 模式硬契约即便在 minimal_host_framing 下也不可省。
        opts.plan_mode = true;
        const std::string plan_prompt = lubancode::agent::AssembleSystemPrompt(opts);
        CHECK(plan_prompt.find("Plan 模式") != std::string::npos);
    }

    // 3) BuildHarnessPromptCapabilities:仅注册 web_fetch(无 web_search)时不挂教调 web_search 的 web 段。
    {
        TempDirGuard temp("prompt-web-cap");
        StubBackend backend;
        lubancode::config::Config no_search_cfg;
        HarnessResolveInput in;
        in.cli_profile = "minimal";
        in.cli_feature_specs = {"+web"};
        const auto spec = ResolveHarnessSpec(in);
        REQUIRE(spec.has_value());

        ToolRuntime::Options rt_opts;
        rt_opts.harness = *spec;
        ToolRuntime runtime_fetch_only(no_search_cfg, backend, {}, std::string(),
                                       ToolAssemblyPlan{.cwd_utf8 = temp.path.string()}, rt_opts);
        CHECK(runtime_fetch_only.main_registry().Find("web_fetch") != nullptr);
        CHECK(runtime_fetch_only.main_registry().Find("web_search") == nullptr);
        CHECK_FALSE(BuildHarnessPromptCapabilities(runtime_fetch_only.main_registry()).web);

        lubancode::config::Config with_search_cfg;
        with_search_cfg.search.provider = "tavily";
        with_search_cfg.search.api_key = "k";
        ToolRuntime runtime_with_search(with_search_cfg, backend, {}, std::string(),
                                        ToolAssemblyPlan{.cwd_utf8 = temp.path.string()}, rt_opts);
        CHECK(runtime_with_search.main_registry().Find("web_search") != nullptr);
        CHECK(BuildHarnessPromptCapabilities(runtime_with_search.main_registry()).web);
    }
}

TEST_CASE("Trajectory Export: AttachHarnessSnapshot 随 V3 环境快照落进 harness-v1 JSONL") {
    TempDirGuard temp("v3-export");
    FixedV3Clock clock;
    StubBackend backend;
    lubancode::config::Config config;

    const HarnessSpec spec = MakeHarnessSpecForPreset(HarnessPreset::Minimal);
    ToolRuntime::Options rt_opts;
    rt_opts.harness = spec;
    ToolRuntime runtime(config, backend, {}, std::string(),
                        ToolAssemblyPlan{.cwd_utf8 = temp.path.string()}, rt_opts);

    const std::string session_id = "20261209-120000-HARNES";
    const std::filesystem::path session_dir = temp.path / session_id;
    std::filesystem::create_directories(session_dir);
    const std::filesystem::path ledger_path = session_dir / (session_id + ".jsonl");

    lubancode::trajectory::v3::V3WriterOptions writer_opts;
    writer_opts.launch_cwd = temp.path.string();
    writer_opts.run_kind = "one_shot";
    auto writer = lubancode::trajectory::v3::V3Writer::Start(
        ledger_path, session_id, "run-" + session_id, "system", nlohmann::json::object(), writer_opts, &clock);
    REQUIRE(writer.has_value());

    lubancode::trajectory::BlobStore blobs(session_dir / "artifacts");
    lubancode::trajectory::EnvironmentSnapshotInput env_input;
    env_input.lubancode_version = "0.30.0-test";
    env_input.cwd = temp.path.string();
    env_input.provider = "anthropic";
    env_input.wire = "anthropic";
    env_input.model = "claude-test";
    env_input.toolset = BuildToolsetSummary(runtime.main_registry().All());
    env_input.config_snapshot_redacted = BuildRedactedConfigSnapshot(config);
    AttachHarnessSnapshot(env_input.config_snapshot_redacted, spec, runtime.main_registry());

    const auto capture = lubancode::trajectory::BuildEnvironmentCapturePayload(
        env_input, blobs, lubancode::trajectory::Durability::PowerLoss);
    REQUIRE(capture.has_value());

    lubancode::trajectory::v3::EventDraft captured;
    captured.kind = lubancode::trajectory::v3::EventKindV3::SessionEnvironmentCaptured;
    captured.payload = nlohmann::json{
        {"snapshotRef", capture->event_payload.value("snapshot_ref", nlohmann::json())},
        {"replayLevel", capture->event_payload.value("replay_level", std::string())},
        {"gaps", capture->event_payload.value("gaps", nlohmann::json::array())},
        {"configRedacted", true},
    };
    REQUIRE(writer->AppendEvent(std::move(captured), lubancode::trajectory::v3::Durability::PowerLoss).status ==
            lubancode::trajectory::v3::WriteReceipt::Status::Committed);

    lubancode::trajectory::v3::EventDraft ended;
    ended.kind = lubancode::trajectory::v3::EventKindV3::SessionEnded;
    ended.payload = nlohmann::json::object();
    REQUIRE(writer->AppendEvent(std::move(ended), lubancode::trajectory::v3::Durability::PowerLoss).status ==
            lubancode::trajectory::v3::WriteReceipt::Status::Committed);

    const std::filesystem::path out_jsonl = session_dir / "out.harness.jsonl";
    const auto report = lubancode::trajectory::ExportSessionHarnessV1(
        session_dir, out_jsonl, lubancode::trajectory::HarnessExportOptions{}, 0);
    REQUIRE(report.ok());

    std::ifstream in(out_jsonl, std::ios::binary);
    REQUIRE(in.is_open());
    std::string line;
    REQUIRE(static_cast<bool>(std::getline(in, line)));
    const nlohmann::json record = nlohmann::json::parse(line, nullptr, false);
    REQUIRE_FALSE(record.is_discarded());

    REQUIRE(record.contains("environment"));
    const nlohmann::json& env = record["environment"];
    REQUIRE(env.contains("harness"));
    const nlohmann::json& exported_harness = env["harness"];
    CHECK(exported_harness["configured"] == true);
    CHECK(exported_harness["preset"] == "minimal");
    CHECK(exported_harness["prompt_profile"] == "minimal");
    CHECK(exported_harness["spec_sha256"] == spec.SpecSha256());
    CHECK(exported_harness["effective_tools"] ==
          nlohmann::json::array({"edit_file", "read_file", "run_command", "write_file"}));
}
