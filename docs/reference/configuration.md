# LubanCode 配置

会话格式已默认切到 v3。旧格式管理命令、离线 usage、Telemetry 与新合同接线边界见 [Session v3](../architecture/session-v3.md)及[待清理清单](../development/v3-legacy-audit.md)。

[文档首页](../README.md) · [功能总览](feature-index.md) · [命令手册](commands.md) · [Provider 目录](../features/providers/catalog.md) · [模型与 Schema 深挖](../architecture/providers/schema.md) · [扩展指南](../features/extensions/README.md) · [架构说明](../architecture/README.md)

lubancode 要跟大模型对话,得知道 `wire`(协议)、`base_url`、`api_key`、`model` 这几件事。本文档核实自 `src/config/config.hpp`、发行包 `skills/lubancode-config/SKILL.md` 与 `lubancode --help` 的真实输出,字段名与语义以代码为准。

## 先跑起来

最省事的路，是直接运行 `lubancode`，在开场页选“添加 Provider”。它会打开与 `/provider add` 相同的目录向导。也可选“暂时跳过”，先进入主界面，稍后再用 `/provider` 配置。若要手写一份最小配置，可放在 `~/.lubancode/config.json`：

```json
{
  "wire": "openai-responses",
  "base_url": "https://your-provider.example/v1",
  "api_key": "sk-...",
  "model": "your-model"
}
```

不想让密钥落盘，就把 `api_key` 换成环境变量 `LUBAN_API_KEY`（兼容保留 `LUBANCODE_API_KEY`）。要管多家服务，优先用下文 `providers` 数组与 `key_env`。

### 一份较完整的例子

下面这份把常用块摆在一处。它不是必抄模板。用到哪段，留哪段。

```json
{
  "active_provider": "openai",
  "theme": "dark",
  "language": "zh-CN",
  "think": "medium",
  "context_window": "256k",
  "compact_model": "",
  "max_steps_per_turn": 0,
  "tool_search_threshold": 20,
  "tool_search_token_floor": 1500,
  "deferred_tool_mode": "",
  "connect_timeout_ms": 15000,
  "stream_idle_timeout_secs": 60,
  "request_timeout_secs": 30,
  "request_hard_timeout_secs": 300,
  "status_panel": {
    "items": ["permission_mode", "provider", "model", "cwd", "git_branch", "context", "tokens"],
    "separator": " · "
  },
  "providers": [
    {
      "name": "openai",
      "base_url": "https://api.openai.com/v1",
      "wire": "openai-responses",
      "key_env": "OPENAI_API_KEY",
      "model": "gpt-5.4",
      "context_window": "256k"
    }
  ],
  "memory": {
    "enabled": false,
    "use": true,
    "learn": "review",
    "generate": true,
    "max_index_bytes": 16384,
    "max_retrieval_bytes": 8192,
    "max_results": 3
  },
  "hooks": {
    "schema_version": 2,
    "PreToolUse": [],
    "pre_tool": [],
    "post_tool": [],
    "session_start": [],
    "session_end": []
  },
  "mcpServers": {},
  "lsp": {}
}
```

密钥由 `OPENAI_API_KEY` 提供，不写进 JSON。`memory.enabled` 此处故意保持 `false`；看清数据边界后再开。

## 一、配置分层与优先级

配置文件按**两级目录**各放一份,两级都读、**按字段**逐个合并(不是整份谁盖谁):

- **项目级**:当前目录 `<cwd>/.lubancode/config.json`。
- **全局**:用户主目录 `~/.lubancode/config.json`(Windows 是 `%USERPROFILE%`)。

每一级各自还认旧位置 `<目录>/.lubancode.json`——读到旧位置、且对应新位置尚无文件时,lubancode 启动时会自动把它迁移到新位置,并打一行"配置已迁移到 ..."通知;搬家失败也不中断程序,照旧用回旧文件。

**只在主目录里跑**(`cwd` 就是主目录)时,只当项目级一份读,不重复。

字段逐个决,高到低:

1. **`LUBAN_*` 顶层连接环境变量**：`LUBAN_BASE_URL`、`LUBAN_API_KEY`、`LUBAN_MODEL`。
2. **`LUBANCODE_*` 专属环境变量**（兼容保留；与对应 `LUBAN_*` 同设时后者优先）。
3. **项目级** `config.json`。
4. **全局** `config.json`。
5. **内置默认值**。

顶层解析**不再隐式读取** `ANTHROPIC_*`、`OPENAI_*` 等通名，避免被 Claude Code、Codex 或代理注入的变量污染。唯一例外是 provider 的 `key_env`：它是用户显式指定的任意变量名（包括通名），仍会照常读取，不做前缀拦截。例如上文 provider 明写 `"key_env": "OPENAI_API_KEY"` 时，该变量仍有效。

逐字段合并:项目级写了某字段就用项目级那一份,项目级缺的字段回退全局,全局也缺再往下一级找。`mcpServers`、`search`、`lsp`、`status_panel` 这几段是**整段回退**(不做键级混合)——项目级写了就用项目级那一整段,否则用全局那一整段。例外是 `hooks`:全局与项目两层**相加**(两层都跑,项目级删不掉全局的钩子;项目级钩子须经信任审查,见 [Hooks 手册](../features/extensions/hooks.md))。`tool_search_threshold`、`tool_search_token_floor`、`deferred_tool_mode`、`connect_timeout_ms`、`stream_idle_timeout_secs`、`request_timeout_secs`、`request_hard_timeout_secs` 只从配置文件(项目级 > 全局)或内置默认值来,没有环境变量这一级。

`/config`(或 `lubancode --config`)会打出每个字段最终来自哪一级,排查配置问题用。

### 为什么要有专属环境变量

不少人机器上已经装了 Claude Code、Codex 之类的工具,其 shell 可能带着 `ANTHROPIC_*`、`OPENAI_*` 通名。lubancode 顶层不会读取这些变量；请用 `LUBAN_*`，既有 `LUBANCODE_*` 仍兼容，或放一份配置文件。provider 显式写出的 `key_env` 不受这条限制。

## 二、config.json 字段表

`config.json` 顶层须是 JSON object;字段可只写一部分,缺的往下一级找。

