use std::collections::HashMap;
use std::path::PathBuf;
use std::process::Stdio;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::Duration;

use futures_util::{SinkExt, StreamExt};
use serde::Serialize;
use serde_json::{json, Value};
use tauri::{AppHandle, Emitter};
use tauri_plugin_notification::NotificationExt;
use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};
use tokio::net::TcpStream;
use tokio::process::Command;
use tokio::sync::{mpsc, oneshot, Mutex};
use tokio::task::JoinHandle;
use tokio::time::timeout;
use tokio_tungstenite::connect_async;
use tokio_tungstenite::tungstenite::client::IntoClientRequest;
use tokio_tungstenite::tungstenite::http::HeaderValue;
use tokio_tungstenite::tungstenite::Message;

pub const DAEMON_EVENT_NAME: &str = "luban://daemon-event";
pub const SESSION_COOKIE_NAME: &str = "lubancode_assistant_session";

const BOOTSTRAP_TIMEOUT: Duration = Duration::from_secs(20);
const HTTP_EXCHANGE_TIMEOUT: Duration = Duration::from_secs(10);
const WS_CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
const RPC_TIMEOUT: Duration = Duration::from_secs(30);
const MAX_HTTP_RESPONSE_BYTES: usize = 64 * 1024;

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct DaemonStatus {
    pub connected: bool,
    pub mode: String,
    pub url: Option<String>,
    pub port: Option<u16>,
    pub profile: Option<String>,
    pub pid: Option<u32>,
    pub last_error: Option<String>,
}

impl Default for DaemonStatus {
    fn default() -> Self {
        Self {
            connected: false,
            mode: "disconnected".to_string(),
            url: None,
            port: None,
            profile: None,
            pid: None,
            last_error: None,
        }
    }
}

#[derive(Debug, Clone, PartialEq)]
pub enum WsFrameKind {
    Response {
        id: u64,
        value: Value,
    },
    Request {
        id: u64,
        method: String,
        params: Value,
    },
    Event {
        method: String,
        params: Value,
    },
    Unknown,
}

/// Parse a single stderr line emitted by `lubancode assistant` containing
/// `打开地址:` or `它的页面地址:` followed by `http://127.0.0.1:<port>/#b=<hex>`.
pub fn parse_bootstrap_url(line: &str) -> Option<String> {
    let markers = ["打开地址:", "它的页面地址:"];
    for marker in markers {
        if let Some(pos) = line.find(marker) {
            let tail = line[pos + marker.len()..].trim();
            if let Some(url) = extract_loopback_bootstrap_url(tail) {
                return Some(url);
            }
        }
    }
    None
}

fn is_bootstrap_header_line(line: &str) -> bool {
    let trimmed = line.trim();
    trimmed.ends_with("打开地址:") || trimmed.ends_with("它的页面地址:")
}

fn extract_loopback_bootstrap_url(candidate: &str) -> Option<String> {
    let token = candidate.split_whitespace().next()?;
    let rest = token.strip_prefix("http://127.0.0.1:")?;
    let (port_str, after_port) = rest.split_once("/#b=")?;
    let port: u16 = port_str.parse().ok()?;
    if port == 0 {
        return None;
    }
    if after_port.is_empty() || !after_port.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    Some(format!("http://127.0.0.1:{port}/#b={after_port}"))
}

/// Parse `(host, port, fragment)` from a bootstrap URL such as
/// `http://127.0.0.1:45678/#b=<token>`.
pub fn parse_host_port_and_fragment(bootstrap_url: &str) -> Result<(String, u16, String), String> {
    let trimmed = bootstrap_url.trim();
    let without_scheme = trimmed
        .strip_prefix("http://")
        .ok_or_else(|| "bootstrap URL must start with http://".to_string())?;
    let (authority_and_path, fragment) = without_scheme
        .split_once('#')
        .ok_or_else(|| "bootstrap URL is missing #b= fragment".to_string())?;
    let token = fragment
        .strip_prefix("b=")
        .ok_or_else(|| "bootstrap URL fragment must start with b=".to_string())?;
    if token.is_empty() || token.len() > 256 || !token.bytes().all(|b| b.is_ascii_hexdigit()) {
        return Err("bootstrap URL token must be non-empty hex".to_string());
    }
    let authority = authority_and_path
        .split(['/', '?'])
        .next()
        .unwrap_or_default();
    let (host, port_str) = if let Some(ipv6) = authority.strip_prefix('[') {
        let (addr, rest) = ipv6
            .split_once(']')
            .ok_or_else(|| "invalid IPv6 host in bootstrap URL".to_string())?;
        let port_str = rest
            .strip_prefix(':')
            .ok_or_else(|| "missing port in bootstrap URL".to_string())?;
        (addr.to_string(), port_str)
    } else {
        let (addr, port_str) = authority
            .rsplit_once(':')
            .ok_or_else(|| "missing host:port in bootstrap URL".to_string())?;
        (addr.to_string(), port_str)
    };
    if host.is_empty() || host.bytes().any(|b| b.is_ascii_whitespace() || b == b'@') {
        return Err("invalid host in bootstrap URL".to_string());
    }
    let port: u16 = port_str
        .parse()
        .map_err(|_| "invalid port in bootstrap URL".to_string())?;
    if port == 0 {
        return Err("port in bootstrap URL must be non-zero".to_string());
    }
    Ok((host, port, token.to_string()))
}

