//! Configuration: load, validate, migrate, atomic save, import/export, reset.
//!
//! The JSON Schema `schemas/pz-config.schema.json` is the single source. It is embedded at build
//! time; defaults and validation are derived from it, so there is no second hand-written copy of
//! the settings in Rust. The configuration is handled as `serde_json::Value` for the same reason.

use serde_json::{json, Map, Value};
use std::fs;
use std::io::Write;
use std::path::Path;
use std::sync::OnceLock;

use crate::paths;

pub const CURRENT_VERSION: u64 = 1;
const CONFIG_SCHEMA_TEXT: &str = include_str!("../../../schemas/pz-config.schema.json");

pub fn schema() -> &'static Value {
    static S: OnceLock<Value> = OnceLock::new();
    S.get_or_init(|| serde_json::from_str(CONFIG_SCHEMA_TEXT).expect("embedded config schema is valid JSON"))
}

fn validator() -> &'static jsonschema::Validator {
    static V: OnceLock<jsonschema::Validator> = OnceLock::new();
    V.get_or_init(|| jsonschema::validator_for(schema()).expect("embedded config schema compiles"))
}

/// Validate a configuration document against the schema. Returns up to ten messages.
pub fn validate(config: &Value) -> Result<(), Vec<String>> {
    let errors: Vec<String> = validator()
        .iter_errors(config)
        .take(10)
        .map(|e| format!("{}: {}", e.instance_path(), e))
        .collect();
    if errors.is_empty() {
        Ok(())
    } else {
        Err(errors)
    }
}

/// `group.setting` for every setting in the schema, in schema order.
pub fn setting_keys() -> Vec<String> {
    let mut keys = Vec::new();
    if let Some(groups) = schema()["$defs"]["settings"]["properties"].as_object() {
        for (g, gdef) in groups {
            if let Some(props) = gdef["properties"].as_object() {
                for name in props.keys() {
                    keys.push(format!("{g}.{name}"));
                }
            }
        }
    }
    keys
}

pub fn default_settings() -> Value {
    let mut groups = Map::new();
    if let Some(gs) = schema()["$defs"]["settings"]["properties"].as_object() {
        for (g, gdef) in gs {
            let mut o = Map::new();
            if let Some(props) = gdef["properties"].as_object() {
                for (name, p) in props {
                    o.insert(name.clone(), p["default"].clone());
                }
            }
            groups.insert(g.clone(), Value::Object(o));
        }
    }
    Value::Object(groups)
}

pub fn default_config() -> Value {
    let props = &schema()["properties"];
    json!({
        "schemaVersion": CURRENT_VERSION,
        "runtime": props["runtime"]["default"].clone(),
        "launcher": props["launcher"]["default"].clone(),
        "selectedGameId": Value::Null,
        "global": { "settings": default_settings() },
        "profiles": [],
        "games": [],
    })
}

/// Insert every key of `defaults` that `target` lacks (recursively through objects).
pub fn fill_defaults(target: &mut Value, defaults: &Value) {
    if let (Some(t), Some(d)) = (target.as_object_mut(), defaults.as_object()) {
        for (k, dv) in d {
            match t.get_mut(k) {
                Some(tv) => {
                    if tv.is_object() && dv.is_object() {
                        fill_defaults(tv, dv);
                    }
                }
                None => {
                    t.insert(k.clone(), dv.clone());
                }
            }
        }
    }
}

/// Overlay `over` onto `base`: objects merge recursively, everything else is replaced.
pub fn deep_merge(base: &mut Value, over: &Value) {
    match (base.as_object_mut(), over.as_object()) {
        (Some(b), Some(o)) => {
            for (k, v) in o {
                match b.get_mut(k) {
                    Some(bv) if bv.is_object() && v.is_object() => deep_merge(bv, v),
                    _ => {
                        b.insert(k.clone(), v.clone());
                    }
                }
            }
        }
        _ => *base = over.clone(),
    }
}

type Step = fn(Value) -> Value;

