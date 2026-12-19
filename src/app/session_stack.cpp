// 组合根装配件的实现(会话终章):原 TerminalSessionController 构造函数的
// 装配段逐字搬来(初始化列表进了 SessionStack 的构造函数,函数体进了
// BuildSessionStack),行为一字未改——注释一并随行。
#include "app/session_stack.hpp"
#include "app/cli_tool_assembly.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <utility>

#include "agent/prompts.hpp"  // LoadSoulContentByName(魂的默认内容)
#include "app/commands/settings_commands.hpp"  // PrintBanner/PrintLubanIcon/ApplyModelCatalog
#include "app/commands/prompt_commands.hpp"    // LoadSoulContentByName(魂内容)
#include "app/commands/agent_commands.hpp"     // ComputeProjectPromptsRoot(阶段 2 Profile 项目层)
#include "app/version.hpp"                     // kVersion:包兼容性检查的当前版本
#include "cli/ask_user_prompt.hpp"         // PromptAskUser(ask_user 工具的问询;骨架拆解反弹·问题 1 搬来)
#include "cli/i18n.hpp"
#include "cli/terminal_port.hpp"
#include "config/model_catalog.hpp"
#include "config/project_instructions.hpp"
#include "evolution/promoter.hpp"  // VersionStore(阶段 4 的 store 选中版本)
#include "memory/memory_tool.hpp"
#include "package/inventory.hpp"  // ScanOptions/ScopeToString
#include "platform/console.hpp"
#include "platform/paths.hpp"
#include "tools/agent_tool.hpp"
#include "tools/ask_user.hpp"
#include "tools/path_utils.hpp"
#include "tools/registry.hpp"
#include "tools/tool_search.hpp"

