//! Running an application: `<runtime> --play --exe <path> --expect-sha256 <digest> --result <file> ...`.
//!
//! No authorization manifest and no gate evaluation are involved here (that is `runner.rs`, the
//! developer's compatibility test). The runtime hashes the file itself and refuses to run one that
//! differs from the digest stored when the entry was added. The result document it writes is the
//! source of truth for how the run ended; the process exit code is the fallback when there is none.

use serde_json::{json, Value};
use std::fs;
use std::path::Path;
use std::process::{Command, Stdio};
use std::time::Instant;
use tauri::{AppHandle, Emitter, Manager};

use crate::{capabilities, paths, runtime, AppState};

/// Settings that belong to the compatibility test and must never reach a play run.
const GATE_ONLY_SETTINGS: [&str; 1] = ["advanced.timeoutMs"];
const MAX_DETAILS: usize = 20;

pub fn is_digest(s: &str) -> bool {
    s.len() == 64 && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

/// The runtime's command line for a play run. Optional arguments follow its capability report.
/// `--play` shows the application's window; nothing here limits the run's duration.
pub fn build_play_args(
    exe: &str,
    sha256: &str,
    result_path: &Path,
    config_path: &Path,
    data_dir: &Path,
    launch_arguments: &[String],
    allow_software_adapter: bool,
    caps: &Value,
) -> Vec<String> {
    let mut args: Vec<String> = vec![
        "--play".into(),
        "--exe".into(),
        exe.to_owned(),
        "--expect-sha256".into(),
        sha256.to_owned(),
        "--result".into(),
        result_path.to_string_lossy().into_owned(),
    ];
    if capabilities::is_supported(caps, "runtime.configFile") {
        args.push("--config".into());
        args.push(config_path.to_string_lossy().into_owned());
    }
    if capabilities::is_supported(caps, "runtime.dataDir") {
        args.push("--data-dir".into());
        args.push(data_dir.to_string_lossy().into_owned());
    }
    if allow_software_adapter && capabilities::is_supported(caps, "advanced.allowSoftwareAdapter") {
        args.push("--allow-software-adapter".into());
    }
    if !launch_arguments.is_empty() {
        args.push("--".into());
        args.extend(launch_arguments.iter().cloned());
    }
    args
}

/// How a play run ended, in the terms the launcher stores.
#[derive(Debug, PartialEq)]
pub struct PlayOutcome {
    /// "exited" | "not-started" | "faulted" | "stranded" | "unknown-exit"
    pub outcome: &'static str,
    /// The runtime classified the run diagnostic (unverified diagnostic parameters were supplied).
    pub diagnostic: bool,
    /// `{code, message, details, detailsTotal, guestFault}`; `None` for a run that ended normally.
    pub problem: Option<Value>,
}

fn problem(code: &str, message: &str, details: Vec<String>, total: u64, guest_fault: Value) -> Value {
    json!({ "code": code, "message": message, "details": details, "detailsTotal": total, "guestFault": guest_fault })
}

fn simple_problem(code: &str, message: &str) -> Value {
    problem(code, message, vec![], 0, Value::Null)
}

/// What the exit code alone says (the runtime wrote no usable result document).
fn from_exit_code(code: Option<i32>) -> PlayOutcome {
    let shown = code.map(|c| c.to_string()).unwrap_or_else(|| "none".into());
    let (outcome, problem) = match code {
        Some(0) => ("exited", None),
        Some(10) => (
            "not-started",
            Some(simple_problem("result-missing", "The runtime reported that the application did not start (exit code 10) and wrote no result document.")),
        ),
        Some(11) => ("faulted", Some(simple_problem("application-fault", "The application ended with an unhandled fault (exit code 11); the runtime wrote no result document."))),
        Some(12) => (
            "stranded",
            Some(simple_problem("threads-not-stopped", "Some threads of the application could not be stopped (exit code 12); the runtime wrote no result document.")),
        ),
        Some(2) => ("not-started", Some(simple_problem("internal-error", "The runtime rejected its command line (exit code 2); it wrote no result document."))),
        Some(3) => ("unknown-exit", Some(simple_problem("internal-error", "The runtime hit an internal error (exit code 3) and wrote no result document."))),
        _ => (
            "unknown-exit",
            Some(simple_problem("result-missing", &format!("The runtime ended with exit code {shown} and wrote no result document."))),
        ),
    };
    PlayOutcome { outcome, diagnostic: false, problem }
}

/// Interpret the result document (the source of truth) and, failing that, the exit code. An unknown
/// error code is kept as it is: the UI shows its message under a generic title.
pub fn interpret_result(doc: Option<&Value>, exit_code: Option<i32>) -> PlayOutcome {
    let Some(d) = doc.filter(|d| d["schema"] == "pz.play_result/1" && d["outcome"].is_string()) else {
        return from_exit_code(exit_code);
    };
    let diagnostic = d["run_classification"] == "diagnostic";
    let outcome: &'static str = match d["outcome"].as_str().unwrap_or_default() {
        "exited" => "exited",
        "not-started" => "not-started",
        "faulted" => "faulted",
        "stranded" => "stranded",
        _ => {
            // A word this launcher does not know: the exit code decides, the document's error is kept.
            let fallback = from_exit_code(exit_code);
            return PlayOutcome { diagnostic, problem: error_of(d).or(fallback.problem), outcome: fallback.outcome };
        }
    };
    let guest_fault = if d["guest_fault"].is_object() { d["guest_fault"].clone() } else { Value::Null };
    let mut problem = error_of(d);
    if problem.is_none() {
        problem = match outcome {
            "not-started" => Some(simple_problem("internal-error", "The runtime reported that the application did not start but gave no reason.")),
            "faulted" => Some(simple_problem("application-fault", "The application ended with an unhandled fault.")),
            "stranded" => Some(simple_problem("threads-not-stopped", "Some threads of the application could not be stopped.")),
            _ => None,
        };
    }
    if let Some(p) = problem.as_mut() {
        p["guestFault"] = guest_fault;
    }
    PlayOutcome { outcome, diagnostic, problem }
}

