use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

use serde_json::Value;
use tauri::{AppHandle, State};

use crate::daemon::{DaemonManager, DaemonStatus};

#[cfg(desktop)]
static NEXT_WINDOW_ID: AtomicU64 = AtomicU64::new(1);

#[cfg(desktop)]
static DIALOG_ACTIVE: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

#[cfg(desktop)]
struct DialogGuard;

#[cfg(desktop)]
impl DialogGuard {
    fn try_acquire() -> Result<Self, String> {
        if DIALOG_ACTIVE
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .is_err()
        {
            return Err("文件选择窗口已打开，请先完成或取消当前选择".to_string());
        }
        Ok(Self)
    }
}

#[cfg(desktop)]
impl Drop for DialogGuard {
    fn drop(&mut self) {
        DIALOG_ACTIVE.store(false, Ordering::Release);
    }
}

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
        let _guard = DialogGuard::try_acquire()?;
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
        let _guard = DialogGuard::try_acquire()?;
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
        let _guard = DialogGuard::try_acquire()?;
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
pub async fn open_secondary_window(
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

const MAX_AVATAR_IMAGE_BYTES: u64 = 6 * 1024 * 1024;
const MAX_SPRITE_IMAGE_BYTES: u64 = 4 * 1024 * 1024;
const MAX_SPRITE_FILES: usize = 12;

pub fn encode_base64(input: &[u8]) -> String {
    const TABLE: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(((input.len() + 2) / 3) * 4);
    let mut i = 0;
    while i < input.len() {
        let b0 = input[i] as u32;
        let b1 = if i + 1 < input.len() {
            input[i + 1] as u32
        } else {
            0
        };
        let b2 = if i + 2 < input.len() {
            input[i + 2] as u32
        } else {
            0
        };
        let triple = (b0 << 16) | (b1 << 8) | b2;
        out.push(TABLE[((triple >> 18) & 0x3f) as usize] as char);
        out.push(TABLE[((triple >> 12) & 0x3f) as usize] as char);
        out.push(if i + 1 < input.len() {
            TABLE[((triple >> 6) & 0x3f) as usize] as char
        } else {
            '='
        });
        out.push(if i + 2 < input.len() {
            TABLE[(triple & 0x3f) as usize] as char
        } else {
            '='
        });
        i += 3;
    }
    out
}

fn image_mime_for_path(path: &Path) -> Option<&'static str> {
    let ext = path.extension()?.to_str()?.to_ascii_lowercase();
    match ext.as_str() {
        "png" => Some("image/png"),
        "jpg" | "jpeg" => Some("image/jpeg"),
        "webp" => Some("image/webp"),
        "gif" => Some("image/gif"),
        "svg" => Some("image/svg+xml"),
        _ => None,
    }
}

fn encode_image_data_url(path: &Path, max_bytes: u64) -> Result<(String, String), String> {
    let mime = image_mime_for_path(path)
        .ok_or_else(|| format!("unsupported avatar image format: {}", path.display()))?;
    let meta = std::fs::metadata(path)
        .map_err(|err| format!("failed to stat avatar image '{}': {err}", path.display()))?;
    if !meta.is_file() {
        return Err("avatar path is not a regular file".to_string());
    }
    if meta.len() > max_bytes {
        return Err(format!(
            "avatar image exceeds size limit ({} bytes > {} bytes)",
            meta.len(),
            max_bytes
        ));
    }
    let bytes = std::fs::read(path)
        .map_err(|err| format!("failed to read avatar image '{}': {err}", path.display()))?;
    Ok((
        mime.to_string(),
        format!("data:{mime};base64,{}", encode_base64(&bytes)),
    ))
}

fn is_safe_relative_ref(rel: &str) -> bool {
    if rel.is_empty() || rel.contains('\0') {
        return false;
    }
    let p = Path::new(rel);
    if p.is_absolute() {
        return false;
    }
    for comp in p.components() {
        if matches!(
            comp,
            std::path::Component::ParentDir
                | std::path::Component::RootDir
                | std::path::Component::Prefix(_)
        ) {
            return false;
        }
    }
    true
}

