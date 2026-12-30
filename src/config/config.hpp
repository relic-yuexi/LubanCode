// 配置来源四类,优先级从高到低:
//   1) LUBAN_ / LUBANCODE_ 专属环境变量(LUBAN_BASE_URL / LUBAN_API_KEY /
//      LUBAN_MODEL 优先于同字段的 LUBANCODE_*；其余仍为 LUBANCODE_*)
//   2) 项目级配置文件 <cwd>/.lubancode/config.json
//   3) 全局配置文件 <主目录>/.lubancode/config.json
//   4) 内置默认值
// 按字段逐个取值,不是整套配置一刀切。base_url/api_key/model 没有内置
// 默认值,四类都没配到时保持为空,由真正发请求前的校验给出指引。
//
// 配置文件住在 .lubancode/ 下；旧位置的迁移规则见 LoadFileConfig。
// 加载逻辑拆成两半:纯函数 MergeConfig 只管合并,LoadFromEnv 才读环境和磁盘。

#pragma once

#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// extra_body 要在 ProviderConfig/Config 里存一份实打实的 nlohmann::json
// object(不是指针/引用),json_fwd.hpp 那种前向声明不够用,得换成全量头。
#include <nlohmann/json.hpp>

// hooks schema 2 的事件枚举(HooksConfig.events 的键)。events.hpp 自身零
// 依赖,不会把 hooks 层的执行逻辑拖进 config。
#include "hooks/events.hpp"

// FD-04 配置提交链:WriteConfigObjectAtomicPhased 的回执/错误类型(叶子
// 头,只带 <expected>/<filesystem>/<string>,不给 config.hpp 添新依赖边)。
#include "platform/atomic_write.hpp"

// 渠道配置段(多渠道消息接入单阶段 2):channels 顶层段的结构体与严格
// 解析住在 channel 纯合同库,这里只引用(依赖方向:config -> channel,
// channel 不反向 include config)。
#include "channel/channel_config.hpp"

// 模型协议窄合同(FD-05):Wire 枚举与四枚网络超时默认值住在零依赖的
// config/model_protocol.hpp——四家 API client 与 ListModels 只引那枚小头,
// 不再拖整份配置合同。本头 include 它,下列 Config/ProviderConfig 的字段
// 与默认值照旧可见(单一真源,不另抄常量)。
#include "config/model_protocol.hpp"

