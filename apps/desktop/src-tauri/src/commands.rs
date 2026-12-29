use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

use serde_json::Value;
use tauri::{AppHandle, State};

use crate::daemon::{DaemonManager, DaemonStatus};

#[cfg(desktop)]
static NEXT_WINDOW_ID: AtomicU64 = AtomicU64::new(1);

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ExternalLaunch {
    pub program: String,
    pub args: Vec<String>,
    pub cwd: Option<PathBuf>,
}

/// Resolve an allowlisted external launcher command for an existing directory without shell interpolation.
pub fn resolve_external_command(target: &str, path: &Path) -> Result<ExternalLaunch, String> {
    if target.contains('\0') {
        return Err("target must not contain NUL bytes".to_string());
    }
    let path_str = path
        .to_str()
        .ok_or_else(|| "path must be valid UTF-8".to_string())?;
    if path_str.is_empty() || path_str.contains('\0') {
        return Err("path must be non-empty and must not contain NUL bytes".to_string());
    }
    if !path.exists() || !path.is_dir() {
        return Err(format!("directory does not exist: {path_str}"));
    }

    match target {
        "vscode" => Ok(ExternalLaunch {
            program: "code".to_string(),
            args: vec![path_str.to_string()],
            cwd: None,
        }),
        "cursor" => Ok(ExternalLaunch {
            program: "cursor".to_string(),
            args: vec![path_str.to_string()],
            cwd: None,
        }),
        "zed" => Ok(ExternalLaunch {
            program: "zed".to_string(),
            args: vec![path_str.to_string()],
            cwd: None,
        }),
        "file_manager" => {
            let program = if cfg!(target_os = "macos") {
                "open"
            } else if cfg!(target_os = "windows") {
                "explorer"
            } else {
                "xdg-open"
            };
            Ok(ExternalLaunch {
                program: program.to_string(),
                args: vec![path_str.to_string()],
                cwd: None,
            })
        }
        "terminal" => {
            if cfg!(target_os = "macos") {
                Ok(ExternalLaunch {
                    program: "open".to_string(),
                    args: vec!["-a".to_string(), "Terminal".to_string(), path_str.to_string()],
                    cwd: None,
                })
            } else if cfg!(target_os = "windows") {
                Ok(ExternalLaunch {
                    program: "wt".to_string(),
                    args: vec!["-d".to_string(), path_str.to_string()],
                    cwd: None,
                })
            } else {
                Ok(ExternalLaunch {
                    program: "x-terminal-emulator".to_string(),
                    args: Vec::new(),
                    cwd: Some(path.to_path_buf()),
                })
            }
        }
        _ => Err(format!("unsupported external target: {target}")),
    }
}

#[cfg(desktop)]
fn encode_query_component(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    for byte in input.bytes() {
        if byte.is_ascii_alphanumeric() || matches!(byte, b'-' | b'_' | b'.' | b'~') {
            out.push(byte as char);
        } else {
            out.push('%');
            out.push(hex_upper(byte >> 4));
            out.push(hex_upper(byte & 0x0f));
        }
    }
    out
}

#[cfg(desktop)]
fn hex_upper(nibble: u8) -> char {
    match nibble {
        0..=9 => (b'0' + nibble) as char,
        10..=15 => (b'A' + (nibble - 10)) as char,
        _ => '0',
    }
}

#[tauri::command]
pub async fn daemon_status(daemon: State<'_, Arc<DaemonManager>>) -> Result<DaemonStatus, String> {
    Ok(daemon.status().await)
}

#[tauri::command]
pub async fn daemon_connect(
    app: AppHandle,
    daemon: State<'_, Arc<DaemonManager>>,
    profile: Option<String>,
    binary_path: Option<String>,
) -> Result<DaemonStatus, String> {
    daemon.connect_local(&app, profile, binary_path).await
}

