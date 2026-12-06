//! What the two ways of starting the runtime (`play.rs`, `runner.rs`) share: where the runtime
//! executable is, the effective configuration file it is handed, and storing the outcome of a run.

use serde_json::{json, Map, Value};
use std::path::{Path, PathBuf};
use tauri::{AppHandle, Manager};

use crate::{capabilities, config, paths, AppState};

/// File name of the runtime executable.
pub const RUNTIME_FILE: &str = "pz_app_gate_runner.exe";
/// Environment variable that names the runtime executable.
pub const RUNTIME_ENV: &str = "PZ_RUNTIME_EXE";

/// Where the runtime executable was found.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Located {
    pub path: Option<PathBuf>,
    /// "override" | "environment" | "launcher-folder" | "runtime-folder"
    pub source: Option<&'static str>,
    /// The configured override named a file that does not exist (the search went on).
    pub override_missing: Option<String>,
}

fn existing(p: &str) -> Option<PathBuf> {
    let p = p.trim();
    if p.is_empty() {
        return None;
    }
    let path = PathBuf::from(p);
    path.is_file().then_some(path)
}

/// The lookup order, with every input given: the override of the configuration, the environment
/// variable, then `pz_app_gate_runner.exe` next to the launcher executable, then in a `runtime` folder
/// next to it. Nothing else is searched.
pub fn locate_in(override_path: Option<&str>, env_value: Option<&str>, launcher_dir: Option<&Path>) -> Located {
    let mut override_missing = None;
    if let Some(o) = override_path.map(str::trim).filter(|o| !o.is_empty()) {
        match existing(o) {
            Some(path) => return Located { path: Some(path), source: Some("override"), override_missing: None },
            None => override_missing = Some(o.to_owned()),
        }
    }
    if let Some(path) = env_value.and_then(existing) {
        return Located { path: Some(path), source: Some("environment"), override_missing };
    }
    if let Some(dir) = launcher_dir {
        let next_to = dir.join(RUNTIME_FILE);
        if next_to.is_file() {
            return Located { path: Some(next_to), source: Some("launcher-folder"), override_missing };
        }
        let in_folder = dir.join("runtime").join(RUNTIME_FILE);
        if in_folder.is_file() {
            return Located { path: Some(in_folder), source: Some("runtime-folder"), override_missing };
        }
    }
    Located { path: None, source: None, override_missing }
}

pub fn locate(config: &Value) -> Located {
    let launcher_dir = std::env::current_exe().ok().and_then(|p| p.parent().map(Path::to_path_buf));
    locate_in(config["runtime"]["executablePath"].as_str(), std::env::var(RUNTIME_ENV).ok().as_deref(), launcher_dir.as_deref())
}

/// The part of the application state the UI shows.
pub fn describe(located: &Located) -> Value {
    json!({
        "path": located.path.as_ref().map(|p| p.to_string_lossy().into_owned()),
        "source": located.source,
        "overrideMissing": located.override_missing,
        "fileName": RUNTIME_FILE,
    })
}

pub fn path_string(located: &Located) -> Option<String> {
    located.path.as_ref().map(|p| p.to_string_lossy().into_owned())
}

pub fn stamp() -> String {
    chrono::Utc::now().format("%Y%m%dT%H%M%SZ").to_string()
}

/// Write the configuration file the runtime is given with `--config`: a complete pz-config document
/// whose global settings are the effective ones of the game, restricted to what the runtime reports
/// as supported and without the keys in `leave_out`.
pub fn write_effective_config(config: &Value, game_id: &str, caps: &Value, leave_out: &[&str], dir: &Path) -> Result<(PathBuf, Value), String> {
    let effective = config::effective_settings(config, Some(game_id));
    let mut sent = Map::new();
    for key in config::setting_keys() {
        if leave_out.contains(&key.as_str()) || !capabilities::is_supported(caps, &key) {
            continue;
        }
        let (g, n) = key.split_once('.').unwrap();
        if let Some(v) = effective.get(g).and_then(|o| o.get(n)) {
            sent.entry(g.to_owned()).or_insert_with(|| json!({}))[n] = v.clone();
        }
    }
    let mut doc = config::default_config();
    doc["global"]["settings"] = Value::Object(sent);
    let _ = std::fs::create_dir_all(dir);
    let path = dir.join(format!("effective-{game_id}.json"));
    config::export_to(&path, &doc).map_err(|e| format!("Could not write the effective configuration: {e}"))?;
    Ok((path, effective))
}

