# 远端 Agent：部署、节点登记与两端存储

[架构首页](README.md) · [开工讨论单](../../todos/分布式D0开工讨论与分支拆分.todo) · [协作与远端验收](../development/cluster-collaboration.md)

状态：已合入主干核心链路（PR #234 / PR #407）。`LubanCore` SDK、`luban-worker`、`luban-runner`、`lubancode control` / `lubancode node`、真实 `NodeAgentTurnExecutor`、助理内嵌 Control HTTP 与 `remote/*` 方法面、默认 `preview` + 双门显式 `full` 结果同步，以及 Web / Studio 多工作区前端均已落地（详账见文末 §11 与 [SDK 状态](../development/sdk-stage-status.md)）。原生 mTLS/TLS 服务端、自动跨机迁移、中央 DB Session Store 与池化仍属后续阶段；GPU 占用/显存分配明确不纳入本系统。

## 1. 已确认的边界

- 控制端能在本地电脑或服务器运行；执行端也能部署到不同机器。两端都以 Linux（含 Ubuntu）、macOS、Windows 为支持目标，实际支持按对应架构的构建与验收记录声明。
- 本地界面用于下指令、看消息、处理审批。CPU/GPU 只是用户机器与任务背景，系统不负责 GPU 占用、显存监测、设备分配、配额或调度，也不改写用户的设备选择环境。
- 已有项目可直接开多场 Session，共用同一份实际目录。会话身份、聊天、上下文和操作账分别保存；不能强制一场一份目录或自动创建 worktree。
- 用户负责网络连通。执行端配置控制端地址与凭据，主动联系控制端，登记自身、报告健康状态，再接指令开 Worker。
- 控制端和执行端各有存储。完整 Session 留在执行端；工具结果默认只传受限 preview。Node 须先许可全文，每场 Session 还须显式选择 full，两层都满足才准传全文。
- 已启动实验需要跨 Agent 退出或重启继续运行。机器断电后原进程无法保留，恢复实验须另靠实验自身的 checkpoint。
- 多分支先合入集成分支；本地不编译，构建与执行测试交远端 CI。

## 2. 两个部署入口，三类执行职责

建议沿同一发行版本交付两个公开入口：Control 与 Node。可做同一程序的两个子命令；不要求用户另装数据库、容器平台或消息队列。两端可同机，也可分机。首版各用自己的本地状态目录，控制端使用嵌入式事务库。

```mermaid
flowchart TD
    UI[本地浏览器] --> CP[Control：网页、登录、目录、命令与界面消息]
    N[Node：主动连接、登记、健康、进程托管] -->|出站建立连接，双向传递命令与回执| CP
    N --> W[Worker：Agent 与完整 Session]
    N --> R[ExperimentRunner：实验进程与日志]
    W -->|本机受控接口：启动、查询、停止| R
    W --> S[节点本地 Session 与工具结果]
    R --> J[节点本地任务账、日志、产物]
```

Control 管界面与调度入口，不装远端项目环境。Node 是每台执行机上的常驻管理进程，负责开 Worker、检查自身服务状态、收回执、连接控制端。Worker 跑 Agent，首版建议一场 Session 一只 Worker，限制同时运行数量。ExperimentRunner 管需要长久存活的实验，不归 Worker 的进程清理树。

停止 Agent、停止某项实验、停止接单与卸载 Node 必须分开。结束聊天不能顺手杀掉仍在跑的实验。网站开发服务若也需跨 Worker 重启存活，须显式交给相同的长期任务接口；普通短命令继续沿既有工具寿命。

控制端关闭时，网页与远程指令暂不可用。已受理工作按节点上的策略继续；恢复控制端后补消息和状态。控制端不承担训练进程的父进程职责。

### 2.1 项目、会话和 Worker 分开

项目绑定回答“在哪台节点、哪份已有目录干活”；Session 回答“这是哪场对话、用哪份上下文”；Worker 是执行这场会话的进程。三者不能当成同一个 ID，也不能靠 cwd 来区分两场 Session。