#[tauri::command]
pub async fn daemon_connect_remote(
    app: AppHandle,
    daemon: State<'_, Arc<DaemonManager>>,
    url: Option<String>,
    token: Option<String>,
    bootstrap_url: Option<String>,
) -> Result<DaemonStatus, String> {
    daemon
        .connect_remote(&app, url, token, bootstrap_url)
        .await
}

#[tauri::command]
pub async fn daemon_disconnect(
    app: AppHandle,
    daemon: State<'_, Arc<DaemonManager>>,
) -> Result<DaemonStatus, String> {
    Ok(daemon.disconnect(&app).await)
}

#[tauri::command]
pub async fn daemon_rpc(
    daemon: State<'_, Arc<DaemonManager>>,
    method: String,
    params: Option<Value>,
) -> Result<Value, String> {
    daemon
        .rpc(&method, params.unwrap_or_else(|| Value::Object(Default::default())))
        .await
}

#[tauri::command]
pub async fn daemon_respond(
    daemon: State<'_, Arc<DaemonManager>>,
    id: u64,
    result: Value,
) -> Result<(), String> {
    daemon.respond(id, result).await
}

#[tauri::command]
pub async fn pick_project_folder(app: AppHandle) -> Result<Option<String>, String> {
    #[cfg(desktop)]
    {
        use tauri_plugin_dialog::DialogExt;
        let (tx, rx) = tokio::sync::oneshot::channel();
        app.dialog().file().pick_folder(move |folder| {
            let selected = folder
                .and_then(|fp| fp.into_path().ok())
                .map(|p| p.to_string_lossy().into_owned());
            let _ = tx.send(selected);
        });
        rx.await
            .map_err(|_| "folder picker dialog closed unexpectedly".to_string())
    }
    #[cfg(mobile)]
    {
        let _ = app;
        Ok(None)
    }
}

#[tauri::command]
pub async fn pick_lubancode_binary(app: AppHandle) -> Result<Option<String>, String> {
    #[cfg(desktop)]
    {
        use tauri_plugin_dialog::DialogExt;
        let (tx, rx) = tokio::sync::oneshot::channel();
        app.dialog()
            .file()
            .set_title("选择 lubancode 可执行文件")
            .pick_file(move |file| {
                let selected = file
                    .and_then(|fp| fp.into_path().ok())
                    .map(|p| p.to_string_lossy().into_owned());
                let _ = tx.send(selected);
            });
        rx.await
            .map_err(|_| "file picker dialog closed unexpectedly".to_string())
    }
    #[cfg(mobile)]
    {
        let _ = app;
        Ok(None)
    }
}

#[tauri::command]
pub async fn pick_study_file(app: AppHandle) -> Result<Option<String>, String> {
    #[cfg(desktop)]
    {
        use tauri_plugin_dialog::DialogExt;
        let (tx, rx) = tokio::sync::oneshot::channel();
        app.dialog()
            .file()
            .set_title("选择要学习的文本资料")
            .add_filter(
                "可读文档",
                &[
                    "md", "txt", "rst", "adoc", "html", "htm", "json", "yaml", "yml", "csv",
                    "cpp", "hpp", "c", "h", "py", "ts", "tsx", "js", "jsx", "rs", "go",
                ],
            )
            .pick_file(move |file| {
                let selected = file
                    .and_then(|fp| fp.into_path().ok())
                    .map(|p| p.to_string_lossy().into_owned());
                let _ = tx.send(selected);
            });
        rx.await
            .map_err(|_| "file picker dialog closed unexpectedly".to_string())
    }
    #[cfg(mobile)]
    {
        let _ = app;
        Ok(None)
    }
}

#[tauri::command]
pub fn send_companion_notification(
    app: AppHandle,
    title: String,
    body: String,
) -> Result<(), String> {
    #[cfg(desktop)]
    {
        use tauri_plugin_notification::NotificationExt;
        app.notification()
            .builder()
            .title(title)
            .body(body)
            .show()
            .map_err(|err| format!("failed to show notification: {err}"))
    }
    #[cfg(mobile)]
    {
        let _ = (app, title, body);
        Ok(())
    }
}

