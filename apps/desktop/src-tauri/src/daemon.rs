use std::collections::HashMap;
use std::ffi::{OsStr, OsString};
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::Duration;

use futures_util::{SinkExt, StreamExt};
use serde::Serialize;
use serde_json::{json, Value};
use tauri::{AppHandle, Emitter, Manager};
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
const ATTACH_HTTP_TIMEOUT: Duration = Duration::from_secs(2);
const SHELL_PATH_TIMEOUT: Duration = Duration::from_secs(2);
const WS_CONNECT_TIMEOUT: Duration = Duration::from_secs(10);
const RPC_TIMEOUT: Duration = Duration::from_secs(30);
const MAX_HTTP_RESPONSE_BYTES: usize = 64 * 1024;
const MAX_STDERR_TAIL_LINES: usize = 12;
const SHELL_PATH_START: &str = "__LUBAN_PATH_START__";
const SHELL_PATH_END: &str = "__LUBAN_PATH_END__";

#[derive(Debug, Clone, Serialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct DaemonStatus {
    pub connected: bool,
    pub mode: String,
    pub url: Option<String>,
    pub port: Option<u16>,
    pub profile: Option<String>,
    pub pid: Option<u32>,
    pub binary_path: Option<String>,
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
            binary_path: None,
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

/// Validate that a daemon profile name is a single safe path segment.
pub fn is_valid_profile_name(profile: &str) -> bool {
    !profile.is_empty()
        && profile != "."
        && profile != ".."
        && !profile
            .bytes()
            .any(|b| b == 0 || b < 0x20 || b == b'/' || b == b'\\')
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AssistantLockRecord {
    pub pid: u32,
    pub boot_id: String,
    pub port: u16,
    pub control_secret: String,
}

/// Parse `<state_root>/assistant/<profile>/assistant.lock` emitted by `lubancode assistant`.
pub fn parse_assistant_lock_record(text: &str) -> Option<AssistantLockRecord> {
    let value = serde_json::from_str::<Value>(text).ok()?;
    let obj = value.as_object()?;
    let boot_id = obj.get("bootId")?.as_str()?.trim().to_string();
    let control_secret = obj.get("controlSecret")?.as_str()?.trim().to_string();
    let port_raw = obj.get("port")?.as_i64()?;
    let port = u16::try_from(port_raw).ok()?;
    if port == 0 || boot_id.is_empty() || control_secret.is_empty() {
        return None;
    }
    let pid = obj
        .get("pid")
        .and_then(|v| v.as_u64())
        .and_then(|v| u32::try_from(v).ok())
        .unwrap_or(0);
    Some(AssistantLockRecord {
        pid,
        boot_id,
        port,
        control_secret,
    })
}

fn non_empty_env_path(key: &str) -> Option<PathBuf> {
    std::env::var_os(key)
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
}

fn resolve_home_dir() -> Option<PathBuf> {
    #[cfg(windows)]
    {
        non_empty_env_path("USERPROFILE").or_else(|| non_empty_env_path("HOME"))
    }
    #[cfg(not(windows))]
    {
        non_empty_env_path("HOME")
    }
}

fn resolve_state_root() -> Option<PathBuf> {
    if let Some(app_root) = non_empty_env_path("LUBANCODE_HOME") {
        if let Some(data_root) = non_empty_env_path("LUBANCODE_DATA_HOME") {
            return Some(data_root);
        }
        return Some(app_root.join("data"));
    }
    if std::env::var_os("LUBANCODE_DATA_HOME").is_some() {
        return None;
    }
    resolve_home_dir().map(|home| home.join(".lubancode"))
}

async fn http_loopback_request(
    port: u16,
    method: &str,
    path: &str,
    body: &str,
) -> Result<(u16, String), String> {
    let addr = format!("127.0.0.1:{port}");
    let mut stream = timeout(ATTACH_HTTP_TIMEOUT, TcpStream::connect(addr.as_str()))
        .await
        .map_err(|_| format!("timed out connecting to {addr}"))?
        .map_err(|e| format!("failed to connect to {addr}: {e}"))?;

    let mut request = format!(
        "{method} {path} HTTP/1.1\r\nHost: {addr}\r\nConnection: close\r\n"
    );
    if !body.is_empty() {
        request.push_str("Content-Type: text/plain; charset=utf-8\r\n");
        request.push_str(&format!("Content-Length: {}\r\n", body.len()));
    }
    request.push_str("\r\n");
    request.push_str(body);

    timeout(ATTACH_HTTP_TIMEOUT, stream.write_all(request.as_bytes()))
        .await
        .map_err(|_| format!("timed out sending {method} {path}"))?
        .map_err(|e| format!("failed to send {method} {path}: {e}"))?;

    let mut response = Vec::with_capacity(1024);
    let mut chunk = [0u8; 1024];
    loop {
        let n = timeout(ATTACH_HTTP_TIMEOUT, stream.read(&mut chunk))
            .await
            .map_err(|_| format!("timed out reading {method} {path} response"))?
            .map_err(|e| format!("failed to read {method} {path} response: {e}"))?;
        if n == 0 {
            break;
        }
        response.extend_from_slice(&chunk[..n]);
        if response.len() > MAX_HTTP_RESPONSE_BYTES {
            return Err(format!("{method} {path} response exceeded size limit"));
        }
    }

    let text = String::from_utf8_lossy(&response);
    let status = parse_http_status_code(&text)
        .ok_or_else(|| format!("invalid HTTP response from {method} {path}"))?;
    let resp_body = text
        .split_once("\r\n\r\n")
        .map(|(_, b)| b.to_string())
        .unwrap_or_default();
    Ok((status, resp_body))
}

async fn try_attach_existing_daemon(profile: &str) -> Option<(String, Option<u32>)> {
    let lock_path = resolve_state_root()?
        .join("assistant")
        .join(profile)
        .join("assistant.lock");
    let text = std::fs::read_to_string(lock_path).ok()?;
    let lock = parse_assistant_lock_record(&text)?;

    let (health_status, health_body) =
        http_loopback_request(lock.port, "GET", "/healthz", "")
            .await
            .ok()?;
    if health_status != 200 {
        return None;
    }
    let health_json = serde_json::from_str::<Value>(&health_body).ok()?;
    let live_boot_id = health_json.get("bootId")?.as_str()?;
    if live_boot_id != lock.boot_id {
        return None;
    }

    let (open_status, open_body) =
        http_loopback_request(lock.port, "POST", "/control/open", &lock.control_secret)
            .await
            .ok()?;
    if open_status != 200 {
        return None;
    }
    let open_json = serde_json::from_str::<Value>(&open_body).ok()?;
    let raw_url = open_json.get("url")?.as_str()?;
    let url = extract_loopback_bootstrap_url(raw_url.trim())?;
    let pid = (lock.pid > 0).then_some(lock.pid);
    Some((url, pid))
}

/// Extract text strictly between `start` and `end` markers.
pub fn extract_marker_value(output: &str, start: &str, end: &str) -> Option<String> {
    let after_start = output.split_once(start)?.1;
    let value = after_start.split_once(end)?.0;
    (!value.is_empty()).then(|| value.to_string())
}

#[cfg(unix)]
async fn probe_login_shell_path() -> Option<String> {
    let mut candidates: Vec<PathBuf> = Vec::new();
    if let Some(shell) = non_empty_env_path("SHELL") {
        if shell.is_file() {
            candidates.push(shell);
        }
    }
    for fallback in ["/bin/zsh", "/bin/bash"] {
        let path = PathBuf::from(fallback);
        if path.is_file() && !candidates.contains(&path) {
            candidates.push(path);
        }
    }

    let probe_cmd = format!(
        "printf '{SHELL_PATH_START}%s{SHELL_PATH_END}' \"$PATH\""
    );
    for shell in candidates {
        let mut cmd = Command::new(&shell);
        cmd.args(["-lc", &probe_cmd])
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .kill_on_drop(true);
        if let Ok(Ok(output)) = timeout(SHELL_PATH_TIMEOUT, cmd.output()).await {
            if output.status.success() {
                let stdout = String::from_utf8_lossy(&output.stdout);
                if let Some(path) =
                    extract_marker_value(&stdout, SHELL_PATH_START, SHELL_PATH_END)
                {
                    return Some(path);
                }
            }
        }
    }
    None
}

#[cfg(not(unix))]
async fn probe_login_shell_path() -> Option<String> {
    None
}

/// Standard install directories checked when GUI-launched process PATH is minimal.
pub fn standard_binary_dirs(
    home: Option<&Path>,
    local_app_data: Option<&Path>,
    program_files: Option<&Path>,
) -> Vec<PathBuf> {
    let mut dirs = Vec::new();
    #[cfg(windows)]
    {
        if let Some(lad) = local_app_data {
            dirs.push(lad.join("Programs").join("lubancode"));
        }
        if let Some(h) = home {
            dirs.push(h.join(".local").join("bin"));
            dirs.push(h.join(".lubancode").join("bin"));
        }
        if let Some(pf) = program_files {
            dirs.push(pf.join("lubancode"));
        }
    }
    #[cfg(not(windows))]
    {
        let _ = (local_app_data, program_files);
        if let Some(h) = home {
            dirs.push(h.join(".local").join("bin"));
        }
        dirs.push(PathBuf::from("/opt/homebrew/bin"));
        dirs.push(PathBuf::from("/usr/local/bin"));
        if let Some(h) = home {
            dirs.push(h.join(".lubancode").join("bin"));
            dirs.push(h.join("bin"));
            dirs.push(h.join(".cargo").join("bin"));
        }
        dirs.push(PathBuf::from("/opt/lubancode/bin"));
    }
    dirs
}

/// Deduplicate non-empty directory paths while preserving first-seen order.
pub fn merge_search_paths(groups: &[Vec<PathBuf>]) -> Vec<PathBuf> {
    let mut out = Vec::new();
    for group in groups {
        for dir in group {
            if !dir.as_os_str().is_empty() && !out.contains(dir) {
                out.push(dir.clone());
            }
        }
    }
    out
}

fn lubancode_binary_name() -> &'static str {
    if cfg!(windows) {
        "lubancode.exe"
    } else {
        "lubancode"
    }
}