/// `MIGRATIONS[n]` upgrades a version-`n` document to version `n + 1`.
/// Version 0 is a document that carries no `schemaVersion` at all.
const MIGRATIONS: [Step; 1] = [migrate_0_to_1];

fn migrate_0_to_1(mut v: Value) -> Value {
    if let Some(o) = v.as_object_mut() {
        o.insert("schemaVersion".into(), json!(1));
        o.entry("profiles").or_insert_with(|| json!([]));
        o.entry("games").or_insert_with(|| json!([]));
    }
    v
}

/// Bring any known-version document to the current version. Returns the notes of what was done.
pub fn migrate(mut v: Value) -> Result<(Value, Vec<String>), String> {
    let obj = v.as_object().ok_or("the configuration is not a JSON object")?;
    let mut version = match obj.get("schemaVersion") {
        None => 0,
        Some(x) => x.as_u64().ok_or("schemaVersion is not a non-negative integer")?,
    };
    if version > CURRENT_VERSION {
        return Err(format!(
            "this configuration has schemaVersion {version}; this launcher understands up to {CURRENT_VERSION}"
        ));
    }
    let mut notes = Vec::new();
    while version < CURRENT_VERSION {
        v = MIGRATIONS[version as usize](v);
        notes.push(format!("migrated configuration from version {version} to {}", version + 1));
        version += 1;
    }
    Ok((v, notes))
}

/// Parse, migrate, complete with defaults and validate. The result is always schema-valid.
pub fn normalize(text: &str) -> Result<(Value, Vec<String>), String> {
    let parsed: Value = serde_json::from_str(text).map_err(|e| format!("not valid JSON: {e}"))?;
    let (mut v, notes) = migrate(parsed)?;
    let defaults = default_config();
    if let Some(o) = v.as_object_mut() {
        o.entry("runtime").or_insert_with(|| defaults["runtime"].clone());
        o.entry("launcher").or_insert_with(|| defaults["launcher"].clone());
        o.entry("selectedGameId").or_insert(Value::Null);
        let global = o.entry("global").or_insert_with(|| json!({}));
        if let Some(g) = global.as_object_mut() {
            let s = g.entry("settings").or_insert_with(|| json!({}));
            fill_defaults(s, &defaults["global"]["settings"]);
        }
        if let Some(r) = o.get_mut("runtime") {
            fill_defaults(r, &defaults["runtime"]);
        }
        if let Some(l) = o.get_mut("launcher") {
            fill_defaults(l, &defaults["launcher"]);
        }
        // Per-game fields with schema defaults.
        if let Some(games) = o.get_mut("games").and_then(Value::as_array_mut) {
            for g in games {
                if let Some(go) = g.as_object_mut() {
                    go.entry("manifestPath").or_insert(Value::Null);
                    go.entry("artworkPath").or_insert(Value::Null);
                    go.entry("launchArguments").or_insert_with(|| json!([]));
                    go.entry("overrides").or_insert_with(|| json!({}));
                    go.entry("profileId").or_insert(Value::Null);
                    go.entry("lastPlayed").or_insert(Value::Null);
                    go.entry("lastGateRun").or_insert(Value::Null);
                    go.entry("executableSha256").or_insert(Value::Null);
                    go.entry("addedUtc").or_insert(Value::Null);
                    move_gate_record(go);
                }
            }
        }
        if let Some(sel) = o.get("selectedGameId").and_then(Value::as_str).map(str::to_owned) {
            let exists = o
                .get("games")
                .and_then(Value::as_array)
                .map(|a| a.iter().any(|g| g["id"] == sel))
                .unwrap_or(false);
            if !exists {
                o.insert("selectedGameId".into(), Value::Null);
            }
        }
    }
    validate(&v).map_err(|errs| errs.join("; "))?;
    check_references(&v)?;
    Ok((v, notes))
}

