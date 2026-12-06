//! Starting the runtime as a separate process and interpreting how it ended.
//!
//! The runtime today is `pz_app_gate_runner --exe <game> [--manifest <m>] [--report <r>] ...`.
//! The launcher waits for it on a helper thread that blocks in `wait()`: no polling, no timers.

use serde_json::{json, Map, Value};
use std::fs;
use std::process::{Command, Stdio};
use std::time::Instant;
use tauri::{AppHandle, Emitter, Manager};

use crate::{capabilities, config, paths, AppState};

/// Exit code of the gate runner -> (outcome id, explanation).
pub fn describe_exit(code: Option<i32>) -> (&'static str, &'static str) {
    match code {
        Some(0) => ("passed", "The run finished and every gate the runtime evaluated passed."),
        Some(1) => ("gate-failed", "The runtime stopped the run: a gate failed."),
        Some(2) => ("usage-error", "The runtime rejected its command line (usage error)."),
        Some(3) => ("runner-error", "The runtime hit an internal error (for example it could not write its report or create a graphics provider)."),
        Some(4) => ("passed-with-fault", "The gate condition was met, but the game ended by an unhandled fault."),
        Some(5) => ("passed-with-stranded-threads", "The gate condition was met, but some game threads could not be stopped."),
        Some(6) => ("diagnostic", "A diagnostic run: the gates were judged, but diagnostic texture swizzle parameters were supplied (not verified against console hardware). This is not a verified pass and not evidence of console compatibility."),
        Some(_) => ("unknown-exit", "The runtime ended with an exit code the launcher does not know."),
        None => ("unknown-exit", "The runtime was terminated without an exit code."),
    }
}

/// Reduce a `pz.app_gate_report/1` document to what the launcher stores and shows.
pub fn summarize_report(report: &Value) -> (Value, Vec<Value>) {
    let gates = report["gates"].as_array().cloned().unwrap_or_default();
    let failed: Vec<Value> = gates
        .iter()
        .filter(|g| g["state"] == "Failed")
        .map(|g| {
            json!({
                "id": g["id"],
                "summary": g["summary"],
                "diagnostics": g["diagnostics"].as_array().map(|d| d.iter().take(8).cloned().collect::<Vec<_>>()).unwrap_or_default(),
            })
        })
        .collect();
    let compat = json!({
        "allEvaluatedGatesPassed": report["all_evaluated_gates_passed"].as_bool().unwrap_or(false),
        "highestPassedGate": report["highest_passed_gate"].clone(),
        // The report's own classification (diagnostic texture swizzle parameters supplied) whatever the exit code.
        "diagnostic": report["run_classification"] == "diagnostic",
        "firstFailedGate": failed.first().map(|f| f["id"].clone()).unwrap_or(Value::Null),
        "firstFailedSummary": failed.first().map(|f| f["summary"].clone()).unwrap_or(Value::Null),
    });
    (compat, failed)
}

/// What the runner wrote on stderr: the (trimmed, non-empty) lines, and the setting keys among them
/// that it reported as "not applied by this runtime".
pub fn parse_stderr(text: &str) -> (Vec<String>, Vec<String>) {
    let lines: Vec<String> = text.lines().map(|l| l.trim().to_owned()).filter(|l| !l.is_empty()).collect();
    let mut keys: Vec<String> = Vec::new();
    for l in &lines {
        // "pz_app_gate_runner: setting <group.name> is not applied by this runtime"
        if let Some(rest) = l.split("setting ").nth(1) {
            if let Some(key) = rest.strip_suffix(" is not applied by this runtime") {
                let key = key.trim();
                if !key.is_empty() && !keys.iter().any(|k| k == key) {
                    keys.push(key.to_owned());
                }
            }
        }
    }
    (lines, keys)
}

fn stamp() -> String {
    chrono::Utc::now().format("%Y%m%dT%H%M%SZ").to_string()
}