/// Safely loads a local 2D image, mood-sprite directory, or Live2D `.model3.json` descriptor.
pub fn load_local_avatar_asset(path: &Path) -> Result<Value, String> {
    if !path.exists() {
        return Err(format!("avatar asset does not exist: {}", path.display()));
    }
    if path.is_dir() {
        let mut sprites = serde_json::Map::new();
        let mut fallback: Option<String> = None;
        let mut entries: Vec<PathBuf> = std::fs::read_dir(path)
            .map_err(|err| format!("failed to read avatar directory: {err}"))?
            .filter_map(|e| e.ok().map(|entry| entry.path()))
            .filter(|p| p.is_file() && image_mime_for_path(p).is_some())
            .collect();
        entries.sort();
        for file_path in entries.into_iter().take(MAX_SPRITE_FILES) {
            let Ok((_, data_url)) = encode_image_data_url(&file_path, MAX_SPRITE_IMAGE_BYTES)
            else {
                continue;
            };
            let stem = file_path
                .file_stem()
                .and_then(|s| s.to_str())
                .unwrap_or("default")
                .to_ascii_lowercase();
            if fallback.is_none() || stem == "default" || stem == "idle" || stem == "calm" {
                fallback = Some(data_url.clone());
            }
            sprites.insert(stem, Value::String(data_url));
        }
        if sprites.is_empty() {
            return Err("no supported image files found in avatar directory".to_string());
        }
        return Ok(serde_json::json!({
            "kind": "sprites",
            "sprites": sprites,
            "fallbackUrl": fallback,
        }));
    }

    let file_name = path
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or_default()
        .to_ascii_lowercase();
    if file_name.ends_with(".model3.json") || file_name.ends_with(".json") {
        let raw = std::fs::read_to_string(path)
            .map_err(|err| format!("failed to read Live2D model descriptor: {err}"))?;
        let parsed: Value = serde_json::from_str(&raw)
            .map_err(|err| format!("invalid Live2D model JSON: {err}"))?;
        let parent = path
            .parent()
            .ok_or_else(|| "Live2D model descriptor has no parent directory".to_string())?;
        let canonical_parent = std::fs::canonicalize(parent)
            .map_err(|err| format!("failed to resolve Live2D directory: {err}"))?;

        let file_refs = parsed.get("FileReferences").and_then(|v| v.as_object());
        let mut expressions: Vec<String> = Vec::new();
        let mut motion_groups: Vec<String> = Vec::new();
        let mut preview_url: Option<String> = None;

        if let Some(refs) = file_refs {
            if let Some(exps) = refs.get("Expressions").and_then(|v| v.as_array()) {
                for item in exps {
                    if let Some(name) = item.get("Name").and_then(|v| v.as_str()) {
                        if !name.trim().is_empty() {
                            expressions.push(name.to_string());
                        }
                    }
                }
            }
            if let Some(motions) = refs.get("Motions").and_then(|v| v.as_object()) {
                for group in motions.keys() {
                    motion_groups.push(group.clone());
                }
            }
            if let Some(textures) = refs.get("Textures").and_then(|v| v.as_array()) {
                for tex in textures {
                    let Some(tex_rel) = tex.as_str() else {
                        continue;
                    };
                    if !is_safe_relative_ref(tex_rel) {
                        continue;
                    }
                    let candidate = parent.join(tex_rel);
                    let Ok(canon_cand) = std::fs::canonicalize(&candidate) else {
                        continue;
                    };
                    if !canon_cand.starts_with(&canonical_parent) {
                        continue;
                    }
                    if let Ok((_, url)) = encode_image_data_url(&canon_cand, MAX_AVATAR_IMAGE_BYTES)
                    {
                        preview_url = Some(url);
                        break;
                    }
                }
            }
        }
        let model_name = path
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("live2d")
            .trim_end_matches(".model3.json")
            .trim_end_matches(".json")
            .to_string();
        return Ok(serde_json::json!({
            "kind": "live2d",
            "name": model_name,
            "modelPath": path.to_string_lossy(),
            "expressions": expressions,
            "motionGroups": motion_groups,
            "previewUrl": preview_url,
        }));
    }

    let (mime_type, data_url) = encode_image_data_url(path, MAX_AVATAR_IMAGE_BYTES)?;
    Ok(serde_json::json!({
        "kind": "image",
        "mimeType": mime_type,
        "dataUrl": data_url,
    }))
}