/// Extract `lubancode_assistant_session=<val>` from an HTTP response's `Set-Cookie` headers.
pub fn extract_session_cookie(http_response: &str) -> Option<String> {
    let prefix = format!("{SESSION_COOKIE_NAME}=");
    for line in http_response.split('\n') {
        let line = line.trim_end_matches('\r');
        if line.is_empty() {
            // Stop at header/body boundary so body text can never spoof a cookie.
            break;
        }
        let Some((name, value)) = line.split_once(':') else {
            continue;
        };
        if !name.trim().eq_ignore_ascii_case("set-cookie") {
            continue;
        }
        for part in value.split(';') {
            let trimmed = part.trim();
            if let Some(cookie_val) = trimmed.strip_prefix(&prefix) {
                if !cookie_val.is_empty() {
                    return Some(cookie_val.to_string());
                }
            }
        }
    }
    None
}

/// Classify an inbound WebSocket JSON text frame into response, reverse request, or event.
pub fn classify_ws_frame(text: &str) -> WsFrameKind {
    let Ok(value) = serde_json::from_str::<Value>(text) else {
        return WsFrameKind::Unknown;
    };
    let Some(obj) = value.as_object() else {
        return WsFrameKind::Unknown;
    };
    let id_opt = obj.get("id");
    let method_opt = obj
        .get("method")
        .and_then(|v| v.as_str())
        .filter(|s| !s.is_empty());
    let has_result_or_error = obj.contains_key("result") || obj.contains_key("error");

    match id_opt {
        Some(id_val) if id_val.is_u64() => {
            let id = id_val.as_u64().unwrap_or(0);
            if id > 0 && has_result_or_error {
                WsFrameKind::Response { id, value }
            } else if id == 0 {
                if let Some(method) = method_opt {
                    let params = obj.get("params").cloned().unwrap_or(Value::Null);
                    WsFrameKind::Request {
                        id: 0,
                        method: method.to_string(),
                        params,
                    }
                } else {
                    WsFrameKind::Unknown
                }
            } else {
                WsFrameKind::Unknown
            }
        }
        None | Some(Value::Null) => {
            if let Some(method) = method_opt {
                let params = obj.get("params").cloned().unwrap_or(Value::Null);
                WsFrameKind::Event {
                    method: method.to_string(),
                    params,
                }
            } else {
                WsFrameKind::Unknown
            }
        }
        _ => WsFrameKind::Unknown,
    }
}

/// Return true if a daemon event/request method represents an approval or user question.
pub fn is_approval_event(method: &str) -> bool {
    matches!(
        method,
        "permission/request" | "user/ask" | "assistant/approval/request" | "remote/approval_requested"
    )
}

fn normalize_ws_url(raw: &str) -> Result<(String, Option<u16>), String> {
    let trimmed = raw.trim();
    if trimmed.starts_with("wss://") {
        return Err(
            "wss:// requires TLS support, which is not enabled in this build; use ws:// over loopback, SSH tunnel, or VPN"
                .to_string(),
        );
    }
    let after_scheme = trimmed
        .strip_prefix("ws://")
        .ok_or_else(|| "remote WebSocket URL must start with ws://".to_string())?;
    let (authority, path_and_query) = match after_scheme.find('/') {
        Some(idx) => (&after_scheme[..idx], &after_scheme[idx..]),
        None => match after_scheme.find('?') {
            Some(idx) => (&after_scheme[..idx], &after_scheme[idx..]),
            None => (after_scheme, ""),
        },
    };
    if authority.is_empty() || authority.bytes().any(|b| b.is_ascii_whitespace()) {
        return Err("invalid host in remote WebSocket URL".to_string());
    }
    let port = if let Some(ipv6) = authority.strip_prefix('[') {
        ipv6.split_once(']')
            .and_then(|(_, rest)| rest.strip_prefix(':'))
            .and_then(|p| p.parse::<u16>().ok())
    } else {
        authority
            .rsplit_once(':')
            .and_then(|(_, p)| p.parse::<u16>().ok())
    };

    let normalized = if path_and_query.is_empty() {
        format!("ws://{authority}/ws?multiplex=1")
    } else if path_and_query == "/" {
        format!("ws://{authority}/ws?multiplex=1")
    } else if path_and_query.contains("multiplex=") {
        format!("ws://{authority}{path_and_query}")
    } else if path_and_query.contains('?') {
        format!("ws://{authority}{path_and_query}&multiplex=1")
    } else if path_and_query.starts_with('/') {
        format!("ws://{authority}{path_and_query}?multiplex=1")
    } else {
        format!("ws://{authority}/ws{path_and_query}&multiplex=1")
    };
    Ok((normalized, port))
}