fn is_executable_file(path: &Path) -> bool {
    let Ok(meta) = std::fs::metadata(path) else {
        return false;
    };
    if !meta.is_file() {
        return false;
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        (meta.permissions().mode() & 0o111) != 0
    }
    #[cfg(not(unix))]
    {
        true
    }
}

/// Ordered candidate locations for the bundled `lubancode` engine shipped inside Studio.
pub fn bundled_binary_candidates(
    current_exe: Option<&Path>,
    resource_dir: Option<&Path>,
) -> Vec<PathBuf> {
    let bin_name = lubancode_binary_name();
    let mut out = Vec::new();
    if let Some(res_dir) = resource_dir {
        out.push(res_dir.join("lubancode").join(bin_name));
        out.push(res_dir.join("resources").join("lubancode").join(bin_name));
    }
    if let Some(exe_dir) = current_exe.and_then(Path::parent) {
        out.push(exe_dir.join(bin_name));
        #[cfg(target_os = "macos")]
        {
            out.push(
                exe_dir
                    .join("..")
                    .join("Resources")
                    .join("lubancode")
                    .join(bin_name),
            );
            out.push(exe_dir.join("..").join("Resources").join(bin_name));
        }
    }
    out
}

/// Resolve the `lubancode` executable in priority order:
/// custom UI path -> `LUBANCODE_BINARY` -> bundled app resource/sibling -> `search_dirs`.
pub fn resolve_lubancode_binary_with(
    custom_binary: Option<&str>,
    env_binary: Option<&OsStr>,
    current_exe: Option<&Path>,
    resource_dir: Option<&Path>,
    search_dirs: &[PathBuf],
) -> Result<PathBuf, String> {
    if let Some(raw) = custom_binary.map(str::trim).filter(|s| !s.is_empty()) {
        let candidate = PathBuf::from(raw);
        if is_executable_file(&candidate) {
            return Ok(candidate);
        }
        return Err(format!("指定的 lubancode 路径不存在或不可执行: {}", candidate.display()));
    }

    if let Some(env_bin) = env_binary.filter(|s| !s.is_empty()) {
        let candidate = PathBuf::from(env_bin);
        if is_executable_file(&candidate) {
            return Ok(candidate);
        }
        return Err(format!(
            "LUBANCODE_BINARY 指向的文件不存在或不可执行: {}",
            candidate.display()
        ));
    }

    for candidate in bundled_binary_candidates(current_exe, resource_dir) {
        if is_executable_file(&candidate) {
            return Ok(candidate);
        }
    }

    let bin_name = lubancode_binary_name();
    for dir in search_dirs {
        let candidate = dir.join(bin_name);
        if is_executable_file(&candidate) {
            return Ok(candidate);
        }
    }

    let preview: Vec<String> = search_dirs
        .iter()
        .take(6)
        .map(|d| d.display().to_string())
        .collect();
    let searched = if preview.is_empty() {
        "PATH".to_string()
    } else {
        preview.join("、")
    };
    Err(format!(
        "未找到可执行的 lubancode CLI（已搜索: {searched}）。请先安装 lubancode CLI，或在“连接设置”中手动选择 lubancode 可执行文件。"
    ))
}