```text
节点 A
└─ 项目 P → /srv/my-project（已有目录）
   ├─ Session S1 → Worker W1，cwd=/srv/my-project
   ├─ Session S2 → Worker W2，cwd=/srv/my-project
   └─ Session S3 → 暂停，稍后恢复
```

一个项目有多场会话；各场保存自己的聊天、模型上下文、受理键、审批和实验引用。活跃 Session 可由独立 Worker 承载，Worker 重启换实例号，Session ID 不随之改变。共享项目配置和文件按同一目录读取，不为每场复制数据集、环境或仓库。

多个 Worker 可以使用相同 cwd。进程分开是运行状态与生命周期边界，不是文件系统隔离；A 改过的文件，B 下一次读取就会看见。B 已读进模型上下文的旧内容不会自动刷新。普通创建/恢复不强制新分支或新 worktree；用户以后主动选择隔离工作副本时再建。

锁的范围也须分开：同一 Session 仍只准一个活写者，项目索引/清单的读改写用短事务锁；不能用项目级长锁阻止别的 Session 启动或整个回合执行。共享目录并发改文件可能冲突。当前 edit_file 只有替换片段匹配等检查，没有完整的读版本到写版本校验；write_file 的原子替换也不等于版本 CAS。是否补文件级短锁、版本核验与冲突提示另评审，不能把它说成已有保证，也不宣称 shell、编辑器和外部脚本都受统一文件锁保护。

界面建议“节点 → 已有项目 → 多场 Session”。创建会话只选项目并建立会话账；为每个请求、消息、审批和取消动作带齐 node/project/session 身份，不按目录误路由。停止 S1 不停止 S2，也不关闭同项目下其他实验。

## 3. 配置后主动登记，不扫描网络

配置结构示意，当前 CLI 不承诺已经接受这些键：

```toml
[control]
listen = "127.0.0.1:7443"
state_dir = "./control-state"

[node]
control_url = "https://control.example:7443"
enrollment_token_env = "LUBANCODE_NODE_ENROLL_TOKEN"
state_dir = "./node-state"
name = "experiment-a"
labels = ["gpu", "experiments"]
max_workers = 2
```

Control 与 Node 各读自己的配置段。地址、端口和路径都可改。`control_url` 必须从执行机能够访问；控制端在用户电脑上，也不等于远端节点应连接自己的 `127.0.0.1`。用户自行选择内网、VPN、转发或其他连通办法；程序不扫描网络、不代建隧道。

可达之后，程序仍须负责认证、协议协商、超时与重连。远程入口不能拿现有本地助理的免远程配置假设直接外露。首版建议标准 HTTPS/WSS 与明确的服务端信任配置；独立节点身份取代全节点共用管理员密钥。TLS 可由程序或明确配置的可信入口终止，不能因用户负责组网就接受未认证节点。

登记流程：

1. Control 创建限时、限次加入凭据。Node 从环境变量或凭据文件取值，生成自己的身份材料。
2. Node 发起认证连接。首次登记成功后持久保存 `controllerId`、`nodeId` 与节点凭据；后续启动复用身份，不反复生成新节点。
3. `HELLO` 报协议版本、程序版本、本次 `bootId`、OS/架构、允许的项目绑定/工作区别名、Worker 并发上限与进程执行能力。GPU 标签可由用户填写，仅作说明；不探测占用、显存或可用卡数，不据此准入任务。
4. Control 验证身份后回 `WELCOME`，给本次连接号、协商版本、心跳间隔与补传游标。配置过且获准的节点便出现在界面。
5. 心跳报告节点进程、Worker、实验任务与本系统的健康状态。断线退避重连，重新认证和对账；不借重连新建一遍 Worker。

`nodeId` 来自持久身份，`bootId` 标识 Node 这次启动，连接号每次握手更新，三者不能混用。复制状态目录到另一机器须重新登记；相同身份同时活跃时拒绝冲突，不能“后来者自动顶掉”并继续派活。

首版一台 Node 只接受一处 Control 的管理身份；同一状态目录只准一只 Node 持锁。多个控制端共同管理一台机器属于后续合同，不能靠各配一枚 token 就默认为支持。

