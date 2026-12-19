// one_shot.hpp 的实现:AskOnce 的全套装配。原样搬自原头文件,行为一字
// 未改;对 interactive_session.hpp 的依赖在后续 commit 里解。

#include "app/one_shot.hpp"
#include "app/session_stack.hpp"  // AddEvolutionStoreSelections(store 选中版本并轨)

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <nlohmann/json.hpp>
#include "agent/compact.hpp"
#include "agent/loop.hpp"
#include "agent/unattended_guard.hpp"  // WallClockBudget/催验证续投源(one-shot 墙钟预算单)
#include "peers/peer_session.hpp"
#include "agent/prompts.hpp"
#include "skills/workflow_recorder.hpp"
#include "api/anthropic/client.hpp"
#include "api/backend.hpp"
#include "api/chat/client.hpp"
#include "api/models.hpp"
#include "api/responses/client.hpp"
#include "app/backend_stack.hpp"
#include "app/runtime_profile.hpp"
#include "app/tool_runtime.hpp"
#include "app/cli_tool_assembly.hpp"
#include "app/hook_runtime.hpp"
#include "app/turn_runner.hpp"
#include "app/commands/session_commands.hpp"
#include "app/commands/prompt_commands.hpp"
#include "app/commands/settings_commands.hpp"
#include "app/commands/workspace_commands.hpp"
#include "app/commands/agent_commands.hpp"  // ComputeProjectPromptsRoot(阶段 2 Profile 项目层)
#include "app/version.hpp"
#include "package/mounting.hpp"  // PackageMount:会话钉快照(阶段 3 挂载)
#include "package/semver.hpp"    // ParseSemVer:包兼容性检查的当前版本
#include "cli/console_input.hpp"
#include "cli/context_tracker.hpp"
#include "cli/diff.hpp"
#include "cli/divider.hpp"
#include "cli/format_utils.hpp"
#include "cli/i18n.hpp"
#include "cli/image_input.hpp"
#include "cli/live_transcript.hpp"
#include "runtime/worktree.hpp"
#include "runtime/async_tool_runtime.hpp"  // 异步工具 P2:one-shot 宿主接线(dormant)
#include "runtime/execution_owner.hpp"
#include "runtime/scoped_turn_bindings.hpp"
#include "runtime/id_authority.hpp"      // ProcessIdAuthority:单发工具栅栏的发号局
#include "runtime/tool_trace_hub.hpp"    // ToolTraceHub:单发工具事件进轨迹的栅栏
#include "runtime/trajectory_session.hpp"  // TrajectorySessionLedger:单发一场的账本
#include "trajectory/event.hpp"          // TrainingPolicyFromName:单发训练档解析
#include "trajectory/harness_exporter.hpp"  // --output 收口导出(Harbor 派生 JSONL)
#include "cli/markdown.hpp"
#include "cli/provider_wizard.hpp"
#include "cli/record_command.hpp"
#include "cli/setup_wizard.hpp"
#include "cli/slash_commands.hpp"
#include "cli/spinner.hpp"
#include "cli/spinner_backend.hpp"
#include "cli/terminal_frame.hpp"
#include "cli/theme.hpp"
#include "cli/todo_render.hpp"
#include "cli/tool_display.hpp"
#include "cli/transcript.hpp"
#include "config/config.hpp"
#include "config/model_catalog.hpp"
#include "config/provider_catalog.hpp"
#include "config/prompt_files.hpp"
#include "config/project_instructions.hpp"
#include "tools/instruction_scope.hpp"  // 写前作用域闸(AGENTS.md 作用域单 P0)
#include "config/settings_local.hpp"
#include "config/skill_store.hpp"
#include "config/update_checker.hpp"
#include "lsp/manager.hpp"
#include "memory/memory_tool.hpp"
#include "memory/project_memory.hpp"
#include "mcp/client.hpp"
#include "mcp/mcp_tool.hpp"
#include "tools/agent_tool.hpp"
#include "tools/ask_user.hpp"
#include "tools/background_output.hpp"
#include "tools/background_tasks.hpp"
#include "tools/command_safety.hpp"
#include "tools/edit_file.hpp"
#include "tools/hooks.hpp"
#include "tools/lua_tool.hpp"
#include "tools/path_utils.hpp"
#include "tools/plugin_loader.hpp"
#include "tools/lsp_tool.hpp"
#include "tools/list_sessions_tool.hpp"
#include "tools/read_file.hpp"
#include "tools/registry.hpp"
#include "tools/run_command.hpp"
#include "tools/search.hpp"
#include "tools/send_session_message_tool.hpp"
#include "tools/skill_loader.hpp"
#include "tools/skill_tool.hpp"
#include "tools/todo_tool.hpp"
#include "tools/tool_search.hpp"
#include "tools/web_fetch.hpp"
#include "tools/web_search.hpp"
#include "tools/write_file.hpp"
#include "platform/console.hpp"
#include "platform/terminal_batch.hpp"
#include "platform/paths.hpp"