fn split_path_var(raw: &OsStr) -> Vec<PathBuf> {
    std::env::split_paths(raw).collect()
}

pub fn build_enriched_path(extra_first: Option<&Path>, shell_path: Option<&str>) -> Option<OsString> {
    let mut groups: Vec<Vec<PathBuf>> = Vec::new();
    if let Some(dir) = extra_first {
        groups.push(vec![dir.to_path_buf()]);
    }
    if let Some(raw) = shell_path.filter(|s| !s.is_empty()) {
        groups.push(split_path_var(OsStr::new(raw)));
    }
    let home = resolve_home_dir();
    let local_app_data = non_empty_env_path("LOCALAPPDATA");
    let program_files = non_empty_env_path("ProgramFiles");
    groups.push(standard_binary_dirs(
        home.as_deref(),
        local_app_data.as_deref(),
        program_files.as_deref(),
    ));
    if let Some(current_path) = std::env::var_os("PATH") {
        groups.push(split_path_var(&current_path));
    }
    let merged = merge_search_paths(&groups);
    std::env::join_paths(merged).ok()
}

/// Build an enriched PATH synchronously for launching external editors/terminals from GUI apps.
pub fn build_sync_enriched_path() -> Option<OsString> {
    let mut extras: Vec<PathBuf> = Vec::new();
    #[cfg(target_os = "macos")]
    {
        extras.push(PathBuf::from(
            "/Applications/Visual Studio Code.app/Contents/Resources/app/bin",
        ));
        extras.push(PathBuf::from(
            "/Applications/Cursor.app/Contents/Resources/app/bin",
        ));
        extras.push(PathBuf::from("/opt/homebrew/bin"));
        extras.push(PathBuf::from("/usr/local/bin"));
    }
    if let Some(home) = resolve_home_dir() {
        extras.push(home.join(".local").join("bin"));
    }
    let mut groups = vec![extras];
    let home = resolve_home_dir();
    let local_app_data = non_empty_env_path("LOCALAPPDATA");
    let program_files = non_empty_env_path("ProgramFiles");
    groups.push(standard_binary_dirs(
        home.as_deref(),
        local_app_data.as_deref(),
        program_files.as_deref(),
    ));
    if let Some(current_path) = std::env::var_os("PATH") {
        groups.push(split_path_var(&current_path));
    }
    let merged = merge_search_paths(&groups);
    std::env::join_paths(merged).ok()
}