## 4. health、在线与能否接活分开

`/healthz` 表示进程主循环活着，`/readyz` 表示自己的存储和必要依赖可用。网页中的节点在线状态来自经过认证的心跳；不要求控制端再探测节点入站端口。

| 状态 | 含义 | 能否接新工作 |
| --- | --- | --- |
| Online/Ready | 已连接，存储与执行接口可用，资源有余量 | 可以，仍受节点本地准入限制 |
| Busy | 活着，本系统 Worker 并发上限已满 | 等待或拒绝，并回明确原因 |
| Degraded | 会话账不可写、磁盘不足或本系统组件出错 | 只开放仍可用的能力 |
| Draining | 管理员要求停止接单 | 不接新活，已有任务按策略收尾 |
| Unreachable | 超过心跳阈值，控制端不知道近况 | 不派新命令；不能据此认定远端实验已死 |

界面分别显示“最后联系时间”和“最后确认的任务状态”。health 只说明本系统服务状况，不证明实验依赖已装好或任务已经完成。CPU/GPU 标签只描述用途，不纳入资源预留、分配或健康准入。

## 5. 首版会话固定在节点，离线不撤销已受理工作

建议采用节点持有会话的首用模式：创建后固定执行节点，不自动迁移，不在另一机器上重试已受理实验。首版运行权由节点持久账、单实例锁、Session 独占锁和 Worker 并发上限共同约束；同项目不同 Session 不互斥。Control 掌握目标与操作状态，心跳只报告可达性。

这与旧路线图“控制端租约到期，节点立即停写”不同。若控制端关机就强制停止，无法满足长实验独立运行的目标。本模式不套用该停止条件，也不声称获得自动故障接管能力；完整集群的租约与迁移合同另行设计。

离线期间按已经接受的范围、预算和节点策略继续。需要新审批时停在审批点；不能把“控制端不在线”当成同意。远程取消或权限变更在送达前不可假报成功，界面显示未送达/待确认。节点本地管理员仍保有停止入口。

项目绑定保存节点与目录关系，多场 Session 可引用同一绑定。会话身份建议先用 `(nodeId, sessionId)` 定位；会话 ID 沿用节点现有 V3，普通恢复仍同 ID 续写。Control 先持久登记创建操作，Node 返回创建回执再绑定 Session。创建成功而回执未达时按原操作对账；缺少可证明映射时待核验，不盲目再建一场。V2 迁移保留既有新 V3 场和来源关系。

命令带固定 `commandId`、目标、操作类型和载荷摘要。Node 先持久接纳，再回 `accepted`；同键同载荷回原回执，异载荷报冲突。已经派发却没有终态的命令进入待核验，不凭“没有 user 行”自动重跑。旧连接不能带着迟到命令绕过新连接的身份与幂等检查。断线重连优先查询旧操作状态。

去重记录至少覆盖命令有效期与允许的重试窗口。清理后拒绝过期重投，不能把忘了旧键视作新命令。Control 整库丢失或恢复旧备份时，先封闭写入口、重新登记并对账；不能以一个新控制端空账让所有实验重开。

## 6. 两端分别存什么

用户已确认默认只传 preview；全文须 Node 许可加本场 Session 显式 full 参数。Node 许可不替别场开启全文，本场参数也不能越过 Node。SDK 窄接口已接这两层选择，Worker 草稿通过可信父 IPC 配置；网络 Node/TOML 尚未接。下面给出默认模式的数据归属；Control 审批展示另行确认。