fn error_of(d: &Value) -> Option<Value> {
    let e = d["error"].as_object()?;
    let code = e.get("code").and_then(Value::as_str).filter(|c| !c.is_empty())?;
    let details: Vec<String> = e
        .get("details")
        .and_then(Value::as_array)
        .map(|a| a.iter().filter_map(|x| x.as_str().map(str::to_owned)).take(MAX_DETAILS).collect())
        .unwrap_or_default();
    let total = e.get("details_total").and_then(Value::as_u64).unwrap_or(0).max(details.len() as u64);
    let message = e.get("message").and_then(Value::as_str).unwrap_or_default();
    let fault = if d["guest_fault"].is_object() { d["guest_fault"].clone() } else { Value::Null };
    Some(problem(code, message, details, total, fault))
}

/// The record stored in the game's `lastPlayed` and sent to the UI. `problem` gets the files of the run.
pub fn build_record(
    started_utc: &str,
    finished_utc: &str,
    duration_seconds: f64,
    exit_code: Option<i32>,
    o: &PlayOutcome,
    result_path: Option<&Path>,
    log_path: Option<&Path>,
    err_log_path: Option<&Path>,
) -> Value {
    let problem = o.problem.clone().map(|mut p| {
        let s = |x: Option<&Path>| x.map(|x| json!(x)).unwrap_or(Value::Null);
        p["resultPath"] = s(result_path);
        p["logPath"] = s(log_path);
        p["errLogPath"] = s(err_log_path);
        p
    });
    json!({
        "startedUtc": started_utc,
        "finishedUtc": finished_utc,
        "durationSeconds": (duration_seconds * 10.0).round() / 10.0,
        "outcome": o.outcome,
        "diagnostic": o.diagnostic,
        "exitCode": exit_code,
        "problem": problem.unwrap_or(Value::Null),
    })
}