#[tauri::command]
pub fn open_in_external(target: String, path: String) -> Result<(), String> {
    let launch = resolve_external_command(&target, Path::new(&path))?;
    let mut cmd = Command::new(&launch.program);
    cmd.args(&launch.args)
        .stdin(Stdio::null())
        .stdout(Stdio::null())
        .stderr(Stdio::null());
    if let Some(enriched_path) = crate::daemon::build_sync_enriched_path() {
        cmd.env("PATH", enriched_path);
    }
    if let Some(cwd) = launch.cwd {
        cmd.current_dir(cwd);
    }
    cmd.spawn()
        .map(|_| ())
        .map_err(|err| format!("failed to launch '{}': {err}", launch.program))
}

#[tauri::command]
pub fn open_secondary_window(
    app: AppHandle,
    workspace_key: Option<String>,
    thread_id: Option<String>,
    title: Option<String>,
) -> Result<String, String> {
    #[cfg(desktop)]
    {
        let window_num = NEXT_WINDOW_ID.fetch_add(1, Ordering::Relaxed);
        let label = format!("studio-win-{window_num}");
        let mut query_parts = Vec::new();
        if let Some(ws) = workspace_key.filter(|s| !s.is_empty()) {
            query_parts.push(format!("workspace={}", encode_query_component(&ws)));
        }
        if let Some(tid) = thread_id.filter(|s| !s.is_empty()) {
            query_parts.push(format!("thread={}", encode_query_component(&tid)));
        }
        let target_url = if query_parts.is_empty() {
            "index.html".to_string()
        } else {
            format!("index.html?{}", query_parts.join("&"))
        };
        let window_title = title
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| "LubanCode Studio".to_string());

        tauri::WebviewWindowBuilder::new(&app, &label, tauri::WebviewUrl::App(target_url.into()))
            .title(window_title)
            .inner_size(1280.0, 820.0)
            .min_inner_size(960.0, 600.0)
            .build()
            .map_err(|err| format!("failed to open secondary window: {err}"))?;
        Ok(label)
    }
    #[cfg(mobile)]
    {
        let _ = (app, workspace_key, thread_id, title);
        Err("secondary windows are only supported on desktop".to_string())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resolve_external_command_enforces_allowlist_and_directory_checks() {
        let existing_dir = std::env::temp_dir();
        let vscode = resolve_external_command("vscode", &existing_dir).unwrap();
        assert_eq!(vscode.program, "code");
        assert_eq!(vscode.args, vec![existing_dir.to_str().unwrap().to_string()]);

        assert!(resolve_external_command("cursor", &existing_dir).is_ok());
        assert!(resolve_external_command("zed", &existing_dir).is_ok());
        assert!(resolve_external_command("terminal", &existing_dir).is_ok());
        assert!(resolve_external_command("file_manager", &existing_dir).is_ok());

        // Reject unknown targets / shell invocations.
        assert!(resolve_external_command("bash", &existing_dir).is_err());
        assert!(resolve_external_command("sh -c id", &existing_dir).is_err());
        assert!(resolve_external_command("vscode\0", &existing_dir).is_err());

        // Reject NUL bytes and non-existent directories.
        assert!(resolve_external_command("vscode", Path::new("/tmp/bad\0dir")).is_err());
        assert!(resolve_external_command(
            "vscode",
            Path::new("/nonexistent/lubancode-studio-dir-check-987654")
        )
        .is_err());
    }

    #[cfg(desktop)]
    #[test]
    fn encodes_query_components() {
        assert_eq!(encode_query_component("a/b c?d=1&e=2"), "a%2Fb%20c%3Fd%3D1%26e%3D2");
        assert_eq!(encode_query_component("proj-1_ok.test~2"), "proj-1_ok.test~2");
    }
}