| 数据 | Control | 执行节点 |
| --- | --- | --- |
| 用户、节点目录、身份与访问权限 | 管理真相；节点凭据只存验证所需材料 | 本节点身份、获准策略与管理端绑定 |
| 待发送命令、幂等键、受理/完成回执 | 持久保存命令与投递状态 | 持久接纳和实际执行事实；会话操作复用已有受理账 |
| 会话标题、所属节点、状态、最后活动时间 | 保存目录与最近确认状态 | 保存完整会话事实；状态变动从节点报告 |
| 用户输入、面向用户的 Agent 回答 | 保存已同步正文、消息 ID 与终态 | 保存原始受理与完整 Session 中对应内容 |
| 工具卡 | 工具名、调用 ID、开始/结束/等待状态、耗时、退出码或稳定错误码，加受限 preview 与截断标记 | 完整调用记录、参数与结果 |
| 工具结果 | 默认仅保存节点生成的受限 preview；Node 许可且本场显式 full 才接收全文 | 按当前捕获与保留规则保存原结果；已经丢弃的内容不会因开 full 自动恢复 |
| 工具参数、完整 diff、stdout/stderr 原件 | 默认不额外复制；若文本构成工具结果，只能进入该结果的 preview 预算 | 按当前捕获与保留规则保存；不是无限日志承诺 |
| system、思考、压缩材料、模型请求原文 | 不同步 | 留在节点的原始记录中 |
| 实验任务 | ID、状态、结构化进度、所属会话与节点 | 实验规格、身份、进程状态、退出结果与持久任务账 |
| 数据集、图片、报告、模型权重、长日志 | 不上传字节；仅必要的不透明引用和白名单元数据 | 文件保留在执行节点，按节点规则清理或备份 |
| token/用量 | 同步单一来源的累计快照或带身份的增量；不重复计数 | 原始 usage 事实，缺报如实标记 |
| 模型密钥、环境凭据、私钥 | 不从执行端收取 | 专用本地凭据边界；不得夹入消息流、错误体或遥测 |

Control 的消息库存的是供人阅读的记录，不足以恢复 Agent 全部上下文。节点丢了且没有备份，不能拿聊天记录声称完整 Session 已恢复。Control 可在节点离线时展示已同步消息，未同步内容要标缺口，任务状态要标最后确认时间。

用户输入已经过 Control，Control 可以保存待投递原文；同一输入回显用操作 ID 合并。Agent 回答若引用工具内容，那段会随可见聊天同步。默认 preview 本来就允许少量结果内容随界面同步；这不等于开启完整工具返回体传输，也不提供“任何结果片段都绝不离开节点”的保证。禁止直接复制整条 user/assistant 原生消息结构，其中仍可能嵌工具参数或结果。

## 7. 另建界面消息流，不能剪原账再验原链

筛选放在执行节点出网前。Node 从已持久化事实生成白名单 `UiRecord`，只允许明确的消息类型和字段；未知类型不发。不能先把完整 AppServer 帧交给 Control，再由网页隐藏工具结果。

白名单还须配统一文本脱敏：节点持有的密钥值、已识别凭据和禁止外发字段，先清除再写 UI outbox。聊天、历史、审批、错误和允许的详情共用此出口。临时 delta 必须跨分片识别，无法安全判定时先缓冲再发送，不能等秘密发完才在定稿中删掉。任意业务正文仍不能承诺自动识别所有敏感内容。

拟议记录：`nodeId, sessionId, uiStreamId, uiSeq, policyVersion, recordType, payload`。节点还维护内部来源游标；它与 `uiSeq` 分开。跳过十条工具事实不会让界面流出现十个缺口。`uiStreamId` 在普通进程重启后延续；显式重建或换筛选策略时开新代，通知控制端，不覆写原序号内容。

先实现正式消息与状态持久化，流式打字可以另走带消息 ID/分片号的临时事件。重连用正式消息与当前快照校正；不能把临时片段和完整定稿加两遍。非文本块、reasoning、tool_args、signature 不当作聊天 delta 转发。

节点先落界面 outbox 再发送，Control 事务写入后才 ACK 连续收到的 `uiSeq`。同流同序号同内容可重投；同序号异内容报冲突。来源扫描进度与 outbox 追加必须可恢复；以确定性的来源身份去重，不能崩溃后再发一套新号码。ACK 只证明这些界面记录已收到，不证明完整 Session、工具结果或工作区已经备份。

outbox 和两端消息库都要有保留上限。磁盘不足时拒绝新工作并报告故障；已确认的记录按明确保留策略清理，不静默丢弃未确认终态。确实缺页时回 `history_gap` 与最早可用位置，不造连续历史。慢网页不能拖住实验进程；日志写盘与界面上报分别限额。