namespace lubancode::config {

// Wire(协议方言枚举)已随 FD-05 搬去 config/model_protocol.hpp(本头
// include 它,config::Wire 照旧可见);规范名/别名的完整注释随定义在
// 那边,配置字符串层的解析(ParseProviderWire/ProviderWireName)仍在本头。

// 一个字段的值最终是从哪一级配置来的,--config 诊断输出用。
// 配置文件分两级:项目级 <cwd>/.lubancode/config.json 压过全局
// <主目录>/.lubancode/config.json。老的笼统 ConfigFile 拆成这两级——旧断言
// 里凡是"单文件 = 配置文件来源"的,一律映射成 ProjectConfigFile(3 参
// MergeConfig 便捷包装把那一份当项目级看待,见下)。
enum class Source {
    LubanEnv,           // LUBAN_BASE_URL / LUBAN_API_KEY / LUBAN_MODEL
    LubancodeEnv,       // LUBANCODE_ 专属环境变量
    ProjectConfigFile,  // <cwd>/.lubancode/config.json(项目级,压过全局)
    GlobalConfigFile,   // <主目录>/.lubancode/config.json(全局)
    Default,            // 内置默认值
};

// 中文说法,--config 打印用。
std::string ToString(Source source);

struct Config;
struct ConfigSources;

// active_provider 仍是一枚配置指针；若环境变量把 wire/base_url/model 中
// 任一项换成了该 provider 之外的值，运行连接便已脱钩。状态栏与 /config
// 共用这只判定，免得一边冒认旧 provider，一边又说字段来自 env。
bool EnvironmentOverridesActiveProvider(const Config& config, const ConfigSources& sources,
                                         const std::string& active_provider);

// 返回真正与当前 wire/base_url/model 三件套对得上的 provider 名；旧选择名
// 只要有一件对不上就不冒认。请求画像、模型目录与会话路由共用。
std::string BoundProviderName(const Config& config, const std::string& active_provider);

// theme 字段的内置默认值:三套内置调色板见 cli/theme.hpp,这里只存名字
// (字符串),不依赖 cli 层(依赖只许单向,config 不该反过来牵扯 cli)。
constexpr const char* kDefaultTheme = "dark";

// context_window(上下文窗口 token 数)的内置默认值:256k,decimal 换算
// (k=1000,m=1,000,000,见 ParseContextWindowTokens 注释)。M6.6 新增,是
// /context、/compact 自动触发用的"窗口大小"依据。字节轴裁剪(max_context_chars,
// 老的按字符硬切安全网)拆除后,token 窗口是上下文保护唯一的裁剪依据。
constexpr std::size_t kDefaultContextWindowTokens = 256000;

// compact_partition_count(compact 触发后把原始 turns 切成几份,末份热区)
// 的内置默认值与首版取值域(Compact 四分区单·阶段 1,§八):默认 4,允许
// 2..8,越界报错、不静默夹值。agent 层(agent/compact.hpp)有同值镜像,
// 依赖只许单向(config 不牵扯 agent),改时两处一起改。暂不设环境变量。
constexpr int kDefaultCompactPartitionCount = 4;
constexpr int kMinCompactPartitionCount = 2;
constexpr int kMaxCompactPartitionCount = 8;

// max_steps_per_turn(agent 主循环一个 turn 内跟模型来回的步数上限;旧配置
// 名 max_turns)的内置默认值。数值上跟 agent::Agent 构造函数的默认参数
// 保持一致,但 config 层不依赖 agent 层(依赖只许单向)。
//
// 默认 0 = 无上限。曾经先后是 25、100——但硬闸这个思路本身就旧了:现在的
// 模型常态是跑十几个小时的长程任务,不管定多高的数字,总有正常任务会撞
// 上去,把模型正在做的事硬掐断。跟 Claude Code 同一个待遇:默认不设上限,
// 防跑飞靠用户 ESC/Ctrl+C 打断和成本可见性(usage 汇报),而不是靠一堵矮墙。
// 想要一个硬上限的人(比如管道模式没有 ESC 可打断,想兜底防真死循环),
// 显式配一个正整数就是——闸只在"确实想要"的时候存在。
constexpr int kDefaultMaxStepsPerTurn = 0;

// anthropic 等必填 max_tokens 的 wire 在三级声明(配置 agent 段 / provider
// 声明 / 模型目录)都缺席时的公开兜底(规格"子代理与 MainAgent 同级"根因
// 一)。与 api::kRequiredMaxOutputTokensFallback、agent::kUnsetOutputReserve-
// EstimateTokens 同值同注释规矩,三处须一起改。这不是"把 4096 换一枚更大
// 的魔数":它是明说的兜底,任何一级声明都压过它;想改上限走配置,不走
// 改源码。chat/responses wire 用不到它(协议可省略,unset 就整个不发字段)。
constexpr int kDefaultRequiredMaxOutputTokens = 8192;

// max_tokens 打断在思考段时的自动续跑次数(agent.length_continuations):
// 默认 1,经实测(本机 vLLM 0.27.1 + qwen3.8-27b)一次足以让模型收束思考
// 交出工具调用或检查点;更多次是在替用户烧 token,显式配置才能加。0 = 关。
constexpr int kDefaultLengthContinuations = 1;

// 工具批执行策略(agent.tool_execution,只读工具并行与写入串行单 P2):
// "exclusive"(默认,全串行)/ "parallel_read"(连续只读段有界并行,只放
// 行审定过的内置 read_file/search)。并发上限 agent.parallel_read_concurrency
// 默认 4、取值 1..16;1 = 调度器不接管,完整串行语义。config 层不依赖
// agent 层,数值与 agent::kDefaultParallelReadConcurrency /
// kMaxParallelReadConcurrency 同值同注释规矩,改时两处一起改。
constexpr const char* kDefaultToolExecutionStrategy = "exclusive";
constexpr int kDefaultParallelReadConcurrency = 4;
constexpr int kMaxParallelReadConcurrency = 16;

// 历史图片上下文保留策略(agent.history_image_policy / agent.history_image_recent_turns):
// "always" / "recent"(默认,保留最近 3 轮原始图片) / "current" / "adaptive"。
// 与 agent::HistoryImagePolicy / kDefaultHistoryImageRecentTurns /
// kMaxHistoryImageRecentTurns 同值镜像。
constexpr const char* kDefaultHistoryImagePolicy = "recent";
constexpr int kDefaultHistoryImageRecentTurns = 3;
constexpr int kMaxHistoryImageRecentTurns = 32;

// 子代理派工治理(规格"递归派工不能再靠拿掉工具解决"):
//   max_depth  前台派工的最大嵌套深度(main=0 层,子代理=1 层,孙代理=2
//              层……)。默认 3:同级允许拆任务,但树不许无限长;用户可配
//              (subagent.max_depth),配 1 = 回到"子代理不再往下派"的老
//              行为。默认不因"子代理"身份硬锁为 1(规格原话)。
//   max_active 全局并发槽:同时跑着的子代理任务(前台 + 后台)总数上限,
//              不再每层各算各的。默认 8(旧版后台硬编码同值,现在公开
//              可配:subagent.max_active)。
constexpr int kDefaultSubagentMaxDepth = 3;
constexpr int kDefaultSubagentMaxActive = 8;

// 子代理整轮墙钟兜底(规格"detached 超时链路核查与兜底"):一只任务(含
// 续投轮)最多跑多少秒。connect/stream_idle 超时是"单请求"的闸,这道是
// "整轮"的最后一道——哪怕所有超时全失效、后端不理取消,任务也不能无限
// 占着坞行。默认 30 分钟;xhigh 长思考的合法长任务撞上它只说明该显式调大
// (subagent.wall_clock_timeout_secs),0 = 不限。
constexpr int kDefaultSubagentWallClockTimeoutSecs = 1800;

constexpr std::size_t kDefaultMemoryMaxIndexBytes = 16 * 1024;
// 召回预算收紧(规格"召回只送命中，不送整份索引"):index.md 不再随请求
// 注入,正文默认总预算降到 8 KiB、最多 3 条;index 字段只管 index.md 文件
// 本身的大小,不再影响 prompt。
constexpr std::size_t kDefaultMemoryMaxRetrievalBytes = 8 * 1024;
constexpr std::size_t kDefaultMemoryMaxResults = 3;

struct MemoryConfig {
    bool enabled = false;
    bool use = true;
    bool generate = true;
    // 用户级记忆(跨项目偏好/反馈,住 ~/.lubancode/memory/user/):另设一道
    // 全局授权,默认关。项目配置无权开启或写入,只能收窄成关。
    bool user_enabled = false;
    // 学习档位(0.30.x 候审箱):off 不提候选不写入;review 提候选、用户
    // 审过才入库(默认);auto 自动写入,只认全局配置显式授权——项目配置
    // 只能收窄(off/review),不能替用户升到 auto。老 generate=false 等价
    // 于 learn=off,合并时一并算进去。
    std::string learn = "review";
    std::size_t max_index_bytes = kDefaultMemoryMaxIndexBytes;
    std::size_t max_retrieval_bytes = kDefaultMemoryMaxRetrievalBytes;
    std::size_t max_results = kDefaultMemoryMaxResults;
};

// 文件层保留“字段有没有写”的区别，才能让项目配置只收窄全局开关。
struct MemoryFileConfig {
    std::optional<bool> enabled;
    std::optional<bool> use;
    std::optional<bool> generate;
    std::optional<bool> user_enabled;
    std::optional<std::string> learn;
    std::optional<std::size_t> max_index_bytes;
    std::optional<std::size_t> max_retrieval_bytes;
    std::optional<std::size_t> max_results;
};

// 鉴权三态(向导重排单):一家 provider 到底怎么带钥匙,显式分成三份——
//   None    无需鉴权。key_env 允许为空,请求彻底不带 Authorization/x-api-key
//           头(不是发一枚空 Bearer 冒充)。必须由用户明确选(向导选项或
//           /provider set <名字> auth none),绝不凭 localhost/HTTP 地址猜。
//   Env     从环境变量读。key_env 必须非空;变量没设就是"该有却缺"。
//   Inline  明文 key 落盘到 api_key。api_key 必须非空,展示一律打码。
// 旧配置没写 auth 字段时按旧语义迁移:api_key 非空算 inline,否则算 env——
// 环境变量一时取不到值绝不迁成 none(缺 key ≠ 无鉴权)。落盘键名 "auth",
// 取值 "none"/"env"/"inline",写法稳定。
enum class ProviderAuthMode { None, Env, Inline };

// auth 字段的字符串解析/序列化。认不得的值报错并列出合法写法。
std::expected<ProviderAuthMode, std::string> ParseProviderAuthMode(const std::string& raw);
std::string ProviderAuthModeName(ProviderAuthMode mode);

// 内置软件 User-Agent 预设(方便兼容 Coding Plan / 中转服务的客户端白名单校验)。
// 用户既可写预设 id / 别名(如 "claude-code"、"kimi"、"codex"),也可写任意自定义
// User-Agent 字符串;空串或 default/off/none/clear 表示恢复默认(不覆盖 User-Agent)。
struct UserAgentPreset {
    std::string id;                    // 规范标识,如 "claude-code"
    std::string name;                  // 展示名称,如 "Claude Code"
    std::string value;                 // 实际发送的 HTTP User-Agent 头值
    std::vector<std::string> aliases;  // 可选简写别名,如 {"claude", "claude-cli"}
};

const std::vector<UserAgentPreset>& UserAgentPresets();
const UserAgentPreset* FindUserAgentPreset(std::string_view token);
const UserAgentPreset* MatchUserAgentPresetByValue(std::string_view ua_value);
std::expected<void, std::string> ValidateUserAgentValue(std::string_view raw);
std::string ResolveUserAgentValue(std::string_view raw);
bool IsClearUserAgentToken(std::string_view raw);

// 一家模型服务端的会话配置。默认走 key_env(只记密钥所在环境变量的名字，
// 不落明文)；/provider add 向导允许直接贴 key 落盘到 api_key 字段。走哪条
// 路由 auth 显式决定(三态见上);旧配置没有 auth 时按 api_key 有无迁移。
// api_key 落了盘就不再是"只记名字"那套安全设计——展示/日志一律走
// MaskApiKey 打码，由调用方自己当心。model 可以留空：切过去后仍可用
// /model 选。model_reasoning_effort 可选：切到这个 provider 时按 /think
// 同一套机制应用（写进 current_think），留空 = 不动当前档位。
struct ProviderConfig {
    std::string name;
    std::string base_url;
    Wire wire = Wire::Anthropic;
    // 鉴权模式:见 ProviderAuthMode 注释。默认 Env 对齐旧配置的主流写法;
    // 解析旧配置(没写 auth)时按 api_key 有无现场迁移,序列化时永远落盘。
    ProviderAuthMode auth = ProviderAuthMode::Env;
    std::string key_env = "ANTHROPIC_AUTH_TOKEN";
    std::string api_key;               // auth=inline 时必填;env 模式下当兜底(变量有值才压过它)
    std::string model;
    std::string model_reasoning_effort;  // 可选，切到该端时应用的推理档位
    std::size_t context_window_tokens = kDefaultContextWindowTokens;
    // 输出上限的 provider 级声明(nullopt = 未声明)。目录预设从默认模型
    // 条目镜像;手写配置可直接写。它是三级声明里的一级(优先级见
    // agent::ResolveOutputBudget):配置文件显式值压过它,它压过模型目录。
    std::optional<std::size_t> max_output_tokens;
    // native_web_search:该端若原生支持联网搜索(服务端自己查、把结果编排
    // 进回复文本里,客户端不用实现任何执行逻辑),开这个开关就在请求里带上
    // 声明。默认 false(不是所有兼容端都支持,乱开可能把请求搞坏)。
    // responses 协议塞
    // {"type":"web_search"}(BuildRequestJson,src/api/responses/request.cpp),
    // anthropic 协议塞 {"type":"web_search_日期版本号","name":"web_search"}
    // (BuildRequestJson,src/api/anthropic/client.cpp)。chat_completions 没有
    // 统一的内置搜索形状,靠 extra_body。按 provider 各自开关。
    bool native_web_search = false;
    // prompt_caching:Anthropic Messages 协议端是否注入显式前缀缓存断点
    // (cache_control: {"type": "ephemeral"})。待遇同 native_web_search:切
    // provider 时从目录/配置镜像,默认 false(部分兼容端不认块数组 system 或
    // cache_control);原生 Anthropic、百炼 Anthropic 兼容端等置真。
    bool prompt_caching = false;
    // stream_usage:该端支持 Chat 流式 stream_options.include_usage(在
    // [DONE] 前多回一只完整 usage chunk)。待遇同 native_web_search:切
    // provider 时从目录镜像,默认 false(有些兼容端不认这个字段)。用户
    // 在 extra_body 里显式写 stream_options 仍可压过它。
    bool stream_usage = false;
    // reasoning_replay:Chat wire 的思考回传策略,空/never/tool_episode
    // (语义见 api/chat/request.hpp)。待遇同 stream_usage:目录是唯一
    // 来源,切 provider 时镜像,默认空 = never。
    std::string reasoning_replay;
    // reasoning_delta_field / reasoning_replay_field:Chat wire 思考字段的
    // 名字声明(语义见 api/chat/request.hpp 的 ChatRequestOptions)。空 =
    // 自动兼容(delta 侧 reasoning_content/reasoning 两个别名都认)/
    // 回传写 reasoning_content。待遇同 reasoning_replay:目录是唯一来源,
    // 切 provider 时镜像。
    std::string reasoning_delta_field;
    std::string reasoning_replay_field;
    // ---- Effort 能力声明(本地兼容端诊断单,2026-08)----
    // 服务端到底认哪些推理档位,客户端天生不知道——只能由配置声明。四件:
    //   supported_think_levels  声明的档位表(low/medium/xhigh...);空 = 未
    //                           声明,UI 一律写"未经能力验证",不猜。
    //   think_param             请求参数名(默认空 = reasoning_effort;有的
    //                           兼容端叫别的名字)。只影响 chat wire 的请求
    //                           构造;anthropic/responses 各有定死的位置。
    //   think_passthrough       档位值是否原样透传(默认 true)。声明 false
    //                           表示服务端只认自家映射,UI 提示用户留意。
    //   metrics_url             /doctor cache 读服务端指标(Prometheus 文本,
    //                           vLLM /metrics 那套)的地址。空 = 不读——绝不
    //                           擅自拿 base_url 猜一个 metrics 端点去探公网。
    // 四件都是"声明了才生效":没写就是未声明,诊断按未知处理,请求构造维持
    // 默认行为,一字不变。
    std::vector<std::string> supported_think_levels;
    std::string think_param;
    bool think_passthrough = true;
    std::string metrics_url;
    // stream_usage_declared:JSON 里到底写没写 stream_usage 这个键。值本身
    // 写了 false 也算"声明过"(那家确认不支持)——跟"压根没写"(能力未知,
    // 启动诊断要提醒"统计可能恒为 0")是两回事。解析时置位,序列化时跟着
    // 值一起落盘(declared 就落键,别让写回把"显式 false"降级成"未声明")。
    bool stream_usage_declared = false;
    // extra_body:任意厂商私有请求参数(比如 GLM 的 thinking.type + 一个
    // 自定义 reasoning_effort 档位),每次请求前浅合并进请求体顶层——键
    // 冲突时 extra_body 里的值整个覆盖掉内置逻辑算出来的值(不做深合并,
    // 图个简单、行为可预期)。默认空 object,表示"不合并任何东西",跟
    // native_web_search 默认关一个道理:不想让 lubancode 为每家服务商的
    // 偏门参数单独写一段翻译代码,交给用户自己在配置里加。
    nlohmann::json extra_body = nlohmann::json::object();
    // extra_headers:任意"头名 -> 值"表,每次请求追加/覆盖到 HTTP 头里
    // (包括 Authorization——想用自定义鉴权头,用户自己对后果负责)。默认
    // 空,表示不加任何额外头。
    std::map<std::string, std::string> extra_headers;
    // user_agent:该端请求模型 API 与 /models 列表时发送的 User-Agent(可填
    // 内置软件预设名如 claude-code/codex/kimi-cli/roocode/cline/cursor/
    // opencode,或任意自定义 UA 字符串)。空 = 不覆盖底层默认头。
    std::string user_agent;
};

// tool_search(延迟挂载)的阈值默认值:注册表总工具数超过这个数才启用
// 延迟机制(超了才把 MCP/插件这类外挂工具改成"检索后挂载");0 = 永不
// 延迟,一切照旧全量直挂。内置工具撑死十几个,默认 20 意味着不挂一堆
// 外挂工具的用户永远走不到延迟这条路,现状行为零变化。
constexpr int kDefaultToolSearchThreshold = 20;

// 动态工具 PromptCache 守恒单 P4(§十三 P4-1):延迟挂载的 token 预算门
// 默认值——延迟工具全量常驻的声明 token 本金(名字+描述+schema,统一
// EstimateUtf8Tokens 口径)低于此值时,枚数过了阈值也不启用,全量常驻
// 反而更便宜。依据只引 P0 baseline 册实测(tests/unit/tools/
// test_tool_search.cpp "P0基线"三册,2026-08-31 跑数):轻 schema/长描述
// 形状 18 枚延迟本金约 1080 token,启用后首份请求 1151 > 全量常驻 1089,
// 反赔(索引段照抄全文描述 + tool_search 自身定义的固定开销吃掉省出的
// 小 schema);重 schema/短描述形状本金约 2220,首份请求 634 < 2296,才有
// 真省。默认线取 1500:反赔点上 39%、有省点下 32%,两边留余;中间区间
// baseline 册没有实测点,floor 只在"实测反赔"的区域把延迟关掉,不在
// "实测有省"的区域多管闲事。0 = 关掉这道门,只看枚数(P4 之前的现状)。
constexpr int kDefaultToolSearchTokenFloor = 1500;

// M11(网络超时)的四枚默认值(kDefaultConnectTimeoutMs /
// kDefaultStreamIdleTimeoutSecs / kDefaultRequestTimeoutSecs /
// kDefaultRequestHardTimeoutSecs)已随 FD-05 搬去
// config/model_protocol.hpp——四家 API client 与 ListModels 的小头引用,
// 本头 include 它,下面 Config 字段默认值照旧取得到。

// M9:一条钩子。matcher 只有 pre_tool/post_tool 才有意义——工具名精确匹配,
// 或者 "*" 匹配所有工具;session_start/session_end 没有这个概念,解析时留
// 空串,执行时也不看这个字段。command 是要跑的一整条命令行,直接交给
// cmd.exe 执行(不像 run_command 工具那样还分 powershell/cmd 两种 shell、
// 也不需要用户确认这一步)。
// Hooks 生命周期单:source_path 记这条配置读自哪个文件(项目级/全局分级
// 与信任审查的账;解析时填,不影响既有默认构造的调用方)。
struct HookEntry {
    std::string matcher;
    std::string command;
    std::string source_path;
};

// hooks schema 2:一只 command handler。type 给将来 HTTP/MCP/prompt/agent
// 留门,本期只执行 command(别的值解析报错,不静默当 command 跑)。command
// + args 是不经 shell 的 exec form(Windows 可另给 command_windows/
// args_windows);只写 command 不写 args = 旧式 shell 字符串(照跑,文档把
// exec form 列为首选)。timeout 配置里写秒(1..600),这里换算成毫秒存。
struct HookHandlerConfig {
    std::string type = "command";
    std::string command;
    std::vector<std::string> args;          // 空 = shell 字符串形式
    std::string command_windows;            // Windows 专用可执行文件(缺省用 command)
    std::vector<std::string> args_windows;  // Windows 专用参数(缺省用 args)
    int timeout_ms = 30000;                 // 0/负数按 30000 算
    bool async = false;                     // 解析并展示;本期不执行(安全点投递是第六步)
    std::string status_message;             // UI 展示用,不影响执行
    std::string failure_policy = "warn";    // warn | deny
};

// hooks schema 2:一组 matcher + 若干 handler。matcher 省略/"" /"*" 全匹配;
// "a|b" 精确集合;regex=true 时按正则解释——不偷偷把特殊字符当正则。
// source_path 记这组读自哪个文件(合并后靠它分 user/project,信任分级用)。
struct HookMatcherGroupConfig {
    std::string matcher;
    bool regex = false;
    std::vector<HookHandlerConfig> hooks;
    std::string source_path;
};

// M9:hooks 配置整体——只从配置文件来,没有环境变量、也没有内置默认值这
// 两级(跟其余字段不一样,config.json 里没写就是空,四个数组都是空的)。
// Hooks 生命周期单:旧四类(pre_tool 等)照旧保留,走 legacy adapter 守旧
// 语义;新增 events 一层(schema 2,键为 PascalCase 事件名,如 PreToolUse),
// 这层的 handler 吃 stdin JSON、按 0/2/其它三分退出码。
struct HooksConfig {
    std::vector<HookEntry> pre_tool;
    std::vector<HookEntry> post_tool;
    std::vector<HookEntry> session_start;
    std::vector<HookEntry> session_end;

    // schema 2:事件 -> 匹配组列表。合并规则与旧四类一致地"相加"(用户级
    // 与项目级同事件的组拼在一起,用户级在前)。
    std::map<hooks::HookEvent, std::vector<HookMatcherGroupConfig>> events;

    bool Empty() const {
        return pre_tool.empty() && post_tool.empty() && session_start.empty() && session_end.empty() && events.empty();
    }