/// The runtime's command line for Play. Optional arguments follow the runtime's capability report;
/// `--window` shows the game's window (without it the runtime never shows one - that default is for
/// gate evaluation and tests, so Play always asks for it). `--data-dir` names the folder for the
/// titles' persistent data. Capability / diagnostic invocations (`--capabilities-json`) are made
/// elsewhere and stay as they are.
fn build_run_args(
    game: &Value,
    exe: &str,
    report_path: &std::path::Path,
    effective_path: &std::path::Path,
    data_dir: &std::path::Path,
    effective: &Value,
    caps: &Value,
) -> Vec<String> {
    let mut args: Vec<String> = vec!["--exe".into(), exe.to_owned()];
    if let Some(m) = game["manifestPath"].as_str().filter(|s| !s.is_empty()) {
        args.push("--manifest".into());
        args.push(m.into());
    }
    args.push("--report".into());
    args.push(report_path.to_string_lossy().into_owned());
    if capabilities::is_supported(caps, "advanced.allowSoftwareAdapter") && effective["advanced"]["allowSoftwareAdapter"] == true {
        args.push("--allow-software-adapter".into());
    }
    if capabilities::is_supported(caps, "advanced.timeoutMs") {
        if let Some(ms) = effective["advanced"]["timeoutMs"].as_u64().filter(|&m| m > 0) {
            args.push("--timeout-ms".into());
            args.push(ms.to_string());
        }
    }
    if capabilities::is_supported(caps, "runtime.configFile") {
        args.push("--config".into());
        args.push(effective_path.to_string_lossy().into_owned());
    }
    if capabilities::is_supported(caps, "runtime.window") {
        args.push("--window".into());
    }
    if capabilities::is_supported(caps, "runtime.dataDir") {
        args.push("--data-dir".into());
        args.push(data_dir.to_string_lossy().into_owned());
    }
    if let Some(extra) = game["launchArguments"].as_array().filter(|a| !a.is_empty()) {
        args.push("--".into());
        args.extend(extra.iter().filter_map(|v| v.as_str().map(str::to_owned)));
    }
    args
}

