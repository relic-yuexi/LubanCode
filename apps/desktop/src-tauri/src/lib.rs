pub mod commands;
pub mod daemon;

use std::sync::Arc;

use daemon::DaemonManager;
#[cfg(desktop)]
use tauri::Manager;

#[cfg(desktop)]
fn show_main_window(app: &tauri::AppHandle) {
    if let Some(window) = app.get_webview_window("main") {
        let _ = window.show();
        let _ = window.unminimize();
        let _ = window.set_focus();
    } else {
        let handle = app.clone();
        tauri::async_runtime::spawn(async move {
            let _ = commands::open_secondary_window(handle, None, None, None).await;
        });
    }
}

#[cfg(desktop)]
fn setup_tray(app: &tauri::App) {
    use tauri::menu::{Menu, MenuItem, PredefinedMenuItem};
    use tauri::tray::{MouseButton, MouseButtonState, TrayIconBuilder, TrayIconEvent};

    let Ok(show_item) = MenuItem::with_id(app, "show", "Show Studio", true, None::<&str>) else {
        return;
    };
    let Ok(pet_item) =
        MenuItem::with_id(app, "companion-pet", "Toggle Companion Pet", true, None::<&str>)
    else {
        return;
    };
    let Ok(new_win_item) =
        MenuItem::with_id(app, "new-window", "New Window", true, None::<&str>)
    else {
        return;
    };
    let Ok(separator) = PredefinedMenuItem::separator(app) else {
        return;
    };
    let Ok(quit_item) = MenuItem::with_id(app, "quit", "Quit", true, None::<&str>) else {
        return;
    };
    let Ok(menu) =
        Menu::with_items(app, &[&show_item, &pet_item, &new_win_item, &separator, &quit_item])
    else {
        return;
    };

    let mut builder = TrayIconBuilder::with_id("lubancode-studio-tray")
        .menu(&menu)
        .tooltip("LubanCode Studio")
        .show_menu_on_left_click(false)
        .on_menu_event(|app, event| match event.id.as_ref() {
            "show" => show_main_window(app),
            "companion-pet" => {
                if let Some(win) = app.get_webview_window("companion-pet") {
                    let _ = win.close();
                } else {
                    let handle = app.clone();
                    tauri::async_runtime::spawn(async move {
                        let _ = commands::open_companion_pet_window(handle, Some(true)).await;
                    });
                }
            }
            "new-window" => {
                let handle = app.clone();
                tauri::async_runtime::spawn(async move {
                    let _ = commands::open_secondary_window(handle, None, None, None).await;
                });
            }
            "quit" => app.exit(0),
            _ => {}
        })
        .on_tray_icon_event(|tray, event| {
            if let TrayIconEvent::Click {
                button: MouseButton::Left,
                button_state: MouseButtonState::Up,
                ..
            } = event
            {
                show_main_window(tray.app_handle());
            }
        });

    if let Some(icon) = app.default_window_icon().cloned() {
        builder = builder.icon(icon);
    }

    if let Err(err) = builder.build(app) {
        eprintln!("[lubancode-studio] tray icon unavailable: {err}");
    }
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    let daemon_manager = Arc::new(DaemonManager::new());

    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .plugin(tauri_plugin_notification::init())
        .manage(daemon_manager)
        .setup(|app| {
            #[cfg(desktop)]
            setup_tray(app);
            let _ = app;
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![
            commands::daemon_status,
            commands::daemon_connect,
            commands::daemon_connect_remote,
            commands::daemon_disconnect,
            commands::daemon_rpc,
            commands::daemon_respond,
            commands::pick_project_folder,
            commands::pick_lubancode_binary,
            commands::pick_study_file,
            commands::send_companion_notification,
            commands::open_in_external,
            commands::open_secondary_window,
            commands::open_companion_pet_window,
            commands::close_companion_pet_window,
            commands::set_companion_pet_options,
            commands::focus_main_companion_window,
            commands::pick_avatar_asset,
            commands::read_local_avatar_asset,
            commands::get_app_info,
            commands::open_external_url,
            commands::run_system_cli_update,
        ])
        .run(tauri::generate_context!())
        .expect("error while running LubanCode Studio");
}