原方案的 `EVENT_BATCH`、`event_projection.line_json` 与“I4：投影为原账前缀”不能直接套到这条流。V3 `lineHash` 覆盖完整行，删除 payload 或跳过工具行以后，就不是同一条哈希链。来源 hash 最多充当定位信息；如需界面记录自身的完整性校验，另定独立摘要合同，不冒称原账验证。

## 8. 默认 preview，Node 许可与 Session 选择

用户已裁决两层开关：Node 配置只给全文许可，每场 Session 还须显式选择 full。缺省只传 preview，Node 放行也不把所有会话变成 full；点击工具卡不改模式。公开 SDK 用 `SessionOptions::result_policy` 冻结本场 mode/version，`ResultProjector` 另收可信宿主的 Node 许可。Worker 草稿用 `worker.initialize.result_policy` 与 `session.open.tool_result_sync` 接线。下面的 TOML 仍只作部署设计示意，当前程序未提供这组网络 Node 配置入口：

```toml
[node]
allow_full_tool_results = false # 仅节点许可；true 也不替任何 Session 开 full
preview_max_bytes = 4096        # 建议起始值，按 UTF-8 字节计；上限另由协议规定

[session]
tool_result_sync = "preview" # 本场默认；显式 full 仍须节点许可
```

`preview`/`full` 表示本场结果同步内容，不改变工具实际执行与节点原始结果留存。Node 许可缺省关闭，Session 缺省 preview；非法值明拒，不猜成 full。Node 未许可而 Session 要求 full 时，开场请求明确拒绝，不悄悄降级。许可由节点管理员掌握；获授权用户可在建场时显式选择 full，模型提示、工具回执或未获授权网页请求不能提升模式。Control 可拒收或收紧，不能越过 Node 许可，也不能替未选择 full 的场索取全文。

### 8.1 Preview 怎样生成与保存

- 节点从本地已保存结果生成预览，先按既有安全出口脱敏，再选择、截断，并复核编码与体积；出网前完成。不得先把完整结果发给 Control 再截断。
- 每次工具结果默认只生成一份稳定 preview；建议预算为 4 KiB UTF-8，最终数值可调。短文本若全部落在预算内，如实标未截断；这仍是预览 DTO，不开放原始结果对象。结构化结果可选关键字段。二进制、图片、模型权重只发类型/大小等元信息，不把任意字节误当文本。
- preview 携 `toolCallId/resultId/policyVersion`、预览文本、是否截断，以及已知时的原结果大小。全文保留在节点。不能拿 preview 当模型完整上下文，也不能据此宣称已经备份完整 Session。
- 运行中可持续报名称、状态、耗时和结构化进度，但不轮换输出窗口、分页或按日志偏移自动续传 preview。不能靠一串不同片段，最终把整份结果搬过去。
- 实时消息、历史查询、重连补传、搜索和导出均引用同一份已生成 preview；ACK 丢失只重发同序号同内容，不重新选号或重新截另一段。错误体、命令完成回执和子任务返回也不能夹带全文绕行。
- 控制端把 preview 与工具卡一起保存，网页展开仍展示这份 preview。Node 未许可或本场未显式选择 full 时，任何完整结果请求均明报拒绝；拟用固定码 `full_result_sync_disabled`，协议冻结前不承诺当前入口接受此请求。点击详情本身不改变权限。

### 8.2 Full 怎样获准

Node 允许 full，且建场参数显式为 `tool_result_sync="full"`，才允许同步这场按策略保留的完整工具返回内容；其他场仍走自己的 preview 默认。每次出网都须核这两层授权，再过脱敏、目标会话校验与资源配额，并记录传输状态和失败回执。大结果走有上限的分块传输；不能塞爆单帧，也不能把超限时退化的 preview 标成全文已到。传输超限、原始捕获已截断、原件已清理分别明报。