namespace lubancode::app {

using lubancode::platform::CurrentDirUtf8;
using lubancode::cli::tr;
using lubancode::cli::trf;
using lubancode::cli::TermOut;

namespace {

// project memory 的装配:身份解析 + worker 起动,失败只打警告不拦会话。
// 保持原先"横幅之前完成"的次序。
std::shared_ptr<lubancode::memory::ProjectMemory> BuildProjectMemory(
    const lubancode::config::Config& config, const std::optional<std::string>& home_lubancode,
    const std::string& executable) {
    std::shared_ptr<lubancode::memory::ProjectMemory> project_memory;
    // 入参名沿用 home_lubancode(签名不动,调用方照旧);语义上这是记忆
    // 树根——调用方传状态根(应用Worker接入单 §4.2:记忆/jobs 是运行
    // 状态,放数据根)。
    if (home_lubancode.has_value()) {
        auto identity = lubancode::memory::ResolveProjectIdentity(
            std::filesystem::current_path(), lubancode::tools::Utf8ToPath(*home_lubancode));
        if (identity.has_value()) {
            project_memory = std::make_shared<lubancode::memory::ProjectMemory>(
                std::move(*identity), lubancode::tools::Utf8ToPath(*home_lubancode),
                MemoryOptionsFromConfig(config.memory), executable);
            if (project_memory->generate_enabled()) {
                // 修复单 §五 A:改走共享监督器——盘上有遗留 job 才拉 worker,
                // 活 worker 在就合并唤醒;只有真启动失败才打警告(退避/无
                // 待写不算失败)。
                const auto launched = project_memory->EnsureWorkerRunning();
                if (launched.state == lubancode::memory::MemoryWorkerLaunchState::StartFailed) {
                    TermOut() << trf("cmd.memory.worker_failed", launched.error) << "\n";
                }
            }
        } else if (config.memory.enabled) {
            TermOut() << trf("cmd.memory.project_failed", identity.error()) << "\n";
        }
    }
    return project_memory;
}

// ---- Package 会话钉快照(统一封装单阶段 3;阶段 6 起快照是真身) ----
// 会话技能清单:两趟。第一趟裸扫 standalone(官方/用户/项目五处),名单
// 喂包挂载的兜底账;第二趟带包根合出正式清单——packaged 技能以 canonical
// 名并表,standalone 结果一字不变(无包时第二趟与第一趟同源同果)。
std::vector<lubancode::tools::SkillMeta> LoadSessionSkills(
    const std::optional<std::string>& home_dir, const std::optional<std::string>& official_skills_dir,
    const lubancode::package::PackageSnapshot& package_snapshot) {
    return lubancode::tools::LoadSkills(CurrentDirUtf8(), home_dir, official_skills_dir,
                                        lubancode::package::MountSkillRoots(package_snapshot.mount()));
}

// 启动折第一份快照(阶段 6):信任账在此钉住——读不动警告直打 + 空白续
//(谁都没批,code 件一律待信任,拦得住);reload 复用这份钉住的账(见
// 控制器的 ReloadPackages),code 门禁会话启动定终身(契约 §7.1)。
std::shared_ptr<const lubancode::package::PackageSnapshot> BuildStartupPackageSnapshot(
    const lubancode::config::Config& config, const std::vector<std::string>& package_dirs,
    bool hermetic) {
    lubancode::package::PackageTrustSnapshot trust;
    if (const auto path = lubancode::package::PackageTrustStore::DefaultStorePath();
        path.has_value()) {
        auto [store, load_error] = lubancode::package::PackageTrustStore::Load(path);
        if (load_error.has_value()) {
            TermOut() << "[package] " << *load_error << "\n";
        }
        trust = store.Snapshot();
    }
    return lubancode::package::BuildPackageSnapshot(
        BuildSessionPackageMountInput(config, package_dirs, trust, nullptr, hermetic),
        /*generation=*/1);
}

}  // namespace

// baseline 指令串(作用域单 P0):Resolver 的链投影。与旧
// LoadProjectInstructions 同一只手出账,格式逐字节一致。
// P1-2:链上每份文档的路径一并带出(UTF-8),喂 PromptSourceLedger。
static std::vector<std::string> BuildBaselineSources(const lubancode::config::ProjectInstructionResolver& resolver,
                                                     const std::filesystem::path& cwd) {
    std::vector<std::string> sources;
    for (const std::filesystem::path& source : resolver.ResolveForPath(cwd).sources) {
        sources.push_back(lubancode::tools::PathToUtf8(source));
    }
    return sources;
}
static std::string BuildBaselineInstructions(const lubancode::config::ProjectInstructionResolver& resolver,
                                             const std::filesystem::path& cwd) {
    return resolver.ResolveForPath(cwd).content;
}

// 首版语义:启动扫描装配一次,运行中目录变化不热生效——下回启动(或
// /package reload 重折)才见(单子 §十二)。四层根与 /package 命令的
// BuildScanOptions 同一套口径:home 的 packages、项目 .lubancode/packages、
// 官方目录、--package-dir 的 dev 层。包外短引用的兜底账喂 config 的
// mcpServers 键与 builtin Agent 两名;standalone 技能名在 LoadSessionSkills
// 的第一趟里扫。信任账由调用方钉(启动读一次;reload 复用,见控制器);
// 启停账每次现读(disable 只落账不拆在跑的,重折时才见效)。
lubancode::package::PackageMountInput BuildSessionPackageMountInput(
    const lubancode::config::Config& config, const std::vector<std::string>& package_dirs,
    const lubancode::package::PackageTrustSnapshot& pinned_trust, std::vector<std::string>* warnings,
    bool hermetic) {
    lubancode::package::PackageMountInput input;
    lubancode::package::ScanOptions& scan = input.scan;
    if (!hermetic) {
        if (const auto home_lubancode = lubancode::config::HomeLubancodeDir(); home_lubancode.has_value()) {
            scan.user_root = lubancode::platform::Utf8ToPath(*home_lubancode) / "packages";
        }
    }
    scan.project_root = std::filesystem::current_path() / ".lubancode" / "packages";
    if (const auto official = lubancode::platform::OfficialPackagesDir(); official.has_value()) {
        scan.official_root = lubancode::platform::Utf8ToPath(*official);
    }
    for (const std::string& dir : package_dirs) {
        if (!dir.empty()) {
            scan.dev_roots.push_back(lubancode::platform::Utf8ToPath(dir));
        }
    }
    if (const auto version = lubancode::package::ParseSemVer(kVersion); version.has_value()) {
        scan.current_lubancode = *version;
    }
#if defined(_WIN32)
    scan.current_platform = "windows";
#elif defined(__APPLE__)
    scan.current_platform = "macos";
#else
    scan.current_platform = "linux";
#endif
    for (const auto& [name, server] : config.mcp_servers) {
        (void)server;
        input.external.mcp_servers.insert(name);
    }
    input.external.agents.insert("general-purpose");
    input.external.agents.insert("Explore");
    // 只取名单喂信任扫描输入——冲突播报归正式装配那一趟(RefreshSkills/
    // LoadSessionSkills),这里静默,否则同名冲突每扫一遍播一遍。
    for (const auto& meta : lubancode::tools::LoadSkills(
             CurrentDirUtf8(),
             hermetic ? std::nullopt : lubancode::config::PersonalMaterialsHomeDir(),
             lubancode::platform::OfficialSkillsDir(), {},
             /*report_collisions=*/false)) {
        input.external.skills.insert(meta.name);
    }
    input.trust = pinned_trust;
    // 启停账的只读快照(阶段 6):每次折输入现读——enable/disable 只落账,
    // 生效靠下一折(下回启动或 reload)。读不动警告 + 按全启用续(启停是
    // "别挂谁"的账,不是放行账,缺省态是启用)。
    if (!hermetic) {
        if (const auto path = lubancode::package::PackageStateStore::DefaultStatePath(); path.has_value()) {
            auto [store, load_error] = lubancode::package::PackageStateStore::Load(path);
            if (load_error.has_value()) {
                if (warnings != nullptr) {
                    warnings->push_back("[package] " + *load_error);
                } else {
                    TermOut() << "[package] " << *load_error << "\n";
                }
            }
            input.state = store.Snapshot();
        }
        AddEvolutionStoreSelections(input);
    }
    return input;
}

// evolution store 的选中版本并进挂载输入(阶段 4):哈希验完好的才递;对
// 不上的(store 内文件被手改)拒挂,警告亮给用户并指路。装配一次定终身
// ——会话钉住的就是这一份,store 里后续 promote/rollback 改的是指针账,
// 不动在跑会话的快照。
void AddEvolutionStoreSelections(lubancode::package::PackageMountInput& input) {
    // 进化指针账是运行状态,落状态根(应用Worker接入单 §4.2)。
    const auto state_root = lubancode::config::StateRootDir();
    if (!state_root.has_value()) {
        return;
    }
    const lubancode::evolution::VersionStore store(
        lubancode::platform::Utf8ToPath(*state_root) / "package-store");
    const lubancode::evolution::VersionStore::Snapshot snapshot = store.BuildSnapshot();
    input.store_candidates = store.ScanSelectedCandidates();
    // 哈希对不上的从挂载候选里剔出去(发现账归 /package list,挂载只收完好的)。
    for (const auto& entry : snapshot.rejected) {
        input.store_candidates.erase(
            std::remove_if(input.store_candidates.begin(), input.store_candidates.end(),
                           [&](const lubancode::package::PackageCandidate& candidate) {
                               return candidate.dir_name == entry.package_id;
                           }),
            input.store_candidates.end());
        TermOut() << "警告: evolution store 里 " << entry.package_id << "@" << entry.version
                  << " 与安装账对不上,拒挂。" << entry.note << "\n";
    }
}

// ---- 窄口 ----
lubancode::tools::ToolRegistry& SessionStack::registry() { return tool_runtime->main_registry(); }
lubancode::tools::ToolRegistry& SessionStack::sub_registry() { return tool_runtime->sub_registry(); }
lubancode::tools::AgentTool* SessionStack::agent_tool() { return tool_runtime->agent_tool(); }
const std::shared_ptr<lubancode::tools::TodoListState>& SessionStack::todo_state() {
    return tool_runtime->todo_state();
}
const std::shared_ptr<std::set<std::string>>& SessionStack::loaded_tools() {
    return tool_runtime->loaded_tools();
}
const std::vector<McpServerRuntime>& SessionStack::mcp_servers() { return tool_runtime->mcp_servers(); }
std::optional<lubancode::lsp::Manager>& SessionStack::lsp_manager() { return tool_runtime->lsp_manager(); }
const std::vector<PluginMountInfo>& SessionStack::plugin_mounted() { return tool_runtime->plugin_mounted(); }
const std::vector<std::string>& SessionStack::plugin_warnings() { return tool_runtime->plugin_warnings(); }
const std::function<bool(const lubancode::tools::Tool&)>& SessionStack::main_tool_filter() {
    return tool_runtime->main_tool_filter();
}
const std::function<bool(const lubancode::tools::Tool&)>& SessionStack::sub_tool_filter() {
    return tool_runtime->sub_tool_filter();
}

lubancode::tools::DetachedAgentBackend SessionStack::BuildDetachedBackend() const {
    lubancode::tools::DetachedAgentBackend out;
    out.backend = BuildBackend(config_result.config);
    out.provider = active_provider;
    out.request_profile.model = *current_model;
    out.request_profile.reasoning_effort = *current_think;
    if (const auto* entry = model_catalog.FindByProviderAndSlug(active_provider, *current_model);
        entry != nullptr) {
        out.request_profile.reasoning =
            lubancode::config::AdaptReasoningForWire(entry->reasoning, config_result.config.wire);
    }
    // 跨轮保留选择随后台快照走(P1):派出那一刻抄一份,与 effort 同一套
    // 覆盖规矩——后台任务不该中途被会话层的 /think history 改了形状。
    out.request_profile.reasoning_history = *current_think_history;
    out.model_instructions = *current_model_instructions;
    // Soul 会话冻结单 P0(§5.3):子代理 inherit 吃父会话已采用的快照
    //(soul_session),不吃 configured 默认(current_soul)——父 pending
    // 不泄漏给子代理;派工必在父首请求之后,那时快照已锁定定格。
    out.soul = soul_session->content;
    return out;
}

std::unique_ptr<lubancode::tools::ToolRegistry> SessionStack::BuildDetachedRegistry() const {
    return std::make_unique<lubancode::tools::ToolRegistry>(BuildBaseToolRegistry(detached_skills, detached_search));
}

std::function<lubancode::tools::DetachedAgentBackend()> SessionStack::BuildFrozenBackendSpawner() const {
    // P0-3 冻结快照:闭包拷值,不捕会话活引用。model/think/history/指令
    // 在"这只父任务派出"当刻定格(单子 §4.3:子环境是父环境的冻结快照,
    // 后台线程不回头读主会话正在变的活账);config 用会话定格份。
    // Soul 会话冻结单 P0:魂走共享指针按派工当刻读——它要的是"父已采用
    // 的快照"(锁定后定格),构造时的拷值会钉死在会话起手的默认上,父
    // 会话锁定前 /soul 改的草稿、resume 恢复的快照都进不来。派工必在
    // 父首请求后,读到的一定是已锁定快照;读这一下仍在主线程派工当口,
    // 后台线程拿到的是拷贝,活账不被回读(§4.3 同款纪律)。
    const auto config = frozen_backend_config;
    const std::string provider = active_provider;
    const std::string model = *current_model;
    const std::string think = *current_think;
    const auto history = *current_think_history;
    lubancode::api::ReasoningConfig reasoning;
    if (const auto* entry = model_catalog.FindByProviderAndSlug(active_provider, model);
        entry != nullptr) {
        const lubancode::config::Wire wire =
            config != nullptr ? config->wire : config_result.config.wire;
        reasoning = lubancode::config::AdaptReasoningForWire(entry->reasoning, wire);
    }
    const std::string instructions = *current_model_instructions;
    const auto soul = soul_session;
    return [config, provider, model, think, history, reasoning = std::move(reasoning), instructions, soul]()
               -> lubancode::tools::DetachedAgentBackend {
        lubancode::tools::DetachedAgentBackend out;
        if (config != nullptr) {
            out.backend = lubancode::app::BuildBackend(*config);
        }
        out.provider = provider;
        out.request_profile.model = model;
        out.request_profile.reasoning_effort = think;
        out.request_profile.reasoning = reasoning;
        out.request_profile.reasoning_history = history;
        out.model_instructions = instructions;
        out.soul = soul->content;
        return out;
    };
}

// 构造 = 原控制器初始化列表的装配(成员声明序即装配序)。
SessionStack::SessionStack(const InteractiveSessionOptions& options)
    : config_result(options.config_result),
      model_catalog(options.model_catalog),
      home_dir(options.harness_spec.features.hermetic ? std::nullopt
                                                      : lubancode::config::PersonalMaterialsHomeDir()),
      official_skills_dir(lubancode::platform::OfficialSkillsDir()),
      package_snapshot(BuildStartupPackageSnapshot(config_result.config, options.package_dirs,
                                                   options.harness_spec.features.hermetic)),
      skills(options.harness_spec.features.skills
                 ? LoadSessionSkills(home_dir, official_skills_dir, *package_snapshot.load())
                 : std::vector<lubancode::tools::SkillMeta>{}),
      skills_segment(options.harness_spec.features.skills
                         ? lubancode::tools::BuildSkillsPromptSegment(skills)
                         : std::string()),
      home_lubancode(lubancode::config::HomeLubancodeDir()),
      prompts_dir((!options.harness_spec.features.hermetic && home_lubancode.has_value())
                      ? (*home_lubancode + "/prompts")
                      : std::string()),
      project_memory(options.harness_spec.features.memory
                         ? BuildProjectMemory(config_result.config, lubancode::config::StateRootDir(),
                                              options.executable)
                         : nullptr),
      // 作用域单 P1/P2:Resolver 按会话口径装配——全局层(~/.lubancode/
      // AGENTS.md,存在才生效;hermetic 下剥掉)与 fallback 名单(project_doc_
      // fallback_filenames,显式配置才生效)。
      instruction_resolver([&] {
          auto resolver_opts = lubancode::config::SessionResolverOptions(
              config_result.config.project_doc_fallback_filenames);
          if (options.harness_spec.features.hermetic) {
              resolver_opts.global_instructions_path.reset();
          }
          return std::make_shared<const lubancode::config::ProjectInstructionResolver>(
              std::move(resolver_opts));
      }()),
      instruction_scope_state(std::make_shared<lubancode::tools::InstructionScopeState>()),
      // 作用域单 P0:baseline 字符串改由共用的 Resolver 出账(project_docs 关时不注)。
      project_instructions(options.harness_spec.features.project_docs
                               ? BuildBaselineInstructions(*instruction_resolver,
                                                           std::filesystem::current_path())
                               : std::string()),
      project_instruction_sources(options.harness_spec.features.project_docs
                                      ? BuildBaselineSources(*instruction_resolver,
                                                             std::filesystem::current_path())
                                      : std::vector<std::string>{}),
      global_skills_root((!options.harness_spec.features.hermetic && home_lubancode.has_value())
                             ? lubancode::tools::Utf8ToPath(*home_lubancode) / "skills"
                             : std::filesystem::path()),
      project_skills_root(lubancode::tools::Utf8ToPath(CurrentDirUtf8()) / ".lubancode" / "skills"),
      real_backend(config_result.config),
      current_model(std::make_shared<std::string>(config_result.config.model)),
      current_think(std::make_shared<std::string>(config_result.config.think)),
      // 跨轮保留(P1)起手 ProviderDefault:配置文件不掺和——它是模型
      // 能力档位的事,选了 all 切到不认的模型要重校验,全局写死反而害事。
      current_think_history(std::make_shared<lubancode::api::ReasoningHistoryMode>()),
      current_model_instructions(std::make_shared<std::string>()),
      current_soul_name(options.harness_spec.features.hermetic
                            ? std::string("off")
                            : (config_result.config.soul.empty() ? "default" : config_result.config.soul)),
      current_soul(std::make_shared<std::string>(
          options.harness_spec.features.hermetic
              ? std::string()
              : LoadSoulContentByName(current_soul_name, /*warn=*/true))),
      // Soul 会话冻结单 P0:开场的会话快照 = configured 默认值的定格拷贝,
      // 未锁定(/soul 在首请求前可改草稿;锁定后定格,见 §5.1)。此后
      // current_* 是默认值活账,soul_session 是本会话账,两本分开走。
      soul_session(std::make_shared<lubancode::runtime::SessionSoulSnapshot>(
          lubancode::runtime::SessionSoulSnapshot{
              current_soul_name, *current_soul,
              options.harness_spec.features.hermetic ? "harness:hermetic" : ("config:" + current_soul_name),
              lubancode::runtime::SessionSoulContentHash(*current_soul),
              /*revision=*/0, /*locked=*/false})),
      wrapped_backend(real_backend, options.theme, options.spinner_enabled),
      context_tracker(config_result.config.context_window_tokens),
      detached_skills(skills),
      detached_search(config_result.config.search),
      active_provider_write_path(
          config_result.sources.active_provider == lubancode::config::Source::ProjectConfigFile
              ? config_result.project_config_file_path
              : std::nullopt),
      frozen_backend_config(std::make_shared<const lubancode::config::Config>(config_result.config)) {}

std::unique_ptr<SessionStack> BuildSessionStack(const InteractiveSessionOptions& options) {
    std::unique_ptr<SessionStack> stack = std::make_unique<SessionStack>(options);
    lubancode::config::Config& config = stack->config_result.config;
    const lubancode::cli::Theme& theme = options.theme;
    const bool spinner_enabled = options.spinner_enabled;

    // 旧单端字段和某条 provider 完全对上时,起手就把它认作当前端。这样
    // /provider list 的标记和"当前端不能删"都不留空档。
    const bool environment_unbound = lubancode::config::EnvironmentOverridesActiveProvider(
        config, stack->config_result.sources, config.active_provider);
    stack->active_provider = environment_unbound
                                 ? std::string()
                                 : lubancode::config::BoundProviderName(config, config.active_provider);
    if (stack->active_provider.empty() && !environment_unbound) {
        for (const auto& provider : config.providers) {
            if (provider.wire == config.wire && provider.base_url == config.base_url &&
                provider.model == config.model) {
                stack->active_provider = provider.name;
                break;
            }
        }
    }

    // 统一模型路由(模型分工第一期):后台小活(压缩/抽取/标题)按
    // TaskKind 取路由,usage 分角色记账。配置有歧义(compact_model 与
    // cheap_model 同写之类)时把 MergeConfig 记的提示打出来——路由看得见。
    stack->model_router = std::make_unique<lubancode::app::ModelRouterService>(
        stack->config_result, stack->real_backend, stack->current_model, stack->active_provider,
        &stack->model_catalog);
    for (const std::string& notice : stack->config_result.model_role_notices) {
        TermOut() << theme.stats << "[模型路由] " << notice << theme.reset << "\n";
    }

    // 图标只在真控制台打(管道/重定向不打装饰字符),横幅本身不受这条限制。
    if (spinner_enabled) {
        PrintLubanIcon(theme);
    }
    PrintBanner(config, theme);

    // 模型目录:启动时当前模型就在目录里,同样应用 default_think /
    // context_window / base_instructions——但用户显式配过的字段(Source
    // 不是内置默认值)不动。打印紧跟横幅,干了什么一眼看全。
    ApplyModelCatalog(options.model_catalog, *stack->current_model,
                      /*think_explicit=*/stack->config_result.sources.think != lubancode::config::Source::Default,
                      /*window_explicit=*/stack->config_result.sources.context_window_tokens !=
                          lubancode::config::Source::Default,
                      stack->current_think, stack->context_tracker, stack->current_model_instructions);

    // stream_usage 启动诊断提醒(缓存诊断单):chat wire 且没人声明过这个
    // 能力,token/缓存统计可能恒为 0。只提醒,不发请求。
    if (config.wire == lubancode::config::Wire::ChatCompletions && !config.stream_usage_declared) {
        TermOut() << theme.stats << tr("doctor.startup.stream_usage_hint") << theme.reset << "\n";
    }

    // 陈房清扫(0.27.x):只清 agent- 前缀、超过 3 天没动静的隔离子代理房;
    // 有活(改动/自有提交)的跳过,锁着的先放,用户手起的房永不碰。
    if (const auto stale_root = lubancode::cli::FindRepositoryRoot(std::filesystem::current_path())) {
        const auto cleanup = lubancode::cli::CleanStaleAgentWorktrees(*stale_root, std::chrono::hours(72));
        if (cleanup.removed > 0) {
            TermOut() << theme.stats << trf("cmd.worktree.cleaned", cleanup.removed) << theme.reset << "\n";
        }
    }

    // 工具全栈:三表 + MCP/插件/LSP/agent/todo/ask_user/memory/tool_search
    // 的装配全收进 ToolRuntime(引用寿命由成员声明顺序保住),交互与单发
    // 共用一套;会话可变的钩子在下面接着灌。
    lubancode::app::ToolRuntime::Options runtime_options;
    runtime_options.harness = options.harness_spec;
    runtime_options.with_explore = true;
    runtime_options.with_ask_user = spinner_enabled;
    runtime_options.ask_user_handler = [theme](const lubancode::tools::AskUserQuestion& question) {
        return lubancode::cli::PromptAskUser(question, theme);
    };
    runtime_options.memory = stack->project_memory;
    runtime_options.worktree_session = &stack->worktree_session;
    // Package 会话钉快照递进工具栈(阶段 6 换供应商口):构造时取一次跑
    // code 挂载事务(只在会话启动跑);agent 工具派发时每派发现取——
    // reload 换档后下一次装配即见新账,在跑引用各自钉着旧 shared_ptr。
    // SessionStack 持槽,活得比 ToolRuntime 久。
    runtime_options.package_snapshot = [raw = stack.get()] {
        return raw->CurrentPackageSnapshot();
    };
    // worktree 工具的两道硬确认(进园子外的房、脏房强删)走自己的问话通道,
    // 不经三档确认——确认档压不住这一问,管道模式没人可问就拒。
    runtime_options.worktree_confirm = [theme_ref = &theme](const std::string& question) -> std::optional<bool> {
        if (!lubancode::platform::StdinIsInteractive() ||
            !lubancode::platform::ProbeStdoutConsole().is_console) {
            return std::nullopt;
        }
        const lubancode::cli::StreamFooterSuspendScope footer_suspend;
        const lubancode::cli::Theme& ask_theme = *theme_ref;
        const auto answer = lubancode::cli::ReadLine(ask_theme.confirm + question + ask_theme.reset, ask_theme,
                                                     /*esc_rejects=*/true);
        return answer.has_value() && (*answer == "y" || *answer == "Y");
    };
    runtime_options.on_worktree_moved = [raw = stack.get()](const std::string& reason) {
        if (raw->after_worktree_moved) {
            raw->after_worktree_moved(reason);
        }
    };
    // 动态工具 P3(Claude NativeReference·§四/红线 2):有效模式在装配层
    // 判——wire=anthropic + 目录 deferred_tools 声明两道门都过才算 native,
    // 不按厂名猜;门不开而配置点名要 native 时大声报 denial 并回落
    // legacy_expand(不悄悄换路)。解析结果整份递给 ToolRuntime。
    {
        const lubancode::config::ModelCatalogEntry* model_entry =
            options.model_catalog.FindByProviderAndSlug(stack->active_provider, *stack->current_model);
        if (model_entry == nullptr) {
            model_entry = options.model_catalog.FindBySlug(*stack->current_model);
        }
        const lubancode::config::DeferredToolsCapability native_capability =
            lubancode::config::ClassifyNativeToolSearch(model_entry);
        const lubancode::tools::DeferredToolModeResolution resolution = lubancode::tools::ResolveDeferredToolMode(
            config.deferred_tool_mode, config.wire == lubancode::config::Wire::Anthropic,
            native_capability.declared && native_capability.tool_reference,
            native_capability.server_tool_search);
        if (!resolution.native_denial.empty()) {
            TermOut() << theme.error << "[tool_search] " << resolution.native_denial << theme.reset << "\n";
        }
        // 动态工具 P4:"auto" 档落 native 时给一行生效说明(与 denial 同通道,
        // 淡色)——能力驱动落了原生档,用户该知道怎么强制回通用路。
        if (!resolution.mode_note.empty()) {
            TermOut() << theme.stats << "[tool_search] " << resolution.mode_note << theme.reset << "\n";
        }
        runtime_options.deferred_mode = resolution.mode;
        runtime_options.native_server_tool_search = resolution.server_tool_search;
    }
    stack->tool_runtime.emplace(
        config, stack->wrapped_backend, stack->skills, stack->skills_segment,
        ResolveCliToolAssemblyPlan(CurrentDirUtf8()), std::move(runtime_options),
        MakeCliToolAssemblyDiagnosticSink(theme, std::cout));

    // 动态工具 P1 修的装配次序 bug:延迟启停/模式先落账、再接子代理的线。
    // 从前 sub_deferral 在赋值之前就被下面的接线块读走(恒 false),子代理
    // 的延迟过滤与索引段在交互路从未生效——proxy 模式的子代理接线也必须
    // 落在活账上,这里把赋值提到接线之前,legacy 路按它自家注释的意图生效。
    stack->main_deferral = stack->tool_runtime->main_deferral();
    stack->sub_deferral = stack->tool_runtime->sub_deferral();
    stack->main_proxy = stack->tool_runtime->main_proxy_enabled();
    stack->sub_proxy = stack->tool_runtime->sub_proxy_enabled();
    stack->main_native = stack->tool_runtime->main_native_enabled();
    stack->sub_native = stack->tool_runtime->sub_native_enabled();
    stack->native_server_tool_search = stack->tool_runtime->native_server_tool_search();
    stack->tool_search_threshold = config.tool_search_threshold;
    stack->tool_search_token_floor = config.tool_search_token_floor;

    if (stack->agent_tool() != nullptr) {
        // ApplyModelCatalog 已更新 context_tracker 的有效窗口,而 ToolRuntime
        // 构造时仍按 config.context_window_tokens(默认 256k)初始化;这里同步
        // 一次,避免启动期主会话 1M 而子代理卡在 256k。
        stack->agent_tool()->SetContextWindowTokens(stack->context_tracker.window_tokens());
        // execution_mode=auto 的缺省走向:交互会话里独立探索型任务默认后台
        // (结论稍后送达),模型非等结果不可时显式写 foreground。管道/单发
        // 不设这个,auto 等价前台。
        stack->agent_tool()->SetBackgroundByDefault(true);
        // 每个后台任务各造一份 HTTP client 与基础工具表。取配置/模型/魂时
        // 正在主线程的 agent 工具调用里,拷贝完才起线程,不跨线程读这些
        // 会话可变字段。
        stack->agent_tool()->SetDetachedBackendFactory([raw = stack.get()]() {
            return raw->BuildDetachedBackend();
        });
        stack->agent_tool()->SetDetachedRegistryFactory([raw = stack.get()]() {
            return raw->BuildDetachedRegistry();
        });
        // 嵌套后台孩子的冻结后端工厂源(P0-3):每只后台任务起跑当口取一次,
        // 之后那棵树的后台孩子都用这份定格材料各造独立 client——后台子代理
        // 真能再派后台,且不读会话活账。
        stack->agent_tool()->SetFrozenBackendSpawnerSource([raw = stack.get()]() {
            return raw->BuildFrozenBackendSpawner();
        });
        // 墙钟兜底(规格三):整轮上限从 subagent.wall_clock_timeout_secs 来
        // (项目级压全局,都没写用公开默认 1800s;0 = 不限)。
        stack->agent_tool()->SetWallClockTimeout(
            config.subagent.wall_clock_timeout_secs.value_or(
                lubancode::config::kDefaultSubagentWallClockTimeoutSecs));
        // 提示词运行时化:子代理系统提示同机制(features 模块用户文件优先)。
        // Prompt Profile(阶段 2):项目层根一并递进去——自定义 Agent 点名
        // Profile 时,"项目选中覆盖"这层才用得上,default 上下文不受影响。
        // 统一 Package 封装单阶段 3:包层 Profile 根同进——packaged Agent
        // 点名的 canonical Profile 在包根里解析。
        stack->agent_tool()->SetPromptsDir(stack->prompts_dir);
        stack->agent_tool()->SetProjectPromptsRoot(lubancode::app::ComputeProjectPromptsRoot());
        stack->agent_tool()->SetPackageProfileRoots(
            lubancode::package::MountProfileRoots(stack->CurrentPackageSnapshot()->mount()));
        stack->agent_tool()->SetProjectInstructions(stack->project_instructions);
        // 作用域单 P0:子代理与主代理共用同一只 Resolver;各自自持已见
        // 指纹账(RunTask 里现起)。
        stack->agent_tool()->SetInstructionResolver(stack->instruction_resolver);
        if (stack->sub_deferral) {
            stack->agent_tool()->SetToolFilter(stack->sub_tool_filter());
            // 动态工具 P1:legacy 路才注逐请求刷新的延迟索引段;proxy/native
            // 路的索引段恒空(单子 §8.1——不把"尚未 loaded 的全部名字"拼进
            // system,proxy 的 tool_search 自己握 catalog,native 的发现走
            // provider 服务端搜索),绝不给 system 塞动态段。
            if (!stack->sub_proxy && !stack->sub_native) {
                stack->agent_tool()->SetDeferredIndexProvider([raw = stack.get()]() {
                    return lubancode::tools::BuildDeferredToolsIndexSegment(raw->sub_registry(),
                                                                            *raw->loaded_tools());
                });
            }
        }
        // 子代理侧的 proxy 接线(resolver + 执行资格):AgentTool 逐任务灌进
        // 子代理的皮。proxy 没开时不设,子代理行为与从前一字不差。native 路
        // 不设 resolver(没有本地 tool_ref);子代理皮从 main 拷贝时带上
        // native_deferred_tools 与 request.server_tool_search(RebuildLoop)。
        if (stack->sub_proxy) {
            stack->agent_tool()->SetToolRefResolver(stack->tool_runtime->sub_tool_ref_resolver());
            stack->agent_tool()->SetToolExecutionPolicy(stack->tool_runtime->sub_execution_policy(),
                                                        stack->tool_runtime->sub_execution_denial());
        }
    }
    if (stack->main_deferral) {
        TermOut() << theme.stats
                  << trf(stack->main_native ? "tool_search.native_enabled"
                          : stack->main_proxy ? "tool_search.proxy_enabled"
                                              : "tool_search.enabled",
                          stack->tool_search_threshold)
                  << theme.reset << "\n";
        // 动态工具 P4·§十三 P4-4:legacy 档明标 cache-hostile——未配置的
        // 默认档就是它(空串 = legacy_expand 现状),迁移窗内启动横幅如实
        // 告知并指路 proxy_reference(单子:"legacy 留一版迁移窗,启动与
        // 文档明标 cache-hostile")。deferral 没启用就没有 legacy 行为可言
        //(外层 if 拦住);proxy/native 档本就守恒,不标。横幅文案与
        // one_shot.cpp 单发路逐字一致。
        if (stack->tool_runtime->main_tool_mode() == lubancode::tools::DeferredToolMode::LegacyExpand) {
            TermOut() << theme.stats
                      << "[tool_search] legacy_expand 档:命中后 schema 扩写回顶层 tools 与延迟索引,断前缀"
                         "缓存(cache-hostile);迁移窗内可改 proxy_reference(前缀不断),见 "
                         "docs/reference/tools.md。"
                      << theme.reset << "\n";
        }
    }

    // 作用域单 P0(§7.1):root->cwd 基线已拼进主系统提示,同 scope 的写
    // 不重复拦。内容逐字节对上且未截断才登记——口径见 MarkBaselineSeen。
    if (options.harness_spec.features.project_docs) {
        lubancode::tools::MarkBaselineSeen(*stack->instruction_resolver, *stack->instruction_scope_state,
                                           std::filesystem::current_path(), stack->project_instructions);
    }
    return stack;
}

}  // namespace lubancode::app
