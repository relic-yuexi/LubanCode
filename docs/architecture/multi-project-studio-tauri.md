# 多项目工作台与 Tauri v2 跨平台原生壳架构

本文说明 LubanCode Studio（[`apps/desktop/`](../../apps/desktop/README.md)）的整体架构、Tauri v2 原生壳与守护进程的通信契约、多路复用事件广播、安全边界以及跨平台/移动端部署模型。

相关文档：

- 助理 Web 模式与回环会话门：[`docs/features/assistant-web/README.md`](../features/assistant-web/README.md)
- App Server 协议与 WS 传输层：[`docs/features/app-server/README.md`](../features/app-server/README.md)
- 分布式 Control/Node 远程部署：[`docs/architecture/remote-agent-deployment.md`](./remote-agent-deployment.md)
- 早期极简参考壳（零逻辑直装参考前端）：[`examples/shells/tauri/Cargo.toml`](../../examples/shells/tauri/Cargo.toml)

## 1. 架构定位：双模前端 + 薄原生壳

LubanCode Studio 采用分层解耦设计，不将 Agent 内核编入 GUI 进程：

```mermaid
flowchart LR
    subgraph UI["React Studio 双模前端 (apps/desktop/dist)"]
        MainWin["主窗口 (main)"]
        SubWin["副窗口 (studio-win-N)"]
    end

    subgraph Shell["Tauri v2 Rust 原生壳 (src-tauri)"]
        Cmd["IPC 命令层 (commands.rs)"]
        DM["DaemonManager (daemon.rs)"]
        Tray["系统托盘 / 通知 / 对话框"]
    end

    subgraph Daemon["lubancode assistant 守护进程"]
        HTTP["回环 HTTP (/auth/exchange, /control/open)"]
        WS["WS 端点 (/ws?multiplex=1)"]
        Ctrl["可选内嵌 Control HTTP (LUBANCODE_ASSISTANT_CONTROL_LISTEN)"]
        Sessions["多项目会话 (per-session cwd 隔离)"]
    end

    MainWin -- "invoke / luban://daemon-event" --> Cmd
    SubWin -- "invoke / luban://daemon-event" --> Cmd
    Cmd --> DM
    Cmd --> Tray
    DM -- "1. POST /auth/exchange (一次性 #b=)" --> HTTP
    DM -- "2. Cookie + JSON-RPC / 事件流" --> WS
    DM -. "审批事件 -> 原生通知" .-> Tray
    WS --> Sessions
    Daemon --> Ctrl
```

核心原则：

- **单一事实源的守护进程**：关闭前端窗口不会杀死正在运行的后台任务；原生壳以 `kill_on_drop(false)` 启动或附着 `lubancode assistant --no-open --profile <profile>`。
- **双模前端复用**：前端构建产物位于 `apps/desktop/dist`，Tauri 通过 `tauri.conf.json` 的 `build.frontendDist` 直接加载它；在浏览器场景下也可沿用同一套 UI 代码直连 Web 端口。
- **多窗口同步**：Tauri 壳将守护进程推送的每一条事件和反向请求通过 `app.emit("luban://daemon-event", ...)` 广播给所有打开的 Studio 窗口，副窗口（`open_secondary_window`）通过 URL 查询参数 `index.html?workspace=<encoded>&thread=<encoded>` 定位初始工作区与会话。

## 2. 守护进程生命周期与握手流程

[`DaemonManager`](../../apps/desktop/src-tauri/src/daemon.rs) 负责本机托管与远端连接两种模式，并以单调递增的 `generation` 计数器隔离重连/断开时的异步竞态。

### 2.1 本机模式（`daemon_connect`）