fn parse_attach_pid(line: &str) -> Option<u32> {
    let marker = "(pid ";
    let start = line.find(marker)? + marker.len();
    let tail = &line[start..];
    let digits: String = tail.chars().take_while(|c| c.is_ascii_digit()).collect();
    digits.parse::<u32>().ok()
}

fn format_host_header(host: &str, port: u16) -> String {
    if host.contains(':') {
        format!("[{host}]:{port}")
    } else {
        format!("{host}:{port}")
    }
}

fn parse_http_status_code(http_response: &str) -> Option<u16> {
    let first_line = http_response.lines().next()?;
    let mut parts = first_line.split_whitespace();
    let _version = parts.next()?;
    parts.next()?.parse::<u16>().ok()
}

async fn exchange_bootstrap_cookie(host: &str, port: u16, token: &str) -> Result<String, String> {
    let addr = format_host_header(host, port);
    let mut stream = timeout(HTTP_EXCHANGE_TIMEOUT, TcpStream::connect(addr.as_str()))
        .await
        .map_err(|_| format!("timed out connecting to {addr} for auth exchange"))?
        .map_err(|e| format!("failed to connect to {addr} for auth exchange: {e}"))?;

    let request = format!(
        "POST /auth/exchange HTTP/1.1\r\nHost: {addr}\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
        token.len(),
        token
    );
    timeout(HTTP_EXCHANGE_TIMEOUT, stream.write_all(request.as_bytes()))
        .await
        .map_err(|_| "timed out sending /auth/exchange request".to_string())?
        .map_err(|e| format!("failed to send /auth/exchange request: {e}"))?;

    let mut response = Vec::with_capacity(1024);
    let mut chunk = [0u8; 1024];
    loop {
        let n = timeout(HTTP_EXCHANGE_TIMEOUT, stream.read(&mut chunk))
            .await
            .map_err(|_| "timed out reading /auth/exchange response".to_string())?
            .map_err(|e| format!("failed to read /auth/exchange response: {e}"))?;
        if n == 0 {
            break;
        }
        response.extend_from_slice(&chunk[..n]);
        if response.len() > MAX_HTTP_RESPONSE_BYTES {
            return Err("/auth/exchange response exceeded size limit".to_string());
        }
        if response.windows(4).any(|w| w == b"\r\n\r\n") {
            break;
        }
    }

    let text = String::from_utf8_lossy(&response);
    let status = parse_http_status_code(&text)
        .ok_or_else(|| "invalid HTTP response from /auth/exchange".to_string())?;
    if !(200..300).contains(&status) {
        return Err(format!("/auth/exchange rejected bootstrap token (HTTP {status})"));
    }
    extract_session_cookie(&text)
        .ok_or_else(|| format!("/auth/exchange succeeded (HTTP {status}) without {SESSION_COOKIE_NAME} cookie"))
}

fn find_lubancode_binary() -> Result<PathBuf, String> {
    if let Some(env_bin) = std::env::var_os("LUBANCODE_BINARY") {
        if !env_bin.is_empty() {
            let candidate = PathBuf::from(env_bin);
            if candidate.is_file() {
                return Ok(candidate);
            }
            return Err(format!(
                "LUBANCODE_BINARY points to a missing file: {}",
                candidate.display()
            ));
        }
    }

    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let bin_name = if cfg!(windows) {
                "lubancode.exe"
            } else {
                "lubancode"
            };
            let sibling = dir.join(bin_name);
            if sibling.is_file() {
                return Ok(sibling);
            }
        }
    }

    Ok(PathBuf::from(if cfg!(windows) {
        "lubancode.exe"
    } else {
        "lubancode"
    }))
}