/// Outcomes of the compatibility gate run. Older files stored them in `lastPlayed`; they are gate
/// results, not records of running an application, so they move to `lastGateRun`.
const GATE_OUTCOMES: [&str; 8] = [
    "passed",
    "gate-failed",
    "usage-error",
    "runner-error",
    "passed-with-fault",
    "passed-with-stranded-threads",
    "diagnostic",
    "unknown-exit",
];

fn move_gate_record(game: &mut Map<String, Value>) {
    let is_gate = game
        .get("lastPlayed")
        .map(|l| l["outcome"].as_str().is_some_and(|o| GATE_OUTCOMES.contains(&o)) && l.get("problem").is_none())
        .unwrap_or(false);
    // A gate record has no `problem`; a run record of the launcher (also "unknown-exit") always has one.
    if is_gate {
        let record = game.insert("lastPlayed".into(), Value::Null).unwrap_or(Value::Null);
        if game.get("lastGateRun").map(Value::is_null).unwrap_or(true) {
            game.insert("lastGateRun".into(), record);
        }
    }
}

fn check_references(v: &Value) -> Result<(), String> {
    let games = v["games"].as_array().cloned().unwrap_or_default();
    let profiles = v["profiles"].as_array().cloned().unwrap_or_default();
    let mut seen = std::collections::HashSet::new();
    for g in &games {
        if !seen.insert(g["id"].as_str().unwrap_or_default().to_owned()) {
            return Err(format!("duplicate game id {}", g["id"]));
        }
    }
    let mut seen = std::collections::HashSet::new();
    for p in &profiles {
        if !seen.insert(p["id"].as_str().unwrap_or_default().to_owned()) {
            return Err(format!("duplicate profile id {}", p["id"]));
        }
    }
    for g in &games {
        if let Some(pid) = g["profileId"].as_str() {
            if !profiles.iter().any(|p| p["id"] == pid) {
                return Err(format!("game {} refers to unknown profile {pid}", g["id"]));
            }
        }
    }
    Ok(())
}

/// Write `text` to `path` through a temporary file in the same directory, then replace.
pub fn atomic_write(path: &Path, text: &str) -> Result<(), String> {
    let dir = path.parent().ok_or("path has no parent directory")?;
    fs::create_dir_all(dir).map_err(|e| format!("cannot create {}: {e}", dir.display()))?;
    let tmp = dir.join(format!(
        ".{}.tmp",
        path.file_name().and_then(|n| n.to_str()).unwrap_or("config")
    ));
    {
        let mut f = fs::File::create(&tmp).map_err(|e| format!("cannot create {}: {e}", tmp.display()))?;
        f.write_all(text.as_bytes()).map_err(|e| format!("write failed: {e}"))?;
        f.sync_all().map_err(|e| format!("flush failed: {e}"))?;
    }
    fs::rename(&tmp, path).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("cannot replace {}: {e}", path.display())
    })
}

pub fn to_text(config: &Value) -> String {
    let mut text = serde_json::to_string_pretty(config).unwrap_or_else(|_| "{}".into());
    text.push('\n');
    text
}

/// Validate, then save atomically to the configuration path.
pub fn save(config: &Value) -> Result<(), String> {
    validate(config).map_err(|e| format!("configuration is invalid: {}", e.join("; ")))?;
    check_references(config)?;
    atomic_write(&paths::config_path(), &to_text(config))
}

pub struct Loaded {
    pub config: Value,
    pub notes: Vec<String>,
    /// Set when the file existed but could not be used; it was preserved as a backup.
    pub problem: Option<String>,
}