/// A run that never reached the runtime: the same record and event, so the UI has one path.
fn finish_early(app: &AppHandle, game_id: &str, game_name: &Value, code: &str, message: &str, release: bool) {
    let now = paths::now_utc();
    let o = PlayOutcome { outcome: "not-started", diagnostic: false, problem: Some(simple_problem(code, message)) };
    let record = build_record(&now, &now, 0.0, None, &o, None, None, None);
    paths::log(&format!("play game={game_id} not started: {code}: {message}"));
    runtime::record_run(app, game_id, "lastPlayed", record.clone());
    if release {
        if let Some(state) = app.try_state::<AppState>() {
            *state.running.lock().unwrap() = None;
        }
    }
    let _ = app.emit("play-finished", json!({ "gameId": game_id, "gameName": game_name, "record": record }));
}

/// What a finished play run amounts to: the result document if the runtime wrote one (else the exit
/// code), with the runtime's own stderr lines added to the technical details. The flag says whether a
/// readable result document existed.
pub fn outcome_of_run(exit_code: Option<i32>, result_path: &Path, err_path: &Path) -> (PlayOutcome, bool) {
    let doc: Option<Value> = fs::read_to_string(result_path).ok().and_then(|t| serde_json::from_str(&t).ok());
    let mut o = interpret_result(doc.as_ref(), exit_code);
    let stderr_lines: Vec<String> = fs::read_to_string(err_path)
        .unwrap_or_default()
        .lines()
        .map(|l| l.trim().to_owned())
        .filter(|l| !l.is_empty())
        .take(MAX_DETAILS)
        .collect();
    if let Some(p) = o.problem.as_mut() {
        if let Some(d) = p["details"].as_array_mut() {
            for l in &stderr_lines {
                if d.len() < MAX_DETAILS * 2 {
                    d.push(json!(format!("runtime: {l}")));
                }
            }
        }
    }
    (o, doc.is_some())
}

