//! Locations under `%APPDATA%\ProjectZero` and the launcher log.

use std::fs::{self, OpenOptions};
use std::io::Write;
use std::path::PathBuf;

pub fn app_dir() -> PathBuf {
    // PZ_APPDATA_DIR exists for tests; normal runs use %APPDATA%\ProjectZero.
    if let Some(dir) = std::env::var_os("PZ_APPDATA_DIR") {
        return PathBuf::from(dir);
    }
    let base = std::env::var_os("APPDATA").map(PathBuf::from).unwrap_or_else(std::env::temp_dir);
    base.join("ProjectZero")
}

pub fn config_path() -> PathBuf {
    app_dir().join("config.json")
}
pub fn reports_dir() -> PathBuf {
    app_dir().join("reports")
}
pub fn logs_dir() -> PathBuf {
    app_dir().join("logs")
}
pub fn run_dir() -> PathBuf {
    app_dir().join("run")
}
/// Where the runtime keeps what console titles store persistently (one folder per title id).
pub fn data_dir() -> PathBuf {
    app_dir().join("data")
}
pub fn launcher_log_path() -> PathBuf {
    logs_dir().join("launcher.log")
}

pub fn now_utc() -> String {
    chrono::Utc::now().to_rfc3339_opts(chrono::SecondsFormat::Secs, true)
}

/// Append one line to the launcher log. Failures are ignored: logging must never break the app.
pub fn log(message: &str) {
    let path = launcher_log_path();
    let _ = fs::create_dir_all(logs_dir());
    if fs::metadata(&path).map(|m| m.len() > 1_000_000).unwrap_or(false) {
        let _ = fs::rename(&path, logs_dir().join("launcher.old.log"));
    }
    if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(&path) {
        let _ = writeln!(f, "{} {}", now_utc(), message);
    }
}