/// Load the configuration; create it from defaults when absent; never discard an unusable file
/// silently (it is copied to `config.json.invalid-<time>` first).
pub fn load() -> Loaded {
    let path = paths::config_path();
    match fs::read_to_string(&path) {
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => {
            let config = default_config();
            let problem = save(&config).err().map(|e| format!("could not create the configuration file: {e}"));
            Loaded { config, notes: vec!["created a new configuration with defaults".into()], problem }
        }
        Err(e) => Loaded {
            config: default_config(),
            notes: vec![],
            problem: Some(format!("cannot read {}: {e}", path.display())),
        },
        Ok(text) => match normalize(&text) {
            Ok((config, mut notes)) => {
                let mut problem = None;
                if !notes.is_empty() {
                    let backup = path.with_extension(format!("json.v-backup-{}", paths::now_utc().replace(':', "")));
                    let _ = fs::copy(&path, &backup);
                    if let Err(e) = save(&config) {
                        problem = Some(format!("could not save the migrated configuration: {e}"));
                    }
                    notes.push(format!("previous file kept as {}", backup.display()));
                }
                Loaded { config, notes, problem }
            }
            Err(e) => {
                let backup = path.with_extension(format!("json.invalid-{}", paths::now_utc().replace(':', "")));
                let kept = fs::copy(&path, &backup).is_ok();
                Loaded {
                    config: default_config(),
                    notes: vec![],
                    problem: Some(format!(
                        "the configuration file is unusable ({e}); defaults are in use{}",
                        if kept { format!(", the file was kept as {}", backup.display()) } else { String::new() }
                    )),
                }
            }
        },
    }
}

/// Read an exported/other configuration file for import (migrated and validated, not yet applied).
pub fn read_for_import(path: &Path) -> Result<(Value, Vec<String>), String> {
    let text = fs::read_to_string(path).map_err(|e| format!("cannot read {}: {e}", path.display()))?;
    normalize(&text)
}

pub fn export_to(path: &Path, config: &Value) -> Result<(), String> {
    validate(config).map_err(|e| format!("configuration is invalid: {}", e.join("; ")))?;
    atomic_write(path, &to_text(config))
}