fn format_rpc_error(value: &Value) -> String {
    if let Some(err) = value.get("error") {
        let code = err.get("code").and_then(|v| v.as_i64());
        let msg = err
            .get("message")
            .and_then(|v| v.as_str())
            .unwrap_or("RPC error");
        if let Some(c) = code {
            return format!("{msg} (code {c})");
        }
        return msg.to_string();
    }
    "unknown RPC error".to_string()
}

fn approval_notification_copy(method: &str, params: &Value) -> (String, String) {
    match method {
        "permission/request" => {
            let tool = params
                .get("tool")
                .and_then(|v| v.as_str())
                .unwrap_or("tool");
            let reason = params.get("reason").and_then(|v| v.as_str()).unwrap_or("");
            let body = if reason.is_empty() {
                format!("Approval requested for {tool}")
            } else {
                format!("{tool}: {reason}")
            };
            ("LubanCode Approval Required".to_string(), body)
        }
        "user/ask" => {
            let header = params
                .get("header")
                .and_then(|v| v.as_str())
                .unwrap_or("Input Required");
            let question = params
                .get("question")
                .and_then(|v| v.as_str())
                .unwrap_or("LubanCode needs your response.");
            (format!("LubanCode: {header}"), question.to_string())
        }
        "assistant/approval/request" => (
            "LubanCode Assistant Approval".to_string(),
            "A background task is waiting for approval.".to_string(),
        ),
        "remote/approval_requested" => (
            "LubanCode Remote Approval".to_string(),
            "A remote node session is waiting for approval.".to_string(),
        ),
        _ => ("LubanCode".to_string(), method.to_string()),
    }
}

struct ActiveConnection {
    tx: mpsc::UnboundedSender<String>,
    reader_task: JoinHandle<()>,
    writer_task: JoinHandle<()>,
}

struct DaemonInner {
    status: DaemonStatus,
    generation: u64,
    connection: Option<ActiveConnection>,
}

pub struct DaemonManager {
    inner: Mutex<DaemonInner>,
    pending: Arc<Mutex<HashMap<u64, oneshot::Sender<Result<Value, String>>>>>,
    next_id: AtomicU64,
}

impl Default for DaemonManager {
    fn default() -> Self {
        Self::new()
    }
}

impl DaemonManager {
    pub fn new() -> Self {
        Self {
            inner: Mutex::new(DaemonInner {
                status: DaemonStatus::default(),
                generation: 0,
                connection: None,
            }),
            pending: Arc::new(Mutex::new(HashMap::new())),
            next_id: AtomicU64::new(1),
        }
    }

    pub async fn status(&self) -> DaemonStatus {
        self.inner.lock().await.status.clone()
    }

    fn emit_status(app: &AppHandle, status: &DaemonStatus) {
        let _ = app.emit(
            DAEMON_EVENT_NAME,
            json!({
                "kind": "daemon_status",
                "status": status,
            }),
        );
    }

    async fn clear_pending_with_error(
        pending: &Arc<Mutex<HashMap<u64, oneshot::Sender<Result<Value, String>>>>>,
        reason: &str,
    ) {
        let mut map = pending.lock().await;
        for (_, waiter) in map.drain() {
            let _ = waiter.send(Err(reason.to_string()));
        }
    }

    async fn set_last_error(&self, app: &AppHandle, error: String) {
        let status = {
            let mut inner = self.inner.lock().await;
            inner.status.last_error = Some(error);
            inner.status.clone()
        };
        Self::emit_status(app, &status);
    }

    pub async fn disconnect(&self, app: &AppHandle) -> DaemonStatus {
        let old_conn = {
            let mut inner = self.inner.lock().await;
            inner.generation = inner.generation.wrapping_add(1);
            inner.status = DaemonStatus::default();
            inner.connection.take()
        };
        if let Some(conn) = old_conn {
            drop(conn.tx);
            conn.reader_task.abort();
            conn.writer_task.abort();
        }
        Self::clear_pending_with_error(&self.pending, "daemon disconnected").await;
        let status = self.status().await;
        Self::emit_status(app, &status);
        status
    }

