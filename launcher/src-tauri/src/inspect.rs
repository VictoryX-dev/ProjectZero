//! Looking at an executable before it is added to the library: `<runtime> --inspect-json --exe <path>`.
//!
//! The runtime reads the file, executes nothing and prints one `pz.inspect/1` document. The launcher
//! keeps the digest it names; the runtime later refuses to run a file that no longer matches it.

use serde_json::{json, Value};
use std::io::Read;
use std::path::Path;
use std::process::{Command, Stdio};
use std::sync::mpsc;
use std::time::Duration;

/// Hashing a very large executable takes a while; this only guards against a runtime that hangs.
const TIMEOUT: Duration = Duration::from_secs(600);
const MAX_OUTPUT: u64 = 1 << 20;

fn is_digest(s: &str) -> bool {
    s.len() == 64 && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

pub fn file_name(path: &str) -> String {
    path.rsplit(['\\', '/']).next().unwrap_or(path).to_owned()
}

fn unavailable(path: &str, message: String) -> Value {
    crate::paths::log(&format!("inspect: {message}"));
    json!({ "available": false, "message": message, "path": path, "fileName": file_name(path) })
}

/// Interpret what `--inspect-json` printed and how the process ended. `available: false` means the
/// runtime could not tell (no usable document); otherwise the document's facts are passed on, with
/// the rule that a file is only runnable when a digest came with it.
pub fn parse_inspection(path: &str, stdout: &[u8], exit_code: Option<i32>) -> Value {
    if exit_code != Some(0) {
        return unavailable(
            path,
            format!(
                "The runtime could not look at the file (it ended with exit code {}).",
                exit_code.map(|c| c.to_string()).unwrap_or_else(|| "none".into())
            ),
        );
    }
    let doc: Value = match serde_json::from_slice(stdout) {
        Ok(v) => v,
        Err(e) => return unavailable(path, format!("The runtime answered with something that is not JSON: {e}")),
    };
    if doc["schema"] != "pz.inspect/1" || !doc["runnable"].is_boolean() {
        return unavailable(path, "The runtime answered with a document the launcher does not understand.".into());
    }
    let sha = doc["sha256"].as_str().filter(|s| is_digest(s)).map(str::to_owned);
    let mut problems: Vec<Value> = doc["problems"]
        .as_array()
        .map(|a| {
            a.iter()
                .filter_map(|p| {
                    let code = p["code"].as_str()?;
                    Some(json!({ "code": code, "message": p["message"].as_str().unwrap_or_default() }))
                })
                .take(20)
                .collect()
        })
        .unwrap_or_default();
    let mut runnable = doc["runnable"].as_bool().unwrap_or(false);
    if runnable && sha.is_none() {
        // Without a digest the runtime could not be held to the file that was looked at.
        runnable = false;
        problems.push(json!({ "code": "executable-unreadable", "message": "The runtime did not report a digest of the file." }));
    }
    if !runnable && problems.is_empty() {
        problems.push(json!({ "code": "internal-error", "message": "The runtime said the file cannot be run but gave no reason." }));
    }
    json!({
        "available": true,
        "path": path,
        "fileName": file_name(path),
        "sizeBytes": doc["size_bytes"].as_u64(),
        "sha256": sha,
        "runnable": runnable,
        "problems": problems,
        "pe": doc["pe"].clone(),
    })
}

/// Run the inspection (blocking: call it from a blocking task).
pub fn inspect(runtime: &Path, exe: &str) -> Value {
    if !Path::new(exe).is_file() {
        return json!({
            "available": true, "path": exe, "fileName": file_name(exe), "sizeBytes": null, "sha256": null, "runnable": false,
            "problems": [{ "code": "executable-unreadable", "message": "The file was not found." }], "pe": null,
        });
    }
    let mut cmd = Command::new(runtime);
    cmd.args(["--inspect-json", "--exe", exe]).stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => return unavailable(exe, format!("The runtime could not be started: {e}")),
    };
    let mut stdout = child.stdout.take().expect("piped stdout");
    let (tx, rx) = mpsc::channel();
    std::thread::spawn(move || {
        let mut bytes = Vec::new();
        let _ = (&mut stdout).take(MAX_OUTPUT).read_to_end(&mut bytes);
        let _ = tx.send(bytes);
    });
    let bytes = match rx.recv_timeout(TIMEOUT) {
        Ok(b) => b,
        Err(_) => {
            let _ = child.kill();
            let _ = child.wait();
            return unavailable(exe, "The runtime did not finish looking at the file in time.".into());
        }
    };
    let code = match child.wait() {
        Ok(s) => s.code(),
        Err(e) => return unavailable(exe, format!("Waiting for the runtime failed: {e}")),
    };
    parse_inspection(exe, &bytes, code)
}