pub fn play(app: &AppHandle, state: &AppState, game_id: &str) -> Result<Value, String> {
    let config = state.config.lock().unwrap().clone();
    let game = config["games"]
        .as_array()
        .and_then(|a| a.iter().find(|g| g["id"] == game_id))
        .cloned()
        .ok_or("The application is not in the library.")?;
    let name = game["name"].clone();
    let exe = game["executablePath"].as_str().unwrap_or_default().to_owned();
    let Some(sha256) = game["executableSha256"].as_str().filter(|s| is_digest(s)).map(str::to_owned) else {
        return Err("The application has not been checked yet. Add it again or verify it first.".into());
    };

    let located = runtime::locate(&config);
    let Some(runtime_path) = runtime::path_string(&located) else {
        finish_early(app, game_id, &name, "runtime-not-found", "The Project Zero runtime was not found.", false);
        return Ok(Value::Null);
    };
    {
        let mut running = state.running.lock().unwrap();
        if running.is_some() {
            return Err("An application is already running.".into());
        }
        *running = Some(game_id.to_owned());
    }

    let caps = {
        let mut guard = state.caps.lock().unwrap();
        if guard.is_null() {
            *guard = capabilities::query(Some(&runtime_path));
        }
        guard.clone()
    };
    if !(capabilities::is_supported(&caps, "runtime.play") && capabilities::is_supported(&caps, "runtime.inspect")) {
        finish_early(app, game_id, &name, "runtime-unsupported", "This runtime version does not support running applications from the launcher.", true);
        return Ok(Value::Null);
    }
    if !Path::new(&exe).is_file() {
        finish_early(app, game_id, &name, "executable-unreadable", &format!("The file was not found: {exe}"), true);
        return Ok(Value::Null);
    }

    let _ = fs::create_dir_all(paths::reports_dir());
    let _ = fs::create_dir_all(paths::logs_dir());
    let (config_path, effective) = match runtime::write_effective_config(&config, game_id, &caps, &GATE_ONLY_SETTINGS, &paths::run_dir()) {
        Ok(x) => x,
        Err(e) => {
            finish_early(app, game_id, &name, "internal-error", &e, true);
            return Ok(Value::Null);
        }
    };
    let ts = runtime::stamp();
    let result_path = paths::reports_dir().join(format!("play-{game_id}-{ts}.json"));
    let log_path = paths::logs_dir().join(format!("run-{game_id}-{ts}.log"));
    let err_path = paths::logs_dir().join(format!("run-{game_id}-{ts}.err.log"));
    let launch_arguments: Vec<String> = game["launchArguments"].as_array().map(|a| a.iter().filter_map(|v| v.as_str().map(str::to_owned)).collect()).unwrap_or_default();
    let args = build_play_args(
        &exe,
        &sha256,
        &result_path,
        &config_path,
        &paths::data_dir(),
        &launch_arguments,
        effective["advanced"]["allowSoftwareAdapter"] == true,
        &caps,
    );

    let (log_file, log_err) = match (fs::File::create(&log_path), fs::File::create(&err_path)) {
        (Ok(a), Ok(b)) => (a, b),
        (Err(e), _) | (_, Err(e)) => {
            finish_early(app, game_id, &name, "internal-error", &format!("Could not create the run log: {e}"), true);
            return Ok(Value::Null);
        }
    };
    let mut cmd = Command::new(&runtime_path);
    cmd.args(&args).stdin(Stdio::null()).stdout(Stdio::from(log_file)).stderr(Stdio::from(log_err));
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000); // CREATE_NO_WINDOW: the runtime opens the application's own window
    }
    // The launch arguments are the user's; the digest and paths are not secrets. Log the command line.
    paths::log(&format!("play game={game_id} runtime={runtime_path} args={args:?}"));
    let started_utc = paths::now_utc();
    let started = Instant::now();
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            finish_early(app, game_id, &name, "runtime-not-started", &format!("The runtime could not be started: {e}"), true);
            return Ok(Value::Null);
        }
    };

    // Let the runtime bring the application window to the foreground (the launcher holds the focus now).
    #[cfg(windows)]
    unsafe {
        let _ = AllowSetForegroundWindow(child.id());
    }
    if config["launcher"]["minimizeWhilePlaying"] == true {
        if let Some(w) = app.get_webview_window("main") {
            let _ = w.minimize();
        }
    }
    let started_payload = json!({ "gameId": game_id, "gameName": name, "startedUtc": started_utc });
    let _ = app.emit("run-started", started_payload.clone());

    let app2 = app.clone();
    let game_id2 = game_id.to_owned();
    std::thread::spawn(move || {
        let status = child.wait();
        let duration = started.elapsed().as_secs_f64();
        let code = status.as_ref().ok().and_then(|s| s.code());
        let (o, have_doc) = outcome_of_run(code, &result_path, &err_path);
        let record = build_record(
            &started_utc,
            &paths::now_utc(),
            duration,
            code,
            &o,
            have_doc.then_some(result_path.as_path()),
            Some(log_path.as_path()),
            Some(err_path.as_path()),
        );
        paths::log(&format!("play finished game={game_id2} exit={code:?} outcome={} problem={}", o.outcome, record["problem"]["code"]));
        runtime::record_run(&app2, &game_id2, "lastPlayed", record.clone());
        if let Some(state) = app2.try_state::<AppState>() {
            *state.running.lock().unwrap() = None;
        }
        if let Some(w) = app2.get_webview_window("main") {
            let _ = w.unminimize();
            let _ = w.set_focus();
        }
        let _ = app2.emit("play-finished", json!({ "gameId": game_id2, "gameName": name, "record": record }));
    });
    Ok(started_payload)
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::Map;

    fn caps_with(keys: &[&str]) -> Value {
        let mut c = Map::new();
        for k in keys {
            c.insert((*k).to_owned(), json!({"supported": true}));
        }
        json!({"ok": true, "report": {"capabilities": c}})
    }

    const SHA: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    fn args(caps: &Value, software: bool, extra: &[String]) -> Vec<String> {
        build_play_args("C:/g/a.exe", SHA, Path::new("r.json"), Path::new("c.json"), Path::new("d"), extra, software, caps)
    }

    #[test]
    fn the_play_command_line_is_the_production_invocation() {
        let full = caps_with(&["runtime.play", "runtime.inspect", "runtime.configFile", "runtime.dataDir", "advanced.allowSoftwareAdapter"]);
        let a = args(&full, true, &["-a".into(), "b".into()]);
        assert_eq!(
            a,
            ["--play", "--exe", "C:/g/a.exe", "--expect-sha256", SHA, "--result", "r.json", "--config", "c.json", "--data-dir", "d", "--allow-software-adapter", "--", "-a", "b"]
        );
        // None of the gate / test arguments is ever part of a play run.
        for flag in ["--manifest", "--report", "--audit-only", "--require-gate", "--frames-to-capture", "--timeout-ms", "--window"] {
            assert!(!a.iter().any(|x| x == flag), "{flag} in {a:?}");
        }
    }

    #[test]
    fn optional_play_arguments_follow_the_capability_report() {
        let bare = args(&caps_with(&[]), true, &[]);
        assert_eq!(bare, ["--play", "--exe", "C:/g/a.exe", "--expect-sha256", SHA, "--result", "r.json"]);
        // The software adapter flag needs both the setting and the capability; no separator without arguments.
        let sw = caps_with(&["advanced.allowSoftwareAdapter"]);
        assert!(args(&sw, true, &[]).contains(&"--allow-software-adapter".to_owned()));
        assert!(!args(&sw, false, &[]).contains(&"--allow-software-adapter".to_owned()));
        assert!(!args(&caps_with(&[]), true, &[]).contains(&"--allow-software-adapter".to_owned()));
        assert!(!args(&sw, true, &[]).contains(&"--".to_owned()));
    }

    fn result(outcome: &str, error: Value) -> Value {
        json!({"schema": "pz.play_result/1", "runtime_baseline_commit": "x", "exe": "a.exe", "sha256": SHA, "started": outcome != "not-started",
               "outcome": outcome, "error": error, "guest_exit": null, "guest_fault": null, "run_classification": "standard",
               "unsupported_operations": {"total": 0, "listed": []}})
    }

    #[test]
    fn a_run_that_exited_normally_has_no_problem() {
        let mut d = result("exited", Value::Null);
        d["guest_exit"] = json!({"reason": "exit-process", "code": 7});
        let o = interpret_result(Some(&d), Some(0));
        assert_eq!((o.outcome, o.diagnostic, o.problem), ("exited", false, None));
    }

    #[test]
    fn every_error_code_of_the_contract_is_carried_through() {
        for code in [
            "executable-unreadable", "executable-too-large", "executable-changed", "packaged-container", "unsupported-executable",
            "missing-functions", "runtime-initialization-failed", "application-fault", "threads-not-stopped", "internal-error",
        ] {
            let d = result("not-started", json!({"code": code, "message": "technical", "details": [], "details_total": 0}));
            let o = interpret_result(Some(&d), Some(10));
            let p = o.problem.unwrap();
            assert_eq!((o.outcome, p["code"].as_str().unwrap(), p["message"].as_str().unwrap()), ("not-started", code, "technical"));
        }
    }

    #[test]
    fn missing_functions_keep_the_list_and_the_true_total() {
        let d = result("not-started", json!({"code": "missing-functions", "message": "m", "details": ["a!B", "c!D", 5], "details_total": 12}));
        let p = interpret_result(Some(&d), Some(10)).problem.unwrap();
        assert_eq!(p["details"], json!(["a!B", "c!D"]));
        assert_eq!(p["detailsTotal"], 12);
        // A total smaller than the list is corrected up; no total means the list's length.
        let d = result("not-started", json!({"code": "missing-functions", "message": "m", "details": ["a", "b", "c"], "details_total": 1}));
        assert_eq!(interpret_result(Some(&d), Some(10)).problem.unwrap()["detailsTotal"], 3);
        let d = result("not-started", json!({"code": "missing-functions", "message": "m", "details": ["a"]}));
        assert_eq!(interpret_result(Some(&d), Some(10)).problem.unwrap()["detailsTotal"], 1);
        // The list is capped.
        let many: Vec<String> = (0..50).map(|i| format!("f{i}")).collect();
        let d = result("not-started", json!({"code": "missing-functions", "message": "m", "details": many, "details_total": 50}));
        let p = interpret_result(Some(&d), Some(10)).problem.unwrap();
        assert_eq!((p["details"].as_array().unwrap().len(), p["detailsTotal"].clone()), (MAX_DETAILS, json!(50)));
    }

    #[test]
    fn an_unknown_error_code_is_kept_with_its_message() {
        let d = result("not-started", json!({"code": "something-new", "message": "the runtime says this", "details": [], "details_total": 0}));
        let p = interpret_result(Some(&d), Some(10)).problem.unwrap();
        assert_eq!((p["code"].clone(), p["message"].clone()), (json!("something-new"), json!("the runtime says this")));
    }

    #[test]
    fn faults_and_stranded_threads_are_problems_with_the_fault_facts() {
        let mut d = result("faulted", json!({"code": "application-fault", "message": "access violation", "details": [], "details_total": 0}));
        d["guest_fault"] = json!({"code": "access-violation", "address": "0x1000", "description": "read", "attributed_to": "guest"});
        let o = interpret_result(Some(&d), Some(11));
        assert_eq!(o.outcome, "faulted");
        assert_eq!(o.problem.unwrap()["guestFault"]["address"], "0x1000");
        // The error object is optional for these outcomes: the launcher supplies the code.
        let o = interpret_result(Some(&result("faulted", Value::Null)), Some(11));
        assert_eq!(o.problem.unwrap()["code"], "application-fault");
        let o = interpret_result(Some(&result("stranded", Value::Null)), Some(12));
        assert_eq!((o.outcome, o.problem.unwrap()["code"].clone()), ("stranded", json!("threads-not-stopped")));
        let o = interpret_result(Some(&result("not-started", Value::Null)), Some(10));
        assert_eq!(o.problem.unwrap()["code"], "internal-error");
    }

    #[test]
    fn a_diagnostic_run_is_marked_whatever_else_happened() {
        let mut d = result("exited", Value::Null);
        d["run_classification"] = json!("diagnostic");
        let o = interpret_result(Some(&d), Some(0));
        assert!(o.diagnostic && o.problem.is_none());
        let mut d = result("faulted", Value::Null);
        d["run_classification"] = json!("diagnostic");
        assert!(interpret_result(Some(&d), Some(11)).diagnostic);
    }

    #[test]
    fn without_a_result_document_the_exit_code_decides() {
        let o = interpret_result(None, Some(0));
        assert_eq!((o.outcome, o.problem), ("exited", None));
        for (code, outcome, problem_code) in [
            (Some(10), "not-started", "result-missing"),
            (Some(11), "faulted", "application-fault"),
            (Some(12), "stranded", "threads-not-stopped"),
            (Some(2), "not-started", "internal-error"),
            (Some(3), "unknown-exit", "internal-error"),
            (Some(77), "unknown-exit", "result-missing"),
            (None, "unknown-exit", "result-missing"),
        ] {
            let o = interpret_result(None, code);
            assert_eq!((o.outcome, o.problem.unwrap()["code"].clone()), (outcome, json!(problem_code)), "{code:?}");
        }
        // A document of another schema, or without an outcome, counts as no document.
        assert_eq!(interpret_result(Some(&json!({"schema": "other/1", "outcome": "exited"})), Some(11)).outcome, "faulted");
        assert_eq!(interpret_result(Some(&json!({"schema": "pz.play_result/1"})), Some(12)).outcome, "stranded");
        // An outcome word this launcher does not know: the exit code decides, the document's error is kept.
        let d = result("vanished", json!({"code": "internal-error", "message": "odd", "details": [], "details_total": 0}));
        let o = interpret_result(Some(&d), Some(3));
        assert_eq!((o.outcome, o.problem.unwrap()["message"].clone()), ("unknown-exit", json!("odd")));
    }

    #[test]
    fn the_stored_record_is_valid_against_the_configuration_schema() {
        let mut cfg = crate::config::default_config();
        let faulted = {
            let mut d = result("faulted", json!({"code": "application-fault", "message": "m", "details": ["x"], "details_total": 4}));
            d["guest_fault"] = json!({"code": "c", "address": "0x1"});
            interpret_result(Some(&d), Some(11))
        };
        let ok = interpret_result(Some(&result("exited", Value::Null)), Some(0));
        let early = PlayOutcome { outcome: "not-started", diagnostic: false, problem: Some(simple_problem("runtime-not-found", "m")) };
        for (o, exit, with_files) in [(&faulted, Some(11), true), (&ok, Some(0), true), (&early, None, false)] {
            let record = if with_files {
                build_record("2026-01-01T00:00:00Z", "2026-01-01T00:01:00Z", 61.234, exit, o, Some(Path::new("r.json")), Some(Path::new("l.log")), Some(Path::new("e.log")))
            } else {
                build_record("2026-01-01T00:00:00Z", "2026-01-01T00:00:00Z", 0.0, exit, o, None, None, None)
            };
            cfg["games"] = json!([{ "id": "g1", "name": "A", "executablePath": "C:\\a.exe", "executableSha256": SHA, "addedUtc": "2026-01-01T00:00:00Z",
                "manifestPath": null, "artworkPath": null, "launchArguments": [], "profileId": null, "overrides": {}, "lastPlayed": record, "lastGateRun": null }]);
            crate::config::validate(&cfg).unwrap_or_else(|e| panic!("{e:?} for {}", cfg["games"][0]["lastPlayed"]));
        }
        let r = build_record("a", "b", 61.234, Some(0), &ok, None, None, None);
        assert_eq!(r["durationSeconds"], 61.2);
        assert_eq!(r["problem"], Value::Null);
    }

    #[test]
    fn digests_are_64_lowercase_hex_characters() {
        assert!(is_digest(SHA));
        assert!(!is_digest(&SHA.to_uppercase()));
        assert!(!is_digest(&SHA[1..]));
        assert!(!is_digest(""));
    }
}