这段分块传输属于后续网络合同。当前 SDK 投影与 Worker 私有 IPC 将超限 full 整份拒绝，未提供 full 分页或附件下载。可信 SDK 本地读取默认 1 MiB、最多 8 MiB；Worker 读取另用 8 MiB 总帽，最终投影正文及闭合 IPC 帧仍限 1 MiB。preview 先整段脱敏，再截一次 UTF-8 前缀；已定型记录按原片重投。SDK 查询与恢复边界见 [公开 SDK 说明](../development/lubancore-sdk.md#持久工具结果与宿主投影)。网络 outbox、ACK 与 Control 存储尚未接，不能拿主管本机冻结记录代替这些能力。

full 只改变工具返回内容，不自动上传返回中引用的文件、数据集、截图、模型权重、任意路径或无限 stdout/stderr。产物有独立对象与大小边界，不能顺着结果里的引用递归下载。节点原先因捕获上限丢弃的字节也无法靠此开关找回。

Node 许可、本场选择、生效点与 `policyVersion` 一并持久记录。旧记录不因新场开启 full 就自动补成全文，也不能用同一 UI 序号覆写正文。未发出或重投的 full 记录仍须核有效许可，两层不满足便明拒；已发送或已入库的全文不会自动撤回。本草案不定义运行中切模式、热更新或批量历史补传，后续须另冻结合同。

### 8.3 审批与产物仍各守边界

审批不能只有一枚模糊的“允许”按钮。建议按工具种类准备足够决策的最小材料，单独授权传输，并把答复绑定请求 ID、参数摘要与期限；Control 持久保存决策和摘要，非必要正文不留。若配置禁止提供必要材料，转执行节点本地审批或暂停，不诱导盲批。审批展示范围仍待确认，不能把 tool_result_sync 当作放开全部参数的开关。

产物引用使用对象 ID，不接受浏览器传任意宿主路径。实验脚本、环境变量、上传输入和模型配置也须各列职责；首版优先选已经在执行节点准备好的工作区与环境，不自动把本机凭据同步到所有节点。

## 9. 实验由独立 Runner 托管

Worker 通过本机受控接口调用 `job.start/get/cancel`，模型只拿任务句柄与适量状态。Node 验证会话、项目绑定、操作权限与本系统并发限制，Runner 负责实际启动、监督和收尾。实验有独立 `jobId`、启动操作键和结果，不与某次 Worker PID 绑定。

Runner 的持久目录至少保存启动规格及其摘要、创建意图、进程启动身份、状态、退出结果、日志文件与产物清单。凭据通过引用注入，不把环境密钥原文写进任务规格。日志直接写文件，不能依赖 Worker 存活来接管道。

Node 启动后先处于 Recovering：核验仍活 Runner 与任务，恢复 Session/Worker/实验身份映射和本系统并发计数，对账完成才接新活。身份拿不准的任务保持待核验，不能重复启动；不会因此独占整个项目目录，也不恢复或维护 GPU 占用账。

Runner 自己必须活在 Worker 清理域之外。单靠后台 `&`、POSIX setsid 或 Windows 创建新进程组不够。Node 需能重连同一 Runner，校验启动身份与本机认证，不能只看 PID。状态目录丢失、启动身份冲突或“进程起来了但回执没落稳”时，先对账并标未知，禁止重复启动实验。

| 故障或动作 | 首版拟议行为 |
| --- | --- |
| 关网页、控制链路断开、Control 退出 | 已受理实验继续；重连补状态，控制端标不可达 |
| Worker/Agent 退出或重启 | Runner 与实验继续；新 Worker 通过 jobId 查询，不能重放 job.start |
| Node 管理进程重启 | 独立 Runner 继续；Node 重启后按目录与启动身份重新挂接，需要三平台真进程验证 |
| Runner 自身崩溃 | 不承诺透明继续；有终态证据则收口，无证据则标 Unknown/NeedsReview，核验进程与输出后裁决 |
| 明确停止某项实验 | Runner 先记录请求，再停对应进程树，拿到退出证据后回已停止；不可达时只回待确认 |
| 机器重启、断电 | 原进程消失；任务标中断/未知。只有支持 checkpoint 的实验才能另开恢复操作 |

Linux/macOS 需要平台进程与会话管理，Windows 需要明确的 Job Object 所有权和服务关闭合同。systemd、launchd、Windows Service 可作为可选托管方式，但不能成为程序在某平台启动的唯一前提。前台模式仍须说明关闭哪个进程会影响哪些任务。

要支持 Node 服务重启后实验继续，Runner 还须在 Node 服务的终止范围之外；两份 exe 不等于两处独立托管。Windows 子进程默认可能继承父 Job，关闭带 KILL_ON_JOB_CLOSE 的最后句柄会终止成员；systemd 默认停整个 unit 的控制组。分别依据 [Microsoft Job Objects](https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects) 与 [systemd.kill 官方合同](https://raw.githubusercontent.com/systemd/systemd/main/man/systemd.kill.xml) 设计并做故障验收。

macOS 的用户 LaunchAgent 随登录用户存活，跨注销运行要另有守护进程方案，见 [Apple launchd 文档](https://developer.apple.com/library/archive/documentation/MacOSX/Conceptual/BPSystemStartup/Chapters/CreatingLaunchdJobs.html)。直接前台运行、开机启动、跨注销、跨 Node 重启是不同能力，分别探测和声明；缺某项就明报，不靠后台化选项伪装支持。


GPU 管理明确不属于本工程：不抢卡、不分卡、不维护显存配额或占用锁，也不替任务注入 CUDA_VISIBLE_DEVICES。实验使用哪张卡、怎样共享、是否交给外部调度器，由用户环境与脚本决定。Runner 只忠实启动获准任务、观察进程并记录状态。

## 10. 当前代码能复用什么

核查基线：以下条目记录 2026-10-02 设计调研期（集成分支 `457e9cf5`，继承 `main` `893e2b1a`）的初始代码盘点，**不代表当前主干状态**；PR #234 与 PR #407 合入后的已落地能力（含 `BuildSessionCwdToolRegistry` 会话级工具隔离、真实 `NodeAgentTurnExecutor`、内嵌 Control HTTP 与 `remote/*`、Studio 前端）见下方 §11 末段。

- `SessionService::SubmitInput` 已有持久受理、同键去重与异载荷冲突；继续复用，不另造“看 user 行判断是否执行”。
- AppServer 的 WS `Detached` 已有断线继续回合的分支；`Shutdown` 与 stdio EOF 仍会收口。Node 的网络重连不能析构 Worker 或关闭它的 stdin。
- assistant 即时聊天装配仍为零工具；AppServer 部署档已有 MCP/插件/Skill 装配，但不是完整 CLI 工具面。读文件、写文件、运行命令须补受控 headless 装配与审批。
- 现有本地 `/healthz` 不是远端注册服务；LocalWebServer 仍有回环/同源限制。可复用出站 WS/TLS 基础，不可只改 host 就宣称支持本部署模式。
- 现有 AppServer 事件和历史 DTO 会携工具 input、diff、result；必须在节点新增白名单投影，不能透明转发。
- 现有 BackgroundTaskRegistry 主要在内存记账。Windows 后台进程受宿主 Job 关闭清理；POSIX 正常退出也有后台 PID 清理。现成 run_in_background 不能充当跨 Agent 重启的实验托管。
- ToolJobCoordinator 有持久任务状态，但执行仍在宿主内；不能把这份账当作独立 Runner 已存在。可复用状态与未知结果裁决思路，进程所有权须另落。

## 11. 首批分支与验收

LubanCore SDK 是共用运行能力的主线，详见[LubanCore 解耦与交付单](../../todos/LubanCore与CLI分离_核心库独立成宿主底座设计.todo)。先抽中立装配和宿主 API，让 CLI、AppServer 与远端 Worker 共同消费。进程协议解决网络边界，不能替代可嵌入 SDK；网络连接、preview/full 投影与 CI 可独立并行，但不再各写一套工具装配。

先把本提案中的数据、寿命与协议合同收敛，再从集成分支开实现 PR。下面列远端各批，SDK-1/2/3 另在 Core 单验收。

| 批次 | 交付 | 远端验收 |
| --- | --- | --- |
| Remote-0 | 协议/配置/数据白名单样本、平台能力合同与 CI 接线 | 正反例、零测试失败门、三平台构建入口 |
| Remote-1 | Control 本地运行、Node 主动登记、健康与幂等命令 | 两端换 OS、重连同身份、重复连接拒绝、Control 重启不重开 Worker |
| Remote-2 | Worker 通过共用 SDK/中立装配运行节点固定会话；不复制 CLI 工具栈 | 真读/写/命令/审批，v3 原地恢复，同项目同目录多 Session、各自操作账与停止范围 |
| Remote-3 | 独立 Runner、持久任务账与重附着 | 杀 Worker、重启 Node 后不重复启动任务、会话和进程映射不串、PID 复用、丢回执不重开、取消有退出证据 |
| Remote-4 | 白名单界面流、双端存储、前端选机与消息 | preview 默认仅一份且有界；Node 许可加每场显式 full，越界明拒；历史/导出/回执无旁路，ACK 丢失重投，缺页明报 |

Remote-3 与界面流可在公共合同明确后分支并行。SDK 本地嵌入与共用装配同步推进，正式 Node Bridge 仍守 Core B/C 门。自动迁移、中央 Session Store、池化与强沙箱另排；不能以进程协议接通销掉 SDK 或完整集群验收。

首用验收覆盖已有项目的多 Session，以及由用户准备的普通任务和长实验。常规 CI 用短进程与故障注入验证托管、目录绑定和消息归属，不依赖 GPU 硬件或假设备分配。用户选择 GPU 实验时，仅验证命令与输出确实来自所选节点，不把实验成败冒称本系统的 GPU 调度能力。

工具结果模式已确认：默认 preview；Node 只给全文许可，每场 Session 须另传显式 full，越过节点许可便明拒。截至 PR #234 Wave 4 收口，Control 持久状态协调器（`src/remote/control_coordinator.{hpp,cpp}`）、HTTP/SSE 传输与 HMAC/Bearer 鉴权路由/客户端（`src/remote/http_wire.{hpp,cpp}`，已支持 `/api/v1/remote/hello` 登记令牌到内存 HMAC 秘钥的零配置绑定）、Node 持久 Outbox/会话运行时（`src/remote/node_runtime.{hpp,cpp}`）、真实 Agent 执行器（`src/app/node_turn_executor.{hpp,cpp}`，已接入 `lubancode node serve` 替代 `echo:` 占位，带会话级 `SessionCwdTool` 隔离、V3 轨迹跨重启恢复与仅轮询 `approval.decision` 的远程审批等待）、独立 Runner 会话桥（`src/remote/experiment_bridge.{hpp,cpp}`）、按工具类最小材料远程审批、`lubancode control` / `lubancode node` CLI 子命令（`src/app/remote_command.{hpp,cpp}`）、带内嵌 Control HTTP 监听（`LUBANCODE_ASSISTANT_CONTROL_LISTEN`）与 7 项 `remote/*` 对话/流/审批 RPC 及按需 `result/read_full` 的 `AssistantRemoteFacade`（`src/app/assistant_remote_facade.{hpp,cpp}`），以及支持远端节点切换、流去重/`historyGap`、显式 `Full` 开关与远程审批卡的 `web/assistant/` 均已接线，并通过单元/集成测试（`unit.app.node_turn_executor`、`unit.app.remote_cli_and_assistant_facade`、`integration.remote.remote_two_node_e2e`、`integration.remote.remote_live_agent_e2e`）与 Web 全链路 E2E（`e2e.assistant.web` Scene 11/12，156/0）验证。GPU 占用和分配仍明确不纳入本系统；D2 mTLS/TLS 服务端、自动跨机迁移、中央 DB Session Store 与池化属后续阶段范围；跨平台（macOS/Windows）与 ASan/TSan 全矩阵由 GitHub Actions CI 验收。网络如何打通由部署者决定，不再把公网地址、SSH 或 VPN 选型列作开发前置。