/// Effective settings of a game: global defaults, then its custom profile, then its overrides.
pub fn effective_settings(config: &Value, game_id: Option<&str>) -> Value {
    let mut eff = config["global"]["settings"].clone();
    if let Some(id) = game_id {
        if let Some(game) = config["games"].as_array().and_then(|a| a.iter().find(|g| g["id"] == id)) {
            if let Some(pid) = game["profileId"].as_str() {
                if let Some(p) = config["profiles"].as_array().and_then(|a| a.iter().find(|p| p["id"] == pid)) {
                    deep_merge(&mut eff, &p["settings"]);
                }
            }
            deep_merge(&mut eff, &game["overrides"]);
        }
    }
    eff
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn defaults_are_valid_and_complete() {
        let c = default_config();
        validate(&c).expect("default config validates");
        assert_eq!(setting_keys().len() > 50, true);
        assert_eq!(c["global"]["settings"]["overlay"]["shortcut"], "F10");
    }

    #[test]
    fn migrates_unversioned_and_rejects_newer() {
        let (v, notes) = normalize(r#"{"global":{"settings":{"audio":{"masterVolume":40}}}}"#).unwrap();
        assert_eq!(v["schemaVersion"], 1);
        assert_eq!(v["global"]["settings"]["audio"]["masterVolume"], 40);
        assert_eq!(v["global"]["settings"]["graphics"]["vsync"], true);
        assert_eq!(notes.len(), 1);
        assert!(normalize(r#"{"schemaVersion":2}"#).is_err());
        assert!(normalize(r#"{"global":{"settings":{"audio":{"masterVolume":400}}}}"#).is_err());
    }

    #[test]
    fn an_entry_of_an_older_file_gets_the_new_fields_and_its_gate_result_moves() {
        let old = r#"{"schemaVersion":1,"runtime":{"executablePath":"C:/pz/pz_app_gate_runner.exe"},"launcher":{"minimizeWhilePlaying":false},
            "selectedGameId":"g1","global":{"settings":{}},"profiles":[],"games":[
              {"id":"g1","name":"Old","executablePath":"C:/a.exe","manifestPath":"C:/a.manifest.json","artworkPath":null,"launchArguments":["-x"],"profileId":null,"overrides":{},
               "lastPlayed":{"startedUtc":"2026-01-01T00:00:00Z","finishedUtc":"2026-01-01T00:00:10Z","durationSeconds":10,"outcome":"gate-failed","exitCode":1,"reportPath":"C:/r.json",
                             "compatibility":{"allEvaluatedGatesPassed":false,"highestPassedGate":null,"firstFailedGate":"G1"}}},
              {"id":"g2","name":"Never run","executablePath":"C:/b.exe","manifestPath":null,"artworkPath":null,"launchArguments":[],"profileId":null,"overrides":{},"lastPlayed":null},
              {"id":"g3","name":"Did not start","executablePath":"C:/c.exe","manifestPath":null,"artworkPath":null,"launchArguments":[],"profileId":null,"overrides":{},
               "lastPlayed":{"startedUtc":"2026-01-01T00:00:00Z","outcome":"not-started"}}]}"#;
        let (v, _) = normalize(old).unwrap();
        let g = &v["games"][0];
        // Nothing the user chose is lost: the override, the manifest (now developer-only) and the arguments stay.
        assert_eq!(v["runtime"]["executablePath"], "C:/pz/pz_app_gate_runner.exe");
        assert_eq!(v["launcher"]["minimizeWhilePlaying"], false);
        assert_eq!(v["launcher"]["developerMode"], false);
        assert_eq!(g["manifestPath"], "C:/a.manifest.json");
        assert_eq!(g["launchArguments"], json!(["-x"]));
        // No digest yet: the entry is inspected before its first run.
        assert_eq!((g["executableSha256"].clone(), g["addedUtc"].clone()), (Value::Null, Value::Null));
        // The old gate result is a gate result.
        assert_eq!(g["lastPlayed"], Value::Null);
        assert_eq!(g["lastGateRun"]["outcome"], "gate-failed");
        assert_eq!(g["lastGateRun"]["compatibility"]["firstFailedGate"], "G1");
        assert_eq!(v["games"][1]["lastPlayed"], Value::Null);
        assert_eq!(v["games"][1]["lastGateRun"], Value::Null);
        // A record that never said anything about gates stays a run record.
        assert_eq!(v["games"][2]["lastPlayed"]["outcome"], "not-started");
        // Normalizing again changes nothing.
        let (again, _) = normalize(&v.to_string()).unwrap();
        assert_eq!(again, v);
    }

    #[test]
    fn a_new_run_record_with_a_problem_is_not_taken_for_a_gate_result() {
        let text = r#"{"games":[{"id":"g1","name":"A","executablePath":"C:/a.exe","lastPlayed":{"startedUtc":"t","outcome":"unknown-exit","exitCode":77,
            "problem":{"code":"result-missing","message":"m"}}}]}"#;
        let (v, _) = normalize(text).unwrap();
        assert_eq!(v["games"][0]["lastPlayed"]["outcome"], "unknown-exit");
        assert_eq!(v["games"][0]["lastGateRun"], Value::Null);
    }

    #[test]
    fn effective_settings_layering_and_roundtrip() {
        let dir = std::env::temp_dir().join(format!("pz-launcher-test-{}", std::process::id()));
        std::env::set_var("PZ_APPDATA_DIR", &dir);
        let mut c = default_config();
        c["profiles"] = json!([{ "id": "p1", "name": "Mine", "settings": { "graphics": { "renderScale": 80, "hdr": true } } }]);
        c["games"] = json!([{ "id": "g1", "name": "Sample", "executablePath": "C:\\x\\a.exe", "profileId": "p1", "manifestPath": null, "artworkPath": null,
            "overrides": { "graphics": { "renderScale": 60 } }, "launchArguments": [], "lastPlayed": null,
            "lastGateRun": null, "executableSha256": null, "addedUtc": null }]);
        save(&c).unwrap();
        let loaded = load();
        assert!(loaded.problem.is_none());
        assert_eq!(loaded.config, c);
        let e = effective_settings(&loaded.config, Some("g1"));
        assert_eq!(e["graphics"]["renderScale"], 60);
        assert_eq!(e["graphics"]["hdr"], true);
        assert_eq!(e["graphics"]["vsync"], true);
        let _ = fs::remove_dir_all(&dir);
    }
}
