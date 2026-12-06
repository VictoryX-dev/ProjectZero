//! Diagnostic package: configuration, capability report, hardware information, runtime reports and
//! logs, launcher log. No game files. The user's profile directory and user name are redacted.

use serde_json::{json, Value};
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};

use crate::{config, paths};

/// Profile folders that are not a person's: left as they are.
const SHARED_PROFILES: [&str; 5] = ["public", "default", "default user", "all users", "defaultuser0"];

fn is_sep(c: char) -> bool {
    c == '\\' || c == '/'
}

/// `...\Users\<name>\...` (also `/`, JSON-escaped `\\`, and 8.3 short names such as `SZABOL~1`): the
/// profile folder name becomes `<user>`. A name ends at a separator, quote, whitespace or a character
/// that cannot be in a file name.
fn redact_profile_segments(text: &str) -> String {
    let lower = text.to_lowercase();
    if lower.len() != text.len() {
        return text.to_owned(); // non-ASCII case folding changed lengths: leave it to the exact-name passes
    }
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < text.len() {
        let at_boundary = i == 0 || !bytes[i - 1].is_ascii_alphanumeric();
        if at_boundary && lower[i..].starts_with("users") {
            let mut j = i + 5;
            let sep_start = j;
            while j < text.len() && is_sep(bytes[j] as char) {
                j += 1;
            }
            if j > sep_start && j - sep_start <= 2 {
                let name_start = j;
                while j < text.len() {
                    let c = bytes[j] as char;
                    if is_sep(c) || c.is_whitespace() || "\"'<>|*?:,;".contains(c) {
                        break;
                    }
                    j += 1;
                }
                let name = &text[name_start..j];
                if !name.is_empty() && !SHARED_PROFILES.contains(&name.to_lowercase().as_str()) && name != "<user>" {
                    out.push_str(&text[i..name_start]);
                    out.push_str("<user>");
                    i = j;
                    continue;
                }
            }
        }
        // Copy one whole character.
        let ch_len = text[i..].chars().next().map(char::len_utf8).unwrap_or(1);
        out.push_str(&text[i..i + ch_len]);
        i += ch_len;
    }
    out
}

/// Replace `needle` where it is not part of a longer word (so a short user name does not eat other text).
fn replace_word_ci(haystack: &str, needle: &str, with: &str) -> String {
    let (h, n) = (haystack.to_lowercase(), needle.to_lowercase());
    if n.is_empty() || h.len() != haystack.len() {
        return haystack.to_owned();
    }
    let hb = h.as_bytes();
    let word = |b: u8| b.is_ascii_alphanumeric() || b == b'_';
    let mut out = String::with_capacity(haystack.len());
    let mut i = 0;
    while let Some(pos) = h[i..].find(&n) {
        let start = i + pos;
        let end = start + n.len();
        let ok = (start == 0 || !word(hb[start - 1])) && (end >= hb.len() || !word(hb[end]));
        out.push_str(&haystack[i..start]);
        out.push_str(if ok { with } else { &haystack[start..end] });
        i = end;
    }
    out.push_str(&haystack[i..]);
    out
}

/// Remove what identifies the person or the machine: the profile directory (plain, JSON-escaped, any
/// case, any `\Users\<name>` including 8.3 short names), the Windows user name and the computer name.
pub fn redact(text: &str) -> String {
    let mut needles: Vec<String> = Vec::new();
    if let Some(p) = std::env::var_os("USERPROFILE") {
        let p = p.to_string_lossy().into_owned();
        if !p.is_empty() {
            needles.push(p.replace('\\', "\\\\")); // JSON-escaped
            needles.push(p.replace('\\', "/"));
            needles.push(p);
        }
    }
    let mut out = text.to_owned();
    for n in &needles {
        out = replace_ci(&out, n, "%USERPROFILE%");
    }
    out = redact_profile_segments(&out);
    if let Ok(user) = std::env::var("USERNAME") {
        if user.len() >= 3 {
            out = replace_word_ci(&out, &user, "<user>");
        }
    }
    if let Ok(host) = std::env::var("COMPUTERNAME") {
        if host.len() >= 3 {
            out = replace_word_ci(&out, &host, "<computer>");
        }
    }
    out
}

fn replace_ci(haystack: &str, needle: &str, with: &str) -> String {
    if needle.is_empty() {
        return haystack.to_owned();
    }
    let (h, n) = (haystack.to_lowercase(), needle.to_lowercase());
    // to_lowercase can change byte lengths for non-ASCII; fall back to exact matching then.
    if h.len() != haystack.len() {
        return haystack.replace(needle, with);
    }
    let mut out = String::with_capacity(haystack.len());
    let mut i = 0;
    while let Some(pos) = h[i..].find(&n) {
        out.push_str(&haystack[i..i + pos]);
        out.push_str(with);
        i += pos + n.len();
    }
    out.push_str(&haystack[i..]);
    out
}

fn newest_files(dir: &Path, limit: usize, ext: &str) -> Vec<PathBuf> {
    let mut files: Vec<(std::time::SystemTime, PathBuf)> = fs::read_dir(dir)
        .into_iter()
        .flatten()
        .flatten()
        .filter(|e| e.path().extension().map(|x| x == ext).unwrap_or(false))
        .filter_map(|e| Some((e.metadata().ok()?.modified().ok()?, e.path())))
        .collect();
    files.sort_by(|a, b| b.0.cmp(&a.0));
    files.into_iter().take(limit).map(|(_, p)| p).collect()
}