fn find_lubancode_binary(
    custom_binary: Option<&str>,
    shell_path: Option<&str>,
    resource_dir: Option<&Path>,
) -> Result<PathBuf, String> {
    let env_bin = std::env::var_os("LUBANCODE_BINARY");
    let current_exe = std::env::current_exe().ok();
    let mut groups: Vec<Vec<PathBuf>> = Vec::new();
    if let Some(raw) = shell_path.filter(|s| !s.is_empty()) {
        groups.push(split_path_var(OsStr::new(raw)));
    }
    if let Some(current_path) = std::env::var_os("PATH") {
        groups.push(split_path_var(&current_path));
    }
    let home = resolve_home_dir();
    let local_app_data = non_empty_env_path("LOCALAPPDATA");
    let program_files = non_empty_env_path("ProgramFiles");
    groups.push(standard_binary_dirs(
        home.as_deref(),
        local_app_data.as_deref(),
        program_files.as_deref(),
    ));
    let search_dirs = merge_search_paths(&groups);
    resolve_lubancode_binary_with(
        custom_binary,
        env_bin.as_deref(),
        current_exe.as_deref(),
        resource_dir,
        &search_dirs,
    )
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
        binary_path: Option<String>,
    ) -> Result<DaemonStatus, String> {
        let profile = profile
            .map(|p| p.trim().to_string())
            .filter(|p| !p.is_empty())
            .unwrap_or_else(|| "default".to_string());
        if !is_valid_profile_name(&profile) {
            let msg = format!("非法的 profile 名称: {profile}");
            self.set_last_error(app, msg.clone()).await;
            return Err(msg);
        }

        let custom_binary = binary_path
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty());

        let _ = self.disconnect(app).await;

        // Fast path: attach to an already-running local daemon matching this profile.
        if custom_binary.is_none() {
            if let Some((bootstrap_url, attached_pid)) = try_attach_existing_daemon(&profile).await
            {
                if let Ok((host, port, token)) = parse_host_port_and_fragment(&bootstrap_url) {
                    if let Ok(cookie) = exchange_bootstrap_cookie(&host, port, &token).await {
                        let ws_url =
                            format!("ws://{}/ws?multiplex=1", format_host_header(&host, port));
                        if let Ok(status) = self
                            .establish_ws(
                                app,
                                "local".to_string(),
                                ws_url,
                                Some(port),
                                Some(profile.clone()),
                                attached_pid,
                                None,
                                Some(cookie),
                                None,
                            )
                            .await
                        {
                            return Ok(status);
                        }
                    }
                }
            }
        }

        let shell_path = probe_login_shell_path().await;
        let resource_dir = app.path().resource_dir().ok();
        let binary = match find_lubancode_binary(
            custom_binary.as_deref(),
            shell_path.as_deref(),
            resource_dir.as_deref(),
        ) {
            Ok(b) => b,
            Err(err) => {
                self.set_last_error(app, err.clone()).await;
                return Err(err);
            }
        };
        let binary_path_str = binary.to_string_lossy().into_owned();

        let mut cmd = Command::new(&binary);
        cmd.args(["assistant", "--no-open", "--profile", &profile])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .kill_on_drop(false);
        if let Some(home) = resolve_home_dir().filter(|h| h.is_dir()) {
            cmd.current_dir(home);
        }
        if let Some(enriched_path) = build_enriched_path(binary.parent(), shell_path.as_deref()) {
            cmd.env("PATH", enriched_path);
        }
        if std::env::var_os("LUBANCODE_ASSISTANT_CONTROL_LISTEN").is_none() {
            cmd.env("LUBANCODE_ASSISTANT_CONTROL_LISTEN", "127.0.0.1:0");
        }
        #[cfg(windows)]
        {
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            cmd.creation_flags(CREATE_NO_WINDOW);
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
        let mut stderr_tail: Vec<String> = Vec::with_capacity(MAX_STDERR_TAIL_LINES);

        let read_result = timeout(BOOTSTRAP_TIMEOUT, async {
            while let Ok(Some(line)) = lines.next_line().await {
                let trimmed = line.trim();
                if !trimmed.is_empty() {
                    if stderr_tail.len() >= MAX_STDERR_TAIL_LINES {
                        stderr_tail.remove(0);
                    }
                    stderr_tail.push(trimmed.to_string());
                }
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
                    if let Some(url) = extract_loopback_bootstrap_url(trimmed) {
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
            let msg = if stderr_tail.is_empty() {
                "lubancode assistant exited before printing a bootstrap URL".to_string()
            } else {
                format!(
                    "lubancode assistant exited before printing a bootstrap URL:\n{}",
                    stderr_tail.join("\n")
                )
            };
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
            Some(binary_path_str),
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
        binary_path: Option<String>,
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
                binary_path,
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

    #[test]
    fn validates_profile_names_against_path_traversal() {
        assert!(is_valid_profile_name("default"));
        assert!(is_valid_profile_name("work-2026.a_b"));
        assert!(!is_valid_profile_name(""));
        assert!(!is_valid_profile_name("."));
        assert!(!is_valid_profile_name(".."));
        assert!(!is_valid_profile_name("../evil"));
        assert!(!is_valid_profile_name("a/b"));
        assert!(!is_valid_profile_name("a\\b"));
        assert!(!is_valid_profile_name("bad\0name"));
        assert!(!is_valid_profile_name("bad\nname"));
    }

    #[test]
    fn extracts_shell_path_between_markers() {
        let noisy = format!(
            "welcome banner\n{SHELL_PATH_START}/opt/homebrew/bin:/usr/bin{SHELL_PATH_END}\ntrailing"
        );
        assert_eq!(
            extract_marker_value(&noisy, SHELL_PATH_START, SHELL_PATH_END).as_deref(),
            Some("/opt/homebrew/bin:/usr/bin")
        );
        assert!(extract_marker_value(
            &format!("{SHELL_PATH_START}{SHELL_PATH_END}"),
            SHELL_PATH_START,
            SHELL_PATH_END
        )
        .is_none());
        assert!(extract_marker_value("no markers here", SHELL_PATH_START, SHELL_PATH_END).is_none());
    }

    #[test]
    fn merges_and_deduplicates_search_paths() {
        let groups = vec![
            vec![PathBuf::from("/a"), PathBuf::from(""), PathBuf::from("/b")],
            vec![PathBuf::from("/b"), PathBuf::from("/c"), PathBuf::from("/a")],
            vec![PathBuf::from("/d")],
        ];
        assert_eq!(
            merge_search_paths(&groups),
            vec![
                PathBuf::from("/a"),
                PathBuf::from("/b"),
                PathBuf::from("/c"),
                PathBuf::from("/d"),
            ]
        );
    }

    #[test]
    fn parses_assistant_lock_record() {
        let valid = r#"{"schema":1,"pid":4321,"bootId":"boot-xyz","port":51234,"controlSecret":"sec-abc"}"#;
        assert_eq!(
            parse_assistant_lock_record(valid),
            Some(AssistantLockRecord {
                pid: 4321,
                boot_id: "boot-xyz".to_string(),
                port: 51234,
                control_secret: "sec-abc".to_string(),
            })
        );
        assert!(parse_assistant_lock_record(r#"{"pid":1,"bootId":"","port":51234,"controlSecret":"s"}"#).is_none());
        assert!(parse_assistant_lock_record(r#"{"pid":1,"bootId":"b","port":0,"controlSecret":"s"}"#).is_none());
        assert!(parse_assistant_lock_record(r#"{"pid":1,"bootId":"b","port":51234,"controlSecret":""}"#).is_none());
        assert!(parse_assistant_lock_record("not-json").is_none());
    }

    #[test]
    fn resolves_lubancode_binary_priority_and_errors() {
        fn make_exec(path: &Path) {
            std::fs::create_dir_all(path.parent().unwrap()).unwrap();
            std::fs::write(path, b"#!/bin/sh\n").unwrap();
            #[cfg(unix)]
            {
                use std::os::unix::fs::PermissionsExt;
                let mut perms = std::fs::metadata(path).unwrap().permissions();
                perms.set_mode(0o755);
                std::fs::set_permissions(path, perms).unwrap();
            }
        }

        let base = std::env::temp_dir().join(format!(
            "lubancode-studio-bin-test-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let bin_name = lubancode_binary_name();
        let custom_bin = base.join("custom").join(bin_name);
        let env_bin = base.join("env").join(bin_name);
        let res_dir = base.join("resources");
        let bundled_bin = res_dir.join("lubancode").join(bin_name);
        let exe_dir = base.join("app");
        let fake_exe = exe_dir.join("lubancode-studio");
        let sibling_bin = exe_dir.join(bin_name);
        let search_dir = base.join("search");
        let search_bin = search_dir.join(bin_name);
        let missing_dir = base.join("missing");

        make_exec(&custom_bin);
        make_exec(&env_bin);
        make_exec(&bundled_bin);
        make_exec(&sibling_bin);
        make_exec(&search_bin);

        // 1. Custom UI path wins
        assert_eq!(
            resolve_lubancode_binary_with(
                Some(custom_bin.to_str().unwrap()),
                Some(env_bin.as_os_str()),
                Some(&fake_exe),
                Some(&res_dir),
                std::slice::from_ref(&search_dir),
            )
            .unwrap(),
            custom_bin
        );

        // 2. LUBANCODE_BINARY wins over bundled/sibling/search
        assert_eq!(
            resolve_lubancode_binary_with(
                None,
                Some(env_bin.as_os_str()),
                Some(&fake_exe),
                Some(&res_dir),
                std::slice::from_ref(&search_dir),
            )
            .unwrap(),
            env_bin
        );

        // 3. Bundled resource_dir engine wins over sibling and search dirs
        assert_eq!(
            resolve_lubancode_binary_with(
                None,
                None,
                Some(&fake_exe),
                Some(&res_dir),
                std::slice::from_ref(&search_dir),
            )
            .unwrap(),
            bundled_bin
        );

        // 4. Sibling wins over search dirs when resource_dir absent
        assert_eq!(
            resolve_lubancode_binary_with(
                None,
                None,
                Some(&fake_exe),
                None,
                std::slice::from_ref(&search_dir),
            )
            .unwrap(),
            sibling_bin
        );

        // 5. Search dirs fallback
        let other_exe = base.join("other-app").join("lubancode-studio");
        assert_eq!(
            resolve_lubancode_binary_with(
                None,
                None,
                Some(&other_exe),
                None,
                std::slice::from_ref(&search_dir),
            )
            .unwrap(),
            search_bin
        );

        // 6. Missing binary gives clear Chinese error with searched path
        let err = resolve_lubancode_binary_with(
            None,
            None,
            Some(&other_exe),
            None,
            std::slice::from_ref(&missing_dir),
        )
        .unwrap_err();
        assert!(err.contains("未找到可执行的 lubancode CLI"));
        assert!(err.contains(&missing_dir.display().to_string()));

        // 7. Invalid explicit custom path fails explicitly instead of falling through
        let custom_err = resolve_lubancode_binary_with(
            Some(missing_dir.join(bin_name).to_str().unwrap()),
            None,
            Some(&fake_exe),
            Some(&res_dir),
            std::slice::from_ref(&search_dir),
        )
        .unwrap_err();
        assert!(custom_err.contains("指定的 lubancode 路径不存在或不可执行"));

        let _ = std::fs::remove_dir_all(&base);
    }
}
