mod capabilities;
mod config;
mod diagnostics;
mod hardware;
mod inspect;
mod paths;
mod play;
mod runner;
mod runtime;

use base64::Engine;
use serde_json::{json, Value};
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use tauri::{AppHandle, State};

pub struct AppState {
    pub config: Mutex<Value>,
    load_notes: Mutex<Vec<String>>,
    load_problem: Mutex<Option<String>>,
    /// `Value::Null` until the first capability query.
    pub caps: Mutex<Value>,
    hardware: Mutex<Option<Value>>,
    pub running: Mutex<Option<String>>,
}

fn snapshot(state: &AppState) -> Value {
    let runtime = runtime::describe(&runtime::locate(&state.config.lock().unwrap()));
    json!({
        "config": state.config.lock().unwrap().clone(),
        "loadNotes": state.load_notes.lock().unwrap().clone(),
        "loadProblem": state.load_problem.lock().unwrap().clone(),
        "appDir": paths::app_dir(),
        "configPath": paths::config_path(),
        "runtime": runtime,
        "running": state.running.lock().unwrap().clone(),
        "launcherVersion": env!("CARGO_PKG_VERSION"),
        "tauriVersion": tauri::VERSION,
    })
}

#[tauri::command]
fn get_state(state: State<'_, AppState>) -> Value {
    snapshot(&state)
}

/// Replace the configuration with the one the UI edited. Per-game `lastPlayed` / `lastGateRun` records
/// belong to the launcher and are kept from the stored configuration.
#[tauri::command]
fn save_config(state: State<'_, AppState>, config: Value) -> Result<Value, String> {
    let mut incoming = config;
    {
        let current = state.config.lock().unwrap();
        if let Some(games) = incoming["games"].as_array_mut() {
            for g in games {
                let stored = current["games"].as_array().and_then(|a| a.iter().find(|c| c["id"] == g["id"]));
                for field in ["lastPlayed", "lastGateRun"] {
                    g[field] = stored.map(|c| c[field].clone()).unwrap_or(Value::Null);
                }
            }
        }
    }
    // Normalizing completes defaults and re-validates against the schema.
    let (normalized, _) = config::normalize(&incoming.to_string())?;
    config::save(&normalized)?;
    let runtime_changed = runtime::locate(&state.config.lock().unwrap()) != runtime::locate(&normalized);
    *state.config.lock().unwrap() = normalized;
    if runtime_changed {
        *state.caps.lock().unwrap() = Value::Null;
    }
    Ok(snapshot(&state))
}

/// `scope` is "settings" (all settings back to defaults, library kept) or "all".
#[tauri::command]
fn reset_config(state: State<'_, AppState>, scope: String) -> Result<Value, String> {
    let mut cfg = state.config.lock().unwrap().clone();
    match scope.as_str() {
        "settings" => {
            cfg["global"]["settings"] = config::default_settings();
            cfg["profiles"] = json!([]);
            if let Some(games) = cfg["games"].as_array_mut() {
                for g in games {
                    g["overrides"] = json!({});
                    g["profileId"] = Value::Null;
                }
            }
        }
        "all" => cfg = config::default_config(),
        _ => return Err("unknown reset scope".into()),
    }
    config::save(&cfg)?;
    *state.config.lock().unwrap() = cfg;
    *state.caps.lock().unwrap() = Value::Null;
    paths::log(&format!("configuration reset ({scope})"));
    Ok(snapshot(&state))
}

#[tauri::command]
fn import_config(state: State<'_, AppState>, path: String) -> Result<Value, String> {
    let (cfg, notes) = config::read_for_import(Path::new(&path))?;
    config::save(&cfg)?;
    *state.config.lock().unwrap() = cfg;
    *state.caps.lock().unwrap() = Value::Null;
    *state.load_notes.lock().unwrap() = notes;
    paths::log("configuration imported");
    Ok(snapshot(&state))
}

#[tauri::command]
fn export_config(state: State<'_, AppState>, path: String) -> Result<(), String> {
    let cfg = state.config.lock().unwrap().clone();
    config::export_to(Path::new(&path), &cfg)
}

#[tauri::command]
fn get_effective_settings(state: State<'_, AppState>, game_id: Option<String>) -> Value {
    let cfg = state.config.lock().unwrap();
    config::effective_settings(&cfg, game_id.as_deref())
}

#[tauri::command]
async fn get_capabilities(state: State<'_, AppState>, refresh: bool) -> Result<Value, String> {
    if !refresh {
        let cached = state.caps.lock().unwrap().clone();
        if !cached.is_null() {
            return Ok(cached);
        }
    }
    let runtime = runtime::path_string(&runtime::locate(&state.config.lock().unwrap()));
    let result = tauri::async_runtime::spawn_blocking(move || capabilities::query(runtime.as_deref()))
        .await
        .map_err(|e| e.to_string())?;
    *state.caps.lock().unwrap() = result.clone();
    Ok(result)
}

#[tauri::command]
async fn get_hardware(state: State<'_, AppState>, refresh: bool) -> Result<Value, String> {
    if !refresh {
        if let Some(h) = state.hardware.lock().unwrap().clone() {
            return Ok(h);
        }
    }
    let h = tauri::async_runtime::spawn_blocking(hardware::collect).await.map_err(|e| e.to_string())?;
    *state.hardware.lock().unwrap() = Some(h.clone());
    Ok(h)
}

/// Run an application (the production invocation). The outcome arrives as the `play-finished` event.
#[tauri::command]
fn play_game(app: AppHandle, state: State<'_, AppState>, game_id: String) -> Result<Value, String> {
    play::play(&app, &state, &game_id)
}

