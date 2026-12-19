# LubanCode Studio (`apps/desktop`)

`apps/desktop` 是 LubanCode 的跨平台多项目工作台（Studio），采用 **Tauri v2 原生壳 + React 双模前端** 架构：

- **原生桌面/移动端壳**（`src-tauri/`）：基于 Tauri v2 + Rust，负责托管本机 `lubancode assistant` 守护进程生命周期、执行回环一次性 bootstrap 交换、维护多路复用 WebSocket（`ws://127.0.0.1:<port>/ws?multiplex=1`）JSON-RPC 通道、桥接系统托盘、原生文件夹选择器、外部编辑器/终端启动、系统通知与多窗口支持。
- **双模前端**（`src/`，构建输出到 `dist/`）：同一套 React 界面既可在 Tauri 原生壳内通过 `invoke(...)` 与 `luban://daemon-event` 通信，也可作为普通浏览器客户端直连助理 Web 服务。

详细架构设计与安全模型见 [`docs/architecture/multi-project-studio-tauri.md`](../../docs/architecture/multi-project-studio-tauri.md)。

## 目录结构

- `src-tauri/Cargo.toml`：Crate 定义（`lubancode-studio`，`[lib]` 支持 `staticlib`/`cdylib`/`rlib` 以同时适配桌面端与移动端）。
- `src-tauri/tauri.conf.json`：窗口配置、严格 CSP、应用标识（`dev.lubancode.studio`）与图标清单。
- `src-tauri/capabilities/default.json`：最小权限集（`core:default`、`dialog:allow-open`、`notification:*`）。
- `src-tauri/icons/`：纯 Node 零依赖图标生成器 `make_icons.js` 及生成产物（`32x32.png`、`128x128.png`、`128x128@2x.png`、`icon.png`、`icon.ico`）。
- `src-tauri/src/daemon.rs`：`DaemonManager`、bootstrap URL 解析、`/auth/exchange` 会话 Cookie 交换、多路复用 WS 读写任务、审批事件系统通知与协议单元测试。
- `src-tauri/src/commands.rs`：IPC 命令（`daemon_*`、`pick_project_folder`、`open_in_external`、`open_secondary_window`）。
- `src-tauri/src/lib.rs`：共享应用入口（含 `#[cfg_attr(mobile, tauri::mobile_entry_point)]` 与桌面端系统托盘）。
- `src-tauri/src/main.rs`：桌面端薄入口，调用 `lubancode_studio_lib::run()`。

## 图标重新生成

```bash
node apps/desktop/src-tauri/icons/make_icons.js
```

## 开发与验证

### 环境准备

- Rust 1.77.2+ / Cargo
- Node.js 20+
- Linux 额外系统依赖：`libwebkit2gtk-4.1-dev`、`libgtk-3-dev`、`libayatana-appindicator3-dev`、`librsvg2-dev`

### 常用命令

```bash
# 运行前端开发/构建（具体脚本见 apps/desktop/package.json）
npm --prefix apps/desktop run build

# 运行 Rust 原生壳单元测试
cargo test --manifest-path apps/desktop/src-tauri/Cargo.toml --lib

# 类型与编译检查
cargo check --manifest-path apps/desktop/src-tauri/Cargo.toml

# 指向自定义 lubancode 可执行文件
LUBANCODE_BINARY=/path/to/lubancode cargo run --manifest-path apps/desktop/src-tauri/Cargo.toml
```

### 跨平台与移动端说明

- **桌面端（Linux / macOS / Windows）**：启用 `tauri` 的 `tray-icon` feature（通过目标平台条件依赖隔离），支持系统托盘（Show Studio / New Window / Quit）、原生目录选择和多窗口（`open_secondary_window`）。
- **移动端（iOS / Android）**：同一 `lubancode_studio_lib` crate 通过 `staticlib` / `cdylib` 与 `#[cfg_attr(mobile, tauri::mobile_entry_point)]` 导出入口，自动裁剪托盘与桌面窗口能力，通过 `daemon_connect_remote` 连接远端 `ws://`（经 SSH 隧道或 VPN）实例。
- **TLS 说明**：当前壳默认使用无 OpenSSL 依赖的 `tokio-tungstenite` 配置，直接支持 `ws://`；如需在公网直连 `wss://`，请按部署需求在 `Cargo.toml` 中开启 `rustls` 或 `native-tls` 特性。