pub fn export(path: &Path, config_value: &Value, caps: &Value, hardware: &Value) -> Result<Value, String> {
    let file = fs::File::create(path).map_err(|e| format!("cannot create {}: {e}", path.display()))?;
    let mut zip = zip::ZipWriter::new(file);
    let opts = zip::write::SimpleFileOptions::default().compression_method(zip::CompressionMethod::Deflated);
    let mut entries: Vec<String> = Vec::new();

    let mut add = |zip: &mut zip::ZipWriter<fs::File>, name: &str, text: String| -> Result<(), String> {
        zip.start_file(name, opts).map_err(|e| e.to_string())?;
        zip.write_all(redact(&text).as_bytes()).map_err(|e| e.to_string())?;
        entries.push(name.to_owned());
        Ok(())
    };

    add(&mut zip, "config.json", config::to_text(config_value))?;
    add(&mut zip, "capabilities.json", serde_json::to_string_pretty(caps).unwrap_or_default())?;
    add(&mut zip, "hardware.json", serde_json::to_string_pretty(hardware).unwrap_or_default())?;
    if let Some(games) = config_value["games"].as_array() {
        for g in games {
            let id = g["id"].as_str().unwrap_or("game");
            let eff = config::effective_settings(config_value, Some(id));
            add(&mut zip, &format!("effective-settings/{id}.json"), serde_json::to_string_pretty(&eff).unwrap_or_default())?;
        }
    }
    for p in newest_files(&paths::reports_dir(), 20, "json") {
        if let (Some(n), Ok(t)) = (p.file_name().and_then(|n| n.to_str()), fs::read_to_string(&p)) {
            add(&mut zip, &format!("reports/{n}"), t)?;
        }
    }
    for p in newest_files(&paths::logs_dir(), 16, "log") {
        if let (Some(n), Ok(bytes)) = (p.file_name().and_then(|n| n.to_str()), fs::read(&p)) {
            // Keep the end of long logs.
            let tail = if bytes.len() > 1_000_000 { &bytes[bytes.len() - 1_000_000..] } else { &bytes[..] };
            add(&mut zip, &format!("logs/{n}"), String::from_utf8_lossy(tail).into_owned())?;
        }
    }
    add(
        &mut zip,
        "README.txt",
        "Project Zero diagnostic package.\n\
         Contains: configuration, runtime capability report, hardware information, runtime reports, \
         launcher and run logs (including what the runtime printed on stderr). Contains no game files, \
         no captured game frames and no credentials. File paths of the library are kept because they \
         are needed to diagnose a problem. The Windows profile directory, user name and computer name \
         are replaced by %USERPROFILE%, <user> and <computer>.\n"
            .into(),
    )?;
    zip.finish().map_err(|e| e.to_string())?;
    Ok(json!({ "path": path, "entries": entries }))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn redacts_profile_segments_and_names() {
        // Short (8.3) and long profile folders, in every separator style the files use.
        assert_eq!(redact_profile_segments(r"C:\Users\SZABOL~1\AppData\x"), r"C:\Users\<user>\AppData\x");
        assert_eq!(redact_profile_segments(r#""C:\\Users\\Bob\\x""#), r#""C:\\Users\\<user>\\x""#);
        assert_eq!(redact_profile_segments(r"c:/users/Bob/y and D:\USERS\Al"), r"c:/users/<user>/y and D:\USERS\<user>");
        // Shared profiles and unrelated words are kept.
        assert_eq!(redact_profile_segments(r"C:\Users\Public\Docs"), r"C:\Users\Public\Docs");
        assert_eq!(redact_profile_segments(r"superusers\x and Users"), r"superusers\x and Users");
        // Names only where they stand alone.
        assert_eq!(replace_word_ci("bob, Bobby and BOB_x and BOB.", "bob", "<user>"), "<user>, Bobby and BOB_x and <user>.");
    }

    #[test]
    fn a_library_entry_with_its_digest_and_run_record_keeps_no_profile_folder() {
        let sha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
        let mut cfg = config::default_config();
        cfg["games"] = json!([{ "id": "g1", "name": "A", "executablePath": "C:/Users/Bob/Games/a.exe", "executableSha256": sha, "addedUtc": "2026-01-01T00:00:00Z",
            "manifestPath": null, "artworkPath": null, "launchArguments": [], "profileId": null, "overrides": {},
            "lastPlayed": { "startedUtc": "t", "outcome": "faulted", "problem": { "code": "application-fault", "message": "m", "details": ["x"], "detailsTotal": 1,
                "guestFault": null, "resultPath": "C:/Users/Bob/AppData/Roaming/ProjectZero/reports/play-g1.json", "logPath": null, "errLogPath": null } },
            "lastGateRun": null }]);
        let text = redact(&config::to_text(&cfg));
        assert!(!text.contains("Bob"), "{text}");
        // The digest of the file is kept: it identifies a file, not a person, and the runtime's refusal can only be diagnosed with it.
        assert!(text.contains(sha));
        assert!(text.contains("<user>"));
    }

    #[test]
    fn redacts_case_insensitively() {
        assert_eq!(replace_ci("C:\\Users\\Bob\\x and c:\\users\\bob\\y", "C:\\Users\\Bob", "%P%"), "%P%\\x and %P%\\y");
    }
}