/// The developer's compatibility gate run (developer tab of Diagnostics). The outcome arrives as the
/// `gate-finished` event.
#[tauri::command]
fn run_gate(app: AppHandle, state: State<'_, AppState>, game_id: String) -> Result<Value, String> {
    if state.config.lock().unwrap()["launcher"]["developerMode"] != true {
        return Err("The gate run is part of developer mode.".into());
    }
    runner::launch_gate(&app, &state, &game_id)
}

/// Ask the runtime what an executable is (reads the file, executes nothing) before it is added.
#[tauri::command]
async fn inspect_executable(state: State<'_, AppState>, path: String) -> Result<Value, String> {
    let located = runtime::locate(&state.config.lock().unwrap());
    let Some(runtime_path) = located.path else {
        return Ok(json!({ "available": false, "message": "The Project Zero runtime was not found.", "path": path, "fileName": inspect::file_name(&path) }));
    };
    tauri::async_runtime::spawn_blocking(move || inspect::inspect(&runtime_path, &path)).await.map_err(|e| e.to_string())
}

#[tauri::command]
fn list_runtime_files() -> Value {
    let list = |dir: PathBuf, ext: &str| -> Vec<Value> {
        let mut v: Vec<(std::time::SystemTime, Value)> = std::fs::read_dir(&dir)
            .into_iter()
            .flatten()
            .flatten()
            .filter(|e| e.path().extension().map(|x| x == ext).unwrap_or(false))
            .filter_map(|e| {
                let m = e.metadata().ok()?;
                let t = m.modified().ok()?;
                let modified: chrono::DateTime<chrono::Utc> = t.into();
                Some((t, json!({ "name": e.file_name().to_string_lossy(), "bytes": m.len(),
                                 "modifiedUtc": modified.to_rfc3339_opts(chrono::SecondsFormat::Secs, true) })))
            })
            .collect();
        v.sort_by(|a, b| b.0.cmp(&a.0));
        v.into_iter().map(|(_, j)| j).collect()
    };
    json!({ "reports": list(paths::reports_dir(), "json"), "logs": list(paths::logs_dir(), "log") })
}

/// Read a report or log from the launcher's own folders (plain file names only).
#[tauri::command]
fn read_runtime_file(kind: String, name: String) -> Result<String, String> {
    let dir = match kind.as_str() {
        "report" => paths::reports_dir(),
        "log" => paths::logs_dir(),
        _ => return Err("unknown file kind".into()),
    };
    if name.contains(['/', '\\']) || name.contains("..") {
        return Err("invalid file name".into());
    }
    let bytes = std::fs::read(dir.join(&name)).map_err(|e| format!("cannot read {name}: {e}"))?;
    let tail = if bytes.len() > 400_000 { &bytes[bytes.len() - 400_000..] } else { &bytes[..] };
    Ok(String::from_utf8_lossy(tail).into_owned())
}

#[tauri::command]
async fn export_diagnostics(state: State<'_, AppState>, path: String) -> Result<Value, String> {
    let cfg = state.config.lock().unwrap().clone();
    let caps = state.caps.lock().unwrap().clone();
    let hw = match state.hardware.lock().unwrap().clone() {
        Some(h) => h,
        None => hardware::collect(),
    };
    tauri::async_runtime::spawn_blocking(move || diagnostics::export(Path::new(&path), &cfg, &caps, &hw))
        .await
        .map_err(|e| e.to_string())?
}

/// Which of these paths exist as files.
#[tauri::command]
fn check_files(paths: Vec<String>) -> Vec<bool> {
    paths.iter().map(|p| Path::new(p).is_file()).collect()
}

/// A user-chosen artwork image as a data URL (png/jpg/webp/gif/bmp, up to 25 MB).
#[tauri::command]
fn read_image(path: String) -> Result<String, String> {
    let p = Path::new(&path);
    let ext = p.extension().and_then(|e| e.to_str()).map(str::to_ascii_lowercase).unwrap_or_default();
    let mime = match ext.as_str() {
        "png" => "image/png",
        "jpg" | "jpeg" => "image/jpeg",
        "webp" => "image/webp",
        "gif" => "image/gif",
        "bmp" => "image/bmp",
        _ => return Err("not an image file".into()),
    };
    let len = std::fs::metadata(p).map_err(|e| e.to_string())?.len();
    if len > 25 * 1024 * 1024 {
        return Err("the image is larger than 25 MB".into());
    }
    let bytes = std::fs::read(p).map_err(|e| e.to_string())?;
    Ok(format!("data:{mime};base64,{}", base64::engine::general_purpose::STANDARD.encode(bytes)))
}

/// The text with the user's profile folder, user name and computer name removed (for "Copy details").
#[tauri::command]
fn redact_text(text: String) -> String {
    diagnostics::redact(&text)
}

#[tauri::command]
fn log_ui_error(message: String) {
    paths::log(&format!("ui: {message}"));
}

pub fn run() {
    let loaded = config::load();
    paths::log(&format!("launcher {} started; notes={:?} problem={:?}", env!("CARGO_PKG_VERSION"), loaded.notes, loaded.problem));
    let state = AppState {
        config: Mutex::new(loaded.config),
        load_notes: Mutex::new(loaded.notes),
        load_problem: Mutex::new(loaded.problem),
        caps: Mutex::new(Value::Null),
        hardware: Mutex::new(None),
        running: Mutex::new(None),
    };
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(state)
        .invoke_handler(tauri::generate_handler![
            get_state,
            save_config,
            reset_config,
            import_config,
            export_config,
            get_effective_settings,
            get_capabilities,
            get_hardware,
            play_game,
            run_gate,
            inspect_executable,
            list_runtime_files,
            read_runtime_file,
            export_diagnostics,
            check_files,
            read_image,
            redact_text,
            log_ui_error,
        ])
        .run(tauri::generate_context!())
        .expect("error while running the Project Zero launcher");
}