#[tauri::command]
pub async fn open_companion_pet_window(
    app: AppHandle,
    always_on_top: Option<bool>,
) -> Result<bool, String> {
    #[cfg(desktop)]
    {
        use tauri::Manager;
        let on_top = always_on_top.unwrap_or(true);
        if let Some(win) = app.get_webview_window("companion-pet") {
            let _ = win.set_always_on_top(on_top);
            let _ = win.show();
            let _ = win.unminimize();
            let _ = win.set_focus();
            return Ok(true);
        }
        tauri::WebviewWindowBuilder::new(
            &app,
            "companion-pet",
            tauri::WebviewUrl::App("index.html?mode=pet".into()),
        )
        .title("林汐 · 桌宠")
        .inner_size(296.0, 392.0)
        .min_inner_size(168.0, 188.0)
        .max_inner_size(460.0, 620.0)
        .decorations(false)
        .always_on_top(on_top)
        .skip_taskbar(true)
        .shadow(true)
        .resizable(true)
        .build()
        .map_err(|err| format!("failed to open companion pet window: {err}"))?;
        Ok(true)
    }
    #[cfg(mobile)]
    {
        let _ = (app, always_on_top);
        Ok(false)
    }
}

#[tauri::command]
pub async fn close_companion_pet_window(app: AppHandle) -> Result<bool, String> {
    #[cfg(desktop)]
    {
        use tauri::Manager;
        if let Some(win) = app.get_webview_window("companion-pet") {
            let _ = win.close();
            return Ok(true);
        }
        Ok(false)
    }
    #[cfg(mobile)]
    {
        let _ = app;
        Ok(false)
    }
}

#[tauri::command]
pub async fn set_companion_pet_options(
    app: AppHandle,
    always_on_top: Option<bool>,
    compact: Option<bool>,
) -> Result<(), String> {
    #[cfg(desktop)]
    {
        use tauri::Manager;
        let Some(win) = app.get_webview_window("companion-pet") else {
            return Ok(());
        };
        if let Some(pin) = always_on_top {
            win.set_always_on_top(pin)
                .map_err(|err| format!("failed to set always_on_top: {err}"))?;
        }
        if let Some(is_compact) = compact {
            let size = if is_compact {
                tauri::LogicalSize::new(176.0, 204.0)
            } else {
                tauri::LogicalSize::new(296.0, 392.0)
            };
            win.set_size(size)
                .map_err(|err| format!("failed to resize pet window: {err}"))?;
        }
        Ok(())
    }
    #[cfg(mobile)]
    {
        let _ = (app, always_on_top, compact);
        Ok(())
    }
}

#[tauri::command]
pub async fn focus_main_companion_window(app: AppHandle) -> Result<(), String> {
    #[cfg(desktop)]
    {
        use tauri::{Emitter, Manager};
        if let Some(window) = app.get_webview_window("main") {
            let _ = window.show();
            let _ = window.unminimize();
            let _ = window.set_focus();
        } else {
            let _ = open_secondary_window(app.clone(), None, None, None).await;
        }
        let _ = app.emit("luban://companion-focus", serde_json::json!({ "mode": "companion" }));
        Ok(())
    }
    #[cfg(mobile)]
    {
        let _ = app;
        Ok(())
    }
}