#[cfg(test)]
mod tests {
    use super::*;

    const SHA: &str = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    fn doc(runnable: bool, sha: Value, problems: Value) -> Vec<u8> {
        json!({"schema": "pz.inspect/1", "path": "C:/x/a.exe", "size_bytes": 123, "sha256": sha, "runnable": runnable,
               "problems": problems, "pe": {"subsystem": 2, "size_of_image": 99, "import_module_count": 5}})
        .to_string()
        .into_bytes()
    }

    #[test]
    fn a_runnable_file_keeps_its_digest() {
        let r = parse_inspection("C:\\x\\a.exe", &doc(true, json!(SHA), json!([])), Some(0));
        assert_eq!(r["available"], true);
        assert_eq!(r["runnable"], true);
        assert_eq!(r["sha256"], SHA);
        assert_eq!(r["fileName"], "a.exe");
        assert_eq!(r["sizeBytes"], 123);
        assert_eq!(r["pe"]["import_module_count"], 5);
        assert_eq!(r["problems"], json!([]));
    }

    #[test]
    fn a_file_the_runtime_cannot_load_carries_its_problems() {
        let p = json!([{"code": "unsupported-executable", "message": "32-bit"}, {"message": "no code is dropped"}]);
        let r = parse_inspection("a.exe", &doc(false, json!(SHA), p), Some(0));
        assert_eq!(r["runnable"], false);
        assert_eq!(r["problems"].as_array().unwrap().len(), 1);
        assert_eq!(r["problems"][0]["code"], "unsupported-executable");
        // Not runnable and no reason given: one generic problem so the dialog is never empty.
        let none = parse_inspection("a.exe", &doc(false, Value::Null, json!([])), Some(0));
        assert_eq!(none["problems"][0]["code"], "internal-error");
    }

    #[test]
    fn runnable_without_a_valid_digest_is_not_runnable() {
        for bad in [Value::Null, json!("ABC"), json!(SHA.to_uppercase()), json!(&SHA[..63])] {
            let r = parse_inspection("a.exe", &doc(true, bad, json!([])), Some(0));
            assert_eq!(r["runnable"], false);
            assert_eq!(r["sha256"], Value::Null);
            assert_eq!(r["problems"][0]["code"], "executable-unreadable");
        }
    }

    #[test]
    fn no_usable_document_means_unavailable() {
        for (bytes, code) in [
            (doc(true, json!(SHA), json!([])), Some(3)),
            (doc(true, json!(SHA), json!([])), Some(2)),
            (doc(true, json!(SHA), json!([])), None),
            (b"not json".to_vec(), Some(0)),
            (b"{}".to_vec(), Some(0)),
            (json!({"schema": "pz.inspect/2", "runnable": true}).to_string().into_bytes(), Some(0)),
            (json!({"schema": "pz.inspect/1"}).to_string().into_bytes(), Some(0)),
        ] {
            let r = parse_inspection("a.exe", &bytes, code);
            assert_eq!(r["available"], false, "{code:?}");
            assert!(r["message"].as_str().unwrap().len() > 10);
        }
    }

    #[test]
    fn a_missing_file_is_reported_without_starting_the_runtime() {
        let r = inspect(Path::new("C:\\no\\runtime.exe"), "C:\\no\\such\\file.exe");
        assert_eq!(r["available"], true);
        assert_eq!(r["runnable"], false);
        assert_eq!(r["problems"][0]["code"], "executable-unreadable");
        assert_eq!(r["fileName"], "file.exe");
    }
}