1. **二进制发现**：按顺序查找 `LUBANCODE_BINARY` 环境变量（显式配置且缺失时立即报错，不静默回退）、当前可执行文件同目录的 `lubancode`（Windows 为 `lubancode.exe`），以及系统 `PATH` 中的 `lubancode`。
2. **启动/附着**：执行 `lubancode assistant --no-open --profile <profile>`；若宿主环境未显式设置 `LUBANCODE_ASSISTANT_CONTROL_LISTEN`，则默认注入 `127.0.0.1:0` 以按需启用内嵌 Control HTTP 监听。标准输入/输出置空，stderr 通过异步行读取器持续消费（捕获 bootstrap URL 后转入后台 drain 任务，避免管道写满阻塞或 `EPIPE`）。
3. **bootstrap URL 解析**：同时兼容两类 stderr 输出格式：
   - 新启动实例：单行 `打开地址: http://127.0.0.1:<port>/#b=<hex>`。
   - 已有实例附着（退出码 2）：单行或双行 `它的页面地址:` 后接 `http://127.0.0.1:<port>/#b=<hex>`，并从 `(pid N)` 中提取附着进程 PID。
4. **一次性凭据换 Cookie**：原生壳经 `tokio::net::TcpStream` 向回环端口发送原始 HTTP 请求 `POST /auth/exchange`（`Host: 127.0.0.1:<port>`、`Content-Type: text/plain; charset=utf-8`、请求体为 `#b=` 后的十六进制凭据），校验 `2xx` 响应状态码后，仅在响应头区段大小写不敏感地提取 `Set-Cookie: lubancode_assistant_session=<val>`（遇到空行即停止，防止响应体伪造）。
5. **多路复用 WS 建连与握手**：携带 `Cookie: lubancode_assistant_session=<val>` 连接 `ws://127.0.0.1:<port>/ws?multiplex=1`，随后发送 `initialize`（`{ "clientName": "lubancode-studio-tauri", "clientVersion": "0.1.0" }`）并等待响应，成功后发送 `initialized` 通知。

### 2.2 远端与移动端模式（`daemon_connect_remote`）

- 支持直接传入 `ws://host:port/ws?multiplex=1`（自动规范化缺失的 `/ws?multiplex=1`）及可选 `token`（建连后首帧发送 `{"method":"app_server/auth","params":{"token":...}}`），或传入远端 `bootstrapUrl` 先完成 `/auth/exchange`。
- 默认依赖不启用 OpenSSL，以免引入跨平台编译障碍；在公网使用时建议通过 SSH 隧道、WireGuard/Tailscale 等私有网络承载 `ws://`，或在 [`Cargo.toml`](../../apps/desktop/src-tauri/Cargo.toml) 中显式启用 TLS 特性后接入 `wss://`。

### 2.3 帧分类与 RPC 超时治理

入站文本帧经纯函数 `classify_ws_frame` 分类：

- **RPC 响应**：数值 `id > 0` 且包含 `result` 或 `error` 字段，路由回对应的 `oneshot` 等待者（单次 RPC 默认 30s 超时，断线/重连时立即清理全部悬起等待者并返回错误）。
- **反向请求**：`id == 0` 且包含非空 `method`，作为 `{ "kind": "rpc_request", "id": 0, "method", "params" }` 广播；前端可通过 `daemon_respond(id, result)` 回传答复。
- **事件通知**：无 `id`（或 `id` 为 `null`）且包含非空 `method`，作为 `{ "kind": "rpc_event", "method", "params" }` 广播。

## 3. 多项目会话隔离与 Global Attention Inbox

- **per-session `cwd` 隔离**：多个项目工作区共享同一个 `lubancode assistant` 进程与同一条多路复用 WS 连接，但每场会话绑定独立的工作目录（`cwd`），避免项目间文件读写与命令执行相互污染。
- **全局待办收件箱（Global Attention Inbox）**：后台读取任务通过 `is_approval_event(method)` 识别四类需人工介入的信号：
  - `permission/request`
  - `user/ask`
  - `assistant/approval/request`
  - `remote/approval_requested`
  命中后，原生壳除广播事件给所有窗口外，还会以 best-effort 方式调用 `tauri-plugin-notification` 发出系统级原生通知（在无桌面通知守护进程的无头 Linux 环境下静默降级，不影响主流程）。

## 4. IPC 命令面与系统集成

所有命令集中在 `apps/desktop/src-tauri/src/commands.rs`：