#[tauri::command]
pub async fn pick_avatar_asset(app: AppHandle, kind: String) -> Result<Option<String>, String> {
    #[cfg(desktop)]
    {
        use tauri_plugin_dialog::DialogExt;
        let _guard = DialogGuard::try_acquire()?;
        let (tx, rx) = tokio::sync::oneshot::channel();
        if kind == "custom_2d_dir" {
            app.dialog()
                .file()
                .set_title("选择伴侣表情差分图片目录")
                .pick_folder(move |folder| {
                    let selected = folder
                        .and_then(|fp| fp.into_path().ok())
                        .map(|p| p.to_string_lossy().into_owned());
                    let _ = tx.send(selected);
                });
        } else if kind == "live2d" {
            app.dialog()
                .file()
                .set_title("选择 Live2D 模型 (.model3.json)")
                .add_filter("Live2D 模型", &["json"])
                .pick_file(move |file| {
                    let selected = file
                        .and_then(|fp| fp.into_path().ok())
                        .map(|p| p.to_string_lossy().into_owned());
                    let _ = tx.send(selected);
                });
        } else {
            app.dialog()
                .file()
                .set_title("选择伴侣 2D 立绘图片")
                .add_filter("图片", &["png", "jpg", "jpeg", "webp", "gif", "svg"])
                .pick_file(move |file| {
                    let selected = file
                        .and_then(|fp| fp.into_path().ok())
                        .map(|p| p.to_string_lossy().into_owned());
                    let _ = tx.send(selected);
                });
        }
        rx.await
            .map_err(|_| "avatar picker dialog closed unexpectedly".to_string())
    }
    #[cfg(mobile)]
    {
        let _ = (app, kind);
        Ok(None)
    }
}

#[tauri::command]
pub async fn read_local_avatar_asset(path: String) -> Result<Value, String> {
    let trimmed = path.trim().to_string();
    if trimmed.is_empty() || trimmed.contains('\0') {
        return Err("avatar path must not be empty".to_string());
    }
    tokio::task::spawn_blocking(move || load_local_avatar_asset(Path::new(&trimmed)))
        .await
        .map_err(|err| format!("avatar loader task failed: {err}"))?
}

fn current_platform_slug() -> &'static str {
    if cfg!(target_os = "windows") {
        "windows-x64"
    } else if cfg!(target_os = "macos") {
        if cfg!(target_arch = "aarch64") {
            "macos-arm64"
        } else {
            "macos-x64"
        }
    } else if cfg!(target_os = "android") {
        "android-arm64"
    } else {
        "linux-x64"
    }
}

pub fn is_allowed_release_url(url: &str) -> bool {
    if url.is_empty() || url.len() > 2048 {
        return false;
    }
    if url.bytes().any(|b| b <= 0x20 || b == 0x7f) {
        return false;
    }
    url.starts_with("https://github.com/relic-yuexi/LubanCode/")
}

#[tauri::command]
pub fn get_app_info() -> Value {
    serde_json::json!({
        "version": env!("CARGO_PKG_VERSION"),
        "os": std::env::consts::OS,
        "arch": std::env::consts::ARCH,
        "platform": current_platform_slug(),
    })
}

#[tauri::command]
pub fn open_external_url(url: String) -> Result<(), String> {
    let trimmed = url.trim();
    if !is_allowed_release_url(trimmed) {
        return Err("只允许打开 LubanCode 官方 GitHub Release 链接".to_string());
    }
    #[cfg(desktop)]
    {
        let mut cmd = if cfg!(target_os = "macos") {
            let mut c = Command::new("open");
            c.arg(trimmed);
            c
        } else if cfg!(target_os = "windows") {
            let mut c = Command::new("rundll32");
            c.args(["url.dll,FileProtocolHandler", trimmed]);
            c
        } else {
            let mut c = Command::new("xdg-open");
            c.arg(trimmed);
            c
        };
        cmd.stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .map(|_| ())
            .map_err(|err| format!("无法打开浏览器: {err}"))
    }
    #[cfg(mobile)]
    {
        let _ = trimmed;
        Err("当前移动端暂不支持自动打开外部链接，请复制链接在浏览器中访问".to_string())
    }
}