    pub async fn connect_local(
        self: &Arc<Self>,
        app: &AppHandle,
        profile: Option<String>,
    ) -> Result<DaemonStatus, String> {
        let profile = profile
            .map(|p| p.trim().to_string())
            .filter(|p| !p.is_empty())
            .unwrap_or_else(|| "default".to_string());
        if profile.bytes().any(|b| b == 0 || b < 0x20) {
            return Err("invalid profile name".to_string());
        }

        let _ = self.disconnect(app).await;

        let binary = match find_lubancode_binary() {
            Ok(b) => b,
            Err(err) => {
                self.set_last_error(app, err.clone()).await;
                return Err(err);
            }
        };

        let mut cmd = Command::new(&binary);
        cmd.args(["assistant", "--no-open", "--profile", &profile])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .kill_on_drop(false);
        if std::env::var_os("LUBANCODE_ASSISTANT_CONTROL_LISTEN").is_none() {
            cmd.env("LUBANCODE_ASSISTANT_CONTROL_LISTEN", "127.0.0.1:0");
        }

        let mut child = match cmd.spawn() {
            Ok(child) => child,
            Err(err) => {
                let msg = format!("failed to spawn {}: {err}", binary.display());
                self.set_last_error(app, msg.clone()).await;
                return Err(msg);
            }
        };
        let spawned_pid = child.id();

        let stderr = match child.stderr.take() {
            Some(s) => s,
            None => {
                let msg = "failed to capture stderr from lubancode assistant".to_string();
                self.set_last_error(app, msg.clone()).await;
                return Err(msg);
            }
        };

        let mut lines = BufReader::new(stderr).lines();
        let mut bootstrap_url: Option<String> = None;
        let mut attached_pid: Option<u32> = None;
        let mut expecting_url_line = false;

        let read_result = timeout(BOOTSTRAP_TIMEOUT, async {
            while let Ok(Some(line)) = lines.next_line().await {
                if attached_pid.is_none() {
                    if let Some(pid) = parse_attach_pid(&line) {
                        attached_pid = Some(pid);
                    }
                }
                if let Some(url) = parse_bootstrap_url(&line) {
                    bootstrap_url = Some(url);
                    break;
                }
                if expecting_url_line {
                    if let Some(url) = extract_loopback_bootstrap_url(line.trim()) {
                        bootstrap_url = Some(url);
                        break;
                    }
                    expecting_url_line = false;
                }
                if is_bootstrap_header_line(&line) {
                    expecting_url_line = true;
                }
            }
        })
        .await;

        // Keep draining stderr in the background so the detached daemon never blocks on a full pipe.
        tokio::spawn(async move {
            while let Ok(Some(_)) = lines.next_line().await {}
        });

        // Reap the spawned process when it eventually exits (kill_on_drop is false, so it survives app exit).
        tokio::spawn(async move {
            let _ = child.wait().await;
        });

        if read_result.is_err() {
            let msg = "timed out waiting for lubancode assistant bootstrap URL".to_string();
            self.set_last_error(app, msg.clone()).await;
            return Err(msg);
        }

        let Some(bootstrap_url) = bootstrap_url else {
            let msg = "lubancode assistant exited before printing a bootstrap URL".to_string();
            self.set_last_error(app, msg.clone()).await;
            return Err(msg);
        };

        let (host, port, token) = match parse_host_port_and_fragment(&bootstrap_url) {
            Ok(parts) => parts,
            Err(err) => {
                self.set_last_error(app, err.clone()).await;
                return Err(err);
            }
        };

        let cookie = match exchange_bootstrap_cookie(&host, port, &token).await {
            Ok(c) => c,
            Err(err) => {
                self.set_last_error(app, err.clone()).await;
                return Err(err);
            }
        };

        let ws_url = format!("ws://{}/ws?multiplex=1", format_host_header(&host, port));
        let pid = attached_pid.or(spawned_pid);
        self.establish_ws(
            app,
            "local".to_string(),
            ws_url,
            Some(port),
            Some(profile),
            pid,
            Some(cookie),
            None,
        )
        .await
    }

    pub async fn connect_remote(
        self: &Arc<Self>,
        app: &AppHandle,
        url: Option<String>,
        token: Option<String>,
        bootstrap_url: Option<String>,
    ) -> Result<DaemonStatus, String> {
        let _ = self.disconnect(app).await;

        let trimmed_bootstrap = bootstrap_url
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty());
        let trimmed_url = url.map(|s| s.trim().to_string()).filter(|s| !s.is_empty());
        let auth_token = token.map(|s| s.trim().to_string()).filter(|s| !s.is_empty());

