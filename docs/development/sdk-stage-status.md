# SDK 阶段进度与验收边界

2026-12-19 补齐更新（PR #234 Wave 4：同步 `main` #405 边界、真实 Node Agent 执行器、内嵌 Control HTTP 与 Web 远端对话闭环）：
- **同步 `origin/main`（`ee730406`，PR #405）**：合并主线新增的 `src/gateway/context_signal.cpp` 与 `src/gateway/idea_inbox.cpp`，同步更新 `scripts/ci/check_sdk_only_boundary.py` 的 `CHANNEL_HOST_SOURCES`，修复 `linux-manylinux` 上 `check_sdk_build_closure.py` 的渠道宿主清单漂移（本地实跑 `{"status": "passed", "violations": []}`）。
- **远端 Node 真实 Agent 执行器**：新增 `src/app/node_turn_executor.{hpp,cpp}`（`NodeAgentTurnExecutor`），通过每会话 `SessionCwdTool` 改写相对路径与 `cwd`（不调用全局 `chdir`），以 `<state_dir>/workspaces` 下 V3 轨迹与 `<state_dir>/node_sessions.json` 原子映射支持多轮历史与跨重启恢复，接线进 `lubancode node serve`（支持 `--project <id>=<abs_path>`、`--allow-unattended-tools`、`--approval-timeout-ms`）替代原 `echo:` 占位实现；在 `src/remote/node_runtime.{hpp,cpp}` 补充 `NodeRuntime::GetApprovalDecision` 并在 `lubancode node serve` 审批回调内仅轮询处理 `approval.decision` 避免重入 `turn.submit`。
- **Assistant 内嵌 Control HTTP、零配置登记凭据 HMAC 绑定与 7 项远端对话 RPC**：在 `src/app/assistant_remote_facade.{hpp,cpp}` 与 `src/app/assistant_host.cpp` 新增 `LUBANCODE_ASSISTANT_CONTROL_LISTEN` / `LUBANCODE_ASSISTANT_CONTROL_SECRET`、内嵌 Control HTTP 监听器（`StartControlHttpServer`/`StopControlHttpServer`）及内存级 `/api/v1/remote/hello` bearer 令牌到 HMAC 秘钥绑定（`lubancode control serve` 同步支持，仅存内存不落盘不回显；`shared_node_secret` 仅回退至已登记节点），新增 `remote/session/open|list`、`remote/turn/start|interrupt`、`remote/stream/read`、`remote/approval/list|respond` 7 项 RPC 并补齐 `result/read_full` 的 `requestIfMissing` + `waitMs` 按需拉取。
- **Assistant Web UI 远端对话路由与全链路验证**：升级 `web/assistant/{assistant_core.js,assistant_app.js,assistant.css,run_e2e.js}` 支持节点切换（默认 `local`）、远端 `turn/start` / `turn/interrupt` 路由、实时流去重与 `historyGap` 锁存、显式 `Full 全文` 开关（受节点许可门控）与最小材料远程审批卡；新增 `unit.app.node_turn_executor`、`integration.remote.remote_live_agent_e2e`（零配置 HTTP `/hello` -> HMAC -> 真实 `write_file`/`read_file`/`run_command` -> 远端审批 -> 脱敏分块全文回读）及 `e2e.assistant.web` Scene 12（`156/0` 通过）。
- **本地 Linux（GCC 13.3 C++23 + Ninja）Wave 4 实跑结果**：`check_sdk_build_closure.py` 通过（0 违规）；定向 CTest 28/28 通过（`unit.gateway.context_signal_and_ideas`、`unit.remote.*`、`integration.remote.*`、`unit.sdk.*`、`unit.platform.sandbox*`、`unit.app.(node_turn_executor|remote_cli_and_assistant_facade|usage_summary_overflow|harness_spec|app_commands)`、`worker.process.lifecycle`、`runner.process.lifecycle`、`e2e.app_server.node_client`、`e2e.assistant.web`；其中 `integration.remote.remote_live_agent_e2e` 修复测试夹具分隔与非敏感命令后复跑 1/1 通过）；`check_src_ansi.sh --selftest`、`check_release.sh`、`check_docs.sh`（222 页文档、7 页面试、1162 条本地链接）、`generate_provider_catalog.py --check`、`ctest_format_registry.py --check`、Python CI 自测 702/702、`node --check web/assistant/*.js && run_e2e.js --unit-only`（27/0）与 `git diff --check` 全部通过。跨平台（macOS/Windows）与 ASan/TSan 全矩阵由 GitHub Actions CI 验收。

2026-12-19 收口更新（PR #234 集成波次 Wave 3 全功能落地与本地 Linux 原生验证）：已完成剩余架构能力补齐、基线编译与跨线程唤醒修复及本地原生测试闭环：
- **基线编译与跨线程唤醒修复**：修复 Wave 0–2 合入遗留编译问题（`src/remote/result_chunker.cpp` 初始化列表推导、`src/app/tool_runtime.cpp` 缺失工具头与重复循环、`src/app/interactive_session.cpp` 与 `interactive_session_assembly.cpp` 的 `MainAgent()` 迁移、`tests/support/memory_extraction_core_checks.hpp` 第 10 参数、`tests/unit/app/test_harness_spec.cpp` `ToolAssemblyPlan` 构造、`tests/unit/remote/test_node_config.cpp` 重载消歧、`tests/unit/sdk/test_storage_spi.cpp` `Result`/`Error` 作用域）；修复 `ExtensionRegistry::Load` 中 `move` 与键读取求值顺序问题、`QueryRunnerInfo` 非负有符号 JSON 整数兼容、`RedactFullText` 边界精确脱敏、`test_managed_recovery.cpp` 目录名对齐 `session_id`、`tenant_runtime.cpp` POSIX `symlink_status` 的 `ENOENT` 处理及 `test_app_commands.cpp` 临时目录单调命名与清理；在 `src/app_server/ws_sockets.{hpp,cpp}` 将 `handle_` 改为原子句柄并在 `Socket::Close()` 先执行 `::shutdown(..., SHUT_RDWR)`（Windows `SD_BOTH`），解决 Linux 下 `?takeover=1` 跨线程阻塞超时。
- **远端 Control/Node 运行时与两机闭环（Remote-1/2/4）**：新增 `src/remote/control_coordinator.{hpp,cpp}`、`src/remote/http_wire.{hpp,cpp}`、`src/remote/node_runtime.{hpp,cpp}` 及单测/两机集成测试 `tests/unit/remote/test_control_coordinator.cpp`、`tests/unit/remote/test_node_runtime.cpp`、`tests/integration/remote/test_remote_two_node_e2e.cpp`。
- **独立实验 Runner 会话桥与沙箱执行器（Remote-3）**：新增 `src/remote/experiment_bridge.{hpp,cpp}`（`ExperimentJobBridge` 持久账本、幂等 `job.start/get/cancel`、跨重启对账、不注入 GPU/CUDA 变量）与 `src/platform/sandbox_executor.{hpp,cpp}`（`SandboxExecutionProvider` fail-closed `isolation_unavailable` 与 `EnvMode::Replace`）及单测 `tests/unit/remote/test_experiment_bridge.cpp`、`tests/unit/platform/test_sandbox_executor.cpp`。
- **LubanCore SDK 多租户与可插拔存储运行时**：新增纯 C++23 公开头 [tenant_runtime.hpp](../../include/lubancore/tenant_runtime.hpp) 与实现 `src/sdk/tenant_runtime.{hpp,cpp}`（`TenantScopedRuntime`，贯穿 `ExecutionContext` 默认拒绝鉴权、四层冻结配置快照 `Global -> Tenant -> Project -> Session`、租户隔离哈希目录与可插拔 `JournalStore`/`BlobStore` SPI）及单测 `tests/unit/sdk/test_tenant_isolation_and_spi.cpp`。
- **CLI 子命令、Assistant 宿主门面与前端面板闭环**：新增 `src/app/remote_command.{hpp,cpp}`（`lubancode control serve|token-create|nodes|status` 与 `lubancode node serve|status`）与 `src/app/assistant_remote_facade.{hpp,cpp}`（11 项远端/实验/全文结果/审批 RPC 与事件接入 `assistant_host.cpp`），升级 `web/assistant/` 远端控制面交互并新增 E2E Scene 11（`web/assistant/run_e2e.js` 单元测试 21/21、`e2e.assistant.web` 全链路 11 幕全过）。
- **本地 Linux（GCC 13.3 C++23 + Ninja）实跑结果**：SDK-only 构建边界门通过且 75/75 可运行聚焦测试通过；全目标联合构建与 `check_sdk_build_closure.py` 通过（0 违规）；重定位安装门 `worker`（18 项真实进程场景）、`runner`（11 项真实进程场景）、`sdk`（37/37 消费者测试 + 15 次实际 HTTP 搜索验收）全部通过；全库 CTest 并行实跑 852/853 通过，修复唯一临时目录撞车用例 `unit.app.app_commands` 后连续复跑 2/2 通过（排除 `TIMEOUT=3600` 的穷举分配故障注入探针 `lubancore_allocation_owner`）；Python CI 规则自测 702/702 通过。跨平台（macOS/Windows）与 ASan/TSan 全矩阵由 GitHub Actions CI 执行验收。

2026-12-19 早期记录（PR #234 集成波次 Wave 0–2）：已完成 `origin/main` 同步合入与六路并行补齐：
- **SDK 公开接口与存储/托管/工作流面**（`lubancore_sdk`，纯 C++23 标准库头）：新增 [storage.hpp](../../include/lubancore/storage.hpp)（完整 `JournalStore` / `BlobStore` SPI）、[managed.hpp](../../include/lubancore/managed.hpp)（同 ID 托管会话开场/提交/恢复 API）、[workflow.hpp](../../include/lubancore/workflow.hpp)（公开 workflow 门面）、[dynamic_extensions.hpp](../../include/lubancore/dynamic_extensions.hpp)（动态扩展描述符与生命周期钩子），以及对应实现与单元测试。
- **沙箱适配器**（`lubancode_engine`）：新增 `src/platform/sandbox_adapter.{hpp,cpp}`、`sandbox_boxed.{hpp,cpp}`（Docker 驱动）、`sandbox_nvx.{hpp,cpp}`（Linux/Windows 宿主，macOS 明拒）及单测 `tests/unit/platform/test_sandbox_adapters.cpp`。
- **远端 Control/Node 协议与界面消息流**（`lubancode_runtime`）：新增 `src/remote/node_config.{hpp,cpp}`（严格 TOML/JSON 解析）、`control_protocol.{hpp,cpp}`（主动登记、健康态分离、SSE 与 HMAC/Bearer 鉴权）、`outbox.{hpp,cpp}`（幂等 `command_id` 与断线恢复对账）、`ui_stream.{hpp,cpp}`（独立 `uiStreamId`/`uiSeq` 游标账）、`result_chunker.{hpp,cpp}`（双层许可与全文脱敏分块传输）、`approval_policy.{hpp,cpp}`（按工具类最小决策材料与本地回退）及对应单测。
- **ChatGPT 风格本地 Web 应用**：升级 `web/assistant/`（保持原 4 份 manifest 资产不变，零外部 CDN），新增侧边栏搜索、暗/亮主题、流式安全 Markdown/代码复制、思考折叠、工具卡预览切换、内联审批卡及右侧后台任务/节点健康抽屉；`web/assistant/run_e2e.js --unit-only` 15/15 通过（Wave 3 扩充为 21/21）。
- **用量溢出稳健性与 CLI 对齐**：迁移剩余 `api::TotalInputTokens` 活跃调用点与未检查 token 累计到 `int64_t` 溢出安全实现（显式未知/fail-closed），新增 `src/app/usage_summary.hpp` 与 `tests/unit/app/test_usage_summary_overflow.cpp`。