    bool HasLegacy() const {
        return !pre_tool.empty() || !post_tool.empty() || !session_start.empty() || !session_end.empty();
    }
};

// websearch:搜索服务配置,只从配置文件来(跟 hooks/mcpServers 同样待遇,
// 没有环境变量、没有内置默认值这两级)。provider 只认 tavily/brave/serper
// 三家;api_key 必填非空。没配这一段,web_search 工具压根不注册(模型
// 看不见,不会瞎调)。api_key 不打日志、展示时走 MaskApiKey 打码。
struct SearchConfig {
    std::string provider;
    std::string api_key;

    bool Configured() const { return !provider.empty() && !api_key.empty(); }
};

// M8:一个 MCP 服务器的配置。command 必填,args/env 可选(缺省空)。
// env 用 vector<pair> 而不是 map——直接对得上 tools::RunProcess 的
// extra_env 入参类型(顺序在这里不重要,但没必要多一趟转换)。
struct McpServerConfig {
    std::string command;
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
};

// LSP:一个语言服务器的配置。command 必填;args 可选(缺省空);extensions
// 必填(非空字符串数组,按扩展名把文件路由到这个服务器,比如 [".cpp",".h"]);
// idle_minutes 可选(缺省 10,闲置多少分钟后关停进程,下次用到再拉起)。
// 键是语言名("cpp"/"python"...),同时充当 textDocument/didOpen 的
// languageId。跟 hooks/mcpServers 一样只从配置文件来——没配置 = 不启用 =
// lsp 工具不注册。
struct LspServerConfig {
    std::string command;
    std::vector<std::string> args;
    std::vector<std::string> extensions;
    int idle_minutes = 10;
};

// 常驻 status panel 的内置字段编排。字段只负责“摆什么、按什么顺序摆”，
// 具体值由交互会话逐帧补入；项目级 config.json 写了这一整段，就压过
// 全局同名段。内置字段不执行 shell，刷新时不会卡住输入框。
struct StatusPanelConfig {
    std::vector<std::string> items{
        "permission_mode", "model", "effort", "cwd", "git_branch", "context", "tokens"};
    std::string separator = " · ";
};

// agent 段的运行配置(main 与子代理共用的那部分预算,规格根因一)。
// 待遇同 subagent 段:只从配置文件来(项目级压全局),没有环境变量、
// 没有内置默认值这两级。
//   max_output_tokens   nullopt = unset:三级声明(本字段 > provider 声明 >
//                       模型目录)都没写,chat/responses 请求不带字段交服务端
//                       默认;anthropic 必填,由 client 落公开兜底
//                       (kDefaultRequiredMaxOutputTokens)。显式正整数才是
//                       "本场就用这个上限"。旧版三处写死 4096 的矮墙已拆。
//   length_continuations max_tokens 打断在思考段时的自动续跑次数,默认
//                       kDefaultLengthContinuations(1);main 与子代理同值。
//   tool_execution      工具批执行策略(只读并行单 P2):"exclusive"(默认)
//                       / "parallel_read"。坏值静默跳过(救命阀,待遇同上)。
//   parallel_read_concurrency 读段并发上限,默认 4,正整数 1..16;
//                       1 = 调度器不接管(完整串行语义)。坏值静默跳过。
struct AgentRunConfig {
    std::optional<int> max_output_tokens;
    int length_continuations = kDefaultLengthContinuations;
    std::string tool_execution = kDefaultToolExecutionStrategy;
    int parallel_read_concurrency = kDefaultParallelReadConcurrency;
    std::string history_image_policy = kDefaultHistoryImagePolicy;
    int history_image_recent_turns = kDefaultHistoryImageRecentTurns;
};

// 子代理(subagent)段的运行配置。max_steps_per_turn(旧配置名
// subagent.max_turns):nullopt = 未单独配置,运行时继承
// config.max_steps_per_turn(默认 0 = 不限步);显式配了(含 0)就是子代理
// 自己的预算,与主代理的分开管。待遇同 hooks:只从配置文件来
// (项目级压全局),没有环境变量、没有内置默认值这两级——0 的语义全路
// 一致,都是不限步(规格"现场四":子代理不再暗藏步数硬闸)。
// max_output_tokens:nullopt = 继承 agent 段的有效值(默认同级,不暗自
// 缩小);显式正整数是用户主动收窄/放宽,面板与请求里明写这一份。
struct SubagentConfig {
    std::optional<int> max_steps_per_turn;
    // 任务总 turn 的宿主默认(turn 预算单 §4.2):subagent.default_max_turns。
    // nullopt/0 = 不设任务总帽(整项任务的逻辑模型请求数不设硬线,靠别的
    // 终止条件);正整数 = 派出的子代理任务合计至多这么多次逻辑模型请求
    //——初始 Run、mailbox 续投、孩子回流、Stop 钩子续跑共这本账。与
    // max_steps_per_turn(兼容窗内仍是"每个 input round"的旧义)分家。
    std::optional<int> default_max_turns;
    std::optional<int> max_output_tokens;
    // 派工治理(规格"递归派工不能再靠拿掉工具解决"):nullopt = 用
    // kDefaultSubagentMaxDepth / kDefaultSubagentMaxActive(默认值公开)。
    std::optional<int> max_depth;
    std::optional<int> max_active;
    // 防扇出与整树烧 token 的两道硬帽(递归派工单 §7.4/P1-2):nullopt = 不设
    // (SubagentGovernance 默认 0)。判决口(EvaluateAdmission)P0 已备,这里
    // 只接配置——一只父任务累计可派孩子数(终态也算)、一棵根树累计节点数
    //(终态也算)。
    std::optional<int> max_children_per_task;
    std::optional<int> max_tree_nodes;
    // 整轮墙钟兜底(秒):nullopt = kDefaultSubagentWallClockTimeoutSecs;
    // 显式 0 = 不限。到点先走正常取消链,宽限期内不收口就强制收账。
    std::optional<int> wall_clock_timeout_secs;
};

// PTC(Programmatic Tool Calling)的调用档(规格"三种调用档"节):
//   Json          保持现状(默认);
//   Programmatic  强制走 PTC;Python/沙箱不满足硬条件时明报并回落 JSON;
//   Auto          按能力画像与任务形状选,状态栏写出本轮选择。首版 auto
//                 恒选 json(没有 verified 画像),门槛逻辑在 ptc/profile。
enum class ToolCallingMode { Json, Programmatic, Auto };

std::string ToString(ToolCallingMode mode);
// 认不得的值报错(错误信息列全合法值);交给 ParseFileConfigJson 用。
std::expected<ToolCallingMode, std::string> ParseToolCallingMode(const std::string& raw);

// PTC 段的运行配置(五道上限 + 解释器 + 入选工具)。0 上限 = 用内置默认。
// 待遇同 hooks:只从配置文件来(项目级压全局),没配就是默认值。
struct PtcConfig {
    std::string python;                               // 解释器命令/路径,空 = 平台默认探测
    int wall_clock_ms = 30000;                        // 墙钟
    int cpu_ms = 20000;                               // CPU 时间
    std::size_t memory_bytes = 512 * 1024 * 1024;     // 内存
    std::size_t output_bytes = 8 * 1024 * 1024;       // 输出字节(RPC 双向合计)
    int max_calls = 100;                              // 调用数
    int max_concurrency = 8;                          // 并发数(在飞窗口)
    bool restricted_token = true;                     // Windows 受限 token
    std::vector<std::string> tools;                   // 入选工具白名单,空 = 默认只读集
};

// config.json 里 ptc 段的可选形状(全字段可选,没写的落默认)。
struct PtcFileConfig {
    std::optional<std::string> python;
    std::optional<int> wall_clock_ms;
    std::optional<int> cpu_ms;
    std::optional<std::size_t> memory_bytes;
    std::optional<std::size_t> output_bytes;
    std::optional<int> max_calls;
    std::optional<int> max_concurrency;
    std::optional<bool> restricted_token;
    std::optional<std::vector<std::string>> tools;
};

// goals 段的文件形状(全字段可选;duration 用字符串,解析进 MergeConfig)。
// 持久目标单:features.goals 与 goals 段都只从配置文件来(项目级压全局),
// 没有环境变量、没有内置默认值这两级(默认值在 GoalsConfig)。
struct GoalsFileConfig {
    std::optional<std::string> max_elapsed;          // "2h" / "90m" / 裸秒数
    std::optional<int> max_iterations;
    std::optional<int> max_no_progress_iterations;
    std::optional<int> max_same_blocker_iterations;
    std::optional<int> max_consecutive_provider_failures;
};

// goals 段的运行配置(预算默认值)。
struct GoalsConfig {
    std::int64_t max_elapsed_ms = 2 * 60 * 60 * 1000;  // 2h
    int max_iterations = 40;
    int max_no_progress_iterations = 3;
    int max_same_blocker_iterations = 3;
    int max_consecutive_provider_failures = 3;
};

// ---------------------------------------------------------------------------
// 端云协同可观测单 T2:telemetry{} 段(§24.1 草案)。
// ---------------------------------------------------------------------------

// telemetry 段的文件形状(全字段可选;没写的落 TelemetryConfig 内置默认)。
struct TelemetryFileConfig {
    std::optional<std::string> data_class;          // metadata|diagnostic|content
    std::optional<std::string> exporter_kind;       // otlp-http-json
    std::optional<std::string> exporter_endpoint;   // http://127.0.0.1:4318
    std::optional<std::string> exporter_secret_ref; // 环境变量名(§15.4)
    std::optional<std::string> exporter_compression; // none(gzip 依赖未启用,报错)
    std::optional<std::int64_t> exporter_timeout_ms;
    std::optional<std::int64_t> queue_capacity_items;
    std::optional<std::int64_t> queue_capacity_bytes;
    std::optional<bool> spool_enabled;
    std::optional<std::int64_t> spool_max_bytes;
    std::optional<std::int64_t> spool_max_age_hours;
};

// telemetry 段的运行配置。canonical 默认只有这一处(§24.1"字段默认值
// 必须在 config.hpp 有一处 canonical 定义");装配层把这里折进
// telemetry::TelemetryServiceOptions。sampling 与 remote_policy 属 T3/T4,
// 本批不认(写了报错,不静默忽略)。
struct TelemetryConfig {
    std::string data_class = "metadata";
    std::string exporter_kind = "otlp-http-json";
    std::string exporter_endpoint;                       // 空 = 不出网
    std::string exporter_secret_ref;                     // 空 = 匿名
    std::string exporter_compression = "none";
    std::int64_t exporter_timeout_ms = 10000;
    std::int64_t queue_capacity_items = 8192;            // §24.1 草案起点
    std::int64_t queue_capacity_bytes = 16 * 1024 * 1024;
    bool spool_enabled = true;
    std::int64_t spool_max_bytes = 256 * 1024 * 1024;    // §24.1 草案起点
    std::int64_t spool_max_age_hours = 48;
};

// ---------------------------------------------------------------------------
// 三档模型角色(渐进式上下文装载与 cheap/normal/lao 模型分工,第一期)
// ---------------------------------------------------------------------------

// model_roles 高级段里一格角色的解析结果。全部字段可选;model 为空 =
// 该格未写(高级段写了这格但没给模型名,当未配置,回落链照走)。context_
// window 用与顶层同一种写法("512k"/裸数字),解析折算成 token 数。
struct ModelRoleRouteConfig {
    std::string provider;
    std::string model;
    std::string effort;
    std::optional<std::size_t> context_window;
    std::optional<std::size_t> max_output_tokens;
};

// config.json 顶层 "model_roles" 段:{"normal":{...},"cheap":{...},
// "lao":{...}}。整段回退(项目级写了压过全局,同 hooks/mcpServers 待遇);
// 每格 model 非空才算配置了该角色,格内其余字段(provider/effort/窗口/
// 输出上限)只有 model 也在场才生效——没有"只改 effort 不换模型"的悬空
// 半截路由。
struct ModelRolesConfig {
    ModelRoleRouteConfig normal;
    ModelRoleRouteConfig cheap;
    ModelRoleRouteConfig lao;

