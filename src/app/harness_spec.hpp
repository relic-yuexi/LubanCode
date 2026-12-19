// 评测与消融用的一等公民分层 Harness 规格(Coding Harness 分层与消融开关):
//   - 三档预设:minimal(最薄 prompt + read_file/write_file/edit_file/run_command,
//     观察模型原生能力上限)、standard(单 Agent 标准 Coding 集 + 上下文治理 +
//     催验证)、full(全特性开启,与 minimal/standard 做严格控制变量的消融实验);
//   - 正交特性开关:memory / skills / lsp / mcp / plugins / web / subagent /
//     tool_search / ptc / compact / view_fold / goal_verify / todo /
//     project_docs / hermetic;
//   - 细粒度工具覆写:--harness-tools 支持在当前档位上 +tool/-tool 增减,或用无符号
//     列表直接锁定精确工具白名单;
//   - 默认行为守恒:未显式传 --harness-* / --hermetic / LUBANCODE_HARNESS_* 时,
//     configured=false,所有装配路径与现行产品行为逐字节一致;显式选档时默认开启
//     hermetic(屏蔽宿主机 ~/.lubancode 个人魂/法/提示词模块/全局插件污染,只保留
//     连接配置与受控项目材料;可用 --no-hermetic 或 -hermetic 显式关闭)。
//
// 纯数据 + 纯函数,零文件/网络/终端 IO,单测直钉。
#pragma once

#include <expected>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json_fwd.hpp>

namespace lubancode::app {

enum class HarnessPreset {
    Minimal,
    Standard,
    Full,
};

const char* HarnessPresetName(HarnessPreset preset);
std::optional<HarnessPreset> ParseHarnessPreset(std::string_view text);

// 十五枚正交特性开关。缺省值对应日常产品全开态(hermetic 缺省关);
// MakeHarnessSpecForPreset 按三档预设赋初值,显式选档时 hermetic 默认翻真。
struct HarnessFeatures {
    bool hermetic = false;      // 屏蔽 ~/.lubancode 个人魂/法/提示词覆盖/个人技能包插件
    bool project_docs = true;   // 仓内 AGENTS.md 基线注入与嵌套作用域写前闸
    bool todo = true;           // todo_write 工具 + features/todo.md
    bool view_fold = true;      // ContextManager 工作视图长输出无损结构折叠
    bool compact = true;        // 全局语义分区压缩(CompactTurnPartitioned)
    bool goal_verify = true;    // 单发收工前催验证续投 + 交互 goal_checkpoint 窄工具
    bool skills = true;         // 技能扫描 + skill 工具 + features/skills.md
    bool memory = true;         // ProjectMemory 召回注入 + 交互 memory_save/回合抽取
    bool lsp = true;            // lsp::Manager + lsp 工具 + features/lsp.md
    bool mcp = true;            // MCP 子进程起服/注册 + features/mcp.md
    bool plugins = true;        // 本地/包内 Lua/DLL/process 插件装载
    bool web = true;            // web_fetch / web_search + features/web.md
    bool subagent = true;       // agent / agent_message / agent_watch + Explore + 环境附录
    bool tool_search = true;    // 延迟工具挂载(proxy_reference / native_reference / legacy)
    bool ptc = true;            // programmatic_tool_calling Python 树批调用
};

// 规范化特性名(如 "subagents" -> "subagent", "verify_nudge" -> "goal_verify");
// 认不得的名字返回 nullopt(调用方明拒,绝不静默忽略拼写错误)。
std::optional<std::string_view> CanonicalHarnessFeatureName(std::string_view raw);

// 全部规范特性名清单(按稳定字典序,供报错提示与序列化共用)。
const std::vector<std::string_view>& AllCanonicalHarnessFeatureNames();

// 工具名合法性检查:内置工具名在册,或符合 mcp__<server>__<tool> /
// plugin__<id>__<tool> 扩展工具命名的才放行;拼错的内置工具名当场拒。
bool IsRecognizedHarnessToolName(std::string_view name);

struct HarnessSpec {
    // 用户是否显式启用了任何 harness 分层/消融配置(CLI 旗标或环境变量)。
    // false = 日常产品默认态(零行为偏移);true = 评测/消融受控装配态。
    bool configured = false;
    HarnessPreset preset = HarnessPreset::Full;
    // Prompt Profile 名:minimal 档默认 "minimal"(内置极简薄提示);其余档为空(默认模块树)。
    std::string prompt_profile;
    // 是否在 minimal 档收起非必要的宿主模式铺垫(modes/default.md 与教练式无人值守段,
    // 改用纯环境事实说明;Plan 模式开启时仍强制保留 modes/plan.md 只读契约)。
    bool minimal_host_framing = false;
    HarnessFeatures features;

