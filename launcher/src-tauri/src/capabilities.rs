//! Runtime capability report: run `<runtime> --capabilities-json`, validate stdout against
//! `schemas/pz-capabilities.schema.json`. Anything that goes wrong means "nothing is supported".

use serde_json::{json, Value};
use std::io::Read;
use std::path::Path;
use std::process::{Command, Stdio};
use std::sync::{mpsc, OnceLock};
use std::time::Duration;

const SCHEMA_TEXT: &str = include_str!("../../../schemas/pz-capabilities.schema.json");
const TIMEOUT: Duration = Duration::from_secs(10);
const MAX_OUTPUT: u64 = 1 << 20;

fn validator() -> &'static jsonschema::Validator {
    static V: OnceLock<jsonschema::Validator> = OnceLock::new();
    V.get_or_init(|| {
        let schema: Value = serde_json::from_str(SCHEMA_TEXT).expect("embedded capability schema is valid JSON");
        jsonschema::validator_for(&schema).expect("embedded capability schema compiles")
    })
}

/// `report` is `Some` only when the runtime answered and the answer validated.
pub fn query(runtime: Option<&str>) -> Value {
    let checked = crate::paths::now_utc();
    let fail = |message: String| {
        crate::paths::log(&format!("capabilities: {message}"));
        json!({ "ok": false, "message": message, "report": Value::Null, "runtimePath": runtime, "checkedUtc": checked })
    };
    let Some(path) = runtime.filter(|p| !p.trim().is_empty()) else {
        return fail("No runtime executable is configured (Settings).".into());
    };
    if !Path::new(path).is_file() {
        return fail(format!("The runtime executable was not found: {path}"));
    }

    let mut cmd = Command::new(path);
    cmd.arg("--capabilities-json").stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => return fail(format!("The runtime could not be started: {e}")),
    };
    let mut stdout = child.stdout.take().expect("piped stdout");
    let (tx, rx) = mpsc::channel();
    std::thread::spawn(move || {
        let mut text = Vec::new();
        let _ = (&mut stdout).take(MAX_OUTPUT).read_to_end(&mut text);
        let _ = tx.send(text);
    });
    let bytes = match rx.recv_timeout(TIMEOUT) {
        Ok(b) => b,
        Err(_) => {
            let _ = child.kill();
            let _ = child.wait();
            return fail(format!("The runtime did not answer --capabilities-json within {} seconds.", TIMEOUT.as_secs()));
        }
    };
    let status = match child.wait() {
        Ok(s) => s,
        Err(e) => return fail(format!("Waiting for the runtime failed: {e}")),
    };
    if !status.success() {
        return fail(format!(
            "The runtime exited with code {} for --capabilities-json (the flag is probably not implemented yet).",
            status.code().map(|c| c.to_string()).unwrap_or_else(|| "unknown".into())
        ));
    }
    let doc: Value = match serde_json::from_slice(&bytes) {
        Ok(v) => v,
        Err(e) => return fail(format!("The runtime printed something that is not JSON: {e}")),
    };
    let errors: Vec<String> = validator().iter_errors(&doc).take(5).map(|e| format!("{}: {}", e.instance_path(), e)).collect();
    if !errors.is_empty() {
        return fail(format!("The capability report does not match pz-capabilities.schema.json: {}", errors.join("; ")));
    }
    json!({ "ok": true, "message": "ok", "report": doc, "runtimePath": runtime, "checkedUtc": checked })
}

/// Is the capability `key` reported as supported in a `query` result?
pub fn is_supported(state: &Value, key: &str) -> bool {
    state["report"]["capabilities"][key]["supported"].as_bool().unwrap_or(false)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn schema_accepts_and_rejects() {
        let good = json!({"schemaVersion":1,"runtime":{"name":"x","version":"1"},"capabilities":{
            "graphics.vsync":{"supported":true,"live":true},
            "graphics.hdr":{"supported":false,"reason":"no"}}});
        assert!(validator().is_valid(&good));
        let no_reason = json!({"schemaVersion":1,"runtime":{"name":"x","version":"1"},"capabilities":{"graphics.hdr":{"supported":false}}});
        assert!(!validator().is_valid(&no_reason));
        assert!(!validator().is_valid(&json!({"hello":1})));
    }

    #[test]
    fn missing_runtime_means_unsupported() {
        let s = query(Some("C:\\definitely\\not\\here.exe"));
        assert_eq!(s["ok"], false);
        assert!(!is_supported(&s, "graphics.vsync"));
        assert_eq!(query(None)["ok"], false);
    }

    /// Against a real runtime: set PZ_RUNTIME_EXE to the gate runner (skipped when unset).
    #[test]
    fn real_runtime_report_validates() {
        let Ok(exe) = std::env::var("PZ_RUNTIME_EXE") else { return };
        let s = query(Some(&exe));
        assert_eq!(s["ok"], true, "{}", s["message"]);
        assert!(is_supported(&s, "advanced.timeoutMs"));
        assert!(!is_supported(&s, "no.suchSetting"));
        // The overlay appearance settings and the window flag are applied by the runtime.
        for key in ["overlay.position", "overlay.opacity", "overlay.textSize", "runtime.window", "runtime.dataDir", "console.profile"] {
            assert!(is_supported(&s, key), "{key} is missing from the runtime's capability report");
        }
        assert_eq!(
            s["report"]["capabilities"]["overlay.position"]["values"],
            json!(["top-left", "top-right", "bottom-left", "bottom-right"])
        );
        assert_eq!(s["report"]["capabilities"]["overlay.opacity"]["range"]["min"], 20);
        assert_eq!(s["report"]["capabilities"]["overlay.textSize"]["range"]["max"], 250);
        // The presentation settings are applied at the host Present; the other graphics settings are not.
        assert!(is_supported(&s, "graphics.vsync"));
        assert!(is_supported(&s, "graphics.fpsLimit"));
        assert_eq!(s["report"]["capabilities"]["graphics.fpsLimit"]["range"]["max"], 1000);
        assert!(!is_supported(&s, "graphics.fpsUnlocked"));
        // overlay.metrics is not applied by the runtime and must not be offered.
        assert!(!is_supported(&s, "overlay.metrics"));
    }
}