自动 Memory 学习 owner 现按 [自动 Memory 学习 owner 合同](sdk-memory-learning-owner.md) 完成 Slice 1–4 代码落地（分别位于 `codex/sdk-memory-learning-slice1` PR #365、`codex/sdk-memory-learning-slice2` PR #366、`codex/sdk-memory-learning-slice3` PR #367 及当前 Slice 4 堆叠分支 `codex/sdk-memory-learning-slice4`，待远端 CI 与 ASan 全矩阵验证后并入 `#234`）：
- Slice 1（#365）：公开头拆分 [usage.hpp](../../include/lubancore/usage.hpp)，`SessionOptions` 接入 `memory_learning`、`memory_learning_backend` 与 `memory_learning_connection`，`Session` 增加 `DescribeMemoryLearning()` 与 `GetMemoryLearning(operation_id)`；`SessionMemoryLearning` 在主 `RecordTurnFinal` 持久化之后按单飞后台线程运行 `Review` 提取，旁路 V3 轨迹单独记录 `ModelRequestPrepared` 与 `ModelUsageObserved`（不混入主 `Operation::usage`），并在 `Session::Close` 前协作汇合线程与释放后端。
- Slice 2（#366）：接入候选治理控制面（候选查询、编辑、拒绝、接受与相关生命周期事件）。
- Slice 3（#367）：接入 `Auto` 档持久回写链路（`LearningWriteQueue`、`ProjectCommitter`、revocation/indeterminate 防护与崩溃恢复）。
- Slice 4（本分支）：抽出 UI 无关、宿主中立的共享策略核心 [memory_learning_owner.hpp](../../src/agent/memory_learning_owner.hpp) / [memory_learning_owner.cpp](../../src/agent/memory_learning_owner.cpp)（`EvaluateTurnLearningDispatch`、`ExtractTurnSliceFacts`、`ClassifyLearnedCandidate`、`BuildAutoWriteSaveRequest`、`SettleLearnedCandidates`），同时迁移 CLI（[memory_commands.cpp](../../src/app/commands/memory_commands.cpp) 的 `ExtractTurnMemory` / `SettleTurnMemory`）与 SDK（[memory_learning.cpp](../../src/sdk/memory_learning.cpp)）共用同一门控、分类、请求构造与结算协调路，100% 保留 CLI 终端文案、`ModelUsageLedger` 分角色记账、`MemoryTurnLedger` 漏斗/悬账与 `ProjectMemory` 写路；并新增单元一致性测试 [test_memory_learning_owner.cpp](../../tests/unit/memory/test_memory_learning_owner.cpp)。本地只执行了 Python CI 规则自测；完整 C++/ASan/SDK focused matrix 尚待远端 CI 实跑验收。