    // 内置工具基础白名单:
    //   - nullopt: 不按名单裁剪内置基础工具(full 档默认),各扩展域按 features 开关走;
    //   - 非空: 只有集合内的工具允许注册(minimal 档初始为 read_file/write_file/
    //     edit_file/run_command 四件套;standard 档为单 Agent 标准内置 Coding 工具集;
    //     --harness-tools 无符号列表也会落成显式白名单)。
    std::optional<std::set<std::string>> tool_allowlist;
    // 显式工具黑名单(--harness-tools -<tool>),优先级压过 allowlist 与 features。
    std::set<std::string> tool_denylist;

    // 记录生效来源与差量账(进 --print-harness 与轨迹环境快照,便于实验复算)。
    std::vector<std::string> applied_feature_deltas;
    std::vector<std::string> applied_tool_deltas;

    // 判断某只工具在本场 HarnessSpec 下是否允许装载。同时核对:
    //   1. tool_denylist(一票否决);
    //   2. 所属特性总闸(如 skill 归 features.skills, mcp__* 归 features.mcp);
    //   3. tool_allowlist(若有值则必须在白名单内;但通过 +feature 打开的域工具在
    //      Make/Resolve 阶段已自动同步放行,不要求用户重复敲两次)。
    bool AllowsTool(std::string_view tool_name) const;

    // 规范 JSON 表示(字段固定、集合有序)与对应的 SHA-256 指纹。
    nlohmann::json ToJson() const;
    std::string SpecSha256() const;
};

// 按三档预设生成基线规格(configured=true, hermetic 默认开启)。
HarnessSpec MakeHarnessSpecForPreset(HarnessPreset preset);

// 解析入参(纯函数,不直接读进程环境——env 值由调用方读好传入,便于单测无副作用覆盖)。
struct HarnessResolveInput {
    std::optional<std::string> cli_profile;
    std::vector<std::string> cli_feature_specs;
    std::vector<std::string> cli_tool_specs;
    bool cli_hermetic = false;
    bool cli_no_hermetic = false;
    std::optional<std::string> env_profile;   // LUBANCODE_HARNESS_PROFILE
    std::optional<std::string> env_features;  // LUBANCODE_HARNESS_FEATURES
    std::optional<std::string> env_tools;     // LUBANCODE_HARNESS_TOOLS
};

// 解析与交叉校验:
//   1. CLI profile 优先于 env_profile;都没给但给了 feature/tool/hermetic 差量时,
//      以 full 为基座叠加(configured=true,未显式指定 hermetic 时保持原值或跟旗标);
//   2. feature 差量顺序:先 env_features,后 cli_feature_specs(CLI 压过 env);
//      每项可逗号分隔,必须带 '+' 或 '-' 前缀(如 "+verify_nudge,-compact");
//   3. --hermetic / --no-hermetic 在 feature 差量之后最终拍板(两者同传报错);
//   4. tool 差量顺序:先 env_tools,后 cli_tool_specs;支持两种写法(不可混在同一段里):
//      - 增减模式:"+search,-write_file"(全部带 +/-);
//      - 精确白名单模式:"read_file,edit_file,run_command"(全部不带 +/-);
//   5. 依赖闭环校验:若点名放行某特性专属工具(如 +skill / +lsp / +agent / +mcp__x__y),
//      而对应特性总闸处于关闭态,立即报错拒绝——防止"以为挂上了其实被总闸掐掉"。
std::expected<HarnessSpec, std::string> ResolveHarnessSpec(const HarnessResolveInput& input);

}  // namespace lubancode::app