namespace lubancode::app {

// 单发场的开张请求折算(AppServer 接 v3 第一棒):料位与旧直开装配逐项
// 对齐——launch_cwd/one_shot/training_policy 三样单发特有,其余缺省。
lubancode::runtime::SessionLaunchRequest BuildOneShotSessionRequest(
    const lubancode::config::Config& config, const std::string& cwd_utf8) {
    lubancode::runtime::SessionLaunchRequest request;
    request.cwd_utf8 = cwd_utf8;
    request.lubancode_version = std::string(lubancode::app::kVersion);
    request.one_shot = true;
    request.launch_cwd = cwd_utf8;
    if (const auto policy = lubancode::trajectory::TrainingPolicyFromName(config.oneshot_training_policy);
        policy.has_value()) {
        request.training_policy = *policy;
    }
    return request;
}

lubancode::agent::AgentWiring BuildOneShotContextWiring(
    std::function<CompactSessionInputs()> make_inputs) {
    lubancode::agent::AgentWiring wiring;
    if (!make_inputs) {
        return wiring;  // 没材料不接:空回调 = 安全网照旧,只是没人听见
    }
    wiring.on_context_pressure = [make_inputs = std::move(make_inputs)](
                                     const lubancode::agent::ContextPressure& pressure) {
        lubancode::app::HandleContextPressure(pressure, make_inputs());
    };
    return wiring;
}

using lubancode::platform::CurrentDirUtf8;
using lubancode::app::RunTurn;
using lubancode::app::MemoryOptionsFromConfig;
using lubancode::app::BuildBaseToolRegistry;
using lubancode::app::BuildBackend;
using lubancode::cli::SpinnerBackend;

// 单发模式(位置参数):也走 agent loop,同样支持工具,只是只问这一句。
// 管道/单发场景下 spinner_enabled 传进来的必然是 false(RunCli 里按
// DetectConsoleCapability().is_console 算好的),这里不用再判断一次。
// model_instructions:模型目录里当前模型的 base_instructions(RunCli 按
// 目录算好传进来,不在目录就是空串)。单发模式没有 /model,不用会话级
// 状态和包装层,构造 AgentLoop 时直接拼进系统提示,结构跟交互模式发出去
// 的一模一样;think/context_window 的目录应用同样由 RunCli 预先并进
// config,这里不重复判断——保持这个函数只管"按给定配置问一句"。
// soul_content(0.16.x 魂法分家):当前魂文件的原始内容(RunCli 按配置的
// soul 名读好传进来),单发模式没有 /soul,构造时直接叠加在系统提示最后
// (WithModelInstructions 之后,压轴),跟交互模式发出去的结构一模一样;
// 空串 = 不叠加。
int AskOnce(const lubancode::config::Config& config, const std::string& question, bool auto_confirm,
            const lubancode::cli::Theme& theme, const std::string& persona, bool spinner_enabled,
            const lubancode::config::SettingsLocal& settings_local,
            const std::string& model_instructions, const std::string& soul_content,
            const std::vector<std::string>& package_dirs, const std::string& harness_output,
            const std::optional<OneShotTimeBudget>& time_budget,
            const HarnessSpec& harness_spec) {
    // app-server 防守(app-server 单:绝不能把子命令当单发问题送进 AskOnce
    // ——那会在协议管线上打出一坨终端文案,搅坏 stdout 分帧)。旗标在
    // ParseCliArgs/RunCli 两层都拦了,这里守最后一道:问题正文恰是裸
    // "app-server" 就明拒,退 2。
    if (question == "app-server") {
        std::cerr << "app-server 是子命令,不是问题;该走协议主循环,不进单发\n";
        return 2;
    }    // M9:技能扫描,理由同 InteractiveLoop——单发模式也该能用技能。
    const std::optional<std::string> home_dir =
        harness_spec.features.hermetic ? std::nullopt : lubancode::config::PersonalMaterialsHomeDir();
    // Package 会话钉快照(统一封装单阶段 3;阶段 6 起与交互会话共用
    // BuildSessionPackageMountInput 一只折算):单发一场即一会话,启动装配
    // 一次,跑完即弃。信任账同样在此钉住(读不动警告 + 空白续),启停账
    // 现读——停用的包单发也不挂,与交互会话同一道门。
    lubancode::package::PackageTrustSnapshot pinned_trust;
    if (const auto trust_path = lubancode::package::PackageTrustStore::DefaultStorePath();
        trust_path.has_value()) {
        auto [trust_store, trust_error] = lubancode::package::PackageTrustStore::Load(trust_path);
        if (trust_error.has_value()) {
            std::cerr << "[package] " << *trust_error << "\n";
        }
        pinned_trust = trust_store.Snapshot();
    }
    const std::shared_ptr<const lubancode::package::PackageSnapshot> package_snapshot =
        lubancode::package::BuildPackageSnapshot(
            lubancode::app::BuildSessionPackageMountInput(config, package_dirs, pinned_trust, nullptr,
                                                          harness_spec.features.hermetic),
            /*generation=*/1);
    const std::vector<lubancode::tools::SkillMeta> skills =
        harness_spec.features.skills
            ? lubancode::tools::LoadSkills(CurrentDirUtf8(), home_dir,
                                           lubancode::platform::OfficialSkillsDir(),
                                           lubancode::package::MountSkillRoots(package_snapshot->mount()))
            : std::vector<lubancode::tools::SkillMeta>{};
    const std::string skills_segment =
        harness_spec.features.skills ? lubancode::tools::BuildSkillsPromptSegment(skills) : std::string();

    // 提示词运行时化:单发模式同走用户模块目录,拼出去的结构跟交互模式一致;
    // hermetic 开启时屏蔽宿主机 ~/.lubancode/prompts 用户覆盖,只用内置嵌入版。
    const auto home_lubancode = lubancode::config::HomeLubancodeDir();
    const std::string prompts_dir =
        (!harness_spec.features.hermetic && home_lubancode.has_value())
            ? (*home_lubancode + "/prompts")
            : std::string();
    // 作用域单 P1:单发与交互同一套闸与口径——Resolver 按会话口径装配
    //(全局层/fallback 名单;hermetic 剥掉全局 AGENTS.md),project_docs 关时不注。
    const auto instruction_resolver = [&] {
        auto resolver_opts =
            lubancode::config::SessionResolverOptions(config.project_doc_fallback_filenames);
        if (harness_spec.features.hermetic) {
            resolver_opts.global_instructions_path.reset();
        }
        return std::make_shared<const lubancode::config::ProjectInstructionResolver>(
            std::move(resolver_opts));
    }();
    std::string project_instructions;
    std::vector<std::string> project_instruction_sources;
    const auto instruction_scope_state = std::make_shared<lubancode::tools::InstructionScopeState>();
    if (harness_spec.features.project_docs) {
        const lubancode::config::InstructionChain instruction_baseline =
            instruction_resolver->ResolveForPath(std::filesystem::current_path());
        project_instructions = instruction_baseline.content;
        for (const std::filesystem::path& source : instruction_baseline.sources) {
            project_instruction_sources.push_back(lubancode::tools::PathToUtf8(source));
        }
        lubancode::tools::MarkBaselineSeen(*instruction_resolver, *instruction_scope_state,
                                           std::filesystem::current_path(), project_instructions);
    }
    std::shared_ptr<lubancode::memory::ProjectMemory> project_memory;
    if (harness_spec.features.memory && home_lubancode.has_value() && config.memory.enabled) {
        auto identity = lubancode::memory::ResolveProjectIdentity(
            std::filesystem::current_path(), lubancode::tools::Utf8ToPath(*home_lubancode));
        if (identity.has_value()) {
            auto options = MemoryOptionsFromConfig(config.memory);
            // 单发只可召回不可写(规格授权节):学习档压到 off,写入闸关死。
            options.learn = lubancode::memory::LearnMode::Off;
            options.learn_ceiling = lubancode::memory::LearnMode::Off;
            project_memory = std::make_shared<lubancode::memory::ProjectMemory>(
                std::move(*identity), lubancode::tools::Utf8ToPath(*home_lubancode), options);
        }
    }

    std::unique_ptr<lubancode::api::Backend> backend = BuildBackend(config);
    // 批四·病十一其三:五层请求改写后端退役。单发没有 /think,推理档位
    // 由皮上的 request 档案直接带(与配置一字不差),不再经传输层包装。
    const lubancode::config::ModelCatalog once_catalog = lubancode::config::LoadModelCatalog();
    SpinnerBackend wrapped_backend(*backend, theme, spinner_enabled);

    // 工具全栈与 InteractiveLoop 共用一套 ToolRuntime 装配(差异收在
    // options 里:单发无 explore、无 ask_user、不挂 memory_save)。单发
    // 没有横幅与 /mcp、/plugins、/lsp、/tools 命令,挂载行/机制照旧。
    lubancode::app::ToolRuntime::Options runtime_options;
    runtime_options.harness = harness_spec;
    // Package 会话钉快照递进工具栈(阶段 3/6 换供应商口):单发一场一会
    // 话、没有 reload,供应商固定回这一折;local 变量 package_snapshot
    // 声明在前、活得比 tool_runtime 久。
    runtime_options.package_snapshot =
        [snapshot = package_snapshot]() { return snapshot; };
    // 动态工具 P3:有效模式装配期判(wire + 目录声明两道门,与交互路
    // BuildSessionStack 同一只纯函数);门不开而配置点名 native 时大声报
    // 并回落 legacy_expand,不悄悄换路。
    {
        const std::string bound_provider_for_mode =
            lubancode::config::BoundProviderName(config, config.active_provider);
        const lubancode::config::ModelCatalogEntry* model_entry =
            once_catalog.FindByProviderAndSlug(bound_provider_for_mode, config.model);
        if (model_entry == nullptr) {
            model_entry = once_catalog.FindBySlug(config.model);
        }
        const lubancode::config::DeferredToolsCapability native_capability =
            lubancode::config::ClassifyNativeToolSearch(model_entry);
        const lubancode::tools::DeferredToolModeResolution resolution = lubancode::tools::ResolveDeferredToolMode(
            config.deferred_tool_mode, config.wire == lubancode::config::Wire::Anthropic,
            native_capability.declared && native_capability.tool_reference,
            native_capability.server_tool_search);
        if (!resolution.native_denial.empty()) {
            std::cout << theme.error << "[tool_search] " << resolution.native_denial << theme.reset << "\n";
        }
        // 动态工具 P4:"auto" 档落 native 的生效说明(与交互路同款文案通道)。
        if (!resolution.mode_note.empty()) {
            std::cout << theme.stats << "[tool_search] " << resolution.mode_note << theme.reset << "\n";
        }
        runtime_options.deferred_mode = resolution.mode;
        runtime_options.native_server_tool_search = resolution.server_tool_search;
    }
    lubancode::app::ToolRuntime tool_runtime(
        config, wrapped_backend, skills, skills_segment,
        ResolveCliToolAssemblyPlan(CurrentDirUtf8()), std::move(runtime_options),
        MakeCliToolAssemblyDiagnosticSink(theme, std::cout));
    auto& registry = tool_runtime.main_registry();
    auto& sub_registry = tool_runtime.sub_registry();
    const auto todo_state = tool_runtime.todo_state();
    const auto loaded_tools = tool_runtime.loaded_tools();
    const bool main_deferral = tool_runtime.main_deferral();
    const bool sub_deferral = tool_runtime.sub_deferral();
    const bool main_proxy = tool_runtime.main_proxy_enabled();
    const bool sub_proxy = tool_runtime.sub_proxy_enabled();
    const bool main_native = tool_runtime.main_native_enabled();
    const bool sub_native = tool_runtime.sub_native_enabled();
    // 动态工具 P4·§十三 P4-4:legacy 档明标 cache-hostile,文案与交互路
    //(session_stack.cpp)逐字一致。deferral 没启用不标。
    if (main_deferral && tool_runtime.main_tool_mode() == lubancode::tools::DeferredToolMode::LegacyExpand) {
        std::cout << theme.stats
                  << "[tool_search] legacy_expand 档:命中后 schema 扩写回顶层 tools 与延迟索引,断前缀缓存"
                     "(cache-hostile);迁移窗内可改 proxy_reference(前缀不断),见 docs/reference/tools.md。"
                  << theme.reset << "\n";
    }
    const auto sub_tool_filter = tool_runtime.sub_tool_filter();
    if (auto* agent_tool = tool_runtime.agent_tool(); agent_tool != nullptr) {
        agent_tool->SetPromptsDir(prompts_dir);  // 子代理系统提示同机制
        // Prompt Profile(阶段 2):项目层根,自定义 Agent 点名 Profile 时用。
        agent_tool->SetProjectPromptsRoot(lubancode::app::ComputeProjectPromptsRoot());
        // 统一 Package 封装单阶段 3:包层 Profile 根,canonical 名在包里解析。
        agent_tool->SetPackageProfileRoots(lubancode::package::MountProfileRoots(package_snapshot->mount()));
        agent_tool->SetProjectInstructions(project_instructions);
        // 作用域单 P0:单发的子代理与 main 共用同一只 Resolver(project_docs 开启时)。
        if (harness_spec.features.project_docs) {
            agent_tool->SetInstructionResolver(instruction_resolver);
        }
        // 病十(批三):四段开关随皮走——单发的子代理与 main 同段(mcp/web/
        // lsp 按配置与 harness 开关、platforms 按 wire),不再走"四段不传"的薄壳。
        lubancode::agent::AgentProfile subagent_profile;
        subagent_profile.prompt_sections.mcp = harness_spec.features.mcp && !config.mcp_servers.empty();
        subagent_profile.prompt_sections.web = harness_spec.features.web && config.search.Configured();
        subagent_profile.prompt_sections.lsp = harness_spec.features.lsp && !config.lsp_servers.empty();
        subagent_profile.prompt_sections.wire = lubancode::config::ProviderWireName(config.wire);
        // 运行策略同级(规格根因一):单发模式的子代理也吃 main 的有效
        // profile 派生份——输出上限/上下文窗口/续跑次数同一份,不落回
        // 环境默认。main 的 profile 在下面算,这里先建一份同源的。
        subagent_profile.runtime = lubancode::app::BuildSubagentRuntimeProfile(
            lubancode::app::BuildMainRuntimeProfile(config, &once_catalog, config.model), config);
        agent_tool->SetAgentProfile(std::move(subagent_profile));
        // 单发模式的子代理记忆召回(存储 v2 P0-3):派工当刻检索一次,整段
        // 冻结下发,子代理不自动扫整库。child_run_id 空——召回快照的 typed
        // 落账(context.injected)在子代理侧自己的账上,不在这里预写。
        if (project_memory != nullptr && config.memory.use) {
            agent_tool->SetTurnContextProvider(
                [memory = project_memory](const std::string& task_prompt, const std::string& child_run_id) {
                    return memory->BuildTurnContextForDispatch(task_prompt, std::filesystem::current_path(),
                                                               child_run_id);
                });
        }
        if (sub_deferral) {
            agent_tool->SetToolFilter(sub_tool_filter);
            // 动态工具 P1:legacy 才注索引段;proxy 走 resolver(索引恒空)。
            // P3:native 也不注(发现走 provider 服务端搜索,system 恒定)。
            if (sub_proxy) {
                agent_tool->SetToolRefResolver(tool_runtime.sub_tool_ref_resolver());
                agent_tool->SetToolExecutionPolicy(tool_runtime.sub_execution_policy(),
                                                   tool_runtime.sub_execution_denial());
            } else if (!sub_native) {
                agent_tool->SetDeferredIndexProvider([&sub_registry, loaded_tools]() {
                    return lubancode::tools::BuildDeferredToolsIndexSegment(sub_registry, *loaded_tools);
                });
            }
        }
    }

    // 0.19.x 提示词模块化:跟 InteractiveLoop 同一套条件拼装(skills 有才注、
    // mcp/web/lsp 配了才注、平台段按 wire),发出去的结构两种模式一模一样。
    lubancode::agent::PromptOptions prompt_options;
    prompt_options.cwd = CurrentDirUtf8();
    prompt_options.persona = persona;
    prompt_options.skills_segment = skills_segment;
    prompt_options.project_instructions = project_instructions;
    prompt_options.project_instruction_sources = project_instruction_sources;
    prompt_options.mcp = harness_spec.features.mcp && !config.mcp_servers.empty();
    prompt_options.web = harness_spec.features.web && config.search.Configured();
    prompt_options.lsp = harness_spec.features.lsp && !config.lsp_servers.empty();
    prompt_options.wire = lubancode::config::ProviderWireName(config.wire);
    prompt_options.prompts_dir = prompts_dir;  // 运行时模块:构造时现读现拼
    prompt_options.profile = harness_spec.prompt_profile;
    prompt_options.minimal_host_framing = harness_spec.minimal_host_framing;
    if (harness_spec.configured) {
        prompt_options.capabilities = lubancode::app::BuildHarnessPromptCapabilities(registry);
    }
    // 统一 Package 封装单阶段 3:包层 Profile 根(canonical 名在包里解析)。
    prompt_options.package_profile_roots = lubancode::package::MountProfileRoots(package_snapshot->mount());
    // 无人值守(one-shot 无人值守适配):单发没人回答提问(ask_user 已关),
    // 殿后注无人值守段、workflow"先问一句"换措辞;--yes 下 shell 段"等用户
    // 确认放行"一并换掉。段的语言随会话语言(cli 已按 LUBANCODE_LANG/配置/
    // 系统定稿)。
    prompt_options.unattended = true;
    prompt_options.auto_approve = auto_confirm;
    prompt_options.language = lubancode::cli::CurrentLanguage();
    // 墙钟预算(one-shot 墙钟预算单):无人值守段末尾报总预算,模型好照着排活。
    if (time_budget.has_value()) {
        prompt_options.time_budget_secs = time_budget->total_secs;
    }

    // 运行策略走统一 profile(规格根因一):输出上限三级解析(config >
    // provider > 模型目录),unset 交服务端默认——与交互会话同一只装配
    // 函数,单发不再单写一枚 4096。
    const lubancode::agent::AgentRuntimeProfile main_profile =
        lubancode::app::BuildMainRuntimeProfile(config, &once_catalog, config.model);
    const std::string bound_provider =
        lubancode::config::BoundProviderName(config, config.active_provider);
    lubancode::agent::AgentProfile once_agent_profile;
    once_agent_profile.provider = bound_provider;
    once_agent_profile.request.model = config.model;
    once_agent_profile.request.reasoning_effort = config.think;
    if (const auto* entry = once_catalog.FindByProviderAndSlug(bound_provider, config.model);
        entry != nullptr) {
        once_agent_profile.request.reasoning =
            lubancode::config::AdaptReasoningForWire(entry->reasoning, config.wire);
    }
    // 病十(批三):四段开关写进皮——单发的 main 皮与拼 prompt_options 的
    // 条件同源,子代理派生时同段拷贝(上面 SetAgentProfile 那笔)。
    once_agent_profile.prompt_sections.mcp = prompt_options.mcp;
    once_agent_profile.prompt_sections.web = prompt_options.web;
    once_agent_profile.prompt_sections.lsp = prompt_options.lsp;
    once_agent_profile.prompt_sections.wire = prompt_options.wire;
    once_agent_profile.runtime = main_profile;
    const std::string effective_soul = harness_spec.features.hermetic ? std::string() : soul_content;
    once_agent_profile.system_prompt = lubancode::agent::WithSoul(
        lubancode::agent::WithModelInstructions(
            lubancode::agent::AssembleSystemPrompt(prompt_options), model_instructions),
        effective_soul);
    // tool_search 的索引段(从前由 DeferredIndexBackend 现拼):皮上的活口,
    // Agent 拼请求时现查;单发只跑一轮,行为与从前逐字节一致。动态工具 P1:
    // proxy 模式不注索引段(system 恒定,§8.1),改灌解引用器与执行资格。
    // P3:native 同理不注,改灌原生双字段(皮上 native_deferred_tools +
    // 请求档案 server_tool_search)。
    if (main_deferral) {
        once_agent_profile.tool_filter = tool_runtime.main_tool_filter();
        if (main_proxy) {
            once_agent_profile.tool_ref_resolver = tool_runtime.main_tool_ref_resolver();
            once_agent_profile.tool_execution_policy = tool_runtime.main_execution_policy();
            once_agent_profile.tool_execution_denial = tool_runtime.main_execution_denial();
        } else if (main_native) {
            once_agent_profile.native_deferred_tools = true;
            once_agent_profile.request.server_tool_search = tool_runtime.native_server_tool_search();
        } else {
            once_agent_profile.deferred_index_provider = [&registry, loaded_tools]() {
                return lubancode::tools::BuildDeferredToolsIndexSegment(registry, *loaded_tools);
            };
        }
    }
    // 会话级 prompt_cache_key:账本在皮之后才开,皮上只挂活口,开账后回填。
    // 开不出账即明败退出,所以到发请求时这里一定已有值。
    auto oneshot_cache_key = std::make_shared<std::string>();
    once_agent_profile.prompt_cache_key_provider = [oneshot_cache_key]() { return *oneshot_cache_key; };
    // 环境快照要在皮 move 进 loop 前留一份系统提示(§9.1 的真值取材)。
    const std::string oneshot_system_prompt = once_agent_profile.system_prompt;
    lubancode::runtime::ExecutionOwner execution(
        lubancode::runtime::HostBorrowedExecutionResources{wrapped_backend, registry},
        std::move(once_agent_profile));
    auto& loop = execution.agent();
    loop.context().set_structural_compression_enabled(harness_spec.features.view_fold);
    std::string turn_context;
    if (project_memory != nullptr) {
        // 单发模式的问题就是用户提问,query_origin=user 才跑检索。
        turn_context = project_memory->BuildTurnContext(question, std::filesystem::current_path(),
                                                         memory::QueryOrigin::User);
    }
    // PTC 指南:与交互会话同一份(当前挂载集的签名索引)。
    if (tool_runtime.ptc_tool() != nullptr) {
        turn_context += tool_runtime.ptc_tool()->GuideSegment();
    }
    if (!turn_context.empty()) {
        loop.SetTurnContext(std::move(turn_context));
    }
    lubancode::cli::ContextTracker context_tracker(config.context_window_tokens);
    // 单发轨迹断档单:one_shot 一场也过 TrajectorySessionLedger——run_kind=
    // one_shot 单列,逐请求 usage(cache_read/creation/input/output 分列)、
    // 工具栅栏、子代理子账全进同一本 Journal(与交互会话同轴)。旧注记
    // "单发不落盘,设计如此"的前提(单发只当一次问答的轻用途)已死:实战
    // 派活全走 one_shot,一场上百请求的重会话在 workspaces 账本里查无此场
    // ——Token 账本/insights/缓存诊断全瞎,中途死了无档可查。training_policy
    // 默认 exclude(实战派活含内部路径,不进训练集),配置
    // oneshot_training_policy 可改。开不出账即明败退出(交互会话同一条 §十七
    // 纪律),不回退"只答不落账"的旧路。
    // AppServer 接 v3 第一棒:开张/输入接纳/收口改走 SessionService(与
    // 终端、app-server 同一条服务路);ledger 直开的旧装配收进
    // BuildOneShotSessionRequest + 服务,行为零变化。
    const lubancode::runtime::SessionLaunchRequest launch_request =
        lubancode::app::BuildOneShotSessionRequest(config, CurrentDirUtf8());
    lubancode::runtime::SessionService oneshot_service(launch_request);
    if (oneshot_service.runtime() == nullptr) {
        std::cerr << "[trajectory] " << lubancode::cli::tr("oneshot.ledger_open_failed")
                  << oneshot_service.launch_error() << "\n";
        return 1;
    }
    lubancode::runtime::TrajectorySessionLedger* oneshot_ledger = oneshot_service.trajectory();
    if (oneshot_ledger != nullptr) {
        *oneshot_cache_key = "lubancode-" + oneshot_ledger->session_id();
    }
    // P0-4 环境快照:与交互会话同一只取材件(§9.1);落不进账只是缺口
    //(replay 降档如实报),不拦问答。
    {
        lubancode::runtime::TrajectorySessionLedger::EnvironmentFacts environment_facts;
        environment_facts.provider = bound_provider;
        environment_facts.wire = lubancode::config::ProviderWireName(config.wire);
        environment_facts.model = config.model;
        environment_facts.system_prompt = oneshot_system_prompt;
        environment_facts.toolset = lubancode::app::BuildToolsetSummary(registry.All());
        environment_facts.project_instruction_refs = project_instruction_sources;
        environment_facts.config_snapshot_redacted = lubancode::app::BuildRedactedConfigSnapshot(config);
        lubancode::app::AttachHarnessSnapshot(environment_facts.config_snapshot_redacted, harness_spec,
                                              registry);
        if (!config.think.empty()) {
            environment_facts.model_parameters["reasoning_effort"] = config.think;
        }
        (void)oneshot_ledger->CaptureEnvironment(environment_facts);
    }
    // 工具栅栏:单发从前的 trace_hub 恒空,工具事件进不了账。这里起一只
    // 进程级发号的本地 hub(P0-6 后 hub 已无 SessionStore 落点,只走轨迹),
    // RunTurn 把它挂上轨迹桥——工具 planned/started/finished 与子代理派工
    // 的父子边从此落账;终端画面不受影响(画面的水从 loop→适配器来,不经
    // hub)。
    lubancode::runtime::ToolTraceHub oneshot_trace_hub(lubancode::runtime::ProcessIdAuthority());
    // 权限账(P6/P10 拆出后,P0-2 收窄):settings 的 allow_tools 灌进本地
    // 这本,RunTurn 引用同一份。
    std::set<std::string> always_allowed_tools;
    for (const std::string& tool_name : settings_local.allow_tools) {
        always_allowed_tools.insert(tool_name);
    }

    // 单发模式没有下一轮循环好把排队消息接着发出去——AskOnce 只问这一句就
    // 退出,ESC/排队这套机制天生只对交互循环有意义(spec 也只要求交互模式
    // 的手测清单),这里只取 status,忽略 cancelled。管道/重定向下监听线程
    // 压根不起,会话层队列天然为空。
    std::vector<lubancode::cli::TranscriptItem> transcript;
    // 输入接纳(AppServer 接 v3 第一棒):问题从服务路进出——先账
    // (operations.jsonl)后回执,再由泵侧(这里就是 RunTurn 前的这一取)
    // 出队。单发没有重发方,幂等键留空(每发必纳,§4.2 的"键可空"路)。
    runtime::SessionService::InputRequest oneshot_input;
    oneshot_input.text = question;
    const auto input_receipt = oneshot_service.SubmitInput(oneshot_input);
    if (!input_receipt.accepted) {
        std::cerr << lubancode::cli::tr("error.prefix") << "oneshot 输入接纳失败: "
                  << input_receipt.error_code << "\n";
        return 1;
    }
    // 派发面(V0 受理底线):dispatched 事实落稳才算取出。单发场落不稳
    // 即停(写盘失败不得当作消费成功);取空(理论不到,防御)退原问句。
    const auto pop = oneshot_service.PopPendingInput();
    if (pop.status == lubancode::runtime::SessionService::PendingPop::Status::WriteFailed) {
        std::cerr << lubancode::cli::tr("error.prefix")
                  << "oneshot 派发事实落不了盘: operation.append_failed\n";
        return 1;
    }
    const std::string submitted_question =
        pop.status == lubancode::runtime::SessionService::PendingPop::Status::Ok
            ? pop.input.text
            : question;
    // 上下文压缩接线(one-shot 无人值守适配):从前单发一处没接,loop 的
    // 压力通报是空操作,长任务上下文只涨不压,撞窗即死。材料包与交互会话
    // MakeCompactInputs 同形,压缩走同一只 HandleContextPressure → TryRunCompact
    //(v3 账本自动进 RunV3CompactBranch),一行压缩逻辑不新造。差别只在
    // 单发没有 /model:路由服务按本场配置现建一只,会话模型钉死。
    lubancode::config::ConfigResult oneshot_config_result;
    oneshot_config_result.config = config;
    const auto oneshot_current_model = std::make_shared<std::string>(config.model);
    lubancode::app::ModelRouterService oneshot_router(oneshot_config_result, *backend, oneshot_current_model,
                                                     bound_provider, &once_catalog);
    lubancode::app::CompactHysteresis oneshot_hysteresis;
    int oneshot_compact_epoch = 0;
    std::string oneshot_last_compact_line;
    const std::string oneshot_wire = lubancode::config::ProviderWireName(config.wire);
    const std::string oneshot_cwd = CurrentDirUtf8();
    const auto build_oneshot_compact_options = [&]() {
        lubancode::agent::CompactOptions options;
        options.prompts_dir = prompts_dir;
        options.working_directory_line = "当前工作目录: " + oneshot_cwd;
        // 窗口预算认压缩路由的声明,没有再查目录;都查不到留空(压缩明说
        // "窗口未知,未校验"),与交互 BuildCompactOptions 同一口径。
        const auto compact_route = oneshot_router.RouteInfo(lubancode::agent::TaskKind::Compact);
        const bool session_window_explicit =
            !bound_provider.empty() ||
            config.context_window_tokens != lubancode::config::kDefaultContextWindowTokens;
        options.budget.window_tokens = lubancode::app::ResolveCompactWindowTokens(
            compact_route, config, bound_provider, config.model,
            context_tracker.window_tokens(), session_window_explicit, &once_catalog);
        lubancode::agent::ContextBudgetInputs budget_inputs;
        budget_inputs.window_tokens = options.budget.window_tokens;
        budget_inputs.requested_output_reserve_tokens = options.budget.output_reserve_tokens;
        budget_inputs.compact_prompt_overhead_tokens = 512;  // 压缩指令的公开估算档
        const auto plan = lubancode::agent::BuildContextBudgetPlan(budget_inputs);
        if (plan.compact_call_input_budget.has_value()) {
            options.budget.protocol_headroom_tokens =
                plan.protocol_headroom + plan.tokenizer_error_margin + plan.compact_prompt_overhead;
        }
        // 活动待办守恒:摘要漏一项就拒收,旧历史不动。
        if (todo_state != nullptr) {
            for (const auto& item : todo_state->items) {
                if (item.status != lubancode::tools::TodoStatus::Completed && !item.content.empty()) {
                    options.required_open_items.push_back(item.content);
                }
            }
        }
        options.partition_count = static_cast<std::size_t>(config.compact_partition_count);
        return options;
    };
    const auto make_oneshot_compact_inputs = [&]() {
        lubancode::app::CompactSessionInputs in;
        in.agent = &loop;
        in.theme = &theme;
        in.spinner_enabled = spinner_enabled;
        in.session_compact_epoch = &oneshot_compact_epoch;
        in.last_compact_line = &oneshot_last_compact_line;
        in.hysteresis = &oneshot_hysteresis;
        in.context_tracker = &context_tracker;
        in.build_compact_options = build_oneshot_compact_options;
        // 采用门禁核完整主请求(AR-10):system 用开场冻结那份,延迟索引段
        // 现拼;tools 走暴露过滤,与实发同形。
        in.main_request_facts = [&]() {
            lubancode::app::MainRequestFacts facts;
            facts.system = oneshot_system_prompt;
            if (main_deferral && !main_proxy && !main_native) {
                facts.system = lubancode::agent::WithDeferredToolsIndex(
                    facts.system, lubancode::tools::BuildDeferredToolsIndexSegment(registry, *loaded_tools));
            }
            const std::function<bool(const lubancode::tools::Tool&)>& filter = tool_runtime.main_tool_filter();
            for (const auto& tool : registry.All()) {
                if (filter && !filter(*tool)) {
                    continue;
                }
                facts.tools.push_back(nlohmann::json{{"name", tool->name()},
                                                     {"description", tool->description()},
                                                     {"input_schema", tool->input_schema()}});
            }
            return facts;
        };
        in.route_compact = [&]() { return oneshot_router.Route(lubancode::agent::TaskKind::Compact); };
        in.route_repair = [&]() { return oneshot_router.Route(lubancode::agent::TaskKind::CompactRepair); };
        in.normal_backend = backend.get();
        in.current_model = oneshot_current_model.get();
        in.record_usage = [&](lubancode::agent::ModelRole role, const lubancode::agent::ModelRoute& route,
                              const lubancode::agent::BackgroundCallAccounting& accounting) {
            oneshot_router.ledger().Record(role, route.model, accounting.usage, accounting.duration_ms,
                                           accounting.usage_reported);
        };
        in.record_fallback = [&](lubancode::agent::TaskKind kind, lubancode::agent::ModelRole from,
                                 lubancode::agent::ModelRole to, const std::string& reason) {
            oneshot_router.ledger().RecordFallback(kind, from, to, reason);
        };
        in.trajectory = oneshot_ledger;
        in.trajectory_wire = oneshot_wire;
        return in;
    };
    lubancode::runtime::ScopedTurnBindings oneshot_wiring_scope(loop);
    if (harness_spec.features.compact) {
        lubancode::agent::AgentWiring oneshot_wiring = loop.wiring();
        oneshot_wiring.on_context_pressure =
            BuildOneShotContextWiring(make_oneshot_compact_inputs).on_context_pressure;
        loop.SetWiring(std::move(oneshot_wiring));
    }
    // 批三:RunTurn 二十四参收成一只 TurnContext。
    lubancode::app::TurnContext turn;
    turn.loop = &loop;
    turn.user_input = submitted_question;
    turn.auto_confirm = auto_confirm;
    turn.always_allowed_tools = &always_allowed_tools;
    turn.theme = theme;
    turn.context_tracker = &context_tracker;
    turn.registry = &registry;
    turn.hook_dispatcher = lubancode::app::HookRuntime();
    turn.is_console = spinner_enabled;
    turn.transcript = &transcript;
    turn.todo_state = todo_state;
    turn.allow_commands = settings_local.allow_commands;
    turn.deny_commands = settings_local.deny_commands;
    turn.completion_agent = tool_runtime.agent_tool();
    // 输入图片前置拦截(MiniCPM5 真机巡检单 P2):与交互会话同一道闸。
    turn.model_catalog = &once_catalog;
    turn.model_id = config.model;
    turn.active_provider = bound_provider;
    // 工具结果图片回喂单 + 模型输出图片:单发落了会话档(轨迹断档单),
    // artifact 与交互会话同一待遇——session artifacts/sha256/ 内容寻址,
    // 同字节只落一份,随账本持久;旧路(临时目录 + 进程收尾清掉)的注记
    // "会话不持久,所以不留长期档案"前提已死,一并归位。模型出的图也同
    // 落这里(交互同款 model_images_dir),不再"未接线图片落盘"明败。
    const std::filesystem::path oneshot_artifacts =
        oneshot_ledger->session_dir() / "artifacts" / "sha256";
    turn.model_images_dir = oneshot_artifacts.generic_string();
    turn.tool_artifact_dir = oneshot_artifacts.generic_string();
    // 作用域单 P0:单发 main 的写前作用域闸(嵌套 AGENTS.md 首写拦下注入,
    // 重试放行;project_docs 关时不挂)。
    if (harness_spec.features.project_docs) {
        turn.scope_gate =
            lubancode::tools::BuildScopeGateCallback(instruction_resolver, instruction_scope_state);
    }
    // 单发轨迹断档单:账本/栅栏递进 RunTurn(模型边界/usage/工具事件/子代理
    // 派工全接同一口,与交互会话同一套装配);单发的问题就是用户提问,
    // trigger=external_user。
    turn.trace_hub = &oneshot_trace_hub;
    turn.trajectory_ledger = oneshot_ledger;
    turn.trajectory_trigger = "external_user";
    turn.trajectory_provider = bound_provider;
    turn.trajectory_wire = lubancode::config::ProviderWireName(config.wire);
    // 异步工具 P2(one-shot 宿主接线):会话级异步运行时挂进 SessionService
    // 的 SessionRuntime(零策略 dormant,行为与从前一字不差;开异步工具
    // 归 P3 装配)。
    if (oneshot_service.runtime() != nullptr) {
        lubancode::runtime::AttachDefaultAsyncToolRuntime(
            *oneshot_service.runtime(), lubancode::config::ProviderWireName(config.wire));
        turn.async_tool_runtime = oneshot_service.runtime()->async_tool_runtime();
    }
    // 墙钟预算与收工前催验证(one-shot 墙钟预算单)。预算对象活到 RunTurn
    // 返回之后(TurnWiring/看门狗只捏指针);语言档与无人值守段同一口径。
    const bool unattended_chinese = lubancode::agent::UnattendedPrefersChinese(prompt_options.language);
    std::optional<lubancode::agent::WallClockBudget> wall_budget;
    if (time_budget.has_value()) {
        wall_budget.emplace(time_budget->started, static_cast<std::int64_t>(time_budget->total_secs) * 1000,
                            unattended_chinese);
        turn.wall_budget = &*wall_budget;
    }
    if (harness_spec.features.goal_verify) {
        // 收工前催验证:模型不带工具调用就收口时,写了没验/todo 未完就再
        // 递一条 user 消息跑一轮(整场至多两回,剩不足 60 秒不催)。续跑
        // 消息走 DriveTurn 的续投源,正规 user 消息落账,不在 loop 里硬塞。
        lubancode::agent::VerifyNudgeOptions verify_options;
        verify_options.agent = &loop;
        verify_options.todo_state = harness_spec.features.todo ? todo_state : nullptr;
        verify_options.wall_budget = wall_budget.has_value() ? &*wall_budget : nullptr;
        verify_options.chinese = unattended_chinese;
        verify_options.on_nudge = [](int nudge_index) {
            // stderr 出声,不污染被重定向的 stdout(评测日志里看得见催了几回)。
            std::cerr << "[one-shot] 收工前催验证(第 " << nudge_index << " 回)\n";
        };
        turn.continuation = lubancode::agent::BuildVerifyNudgeContinuation(std::move(verify_options));
    }
    const int status = RunTurn(std::move(turn)).status;
    // 收口:turn 终态已由 RunTurn 的桥落账,这里封 run/session(§14.5);
    // 进程被 kill 走不到这行也不丢账——逐事件的 WAL 语义既有,恢复器按
    // Journal 可证事实收口。收口失败如实报,不拦退出码(问答结果已在)。
    const std::string oneshot_session_id = oneshot_ledger->session_id();
    // 收口走服务(与终端/app-server 同一口;reason="exit" 是现行口径)。
    const lubancode::trajectory::CloseOutcome oneshot_close = oneshot_service.Close("exit");
    if (!oneshot_close.error_code.empty()) {
        std::cerr << "[trajectory] " << lubancode::cli::tr("oneshot.ledger_close_failed")
                  << oneshot_close.error_code << ": " << oneshot_close.message << "\n";
    }
    // [tokens] 汇总行由 RunTurn 照打(管道模式的人眼快账,契约不动);这里
    // 补一行指路——细账(逐请求 usage、cache 分列、工具流水)在轨迹里,
    // stderr 出声,不污染被重定向的 stdout。
    std::cerr << lubancode::cli::trf("oneshot.ledger_note", oneshot_session_id) << "\n";
    // --output 收口导出(Harbor Harness 派生 JSONL 单 §二/§七):canonical
    // 账封完再做纯函数投影 + 原子写;导出失败绝不把成功执行冒充完整评测
    // 记录——执行成(0)而导出败给稳定导出失败码 3;执行本来败就照原
    // 退出码还(评测侧拿 outcome 分型,不靠退出码倒推)。close 没写成 run
    // terminal 的,投影按 Journal 事实落 partial,不装 clean success。
    if (!harness_output.empty()) {
        const lubancode::trajectory::HarnessExportOptions harness_options;
        const auto harness_report = lubancode::trajectory::ExportSessionHarnessV1(
            oneshot_ledger->session_dir(), lubancode::tools::Utf8ToPath(harness_output),
            harness_options, status);
        if (harness_report.ok()) {
            // 收据行:稳定可解析,不进 i18n(adapter 拿它对账 SHA-256 与落点)。
            std::cerr << "[harness-export] schema=" << harness_report.schema
                      << " schema_version=" << harness_report.schema_version
                      << " session_id=" << harness_report.session_id
                      << " records=" << harness_report.records
                      << " sha256=" << harness_report.sha256
                      << " path=" << lubancode::tools::PathToUtf8(harness_report.target) << "\n";
        } else {
            std::cerr << lubancode::cli::trf("oneshot.harness_export_failed",
                                             harness_report.error_code, harness_report.message)
                      << "\n";
            std::cerr << "[harness-export] error_code=" << harness_report.error_code
                      << " session_id=" << oneshot_session_id << "\n"
                      << "[harness-export] retry: lubancode trajectory export "
                      << oneshot_session_id << " --format harness-v1 --output " << harness_output
                      << "\n";
            if (status == 0) {
                return 3;  // 稳定导出失败码:成功执行不得冒充完整评测记录
            }
        }
    }
    return status;
}

}  // namespace lubancode::app