#[cfg(desktop)]
fn find_system_cli_binary(
    app: &AppHandle,
    custom_binary: Option<&str>,
) -> Option<(PathBuf, bool)> {
    use tauri::Manager;
    let exe_name = if cfg!(windows) {
        "lubancode.exe"
    } else {
        "lubancode"
    };
    let is_exec = |p: &Path| {
        let Ok(meta) = std::fs::metadata(p) else {
            return false;
        };
        if !meta.is_file() {
            return false;
        }
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            return meta.permissions().mode() & 0o111 != 0;
        }
        #[cfg(not(unix))]
        {
            return true;
        }
    };
    let current_exe = std::env::current_exe().ok();
    let resource_dir = app.path().resource_dir().ok();
    let bundled =
        crate::daemon::bundled_binary_candidates(current_exe.as_deref(), resource_dir.as_deref());
    let is_bundled = |p: &Path| {
        let canon = std::fs::canonicalize(p).ok();
        bundled.iter().any(|b| {
            b == p || (canon.is_some() && std::fs::canonicalize(b).ok() == canon)
        })
    };

    if let Some(raw) = custom_binary.map(str::trim).filter(|s| !s.is_empty()) {
        let p = PathBuf::from(raw);
        if is_exec(&p) {
            let b = is_bundled(&p);
            return Some((p, b));
        }
    }
    if let Some(env_bin) = std::env::var_os("LUBANCODE_BINARY").filter(|s| !s.is_empty()) {
        let p = PathBuf::from(env_bin);
        if is_exec(&p) {
            let b = is_bundled(&p);
            return Some((p, b));
        }
    }
    if let Some(enriched) = crate::daemon::build_sync_enriched_path() {
        for dir in std::env::split_paths(&enriched) {
            let candidate = dir.join(exe_name);
            if is_exec(&candidate) && !is_bundled(&candidate) {
                return Some((candidate, false));
            }
        }
    }
    for b in bundled {
        if is_exec(&b) {
            return Some((b, true));
        }
    }
    None
}