| 命令 | 平台 | 职责 |
| --- | --- | --- |
| `daemon_status` | 全平台 | 返回 `{ connected, mode, url, port, profile, pid, lastError }` |
| `daemon_connect` | 全平台 | 启动或附着本机 `lubancode assistant` 并建连 |
| `daemon_connect_remote` | 全平台 | 连接远端 WS 端点（支持首帧 `app_server/auth` 或 bootstrap 交换） |
| `daemon_disconnect` | 全平台 | 断开当前 WS 连接并清理悬起 RPC |
| `daemon_rpc` | 全平台 | 发送 JSON-RPC 请求（带 30s 超时） |
| `daemon_respond` | 全平台 | 响应服务端反向请求 |
| `pick_project_folder` | 桌面（移动端返回 `null`） | 打开原生目录选择对话框 |
| `open_in_external` | 全平台 | 以白名单无 shell 方式打开外部编辑器/终端/文件管理器 |
| `open_secondary_window` | 桌面 | 新建独立 Studio 副窗口并定位工作区/会话 |

桌面端同时挂载系统托盘（`Show Studio`、`New Window`、`Quit`），通过条件编译 `#[cfg(desktop)]` 与条件依赖隔离，确保移动端构建不含托盘符号。窗口关闭采用标准退出行为，避免在缺乏托盘指示器的 Linux 桌面上导致窗口隐藏后难以找回。

## 5. 安全姿态

- **零 Shell 插值**：`open_in_external` 通过 `resolve_external_command` 严格限制 `target` 为 `vscode`、`cursor`、`zed`、`terminal`、`file_manager` 五项白名单，拒绝 NUL 字节与不存在或非目录的路径，直接通过 `std::process::Command::new(program).args(...)` 启动进程（Linux 终端通过 `.current_dir(path)` 设定工作目录），绝不经过 `sh`/`bash`/`cmd.exe`/`powershell`。
- **严格 CSP**：[`tauri.conf.json`](../../apps/desktop/src-tauri/tauri.conf.json) 限制 `default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' http://127.0.0.1:* http://localhost:* data:; connect-src 'self' ws://127.0.0.1:* ws://localhost:*`，阻断任意外部脚本加载与非回环出站连接。
- **最小 Capability**：`capabilities/default.json` 仅授予 `core:default`、`dialog:allow-open` 与通知所需权限，不开通任意文件系统或 shell 插件。
- **凭据不落盘不回显**：一次性 bootstrap 凭据、会话 Cookie 与远端 `auth_token` 仅在内存中用于握手，不写入日志、错误文本或 `DaemonStatus`。
- **回环主机校验配合**：`/auth/exchange` 显式发送 `Host: 127.0.0.1:<port>`，与守护进程侧 DNS rebinding 防护（`LocalWebServer::HostIsLocalLoopback`）保持一致。

## 6. 跨平台与移动端构建说明

- **共用 Crate 结构**：`Cargo.toml` 使用 `[lib] name = "lubancode_studio_lib"` 与 `crate-type = ["staticlib", "cdylib", "rlib"]`，`lib.rs` 的 `run()` 标注 `#[cfg_attr(mobile, tauri::mobile_entry_point)]`。
- **桌面端依赖隔离**：`tray-icon` 仅在 `[target.'cfg(not(any(target_os = "android", target_os = "ios")))'.dependencies]` 中启用。
- **常用验证命令**：
  - 图标生成：`node apps/desktop/src-tauri/icons/make_icons.js`
  - 单元测试：`cargo test --manifest-path apps/desktop/src-tauri/Cargo.toml --lib`
  - 编译检查：`cargo check --manifest-path apps/desktop/src-tauri/Cargo.toml`
  - 文档校验：`bash scripts/check_docs.sh`
- **平台差异**：
  - **Linux**：需 `webkit2gtk-4.1`、`gtk3`、`libayatana-appindicator3`（托盘不可用时自动降级并打印提示）。
  - **macOS**：`file_manager` 调用 `open`，`terminal` 调用 `open -a Terminal <path>`，可通过 `tauri build` 生成 `.app`/`.dmg`。
  - **Windows**：`file_manager` 调用 `explorer`，`terminal` 调用 `wt -d <path>`，发布包已配置 NSIS 安装器（`currentUser` 模式、简中/英文）。
  - **iOS / Android**：通过 Tauri v2 CLI 初始化移动工程后复用 `lubancode_studio_lib`，运行期通过 `daemon_connect_remote` 连接远端 LubanCode 实例。