/// Against the real runtime and the project's own test guest. Runs only when `PZ_RUNTIME_EXE` and
/// `PZ_TEST_GUEST_EXE` are both set; skipped silently otherwise.
#[cfg(test)]
mod real_runtime_tests {
    use super::*;
    use crate::{config, inspect};

    fn real() -> Option<(String, String)> {
        let rt = std::env::var("PZ_RUNTIME_EXE").ok().filter(|s| !s.is_empty())?;
        let guest = std::env::var("PZ_TEST_GUEST_EXE").ok().filter(|s| !s.is_empty())?;
        Some((rt, guest))
    }

    /// The text of the UI's table for a code (the wording itself is TypeScript).
    fn ui_has_text_for(code: &str) -> bool {
        let src = include_str!("../../src/lib/problems.ts");
        let key = format!("\"{code}\": {{");
        src.find(&key).map(|i| {
            let block = &src[i..];
            let end = block.find("},").unwrap_or(block.len());
            let b = &block[..end];
            b.contains("title: \"") && b.contains("what: \"")
        }).unwrap_or(false)
    }

    fn run(runtime: &str, exe: &str, sha: &str, dir: &Path, tag: &str, caps: &Value) -> (Option<i32>, PlayOutcome, bool, Value) {
        let result = dir.join(format!("{tag}-result.json"));
        let log = dir.join(format!("{tag}.log"));
        let err = dir.join(format!("{tag}.err.log"));
        let cfg = dir.join(format!("{tag}-config.json"));
        let mut doc = config::default_config();
        doc["global"]["settings"] = json!({});
        config::export_to(&cfg, &doc).unwrap();
        let args = build_play_args(exe, sha, &result, &cfg, &dir.join("data"), &[], true, caps);
        let status = Command::new(runtime)
            .args(&args)
            .stdin(Stdio::null())
            .stdout(Stdio::from(fs::File::create(&log).unwrap()))
            .stderr(Stdio::from(fs::File::create(&err).unwrap()))
            .status()
            .expect("the runtime starts");
        let code = status.code();
        let (o, have_doc) = outcome_of_run(code, &result, &err);
        let record = build_record("2026-01-01T00:00:00Z", "2026-01-01T00:00:01Z", 1.0, code, &o, have_doc.then_some(result.as_path()), Some(&log), Some(&err));
        (code, o, have_doc, record)
    }