#[tauri::command]
pub async fn run_system_cli_update(
    app: AppHandle,
    custom_binary: Option<String>,
    prerelease: Option<bool>,
    dry_run: Option<bool>,
) -> Result<Value, String> {
    #[cfg(desktop)]
    {
        let Some((bin, is_bundled)) =
            find_system_cli_binary(&app, custom_binary.as_deref())
        else {
            return Ok(serde_json::json!({
                "ok": false,
                "exitCode": 1,
                "binaryPath": "",
                "isBundled": false,
                "output": "",
                "message": "未找到独立安装的 lubancode CLI，请直接升级 Studio 安装包或通过官方安装脚本安装 CLI。",
            }));
        };
        if is_bundled {
            return Ok(serde_json::json!({
                "ok": false,
                "exitCode": 1,
                "binaryPath": bin.to_string_lossy(),
                "isBundled": true,
                "output": "",
                "message": "当前仅检测到 Studio 内置只读内核，请下载新版 Studio 安装包以同步更新内置内核。",
            }));
        }

        let mut cmd = tokio::process::Command::new(&bin);
        cmd.arg("update");
        if dry_run.unwrap_or(false) {
            cmd.arg("--dry-run");
        }
        if prerelease.unwrap_or(false) {
            cmd.arg("--prerelease");
        }
        if let Some(enriched) = crate::daemon::build_sync_enriched_path() {
            cmd.env("PATH", enriched);
        }
        cmd.stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());

        let result = tokio::time::timeout(
            std::time::Duration::from_secs(180),
            cmd.output(),
        )
        .await;

        match result {
            Ok(Ok(output)) => {
                let mut combined = String::from_utf8_lossy(&output.stdout).into_owned();
                let stderr = String::from_utf8_lossy(&output.stderr);
                if !stderr.trim().is_empty() {
                    if !combined.is_empty() && !combined.ends_with('\n') {
                        combined.push('\n');
                    }
                    combined.push_str(&stderr);
                }
                if combined.len() > 16384 {
                    let mut cut = 16384;
                    while !combined.is_char_boundary(cut) {
                        cut -= 1;
                    }
                    combined.truncate(cut);
                    combined.push_str("\n...(输出已截断)");
                }
                let code = output.status.code().unwrap_or(-1);
                let ok = output.status.success();
                let msg = if ok {
                    if dry_run.unwrap_or(false) {
                        "系统 CLI 更新预演已完成".to_string()
                    } else {
                        "系统 CLI 更新已完成".to_string()
                    }
                } else {
                    format!("系统 CLI 更新失败（退出码 {code}）")
                };
                Ok(serde_json::json!({
                    "ok": ok,
                    "exitCode": code,
                    "binaryPath": bin.to_string_lossy(),
                    "isBundled": false,
                    "output": combined,
                    "message": msg,
                }))
            }
            Ok(Err(err)) => Ok(serde_json::json!({
                "ok": false,
                "exitCode": -1,
                "binaryPath": bin.to_string_lossy(),
                "isBundled": false,
                "output": "",
                "message": format!("启动 lubancode update 失败: {err}"),
            })),
            Err(_) => Ok(serde_json::json!({
                "ok": false,
                "exitCode": -1,
                "binaryPath": bin.to_string_lossy(),
                "isBundled": false,
                "output": "",
                "message": "系统 CLI 更新超时（超过 180 秒）",
            })),
        }
    }
    #[cfg(mobile)]
    {
        let _ = (app, custom_binary, prerelease, dry_run);
        Ok(serde_json::json!({
            "ok": false,
            "exitCode": 1,
            "binaryPath": "",
            "isBundled": false,
            "output": "",
            "message": "移动端不支持执行本地 CLI 更新",
        }))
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

    #[test]
    fn encodes_base64_and_validates_avatar_assets() {
        assert_eq!(encode_base64(b""), "");
        assert_eq!(encode_base64(b"f"), "Zg==");
        assert_eq!(encode_base64(b"fo"), "Zm8=");
        assert_eq!(encode_base64(b"foo"), "Zm9v");
        assert_eq!(encode_base64(b"foobar"), "Zm9vYmFy");

        assert!(is_safe_relative_ref("textures/main.png"));
        assert!(!is_safe_relative_ref("../secret.png"));
        assert!(!is_safe_relative_ref("/etc/passwd"));
        assert_eq!(image_mime_for_path(Path::new("a.PNG")), Some("image/png"));
        assert_eq!(image_mime_for_path(Path::new("a.exe")), None);

        let dir = std::env::temp_dir().join(format!(
            "lubancode_avatar_test_{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("tex")).unwrap();
        let png_stub = b"\x89PNG\r\n\x1a\n";
        std::fs::write(dir.join("tex").join("00.png"), png_stub).unwrap();
        std::fs::write(dir.join("happy.png"), png_stub).unwrap();
        let model_path = dir.join("linxi.model3.json");
        std::fs::write(
            &model_path,
            r#"{
              "FileReferences": {
                "Textures": ["../escape.png", "tex/00.png"],
                "Expressions": [{"Name": "smile"}],
                "Motions": {"Idle": []}
              }
            }"#,
        )
        .unwrap();

        let dir_val = load_local_avatar_asset(&dir).unwrap();
        assert_eq!(dir_val["kind"], "sprites");
        assert!(dir_val["sprites"]["happy"].as_str().unwrap().starts_with("data:image/png;base64,"));

        let l2d_val = load_local_avatar_asset(&model_path).unwrap();
        assert_eq!(l2d_val["kind"], "live2d");
        assert_eq!(l2d_val["expressions"][0], "smile");
        assert_eq!(l2d_val["motionGroups"][0], "Idle");
        assert!(l2d_val["previewUrl"].as_str().unwrap().starts_with("data:image/png;base64,"));

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn validates_release_urls_and_app_info() {
        assert!(is_allowed_release_url(
            "https://github.com/relic-yuexi/LubanCode/releases/tag/studio-v0.1.4"
        ));
        assert!(is_allowed_release_url(
            "https://github.com/relic-yuexi/LubanCode/releases/download/studio-v0.1.4/app.exe"
        ));
        assert!(!is_allowed_release_url(
            "http://github.com/relic-yuexi/LubanCode/releases/tag/studio-v0.1.4"
        ));
        assert!(!is_allowed_release_url("https://evil.example/LubanCode"));
        assert!(!is_allowed_release_url(
            "https://github.com/relic-yuexi/LubanCode/releases/tag/a b"
        ));
        assert!(!is_allowed_release_url(
            "https://github.com/relic-yuexi/LubanCode/releases/tag/a\0b"
        ));

        let info = get_app_info();
        assert_eq!(info["version"], env!("CARGO_PKG_VERSION"));
        assert!(!info["platform"].as_str().unwrap().is_empty());
    }

    #[cfg(desktop)]
    #[test]
    fn dialog_guard_prevents_reentrant_acquire_and_releases_on_drop() {
        let g1 = DialogGuard::try_acquire();
        assert!(g1.is_ok());
        assert!(DialogGuard::try_acquire().is_err());
        drop(g1);
        assert!(DialogGuard::try_acquire().is_ok());
    }
}