/// Store the outcome of a run in the game's `field` (`lastPlayed` or `lastGateRun`).
pub fn record_run(app: &AppHandle, game_id: &str, field: &str, record: Value) {
    let Some(state) = app.try_state::<AppState>() else { return };
    let mut cfg = state.config.lock().unwrap();
    if let Some(g) = cfg["games"].as_array_mut().and_then(|a| a.iter_mut().find(|g| g["id"] == game_id)) {
        g[field] = record;
    }
    if let Err(e) = config::save(&cfg) {
        paths::log(&format!("could not save the {field} record: {e}"));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    fn scratch(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("pz-runtime-locate-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }
    fn touch(p: &Path) {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, b"x").unwrap();
    }

    #[test]
    fn lookup_order_is_override_environment_launcher_folder_runtime_folder() {
        let d = scratch("order");
        let over = d.join("over").join("custom.exe");
        let env = d.join("env").join("pz.exe");
        let launcher = d.join("launcher");
        let beside = launcher.join(RUNTIME_FILE);
        let folder = launcher.join("runtime").join(RUNTIME_FILE);
        for p in [&over, &env, &beside, &folder] {
            touch(p);
        }
        let s = |p: &Path| p.to_string_lossy().into_owned();

        let all = locate_in(Some(&s(&over)), Some(&s(&env)), Some(&launcher));
        assert_eq!((all.path.as_deref(), all.source), (Some(over.as_path()), Some("override")));
        let no_override = locate_in(None, Some(&s(&env)), Some(&launcher));
        assert_eq!((no_override.path.as_deref(), no_override.source), (Some(env.as_path()), Some("environment")));
        let beside_only = locate_in(Some("  "), None, Some(&launcher));
        assert_eq!((beside_only.path.as_deref(), beside_only.source), (Some(beside.as_path()), Some("launcher-folder")));
        fs::remove_file(&beside).unwrap();
        let folder_only = locate_in(None, Some(""), Some(&launcher));
        assert_eq!((folder_only.path.as_deref(), folder_only.source), (Some(folder.as_path()), Some("runtime-folder")));
        fs::remove_file(&folder).unwrap();
        let none = locate_in(None, None, Some(&launcher));
        assert_eq!((none.path, none.source), (None, None));
        assert_eq!(locate_in(None, None, None).path, None);
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn a_missing_override_or_environment_file_does_not_stop_the_search() {
        let d = scratch("missing");
        let launcher = d.join("launcher");
        touch(&launcher.join(RUNTIME_FILE));
        let gone = d.join("gone.exe").to_string_lossy().into_owned();
        let found = locate_in(Some(&gone), Some(&gone), Some(&launcher));
        assert_eq!(found.source, Some("launcher-folder"));
        assert_eq!(found.override_missing.as_deref(), Some(gone.as_str()));
        // Other folders are not searched: a runtime in a sibling folder is not found.
        let other = d.join("other");
        touch(&other.join(RUNTIME_FILE));
        assert_eq!(locate_in(None, None, Some(&d.join("empty"))).path, None);
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn the_effective_configuration_keeps_only_supported_keys_and_leaves_out_the_given_ones() {
        let dir = std::env::temp_dir().join(format!("pz-runtime-effective-{}", std::process::id()));
        let mut cfg = config::default_config();
        cfg["global"]["settings"]["advanced"]["timeoutMs"] = json!(5000);
        cfg["games"] = json!([{ "id": "g1", "name": "A", "executablePath": "C:\\a.exe", "manifestPath": null, "artworkPath": null,
            "launchArguments": [], "profileId": null, "overrides": {}, "lastPlayed": null }]);
        let caps = json!({"ok": true, "report": {"capabilities": {
            "advanced.timeoutMs": {"supported": true}, "advanced.logLevel": {"supported": true}, "graphics.hdr": {"supported": false, "reason": "x"}}}});
        let (path, _) = write_effective_config(&cfg, "g1", &caps, &["advanced.timeoutMs"], &dir).unwrap();
        let written: Value = serde_json::from_str(&fs::read_to_string(&path).unwrap()).unwrap();
        let advanced = &written["global"]["settings"]["advanced"];
        assert!(advanced.get("timeoutMs").is_none(), "the gate time limit must never reach a play run: {advanced}");
        assert_eq!(advanced["logLevel"], "info");
        assert!(written["global"]["settings"].get("graphics").is_none());
        let (path2, _) = write_effective_config(&cfg, "g1", &caps, &[], &dir).unwrap();
        let again: Value = serde_json::from_str(&fs::read_to_string(&path2).unwrap()).unwrap();
        assert_eq!(again["global"]["settings"]["advanced"]["timeoutMs"], 5000);
        let _ = fs::remove_dir_all(&dir);
    }
}