        let (ws_url, port, cookie) = if let Some(b_url) = trimmed_bootstrap {
            let (host, b_port, secret) = match parse_host_port_and_fragment(&b_url) {
                Ok(parts) => parts,
                Err(err) => {
                    self.set_last_error(app, err.clone()).await;
                    return Err(err);
                }
            };
            let cookie = match exchange_bootstrap_cookie(&host, b_port, &secret).await {
                Ok(c) => c,
                Err(err) => {
                    self.set_last_error(app, err.clone()).await;
                    return Err(err);
                }
            };
            let target_ws = if let Some(raw) = trimmed_url {
                match normalize_ws_url(&raw) {
                    Ok((u, p)) => (u, p.or(Some(b_port))),
                    Err(err) => {
                        self.set_last_error(app, err.clone()).await;
                        return Err(err);
                    }
                }
            } else {
                (
                    format!("ws://{}/ws?multiplex=1", format_host_header(&host, b_port)),
                    Some(b_port),
                )
            };
            (target_ws.0, target_ws.1, Some(cookie))
        } else if let Some(raw) = trimmed_url {
            match normalize_ws_url(&raw) {
                Ok((u, p)) => (u, p, None),
                Err(err) => {
                    self.set_last_error(app, err.clone()).await;
                    return Err(err);
                }
            }
        } else {
            let msg = "connect_remote requires either a ws:// url or a bootstrapUrl".to_string();
            self.set_last_error(app, msg.clone()).await;
            return Err(msg);
        };