    bool Empty() const {
        return normal.model.empty() && cheap.model.empty() && lao.model.empty();
    }
};

struct Config {
    Wire wire = Wire::Anthropic;
    std::string base_url;
    std::string auth_token;  // 即 api_key
    // 当前激活端的鉴权模式(向导重排单):从 ProviderConfig::auth 镜像过来,
    // 跟 provider_think_levels 那批镜像字段同一待遇——不走独立四级合并。
    // None 时 auth_token 允许为空:RequireApiKey/RequireConfigured 放行,
    // 三套 client 与 ListModels 彻底省鉴权头。默认 Env 对齐"顶层单 provider
    // 旧写法"(没有条目可镜像,缺 key 照旧报错)。
    ProviderAuthMode auth_mode = ProviderAuthMode::Env;
    std::string model;
    // native_web_search:当前生效端是否声明原生联网搜索。anthropic/
    // responses 各自翻译成协议工具；chat_completions 没有统一形状，靠
    // extra_body。见 ProviderConfig::native_web_search。跟 wire/
    // base_url/auth_token/model 一样,是"当前激活端"的运行期状态——只在
    // /provider switch 时从 ProviderConfig::native_web_search 镜像过来,
    // 不走独立的配置文件/环境变量四级合并(provider 才是唯一来源),默认
    // false。
    bool native_web_search = false;
    // prompt_caching:同 native_web_search 待遇——/provider switch 时从
    // ProviderConfig::prompt_caching 镜像,默认 false。见 ProviderConfig 注释。
    bool prompt_caching = false;
    // stream_usage:同 native_web_search 的待遇——/provider switch 时从
    // ProviderConfig::stream_usage 镜像,默认 false。见 ProviderConfig 注释。
    bool stream_usage = false;
    // reasoning_replay:同上,从 ProviderConfig 同名字段镜像,空 = never。
    std::string reasoning_replay;
    // 思考字段名声明(ProviderConfig 同名字段镜像,空 = 自动兼容/回传
    // reasoning_content)。BuildBackend 把它喂给 ChatRequestOptions。
    std::string reasoning_delta_field;
    std::string reasoning_replay_field;
    // ---- Effort/缓存诊断的 provider 声明镜像(切换 provider 时同步)----
    // provider_think_levels/think_param/think_passthrough:见 ProviderConfig
    // 同名字段。/think、/doctor effort、状态栏"未经能力验证"提示都读这层,
    // 不再回 providers 数组里翻(单 provider 顶层写法没有条目可翻,天然是
    // "未声明")。think_param 额外喂给 BuildBackend(chat wire 请求构造)。
    // metrics_url:/doctor cache 用;空 = 不读服务端指标。
    std::vector<std::string> provider_think_levels;
    std::string think_param;
    bool think_passthrough = true;
    std::string metrics_url;
    // provider 级声明的输出上限(ProviderConfig::max_output_tokens 镜像,
    // nullopt = 未声明)。RunTime profile 解析(agent::ResolveOutputBudget)
    // 拿它当三级里的一级;不参与四级合并——provider 是唯一来源。
    std::optional<std::size_t> provider_max_output_tokens;
    // 当前活跃端是否显式声明过 stream_usage(写了键就算,值 false 也是)。
    // 启动诊断靠它分"声明了不支持"与"压根没声明"。
    bool stream_usage_declared = false;
    // extra_body/extra_headers:跟 native_web_search 同一套待遇——切
    // provider 时从 ProviderConfig 同名字段镜像过来;但这两个字段还多一条
    // 路:配置文件顶层(不进 providers 数组的"单 provider 配置"写法)也能
    // 直接写 extra_body/extra_headers,那种场景走的是下面 FileConfig 那两
    // 个同名字段、按 hooks/mcpServers 那套"整段回退"合并进来的(见
    // MergeConfig),不是从某个 ProviderConfig 镜像。默认都是空(不合并/
    // 不加任何东西)。
    nlohmann::json extra_body = nlohmann::json::object();
    std::map<std::string, std::string> extra_headers;
    // user_agent:模型 API 与 /models 探测请求使用的 User-Agent。优先级:
    // LUBAN_USER_AGENT > LUBANCODE_USER_AGENT > 项目级/全局级配置与激活的
    // provider 条目 > 空(不覆盖)。出站前经 ResolveUserAgentValue 展开预设名。
    std::string user_agent;
    // (旧字段 max_context_chars 已随字节轴裁剪拆除:合并层不再有这只字段,
    // 旧配置文件/环境变量里的同名键读入后只打弃用提示,不生效。)
    // max_steps_per_turn(旧名 max_turns):agent 主循环一次 Run() 最多跟
    // 模型来回几步(一步一次模型请求)。只从"专属 env / 配置文件 / 默认值"
    // 三级来,没有通用 env 这一级。语义:不配、
    // 或者显式配 0,都是无上限;配正整数才是硬上限(超过就报错停止)。
    // 负数、非法值在解析阶段就被忽略,落到下一级/默认值,不报错——这是条
    // "救命阀"字段,配置写错不该拦住用户开工。
    int max_steps_per_turn = kDefaultMaxStepsPerTurn;
    std::string theme = kDefaultTheme;   // dark / light / plain,没配到就是 kDefaultTheme
    // i18n:界面语言(zh-CN / en / languages/ 里的语言码)。空串 = 跟系统
    // (启动时 DetectSystemLanguage 探测)。四级合并,env 是 LUBANCODE_LANG。
    std::string language;
    std::string system_prompt_file;      // --system-prompt / system_prompt_file,没配到就是空串
    std::size_t context_window_tokens = kDefaultContextWindowTokens;  // M6.6:上下文窗口 token 数
    std::string compact_model;  // M6.6:压缩用的模型,空串 = 跟当前会话模型一致(兼容别名,见下)
    // compact_partition_count(Compact 四分区单·阶段 1):compact 触发后把
    // 原始 turns 切成几份,末份热区、前 n-1 份各 map 一次。只从配置文件来
    // (项目级压全局,待遇同 context_window,无环境变量),取值 2..8,越界
    // 报错不夹值。
    int compact_partition_count = kDefaultCompactPartitionCount;
    // 三档模型角色(第一期):shorthand 只填模型名,沿用当前 provider;
    // 高级路由走下面的 model_roles 段。空串 = 未配置,走回退链
    // (cheap/lao -> normal -> 会话模型);compact_model 只在 cheap_model
    // 也未配置时顶替压缩类任务,不接管记忆抽取与标题(规格"调用点收拢")。
    std::string normal_model;
    std::string cheap_model;
    std::string lao_model;
    ModelRolesConfig model_roles;  // 高级段:整段回退(项目级压全局)
    std::string think;          // M6.6:推理强度,none/low/medium/high,空串 = 不发这个参数
    // 魂法分家:启动时用哪个"魂"(风格叠加层)。空串或 "default" = 主目录
    // 的 SOUL.md;"off" = 不叠加;别的名字 = souls/<名字>.md。/soul 切换后
    // 选"写进配置"就记在这儿。
    std::string soul;
    HooksConfig hooks;          // M9:钩子,只从配置文件读,没配就是四个空数组
    // M8:MCP 服务器,键是服务器名,只从配置文件来(跟 hooks 一样没有
    // 环境变量、没有内置默认值这两级),没配就是空 map。
    std::map<std::string, McpServerConfig> mcp_servers;
    // websearch:搜索服务,只从配置文件来,没配就是空的(Configured()=false,
    // web_search 工具不注册)。
    SearchConfig search;
    // LSP:语言服务器,键是语言名,只从配置文件来(待遇同 hooks/
    // mcpServers),没配就是空 map——空 map 意味着 lsp 工具不注册。
    std::map<std::string, LspServerConfig> lsp_servers;
    StatusPanelConfig status_panel;
    // agent 段(main 与子代理共用的运行预算):只从配置文件来(项目级压
    // 全局);未设(nullopt)时输出上限走 provider/模型目录声明或 unset。
    AgentRunConfig agent;
    // 子代理段:只从配置文件来(项目级压全局);预算未设(nullopt)
    // 时运行时继承主代理的步数上限。
    SubagentConfig subagent;
    // tool_search:延迟挂载的启用阈值,0 = 永不延迟。只从配置文件读
    // (没有环境变量这一级),没配就是默认 20。
    int tool_search_threshold = kDefaultToolSearchThreshold;
    // 动态工具 P4(§十三 P4-1):延迟挂载的 token 预算门——延迟工具全量
    // 常驻的声明 token 本金低于此值时,枚数过了阈值也不启用(全量常驻更
    // 便宜,依据见 kDefaultToolSearchTokenFloor 注)。0 = 关掉这道门,只看
    // 枚数(P4 之前的现状)。只从配置文件读(项目级压全局),没有环境变量。
    int tool_search_token_floor = kDefaultToolSearchTokenFloor;
    // 动态工具 PromptCache 守恒单 P1:延迟工具命中之后的走法。空 = 现状
    // 默认(legacy_expand,P4 迁移窗内保持,启动横幅明标 cache-hostile);
    // (legacy_expand,发现后扩写回顶层 tools,cache-hostile 兼容路);
    // "disabled" 强制全量常驻(压过阈值);"proxy_reference" 是 P1 新路
    // (发现发 ref、调用走 tool_invoke,前缀缓存不断);legacy_expand 可
    // 显式写回。P4 起新增 "auto"(能力驱动档):明确支持原生引用的模型
    //(anthropic wire + 目录声明 deferred_tools)走 native_reference,其余
    // 落宿主推荐档(当前仍是 legacy——真机质量对照过门后才翻 proxy,单子
    // 红线 8;机制就位、默认值不动)。回退:显式写四值任一压过 auto。
    // 只从配置文件读(项目级压全局),没有环境变量。
    std::string deferred_tool_mode;
    // PTC:工具调用后端档。默认 json(行为与从前逐字节一致)。只从配置
    // 文件读(项目级压全局),环境变量不认——强开 PTC 是须看清后果的动作。
    ToolCallingMode tool_calling = ToolCallingMode::Json;
    // 单发轨迹断档单:单发会话(one_shot)逐事件 training_policy 的默认档。
    // 默认 exclude——实战派活含内部路径,不进训练集;配置可改
    //(include|metadata|exclude|review)。只从配置文件读(项目级压全局)。
    std::string oneshot_training_policy = "exclude";
    // PTC:运行限额与解释器。没配 ptc 段就是内置默认。
    PtcConfig ptc;
    // 持久目标单:feature gate。features.goals 只从配置文件来(项目级压
    // 全局),没配就是 false(首版藏起来);环境变量 LUBANCODE_DISABLE_
    // GOALS=1 是总闸,装配层读(只关功能不改存档,不开第二只来源)。
    bool features_goals = false;
    // loop 单:feature gate。features.loop 只从配置文件来(项目级压全
    // 局),没配就是 false(首版藏起来);环境变量 LUBANCODE_DISABLE_
    // LOOP=1 是总闸,装配层读(只关功能不改存档,不开第二只来源)。
    bool features_loop = false;
    // P0-6:features.trajectory 开关已删——Trajectory Journal 是唯一
    // Session 真账,恒开,没有"关闭态"。连"读而不用"的吞键位也拆了
    //(清理批):解析层对旧档里的这个键读到即忽略并打一行弃用告警
    //(任何值类型都不拦门),合并层不再产出任何配置结果。
    // features_telemetry 的激活判定不认它(事实源看轨迹账是否装配)。
    // 端云协同可观测单 T0:features.telemetry(默认 false,内部预览)。
    // 只从配置文件来(项目级压全局),环境变量 LUBANCODE_TELEMETRY=1/0
    // 显式压一头(telemetry::ResolveTelemetryActivation 合成);紧急总闸
    // LUBANCODE_DISABLE_TELEMETRY=1 只关采集发送,不改本字段。首版收窄:
    // 只支持 trajectory=true && telemetry=true 完整路,telemetry=true &&
    // trajectory=false 由 Activation 报 telemetry.requires_trajectory,
    // 不暗开 trajectory。
    bool features_telemetry = false;
    // 端云协同可观测单 T2:telemetry{} 段(§24.1)。整段回退(项目级压全
    // 局,与 goals 同待遇),没配的字段一律走这里的内置默认——canonical
    // 定义只有这一处。exporter.endpoint 空 = 不出网(本地投影+spool 照跑,
    // §7.1 收窄面);配了非回环端点须 HTTPS + consent(§8.4/§19.4),由
    // telemetry 侧 EvaluateExportGate 把门,config 这层只做形状校验。
    // compression 首版只认 "none"(构建未启 zlib,gzip 写了就报错,不装样子)。
    TelemetryConfig telemetry;
    // goals 段:预算默认值(只从配置文件来,项目级压全局;CLI /goal 首版
    // 不塞 budget flag,全从这读)。没配的字段落 GoalsConfig 里的内置默认。
    GoalsConfig goals;
    // M11(网络超时):三个字段只从配置文件读(项目级 > 全局,跟
    // tool_search_threshold 同样待遇,没有环境变量这一级),没配就是上面
    // 那三个内置默认值。connect_timeout_ms 单位毫秒,另外两个单位秒。
    int connect_timeout_ms = kDefaultConnectTimeoutMs;
    int stream_idle_timeout_secs = kDefaultStreamIdleTimeoutSecs;
    int request_timeout_secs = kDefaultRequestTimeoutSecs;
    // 每枚流式请求的无进展墙(秒,0 = 不设;收字节即顺延,见 kDefaultRequestHardTimeoutSecs
    // 注释)。待遇同上:只从配置文件读,项目级压全局。注意与
    // subagent.wall_clock_timeout_secs 分工:那是"一只任务整轮"的墙,
    // 这是"一枚请求"的墙——整轮墙兜的是所有超时全失效的绝境,请求墙
    // 兜的是单枚请求挂死;两道并存,谁先到谁先响。
    int request_hard_timeout_secs = kDefaultRequestHardTimeoutSecs;
    // 上次成功切换的 provider 名。只记名字，不复制 URL、模型或密钥；
    // LoadFromEnv 合并完配置后再从 providers 里展开成当前运行配置。
    std::string active_provider;
    // 多端配置是配置文件里一个完整段：项目级写了 providers 就压全局那一
    // 段，跟 hooks/mcpServers/lsp 的既有合并法一致。
    std::vector<ProviderConfig> providers;
    MemoryConfig memory;
    // project_doc_fallback_filenames(AGENTS.md 作用域单 P2-2):指令文档的
    // fallback 文件名表。每层目录先按老规矩选 AGENTS.override.md /
    // AGENTS.md;两枚主名都没命中(不在/读错/空)才按这张表顺序取第一份
    // 非空文件,命中记 fallback_used 诊断。默认空 = 不启用,行为与从前
    // 一字不差——多读别家规则文件须用户显式点名,不默认开。只从配置文
    // 件来(项目级压全局),没有环境变量与内置默认这两级。
    std::vector<std::string> project_doc_fallback_filenames;
    // 多渠道消息接入单阶段 2:channels 段的合并结果。空 map = 没配渠道,
    // 零行为变化(不起线程、不开端口)。只从全局配置文件来——项目级写
    // channels 会在 MergeConfig 明拒(configuration.md §2"项目 config
    // 只可绑定本项目 Agent、收窄策略",开启账号的权力只在全局)。
    std::map<std::string, channel::ChannelUserConfig> channels;
};

// 每个字段最终来自哪一级,跟 Config 里的字段一一对应。
struct ConfigSources {
    Source wire = Source::Default;
    Source base_url = Source::Default;
    Source auth_token = Source::Default;
    Source model = Source::Default;
    Source max_steps_per_turn = Source::Default;
    Source theme = Source::Default;
    Source language = Source::Default;  // i18n:界面语言
    Source system_prompt_file = Source::Default;
    Source context_window_tokens = Source::Default;
    Source compact_model = Source::Default;
    Source compact_partition_count = Source::Default;  // 四分区:配置文件或默认,只有这两级
    Source normal_model = Source::Default;  // 三角色 shorthand:四级合并,同 compact_model
    Source cheap_model = Source::Default;
    Source lao_model = Source::Default;
    Source model_roles = Source::Default;  // 高级段:整段回退,只有配置文件/默认两级
    Source think = Source::Default;
    Source soul = Source::Default;
    Source tool_search_threshold = Source::Default;  // tool_search:配置文件或默认,只有这两级
    Source tool_search_token_floor = Source::Default;  // 动态工具 P4:配置文件或默认,只有这两级
    Source deferred_tool_mode = Source::Default;     // 动态工具 P1:配置文件或默认(空 = legacy)
    Source oneshot_training_policy = Source::Default;  // 单发轨迹断档单:配置文件或默认(exclude)
    Source connect_timeout_ms = Source::Default;        // M11:配置文件或默认,只有这两级
    Source stream_idle_timeout_secs = Source::Default;   // 同上
    Source request_timeout_secs = Source::Default;       // 同上
    Source request_hard_timeout_secs = Source::Default;  // 同上(流式请求硬墙钟)
    Source active_provider = Source::Default;
    Source extra_body = Source::Default;
    Source extra_headers = Source::Default;
    Source user_agent = Source::Default;
    Source providers = Source::Default;
    Source status_panel = Source::Default;
    Source subagent = Source::Default;  // 子代理段:配置文件或默认
    Source agent = Source::Default;      // agent 段:配置文件或默认
    Source tool_calling = Source::Default;  // PTC 调用档:配置文件或默认(json)
    Source ptc = Source::Default;           // PTC 段:配置文件或默认
    Source goals = Source::Default;         // goals 段/features.goals:配置文件或默认
    Source memory = Source::Default;
    Source project_doc_fallback_filenames = Source::Default;  // AGENTS.md 作用域单 P2-2
};

// settings.local.json(项目级本地权限)的 SettingsLocal 与读写函数住在
// config/settings_local.hpp,命令放行裁定(ClassifyCommandByPermissions)
// 住在 config/command_permission.hpp——骨架拆解反弹·问题 7 拆出,主
// Config/env 解析/provider merge 不再夹带这两摊。

struct ConfigResult {
    Config config;
    ConfigSources sources;
    // 这份配置是从哪个配置文件读出来的(cwd 或用户主目录,新位置
    // <目录>/.lubancode/config.json 或旧位置 <目录>/.lubancode.json),没有配置
    // 文件就是 std::nullopt。跟 sources 不完全一样——sources 是"每个字段最终用了
    // 哪一级",这个字段单纯记"读到的配置文件在哪",供 /model 之类想更新配置
    // 文件的场景用(LoadFromEnv 里填;MergeConfig 本身是纯函数,不碰路径)。
    // 分层之后可能有两份配置文件(项目级 + 全局):config_file_path 是"写回
    // 优先目标"——项目级在就是项目级,否则全局;下面两个字段把两级各自的
    // 路径分开记,/config 展示"这份来自项目级/全局"时用(都没有就都空)。
    std::optional<std::string> config_file_path;
    std::optional<std::string> project_config_file_path;  // <cwd>/.lubancode/config.json
    std::optional<std::string> global_config_file_path;   // <主目录>/.lubancode/config.json
    // 兼容期提示(命名规范第二批):旧名 max_turns / LUBANCODE_MAX_TURNS
    // 被读入、或新旧两键同现冲突时,这里一条一条记给用户看。空 = 本次加载
    // 没碰旧名。MergeConfig(纯函数)填,cli_app 打印。
    std::vector<std::string> deprecation_notices;
    // 三角色路由提示(模型分工第一期):compact_model 与 cheap_model 同写
    // 冲突、shorthand 与 model_roles 同角色撞车这类"看得出取了谁"的一行行
    // 账。空 = 没有歧义。MergeConfig 填,启动横幅与 /model roles 打。
    std::vector<std::string> model_role_notices;
    // 本次加载时如果发生了"旧位置 .lubancode.json 挪到新位置
    // .lubancode/config.json"这件事,这里是要打印给用户看的那一行通知
    // (成功或失败都会有一行);没发生迁移就是 std::nullopt。LoadFromEnv 里填。
    std::optional<std::string> migration_notice;
};

// .lubancode.json 解析出来的字段,全部可选,缺的字段留 std::nullopt。
// source_path 是这份配置读自哪个文件(诊断/报错用),不参与合并逻辑。
struct FileConfig {
    std::optional<std::string> wire;
    std::optional<std::string> base_url;
    std::optional<std::string> api_key;
    std::optional<std::string> model;
    // 已死字段 max_context_chars 的影子位:字节轴裁剪拆除后配置不再生效,
    // 这里只为"旧配置文件里写了这个键"留个记号,MergeConfig 拿它打一条
    // 弃用提示。类型照旧校验(正整数),值不参与任何合并。
    std::optional<std::size_t> max_context_chars;
    // max_steps_per_turn / max_turns(旧):同一预算的新旧两个键,兼容期
    // 双读。非负整数才落进字段(0 = 显式无上限,是合法值);负数或者字段
    // 类型不对,ParseFileConfigJson 静默跳过(留 nullopt),不报错——
    // "救命阀"字段,配置写错不该拦住用户开工。两键同现同值按新名收账;
    // 同现异值在 MergeConfig 明报冲突(新名优先)并打弃用提示。
    // 同名防混(turn 预算单):这里的 max_turns 是"每输入轮步数"的弃用
    // 别名;Agent Definition 域的 runtime.max_turns 是任务总 turn 预算
    //(agent_definition.hpp),同名不同物,两域各自解析、互不串扰。
    std::optional<int> max_steps_per_turn;  // 新键 "max_steps_per_turn"
    std::optional<int> max_turns;           // 旧键 "max_turns"(弃用,至少跨一个明确版本窗后再删)
    std::optional<std::string> theme;               // dark / light / plain
    std::optional<std::string> language;             // i18n:界面语言码
    std::optional<std::string> system_prompt_file;   // 人格文件路径
    std::optional<std::string> context_window;        // "256k"/"512k"/"1m"/裸数字,原始字符串,解析交给 MergeConfig
    std::optional<std::string> compact_model;         // 压缩用的模型(兼容别名)
    // compact_partition_count:整数 2..8,类型在文件解析时报、范围在合并时
    // 报(带来源),越界不静默夹值(§八)。
    std::optional<int> compact_partition_count;
    // 三角色 shorthand(读入即归一:空串/null 都留 nullopt = 未配置)。
    std::optional<std::string> normal_model;
    std::optional<std::string> cheap_model;
    std::optional<std::string> lao_model;
    // model_roles 高级段,整段有没有出现在 JSON 里。
    std::optional<ModelRolesConfig> model_roles;
    std::optional<std::string> think;                 // none/low/medium/high
    std::optional<std::string> soul;                  // 魂的名字(default/off/souls 里的文件名)
    std::optional<HooksConfig> hooks;                  // M9:hooks 段,整段有没有出现在 JSON 里
    // M8:mcpServers 段,整段有没有出现在 JSON 里(跟 hooks 同样待遇——
    // 只从配置文件来,没有环境变量、没有内置默认值)。
    std::optional<std::map<std::string, McpServerConfig>> mcp_servers;
    // websearch:search 段,整段有没有出现在 JSON 里(同上,只从配置文件来)。
    std::optional<SearchConfig> search;
    // LSP:lsp 段,整段有没有出现在 JSON 里(待遇同 mcpServers)。
    std::optional<std::map<std::string, LspServerConfig>> lsp_servers;
    // status_panel 整段回退；items 的顺序就是终端展示顺序。
    std::optional<StatusPanelConfig> status_panel;
    // subagent 段:{"subagent": {"max_steps_per_turn": N}}(新键;旧键
    // max_turns 兼容读入)。非负整数(0 = 显式不限步);负数/类型不对静默
    // 跳过(待遇同主预算字段的"救命阀"取舍)。
    std::optional<int> subagent_max_steps_per_turn;  // 新键
    std::optional<int> subagent_max_turns;           // 旧键(弃用)
    std::optional<int> subagent_default_max_turns;   // 任务总 turn 的宿主默认(turn 预算单 §4.2)
    // subagent 段的 max_output_tokens:正整数;缺失/null = 继承 agent 段
    // (null 与缺失同义,规格"兼容与配置"节)。
    std::optional<int> subagent_max_output_tokens;
    // subagent 段的 max_depth / max_active:正整数;坏值静默跳过(救命阀)。
    std::optional<int> subagent_max_depth;
    std::optional<int> subagent_max_active;
    // subagent 段的 max_children_per_task / max_tree_nodes(P1-2):正整数;
    // 坏值静默跳过(救命阀,待遇同 max_depth/max_active)。
    std::optional<int> subagent_max_children_per_task;
    std::optional<int> subagent_max_tree_nodes;
    // subagent 段的 wall_clock_timeout_secs:非负整数(0 = 不限),坏值跳过。
    std::optional<int> subagent_wall_clock_timeout_secs;
    // agent 段:{"agent": {"max_output_tokens": N, "length_continuations": N,
    // "tool_execution": "parallel_read", "parallel_read_concurrency": N}}。
    // max_output_tokens 正整数(缺失/null = unset,走 provider/目录/兜底);
    // length_continuations 非负整数(0 = 关续跑)。坏值静默跳过——救命阀
    // 字段,配置写错不拦人开工。
    std::optional<int> agent_max_output_tokens;
    std::optional<int> agent_length_continuations;
    // agent 段的工具批执行策略(只读并行单 P2):tool_execution 只认
    // "exclusive"/"parallel_read",认不得的值静默跳过;
    // parallel_read_concurrency 正整数 1..16(1 = 调度不接管),坏值跳过。
    std::optional<std::string> agent_tool_execution;
    std::optional<int> agent_parallel_read_concurrency;
    std::optional<std::string> agent_history_image_policy;
    std::optional<int> agent_history_image_recent_turns;
    // extra_body/extra_headers:顶层"单 provider 配置"写法专用(不进
    // providers 数组的场景),整段有没有出现在 JSON 里(待遇同 hooks/
    // mcpServers——只从配置文件来,没有环境变量、没有内置默认值这两级)。
    std::optional<nlohmann::json> extra_body;
    std::optional<std::map<std::string, std::string>> extra_headers;
    std::optional<std::string> user_agent;
    // tool_search:延迟挂载阈值,非负整数(0 = 永不延迟)。
    std::optional<int> tool_search_threshold;
    // 动态工具 P4:延迟挂载的 token 预算门,非负整数(0 = 关掉这道门,
    // 只看枚数)。
    std::optional<int> tool_search_token_floor;
    // 动态工具 P1:延迟工具模式(disabled|proxy_reference|legacy_expand)。
    std::optional<std::string> deferred_tool_mode;
    // 单发轨迹断档单:oneshot_training_policy(include|metadata|exclude|review)。
    std::optional<std::string> oneshot_training_policy;
    // PTC:调用档字符串(json|programmatic|auto)与 ptc 段(整段回退)。
    std::optional<std::string> tool_calling;
    std::optional<PtcFileConfig> ptc;
    // M11(网络超时):三个字段都是正整数,没写就是 std::nullopt(往下一级
    // 找,最终落到内置默认值)。connect_timeout_ms 单位毫秒,另外两个单位秒。
    std::optional<int> connect_timeout_ms;
    std::optional<int> stream_idle_timeout_secs;
    std::optional<int> request_timeout_secs;
    // 流式请求硬墙钟(秒)。与前三个不同:0 是合法值(显式不设墙),所以
    // 解析收非负整数(负数/非整数报错,与其他字段同一套规矩)。
    std::optional<int> request_hard_timeout_secs;
    std::optional<std::string> active_provider;
    std::optional<std::vector<ProviderConfig>> providers;
    // 持久目标单:features.goals(布尔)与 goals 段(整段回退)。
    std::optional<bool> features_goals;
    std::optional<bool> features_loop;
    // 已死键 features.trajectory 的影子位(P0-6 轨迹恒开):任何值类型都
    // 吞下不拦门(值 dump 成串,只当弃用告警的由头),不参与任何合并、
    // 不产配置结果。过一两个版本连吞带删——键、影子位与告警一并收走。
    std::optional<std::string> features_trajectory_raw;
    // 端云协同可观测单 T0:features.telemetry(布尔)。
    std::optional<bool> features_telemetry;
    // 端云协同可观测单 T2:telemetry{} 段(整段回退,项目级压全局)。
    std::optional<TelemetryFileConfig> telemetry;
    std::optional<GoalsFileConfig> goals;
    std::optional<MemoryFileConfig> memory;
    // project_doc_fallback_filenames(AGENTS.md 作用域单 P2-2):顶层键,
    // 字符串数组。整段回退(项目级压全局),空数组/没写 = 不启用。
    std::optional<std::vector<std::string>> project_doc_fallback_filenames;
    // 多渠道消息接入单阶段 2:channels 顶层段(渠道账号/策略/密钥来源)。
    // 层级规矩(configuration.md §2):只认全局——项目级出现 channels 段
    // 一律明拒(MergeConfig 里拦),项目无权开账号。没写 = nullopt,零行为
    // 变化,不起线程不开端口。
    std::optional<std::map<std::string, channel::ChannelUserConfig>> channels;
    std::string source_path;
    // 这份 FileConfig 是不是从"旧位置迁移到新位置"这个动作里读出来的;
    // 有值就是要打印给用户看的那一行通知(LoadFileConfig 填,LoadFromEnv
    // 原样搬到 ConfigResult::migration_notice 上)。
    std::optional<std::string> migration_notice;
};

// LUBAN_ / LUBANCODE_ 专属环境变量读出来的值,全部可选(没设置、或者设置了空串,
// 都算"没有")。前三个 LUBAN_* 字段优先于对应的 LUBANCODE_* 字段。
struct LubancodeEnvValues {
    std::optional<std::string> luban_base_url;
    std::optional<std::string> luban_api_key;
    std::optional<std::string> luban_model;
    std::optional<std::string> luban_user_agent;  // LUBAN_USER_AGENT
    std::optional<std::string> wire;
    std::optional<std::string> base_url;
    std::optional<std::string> api_key;
    std::optional<std::string> model;
    std::optional<std::string> user_agent;        // LUBANCODE_USER_AGENT
    // 已死字段 max_context_chars(LUBANCODE_MAX_CONTEXT)的影子位:字节轴
    // 裁剪拆除后不再生效,只为 MergeConfig 打弃用提示留记号,值不参与合并。
    std::optional<std::size_t> max_context_chars;
    std::optional<int> max_steps_per_turn;  // LUBANCODE_MAX_STEPS_PER_TURN,非负整数(0 = 无上限),负数忽略
    std::optional<int> max_turns;           // LUBANCODE_MAX_TURNS(旧名,兼容读入),非负整数(0 = 无上限),负数忽略
    std::optional<std::string> theme;               // LUBANCODE_THEME
    std::optional<std::string> language;             // LUBANCODE_LANG(i18n 界面语言)
    std::optional<std::string> system_prompt_file;   // LUBANCODE_SYSTEM_PROMPT_FILE
    std::optional<std::string> context_window;        // LUBANCODE_CONTEXT_WINDOW,原始字符串
    std::optional<std::string> compact_model;         // LUBANCODE_COMPACT_MODEL
    std::optional<std::string> normal_model;          // LUBANCODE_NORMAL_MODEL(设了空串 = 没设)
    std::optional<std::string> cheap_model;           // LUBANCODE_CHEAP_MODEL
    std::optional<std::string> lao_model;             // LUBANCODE_LAO_MODEL
    std::optional<std::string> think;                 // LUBANCODE_THINK
    std::optional<std::string> soul;                  // LUBANCODE_SOUL
    std::optional<std::string> history_image_policy;  // LUBANCODE_HISTORY_IMAGE_POLICY
    std::optional<int> history_image_recent_turns;    // LUBANCODE_HISTORY_IMAGE_RECENT_TURNS
};

// 纯函数,不碰任何 IO:按优先级逐字段合并出最终配置,并记录每个字段的
// 来源。分层之后配置文件拆成两级——优先级(高到低):
//   LUBAN_* > LUBANCODE_* > 项目级 config.json > 全局 config.json > 内置默认。
// LUBAN_* 当前只覆盖 base_url/model/api_key；其余专属环境变量仍为 LUBANCODE_*。
// 按"字段"逐个决:项目级缺的字段回退全局,全局也缺再往下一级找。对象型
// 整段(hooks/mcpServers/search/lsp)按"整段"回退——项目级写了就用项目级
// 那一整段,否则用全局那一整段(不做键级混合,语义清楚)。
// 注意:api_key 各级都没有时,这里不报错,只是把 auth_token 留空、来源记成
// Default——校验交给下面的 RequireApiKey,好让 --config 在 api_key 没配好
// 时也能把已经解出来的其它字段和"缺在哪一级"一并打印出来,而不是直接崩掉
// 什么都看不到。
// wire 字段(专属 env 或配置文件)写了不认得的值(不是 anthropic/responses)
// 时才会报错——这个没法留空糊弄过去,下游没法决定用哪个默认端点。
std::expected<ConfigResult, std::string> MergeConfig(const LubancodeEnvValues& lubancode_env,
                                                       const std::optional<FileConfig>& project_file,
                                                       const std::optional<FileConfig>& global_file);

// 便捷包装:只有一份配置文件时,当项目级看待(全局留空)。
std::expected<ConfigResult, std::string> MergeConfig(const LubancodeEnvValues& lubancode_env,
                                                       const std::optional<FileConfig>& file_config);

// 解析 context_window 的字符串取值:"256k"/"512k"/"1m"(大小写不敏感),
// 或者裸数字(直接就是 token 数)。k/m 按十进制换算(k=1000,m=1,000,000)——
// 选十进制不选 1024 进制,是图一个整数、好心算,跟这行字段本来就是"档位"
// 性质(不是精确到字节的量)相配。裸数字、k/m 后缀两种写法之外的输入
// (空串、非数字、0、负数、"abc" 这种)都报错,错误信息里说明这个坏值本身
// 是什么,不带"从哪儿来"(调用方 MergeConfig/ParseFileConfigJson 自己拼上
// "环境变量 LUBANCODE_CONTEXT_WINDOW 里的" 这类前缀)。
std::expected<std::size_t, std::string> ParseContextWindowTokens(const std::string& raw);

// provider 的 wire 规范名:anthropic-messages / openai-responses /
// openai-chat-completions / google-generate-content;旧名(anthropic /
// responses / chat_completions / chat)当别名认,映射到同一枚枚举。
std::expected<Wire, std::string> ParseProviderWire(const std::string& raw);
std::string ProviderWireName(Wire wire);

// 纯函数,不碰 IO:解析 config.json 里的 "model_roles" 字段(整个 JSON
// object)。每格 {"provider": "...", "model": "...", "effort": "...",
// "context_window": "512k"|数字, "max_output_tokens": "8k"|数字},除 model
// 外全可选;model 空/缺失/null = 该角色未配置(整格调空)。认不得的角色
// 键报错(不静默吞,配置写错了得让人知道);格内类型不对报错并指明是哪格
// 哪个字段。
std::expected<ModelRolesConfig, std::string> ParseModelRolesConfig(const nlohmann::json& model_roles_json,
                                                                   const std::string& file_path_for_error);

// /provider set <名字> <字段> <值> 的"值"解析:on/off、true/false、1/0 都
// 认,大小写不敏感(cli 层已经小写化过,这里再兜一道);认不出就报错，
// 错误信息里把认得的写法都列一遍。main.cpp 拿它把用户敲的字符串变 bool。
std::expected<bool, std::string> ParseBoolToggle(const std::string& raw);

// 粗验 provider：名字、地址、密钥环境变量名不许空；地址只要求 http:// 或
// https:// 起首，避免把 URL 语义校得过死。/provider add 写盘前调用。
std::expected<void, std::string> ValidateProviderConfig(const ProviderConfig& provider);

// 粗验 provider 名字本身：非空、只许字母/数字/下划线/点/短横线（不许空白、
// 斜杠这类会跟 slash 命令解析或路径拼接打架的字符），且不与 existing 里
// 任何一个重名。/provider add 向导用（一行式旧用法只查重名，不查字符集，
// 维持既有行为不变）。
std::expected<void, std::string> ValidateProviderName(const std::string& name,
                                                        const std::vector<ProviderConfig>& existing);

// 运行时鉴权解析(向导重排单):把"无需鉴权 / 已取到 key / 该有 key 却缺"
// 三态分清,模型探测、切换预检和正式请求都吃这一份结果,不许各猜一遍。
// source/conflict 两枚是观测字段(钥匙撞车单):前者说 Ready 的 key 打哪儿
// 来,后者标记"变量压过 inline 且两把不一致"——调用方据此打警告/--config
// 展示来路,文案在 cli 层组词,这里只给结构化事实。
struct ProviderAuthResolution {
    enum class Status { NotRequired, Ready, Missing };
    // Ready 时的取值来源(展示/报错用);其余两态保持 None。
    enum class KeySource { None, Inline, EnvVar };
    Status status = Status::Missing;
    std::optional<std::string> key;  // Ready 时非空;其余两态为 nullopt
    std::string env_name;            // env 模式的变量名(报错/展示用,可为空)
    KeySource source = KeySource::None;  // Ready 时:这把 key 是 inline 还是变量
    bool conflict = false;  // 两把都有且不一致(变量赢,inline 被压;警告用)
};
ProviderAuthResolution ResolveProviderAuth(const ProviderConfig& provider);

// 钥匙撞车单:该 provider 的 key_env 变量与 inline api_key 两把都有且不一致
// 时,给一条打码的警告文案(变量名 + 两把的前缀,明示用变量那把)。没撞车
// 返回 nullopt。启动横幅、/provider 切换预检、--config 共用,别各写一遍。
std::optional<std::string> ProviderAuthConflictWarning(const ProviderConfig& provider);

// 旧便捷口(保留既有调用方):Ready 时给 key,其余(无需鉴权、缺失)给
// nullopt。要分清"无需鉴权"与"缺 key"的调用方请改用 ResolveProviderAuth。
std::optional<std::string> ProviderApiKey(const ProviderConfig& provider);

const ProviderConfig* FindProvider(const std::vector<ProviderConfig>& providers, const std::string& name);

// 用户在会话里明确选中一条 provider 时，把整套连接字段装进当前 Config。
// 这是运行时动作，压过启动期合并出来的旧端点；初次向导与 /provider switch
// 共用，免得一边漏 reasoning 字段、一边又被半套环境变量拆散。
void ApplyProviderToRuntimeConfig(Config& config, const ProviderConfig& provider);

// Provider 条目的连接指纹(HC-01):把展开后会影响 BuildBackend 的字段
// (ApplyProviderToRuntimeConfig 写到的连接与能力字段 + 解析后的鉴权值)
// 折成一串稳定字节,当跨 provider 角色后端缓存的版本键。条目被编辑或
// 删除后指纹对不上,缓存就地失效。model_reasoning_effort 这类不影响后端
// 连接的字段不进来——改它不该动缓存。纯函数,单测钉口径。
std::string ProviderConnectionFingerprint(const ProviderConfig& provider);

// 把 Config::active_provider 指向的条目展开到当前运行配置。provider 条目
// 所在配置层级只压过同级或更低字段；LUBANCODE_* 仍居最上。找不到名字
// 时清掉本次运行态选择并返回 false，不让一条旧记录拦住启动。
bool ApplyConfiguredActiveProvider(ConfigResult& result);

// 纯函数,不摸文件:在内存里的 providers 列表找 name 对应那条,把
// native_web_search 改成 enabled。找到就改完返回 true;找不到原样不动、
// 返回 false——调用方(HandleProviderCommand /provider set 分支)据此判断
// 要不要报"找不着 provider"、要不要接着落盘。目前只服务这一个字段,以后
// 要扩展别的可设字段(比如 model_reasoning_effort),照这个函数抄一份或者
// 改成传字段名 + 一个 mutate 回调都行。
bool SetProviderNativeWebSearch(std::vector<ProviderConfig>& providers, const std::string& name, bool enabled);
bool SetProviderPromptCaching(std::vector<ProviderConfig>& providers, const std::string& name, bool enabled);

// 纯函数,不摸文件:跟 SetProviderNativeWebSearch 同一个套路,把 name 对应
// 那条 provider 的 extra_body 整个替换成 body(不是合并——/provider set
// extra_body 这条命令本来就是"整段替换"语义,不是往里加键)。找不到 name
// 返回 false、原样不动。
bool SetProviderExtraBody(std::vector<ProviderConfig>& providers, const std::string& name,
                           const nlohmann::json& body);

// 纯函数,不摸文件:把 name 对应那条 provider 的 stream_usage 改成 enabled,
// 并把 stream_usage_declared 置真(探针写回 = 显式声明)。找不到 name 返回
// false、原样不动。/doctor cache usage 的能力探针拿它落结论。
bool SetProviderStreamUsage(std::vector<ProviderConfig>& providers, const std::string& name, bool enabled);

// 纯函数,不摸文件:把 name 对应那条 provider 的 extra_headers 里
// header_name 这一条设成 value;value 是空串就删掉这一条(不是"设成空
// 值"的头,而是压根不发)。找不到 name 返回 false、原样不动。
bool SetProviderExtraHeader(std::vector<ProviderConfig>& providers, const std::string& name,
                             const std::string& header_name, const std::string& value);
bool SetProviderUserAgent(std::vector<ProviderConfig>& providers, const std::string& name,
                          const std::string& user_agent);

// 纯函数,不摸文件:把 name 对应那条 provider 的鉴权模式整个换成 mode
// (连同字段语义一起换:none 允许 key_env 空、inline 要求 api_key 非空)。
// 找不到 name 返回 false、原样不动。/provider set <名字> auth ... 用。
bool SetProviderAuthMode(std::vector<ProviderConfig>& providers, const std::string& name,
                         ProviderAuthMode mode);

// 纯函数,不摸文件(骨架拆解反弹·问题 4,鉴权 setter 三件):把 name 对应
// 那条 provider 的鉴权一次切齐,命令层不再自己 it->auth= 逐字段改内存。
// 互斥由 auth 模式字段一锤定音——切到哪档,取值就只认那档的字段
// (ResolveProviderAuth);改法与落盘侧 SetProviderXxxInGlobalConfig 的
// mutate 逐字对齐,内存与盘上不漂移。校验(空 key/空变量名 = 半截配置,
// ValidateProviderConfig 同一条规矩)封在 setter 里,调用方不必各自把关。

// 切到明文 key:auth=Inline + api_key 一次写齐。api_key 空串拒绝返回
// false、原列表不动。key_env 旧值照留(盘上同名函数同款,别单边清)。
// /provider 补救页"现在输入 API key"、/provider set auth inline 用。
bool SetProviderAuthInline(std::vector<ProviderConfig>& providers, const std::string& name,
                           const std::string& api_key);

// 切到环境变量:auth=Env + key_env 一次写齐。key_env 空串拒绝返回 false、
// 原列表不动。api_key 旧值照留,当 env 模式的兜底底座(钥匙撞车单:变量
// 存在且有值才压过它),与盘上同名函数一致。
// /provider 补救页"改用另一个环境变量"、/provider set auth env 用。
bool SetProviderAuthEnv(std::vector<ProviderConfig>& providers, const std::string& name,
                        const std::string& key_env);

// 切到无需鉴权:auth=None,顺带清 key_env(变量名这会儿没用了)。与盘上
// SetProviderAuthModeInGlobalConfig(None 分支) 逐字对齐。找不到 name 返回
// false、原样不动。/provider 补救页"设为无需鉴权"、/provider set auth
// none 用。
bool SetProviderAuthNone(std::vector<ProviderConfig>& providers, const std::string& name);

// 纯函数,不摸文件(容错单,/provider edit 用):把 name 对应那条 provider
// 整条换成 provider(向导不碰的字段——context_window、extra_headers、
// supported_think_levels 这类——靠调用方传入的这份副本原样带回来)。改名
// 不支持:provider.name != name 时原样不动、返回 false。找不到 name 也返回
// false、原样不动。
bool ReplaceProvider(std::vector<ProviderConfig>& providers, const std::string& name,
                     const ProviderConfig& provider);

// 纯函数:检查合并结果里的 api_key 是不是空的。空的话报错并指向
// LUBAN_API_KEY / LUBANCODE_API_KEY 与配置文件；provider 激活时另行点名其
// 显式 key_env。真正要跟模型对话之前(AskOnce/InteractiveLoop 之前)才调。
// 例外(向导重排单):result.config.auth_mode 为 none 时放行——当前激活端
// 明确声明无需鉴权,空 key 是合法状态,不算缺配置。
std::expected<void, std::string> RequireApiKey(const ConfigResult& result);

// 纯函数:非交互场景(单发模式 `lubancode "问题"`、管道模式)在真正发请求前的
// 最后一关——base_url、api_key、model 三个字段都不许是空的(三个都没有内置
// 默认值)。缺哪个说哪个,统一给出三条配置途径:交互模式走初次配置向导 /
// 用户主目录放一份 .lubancode/config.json / 设 LUBAN_*（或既有
// LUBANCODE_*）环境变量。
// 跟 RequireApiKey 的区别:RequireApiKey 只管 api_key 一个字段(给
// --config 之外的地方单独复用),这个管三个字段一起,是非交互路径实际会
// 调用的那个。
std::expected<void, std::string> RequireConfigured(const ConfigResult& result);

// 把 api_key 打码:只留前 8 位 + "...",没设置就显示 (未设置)。--config、
// 初次配置向导的汇总展示都用这个,统一打码规则。
std::string MaskApiKey(const std::string& api_key);

// 用户主目录:Windows 取 %USERPROFILE%,别的平台取 $HOME。找不到返回
// std::nullopt。LoadFileConfig 内部用,也供初次配置向导/SaveConfigFile
// 拼路径用,所以导出成公开函数。
std::optional<std::string> HomeDir();

// <主目录>/.lubancode 这个目录的路径——lubancode 的"家",配置文件放
// <主目录>/.lubancode/config.json,往后 plugins/、skills/ 也会住这儿。
// 找不到主目录时返回 std::nullopt。
//
// 应用根语义(应用Worker接入补齐单 §四,P1):LUBANCODE_HOME 有效设置时
// 返回值就是参数根本身,不再追加 .lubancode。空值/相对路径不是参数根
// ——启动门 ResolveRuntimePaths 已拒,这里兜底返回 nullopt,绝不静默
// 回个人目录。未设置时个人 CLI 默认行为原样(AW-01)。
std::optional<std::string> HomeLubancodeDir();

// 状态写入根:workspaces/会话账、package-data、信任账、logs、缓存等
// "需要修改的状态"的落点(应用Worker接入单 §4.2"信任账等需要修改的
// 状态放数据根")。
//   - 应用根语义下 = LUBANCODE_DATA_HOME,未设默认 <LUBANCODE_HOME>/data;
//   - 未启用应用根时 = HomeLubancodeDir()(个人旧布局单根,行为原样);
//   - 孤立 LUBANCODE_DATA_HOME(无 HOME)或坏值:启动门已拒,这里返回
//     nullopt——写入点按"无根可用"跳过,不落个人目录。
// 读材料的口子(prompts/souls/models.json/agents/skills)仍走
// HomeLubancodeDir(),参数根与数据根由此分家。
std::optional<std::string> StateRootDir();

// 应用根语义是否激活(LUBANCODE_HOME 有效设置)。库级消费做来源裁剪
// (个人 .agents/.lubancode 材料层)时用它判;启动门校验归
// ResolveRuntimePaths(config/runtime_paths.hpp)。
bool AppRootActive();

// LoadSkills 一族"个人层扫描"的主目录入参:应用根语义下返回 nullopt
// ——个人 .agents/.lubancode 的技能不进应用 Worker 的视野(应用Worker
// 接入单 §4.2 来源裁剪);个人模式返回 HomeDir() 原样。
std::optional<std::string> PersonalMaterialsHomeDir();

// 一次"旧位置配置文件挪到新位置"的处理结果。
struct ConfigMigrationOutcome {
    // 之后应该实际去读的路径:新位置已存在、或者迁移成功,是新位置;
    // 迁移失败,是旧位置(继续用旧的,不能让用户没法用);旧位置也不存在
    // (压根没有配置文件),是空字符串。
    std::string effective_path;
    // 要打印给用户看的一行通知(迁移成功或失败都有);什么都没发生
    // (新位置本来就存在,或者旧位置也不存在)时是 std::nullopt。
    std::optional<std::string> notice;
};

// 纯粹处理文件系统这一件事,不解析 JSON:new_path 已经存在就什么都不干,直接
// 说"用 new_path"；new_path 不存在但 old_path 存在,就尝试迁移——建目录、
// std::filesystem::rename,跨盘导致 rename 失败就退化成 copy_file + remove;
// 迁移失败(建目录失败、复制也失败)不算错误,不崩,继续用旧路径,notice
// 里说明失败原因。两个路径都不存在,effective_path 留空、notice 留空
// (调用方按"没有配置文件"处理)。
// 单独导出成公开函数,是为了让"临时目录造旧文件,验证挪动逻辑"这条能绕开
// 真实用户主目录直接单测。
ConfigMigrationOutcome MigrateConfigFileIfNeeded(const std::string& old_path, const std::string& new_path);

// 把 config 写成 JSON,保存到用户主目录的 .lubancode/config.json(目录不存在
// 就先建;找不到主目录时报错)。成功时返回写入的完整路径。初次配置向导
// 选择保存时调用这个。
std::expected<std::string, std::string> SaveConfigFile(const Config& config);

// /telemetry enable|disable config(端云协同可观测单 T2,§24.2):在指定配置
// 文件里写 features.telemetry 这一枚布尔,其余字段原样保留(文件不在则从
// 空 object 起写)。file_path 传全局配置(项目文件不许被遥测命令暗改)。
std::expected<void, std::string> SetTelemetryFeatureInConfigFile(const std::string& file_path,
                                                                 bool enabled);

// 只更新一份已存在的配置文件里的 model 字段,其余字段原样保留(哪怕是
// 这份 FileConfig 结构体不认得的字段,也不会被冲掉——直接读原始 JSON、
// 改一个字段、写回去,不经过 FileConfig 这层)。/model 切换后问"写进配置
// 文件?"选是,就调这个。file_path 打不开、内容不是合法 JSON,都报错。
std::expected<void, std::string> UpdateModelInConfigFile(const std::string& file_path, const std::string& model);

// /model <role> <id> 落盘用:写 shorthand 字段(cheap_model/normal_model/
// lao_model)。若该文件里已有 model_roles 高级段且对应角色的 model 非空
// (高级段优先于 shorthand,写 shorthand 会看不见),则改写高级段那格的
// model,其余字段(provider/effort/窗口)原样保留;两处都没写就落 shorthand。
std::expected<void, std::string> UpdateRoleModelInConfigFile(const std::string& file_path,
                                                             const std::string& role_name,
                                                             const std::string& model);

// 同上,只更新 soul 字段(/soul 切换后问"写进配置?"选是时调用),其余
// 字段一个都不碰。
std::expected<void, std::string> UpdateSoulInConfigFile(const std::string& file_path, const std::string& soul);

// 更新配置文件 providers 数组里某个条目(按 name 匹配)的 model 字段,条目
// 里其余键与别的条目原样保留。/model 直切在 active_provider 在场时走这里:
// 每个 provider 各记各的模型,切走再切回来还是它;顶层 model 字段会被
// 活跃端镜像压过去,只写顶层等于白写。条目不在这份文件里返回 false 且
// 不动文件,由调用方退回写顶层。
std::expected<bool, std::string> UpdateProviderModelInConfigFile(const std::string& file_path,
                                                                  const std::string& provider_name,
                                                                  const std::string& model);

// 同上,只更新 language 字段(/language 切换后问"写进配置文件?"选是时
// 调用,沿用 /model 那套写回)。
std::expected<void, std::string> UpdateLanguageInConfigFile(const std::string& file_path,
                                                              const std::string& language);
// 只更新顶层 user_agent 字段(空串表示删除该字段),其余字段原样保留。
std::expected<void, std::string> UpdateUserAgentInConfigFile(const std::string& file_path,
                                                             const std::string& user_agent);

// 渠道向导的定点更新口(QQBot Windows 修复单 §5.2):读整份原始 JSON
//(文件不存在回空 object),供调用方只改 channels 子树后走原子写回。
// WriteConfigObjectAtomic 走 AtomicWriteFile(同目录临时件 + 原子替换,
// ProcessCrashDurability 档);失败分阶段(FD-04)——换名前失败目标文件
// 保持原样;换名后的目录刷盘失败新内容已可见(错误 outcome ==
// CommittedDurabilityUnconfirmed),不得按未写盘回滚内存。其余字段(模型、
// 其他账号、未知 JSON 字段)由调用方原样保留在 root 里,这两个函数不整
// 段重排别人的配置。
std::expected<nlohmann::json, std::string> ReadConfigObjectForTargetedUpdate(
    const std::string& file_path);
// 阶段性写口(FD-04 配置提交链头,HC-07 等后继消费):保留平台结构化
// 回执——成功区分 CommittedDurable;失败带 outcome(NotCommitted /
// CommittedDurabilityUnconfirmed)与短拒分类(failure_kind)。序列化失败
// 发生在碰盘之前,按 NotCommitted 结构化上报(code = config.serialize_
// failed,不冒充平台码)。新调用方一律走这里。
std::expected<platform::AtomicWriteReceipt, platform::AtomicWriteError> WriteConfigObjectAtomicPhased(
    const std::string& file_path, const nlohmann::json& root);
// 兼容口:把阶段回执降成字符串(FD-04 收尾、调用方迁完 Phased 后删)。
std::expected<void, std::string> WriteConfigObjectAtomic(const std::string& file_path,
                                                         const nlohmann::json& root);

// Provider 配置提交回执(HC-07 统一合同):providers 段提交链的统一收口。
// 成功 = 换名已生效,outcome 如实分档:CommittedDurable(数据与父目录条目
// 都确认落盘)或 CommittedDurabilityUnconfirmed(新内容已可见,断电耐久没
// 确认——盘面已是新值,内存照常发布,不得冒充没变,也不得回滚)。path 是
// 实际写入的配置文件,供回执打印去处。失败(unexpected 一律)= 未提交:
// 换名没发生,盘面保持原样,调用方不得发布内存、不得把错误当成"盘面已换"
// 反向处理。
struct ProviderCommitReceipt {
    platform::WriteOutcome outcome = platform::WriteOutcome::CommittedDurable;
    std::string path;
};

// providers 段的纯解析与局部回写。回写只改 providers，其余用户字段原样
// 保留；file_path 不存在时会按需建父目录并起一份 JSON object，便于单测和
// /provider add 复用。回写走 FD-04 阶段原子写,回执按 HC-07 统一合同:
// 成功带提交阶段(含"已替换未确认耐久"),失败一律未提交、盘面未动。
std::expected<std::vector<ProviderConfig>, std::string> ParseProvidersConfig(
    const nlohmann::json& providers_json, const std::string& file_path_for_error);
std::expected<ProviderCommitReceipt, std::string> UpdateProvidersInConfigFile(
    const std::string& file_path, const std::vector<ProviderConfig>& providers);

// 只改 active_provider 字段，其余 JSON 原样保留。前者供项目级固定选择，
// 后者供 /provider switch 记住全局的上次选择。
std::expected<void, std::string> UpdateActiveProviderInConfigFile(const std::string& file_path,
                                                                    const std::string& name);
std::expected<std::string, std::string> SetActiveProviderInGlobalConfig(const std::string& name);

// /provider add/remove/set 永远改用户主目录的全局 config.json，不碰项目配置。
// 回执按 HC-07 统一合同(见 ProviderCommitReceipt):成功 = 已换名(分档
// 如实),失败 = 未提交、盘面未动;删除/设置找不到名字时报错,不碰文件。
std::expected<ProviderCommitReceipt, std::string> AddProviderToGlobalConfig(const ProviderConfig& provider);
std::expected<ProviderCommitReceipt, std::string> RemoveProviderFromGlobalConfig(const std::string& name);

// /provider set native_web_search 用:把全局配置里对应 provider 的
// native_web_search 改掉再原样落盘(SetProviderNativeWebSearch 做实际改
// 字段那一步)。找不到这个 provider 名字就报错、不碰文件。
std::expected<ProviderCommitReceipt, std::string> SetProviderNativeWebSearchInGlobalConfig(
    const std::string& name, bool enabled);

std::expected<ProviderCommitReceipt, std::string> SetProviderPromptCachingInGlobalConfig(
    const std::string& name, bool enabled);

// /provider set extra_body 用:整段替换全局配置里对应 provider 的
// extra_body 再落盘。找不到这个 provider 名字就报错、不碰文件。
std::expected<ProviderCommitReceipt, std::string> SetProviderExtraBodyInGlobalConfig(
    const std::string& name, const nlohmann::json& body);

// /doctor cache usage 探针写回用:把全局配置里对应 provider 的 stream_usage
// 连同"已声明"标记一起落盘。找不到名字报错、不碰文件。
std::expected<ProviderCommitReceipt, std::string> SetProviderStreamUsageInGlobalConfig(const std::string& name,
                                                                                        bool enabled);

// /provider set extra_header 用:设置(或者 value 为空串时删除)全局配置里
// 对应 provider 的某一条 extra_headers,再落盘。找不到这个 provider 名字就
// 报错、不碰文件。
std::expected<ProviderCommitReceipt, std::string> SetProviderExtraHeaderInGlobalConfig(
    const std::string& name, const std::string& header_name, const std::string& value);
std::expected<ProviderCommitReceipt, std::string> SetProviderUserAgentInGlobalConfig(
    const std::string& name, const std::string& user_agent);

// /provider set auth 用:把全局配置里对应 provider 的鉴权模式换成 mode 再
// 落盘(实际改字段那一步走 SetProviderAuthMode)。找不到名字报错、不碰文件。
std::expected<ProviderCommitReceipt, std::string> SetProviderAuthModeInGlobalConfig(const std::string& name,
                                                                                    ProviderAuthMode mode);

// /provider set auth env/inline 补齐版:切模式的同时把缺的变量名/key 一并
// 写上,不留半截配置(env 要求变量名非空、inline 要求 key 非空,校验兜底)。
std::expected<ProviderCommitReceipt, std::string> SetProviderAuthEnvInGlobalConfig(const std::string& name,
                                                                                   const std::string& key_env);
std::expected<ProviderCommitReceipt, std::string> SetProviderAuthInlineInGlobalConfig(const std::string& name,
                                                                                      const std::string& api_key);

// /provider edit 用(容错单):把全局配置里 name 那条 provider 整条换成
// provider 再落盘(实际替换那一步走 ReplaceProvider 纯函数,校验兜底)。
// 找不到名字、或者想顺手改名(provider.name != name),都报错、不碰文件。
// 其他条目原样保留。
std::expected<ProviderCommitReceipt, std::string> ReplaceProviderInGlobalConfig(const std::string& name,
                                                                                const ProviderConfig& provider);

// 把一段 JSON 文本解析成 FileConfig。file_path_for_error 只用来拼错误信息,
// 不影响解析本身。JSON 坏了、或者顶层不是一个 object,都返回带路径的错误。
std::expected<FileConfig, std::string> ParseFileConfigJson(const std::string& json_text,
                                                             const std::string& file_path_for_error);

// 纯函数,不碰 IO:解析 config.json 里的 "hooks" 字段(整个 JSON object)。
// pre_tool/post_tool 是数组,每项 {"matcher": "工具名或 *(缺省当 *)",
// "command": "..."(必填,字符串)};session_start/session_end 也是数组,
// 每项只认 {"command": "..."}(写了 matcher 也不看,不报错)。
// hooks_json 不是 object、四个字段里任意一个不是数组、数组元素不是
// object、缺 command、字段类型不对……都直接报错,错误信息带上
// file_path_for_error 和具体是第几项,方便定位。
std::expected<HooksConfig, std::string> ParseHooksConfig(const nlohmann::json& hooks_json,
                                                           const std::string& file_path_for_error);

// 纯函数,不碰 IO:解析 config.json 里的 "mcpServers" 字段(整个 JSON
// object)。每个键是服务器名,值是 {"command": "...(必填,字符串)",
// "args": ["...", ...](可选,字符串数组,缺省空),
// "env": {"K": "V", ...}(可选,字符串到字符串的 object,缺省空)}。
// mcp_servers_json 不是 object、某个服务器的值不是 object、缺 command、
// args/env 类型不对……都直接报错,错误信息带上 file_path_for_error 和
// 具体是哪个服务器的哪个字段,方便定位。
std::expected<std::map<std::string, McpServerConfig>, std::string> ParseMcpServersConfig(
    const nlohmann::json& mcp_servers_json, const std::string& file_path_for_error);

// 纯函数,不碰 IO:解析 config.json 里的 "search" 字段(整个 JSON object)。
// 格式 {"provider": "tavily"|"brave"|"serper", "api_key": "..."},两个字段
// 都必填。search_json 不是 object、provider 不是这三家之一、api_key 缺失或
// 空串……都直接报错,错误信息带上 file_path_for_error,方便定位。
std::expected<SearchConfig, std::string> ParseSearchConfig(const nlohmann::json& search_json,
                                                             const std::string& file_path_for_error);
// 纯函数,不碰 IO:解析 config.json 里的 "lsp" 字段(整个 JSON object)。
// 每个键是语言名,值是 {"command": "...(必填,字符串)",
// "args": ["...", ...](可选,字符串数组,缺省空),
// "extensions": [".cpp", ...](必填,非空字符串数组),
// "idle_minutes": 10(可选,正整数,缺省 10)}。
// lsp_json 不是 object、某个语言的值不是 object、缺 command、extensions
// 缺失/空/类型不对、idle_minutes 不是正整数……都直接报错,错误信息带上
// file_path_for_error 和具体是哪个语言的哪个字段,方便定位。
std::expected<std::map<std::string, LspServerConfig>, std::string> ParseLspServersConfig(
    const nlohmann::json& lsp_json, const std::string& file_path_for_error);

// 纯函数,不碰 IO:校验 config.json 里的 "extra_body" 字段——必须是一个
// JSON object(允许任意嵌套值,具体每个键怎么用是各家服务商自己的事,这里
// 只挡"顶层压根不是 object"这种明显写错的情况)。
std::expected<nlohmann::json, std::string> ParseExtraBodyConfig(const nlohmann::json& extra_body_json,
                                                                  const std::string& file_path_for_error);

// 纯函数,不碰 IO:校验 config.json 里的 "extra_headers" 字段——必须是一个
// 字符串到字符串的 JSON object(HTTP 头名 -> 值),某个值不是字符串就报错。
std::expected<std::map<std::string, std::string>, std::string> ParseExtraHeadersConfig(
    const nlohmann::json& extra_headers_json, const std::string& file_path_for_error);

// 分层加载的结果:项目级(<cwd>)、全局(<主目录>)各一份,都可能缺。
// 两级都读、按字段合并交给 MergeConfig。migration_notice 是两级迁移通知
// 合并成的一段(哪一级发生了旧位置→新位置迁移就记上,都没有就 nullopt)。
struct LoadedFileConfigs {
    std::optional<FileConfig> project;  // <cwd>/.lubancode/config.json
    std::optional<FileConfig> global;   // <主目录>/.lubancode/config.json
    std::optional<std::string> migration_notice;
};

// 找配置文件,项目级与全局各自独立地找一遍:
//   每一级:先看新位置 <目录>/.lubancode/config.json;没有再看旧位置
//   <目录>/.lubancode.json(存在就顺手迁移到新位置,见
//   MigrateConfigFileIfNeeded)。都没有就那一级留 std::nullopt(不算错)。
// cwd 与主目录是同一个目录时(在主目录里跑),只当项目级读一份,全局留空,
// 免得同一份文件读两遍、来源标记打架。找到了但解析失败,返回错误(带路径)。
//
// 应用根语义(应用Worker接入单 P1)在两级之上另有两道裁剪:
//   - LUBANCODE_HOME 设置时,全局层改读参数根下的 config.json
//     (即 <LUBANCODE_HOME>/config.json,无 .lubancode 一层、无旧位置
//     迁移——参数根是新地界,.lubancode.json 旧账与它无关);
//   - LUBANCODE_MANAGED=1 托管模式下,cwd 项目级整层裁掉:默认不读
//     cwd/祖先目录里的配置,只有部署档点名来源才参与(P2 起接档字段)。
std::expected<LoadedFileConfigs, std::string> LoadFileConfigs();

// 全局配置文件的落点(读与写同一条):应用根语义 = <LUBANCODE_HOME>/
// config.json;个人模式 = <主目录>/.lubancode/config.json(原样)。
// SaveConfigFile 与 /provider 命令族写全局配置都走这里,不各拼各的。
// 无可用根(主目录取不到且应用根未设)返回 nullopt。
std::optional<std::string> GlobalConfigFilePath();

// 真正的入口:读 LUBAN_ / LUBANCODE_ 专属环境变量并读配置文件，按上述
// 优先级合并；不隐式读取 ANTHROPIC_* / OPENAI_* 通名。
std::expected<ConfigResult, std::string> LoadFromEnv();

// 读 --system-prompt / system_prompt_file 指向的人格文件,UTF-8 原样读入,
// 整篇作为字符串返回。文件打不开(不存在、没权限……)或者内容是空的,
// 都返回带路径的可读错误——语义上这两种情况都没法拿来当人格段用。
std::expected<std::string, std::string> ReadSystemPromptFile(const std::string& path);

}  // namespace lubancode::config