2026-10-09 补记（#334 工具派发门）：功能分支已合入后续批，本片补[工具实际派发门](sdk-tool-dispatch-gate.md)，
Sandbox 补入 [Boxed/NVX 参考核查](../architecture/sandbox-platform-design.md#12-boxed-与-nvx-参考核查)，只记参考边界，未交付后端。

`95a927ee` 本轮 Linux 主腿已失败：SDK focused 实跑 74 项，72 过、
子 Agent 接纳链判错优先级与真实分配探针未过。原 job 日志 SHA-256
`7111d402bf7a147d0f43d65d58f2fec0fec8f2964e01588e9853d83b7d3c37b7`。
macOS TSan 止于编译：Responses 夹具少 include，未执行 TSan 选择器；
原日志 SHA-256 `04dfd47ec4f9f2ee35b36df31cee7089e45983af4d4a21959ed4eff80ab790b1`。
ASan 与其余腿仍待本轮收尾。下一候选补 include，先核实际子账接纳链再
核用量，保住旧错误码；分配探针增路由与序号诊断，全部故障点仍须通过，
不能把 bad_alloc 终止进程当通过。

整轮统计候选改用显式未知：五项累计与完整输入逐次核数界，逐步原数不改。
CLI 统计行、推理拆账和 PostTurn 观察都接这份未知；hook 用 null 与同名
overflow 标记，明确零与正常整数照旧。两条原生 CASE 核五项累计、上下界
中间溢出、后续负数不抹缺口，以及实际 HookDispatcher 的三条 PostTurn
命令/stdin 路径。尚未执行，完整 SDK/CLI 验收仍未收齐。

下一候选继续补 CLI 角色账：完整输入、输出与耗时逐次核加法，调用数
也核边界。溢出保住可表示前缀并带未知标记，面板不能把前缀当完整数；
后续报告不抹未知，清场才重置。新原生 CASE 核累计溢出、上下界中间
溢出、角色隔离、清场与明确零，原 CASE 名保留。ASan 两份选择器与
必需注册表增列真实 `unit.memory.model_router`，旧名单不减。尚未执行。
整本操作账缺失或清空却仍留 SDK 结果，也要在旧 system 转移前拒绝；
原损坏操作账 CASE 增核主账原字节不动，不只核模型调用数为零。

公开 head `95a927ee` 已推草稿 #349；CI `38082869181` 仍在跑，
Docs `38082869215` 已过。三平台 SDK-only 在仓库 Python roster 检查
止步：新增真实分配故障测试已列入 REQUIRED，夹具仍断言旧数 73。
下一候选补为 ON 74、OFF 72，并在两份名单明确核该项；旧 Lua 差集
与安装消费 37/34 不减。三份失败日志原字节已存档，没在本地跑门禁。

下一候选还把主路用量拒绝移到锁内 opening 最前，先于任何方案发布或
旧 system 转移。操作材料与结果材料按恢复预算读，核实际主账请求；
不开子 Agent 也要走。新原生 CASE 逐改八项身份和子路标记，核拒绝后
主账、操作账、伪造结果原字节不动，模型不重跑；恢复原件再验正常开场。
这片尚未发布，未跑远端。公开 owner/Close/恢复全套故障矩阵仍欠验收。

旧 head `58587e50` 的远程轮 `38078744038` 已结束失败。ASan 实跑 188 项，
182 过、6 未过；原日志、8 包材料共 996 份已存档，receipt SHA-256 为
`15587c4221fbbb7a89226c72720806a169df46515019130a26d80de5ec2f916a`。
macOS TSan 实跑 15 项通过，Docs 也通过，不能抵掉 ASan 与消费材料门失败。

候选补两处实现：取消结果只取实际主路文本，不把历史里的宿主 ESC 注记
当模型回答；子 Agent 方案在 prepare 与锁内 opening 两次核已存用量，
先拒错源，再转移旧 system。原 Close 空文本与拒绝恢复不改主账断言保留。
旧事件夹具同时验证事实通道与原正文序列；Gemini 坏帧须关场，迟到好帧
不能复活，新请求照常解析，索引前先核长度。校准夹具明确报告缓存零，
保住实际比率；缺缓存来源仍不准精确学习。损坏主账须记 Indeterminate，
保住数字、关闭记录完整位，结果查询仍报错。旧 CASE 名未删；候选未执行。

当前轮 `38078744038` 的六套安装消费任务均实跑 37 案通过，随后旧 Journal
结果材料门拒绝新增 usage 键。候选已补逐请求源账校验，尚未发布。macOS
TSan job `114291147366` 已结束，GitHub 标成功；Linux ASan job
`114291147364` 仍在编译。整轮尚未结束，后续被材料门挡住的 CLI/SDK
双配置检查不能记通过。以下早期记录只留排错来路，不代表当前实时状态。

候选再补七条逐点分配扫查：四家 parser、Responses 非流式、主路 typed
owner、子路 typed owner。各走实际生产实现，先计成功路径分配次数，再逐点
注入 bad_alloc，核等量故障与一次数字交付。parser 不交正文、成功终帧或
伪精确材料；owner 先保五项总账，再将记录标不完整、关掉精确学习。私有
进程十四条原探针全部保留；七条扫查尚未执行，不能代替完整 Session
关闭、恢复与安装消费验收。

`efed0594` 已提交前台进度用量修补：输入合计与逐字段累计检查 int64，
溢出显示未知，后续合法样本不能把未知总账洗回数字。请求序号与宽窗口
转型也检查边界；三个新 native 案接 CLI 与 ASan，原显示案保留。尚未
发布或执行。其他旧合计调用仍须逐处迁完。

候选把 PostStep 旧完整输入合计也改为检查加法，溢出写 null，另记溢出位；
五项原数单列，推理不重复计入输出。新增一案通过真实 HookDispatcher
起原生 command observer，逐一核正常、明确零与中间加法溢出三份 stdin。
案已接 CLI/ASan 来源，尚未执行；其他旧合计调用仍未全迁完。

候选再把字面数字提前：先借帧读入固定槽，选最后一份字段与实际 usage
范围，沿同一套 provider 规则归一化，再复制响应号、原数摘要和 JSON DOM。
四家真实 parser 与 Responses 非流式已接；Anthropic 新 message 清数，
增量缺项/坏项留前数，两种 usage 范围分别存槽，拒绝旁路材料混入。
新增八路源案核重键、错容器、零与范围；独立进程夹具扩为四路归一化材料、
五路字面材料、五路实际 parser 分配失败。原 bad_alloc 与一次数字交付均
须保住，不能假造 ID、来源材料或成功终帧。尚未发布或执行。

`58587e50` Linux/macOS 37 项安装消费案实跑通过；随后的 Journal 材料门
仍限旧五键，遇新增 usage 报错。候选保留旧结果检查，并逐请求核新增材料
与真实 prepared/sent/observed 账，核源身份、step/model/epoch、五项汇总与
覆盖；补身份伪换、丢 sent、重复请求、伪合计与布尔计数反例。纯门反例
不能代替 native 验收。此轮尚有 Windows、ASan/TSan 在跑，整项仍未交付。

候选补独立分配故障子进程：数字 owner 正常返回后，真实 operator new
拒绝下一次生产材料分配；核四家五项数字、一次交付、一次 bad_alloc，
无归一化返回。分配器只替换子进程，主测试、SDK 与 CLI 保留原分配器。
同份源接 CLI、SDK Lua ON/OFF 与 ASan，旧案和旧门不减。尚未发布或执行；
这四路不代替字面扫描、JSON DOM、完整 Connection 关场与恢复故障验收。

`58587e50` 已发布至 #349，远程新轮 `38078744038` 构建中。旧轮
`38074969129` 已终止失败，ASan/TSan 均报此前已修的 writer 夹具签名。
旧轮八份 artifacts 与日志共 979 份原件已存档，不能记成新轮验收。

候选把四家归一化规则改为共用投影：固定槽先算数字，原 Builder 再复制
材料；Chat、Responses、Gemini 与真实 Responses 非流式、残帧恢复路径
先交请求 owner，再建 raw/异常/字段材料。被拒原材料不能把已算数字抹零。
新增八路源夹具，核四家完整材料与超限原数摘要；未执行或发布。字面扫描、
JSON DOM、残帧 NumericObject 分配仍在这层前，完整分配故障验收仍欠。

远程 TSan 本轮在 V3 writer 用量夹具编译失败：十一处 AppendEvent 未传
Durability，一处故障注入返回 bool 而接口要求 optional<string>。候选现已
按真实接口补 PowerLoss 与注入错误文本，原断言及两条 CASE 均保留。
尚未远端重跑；ASan 仍在运行，整轮不得记绿。

真实 Connection 失败夹具候选扩至四家各八路：新增响应号交付前的标准、
分配、未知回调异常，沿真实 HTTP/SSE 和采样口核五项数字、无成功终帧，
原响应号与材料保持未知、原异常保留、边界 recorder 只退一次、线程关净。
CLI/SDK 共用源，原五路与 CASE 名、成功标记均保留。三十二条物理请求
源夹具尚未远端实跑，不能拿 parser 内夹具代替这项传输验收。

数字退栈守卫候选再补响应号回调故障：仅用量回调失败才禁重投。响应号
回调抛标准、分配或未知异常，尚未交数字的请求仍尽力交一次数字，原错
保持原型、原文；不重复响应号或正文。四家 parser 与实际非流式回退源
夹具增至四十五条路径，原 CASE 名保留。此片尚未发布或远端实跑。

`eabe8ad1` Windows SDK-only 与普通安装消费者也已核三笔子场，五项均为
`3,3,9,15,21`；随后同报 capture gap 丢报告。三平台的用量漏记已有局部
实跑证据，整项仍失败。ASan/TSan 此刻仍编译，不能记测试通过。

#349 曾误指 `main`，卷入 810 份历史改动；现已改回 #348 实际合入的
`feature/distributed-support-roadmap`，发布源差异收回 91 份，head 未变，
旧轮 `38074969129` 未中断。总集成 PR #234 仍使用路线图分支。实时分支
核对为本地 47、远端 5；已合本地分支除路线图外均占用工作目录，本轮不删。

`eabe8ad1` Linux 安装消费者已核子场三笔，五项 `3,3,9,15,21`；随后真实
父场材料捕获故障案丢报告。新候选增加独立终帧账借用：核子场身份、父场
spawn/source 和真实 closed 终帧后，借同一次有界读核用量；父场材料、选择、
采用及消费仍沿完整链判断。原完整采用借用口与不完整判词保留。原八案
历史源夹具补观察后尚无 raw 的真实账前缀、五处缺口和伪换父场零借用。
消费者原断言不减，只补失败材料诊断。这片未发布、未远端验收。

四家 parser 与 Responses 非流式候选也把数字留槽挪到响应号复制前；正常
输出次序仍先号后数，ID-only、冲突和错误关场沿原规则。新增十条真实路径
核错型和超长响应号拒收仍留五项、不造号、不交成功终帧。尚未原生实跑。

`eabe8ad1` 已推 #349，新源远端 CI 为 `38074969129`，尚未验收。上一轮
`38073011816` 已失败归档，八份产物、979 份文件原件与哈希收齐；三平台
消费者均报子场零笔，ASan/TSan 均报同一 doctest 编译错。新源不得借旧绿灯。

另有未发布候选把 Anthropic 四项累计数提前留槽：同一整数读取件先读原数，
同步交本请求数字 owner，再复制原材料和生成 View。原读口也用这件，保住
词法优先、缺项留值、错型留历史数、明确零覆盖；第五项仍未知。新增源夹具
核错型、uint64 超界、缺项、零和词法原数材料拒收。这片尚未远端实跑，
更早的词法/DOM/身份复制分配故障与其余三家规范化仍欠，未冒称全链收口。

八步总 goal 保持 active。第一步基线已验收；第二步尚未完成，第三至八步
沿原清单推进，不用当前用量补口替整项验收。不跑本地 CI，三平台证据
必须来自同一提交；已合分支核实后清理，在用分支和恢复备份保留。

`d3d2c0e7` 的 TSan 编译另报 doctest 复合断言错误，定位到 assembler
词法见证夹具。候选仅给原判断加括号，原排除值不变。四家 parser 退栈
夹具另显式包含 array、functional。这些修补均待新源远端编译与实跑。

`d3d2c0e7` 的 macOS 安装消费者给出差账原数：父场实有两笔，五项为
`2,2,6,10,14`；子场预期三笔，父报告实有零笔、五项全零。SDK 派工
Hooks 未绑定本轮 `TurnEventAdapter`，子场自身有 owner，父场却未接观察。
候选已绑当前前台事件 owner，由原 ChildTurnScope 在退场前清借用。原三笔
断言不减；新源三平台、采用材料、恢复与关场仍待实跑，未记修复通过。

连接异常数字出口候选现贯穿四家 parser/client：规范快照一旦返回 parser，
便把五项存入固定槽；材料或事件列表随后抛错，请求退栈时尽力交数字。
回调正常接过便清待交位；用量回调自身抛错不重投。次生回调错误不遮原错。
恢复只交数字，响应号与原材料保持未知，不造正文、成功终帧或耐久 ACK。
Responses 非流式回退也借本请求数字 owner，规范快照返回后、材料或事件
展开前便留五项。原自由展开函数保留，生产 HTTP 回退改走持有 owner 的入口。
四十五条实际 parser/非流式展开源夹具核标准、分配、未知异常，已交与未交
分支，以及次生回调故障。尚未执行原生。规范快照生成前的词法、原数、
身份复制或规范化分配故障还须补 owner；此处不冒称全链已齐。

`66647cb2` 远端已报错：Windows 的 `min/max` 宏撞上新增整数检查；Linux
SDK 已完成构建，安装消费三十七场过三十六场，子 Agent 五项汇总断言失败。
本地仅改源码：给九处 limits 调用加括号，补公开子场实际样本数和五项数字诊断。
断言不减、不改预期；子场差账根因还未查清。新修正及关场夹具尚未推送验收。

关场源夹具新增公开 SDK 的迟到回复：真实 `Session::Close()` 升取消旗后，
宿主 Backend 仍卡在门内。Close 不得先回、不准先析构。放开门，回调交五项
数字、原材料与响应号，才退出；终态仍取消，不交迟到正文。Closed 读面及
同 ID 恢复再核单笔用量、单条来源记录和零模型重放。生命周期名册增至二十案，
旧十九案保留；远端门另核 callback、cancellation、retired、recovery 四个实跑标记。
夹具与门均未执行，本处不算关场验收。当前已推 `66647cb2` 的 CI 仍在编译。

材料准入候选补已捕获数字出口：Builder 和 Anthropic 累积视图校验失败时，
保数字，另标材料错误；parser 沿原数字事件写口交事实，再关错误终态。
拒收材料不进入公开观察，不交成功终帧，不给精确覆盖。容量源夹具补 raw、
异常和路径三道帽，核 assembler 留五项及真实响应号，覆盖账仍未知。
尚未执行原生；这处不包揽数字捕获前或事件交付前的分配故障。

任务显示候选补三份真实投影：Outcome、Snapshot、Summary 的完整输入与总量
均逐步检查 int64。面板、完成通知、后台详情与预算文案遇溢出显示 `?`，
不截零、不饱和成假数；原始五项保持原值，reasoning 已包含在输出中，不再加。
补正溢出、负下溢、输出单独溢出、明确零及 reasoning 不重复计数的源夹具。
原生尚未执行；其它旧 `api::TotalInputTokens` 消费口仍须逐处核，不能称全链已齐。

2026-10-11 五项用量候选已提交为 `e7db494f`，开成草稿
[PR #349](https://github.com/relic-yuexi/LubanCode/pull/349)。同源
[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/38070702028)
仍在运行；三套 SDK 腿先停在安装头文件数据夹具。生产检查新增 `usage.hpp`，
夹具模拟目录却少了它，报三十四次断言失败、两次错误。编译、原生验收和
安装消费尚未执行，不能算 SDK 通过。修正只补夹具头文件，并把这枚头加入
删源不能缩小安装合同的原负例。修正尚无新源远端验收。

已合并用量快照远端分支 `codex/sdk-memory-usage-snapshot` 已按旧 SHA
`35468c7f` 的 lease 删除，GitHub ref 查询确认不存在。本地恢复 bundle 保留。

2026-10-11 连接故障候选：SSE 写回调收住 parser 和宿主抛错，断流后等
`Post()` 退出，再交回原异常。取消旗不能遮掉原错；错误响应体也改用差值
检查容量，免得长度相加溢出。四家真实 Connection 共添二十条故障路径：
先收到真实用量，再报流内错、取消，或抛标准、分配、未知异常。CLI 与 SDK
共享夹具，核五项数字、响应号、原材料、失败归因、单次调用及服务线程退出。
这些均是未执行源码，不能算原生通过。

远端 SDK Memory 名册增至十一案，采样名册增至二十案，旧案名字保留。
ASan 登记补四家 parser、流传输、Loop、Agent tool、V3 写账、schema 和
Memory 旁路；单改 wire 源码也须触发三平台 SDK 与 ASan。还欠 parser 交出
事件前遇分配故障的数字归属、完整关场、安装消费与同源远端验收。
本处只留已送达采样 owner 的数字，不承诺所有 wire 分配故障均能保住事实。
八步总 goal 保持进行中。

2026-10-10 当前用量候选：Operation 已接逐请求记录，留五项数字、原始材料、
真实请求与响应身份、模型、step、turn、用途及冻结 cache epoch。结果格式 v2
保存记录与汇总；完整记录恢复后重算两册汇总，不符就拒收。旧 v1 仍可读取，
记录完整度保持未知。兼容事件缺少真实 typed owner，不能把记录标成完整。
每场最多留 1024 条记录。下一条先归拢数字，再停本轮、关闭精确判定；
材料准入或复制失败也照此留汇总，不继续生产无处保存的记录。

这批仍是未提交源码。新增容量、同 ID 恢复和坏材料夹具尚未执行；没有借旧 CI
验收。记录还未逐条核回真实主账，也未承诺每次请求结束即耐久保存。
真实连接故障、关场、完整安装消费及三平台远端验收仍欠。八步总 goal 保持进行中。

子场台账候选现接五项检查累加与逐字段覆盖账。真实模型请求先归拢数字，
再走事件复制和父场回调；父场转发回执只认父 owner 真正接过材料。
Snapshot、Outcome 和轻量列表均留 reasoning 与覆盖账。原两请求案例保留，
另添 reasoning 溢出场，核该项保前缀、其余四项照常累加。尚未执行原生验收；
旧显示口拼完整输入与总量仍须查溢出，不能拿本处修正冒称全链已齐。

主场逐请求记录候选再加来源核验：写最终结果与同 ID 恢复都拿已验主账，
逐条核 request、Session、run、turn、模型、生产方 step、请求用途和 cache epoch，
并核 prepared 输入链。运行 step 与主账 step 分开留值，不假称同一枚号。
V3 原有 `conversation` 用途照留，另加 `requestPurpose` 和 `producerStepId`。
错绑不记已完成；恢复拒收。六种串场夹具已写，尚未跑。子场采用账、响应身份
和原材料同主账逐值核对仍欠；这笔不冒充完整来源验收。

子场来源前置再补 Session/run 两枚身份。Loop 只从真实 boundary writer
借值，旧替身与未绑主账留空，不造身份。子场 Drive 开始前绑定实际 child turn，
不再把空 turn 混入请求记录。结果保存与恢复保这两枚值；主场错 Session/run
拒收。安装消费者补逐请求数、真实子场身份与用途检查，同 ID 恢复仍核零模型
重放。源码尚未跑远端；父场采用记录到子账的逐请求核验还未接齐。

子场请求来源候选现接到实际采用检查。借同一次有界读取，先核子账终态、
父场来源、结果选择与输入采用，再核逐请求 Session/run、request、turn、模型、
生产方 step、用途、cache epoch 和 prepared 输入链。重复请求与无主记录拒收。
父场尚未消费子结果仍保 Incomplete；借读面不升级采用结论。默认关子 Agent
的场拒收 subordinate 记录。八种真实同 ID 恢复串场夹具已写，核拒收、原件
不改与零模型／副作用重放。来源借用原生夹具也已补；均未跑远端验收。
原材料与真实响应身份逐值持久核对、连接故障、关场及整套 CI 仍欠。

响应身份候选修正旧起帧取值：公开报告、主账收口与工具追踪共取 assembler
最后实报 ID，缺号仍留空。正式 assistant 正文另留 `provider_response_id`，
不拿本地 request 号代填。已落正式响应时，恢复再核这枚 ID 与五项用量。
四种起帧／后报／缺号组合、真实 SDK 主账五项原件及错响应恢复夹具已补，
尚未执行。失败与取消若没有正式 assistant，仍只核已有 prepared 来源，
不宣称已有完整响应证据。原始观察独立落账、responseModel 旧映射与整套
连接／关场验收继续欠账，不能凭本处修正升成完整来源交付。

2026-10-11 原始观察候选已接主场与前台子场的 V3 写口。数字先入采样 owner，
再追加独立 `model.usage.observed`，留五项原数、真实响应号、明报位、不完整位
与有界原材料。观察不另收费，不代替 assistant、采用结论或失败持久 ACK。
支持写口报失败就停本轮；旧替身和 V2 明记不支持。传输抛错或数字 owner
抛错时，仍尽力落观察，不让次生错误遮掉原错。此处尚未证明所有分配故障可落账。
恢复逐项核观察与结果记录，不能把改过原材料当旧事实。主场和 Memory 旁路
的响应号已与 responseModel 分开，未观察到模型名记 null。原件读取、坏材料
恢复与旁路来源夹具已补，均未跑远端。schema 故障矩阵、完整连接／关场
和三平台验收仍欠；八步总目标保持进行中。

2026-10-11 Memory 采样旁路候选也接原始观察。五项数字先入 SampleResult，
再借真实 request、旁路 turn 和 step 落观察，随后才拼归因文案、复制材料与正文。
主场与旁路共用有界材料构造；写口、耐久提交和通知各归原桥。观察写失败或
抛错不能走成功出口；已有传输或取消错误先返回。没有回调、身份或用量事实
的纯超时不造观察。旧写口明记不支持，照留原行为。主 Loop 也补旧 Backend
在失败前报非零数字的来源判定，不拿缺报位抹掉数字。
成功旁路、纯超时及写口拒绝／未知异常夹具已写，未执行。这里不承诺完整
采样恢复，也不承诺后续材料分配失败仍能返回 SampleResult；失败 ACK、
schema 矩阵、完整连接与关场、安装消费和三平台远端验收仍欠。

原始观察候选再补跨行来源约束。实际写口、验卷共用检查；普通续卷和拥有
捕获材料的续卷都恢复该状态。观察前须有同请求 prepared、sent；四枚归属
身份相同，每次物理请求只收一条。旧账无观察不补造。追加后内存更新失败
沿原 Journal lease 留真实落盘回执、断开句柄，恢复也不能重复写已落观察。
15 种形状／坏材料、四种重算哈希串场／重复／缺边界、两类实际 writer
提交故障夹具已写，尚未执行。Python 校验器登记新事件并核形状、材料数量
及来源序列；材料操作数与选中数字的完整语义仍由原生 Decode 核。
这轮只交源码候选，不算验收；完整连接、关场与全套远端证据仍欠。

Memory 抽取候选改用公共五项检查累加，逐字段覆盖账相随；沿旧口保最近
一次 reported 标志与时长，不拿它判精确。共享 CLI／SDK 抽取夹具补 reasoning
越界与失败后继续出账，越界项留前缀，其余四项照加。实际 HTTP Connection
夹具从 Anthropic、Responses 扩到 Chat、Gemini；各核数字、真实响应号与
原材料，服务线程收工后核四次 POST。均未执行，完整连接故障、取消与关场
矩阵仍欠，不能拿新增成功场冒称四家全链验收。

输入校准候选改用逐字段精确门。输入、缓存读、缓存写均有有效来源、没有
推断、异常或累加缺口，才取检查相加总数；旧 usage 明报位不能越门。明报零
照收。输出域单独异常不抹输入域事实。汇总按原数补负数异常，宿主漏写标签
也不能把负数标精确。实际 Loop 七种来源与独立输出异常／漏标签负数夹具
已写，尚未执行。安装检查另钉新公开 usage 头；SDK 文档写明未知、容量与
恢复边界。自动 Memory owner、完整连接故障和关场矩阵及三平台验收仍欠。

2026-10-09 续批：第 2 步[显式 web_search](sdk-web-search.md) 已随
[#335](https://github.com/relic-yuexi/LubanCode/pull/335) 合入 `194f587b`，与验收源
`d596e8e0` 同树。远端全量 Windows 791、Linux 789、macOS 792 项均过；
三平台独立 SDK Lua ON/OFF 各 70/68 项均过，九册安装消费各 15 次真实 HTTP
均过；ASan 169 项过，Workflow TSan 本片未触发。74 册产物及原日志已封存。
[SDK 开场线程失败清理](sdk-opening-start-cleanup.md) 已随
[#336](https://github.com/relic-yuexi/LubanCode/pull/336) 合入 `8a19edf4`，与验收源
`49060155` 同树。全量 Windows 791、Linux 789、macOS 792 项均过，三平台
测试名单与 #335 相同；独立 SDK ON/OFF 各 70/68 项、生命周期 12 案及五条
真实失败路径、九套安装消费均过。ASan 170 来源、1881 CASE、77461 断言过，
745 份源码及输入哈希与实际 Git 对象吻合；74 册产物已封存。未跑本地 CI。
[采样参数与终止原因](sdk-model-sampling.md) 已随
[#337](https://github.com/relic-yuexi/LubanCode/pull/337) 合入 `adab6fb3`，与验收源
`108eed10` 同树。全量 Windows 793、Linux 791、macOS 794 项均过；只增两条
采样登记，旧案例未减。独立 SDK ON/OFF 各 71/69 来源、九套安装消费各 37/34
案例均过，实际 DLL 拒绝非法终止原因。三平台真实 Memory 抽取核过三种截断。
ASan 171 来源、1887 CASE、77578 断言过；746 份输入哈希与 Git 对象吻合。
74 册产物及 1925 份索引原件已封存，未跑本地 CI。
[旁路采样看门狗关场](sdk-sampling-lifetime.md) 已随
[#338](https://github.com/relic-yuexi/LubanCode/pull/338) 合入 `068db5d3`，与验收源
`639a9dc2` 同树。全量 Windows 795、Linux 793、macOS 796 项均过，旧名单未减。
三平台 SDK ON/OFF 各 72/70 来源、九套安装消费各 37/34 项及各 15 次真实 HTTP
均过；SDK DLL 内六条故障路径与 CLI 采样 25 案均过。ASan 172 来源、1899 CASE、
78519 断言过；747 份测试源码、附件及配置输入与 Git 原件吻合。77 册产物、1941 份索引原件
逐大小和 SHA256 封存。TSan 本片跳过，不计通过。未跑本地 CI。
[Memory 抽取共享底座](sdk-memory-extraction-core.md) 已随
[#339](https://github.com/relic-yuexi/LubanCode/pull/339) 合入 `52b71aa8`，与验收源
`5c463e9b` 同树。Windows/Linux/macOS 全 CLI 各 798/796/799 项均过，旧名单未减。
三平台 SDK ON/OFF 各 73/71 项、九套安装消费各 37/34 项及各 15 次真实 HTTP
均过；实际 SDK DLL 与 CLI 内核两路各七案及标记齐。ASan 174 来源、1913 CASE、
79290 断言过；749 份测试源码、私有附件及四份配置输入与 Git 原件吻合，清单
不覆盖全部生产源码。77 册产物、1940 份原件与封存副本逐大小和 SHA256 核过。
TSan 本片跳过，不计通过。未跑本地 CI。同步共享底座已交，自动 Memory owner、
候选管理、写回与完整持久身份及来源仍欠账。
[Memory 抽取线程启动失败](sdk-memory-worker-start-cleanup.md) 已随
[#340](https://github.com/relic-yuexi/LubanCode/pull/340) 合入 `9da20137`，与验收源
`e3d725fc` 同树。Windows/Linux/macOS 全 CLI 各 799/797/800 项均过，旧名单未减。
三平台 SDK ON/OFF 各 73/71 项、九套安装消费各 37/34 项及各 15 次真实 HTTP
均过；新增五案与五标记在三平台全量及 ASan 齐。ASan 175 来源、1918 CASE、
79663 断言过；750 份测试源码、私有附件与配置输入已核，名单不覆盖全部生产源码。
77 册产物、1940 份原件与封存副本逐大小和 SHA256 核过。TSan 本片跳过，不计通过。
未跑本地 CI。后台异常、可撤销旁路借用、持久回合身份与用量来源仍欠账。
[Memory 后台异常收场](sdk-memory-worker-exception-cleanup.md) 已随
[#341](https://github.com/relic-yuexi/LubanCode/pull/341) 合入 `16d02a22`，与验收源
`db592938` 同树。Windows/Linux/macOS 全 CLI 各 800/798/801 项均过，各只添本片
异常 source，旧名单未减。SDK ON/OFF 各 73/71 项、九套安装消费各 37/34 案及
各 15 次真实 HTTP 均过；新增七案七标记在三平台全量与 ASan 均实际执行。
ASan 176 来源、1925 CASE、79929 断言过；751 份测试及 profile 输入与 Git 原件
相符，这份名单不指生产依赖闭包。74 份产物、1925 份原件逐大小
和 SHA256 核过。TSan 本片跳过，不计通过。未跑本地 CI。
[Memory 持久触发身份](sdk-memory-durable-trigger-identity.md) 已随
[#342](https://github.com/relic-yuexi/LubanCode/pull/342) 合入 `77b8817f`，与验收源
`1b912d47` 同树。Windows/Linux/macOS 全 CLI 各 801/799/802 项均过，各只添本片
身份 source，旧名单未减。新增七案七标记在三平台与 ASan 均实际执行。
SDK ON/OFF 各 73/71 项、九套安装消费各 37/34 案及各 15 次真实 HTTP 均过。
ASan 177 来源、1932 CASE、81050 断言过；
752 份测试及 profile 输入核对 Git 原件，不指生产依赖闭包。
74 份产物、1925 份原件逐大小和 SHA256 核过。
TSan 本片跳过，不计通过。未跑本地 CI。
[旁路短借 owner](sdk-memory-bypass-lease-owner.md) 已随 #343 合入 `bf465cb7`，与验收源 `f5cfdbd0` 同树。
Windows/Linux/macOS 全 CLI 各 802/800/803 项均过，旧名单保留；十六案十六标记在三平台和 ASan 齐。
ASan 178 来源、1948 CASE、89295 断言过；753 份测试及 profile 输入已核 Git 原件。
SDK ON/OFF 各 73/71 项、九套安装消费各 37/34 案及各 15 次真实 HTTP 均过。
TSan 十五条注册均运行：十三份 Workflow 有案，一份已退役为空，另有 owner 十六案十六标记；十三条实际编译路径已核线程插桩，空来源不算有效测试。75 份产物、1938 份原件逐大小和 SHA256 已核。未跑本地 CI。
[标题精炼启动失败清理](sdk-title-start-cleanup.md) 已随 #344 合入 `163d793b`，与验收源 `83bfede6` 同树。
Windows/Linux/macOS 全 CLI 各 803/801/804 项均过，旧名单保留；标题七案七标记在三平台和 ASan 齐。
ASan 179 来源、1955 CASE、87224 断言过；754 份测试及 profile 输入已核 Git 原件。
SDK ON/OFF 各 73/71 项、九套安装消费各 37/34 案及各 15 次真实 HTTP 均过。
TSan 保住十三条实际插桩路径与 owner 十六案；本片标题七案不在 TSan 来源，不称线程插桩已验。
78 份产物、1947 份原件逐大小和 SHA256 已核。未跑本地 CI。
旧源 `4497cfc7` 的 Windows Memory 批量提交失败原件保留；`83bfede6` 只补阶段诊断，不宣称生产读写竞争已修复。
[标题后台函数体异常](sdk-title-worker-execution.md) 已随 #345 合入 `e55bba48`，与验收源 `4950ff79` 同树。
Windows/Linux/macOS 全 CLI 各 803/801/804 项通过，名单与 #344 相同；标题十四案、两组七标记在三平台与 ASan 齐。
ASan 179 来源、1962 CASE、84740 断言通过；754 份测试及 profile 输入已核 Git 原件。
SDK ON/OFF 各 73/71 项、九套安装消费各 37/34 案及各 15 次真实 HTTP 均过。
TSan 十三条实际插桩编译路径与 owner 十六案照留；标题十四案不在 TSan 注册来源，不称已由 TSan 执行。
78 份产物、1947 份原件逐大小与 SHA256 已核。未跑本地 CI。
结果发布、线程退出与闭包析构各有边界；七秒只圈取消后结果等待。
[SDK Backend 回调与最终析构](sdk-backend-callback-owner.md) 已随 #346 合入 `784fd543`，与验收源 `695ea229` 同树。
Windows/Linux/macOS 全 CLI 各 803/801/804 项，SDK ON/OFF 各 73/71 项，九套消费各 37/34 案与各 15 次真实 HTTP 均过，旧名单未减。
生命周期十九案与七枚 owner 标记在十三处规范原件齐；后台回调、最后析构、控制块分配失败和观察口异常回滚都核过。
ASan 179 来源、1969 CASE、89190 断言过；754 份测试与 profile 输入已核，不指完整生产源码闭包。
普通 SDK 不带私有头与三个 owner 测试导出。TSan 本片按路径跳过，不计通过，不借前驱绿灯。
74 份产物、1925 份原件已逐大小与 SHA256 封存；未跑本地 CI。
[Memory 共用词法门控](sdk-memory-learning-gates.md) 已随 [#347](https://github.com/relic-yuexi/LubanCode/pull/347) 合入 `33a057865224`，与验收源 `e6e931ad` 同树。
Windows/Linux/macOS 全 CLI 803/801/804 项均过；SDK Lua ON/OFF 73/71 案及九套移位消费均已核同源原件。
SDK DLL 与 CLI 内核两路抽取各十案十标记，Backend 十九案七标记保住；三平台专门 Memory 门及全量 Memory 案均过。
ASan 179 来源、1975 CASE；77 份产物、1940 份原件已逐大小与 SHA256 封存。
TSan 本片跳过，不计通过；未跑本地 CI。
[SDK 用量快照](sdk-memory-usage-snapshot.md) 已随 [#348](https://github.com/relic-yuexi/LubanCode/pull/348) 合入 `c613f195`，与验收源 `35468c7f` 同树。
Windows/Linux/macOS 全量 803/801/804、SDK ON/OFF 73/71 与九套安装消费原件齐；旧名单未减。
ASan 180 来源、1994 CASE、89056 断言；74 份产物、1925 份原件已封存。TSan 与本片专门 Memory 门跳过，不计通过；完整 CLI 另核 Memory 提交十二案、项目 Memory 四十七案。未跑本地 CI。
下一片[五项用量与来源](sdk-memory-five-field-provenance.md) 先交合同，完整实现与验收尚未交付。
合同已提交为 `3ba72dc7`。候选实现已迁入工作树；旁路采样传逐字段来源，汇总检查溢出并记覆盖。
主回合改在每趟请求返回处交用量事件，成功不再发第二回；ID-only 事件不清用量、不冒充明报零。
事件材料先验界限再序列化；已补实际采样、主回合取消、坏正文、重试和 assembler 身份用例，尚未运行。
公开 Operation 已接五项汇总与覆盖，主请求、子场转发分账；实际 Session 的关闭、同 ID 恢复、损坏记录拒收与旧记录缺省用例已写，尚未运行。
材料解码先验数量、字节和索引，再复制；CLI 报告也接回来源。超界字面量的解析前捕获、完整分配及回调失败、逐请求原材料持久恢复仍欠。
旧 Backend 已补输入、输出来源，明确零与负数照记；新增三项无材料仍未知，数字快照与来源快照不重复累加。
Chat、Responses 的坏明细容器已留原材料并阻止别名回退；原正文用例保留断言，新增事实帧另验，旧 CASE 名单未减。新增用例尚未运行。
错型别名只剩有界摘要时，现记“无法判同”，不把同长度或同类型认作相等；编码、解码保留这笔异常。
已纠正 Chat 候选实现把来源挂错块终帧的问题，来源改随消息终帧交出；文本与工具两条实际 parser/assembler 收尾用例已写，尚未运行。
四家 parser 已记明确错误状态；晚到用量仍交事实帧，正文和成功终帧不再越过错误。四条实际 parser/assembler 错误后收账用例已写，尚未运行。
Chat、Gemini、Responses 已留首枚与最新冲突响应号的有界见证；冲突作用于五项字段，汇总保住数字并关闭精确判定。仅换号也能给已有快照补异常，无用量不造快照。
跨字段异常用材料 JSON v2；旧 v1 读法拒收，新读法仍认旧材料。范围数量、重复字段和见证先验界限。三家实际 parser 的换号、晚到用量、无用量及版本栅栏用例已写，尚未运行。
本片未发布 PR、未交三平台 CI，不能计作交付。
异常归因已窄修：Generate 自身抛错仍归 API；拿到回复后，来源或观察回调抛错才按取消旗裁决。标准异常、分配异常、未知异常各有实际公开 Backend 用例；两次快照消费后抛错须保住五项数字、不吐正文或成功终帧。用例尚未运行。
assembler 先收终帧数字，再整理正文，最后记成功原因。新快照复制材料前先撤旧材料；复制失败不借旧来源证明新数字。分配失败全链路仍未验收，不能拿这处改序充作完成。
四家流式 parser 已接解析前有界数字扫描：保原大整数和浮点字面量；DOM 溢出或后续正文坏语法时，已识别数字照交，另记五字段 ParseIncomplete，拒绝成功终帧。重复已知字段或容器撤旧数字；正文同名字段不入账。四家实际 parser 用例已写，尚未运行。非流式入口、完整身份解码与材料分配失败仍须收齐，不能宣称全链路已交。
Responses 非流式回退已接原字面量和解析失败收账，成功终帧沿用同份材料。坏帧身份扫描补 Unicode 转义、代理对和解码后字节帽；错型、空字符、坏代理对、超帽及末枚错型身份不借旧号。实际回退入口用例已写，尚未运行。所有四家 Connection、分配及容量失败和逐请求材料持久恢复仍欠验收。
解析未完标记不再挤掉旧异常。异常数量或材料字节超帽时，内部快照留数字和原材料，公开快照撤掉未准入来源，parser 报错收口。满册、余一格、重复标记与字节帽用例已写，尚未运行；这处容量处理不替代全链路分配失败验收。
SDK 主请求已接借用用量入口：backend 返回后，先写 Operation 五项汇总与覆盖，再刷显示尾巴、复制 UsageReport 和构造事件 JSON。内存回执阻止事件重复收费，子场转发撤回执，父场独立收账；回执不进线协议。真实适配器的后续观察异常与子场转发用例已写，尚未运行。transport 中途抛错、子场序列化前收账和逐请求材料恢复仍欠，不能宣称分配失败全链路收齐。
主尝试已加 transport 异常退场守卫：有明报、真实身份或旧非零数字才收账；未见事实不造账。正常返回先退守卫，后续失败不重复收费。未完成尝试关闭五项精确判定，已带异常的字段不重增次数；观察者抛错不替换原 transport 异常。实际 Agent 的标准、分配、未知异常及旧终帧路径，另加 SDK 覆盖计数恢复用例，均已写、尚未运行。子场提前收账、完整材料恢复和全链路分配失败仍欠。
前台子场已在台账与事件分配前借用父场收账口；嵌套前台适配器沿同口上交，既有阻塞调用和 ExecutionTurnScope 收尽借用后退场。已收回执显式带过转发，陌生回执缺省仍撤掉。SDK 汇总、冻结和重置共用短锁，不在锁内调模型、持久写入、事件回调或 join。安装消费者原成功与父授权场景添五项分账、覆盖守恒及同 ID 恢复零重放验收，尚未运行。并行实际证据、原材料持久恢复及全链路分配失败仍欠。
逐请求来源现以借用上下文送到收账 owner：prepared 请求号、真实响应号、请求模型、step、turn、用途和发送前冻结缓存轮次分别留值；未接线身份留空，不造替身。异常退出和前台子场沿同一上下文转交；重试用例添两次实际响应号、用途与模型检查，尚未运行。报告另留规范用途，owner 尚未把逐请求原材料持久化，本轮只补真实来源接线。
sent 后物理交接、完整来源、公开自动 Memory owner 与 CLI 装配仍欠账。
CLI 主入口与 one-shot 尚未迁完，SDK 与 CLI 全面对齐仍欠账。下文保留历史原账。

核查日期：2026-10-06。已合基线为功能分支 `fd76b6a5`；[#333](https://github.com/relic-yuexi/LubanCode/pull/333) 的已验源 `c522a51c` 与合入头同树。

目标：新宿主只调用公开 SDK，便能运行完整会话，不必复制内部运行栈。CLI 逐项迁入，原功能保住。现已能嵌入；CLI 主入口和 one-shot 仍用内部装配，尚未全部对齐。

## 2026-10-06 批次记录：收口后再推进

当前只留总 Draft [#234](https://github.com/relic-yuexi/LubanCode/pull/234)。
功能分支停在已验 `fd76b6a5`。候选沿原 CI 分支收齐，不添实施 PR。

修复源 `a23f98e6` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37452164239)
已自然结束，整轮失败。原生全量 Linux 787、Windows 789、macOS 790 项均过；
九套 SDK、ASan 与 TSan 也过。Windows 三道后置纯数据检查读取 UTF-8 YAML 时
误用 cp1252，统一在字节 27 报解码错误。三份 extractor 已生成通过原件，不能
据此抹掉后续失败。首失败 19 件／5617043 字节已逐件复核、封存；摘要
`c0db4433643b849fe8ee4d7a335b09574b06650c081df20fbb4099d4250130ab`。

下一候选合入[显式 UTF-8 读取](ci-evidence-utf8.md)：只改三份纯测试的九处文本
读取，原字节、失败门、CASE 与预算保留。原十五项纯测试及 cp1252 默认读取
重放均过；C++ 新组合仍待本源远端 CI。未合功能分支，未添 PR。

上一源 `e79eea52` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37439210845)
已自然结束，整轮失败。1048 件原件逐大小与 SHA256 复核后封账；共
20707282 字节，摘要为
`c35878f0b1a59a536e19b7a1d8b426cb420e14776706bc606dea7b38cf1aba54`。
六套安装消费各 37 项中 36 过。不可变结果写入已报未知，后续新操作仍成功，
原验收拦住这条漏口；focused、OFF 与全量随后跳过。ASan 实跑 168 册，
167 过，同一公开结果案失败。TSan 实跑 14 册，13 过；workflow 五案开场
均报 `named_result.plan_path_rejected`，保留实际路径，未采宿主别名指向。
不能断唯一起因，也不能把开场失败写成 race。Windows 两套子场与恢复种子
当次实际通过；局部通过不算整批验收。

本候选保留 [SDK 入参测算](sdk-model-input-projection.md)、
[File 预览路径兼容](sdk-file-result-display-path.md)、
[原截止断言分组](sdk-owned-deadline-doctest.md)，以及失败时才输出的
[子会话终态](sdk-child-terminal-diagnostic.md)和
[workflow 开场诊断](workflow-session-open-diagnostic.md)。
测算共用实际 `Generate` 转换；SDK 输入、provider wire、请求输出帽分别记范围。
主请求只留指纹，摘要保真实材料。旧预算、断言和公开后端 ABI 照留。

这轮收三处窄修：

- [未知发布执行门](sdk-named-publication-fence.md)同时守新输入、已排队输入和后台命令启动。
  晚 Job 报未知，仍保父场已确认终态；同轮排队命令不得越过许可再启动。
  这条门只管当前 owner，尚未交付跨进程未知发布恢复。
- [Journal 材料门](sdk-journal-owner-operation-material-gate.md)改核实际操作账、输入与结果文件。
  原独立读回错用了 Jobs 专属绑定事件。旧档缺材料仍拒；新 CI 须留下实际生产文件。
- [File 路径门](sdk-named-owned-paths.md)收在自持会话根内，根和场内链接继续拒。
  宿主祖先沿既有 LocalTrusted 合同。Windows 原路径先留住 `..` 再查边界；
  真正相对路径验收在当前测试目录另建独立目录，不要求 Temp 与测试目录同盘。

路径补六场原生验收源码，核真实 SDK 会话、同 ID 恢复、File 材料与政策、
关闭后读取，以及根、内部目录、叶和悬空链接。Windows 造真实目录 junction；
POSIX 造文件和目录 symlink，不能据此声称 Windows 文件 symlink 也已验。
原 Named 10／8、workflow 五案、所有原预算和案例保住。

`a23f98e6` 实际六套 Lua ON 各 69 册 focused／552 CASE／37 项安装消费；
三套 OFF 各 67 册／537 CASE／34 项消费。ASan 实跑 169 册，76 册重点来源
与 26 份编译支持件已核；1869 CASE／75185 断言通过。TSan 十四册通过。
这些事实只属该失败源，下一份 C++ 组合仍须重跑三平台与消毒器。

下一片已在同一私有候选合并，源码交叉审查通过，尚待本源远端验收：
[十处场内 live 读取](sdk-journal-live-read-capture.md)取真正 Writer 捕获；
[开场五模块](sdk-prepare-journal-capture.md)共用本次惰性 File 捕获与同一只读视图。
模块首错与原装配顺序照留。小份来源指纹随原恢复请求入锁，锁后另取真实材料，
先核原引用，再比指纹，末后交原恢复适配器与续写接口；指纹不代替原生锚和 EOF 检查。
有效却归属别场的主账保原模块首错；真实账在两次捕获间变动，则拒绝续写。
原私有模块调用未带共享 owner 时，仍用原 File 读取。

[Policy 回调退场](sdk-policy-callback-lifecycle.md)复用 SDK 原阻塞门。
提供者调用、通知、退订和最后一份捕获销毁均入门；异步线程退捕获也照办。
通知只负责失效，原跨订阅与外部排空次序照留。公开声明未扩，只补四行寿命说明。
阻塞调用报重入并不会延后对象析构；宿主须留住仍在使用的场、Runtime 和事件流。

[CLI 单次提问 owner](cli-oneshot-execution-owner.md)已接入这批私有组合。
AskOnce 借用原 Spinner 与 ToolRuntime，Agent 改由共用 ExecutionOwner 创建和退场。
它没有把借用资源冒充自持 SessionResources，也没有将 CLI 后端折成文本 SDK DTO。
原请求、权限、工具、RunTurn、受理与关账照留；源码独审通过，原生尚待远端验收。
完整 JournalStore、托管授权和 CLI 主入口迁移仍未完成。完整 AskOnce 端到端
证据须另补，当前 owner 案不能代替整条命令验收。

[交互 CLI owner](cli-interactive-execution-owner.md)也已收入私有组合。独审拦下
首版重建后命令表仍借旧 Agent 指针的漏口；[稳定槽修复](cli-stable-execution-owner.md)
已过独审。owner 只创建一次，后续在原槽重建；旧命令借用成功重建后仍同址。
复制或恢复失败则留空，宿主仍须守原串行与空槽纪律。原七 CASE 全部保留，
新增实际旧指针、引用和闭包调用验收；这份新源码尚待远端执行。

[逐次模型发送门](sdk-model-send-gate.md)位于真实 AgentLoop，每次首发、恢复重试
和后续模型步都在提交 sent 预算前检查。拒绝、异常和取消保原账，机密失败串不外泄。
它尚未绑定 Policy 或原发起者；摘要、Compact、采样与后端内部网络重试仍不受此门管。

[Managed 新场底层准入](sdk-managed-session-admission.md)把真正锁和原持久回执
整束交给 Manager，首条 V3 写完整创建身份。失败和 Close 后均禁 Local 回落；
候选先收 Writer 和附属写帽，再放锁，非空残账继续保留。现有 Local 场拒隐式转换。
这笔只完成内部存储链；公开 Managed SDK、执行授权、同 ID 恢复与旧账迁入仍未交付。

## 八阶段现状

| 阶段 | 已合范围 | 接下来补什么 |
| --- | --- | --- |
| 收口当前批 | Worker #245、Runner #246、SDK #325、Job 日志 #332、Web／可选 Lua 等组合 #333 已合功能分支；旧子 PR 已收口 | Jobs／不可变结果组合在已有 CI 分支验收；当前只留总 Draft #234 |
| SDK 完整化 | 五件原内置工具、有界 web_fetch 和 Todo；显式 Skills；项目 Memory Recall/Save 和片段 CAS；前台深度一子 Agent；主 Action；strict standalone Lua；Package 清单分析与根 inventory；公开 RAG 参考例 | 其余 CLI 工具、自动 Memory、Skills 管理、Package 挂载、后台与嵌套子任务、公开 Job、CLI 主入口迁移 |
| 四口 SPI | Session 真接 EventSink；召回片段真接 Memory Blob provider；公开 PolicyProvider 原语 | 完整 JournalStore/BlobStore，替换结果与恢复读写，接真实 Session 授权；本阶段不引数据库 |
| 依赖瘦身 | updater、Release 查询、渠道、Gateway 留宿主；Package 只带中立 parser；Lua 可从 SDK 依赖闭包关闭，ON/OFF 三平台均已验收并合入 | 继续检查依赖闭包与端侧最小装配 |
| 身份与治理 | 身份值、授权 action、可撤销 PolicyProvider 和订阅合同 | 新托管会话 ownership、执行前重查、恢复归属、查询与审批隔离；旧账迁入另批 |
| 公开服务 | AppServer 内部网页、WebSocket；本地可信 Worker IPC | 正式 Worker 协议、HTTP/SSE、持久 outbox/ACK 和游标；gRPC 按需 |
| 分布式与存储 | 本地 Worker；独立实验 Runner；两端部署合同 | 网络登记、心跳、鉴权、存储与队列适配；池化和 Sandbox 池各守前置门 |
| 扩展与编排 | 可信 C++ 窄中间件；前台子 Agent 与主 Action | 动态库、热卸载、沙箱、工作流与多 Agent 的公开装配 |

上述范围只算已经合入功能分支。接口存在不等于真实执行已接管，私有候选通过也不等于交付。GPU 占用和网络连通交用户处理；同项目可开多场，不能把 Session 当成独占工作目录。

## 已合基线

[#325 原生 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37149357534) 和[文档 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37149357428) 均过。六套 SDK 各有 28 场安装移位消费、48 册 focused、414 条原生 CASE；全量 Linux 744、Windows 746、macOS 747；ASan 实跑 147 册，54 册重点来源通过。

859 件材料逐大小与 SHA256 复核，封账摘要为 `e82c9e15e01e0150287bb03ebb1c10f2326a6038a323fd3f5e450b7c98822278`。全量结论取实际日志与保留原件；并未上传每册完整 JUnit/LastTest。LSan 关闭，浏览器和 TSan 按路径跳过。SDK 插桩不能替 Worker/Runner 插桩。

## 已收口：#332

[#332](https://github.com/relic-yuexi/LubanCode/pull/332) 源 `0066ac3e` 已合进功能分支 `6e2702b2`。它补[真实 Job 来源绑定](sdk-job-operation-binding-v1.md)与 [V3 日志回执](v3-journal-witness.md)，并同步 main `3b973ffe`。Job 历史只读 PassiveHold；首次未确认追加和首次 checked Close 持值，不靠重复 Close 改口。这批仍属内部前置，尚未开放后台 Job 或完整 JournalStore。

本源[原生 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37276915212)和[文档 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37276915234)整轮均过。六套 SDK 各 50 册 focused／426 CASE／28 场安装移位消费；全量 Linux 748、Windows 750、macOS 751；ASan 实跑 149 册、56 册重点门、1742 CASE／65795 断言。559 件材料逐件复核，封账摘要 `b4618090fd1026b3c538de9a4dbb5995f7402e4a202ec4525d9865c7778a473c`。scoped PowerShell 包装器三枚 cmdlet 改用模块限定名，原管道、格式、错误流和退出码保住；原第六案末补 legacy/scoped 对象表格逐字对照。Windows 两套 focused exact 实耗 2242／2299ms，两份实际对象表格均 76 字节且逐字相等；全量双源码也保登记、JUnit 与 LastTest。审查、评论与线程无待办，合入前重查源头和目标未漂移。

前源 `52fa7d6d` 的[原生 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37250651084)整轮失败；[文档 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37250651072)通过。它留下这些实际结果：

- 三平台全量 Linux 748、Windows 750、macOS 751 与 ASan 149/56 均过。新 Job/V3 两册各六案保实际 argv、非零断言与原始日志。
- 五套 SDK focused 通过；Windows SDK-only 50 册中 49 过、一册失败。六套安装移位消费各 28 项通过。
- 失败册 `sdk.focused.run_command_execution_limits` 六案五过、一案失败。`powershell-exact` 实际登记 `RUN_SERIAL=true`，仍等到 15054ms 超时。同次 shell-entry、wrapper-ready 确认；user-block-entry 未确认，probe 起步和结束记录均缺。原帽仍为 15000ms，未加时限、预热或重跑求绿。
- 监督器五案通过。健康拍夹具只由手动拍驱动，消除背景拍先改状态、稍后入通知时断言抢跑；生产监督器未改。
- 失败原件已封 568 件，摘要 `96ce13da2b5e4d8131638ec2dc9372f7c3a90064ac1f6ea6b2a96462773fec60`。Windows 全量另保完整实际登记、JUnit 和 LastTest；ASan 保 raw File API、149 册实跑与 56 册重点门。

入口观测只收窄待查区间，尚不能断唯一起因。全量较后通过不能盖掉这次失败。新源修复已单独验收，失败原件继续封存。

## 已收口：#333

这批保留 #332 的 `0066ac3e` 窄修复，接入
[有界 web_fetch](sdk-web-fetch.md)。宿主显式选择工具并冻结每场上限；默认不开放。
公开配置与能力快照只含 SDK／标准库值，内部单次请求 Transport 留替换口。
模型只能收窄预算，Close 等请求真退出；不支持 gzip 时明确拒绝编码，不添解压依赖。
原 CLI 19 案保住，另补两案；SDK 六案和安装消费核实际 HTTP、预算、取消与四场隔离，
HTTP 夹具另核线程退净。公开 Todo、Package 根 inventory、可关闭 Lua 与安装后的 RAG 参考例同批收口。

源 `c522a51c` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37309659950) 15 项全过，[#333](https://github.com/relic-yuexi/LubanCode/pull/333) 已正常合成 `fd76b6a5`，合入树精确相同。六套 Lua ON 各 59 来源／486 CASE／34 场安装消费；三套 OFF 各 57 来源／471 CASE／31 场消费。全量 Linux 766、Windows 768、macOS 769；ASan 实跑 158 来源、65 重点门、1802 CASE／69955 断言；TSan 十四场 workflow。九套 Web、RAG 与原始图均核过实际执行，三份跨镜像包各跑五笔命令。1061 件原件逐大小、来源与 SHA256 复核，摘要 `c0ac5d8b6cde2c1c8441e13629aed29f2bf77733ac253c2ede6d52227d851b53`。LSan 关闭；Linux/macOS 全量以真实 job 完成日志为据，没有逐来源完整 JUnit。这批绿灯不借给新 Jobs／不可变结果／SPI。

首组合 `92f93572` 的[远程 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37284807084)在重复 Location 安装消费报普通网络错，macOS 33／34 通过；HTTP 第 21 笔后停止，服务正常退净。原日志未记底层 CPR 错误码。查 curl 源码，部分版本会在第二枚头进入回调前拒绝协议；这条差异能解释现象，不能据此断定唯一成因。

窄修只保底层实际失败状态，并将 `NetworkFailed`、CPR `WEIRD_SERVER_REPLY` 和真实跳转状态同时成立时归为 `redirect_invalid`。没有状态、304、普通状态和其它网络码不套；取消、时限与字节帽仍先判。不解析错误文案，不拿残留响应跟随跳转。原案、HTTP 夹具和预算照留，23 项纯门、文档与独立源码复核通过。新组合 `57d70c91` 已同步功能分支，[本源 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37288325660)整轮失败：Windows combined 四场生命周期案撞 Memory 活锁；Web 九套原生与安装消费均核过实际 30 笔 HTTP 和正常退场。

本源预期 ON 六套各 55 册 focused／458 CASE／34 场消费，OFF 三套各
53 册／443 CASE／31 场消费；全量 Linux 758、Windows 760、macOS 761；
ASan 154 册实跑、61 册重点来源及 19 份支持件。预期不能代替实际原件。

私有源 `37219c98` 的[整轮 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37245678268) 已通过，仍未合入功能分支。

| 模块 | 合同与已验范围 |
| --- | --- |
| [Package 盘点](sdk-package-inventory.md) | 显式根、有界目录与文件清单；不挂载、不执行、不替宿主授信 |
| Lua ON/OFF | 默认 ON；OFF 真去编译依赖；三平台跨画像恢复，在读取所选 Lua 脚本、创建 VM 和调用模型前拒绝启用的 Lua 来源 |
| [主场 Todo](sdk-todo-write.md) | 每场自持清单，整表替换；恢复保历史、重新起空表；CLI 提醒与展示留宿主 |
| [Agentic RAG 参考例](sdk-agentic-rag-example.md) | 仅公开 SDK 和标准库；宿主注入检索工具，真实模型工具回环；不增核心检索 API 或向量库 |

ON 六套各 54 册 focused、452 条原生 CASE、33 项安装消费；OFF 三套各 52 册、437 条 CASE、30 项消费。三平台跨画像各五条真实命令；九套独立 RAG 示例从四份复制源码单独构建和执行。全量 Linux 756、Windows 758、macOS 759；ASan 实跑 153 册，60 册重点来源通过，另核 18 份附件和实际 PCH。

876 件材料已封，摘要 `d1ec767ac5539b1b0c58fe6081f44db582fa29ac99f91a9bf89c03d109ab0264`。本地旧组合 `640c0f71` 只另加监督器夹具修复。上面的新组合还接了 scoped PowerShell 修复、Web 工具和验收门；不得借 `37219c98` 绿灯验收。

操作日志退场、ResultPolicy 开场锁与 Managed ownership 另留私有前置；真实 Managed 授权尚未接管。[后台 Job 合同](sdk-background-jobs.md)先定取消、许可和 Close 次序，尚未公开执行。

本地下一组合已收入[Owned 登记截止](sdk-owned-job-deadline.md)：正预算从真实登记追加起算，排队、采用和授权复核不重开时长；晚入线程保 Started 意图，实记命令未调用，不编业务 raw 或 Post。到期观察携真实父交付五引用；Hold 能核回未派发便取消的已确认交付，伪引用、错序和矛盾标记拒绝。旧零预算与 Legacy 函数保原行为，恢复仍只读，不重建执行截止。

这笔只在实际调用前收窄原有相对 process timeout；平台启动与 kill／capture／join 照原语义，不承诺截止那刻已退净。六条真实原生路径核登记／排队、授权耗时、运行预算、晚线程、启动抛错／Close，以及严格恢复。CI 另核完整 argv、六案、非零断言和 owned 终态事实；没有 command 就不能编 timeout，已调用就须有正预算，配额与线程必须真退净。三平台 SDK ON 预期各 56 册／464 CASE，OFF 各 54／449；安装消费仍为 34／31；全量预期 760／762／763，ASan 155 册／62 重点来源／19 支持件。源码与纯门已查，这份组合尚未完成原生验收。公共 SDK Job 仍未开启。

`6900159b` [首轮远端](https://github.com/relic-yuexi/LubanCode/actions/runs/37291725260)已失败，暴露两项接线漏处：Lua 画像纯册仍写旧名册 55，实际已增至 56；截止案两行 `REQUIRE_MESSAGE` 消息含裸条件式，编译报错。下一组合更新名册、只给条件式添括号；六案、预算及业务行为不改。三套 combined 和 ASan 均未执行 focused 或全量原生案，不能记作截止逻辑已通过；三套 combined 安装消费各 34 项及独立 RAG 示例实际通过。

下一组合还接[Managed 开场预留](managed-opening-reservation.md)与[归属侧记](managed-session-ownership.md)。内部 owner 先原子新建空目录、拿真实 SessionLock、缓存本次首笔耐久发布，再逐字重核归属，最后才建正文子目录。未知发布与失败残留留原样，不借重试补成已确认。LocalTrusted 开场、候选、祖先、管理与删除路径拒绝有标记或归属不明的账。原始 SDK 预读与完整 Policy 尚未接管，不能称公开 Managed 已交付。两册分别六案、十案，真实锁、未知发布、旧本地恢复、晚标记与祖先拒绝均须远端验收。

同批还接[Memory 项目交接](memory-project-commit-handoff.md)。`57d70c91` Windows 四场原件显示同项目第二场归属正确，却撞活锁而未写；原件没记锁释放，不能唯一认定慢盘或残锁。补同一实现场内的逐项目可取消队列，整段写入仍须拿原 OwnerLock，先放磁盘锁再交棒。异项目各自前进；坏锁照拒；等待取消、回调异常和同线程重入均不得悬票。原 20×100ms 外部重试、OwnerLock 与旧 24 案不变，另加六案核真实写入与线程退净。

这份开场／交接组合预期 ON 各 59 focused／486 CASE，OFF 各 57／471；消费仍 34／31。两册 Managed 与一册交接各注册 original 和 focused，全量较 `6900159b` 增六项，预期 Linux 766、Windows 768、macOS 769；ASan 158 册／65 重点门／19 支持件。这里只列验收名册，实际登记、执行、关场与完整 CI 仍须新源给证据。

`532ed159` 随后在启动前失败。GitHub 报分类步骤“表达式超过 21000 字符”，作业、附件与原生执行均为零。新修把 PR base、push before 两枚提交参数搬至 step 环境变量；分类脚本只读变量，整段不再含 GitHub 插值。路径、选择器、预算与原生案数照旧，另加纯门拦住把模板插值搬回长脚本。须等修正源真正启动并完成三平台验收。

修正源 `a7165eec` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37297587597)已失败。三套 SDK-only 又停在 Todo 纯门：这册仍写 ON 55／OFF 53，实际名册已到 59／57；RAG 同类旧数也须改齐。三套 combined、ASan 与 TSan 均在开场预留两行消息报编译错，字符串拼接也须整段加括号；focused／全量／ASan／TSan 原生均未执行。三平台安装消费各 34 项与独立 RAG 示例实际通过，不能替 focused 记过关。下一源只改两处名册数和两行消息括号，消费、CASE、生产逻辑与预算不变；整套 SDK 纯门本地 282 项通过，没有配置、编译或执行原生程序。

`80c8cd5a` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37299684343)已越过三套 SDK-only 数据门。macOS 编出 SDK 测试程序后，编译来源边界门拒绝三册新 shared 测试：CMake 已接入，独立白名单仍缺 Managed ownership、开场预留与 Memory 交接。`81ed65f2` 补这三条精确路径并[重跑远端](https://github.com/relic-yuexi/LubanCode/actions/runs/37302239817)；testing ON 且唯属 SDK reference target 才放行，testing OFF、其它 target 和近名新增来源照拒。边界、依赖闭包及开场／交接纯门 116 项通过。

同源 `80c8cd5a` Linux combined focused 59 源／486 CASE 实际通过；macOS 59 源中57源通过，Memory 交接与 SDK memory_save 两源失败。Managed 归属六案、开场预留十案和后台 deadline 六案在这两平台均实过。macOS 新项目的 memory 末段尚未建，旧 equivalent 错误分类令异项目两场及新交接两案报身份失败，归属未串场。下一源先核叶目录是否存在，再比 memory 或 workspace 身份，权限与未知错误仍拒；原24案、新六案、预算与磁盘锁不改。六份 ON 安装消费各34项和独立 RAG 示例已过，不能替失败 focused 记全绿；OFF、全量及消毒器继续按本源收原件。这处生产修正须另跑远端。

## 后续装配规矩

存储 SPI 前先补[结果仓不可变发布](result-immutable-publication.md)。File 默认实现用独占临时件和原生 no-replace 发布，正式名碰撞便拒，不能先查 exists 再 rename。逐枚保文件与直接父目录的实际确认；祖先链未确认、部分发布及未知回执照实留账。首次未知封 Store 后续写入，不读回升级；确定零发布的失败可继续。只交内部 File 前置，没有公开 JournalStore／BlobStore 或数据库。旧 AtomicWriteFile、预览／编号算法和原 CASE 保留，另添八案；三平台 focused／全量与 ASan 须在新组合实跑。

结果仓前置现与 Command Jobs 合成同一候选，复用已有 CI 分支验收，不添子 PR。新结果册同时注册 original 与 focused；边界名单只准精确来源，故障注入册共用平台资源锁。两条分类分支、两份 ASan 选择器、首轮内联名册及实际路径／argv／CASE门一并核对；旧结果仓资源锁仍在原分支，新锁不遭后一次赋值覆盖。源码与纯门通过，原生尚待这份组合实跑。

每项先写短合同：公开什么，谁持资源，取消怎样传，关场怎样等借用退出，恢复依据哪份事实。只交实际接通的一段，不先铺一排空接口。

工具、模型、存储、事件和策略各留窄 seam。宿主显式配置能力，Session 冻结本场配置；关闭等在途调用真退出，未知回执保未知。未来网络、数据库和插件实现接这些 seam，不能让核心依赖具体 UI 或基础设施。

默认只出 preview。Full 须 Node 许可和每场参数同时开启。子 Agent 默认关闭，宿主显式给预算，许可只管当前子场。

保持一张实施 PR，收完再开下一笔；功能分支到 main 继续走 Draft [#234](https://github.com/relic-yuexi/LubanCode/pull/234)。用户已授权自行收口，仍须逐源审查和远端三平台 CI。源码、Git、纯数据和文档可本地检查；配置、编译、CTest 与原生执行全交远端。

## Command Jobs 接线候选

公开源码封于 `2d582d03`，这批从 `c522a51c` 合入并补 CI 接线，尚未合功能分支，也没有本组合远端通过证据。默认不开 Job；显式预算与真正 run_command 声明接到同一 Session owner。已接原父调用五引用、真实 Job Operation binding、只管本 Job 的审批、唯一 host worker 完成泵、取消与 Close 真 join，以及同 ID、同 run 的 Hold 只读恢复。ReadJobPreview 是可信本地缓存，不能当出站投影。

Jobs 两册17 CASE 加结果仓八案，共增三册25 CASE。合树静态名册为 SDK Lua ON/OFF 62/60 册、511/496 CASE，安装消费35/32场；全量预期 Linux/Windows/macOS 772/774/775。ASan 当前选择式选出重点68册、执行来源161册、wildcard编译正文161份、附件23份；这里列接线范围，不冒充实跑。公开 Blob／Journal SPI 尚未接入。

CI 会留安装/移位消费者原 argv、显式真实 probe 的 File API 归属与字节指纹、公开十路径、私有七路径，以及四份写后未知 typed 原件。注册、JUnit、LastTest 三者须相符，失败也留原件。原 deadline 六 CASE 和 CLI 命令路径不改；本地仅跑纯数据、AST、脚本语法与文档检查。详见 [Command Jobs 合同](sdk-command-jobs.md)。

### 首轮组合实测与窄修

`605d200f` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37312694121)整轮失败，241 件原证冻结，摘要 `defb4ccbc2f70540f1301e21ab4b20f2ceb26184d443db0496e3e8baac9f037b`。六套安装消费停在私有 probe 准备：SDK-only 原本关闭测试，图内没有该 target；Linux/macOS combined 只编 SDK 库，没有 probe 可执行件；Windows combined 图带真实 ZERO_CHECK 再生依赖，遭旧“零依赖”门拒。消费、focused、全量与 OFF 本轮均未执行。

ASan 真跑了 161 册，其中 159 过、两册失败；1827 CASE 中两案败，71195 断言中 11 条败。新 Jobs 公开十案、私有七案和不可变结果八案均实过，四份写后未知回执逐字段保住；TSan 十四册实过。这些局部结果不能验收整树。Lua 恢复坏声明仍遭拒绝，但会话身份先过 Jobs 绑定门，旧夹具硬认 Lua 错误码；子会话捕获夹具堵着旧固定临时名，独占临时件改名后未再触发故障。后源只修[明确预检期待和真实 no-replace 拒绝点](sdk-lua-child-precheck-repair.md)，保原硬断言，不改生产顺序。

probe 后源改用独立、标准库私有夹具，复制原源码，在 CI 临时目录单独配置和编译，再从真实 File API 取实际可执行件并移位。产品测试开关、SDK 闭包和原 CMake 图照旧。配置或编译失败也保有界原 reply；成功后仍严核源码、目标与 artifact 归属。上传的原图先记 `not_evaluated`，不能拿“已保存”充作“已通过”。安装消费还留真实 helper 与 jobs 头文件原字节。

旧 Windows ready 首读失败另补[原件与清场诊断](workspace-racer-ready-evidence.md)：保存首次字节、真实句柄与 argv，失败前收同一只 helper。六 CASE、原前缀断言、锁状态和预算照留；没有重读求绿，也未断言根因。这些后源改动只过源码与纯门，仍须新一轮远端验证。

`a9d3f16e` 的[后源 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37320718673) 又抓到两处错误，不能算通过。四条 Linux/macOS 安装消费者实际各 35 项中 34 项过；四场隔离已关场，随后的缺会话恢复错报 `sdk.job.plan_invalid`，违背旧 `sdk.session.open_failed`。Windows 独立探针配置与编译均成功，原始图同时列指定 EXE 和同目录 PDB，旧门把总产物数当可执行件数而拒绝。两份首次失败原件分别冻结 69 件与 29 件；没有补造未生成的消费总验收。

新候选只补[缺失分类](sdk-command-job-missing-resume.md)与[真实产物选择](sdk-command-probe-artifacts.md)。缺 workspace 或明确缺 session 沿旧错误码拒开，已有坏材料仍严查；原 private 案追加八次真实 Runtime 准入反例，旧七 CASE、消费者原断言与预算保留。Windows 精确选指定 EXE，可附同目录同名 PDB，POSIX 保单无后缀产物；生产与上传后复核共用同一门，原图字节不动。新的原生结果仍须独立交远端 CI。

`7a5321c8` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37421453525)整轮失败。唯一失败在 Windows SDK-only ON：focused 62 源中 61 过；Owned deadline 六案五过，438 行想读 `queued`，实际已为 `cancelled`。原六份终态事实仍齐；Windows OFF 未执行。其它五套 ON 各 62 源／511 CASE、两套 OFF 各 60／496、八套安装消费 35／32、三平台全量 772／774／775、ASan 161 来源／1827 CASE／71878 断言及 TSan 十四场 workflow 均过，不能替失败通道验收。1257 件原件共 49246151 字节，逐件复核后冻结，摘要 `6f1a67089a5b601af8b890867ac8db5137d597c787ea30d6c346431be1ab7faa`。首次失败 15 件与原封条 `e48f85c030b8904c61850ec654d9f7a5773afc3b5709cf5de1e1988761c45b05` 继续保留。

后源按[排队观察合同](sdk-owned-queue-observation.md)保住原 2000ms 正预算和全部截止、零调用、父引用、恢复与退场检查。另加零注册预算真票，硬查堵在活进程后排队，再取消退场。正票快照若已取消，还须核 Register 前实际时钟已过最早截止；其它状态照拒。生产、原六 CASE 和预算不变。纯数据门已核，原生仍交新源远端 CI。

## NamedResults 接线候选

[named 结果合同](sdk-named-result-blobs.md)先于实现封存。源码 `1a92b2ca` 接通一个 Session 所有 named 结果入口：原始捕获、正式结果、Job 准入、Job 完成和列表材料共用 Store、编号与整份写 lease。宿主显式提供 Provider；默认仍用 File。结果投影、读面与同 ID 恢复沿真实句柄取材料，不造本地镜像。外部仓只认本场冻结 namespace，不能替 Session 授权，也不能兼任 Memory CAS 或 Journal。

写入首次未知便封后续写。确定尚未调用 Provider 的失败另记；原生 File 确认和宿主声明分开留值。Close 等在途执行和写借用退出，只读句柄仍可存活，不能拉住 Writer 或 SessionService。Runtime 开场离开注册锁，Shutdown 等所有已准入开场完成或退场；Provider 回调递归读和阻塞生命周期调用在拿锁前拒绝。

独立源码审查已核 37 条变更与 767 份旧原生测试锚，未查出阻塞项；File 旧流读、预览、编号与异常语义保留。公开十案用安装 SDK/STL 与真实第二根字节，私有八案再核原生回执、开场身份、未知持值和退场。自动摘要另保真实 V3 证据与后续模型请求确认；安装消费者没有内部主账读面，不能冒称同样检查。

这份接线合入 `5498f954` 排队观察修正，旧预算与终态断言保留。安装消费多一场 named-results，SDK focused 多两册、18 CASE；新名册须逐项核 actual argv、JUnit、LastTest、公开头／helper 原字节和编译归属。此处只记源码候选，尚未合功能分支；整套三平台和 ASan 要在新源远端 CI 实跑，旧绿灯不借给它。

集成源 `bb9fb3f1` 的[远端 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37429745834)整轮失败。八条原生构建均停在 `named_result_blobs.cpp:26`：`string_view` 不能隐式转给只收 `const string&` 的 UTF-8 检查。消费者、focused、全量、NamedResults、ASan 和 TSan 均未执行；ASan 名册 163／70／25 只是计划。219 件失败原件共 4713248 字节已封，摘要 `9076087630e461d7643b96e53fc4516ef8e268a11f76f371d8f45787401a9776`。

窄修 `68e1fcf2` 只加显式 `std::string(value)`，其余 3036 份文件未动，源码与实际接口逐字核过。[新源 CI](https://github.com/relic-yuexi/LubanCode/actions/runs/37431764520)复用原分支，旧轮结束并封账后正常快进。它已越过这处编译错误，整轮仍失败；实际范围见本页“当前批”。未添实施 PR，未在本地编译。

## Journal 所有权接线候选

[主场 Journal 合同](sdk-journal-owner.md)先于实现封存。当前先归拢真实 V3 File 账，保旧 JournalWriter 和 File anchor。AppendLease 独持共享状态，原生追加与内存更新共守写门；首次未知先封、再解锁、最后退引用。原生已提交而内存更新抛错，另记 semantic unknown，不改称尚未写入。读句柄只持捕获字节和原生文件锚，不能吊住 Session 或 Writer。

同 ID 恢复在真实 SessionLock 内只捕获一份材料，投影与 continuation 共用它，严核原对象、完整前缀与 EOF。旧 RecoveryView 字符串接口尚多留一份主账字节；原 128MiB 帽管逐份读取，没冒称总驻留上限。SDK 各项 Prepare/restore 尚未全归这处读面，公开 JournalProvider 要等这条线收齐。本阶段不引数据库。

源码 `9093af67` 已闭合独审抓出的两处夹具错误：doctest 消息三元式加括号；一次真实工具调用按 action/attempt 分组，恰核 raw capture 与 formal 两份，恢复和关场后逐原身份、元数据与字节比对。原七案内部验收、三场 SDK/STL 宿主验收、一场私有主账核验留着。独审只算源码通过，尚无远端原生结论。

这批正接编译归属、安装移位、ASan 与同次全量原件。宿主先开场、跑完整回环、Close，再换 Runtime 恢复同一 ID，核零重放，再跑一回；同项目另开一场核历史与执行不串。受控验收账、原 raw/formal 文件随失败也保存，保存不等于通过。公开 SDK 不添内部 Writer ABI，完整 canonical/hash/Prepared chain 仍交实际原生 guard 验证。