        self.establish_ws(
            app,
            "remote".to_string(),
            ws_url,
            port,
            None,
            None,
            cookie,
            auth_token,
        )
        .await
    }

    #[allow(clippy::too_many_arguments)]
    async fn establish_ws(
        self: &Arc<Self>,
        app: &AppHandle,
        mode: String,
        ws_url: String,
        port: Option<u16>,
        profile: Option<String>,
        pid: Option<u32>,
        session_cookie: Option<String>,
        auth_token: Option<String>,
    ) -> Result<DaemonStatus, String> {
        let mut request = match ws_url.as_str().into_client_request() {
            Ok(req) => req,
            Err(err) => {
                let msg = format!("invalid WebSocket URL: {err}");
                self.set_last_error(app, msg.clone()).await;
                return Err(msg);
            }
        };

        if let Some(cookie) = session_cookie {
            let header_text = format!("{SESSION_COOKIE_NAME}={cookie}");
            let header_val = HeaderValue::from_str(&header_text)
                .map_err(|_| "invalid session cookie header".to_string())?;
            request.headers_mut().insert("Cookie", header_val);
        }

        let (ws_stream, _) = match timeout(WS_CONNECT_TIMEOUT, connect_async(request)).await {
            Ok(Ok(pair)) => pair,
            Ok(Err(err)) => {
                let msg = format!("WebSocket connection failed: {err}");
                self.set_last_error(app, msg.clone()).await;
                return Err(msg);
            }
            Err(_) => {
                let msg = "timed out connecting to WebSocket endpoint".to_string();
                self.set_last_error(app, msg.clone()).await;
                return Err(msg);
            }
        };

        let (mut ws_sink, mut ws_source) = ws_stream.split();
        if let Some(token) = auth_token {
            let auth_frame = json!({
                "method": "app_server/auth",
                "params": { "token": token }
            });
            if let Err(err) = ws_sink.send(Message::Text(auth_frame.to_string())).await {
                let msg = format!("failed to send app_server/auth frame: {err}");
                self.set_last_error(app, msg.clone()).await;
                return Err(msg);
            }
        }

        let (tx, mut rx) = mpsc::unbounded_channel::<String>();
        let generation = {
            let mut inner = self.inner.lock().await;
            inner.generation = inner.generation.wrapping_add(1);
            inner.generation
        };

        let writer_task = tokio::spawn(async move {
            while let Some(text) = rx.recv().await {
                if ws_sink.send(Message::Text(text)).await.is_err() {
                    break;
                }
            }
            let _ = ws_sink.send(Message::Close(None)).await;
        });

        let pending = Arc::clone(&self.pending);
        let manager = Arc::clone(self);
        let app_for_task = app.clone();
        let reader_task = tokio::spawn(async move {
            let mut disconnect_reason = "WebSocket stream closed".to_string();
            while let Some(msg_result) = ws_source.next().await {
                match msg_result {
                    Ok(Message::Text(text)) => {
                        match classify_ws_frame(&text) {
                            WsFrameKind::Response { id, value } => {
                                let waiter = pending.lock().await.remove(&id);
                                if let Some(tx) = waiter {
                                    if value.get("error").is_some_and(|e| !e.is_null()) {
                                        let _ = tx.send(Err(format_rpc_error(&value)));
                                    } else {
                                        let result =
                                            value.get("result").cloned().unwrap_or(Value::Null);
                                        let _ = tx.send(Ok(result));
                                    }
                                }
                            }
                            WsFrameKind::Request { id, method, params } => {
                                if is_approval_event(&method) {
                                    let (title, body) = approval_notification_copy(&method, &params);
                                    let _ = app_for_task
                                        .notification()
                                        .builder()
                                        .title(title)
                                        .body(body)
                                        .show();
                                }
                                let _ = app_for_task.emit(
                                    DAEMON_EVENT_NAME,
                                    json!({
                                        "kind": "rpc_request",
                                        "id": id,
                                        "method": method,
                                        "params": params,
                                    }),
                                );
                            }
                            WsFrameKind::Event { method, params } => {
                                if is_approval_event(&method) {
                                    let (title, body) = approval_notification_copy(&method, &params);
                                    let _ = app_for_task
                                        .notification()
                                        .builder()
                                        .title(title)
                                        .body(body)
                                        .show();
                                }
                                let _ = app_for_task.emit(
                                    DAEMON_EVENT_NAME,
                                    json!({
                                        "kind": "rpc_event",
                                        "method": method,
                                        "params": params,
                                    }),
                                );
                            }
                            WsFrameKind::Unknown => {}
                        }
                    }
                    Ok(Message::Close(_)) => break,
                    Ok(_) => {}
                    Err(err) => {
                        disconnect_reason = format!("WebSocket read error: {err}");
                        break;
                    }
                }
            }

            let status_to_emit = {
                let mut inner = manager.inner.lock().await;
                if inner.generation != generation {
                    return;
                }
                inner.connection = None;
                inner.status.connected = false;
                inner.status.last_error = Some(disconnect_reason.clone());
                inner.status.clone()
            };
            Self::clear_pending_with_error(&pending, &disconnect_reason).await;
            Self::emit_status(&app_for_task, &status_to_emit);
        });

        {
            let mut inner = self.inner.lock().await;
            inner.connection = Some(ActiveConnection {
                tx,
                reader_task,
                writer_task,
            });
            inner.status = DaemonStatus {
                connected: true,
                mode,
                url: Some(ws_url),
                port,
                profile,
                pid,
                last_error: None,
            };
        }

        if let Err(err) = self
            .rpc(
                "initialize",
                json!({
                    "clientName": "lubancode-studio-tauri",
                    "clientVersion": env!("CARGO_PKG_VERSION"),
                }),
            )
            .await
        {
            let _ = self.disconnect(app).await;
            let msg = format!("daemon initialize handshake failed: {err}");
            self.set_last_error(app, msg.clone()).await;
            return Err(msg);
        }

        let _ = self.notify("initialized", json!({})).await;

        let status = self.status().await;
        Self::emit_status(app, &status);
        Ok(status)
    }

    async fn send_raw(&self, payload: String) -> Result<(), String> {
        let tx = {
            let inner = self.inner.lock().await;
            inner
                .connection
                .as_ref()
                .map(|c| c.tx.clone())
                .ok_or_else(|| "daemon is not connected".to_string())?
        };
        tx.send(payload)
            .map_err(|_| "daemon WebSocket channel is closed".to_string())
    }

    pub async fn notify(&self, method: &str, params: Value) -> Result<(), String> {
        let frame = json!({
            "method": method,
            "params": params,
        });
        self.send_raw(frame.to_string()).await
    }

    pub async fn rpc(&self, method: &str, params: Value) -> Result<Value, String> {
        let id = self.next_id.fetch_add(1, Ordering::Relaxed);
        let (tx, rx) = oneshot::channel();
        self.pending.lock().await.insert(id, tx);

        let frame = json!({
            "id": id,
            "method": method,
            "params": params,
        });
        if let Err(err) = self.send_raw(frame.to_string()).await {
            self.pending.lock().await.remove(&id);
            return Err(err);
        }

        match timeout(RPC_TIMEOUT, rx).await {
            Ok(Ok(result)) => result,
            Ok(Err(_)) => Err("daemon RPC response channel dropped".to_string()),
            Err(_) => {
                self.pending.lock().await.remove(&id);
                Err(format!("RPC '{method}' timed out after {}s", RPC_TIMEOUT.as_secs()))
            }
        }
    }

    pub async fn respond(&self, id: u64, result: Value) -> Result<(), String> {
        let frame = json!({
            "id": id,
            "result": result,
        });
        self.send_raw(frame.to_string()).await
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_bootstrap_url_from_startup_and_attach_lines() {
        let startup = "  打开地址: http://127.0.0.1:41234/#b=0123abcdEF";
        assert_eq!(
            parse_bootstrap_url(startup).as_deref(),
            Some("http://127.0.0.1:41234/#b=0123abcdEF")
        );

        let attach = "assistant: --no-open 下不自动开浏览器,它的页面地址: http://127.0.0.1:52345/#b=deadbeef";
        assert_eq!(
            parse_bootstrap_url(attach).as_deref(),
            Some("http://127.0.0.1:52345/#b=deadbeef")
        );

        assert!(parse_bootstrap_url("打开地址: http://example.com:41234/#b=deadbeef").is_none());
        assert!(parse_bootstrap_url("打开地址: http://127.0.0.1:0/#b=deadbeef").is_none());
        assert!(parse_bootstrap_url("打开地址: http://127.0.0.1:41234/#b=").is_none());
        assert!(parse_bootstrap_url("unrelated log line").is_none());
        assert!(is_bootstrap_header_line(
            "assistant: --no-open 下不自动开浏览器,它的页面地址:"
        ));
    }

    #[test]
    fn parses_host_port_and_fragment() {
        let (host, port, token) =
            parse_host_port_and_fragment("http://127.0.0.1:43210/#b=a1b2c3d4").unwrap();
        assert_eq!(host, "127.0.0.1");
        assert_eq!(port, 43210);
        assert_eq!(token, "a1b2c3d4");

        let (host_v6, port_v6, token_v6) =
            parse_host_port_and_fragment("http://[::1]:8080/#b=ff00").unwrap();
        assert_eq!(host_v6, "::1");
        assert_eq!(port_v6, 8080);
        assert_eq!(token_v6, "ff00");

        assert!(parse_host_port_and_fragment("https://127.0.0.1:8080/#b=ff00").is_err());
        assert!(parse_host_port_and_fragment("http://127.0.0.1:8080/").is_err());
        assert!(parse_host_port_and_fragment("http://127.0.0.1:8080/#b=not-hex!").is_err());
        assert!(parse_host_port_and_fragment("http://127.0.0.1:0/#b=abcd").is_err());
    }

    #[test]
    fn extracts_session_cookie_case_insensitively_and_stops_at_body() {
        let resp = "HTTP/1.1 204 No Content\r\nset-cookie: lubancode_assistant_session=tok_12345; HttpOnly; SameSite=Strict; Path=/\r\n\r\nSet-Cookie: lubancode_assistant_session=spoofed";
        assert_eq!(extract_session_cookie(resp).as_deref(), Some("tok_12345"));

        let upper = "HTTP/1.1 204 No Content\r\nSET-COOKIE: other=1; lubancode_assistant_session=abc999; Path=/\r\n\r\n";
        assert_eq!(extract_session_cookie(upper).as_deref(), Some("abc999"));

        let body_only = "HTTP/1.1 200 OK\r\n\r\nSet-Cookie: lubancode_assistant_session=body_fake";
        assert!(extract_session_cookie(body_only).is_none());
    }

    #[test]
    fn classifies_ws_frames_and_approval_events() {
        let resp = r#"{"id":7,"result":{"ok":true}}"#;
        assert_eq!(
            classify_ws_frame(resp),
            WsFrameKind::Response {
                id: 7,
                value: json!({"id": 7, "result": {"ok": true}})
            }
        );

        let err_resp = r#"{"id":9,"error":{"code":-32601,"message":"not found"}}"#;
        assert!(matches!(
            classify_ws_frame(err_resp),
            WsFrameKind::Response { id: 9, .. }
        ));

        let rev_req = r#"{"id":0,"method":"permission/request","params":{"tool":"bash"}}"#;
        assert_eq!(
            classify_ws_frame(rev_req),
            WsFrameKind::Request {
                id: 0,
                method: "permission/request".to_string(),
                params: json!({"tool": "bash"})
            }
        );

        let evt = r#"{"method":"remote/approval_requested","params":{"id":"a1"}}"#;
        assert_eq!(
            classify_ws_frame(evt),
            WsFrameKind::Event {
                method: "remote/approval_requested".to_string(),
                params: json!({"id": "a1"})
            }
        );

        assert_eq!(classify_ws_frame("not json"), WsFrameKind::Unknown);
        assert_eq!(classify_ws_frame(r#"{"id":0,"result":{}}"#), WsFrameKind::Unknown);

        assert!(is_approval_event("permission/request"));
        assert!(is_approval_event("user/ask"));
        assert!(is_approval_event("assistant/approval/request"));
        assert!(is_approval_event("remote/approval_requested"));
        assert!(!is_approval_event("turn/delta"));
    }

    #[test]
    fn normalizes_remote_ws_urls() {
        assert_eq!(
            normalize_ws_url("ws://10.0.0.2:8080").unwrap(),
            ("ws://10.0.0.2:8080/ws?multiplex=1".to_string(), Some(8080))
        );
        assert_eq!(
            normalize_ws_url("ws://10.0.0.2:8080/ws?multiplex=1").unwrap(),
            ("ws://10.0.0.2:8080/ws?multiplex=1".to_string(), Some(8080))
        );
        assert!(normalize_ws_url("wss://example.com/ws").is_err());
        assert!(normalize_ws_url("http://example.com").is_err());
    }
}