| 字段 | 类型与取值 | 默认值 | 说明 |
| --- | --- | --- | --- |
| `wire` | `anthropic-messages` / `openai-responses` / `openai-chat-completions` / `google-generate-content` | `anthropic-messages` | 选择四条 wire。旧名 `anthropic`、`responses`、`chat_completions`、`chat` 仍可读；展示与写回用规范名。 |
| `base_url` | 字符串 | 无内置默认值 | 模型服务根地址。 |
| `api_key` | 字符串 | 无内置默认值 | 模型服务认证值,别提交进仓库。 |
| `model` | 字符串 | 无内置默认值 | 发请求所用模型名。 |
| `active_provider` | 字符串 | 空 | 上次选中的 provider 名；启动时从 `providers` 展开连接、密钥来源、模型与私有参数。项目级可钉住选择，否则回退全局。 |
| `theme` | `dark` / `light` / `plain` | `dark` | 终端配色;管道或重定向到文件时自动降为 `plain`。 |
| `status_panel` | JSON object | 见下文 | 定制输入框下方常驻状态栏的字段、顺序与分隔符；项目级整段压过全局。 |
| `think` | `none`/`low`/`medium`/`high`,可留空 | 空串 | 推理强度;空串时不往请求里带推理参数(跟无此功能的旧版本行为一致)。 |
| `soul` | 空串 / `default` / `off` / `souls/` 下文件名(不带 `.md`) | 空串 | 风格叠加层。空串和 `default` 读 `SOUL.md`;`off` 不叠加。 |
| `context_window` | 字符串或整数,支持 `256k`/`512k`/`1m` 或裸数字 | `256000` | 会话上下文窗口(token),`k=1000`、`m=1000000`(十进制)。 |
| `compact_model` | 字符串,可留空 | 空串 | `/compact` 专用模型;空串就沿用会话模型。模型在目录里带 `context_window` 时,压缩输入按它单独算预算(窗口 − 输出预留 − 协议余量),装不下明确拒绝、不截史。 |
| `compact_partition_count` | 整数,`2..8` | `4` | compact 触发后把原始 turns 切成几份:按 L1 工作视图 token 平衡切分,边界只落完整 turn 之间,前 `n-1` 份各 map 一次,末份保留热区原文。越界报错、不静默夹值;`/context` 的 "compact turn 策略" 行与 `/compact --dry-run` 的分区计划都按它算。 |
| `normal_model` / `cheap_model` / `lao_model` | 字符串,可留空 | 空串 | 三档模型角色的简写，只换模型名并沿用当前 provider；未配置的 cheap/lao 回落 normal。 |
| `model_roles` | JSON object | 空 object | 三档模型角色的完整路由，可分别指定 provider、model、effort、context window 与输出上限。见下节。 |
| `max_context_chars` | 正整数 | (已拆除) | 旧的按字节硬切安全网,已随字节轴裁剪一起移除——两套口径松紧随语言漂移(英文裁早、中文失守),保护收敛到 token 窗口一条轴。旧配置文件里写了这个键,读入时只打一条弃用提示,不再生效;上下文保护统一看 `context_window`。 |
| `features.trajectory` | 任意(已死) | (不生效) | 轨迹账恒开(会话真账只有 Trajectory Journal 一种,没有"关闭态"),开关已删。旧配置里写了这个键——`true`/`false`/`"yes"`/`1`/任意垃圾值——都不拦加载,读到只打一条弃用提示;再过一两个版本连忽略一并移除,别再写。 |
| `max_steps_per_turn` | 非负整数 | `0`(无上限) | **主回合局部保险**(turn 预算单 §4.4 的正名):主会话一次用户输入内,agent 主循环最多走几次模型请求——一步 = 一次模型请求,一步可含多枚工具调用。它不是子代理的任务总预算;子代理的任务总量走 `subagent.default_max_turns` 与 Agent YAML 的 `runtime.max_turns`(见下节"两道预算闸")。不配或配 `0` = 不设上限,防跑飞靠 ESC/Ctrl+C;配正整数才是硬上限。负数或非法值静默忽略。旧名 `max_turns` 仍可读入(兼容期,读到会打弃用提示);两者同现且值不同会明报冲突并采用新名。 |
| `system_prompt_file` | 字符串,UTF-8 文本路径 | 无 | 人格段文件路径;没配就用内置人格,`--system-prompt` 命令行参数会压过它。 |
| `tool_search_threshold` | 非负整数 | `20` | 注册工具总数超过此数才启用延迟挂载(工具搜索);`0` 永不延迟。 |
| `tool_search_token_floor` | 非负整数 | `1500` | 延迟挂载的 token 预算门:延迟工具全量常驻的声明 token 本金(名字+描述+schema)低于此值时,总数过了阈值也不启用——本金太小,启用反比全量常驻贵(依据 P0 baseline 实测,见 [工具参考·延迟挂载](tools.md#延迟挂载与工具搜索))。`0` 关掉这道门,只看枚数。 |
| `deferred_tool_mode` | `auto` / `disabled` / `proxy_reference` / `native_reference` / `legacy_expand`,可留空 | 空 = 按 `auto` 解析 | 延迟工具命中之后的走法。未配置(空)与 `auto` 同待遇,能力驱动——明确支持原生引用的模型(anthropic wire 且目录声明 `deferred_tools`)走 `native_reference`,其余落 `proxy_reference`(2026-09-03 真机 §12.5 质量对照过门后的默认,证据档已删、存 git 历史);`legacy_expand` 是兼容档,**cache-hostile**(命中后 schema 扩写回顶层,断前缀缓存),迁移窗内保留,启动横幅会明标;`proxy_reference` 通用代理路,前缀缓存不断;`native_reference` 写了但门不开会大声回落;`disabled` 全量常驻,压过两道闸。回退:显式写 `legacy_expand`/`disabled` 任一即压过默认。详见 [工具参考·延迟挂载](tools.md#延迟挂载与工具搜索)。 |
| `tool_calling` | `json` / `programmatic` / `auto` | `json` | 工具调用后端。`json` 保持现状；`programmatic` 强制 PTC，条件不满足时启动明报回落；`auto` 按能力画像与任务形状选，当前恒落 `json`。只从配置文件读，环境变量不认。见 [PTC 手册](../features/tools/ptc.md)。 |
| `agent.tool_execution` | `exclusive` / `parallel_read` | `exclusive` | 工具批执行策略(只读并行单)。`exclusive` 全串行,不声明即此档;`parallel_read` 让同一批调用里**连续的只读段**有界并行、写入与未知调用独占执行并挡住后续读取(段与独占节点互为屏障)。只放行审定过的内置 `read_file`/`search`,插件/MCP/需确认工具一律独占;任一只 Pre/Post 工具 Hook 在场或批次混入 job_handle/native_deferred 时整批回退串行。终端、one-shot、app-server、Gateway、子代理同一轴,子代理整份继承。认不得的值按默认档收口。坏值静默跳过。 |
| `agent.parallel_read_concurrency` | 正整数 `1..16` | `4` | `parallel_read` 策略下读段的并发上限。`1` = 调度器不接管,完整串行语义。越界值按 1/16 钳制。 |
| `ptc` | JSON object | 见 [PTC 手册](../features/tools/ptc.md) | Python 解释器、资源上限、调用/并发上限、受限 token 与入选工具白名单。项目级整段压过全局。 |
| `memory` | JSON object | `enabled=false` | 项目记忆开关、读写子开关与召回预算，见下节。只能由全局配置打开。 |
| `language` | `zh-CN` / `en` / 语言包语言码 | 空 = 跟系统 | 界面语言。 |
| `hooks` | JSON object | 四类数组都空 | 外部命令钩子,详见下节。 |
| `mcpServers` | JSON object | 空 object | MCP stdio 服务器表,详见下节。 |
| `search` | JSON object | 未配置 | 搜索服务;不写时 `web_search` 工具不注册。 |
| `lsp` | JSON object | 空 object | 语言服务器表;不写时 `lsp` 工具不注册。 |
| `channels` | JSON object | 未配置 | 聊天平台渠道账号(QQ Bot/微信等)。**只认全局配置**——项目级出现 `channels` 段整份加载明拒;没写时零行为变化,不起线程不开端口。字段与策略见[渠道配置冻结](../architecture/channels/configuration.md)。 |
| `extra_body` | JSON object | 空 object | 顶层单 provider 写法下,每次请求浅合并进请求体顶层的额外字段,详见下节。 |
| `extra_headers` | JSON object(字符串到字符串) | 空 | 每次请求附带的额外 HTTP 头,详见下节。 |
| `user_agent` | 字符串,支持内置软件预设名或自定义 UA | 空串 | 模型 API 与 `/models` 列表请求的 `User-Agent` 头。支持 `claude-code`、`codex`、`kimi-cli`、`roocode`、`cline`、`cursor`、`opencode` 等预设名或任意自定义字符串；空串表示不覆盖底层默认请求头。 |
| `providers` | 数组,每项见下方 provider 字段表 | 空 | 多端模型配置,详见"provider 实战"一节。 |
| `connect_timeout_ms` | 正整数(毫秒) | `15000` | TCP+TLS 握手阶段超时上限。 |
| `stream_idle_timeout_secs` | 正整数(秒) | `60` | 流式(SSE)读空闲超时——连续这么多秒没收到字节就判定假死。 |
| `request_timeout_secs` | 正整数(秒) | `30` | 非流式请求(如拉模型列表)的整体超时。 |
| `request_hard_timeout_secs` | 非负整数(秒) | `300` | 每枚流式请求的无进展墙,`0` = 不设。期限从发出起算,每收到响应体字节就顺延一整格——字节还在来,流多长都不掐;连续这么多秒一个字节不来才落锤。connect/idle 两道闸都不触发的挂死绝境(典型:本机代理/TUN 截胡回环连接)由它兜底掐断,收场翻成"请求硬超时"。模型首字前思考过久撞上就显式调大。流已开始后断掉或撞这面墙的失败,自动重试至多 2 次(连接前失败、429/5xx 照旧走满阶梯)。与 `subagent.wall_clock_timeout_secs` 分工:那管一只任务整轮,这管一枚请求。 |

### 两道预算闸:主回合局部保险与子代理任务总账

预算分两层,字段分家、账本分家、文案分家(turn 预算单 §一):

- **主回合局部保险**——顶层 `max_steps_per_turn`:只管主会话一次用户输入内的模型请求数。这是本地保险,不是任务预算;后续若改名,候选名 `max_model_calls_per_input`,另立兼容单。
- **子代理任务总账**——`subagent.default_max_turns`(非负整数,默认未设 = `0` 不限):一只子代理任务从注册到终态,最多准入几次逻辑模型请求;父代理补话、孩子回信、Stop 钩子续跑共一本账,不会每轮重领。自定义 Agent 在 YAML `runtime.max_turns` 里自带预算时压过它;宿主 typed override 只能收窄。解析链:override > Agent 定义 > `subagent.default_max_turns` > 0(不限)。
- `subagent.max_steps_per_turn`(旧名 `subagent.max_turns`)是 legacy 每输入轮步数,兼容窗内照旧生效,新配置别再写。

**同名防混**:`max_turns` 这三个字在两个域里是两码事——**配置文件顶层**的 `max_turns` 是 `max_steps_per_turn`(每输入轮步数)的弃用别名;**Agent YAML `runtime.max_turns`**([agents.md](agents.md) 的 runtime 段)是任务总 turn 预算,跟 `subagent.default_max_turns` 同一层。两域同名不同物、极性相反(配置域里"新名是 steps、旧名 turns";Agent 定义域里"新名是 turns、旧名 steps"),各自解析互不串扰;写配置、读诊断都必须带上下文,别裸写 `max_turns`。

**四层词表互注**(Session/Turn/Step/Action 生命周期单,词表全文在 `src/agent/turn_budget.hpp` 文件头):上述预算键计数的是 **model turn = 四层里的 Step**(一次宿主准入的逻辑模型请求);`max_steps_per_turn` 的 "step" 是 **input round**(一次用户输入触发的一次 Run)——兼容窗内保留旧义,与四层 Step 不是一层。**该单不改任何预算键**:旧键一律原名、原计数、原作用域,`max_steps` 一类别名键不引入,改名不改账。逐 Step 对数(同场景新旧读法预算消耗相等)因无新键而平凡成立。

`/doctor agents` 列明两层各自的生效值与来源。

`base_url`/`api_key`/`model` 没有内置默认值——lubancode 不绑死哪一家模型服务。交互模式缺连接时会打开两项开场页：可直接添加 Provider，也可暂时跳过。跳过后 `/provider`、`/help` 等命令照常可用；发送普通消息时只提示先配置，不会拿空地址发请求。单发模式/管道模式仍直接报错，提示缺了哪些字段。

### 输出上限三级解析与预留封顶

`max_output_tokens`（模型单次响应最多生成多少 token）按三级解析，从低到高：**模型目录声明**（`models.json` 条目）< **provider 声明**（`providers[]` 条目）< **配置文件显式值**（顶层 `agent.max_output_tokens`，子代理另有 `subagent.max_output_tokens`）。三级都缺席 = unset：chat/responses 请求不带该字段、交服务端默认，anthropic wire 必填、由 client 落公开兜底。生效值与来源可在 `/config`、`/context` 与 agent 查看态里查到。

**能力上限 ≠ 每次请求的输出预留**。目录/provider 声明的是"这个模型最多能给"；token 预检估算"下一请求放不放得下"时用的输出预留另有封顶——主会话与子代理同尺：`clamp(窗口/8, 8k, 32k)`，窗口未知按 32k。配置文件显式值不封顶：用户手笔，尊重原值。有了这顶帽，256k 窗 × 128k 目录声明的模型，输入过半不再被误判"上下文将尽"。

请求实发的 `max_tokens` 字段另账处理：输入 + 声明上限超窗、而输入 + 封顶预留装得下时，实发值优雅降级为 `窗口 − 输入 − 协议余量`（下限 8k），模型照常调工具，不打收尾交代。只有封顶后仍装不下（历史真满）才走应急支：预留收窄放行 + 注入一次"请立即收尾"的交代；连续两轮应急放行的会话，后台子代理完成回流不再自动另起一轮，改为打一枚"上下文将尽"通知，请 `/compact` 或开新会话——用户显式输入不受影响。

子代理侧同款帽子落在 profile 构造层（`BuildSubagentRuntimeProfile`）：继承的能力级声明超出 `clamp(窗口/8, 8k, 32k)` 的部分收窄，来源记 `subagent_default`；显式配置不收。Agent YAML 的 `runtime.max_output_tokens` 属配置文件一级，详见 [agents.md](agents.md)。

### 模型角色与 `/model roles`

`normal` 管普通主会话，`cheap` 管压缩、记忆抽取、会话标题等小活，`lao` 管规划类任务。`/model roles` 会列出三档最终落到哪家 provider、哪个模型、哪档 effort，以及配置来源。

```json
{
  "model_roles": {
    "cheap": {
      "provider": "deepseek",
      "model": "deepseek-v4flash",
      "effort": "low",
      "context_window": "128k",
      "max_output_tokens": "8k"
    }
  }
}
```

`provider` 须与 `providers[]` 中的 `name` 对上。跨 provider 时，LubanCode 会按目标条目另建 backend，连 wire、base URL、鉴权、headers 与 extra body 一并切换，不是在当前连接上只改一串模型名。

子代理眼下不走这三档路由。前台与后台子代理都跟随当前会话 provider、model 与 effort；`subagent` 段目前只管步数、输出、并发、深度与整轮超时。故而把 `cheap` 配成 `deepseek-v4flash`，会搬走压缩、抽取、标题等小活，不会把所有子代理搬过去。

### status_panel

输入框下方的状态栏默认依次显示确认档、模型、工作目录、Git 分支、context 百分比与 token 用量。`status_panel.items` 可重排或隐藏字段，`separator` 可换分隔符：

```json
{
  "status_panel": {
    "items": ["model", "cwd", "git_branch", "context", "effort"],
    "separator": " · "
  }
}
```

认得的字段如下：

| 字段 | 内容 |
| --- | --- |
| `permission_mode` | 当前五档审批状态及 Shift+Tab 下一档提示；稳定值为 `default` / `accept_edits` / `yolo` / `auto` / `dont_ask`。 |
| `model` | 当前会话模型。 |
| `cwd` | 当前工作目录；太长时从左侧收起，保住末级目录。 |
| `git_branch` | 当前 Git 分支；不在仓库时自动跳过，游离 HEAD 显示短哈希。 |
| `context` | 当前上下文占用百分比。 |
| `tokens` | 已用 token / 窗口 token；尚无实测用量时自动跳过。 |
| `provider` | 当前 provider；没有名字时自动跳过。 |
| `effort` | 当前推理档位；未设置时自动跳过。 |

数组顺序就是展示顺序。写空数组会留下空状态行；想保住 Shift+Tab 的可发现性，别删 `permission_mode`。这套字段在程序内拼装，不起 shell，不会因脚本迟滞拖住输入框。

### 项目记忆

项目记忆默认关闭。要用，须在全局 `~/.lubancode/config.json` 明写：

```json
{
  "memory": {
    "enabled": true,
    "use": true,
    "learn": "review",
    "generate": true,
    "user_enabled": false,
    "max_index_bytes": 16384,
    "max_retrieval_bytes": 8192,
    "max_results": 3
  }
}
```

- `enabled` 管总开关。
- `user_enabled` 管用户级记忆(跨项目偏好与反馈,住 `~/.lubancode/memory/user/`),默认关。只认全局配置授权;项目配置无权开启或写入,只能收窄成关。
- `use` 管同步召回。每轮只检索机器 catalog，最多注入 `max_results` 份正文，总计不超过 `max_retrieval_bytes` 字节。
- `learn` 管学习档位，三选一：`off` 不提候选不写入；`review`(默认)每回合结束用当前模型提 0～3 条候选进待审箱，`/memory review` 审过才入库；`auto` 自动写入，只认全局配置显式授权。旧写法 `generate` 仍可读：`generate=false` 等价 `learn=off`，`generate=true` 等价 `learn=review`。
- `max_index_bytes` 限制 `index.md` 文件本身的大小(它只给人看，不进 prompt)；`max_retrieval_bytes` 限制每轮命中正文总字节数；三项预算都须是正整数。

项目级 `.lubancode/config.json` 不能自行把记忆从关改开。全局开过后，项目配置可以关闭，或收紧 `use`、`learn` 与预算——项目级只能降档，不能替用户升到 `auto`。陌生仓库便不能替用户开启聊天提取。

Git 主工作树与 linked worktree 按 common git dir 共用一份记忆。正文放在 workspace 记忆树（`<workspaces>/<key>/memory/`，P0-3 起统一），分 `facts/` 与 `preferences/`；`index.md` 和 `.state/catalog.json` 都可从主题文件重建。记忆不写进会话 history，也不随 `/export` 导出。

交互会话可用 `/memory` 看状态。`/memory use on|off` 与 `/memory learn off|review|auto` 只改本场(只能降到全局授权以内)；`/memory review` 看待审候选，`accept`/`edit`/`reject` 处置；`/memory remember fact|preference 标题 [:: 正文]` 可显式排一条；`list`、`forget <id>`、`rebuild`、`stale`、`verify <id>`、`why [id]` 分别用来查看、归档、重建、查陈旧、续命与对账。

### providers 数组字段

`providers` 数组每一项对应一个模型服务端,`/provider` 命令族管理的就是这个数组(始终写进**全局**配置,不碰项目配置)。

| 字段 | 类型 | 说明 |
| --- | --- | --- |
| `name` | 字符串,必填 | provider 名字,`/provider switch <名字>` 用。 |
| `base_url` | 字符串,必填 | 服务根地址。 |
| `wire` | `anthropic-messages` / `openai-responses` / `openai-chat-completions` / `google-generate-content` | 协议；旧名只作兼容输入。 |
| `key_env` | 字符串 | 密钥所在环境变量名(默认只记名字,不落明文密钥)。别用 `ANTHROPIC_*`/`OPENAI_*` 这类通名——Claude Code、Codex、代理工具都可能往里塞别家的钥匙,撞上了启动会给警告,但更稳妥的是换个专用变量名。 |
| `api_key` | 字符串,可选 | 明文密钥,展示/日志一律打码。取钥优先级(自上而下):`key_env` 指的变量存在且有值,用它(压过 `api_key`;两把都有且不一致时启动打一行警告,明示用的是变量那把);变量没设,回落 `api_key`;两把都无才报缺。 |
| `model` | 字符串,可选 | 默认模型,留空仍可 `/model` 选。 |
| `model_reasoning_effort` | 字符串,可选 | 切到该 provider 时按 `/think` 同一套机制应用的推理档位。 |
| `context_window` | 字符串或整数 | 上下文窗口,默认 `256000`。 |
| `native_web_search` | 布尔 | 是否声明服务端原生联网搜索,默认 `false`。 |
| `supported_think_levels` | 字符串数组,可选 | 该端声明的推理档位表,`/think` 裸敲列出;没声明时 UI 写"未经能力验证",不猜。 |
| `think_param` | 字符串,可选 | 推理档位的请求参数名,默认 `reasoning_effort`;有的兼容端叫别的名字。只影响 `chat_completions`。 |
| `think_passthrough` | 布尔,可选 | 档位值是否原样透传,默认 `true`;声明 `false` 提示服务端只认自家映射。 |
| `metrics_url` | 字符串,可选 | `/doctor cache` 读服务端指标(Prometheus 文本,vLLM `/metrics` 那套)的地址;空 = 不读,绝不擅自探公网。 |
| `stream_usage` | 布尔,可选 | 该端支持 Chat 流式 `stream_options.include_usage`;写了键就算声明(显式 `false` = 确认不支持),没写时启动会提醒"统计可能恒为 0"。 |
| `extra_body` | JSON object | 该端每次请求浅合并的额外顶层字段。 |
| `extra_headers` | JSON object | 该端每次请求追加/覆盖的 HTTP 头。 |
| `user_agent` | 字符串,可选 | 该端请求模型 API 与 `/models` 时使用的 `User-Agent` 头,支持内置预设名(`claude-code`、`codex`、`kimi-cli`、`roocode`、`cline`、`cursor`、`opencode`)或任意自定义字符串。 |

### `/provider` 与 `/user-agent` (`/ua`) 命令用法

```
/provider list
/provider refresh                       从 GitHub 更新常见厂家目录
/provider add                          从常见厂家目录选择；末项为全手填
/provider add <名字>                    同上，预填本地 provider 名
/provider add <名字> <base_url> <规范 wire> [--key-env 变量名] [--key 明文key] [--model 模型] [--effort 档位] [--window 大小] [--user-agent UA或预设]
/provider switch <名字> [模型]
/provider remove <名字>
/provider set <名字> native_web_search on|off
/provider set <名字> extra_body <JSON object>
/provider set <名字> extra_header <头名> <值>
/provider set <名字> user_agent <预设或自定义UA>
/user-agent [预设名|自定义UA|list|clear]   交互式选择软件预设或直接切换(/ua 同义)
```

`/provider switch` 校验成功便记住选择。项目配置已写 `active_provider` 时继续写回项目；其余场景写入全局 `~/.lubancode/config.json`。这里只存名字，密钥仍留在 provider 的 `api_key` 或 `key_env`。`LUBANCODE_*` 专属环境变量照旧压在最上。

### 界面语言与语言包

`language` 字段(及 `LUBANCODE_LANG` 环境变量)取 `zh-CN` / `en` / 语言包语言码,空 = 跟系统。内置中英文编译进程序;其余语言靠 `~/.lubancode/languages/*.json` 外部语言包扩展——文件名即语言码(`ja.json` → `ja`),内容是平面键值对,没翻到的键自动回退中文。坏语言包警告跳过,不阻断启动。

```json
// ~/.lubancode/languages/ja.json
{ "language.name": "日本語 (ja)", "cmd.clear.done": "会話履歴をクリアしました" }
```

会话内 `/language` 即时切换。机制、回退链、键名规矩详见[界面多语言](../development/i18n.md)。

## 三、LUBAN_* / LUBANCODE_* 环境变量表

| 环境变量 | 对应字段 | 取值 |
| --- | --- | --- |
| `LUBAN_BASE_URL` | `base_url` | 模型服务根地址；优先于 `LUBANCODE_BASE_URL`。 |
| `LUBAN_API_KEY` | `api_key` | 模型服务认证值；优先于 `LUBANCODE_API_KEY`。 |
| `LUBAN_MODEL` | `model` | 模型名；优先于 `LUBANCODE_MODEL`。 |
| `LUBAN_USER_AGENT` | `user_agent` | 模型请求 `User-Agent`(支持软件预设名或任意自定义字符串)；优先于 `LUBANCODE_USER_AGENT`。 |
| `LUBANCODE_WIRE` | `wire` | 四条规范名；旧名 `anthropic`、`responses`、`chat_completions`、`chat` 也认。 |
| `LUBANCODE_BASE_URL` | `base_url` | 模型服务根地址。 |
| `LUBANCODE_API_KEY` | `api_key` | 模型服务认证值。 |
| `LUBANCODE_MODEL` | `model` | 模型名。 |
| `LUBANCODE_USER_AGENT` | `user_agent` | 模型请求 `User-Agent`(支持软件预设名或任意自定义字符串)。 |
| `LUBANCODE_MAX_CONTEXT` | (已拆除) | 旧的字节轴裁剪阈值。设了只打一条弃用提示,不再生效;上下文窗口走 `LUBANCODE_CONTEXT_WINDOW`。 |
| `LUBANCODE_MAX_STEPS_PER_TURN` | `max_steps_per_turn` | 非负整数;`0` = 不设上限,负数或无效值当没设。旧名 `LUBANCODE_MAX_TURNS` 仍可读入(兼容期);两者同设且值不同会明报冲突并采用新名。 |
| `LUBANCODE_THEME` | `theme` | `dark`、`light` 或 `plain`。 |
| `LUBANCODE_LANG` | `language` | `zh-CN`/`en`/语言包语言码;空 = 跟系统。 |
| `LUBANCODE_SYSTEM_PROMPT_FILE` | `system_prompt_file` | UTF-8 人格文件路径。 |
| `LUBANCODE_CONTEXT_WINDOW` | `context_window` | `256k`/`512k`/`1m` 或正整数。 |
| `LUBANCODE_COMPACT_MODEL` | `compact_model` | 压缩模型名;空值当没设。 |
| `LUBANCODE_THINK` | `think` | `none`/`low`/`medium`/`high`。 |
| `LUBANCODE_SOUL` | `soul` | `default`、`off` 或 `souls/` 下魂名。 |
| `LUBANCODE_FORCE_COLOR` | 终端颜色开关 | 设为 `1` 时,管道/重定向也强制尝试输出颜色;不写入 `config.json`。 |
| `LUBANCODE_CONFIRM_MODE` | 会话起手确认档 | `default`、`accept_edits`、`yolo`、`auto` 或 `dont_ask`；旧值 `confirm` 兼容为 `default`，但已弃用。不写入 `config.json`，优先级低于 `--yes`，高于 `settings.local.json`；非法值告警并保守回到 `default`。 |
| `LUBANCODE_HOME` | 应用专用参数根 | 非空绝对路径,值即根本身(不追加 `.lubancode`)。未设置=个人 `~/.lubancode` 旧布局原样。空值/相对路径/不可访问在启动时明拒,不静默回个人目录。详见[独立参数根与应用托管模式](#十二独立参数根与应用托管模式)。 |
| `LUBANCODE_DATA_HOME` | 独立运行数据根 | 非空绝对路径;未设置默认 `<LUBANCODE_HOME>/data`。仅在与 `LUBANCODE_HOME` 同设时采用;孤立设置、等于/包住参数根均在启动时明拒。 |
| `LUBANCODE_MANAGED` | 托管模式开关 | 只认 `1`(开)与 `0`(关),空串与其余值明拒。`=1` 即 Managed 档进程级入口,必须同设 `LUBANCODE_HOME`;托管模式下 cwd 项目级配置整层不读,缺件即拒、不回落个人默认。 |

环境变量设为空串,按没设处理——**例外是上面三枚应用根变量**(`LUBANCODE_HOME`/`LUBANCODE_DATA_HOME`/`LUBANCODE_MANAGED`):它们"未设置"与"设置为空"分开处理,空值是配置错误,启动即拒,不静默当没设。`LUBAN_*` 与对应 `LUBANCODE_*` 同设时采用 `LUBAN_*`。`ANTHROPIC_*`/`OPENAI_*` 不参与顶层解析；provider.key_env 显式指定它们时例外。`hooks`、`mcpServers`、`search`、`lsp`、`tool_search_threshold`、`tool_search_token_floor`、`deferred_tool_mode`、`connect_timeout_ms`、`stream_idle_timeout_secs`、`request_timeout_secs`、`request_hard_timeout_secs` 没有对应的 `LUBANCODE_*` 变量,只能写配置文件。

交互命令 `/update` 使用当前配置的 `connect_timeout_ms` 与 `request_timeout_secs`。启动参数 `--check-update` 在加载配置前执行，故用内置默认超时。两者都只访问 GitHub Release API，不带模型密钥。

## 四、hooks / mcpServers / search / lsp

这四段只从配置文件读,没有环境变量、也没有内置默认值这两级——不写就是空。

### hooks

`hooks` 现在有两套写法,可同文件共存:

**schema 2(推荐)**——键为 PascalCase 事件名(`PreToolUse`/`PermissionRequest`/`PostToolUse`/`SessionStart`/`SessionEnd`/`UserPromptSubmit`/`Stop`/`PreCompact`/`PostCompact`/`SubagentStart`/`SubagentStop`),每组 `matcher` + `hooks` 数组;handler 走 stdin JSON 协议,支持 exec form(`command`+`args`,不经 shell)、超时、`failure_policy`。**项目级的 hooks 须经 `/hooks` 信任审查后才执行**(按定义哈希,命令一改须重审)。事件全表、协议字段、决策归并与信任边界见 [Hooks 手册](../features/extensions/hooks.md)。

**旧格式(兼容保留,已废弃)**——`pre_tool`、`post_tool`、`session_start`、`session_end` 四个数组,每项须有字符串 `command`。命令交给平台默认 shell：Windows 用 `cmd.exe`，POSIX 用 `/bin/sh`。`pre_tool`/`post_tool` 可再写字符串 `matcher`:精确工具名,或 `"*"` 匹配全部工具;省略/空串也当 `"*"`。`session_start`/`session_end` 不看 `matcher`。旧语义不变:任意非零退出码拦 `pre_tool`、`LUBAN_TOOL_*` 环境变量照导、固定 30 秒。

另:全局与项目两层的 `hooks` 是**相加**关系(两层都跑),不再是项目级整段覆盖——与其余整段回退段(mcpServers/search/lsp)不同。

```json
{
  "hooks": {
    "PreToolUse": [
      { "matcher": "write_file", "hooks": [ { "command": "python", "args": ["check.py"] } ] }
    ],
    "pre_tool": [
      { "matcher": "write_file", "command": "echo about to write" }
    ],
    "session_start": [
      { "command": "echo session started" }
    ]
  }
}
```

### mcpServers

键是服务器名,值是 `{command(必填), args(可选,字符串数组), env(可选,字符串到字符串 object)}`。

```json
{
  "mcpServers": {
    "local-tools": {
      "command": "node",
      "args": ["C:/tools/mcp-server.js"],
      "env": { "MCP_MODE": "stdio" }
    }
  }
}
```

起进程握手成功后,工具以 `mcp__服务器名__工具名` 挂进工具表,`/mcp` 看状态。

### search

必须同时有 `provider`(只认 `tavily`/`brave`/`serper`)与非空字符串 `api_key`。配了这段才会注册 `web_search` 工具;`web_fetch` 工具无须配置,始终可用。

```json
{
  "search": {
    "provider": "tavily",
    "api_key": "<在本机填入搜索服务密钥>"
  }
}
```

### lsp

键是语言名(同时作 LSP 的 `languageId`),值是 `{command(必填), args(可选), extensions(必填,非空字符串数组), idle_minutes(可选,正整数,缺省 10)}`。

```json
{
  "lsp": {
    "cpp": {
      "command": "clangd",
      "args": ["--background-index"],
      "extensions": [".c", ".cc", ".cpp", ".h", ".hpp"],
      "idle_minutes": 10
    }
  }
}
```

配了才注册 `lsp` 工具(definition/references/symbols/diagnostics 语义查询),懒启动、闲置自动关停,`/lsp` 看各语言服务器状态。

## 五、extra_body / extra_headers:任意模型特殊参数

有的模型服务藏着自家专属字段。目录尚未建模的那一小撮，仍可用这两个扩展口。推理档位、thinking 开关与 budget 已由模型目录和四套 wire 正式处理，不走 `extra_body`。

- **`extra_body`**:JSON object。每次请求都浅合并进请求体顶层，同名键**整个覆盖**内置逻辑，不做深合并。只宜放目录未建模的厂商私有字段。
- **`extra_headers`**:JSON object,值必须是字符串。每次请求追加/覆盖 HTTP 头,同名覆盖内置头(包括 `Authorization`——自己配自己认);值留空表示删掉这条头。

不想手改 JSON,`/provider set` 也能改(`extra_body` 是整段替换语义,不是往里加键;设成 `{}` 或留空清掉):

```
/provider set demo extra_body {"temperature":0.2}
/provider set glm extra_header X-Api-Version 2024-06-01
```

`/provider list` 只提示配了几个键/几条头(如 `extra_body=2键`),不会把 JSON 原文糊到屏幕上。

## 六、provider 实战两例

### 例一:MiniMax,anthropic 协议

```json
{
  "providers": [
    {
      "name": "minimax",
      "base_url": "https://api.minimaxi.com/anthropic",
      "wire": "anthropic-messages",
      "key_env": "MINIMAX_API_KEY",
      "model": "MiniMax-M3"
    }
  ]
}
```

配好环境变量 `MINIMAX_API_KEY`,`/provider switch minimax` 即可切过去;也可以用 `/provider add` 向导一步步填,或者一行式:

```
/provider add minimax https://api.minimaxi.com/anthropic anthropic-messages --key-env MINIMAX_API_KEY --model MiniMax-M3
```

### 例二:GLM,Chat Completions + 正式推理参数

GLM 模型档位已经写进 provider 目录。`glm-5.2` 认 `max/xhigh/high/medium/low/minimal/none`；`glm-5.3` 只认 `low/high/max`。Chat 后端按档案写 `thinking.type` 与顶层 `reasoning_effort`：

```json
{
  "providers": [
    {
      "name": "glm",
      "base_url": "https://open.bigmodel.cn/api/paas/v4",
      "wire": "openai-chat-completions",
      "key_env": "GLM_API_KEY",
      "model": "glm-5.2",
      "model_reasoning_effort": "max",
      "extra_body": { "tool_stream": true },
      "extra_headers": { "X-Api-Version": "2024-06-01" }
    }
  ]
}
```

这份手写例子与内置 GLM 预设走同一路。平日直接 `/provider add` 选“智谱 GLM”即可。

## 七、settings.local.json:项目级本地权限

`<cwd>/.lubancode/settings.local.json` 存本项目的权限约定(照 Claude Code / Codex 的路数),**本地文件,不该提交**(首次落地时 lubancode 会尽力在 `<cwd>/.gitignore` 补一行,没有 `.gitignore` 就只给提示)。

```json
{
  "permissions": {
    "allow_tools": ["write_file"],
    "allow_commands": ["npm test", "git status"],
    "deny_commands": ["rm -rf"],
    "default_confirm_mode": "auto"
  }
}
```

全部字段可选,坏 JSON 只告警跳过、不崩:

- `allow_tools`:这些工具启动即进"总是允许"集合,本会话免确认。
- `allow_commands`:`run_command` 命令前缀白名单，命中后可免询问；`auto` 还会自动放行内置判定为安全的命令。
- `deny_commands`:`run_command` 命令前缀黑名单，命中时要求询问，压过 `allow_commands` 与会话“总是允许”。**已发布兼容例外：`yolo` 与 `--yes` 是显式全放，`deny_commands` 不拦；不要把这里当操作系统安全边界。** `dont_ask` 下命中后不能询问，因而直接拒绝。
- `default_confirm_mode`:字段名因兼容历史保持不变。合法值为 `default` / `accept_edits` / `yolo` / `auto` / `dont_ask`；旧值 `confirm` 仍按 `default` 读取，但已弃用。优先级低于 `--yes` / `LUBANCODE_CONFIRM_MODE`，高于内置 `default`；非法值告警并保守回到 `default`。`--yes` 始终选择 `yolo`。

确认某工具时按 `a`(本会话总是允许),真控制台里会多问一句要不要永久写进 `settings.local.json`。`/config` 会打一行 `permissions` 摘要。

## 八、模型目录 models.json

程序先从内置 `catalog/providers.json` 取得常见模型资料；还可以在**主目录**放一份 `~/.lubancode/models.json` 覆盖或补充。用户文件同 `slug` 优先。整份 JSON 坏了或某条写坏，只告警跳过，仍可退回内置目录。

```json
{
  "models": [
    {
      "slug": "MiniMax-M3",
      "display_name": "MiniMax M3",
      "description": "MiniMax 旗舰模型,anthropic 兼容端点,支持 Adaptive Thinking",
      "default_think": "high",
      "supported_think_levels": [
        { "effort": "none", "description": "关闭思考,直答,最快", "extra_body": { "thinking": { "type": "disabled" } } },
        { "effort": "high", "description": "开启 Adaptive Thinking,想多深由模型自己定", "extra_body": { "thinking": { "type": "adaptive" } } }
      ],
      "base_instructions": "工具调用要果断,能并行读文件就并行读;回答用中文,简洁准确。",
      "context_window": "1m",
      "supports_parallel_tool_calls": true,
      "input_modalities": ["text"],
      "truncation_policy": "auto"
    }
  ]
}
```

`slug` 必填,其余全部可选。命中目录条目时,启动和 `/model` 切换后自动应用 `default_think`、`context_window`、`base_instructions`;`supports_parallel_tool_calls`/`input_modalities`/`truncation_policy` 三项先解析存储,眼下不启用。用户在环境变量/配置文件里显式写的 `think`/`context_window` 压过目录默认。

## 九、~/.lubancode/ 目录一览

```text
~/.lubancode/
  config.json                         主配置
  models.json                         模型目录,可选
  cache/provider-catalog.json         从 GitHub 更新的厂家目录缓存
  system_prompt.md                    人格段(法),首启脚手架生成
  SOUL.md                             默认风格叠加层(魂),首启脚手架生成
  souls/                              备选魂;首启附 wenyan.md(文言文示例)
  prompts/                            提示词运行时模块,首启播种自内置版
    core/                             身份/干活方式/答话风格(默认人格)
    features/                         各工具方针段
    platforms/                        协议平台段
  workspaces/                         项目持久化唯一根(存储 v2)
    index.json                        目录账本:canonical 路径 → 门牌索引(可重建)
    <门牌>/                           工作区目录:路径 slug-sha256 前 8 位(≠workspace_key)
      workspace.json                  workspace v2 manifest(首次开仓原子写,自描述)
      sessions/<session_id>/          每场会话:session.json + main.jsonl
        subagents/<agent_run_id>.jsonl
        workflows/<workflow_run_id>/
        artifacts/sha256/             内容寻址 blob(召回快照等)
        checkpoints/ indexes/ exports/
      memory/                         项目记忆正文(facts/preferences/feedback/
                                       memory-candidates/)与 .state/(catalog、
                                       recall-traces)——与 sessions 同树
      lifecycle/<operation_id>/       管理操作回执(intent.json + result.json)
      tombstones/<session_id>.json    已删场的墓碑
  memory/user/                        全局记忆(跨项目,须全局授权;路径不动)
    preferences/ feedback/ archive/ index.md .state/catalog.json
  memory-jobs/                        后台记忆任务的 pending/running/failed 队列
  plugins/                            插件（*.dll/*.so/*.dylib、*.lua、plugin.json 目录）
  plugin-trust.json                   项目插件的内容指纹信任账
  skills/                            用户自装 Skill；同名时压过官方级
  languages/                          外部语言包(见 i18n.md)
```

工作区钥匙由身份裁决器统一计算（Git 公共目录 → 显式 marker → 项目 config → 启动 cwd 四级，见 [workspace 存储 v2 合同](../development/workspace-storage-v2/P0-0-contracts.md)）；主仓与 linked worktree 共用同一间 workspace。目录名只是门牌（路径 slug + seed 哈希前 8 位，给人看），查找走 `index.json` 账本——查账 → 新项目开房记账 → 账本坏了扫各房 `workspace.json` 自描述重建。旧版的平铺会话目录与按项目 key 分账的记忆目录已退场，新装只认 `workspaces/` 这棵树；升级安装不迁移旧档，旧目录原样保留、不再读写。

上表是个人 CLI 的布局。应用根语义(`LUBANCODE_HOME`,见[独立参数根与应用托管模式](#十二独立参数根与应用托管模式))下材料在参数根、状态在数据根,布局另有约定,个人目录零读写。

项目级的 `.lubancode/`(在 `<cwd>` 下)能放 `config.json`(按字段压过全局)、`settings.local.json`(本地权限,不进版本库)与 `skills/`(同名技能时项目级压过主目录级)。

官方 Skill 不再播种进主目录。便携包、Windows 安装与开发构建从 `<exe-dir>/skills/` 读取，并把同版本官方文档放在 `<exe-dir>/docs/`。POSIX 前缀安装则用 `<prefix>/share/lubancode/skills/` 与 `<prefix>/share/lubancode/docs/`。两处都守同一相对布局，故 `lubancode-config` 可从技能目录经 `../../docs` 读取官方文档。用户级与项目级还会各扫 `.agents/skills`、`.lubancode/skills`。同名优先级是项目 > 用户 > 官方，同层取 `.lubancode` > `.agents`。旧版主目录里带系统维护标记的 `lubancode-config` 副本会自动让位给发行包新版。

## 十、命令会改哪份文件

有些 slash 命令只改本场，有些会落盘。分清这层，排错省一半工夫。

| 动作 | 本场生效 | 默认落点 |
| --- | --- | --- |
| `/model` | 是 | 当前 Provider 的模型选择；按命令交互决定是否写回配置 |
| `/provider add/remove/set` | 是 | `~/.lubancode/config.json` 的 `providers` |
| `/provider switch` | 是 | 若项目已钉 `active_provider`，写项目配置；否则写全局配置 |
| `/think` | 是 | 可按交互选择写回配置；只切本场时不落盘 |
| `/soul` | 是 | 可写全局配置的 `soul` |
| `/language` | 是 | 可写全局配置的 `language` |
| `/prompt` | 是 | 管理主目录 prompt 文件；重建系统提示 |
| `/memory use on|off` | 是 | 不落盘，只改本场 |
| `/memory learn off|review|auto` | 是 | 不落盘，只改本场；项目配置不能把全局 `review` 抬成 `auto` |
| `/memory remember global <kind> 标题 :: 正文` | 是 | 全局记忆（`memory/user/`）唯一写入口：用户主动命令 + 全局配置 `memory.user_enabled` 授权，缺一不可；模型工具与自动抽取一律拒（`memory.global_unauthorized`） |
| `/memory review|accept|edit|reject` | 是 | 读写项目 `memory-candidates/`；接受后写入项目记忆 |
| `/memory stale|verify|refresh|why` | 是 | 检查、核验或解释项目记忆；`refresh` 会更新主题文件 |
| 确认提示按 `a` | 是 | 用户同意后，可写项目 `settings.local.json` |
| `Shift+Tab` | 是 | 切档即写本场 `session.json` 的 `approval_mode`（不碰 `config.json` 与 `settings.local.json`）；恢复、`/clear` 换账继承切后的档 |
| `/init` | 是 | 项目根 `AGENTS.md`；已有文件不覆盖 |

`/clear` 清对话，不重置配置。`/compact` 改会话历史，不改 `config.json`。`--reset-system-prompt` 只处理系统 prompt 文件。

## 十一、配置排错

### 先看最终值

```powershell
lubancode --config
```

它会列字段值与来源。别只盯某一份 JSON；上头可能还有环境变量，脚下也可能有项目配置。

### JSON 读不进来

配置须是 UTF-8 JSON object，不能写注释、尾逗号或裸反斜杠。路径在 JSON 里用 `/`，或把 `\` 写成 `\\`。

### 改了全局配置却没生效

依次查：

1. `LUBANCODE_*` 是否压在最上。
2. 当前目录 `.lubancode/config.json` 是否写了同字段。
3. `active_provider` 是否把连接参数展开成另一套值。
4. 是否只改了旧 `.lubancode.json`，而新 `config.json` 已存在。

### Provider 有 key，仍报未认证

若写 `key_env`，它存的是环境变量名，不是密钥。确认启动 LubanCode 的同一进程环境里真有该变量。

取钥优先级:`key_env` 指的变量存在且有值就用它(压过 `api_key`);变量没设回落 `api_key`;两把都无才报缺。空串一律按没设处理。两个常见坑:

- **撞车**:`key_env` 配了 `ANTHROPIC_AUTH_TOKEN` 这类通名,而 shell 里 Claude Code、Codex 或代理工具已经往里注入了别家的钥匙——变量压过配置里贴好的 `api_key`,服务端回 401。两把都有且不一致时启动会打警告(变量名 + 两把钥匙打码前缀),按提示 unset 变量,或 `/provider set <名字> auth inline` 改走明文。
- **不兜底的历史版**:`api_key` 落了盘、变量没设,老版本仍报"缺少配置: api_key"。现在的版本回落 inline,不再判缺。

### MCP、LSP、Hooks 改了却不生效

这些段在启动时建运行对象。改完重启。项目段是整段覆盖；项目里哪怕只写一台 MCP，也会盖住全局整张 `mcpServers` 表。

### `web_search` 不见了

`search.provider` 只认 `tavily`、`brave`、`serper`，且 `api_key` 必须非空。缺一项就不注册。`web_fetch` 不受这段影响。

### 自动压缩太早或太晚

上下文保护只有 token 一条轴（旧的 `max_context_chars` 字节安全网已拆除）。`context_window` 有两条触发线：回合前按服务端 usage 实测（80%），回合中按统一估算口径的 projected（系统提示+工具定义+历史+输出预留，80%）。另有两条独立保险：单条工具结果超过估算窗口的 25% 时尾部截断（防 read_file 吞大文件把 compact 摘要请求也撑爆）；模型不在目录、窗口查不到时按 128k 兜底窗口评估（主流模型窗口下限，宁早压不撞墙）。token 估算全库一把尺：ASCII 4 字符约 1 token，非 ASCII 每字约 1.5 token。

### 项目记忆开不起来

项目配置不能把全局关闭的记忆自行打开。先在 `~/.lubancode/config.json` 设 `memory.enabled=true`，再由项目配置收窄。

### 终端仍有颜色或完全没颜色

先看 `theme`，再看 stdout 是否为真终端，最后看 `LUBANCODE_FORCE_COLOR`。`plain` 主动禁色；强制颜色主要供集成测试和明确知道终端能力的场景。

## 十二、独立参数根与应用托管模式

外部应用(常驻后端、自动化宿主)起 LubanCode Worker 时,可以用三枚环境变量把 Worker 的材料来源与状态落点从个人 `~/.lubancode` 里切出来,钉进应用自备的目录树。个人 CLI 不设这些变量,一切照旧,旧账不迁移。

```powershell
$env:LUBANCODE_HOME      = 'D:\AppRuntime\config'    # 参数根(可只读)
$env:LUBANCODE_DATA_HOME = 'D:\AppRuntime\state'     # 数据根(可写;不设默认 <HOME>\data)
$env:LUBANCODE_MANAGED   = '1'                       # 托管模式
lubancode app-server --app-server-profile 'D:\AppRuntime\config\deployment.json'
```

三件事分开:参数根放材料(配置、提示部件、Agent/Skill 来源),数据根放运行状态(会话账、信任账、插件数据、缓存、日志),工作目录归任务本身。参数根与数据根是组织手段,不是操作系统沙箱——进程级隔离归多租户隔离单的部署档。

规矩(冻结合同全文见 [能力裁剪合同 §13](capability-contract.md)):

- `LUBANCODE_HOME` 的值就是参数根本身,不再追加 `.lubancode`;全局配置读 `<HOME>/config.json`。
- 两根都要非空绝对路径。空值、相对路径、建不动、数据根等于或包住参数根——启动即拒(stderr 人话,退出码 1),不静默回个人目录。`LUBANCODE_DATA_HOME` 单独设置(没给 `LUBANCODE_HOME`)也是配置错误。
- `LUBANCODE_MANAGED=1`(托管模式)下,cwd 里的项目级 `.lubancode/config.json`、个人 `~/.lubancode` 与 `~/.agents` 材料层整层不读;缺件即拒,不回落个人默认。托管必须显式给参数根。
- 会话账(workspaces)、workflow-runs、browser-artifacts、各类信任账、插件/包数据、缓存、日志、渠道账号状态树(`channels/`)、gateway profile 树(`gateway/`,含 gateway.json)在应用根语义下全落数据根;个人 CLI 仍全在 `~/.lubancode`,与从前逐字节一致。
- 宿主应用给每个 Worker 子进程构造专属环境,不改自己的全局环境,也不重定义 `HOME`/`USERPROFILE` 冒充参数根。

### 历史思考回传

默认有思考就原样回传，不再区分纯聊天、工具交互。`/think history off` 单独关闭回传，`/think history default` 或 `/think history all` 恢复。关闭本轮思考也会暂停回传；本地历史不删，重新开启后仍可回传。这个历史开关只作用于当前会话，切模型不会重置。

Kimi K2.6 自动配套发送 `thinking.keep=all`。其他模型不硬塞这个参数。Chat 按正式 reasoning 字段回传文本，Messages 保留 thinking 签名，Responses 保留完整 reasoning item，Gemini 保留 thought 文本与签名。旧目录里的 `never/tool_episode` 不再裁剪历史思考，字段名仍沿用目录声明。正文中的 `<think>` 不会伪装成接口思考字段；上下文压缩后已移出的原消息不再发送。

Responses 旧存档若只剩文字、缺少服务端原生 reasoning item，无法还原 ID 与加密载荷，会记诊断并跳过这类残缺条目；新响应完整保存后按原条目回传。Responses 的 `encrypted_content` 在单字段 2 MiB 上限内按 wire UTF-8 字节 `bytes/4` 计入上下文预算，超界或异常形状仍会被拦截；Anthropic `redacted_thinking` 与未定价的工具结果媒体仍受不透明输入预算检查约束。