    #[test]
    fn the_real_runtime_inspects_and_plays_the_test_guest() {
        let Some((runtime, guest)) = real() else { return };
        let dir = std::env::temp_dir().join(format!("pz-real-play-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        // A copy in a folder of its own: there is no manifest next to it, and none is passed.
        let copy = dir.join("guest.exe");
        fs::copy(&guest, &copy).expect("copy the guest");
        let exe = copy.to_string_lossy().into_owned();

        // (a) the capability report enables Add and Play
        let caps = capabilities::query(Some(&runtime));
        assert_eq!(caps["ok"], true, "{}", caps["message"]);
        assert!(capabilities::is_supported(&caps, "runtime.play") && capabilities::is_supported(&caps, "runtime.inspect"));

        // (b) inspection
        let ins = inspect::inspect(Path::new(&runtime), &exe);
        assert_eq!((ins["available"].clone(), ins["runnable"].clone()), (json!(true), json!(true)), "{ins}");
        let sha = ins["sha256"].as_str().expect("a digest").to_owned();
        assert!(is_digest(&sha), "{sha}");
        assert_eq!(ins["problems"], json!([]));
        let text = dir.join("notes.txt");
        fs::write(&text, b"this is not an executable").unwrap();
        let bad = inspect::inspect(Path::new(&runtime), &text.to_string_lossy());
        println!("text file inspection: {bad}");
        assert_eq!((bad["available"].clone(), bad["runnable"].clone()), (json!(true), json!(false)), "{bad}");
        let first = bad["problems"][0]["code"].as_str().expect("a problem code");
        assert!(ui_has_text_for(first), "the UI has no text for {first}");

        // (c) a play run with the inspected digest
        let (code, ok, have_doc, rec_ok) = run(&runtime, &exe, &sha, &dir, "ok", &caps);
        println!("play ok: exit={code:?} doc={have_doc} outcome={} problem={:?} record={rec_ok}", ok.outcome, ok.problem);
        assert_eq!((code, have_doc, ok.outcome, ok.problem.is_none(), ok.diagnostic), (Some(0), true, "exited", true, false));

        // (d) the same with a wrong digest
        let wrong = "0".repeat(64);
        let (code, no, have_doc, rec_no) = run(&runtime, &exe, &wrong, &dir, "wrong", &caps);
        println!("play wrong digest: exit={code:?} doc={have_doc} outcome={} problem={:?}", no.outcome, no.problem);
        assert_eq!((code, have_doc, no.outcome), (Some(10), true, "not-started"));
        assert_eq!(no.problem.as_ref().unwrap()["code"], "executable-changed");
        assert!(ui_has_text_for("executable-changed"));

        // (e) both records are valid configuration
        let mut cfg = config::default_config();
        for rec in [&rec_ok, &rec_no] {
            cfg["games"] = json!([{ "id": "g1", "name": "Guest", "executablePath": exe, "executableSha256": sha, "addedUtc": "2026-01-01T00:00:00Z",
                "manifestPath": null, "artworkPath": null, "launchArguments": [], "profileId": null, "overrides": {}, "lastPlayed": rec, "lastGateRun": null }]);
            config::validate(&cfg).unwrap_or_else(|e| panic!("{e:?} for {rec}"));
        }
        let _ = fs::remove_dir_all(&dir);
    }
}

#[cfg(windows)]
#[link(name = "user32")]
extern "system" {
    fn AllowSetForegroundWindow(dw_process_id: u32) -> i32;
}