pub fn launch(app: &AppHandle, state: &AppState, game_id: &str) -> Result<Value, String> {
    let config = state.config.lock().unwrap().clone();
    let game = config["games"]
        .as_array()
        .and_then(|a| a.iter().find(|g| g["id"] == game_id))
        .cloned()
        .ok_or("The game is not in the library.")?;
    let runtime = config["runtime"]["executablePath"]
        .as_str()
        .filter(|s| !s.trim().is_empty())
        .ok_or("No runtime executable is configured. Choose one in Settings.")?
        .to_owned();
    if !std::path::Path::new(&runtime).is_file() {
        return Err(format!("The runtime executable was not found: {runtime}"));
    }
    let exe = game["executablePath"].as_str().unwrap_or_default().to_owned();
    if !std::path::Path::new(&exe).is_file() {
        return Err(format!("The game executable was not found: {exe}"));
    }

    {
        let mut running = state.running.lock().unwrap();
        if running.is_some() {
            return Err("A game is already running.".into());
        }
        *running = Some(game_id.to_owned());
    }
    let release = |state: &AppState| *state.running.lock().unwrap() = None;

    // Capabilities decide which optional arguments and which settings reach the runtime.
    let caps = {
        let mut guard = state.caps.lock().unwrap();
        if guard.is_null() {
            *guard = capabilities::query(Some(&runtime));
        }
        guard.clone()
    };
    let effective = config::effective_settings(&config, Some(game_id));

    // Only settings the runtime reports as supported are sent.
    let mut sent = Map::new();
    for key in config::setting_keys() {
        if !capabilities::is_supported(&caps, &key) {
            continue;
        }
        let (g, n) = key.split_once('.').unwrap();
        if let Some(v) = effective.get(g).and_then(|o| o.get(n)) {
            sent.entry(g.to_owned()).or_insert_with(|| json!({}))[n] = v.clone();
        }
    }
    // A complete pz-config document whose global settings are the effective, supported ones.
    let mut effective_doc = config::default_config();
    effective_doc["global"]["settings"] = Value::Object(sent);

    let ts = stamp();
    let _ = fs::create_dir_all(paths::run_dir());
    let _ = fs::create_dir_all(paths::reports_dir());
    let _ = fs::create_dir_all(paths::logs_dir());
    let effective_path = paths::run_dir().join(format!("effective-{game_id}.json"));
    if let Err(e) = config::export_to(&effective_path, &effective_doc) {
        release(state);
        return Err(format!("Could not write the effective configuration: {e}"));
    }
    let report_path = paths::reports_dir().join(format!("{game_id}-{ts}.json"));
    let log_path = paths::logs_dir().join(format!("run-{game_id}-{ts}.log"));
    // The runtime's stderr (usage errors, settings it did not apply) is kept apart from its report
    // text so the launcher can show it to the user after the run.
    let err_path = paths::logs_dir().join(format!("run-{game_id}-{ts}.err.log"));

    let args = build_run_args(&game, &exe, &report_path, &effective_path, &paths::data_dir(), &effective, &caps);

    let started_utc = paths::now_utc();
    let log_file = fs::File::create(&log_path).map_err(|e| {
        release(state);
        format!("Could not create the run log: {e}")
    })?;
    let log_err = fs::File::create(&err_path).map_err(|e| {
        release(state);
        format!("Could not create the run error log: {e}")
    })?;
    let mut cmd = Command::new(&runtime);
    cmd.args(&args).stdin(Stdio::null()).stdout(Stdio::from(log_file)).stderr(Stdio::from(log_err));
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000); // CREATE_NO_WINDOW: the runtime opens its own window when it needs one
    }
    paths::log(&format!("launch game={game_id} runtime={runtime} args={args:?}"));
    let started = Instant::now();
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            release(state);
            let msg = format!("The runtime could not be started: {e}");
            record_last_played(app, game_id, json!({
                "startedUtc": started_utc, "finishedUtc": paths::now_utc(), "durationSeconds": 0,
                "outcome": "not-started", "exitCode": Value::Null, "reportPath": Value::Null, "compatibility": Value::Null,
            }));
            return Err(msg);
        }
    };

    if config["launcher"]["minimizeWhilePlaying"] == true {
        if let Some(w) = app.get_webview_window("main") {
            let _ = w.minimize();
        }
    }
    let started_payload = json!({ "gameId": game_id, "gameName": game["name"], "startedUtc": started_utc, "logPath": log_path, "reportPath": report_path });
    let _ = app.emit("run-started", started_payload.clone());

    let app2 = app.clone();
    let game_id2 = game_id.to_owned();
    let game_name = game["name"].clone();
    std::thread::spawn(move || {
        let status = child.wait();
        let duration = started.elapsed().as_secs_f64();
        let code = status.as_ref().ok().and_then(|s| s.code());
        let (outcome, explanation) = describe_exit(code);
        let report: Option<Value> = fs::read_to_string(&report_path).ok().and_then(|t| serde_json::from_str(&t).ok());
        let (compat, failed) = report.as_ref().map(summarize_report).unwrap_or((Value::Null, vec![]));
        let have_report = report.is_some();
        let (stderr_lines, not_applied) = parse_stderr(&fs::read_to_string(&err_path).unwrap_or_default());
        let gates: Vec<Value> = report
            .as_ref()
            .and_then(|r| r["gates"].as_array())
            .map(|a| a.iter().map(|g| json!({ "id": g["id"], "state": g["state"], "summary": g["summary"] })).collect())
            .unwrap_or_default();
        paths::log(&format!("run finished game={game_id2} exit={code:?} outcome={outcome} report={have_report} stderrLines={} notApplied={not_applied:?}", stderr_lines.len()));
        record_last_played(&app2, &game_id2, json!({
            "startedUtc": started_utc,
            "finishedUtc": paths::now_utc(),
            "durationSeconds": (duration * 10.0).round() / 10.0,
            "outcome": outcome,
            "exitCode": code,
            "reportPath": if have_report { json!(report_path) } else { Value::Null },
            "compatibility": compat,
        }));
        if let Some(state) = app2.try_state::<AppState>() {
            *state.running.lock().unwrap() = None;
        }
        if let Some(w) = app2.get_webview_window("main") {
            let _ = w.unminimize();
            let _ = w.set_focus();
        }
        let _ = app2.emit("run-finished", json!({
            "gameId": game_id2,
            "gameName": game_name,
            "outcome": outcome,
            "message": explanation,
            "exitCode": code,
            "durationSeconds": duration,
            "reportPath": if have_report { json!(report_path) } else { Value::Null },
            "logPath": log_path,
            "errLogPath": err_path,
            "stderrLines": stderr_lines.iter().take(20).collect::<Vec<_>>(),
            "notApplied": not_applied,
            "gates": gates,
            "compatibility": compat,
            "failedGates": failed,
            "guestFault": report.as_ref().map(|r| r["guest_fault"].clone()).unwrap_or(Value::Null),
            "reportMissing": !have_report,
        }));
    });
    Ok(started_payload)
}

fn record_last_played(app: &AppHandle, game_id: &str, last: Value) {
    let Some(state) = app.try_state::<AppState>() else { return };
    let mut cfg = state.config.lock().unwrap();
    if let Some(g) = cfg["games"].as_array_mut().and_then(|a| a.iter_mut().find(|g| g["id"] == game_id)) {
        g["lastPlayed"] = last;
    }
    if let Err(e) = config::save(&cfg) {
        paths::log(&format!("could not save last-played record: {e}"));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn exit_codes_map_to_outcomes() {
        assert_eq!(describe_exit(Some(0)).0, "passed");
        assert_eq!(describe_exit(Some(1)).0, "gate-failed");
        assert_eq!(describe_exit(Some(6)).0, "diagnostic");
        assert_eq!(describe_exit(Some(9)).0, "unknown-exit");
        assert_eq!(describe_exit(None).0, "unknown-exit");
    }

    #[test]
    fn stderr_names_settings_that_were_not_applied() {
        let text = "pz_app_gate_runner: setting graphics.hdr is not applied by this runtime\r\n\npz_app_gate_runner: setting audio.masterVolume is not applied by this runtime\npz_app_gate_runner: setting graphics.hdr is not applied by this runtime\nsomething else\n";
        let (lines, keys) = parse_stderr(text);
        assert_eq!(keys, vec!["graphics.hdr", "audio.masterVolume"]);
        assert_eq!(lines.len(), 4);
        assert!(lines[0].ends_with("not applied by this runtime"));
        assert_eq!(parse_stderr("").0.len(), 0);
        assert!(parse_stderr("pz_app_gate_runner: --timeout-ms needs a positive number\n").1.is_empty());
    }

    fn caps_with(keys: &[&str]) -> Value {
        let mut c = Map::new();
        for k in keys {
            c.insert((*k).to_owned(), json!({"supported": true}));
        }
        json!({"ok": true, "report": {"capabilities": c}})
    }

    #[test]
    fn play_command_line_shows_the_window_and_keeps_the_other_arguments() {
        let game = json!({"manifestPath": "C:/x", "launchArguments": ["-a", "b"]});
        let effective = json!({"advanced": {"allowSoftwareAdapter": true, "timeoutMs": 5000}});
        let caps = caps_with(&["runtime.configFile", "runtime.window", "advanced.allowSoftwareAdapter", "advanced.timeoutMs"]);
        let args = build_run_args(
            &game,
            "C:/x",
            std::path::Path::new("C:/x"),
            std::path::Path::new("C:/x"),
            std::path::Path::new("C:/d"),
            &effective,
            &caps,
        );
        assert_eq!(args.iter().filter(|a| a.as_str() == "--window").count(), 1, "{args:?}");
        // The guest's own arguments come after the separator; --window is a runtime argument.
        let sep = args.iter().position(|a| a == "--").unwrap();
        assert!(args.iter().position(|a| a == "--window").unwrap() < sep);
        assert_eq!(&args[sep + 1..], ["-a", "b"]);
        assert_eq!(&args[..2], ["--exe", "C:/x"]);
        for flag in ["--manifest", "--report", "--allow-software-adapter", "--timeout-ms", "--config"] {
            assert!(args.iter().any(|a| a == flag), "{flag} missing in {args:?}");
        }
    }

    #[test]
    fn play_command_line_follows_the_capability_report() {
        let game = json!({});
        let effective = json!({"advanced": {"allowSoftwareAdapter": false, "timeoutMs": 0}});
        let path = std::path::Path::new("x");
        // A runtime that does not report the window capability is not given the flag.
        let data = std::path::Path::new("d");
        let none = build_run_args(&game, "g.exe", path, path, data, &effective, &caps_with(&[]));
        assert_eq!(none, ["--exe", "g.exe", "--report", "x"]);
        let with = build_run_args(&game, "g.exe", path, path, data, &effective, &caps_with(&["runtime.window"]));
        assert_eq!(with, ["--exe", "g.exe", "--report", "x", "--window"]);
        // The data directory is passed only to a runtime that takes it.
        let both = build_run_args(&game, "g.exe", path, path, data, &effective, &caps_with(&["runtime.window", "runtime.dataDir"]));
        assert_eq!(both, ["--exe", "g.exe", "--report", "x", "--window", "--data-dir", "d"]);
    }

    #[test]
    fn report_summary_finds_first_failed_gate() {
        let r = json!({"all_evaluated_gates_passed": false, "highest_passed_gate": null, "gates": [
            {"id":"G1","state":"Failed","summary":"no manifest","diagnostics":[{"code":"c","message":"m","module":"","symbol":""}]},
            {"id":"G2","state":"NotReached","summary":"","diagnostics":[]}]});
        let (c, failed) = summarize_report(&r);
        assert_eq!(c["firstFailedGate"], "G1");
        assert_eq!(c["allEvaluatedGatesPassed"], false);
        assert_eq!(c["diagnostic"], false);
        // A diagnostic report stays diagnostic whatever the exit code made of it (fault, stranded threads, failure).
        let d = json!({"run_classification": "diagnostic", "all_evaluated_gates_passed": true, "highest_passed_gate": "G7", "gates": []});
        assert_eq!(summarize_report(&d).0["diagnostic"], true);
        assert_eq!(summarize_report(&json!({"run_classification": "standard", "gates": []})).0["diagnostic"], false);
        assert_eq!(failed.len(), 1);
    }
}
