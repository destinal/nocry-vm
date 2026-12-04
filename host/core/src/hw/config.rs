//! A printer's printer.cfg made to follow its machine file (design 2.5): asked for after a change
//! of the hardware, everything understood updated (klipper.rs), the old files always backed up
//! beside them (and a copy kept in the printer's folder), written
//! - through adb while the printer is on (and reachable by our adb),
//! - into its storage while it is off,
//! - or, where neither can be done, not written: why, and the changes to make by hand.
//! `restore` puts the files of a backup back the same ways.

use super::klipper;
use crate::adbfiles;
use crate::machine::Machine;
use anyhow::{anyhow, bail, Context, Result};
use indexmap::IndexMap;
use serde_json::{json, Value};

/// The folder of a printer's backups in its own folder (each backup a folder named by its time).
pub const BACKUPS: &str = "hw-backups";

/// How the configuration can be reached now.
#[derive(Debug, Clone, PartialEq)]
pub enum Via {
    /// the printer is on: through our adb, in this folder of the printer
    Adb(String),
    /// the printer is off: its storage
    Offline,
    /// neither: why
    No(String),
}

impl Via {
    pub fn name(&self) -> &'static str {
        match self {
            Via::Adb(_) => "adb",
            Via::Offline => "offline",
            Via::No(_) => "none",
        }
    }
}

pub fn via(m: &Machine) -> Via {
    if m.running() {
        let Some(dir) = adbfiles::places(m).into_iter().find(|(what, _)| what == "Klipper configuration").map(|(_, p)| p) else {
            return Via::No("the printer is on, and where its Klipper configuration is on it is not known for this board: switch it off and try again".into());
        };
        if m.meta["settings"]["adb"] != true && m.meta["settings"]["adb"].as_str().is_none_or(|s| s.is_empty()) {
            return Via::No("the printer is on and was made without adb, so its configuration cannot be written while it runs: switch it off and try again".into());
        }
        return Via::Adb(dir);
    }
    Via::Offline
}

/// The configuration's files (printer.cfg and the .cfg files beside it), as the printer has them now.
pub fn read(m: &Machine, via: &Via) -> Result<IndexMap<String, String>> {
    match via {
        Via::Adb(dir) => {
            let c = crate::adb::Connection::to(m).context("the printer's adb")?;
            let listing = adbfiles::list(&c, dir)?;
            let mut s = adbfiles::Sync::open(&c)?;
            let mut out = IndexMap::new();
            let mut names: Vec<String> = listing.entries.iter().filter(|e| e.is_file() || e.is_link()).map(|e| e.name.clone())
                .filter(|n| n.ends_with(".cfg") && !n.strip_prefix("printer-").is_some_and(|r| r.starts_with(|c: char| c.is_ascii_digit()))).collect();
            names.sort_by_key(|n| n != "printer.cfg");
            for n in names {
                let mut buf = Vec::new();
                if s.recv(&adbfiles::join(dir, &n), &mut buf, &mut |_| true).is_ok() {
                    out.insert(n, String::from_utf8_lossy(&buf).to_string());
                } else {
                    s = adbfiles::Sync::open(&c)?;
                }
            }
            s.quit();
            if !out.contains_key("printer.cfg") {
                bail!("{dir}/printer.cfg is not on the printer");
            }
            Ok(out)
        }
        Via::Offline => {
            let (files, own) = m.read_config();
            if !own {
                bail!("this printer has not been started yet, so it has no configuration of its own: start it once (until Klipper is ready), switch it off, and try again");
            }
            Ok(files)
        }
        Via::No(why) => bail!("{why}"),
    }
}

/// Pins the configuration uses (any key's value, in the files Klipper reads; sections commented
/// out not) and the pins the chips' firmware keeps for itself, as machine-file references.
pub fn taken(m: &Machine, hw: &Value, files: &IndexMap<String, String>) -> Vec<String> {
    let names = klipper::Names::of(hw, files);
    let mut out = Vec::new();
    let read = klipper::included(files);
    for text in files.iter().filter(|(n, _)| read.contains(n)).map(|(_, t)| t) {
        for line in text.split('\n') {
            if line.starts_with("#*#") {
                break;
            }
            let line = line.split('#').next().unwrap_or("");
            if line.trim_start().starts_with('[') {
                continue;
            }
            let Some(at) = line.find([':', '=']) else { continue };
            let value = line[at + 1..].replace(": ", ":");
            for word in value.split([',', ' ', '\t']) {
                if let Some((r, _)) = names.pin_ref(word) {
                    out.push(r);
                }
            }
        }
    }
    for c in m.chip_table() {
        let k = c["cfg_name"].as_str().unwrap_or("mcu");
        for p in c["reserved"].as_array().into_iter().flatten().filter_map(Value::as_str) {
            if let Some((r, _)) = names.pin_ref(&if k == "mcu" { p.to_string() } else { format!("{k}:{p}") }) {
                out.push(r);
            }
        }
    }
    out.sort();
    out.dedup();
    out
}

/// What updating the configuration would do now.
#[derive(Debug, Clone)]
pub struct Plan {
    pub via: Via,
    /// the files as they are (those that change)
    pub before: IndexMap<String, String>,
    pub update: klipper::Update,
}

impl Plan {
    pub fn json(&self) -> Value {
        let diff: Value = self.update.files.iter().map(|(n, t)| (n.clone(), json!(klipper::difference(self.before.get(n).map(String::as_str).unwrap_or(""), t)))).collect::<serde_json::Map<_, _>>().into();
        json!({"via": self.via.name(), "why_not": match &self.via { Via::No(w) => json!(w), _ => Value::Null },
               "changes": self.update.changes, "left": self.update.left, "files": self.update.files.keys().collect::<Vec<_>>(), "difference": diff})
    }
}

/// What updating would change (nothing written).
pub fn plan(m: &Machine, hw: &Value) -> Result<Plan> {
    let via = via(m);
    let files = match read(m, &via) {
        Ok(f) => f,
        // not reachable now: the files as last seen at a start, to show what would change
        Err(e) if matches!(via, Via::No(_)) || m.running() => {
            let mut f = IndexMap::new();
            for p in crate::cfg::matching(&m.dir.join("cfg-now"), "*.cfg") {
                f.insert(p.file_name().unwrap().to_string_lossy().to_string(), std::fs::read_to_string(&p).unwrap_or_default());
            }
            if f.is_empty() {
                return Err(e);
            }
            let why = match via {
                Via::No(w) => w,
                _ => format!("{e:#}"),
            };
            let update = klipper::update(hw, &f);
            let before = update.files.keys().map(|n| (n.clone(), f[n].clone())).collect();
            return Ok(Plan { via: Via::No(why), before, update });
        }
        Err(e) => return Err(e),
    };
    let update = klipper::update(hw, &files);
    let before = update.files.keys().map(|n| (n.clone(), files[n].clone())).collect();
    Ok(Plan { via, before, update })
}

fn stamp() -> String {
    // UTC, as the printer's own backups are named (printer-YYYYMMDD_HHMMSS.cfg)
    let s = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0) as i64;
    let (days, rem) = (s.div_euclid(86400), s.rem_euclid(86400));
    // civil from days (Howard Hinnant's algorithm)
    let z = days + 719468;
    let era = z.div_euclid(146097);
    let doe = z - era * 146097;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let mo = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(mo <= 2);
    format!("{y:04}{mo:02}{d:02}_{:02}{:02}{:02}", rem / 3600, rem / 60 % 60, rem % 60)
}

/// A backup's name beside the file: "printer.cfg" -> "printer.cfg.hw-20261204_101500" (not a
/// .cfg, so that no [include *.cfg] takes it).
pub fn backup_name(file: &str, stamp: &str) -> String {
    format!("{file}.hw-{stamp}")
}

/// Writes files into the printer's configuration the way `via` says.
fn write(m: &Machine, via: &Via, files: &[(String, String)]) -> Result<()> {
    match via {
        Via::Adb(dir) => {
            let c = crate::adb::Connection::to(m).context("the printer's adb")?;
            let mut s = adbfiles::Sync::open(&c)?;
            let t = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs() as u32).unwrap_or(0);
            for (name, text) in files {
                s.send(&adbfiles::join(dir, name), 0o644, t, &mut text.as_bytes(), &mut |_| true).with_context(|| format!("writing {name} on the printer"))?;
            }
            s.quit();
            // out of the printer's caches onto its storage: it may be switched off next
            adbfiles::sh(&c, "sync").map(drop)
        }
        Via::Offline => {
            for (name, text) in files {
                m.write_config(name, text).with_context(|| format!("writing {name} into the printer's storage"))?;
            }
            Ok(())
        }
        Via::No(why) => bail!("{why}"),
    }
}

/// Updates the configuration as `plan` says - if the files are still as the plan saw them -
/// after backing each up beside it and in the printer's folder. Returns what was done.
pub fn apply(m: &Machine, plan: &Plan) -> Result<Value> {
    if plan.update.files.is_empty() {
        return Ok(json!({"written": [], "note": "printer.cfg says what the machine file says already: nothing to write"}));
    }
    let now = read(m, &plan.via)?;
    for (n, t) in &plan.before {
        if now.get(n) != Some(t) {
            bail!("{n} changed since the changes were worked out: look again (scribbler hw ID config)");
        }
    }
    let stamp = stamp();
    let keep = m.dir.join(BACKUPS).join(&stamp);
    std::fs::create_dir_all(&keep)?;
    let mut backups = Vec::new();
    let mut out = Vec::new();
    for (n, t) in &plan.before {
        std::fs::write(keep.join(n), t)?;
        backups.push((backup_name(n, &stamp), t.clone()));
    }
    std::fs::write(keep.join("about.json"), crate::jsonfmt::to_string(&json!({"via": plan.via.name(), "changes": plan.update.changes, "files": plan.before.keys().collect::<Vec<_>>()})))?;
    write(m, &plan.via, &backups).context("the backup beside the configuration")?;
    for (n, t) in &plan.update.files {
        out.push((n.clone(), t.clone()));
    }
    write(m, &plan.via, &out)?;
    let note = match plan.via {
        Via::Adb(_) => "written into the running printer. The simulated hardware follows the machine file from the next start: switch the printer off and on (Klipper reads the new printer.cfg then)",
        _ => "written into the printer's storage: Klipper reads it at the next start",
    };
    Ok(json!({"written": plan.update.files.keys().collect::<Vec<_>>(), "via": plan.via.name(), "backup": stamp,
              "backups": backups.iter().map(|(n, _)| n).collect::<Vec<_>>(), "kept_in": keep.display().to_string(), "note": note}))
}

/// The backups kept in the printer's folder, newest first: (stamp, files, what changed).
pub fn backups(m: &Machine) -> Vec<Value> {
    let mut out: Vec<Value> = std::fs::read_dir(m.dir.join(BACKUPS)).into_iter().flatten().flatten().filter(|e| e.path().is_dir()).map(|e| {
        let about = std::fs::read_to_string(e.path().join("about.json")).ok().and_then(|t| serde_json::from_str::<Value>(&t).ok()).unwrap_or(Value::Null);
        json!({"backup": e.file_name().to_string_lossy(), "files": about["files"], "changes": about["changes"], "via": about["via"]})
    }).collect();
    out.sort_by(|a, b| b["backup"].as_str().cmp(&a["backup"].as_str()));
    out
}

/// Puts a backup's files back (the newest, or the one named), the way the printer can be
/// reached now; what is there is backed up first, as for an update.
pub fn restore(m: &Machine, which: Option<&str>) -> Result<Value> {
    let all = backups(m);
    let b = match which {
        Some(w) => all.iter().find(|b| b["backup"] == w).ok_or_else(|| anyhow!("no backup \"{w}\" (scribbler hw ID backups)"))?,
        None => all.first().ok_or_else(|| anyhow!("this printer has no backups of its configuration made by `hw`"))?,
    };
    let stamp = b["backup"].as_str().unwrap_or("").to_string();
    let dir = m.dir.join(BACKUPS).join(&stamp);
    let via = via(m);
    let now = read(m, &via)?;
    let mut files = IndexMap::new();
    for f in b["files"].as_array().into_iter().flatten().filter_map(Value::as_str) {
        files.insert(f.to_string(), std::fs::read_to_string(dir.join(f)).with_context(|| format!("backup {stamp}: {f}"))?);
    }
    let changed: IndexMap<String, String> = files.into_iter().filter(|(n, t)| now.get(n) != Some(t)).collect();
    if changed.is_empty() {
        return Ok(json!({"restored": stamp, "written": [], "note": "the configuration is as that backup has it already"}));
    }
    let before: IndexMap<String, String> = changed.keys().map(|n| (n.clone(), now.get(n).cloned().unwrap_or_default())).collect();
    let plan = Plan { via, before, update: klipper::Update { files: changed, changes: vec![format!("put back as backup {stamp} has it")], left: vec![] } };
    let mut r = apply(m, &plan)?;
    r["restored"] = json!(stamp);
    Ok(r)
}

/// A change of a printer's machine file - `{"op": "add", "template": T, "values": {...}}`,
/// `{"op": "remove", "part": NAME}`, `{"op": "set", "part": NAME, "key": K, "value": V}` - checked,
/// saved, the printer switched to its machine file (machine_file=on); returns the part, what
/// `check` says, and what updating printer.cfg would do (the question to ask).
pub fn change(m: &mut Machine, op: &Value) -> Result<Value> {
    let (mut hw, own) = super::of_printer(m)?;
    let via = via(m);
    let files = match read(m, &via) {
        Ok(f) => f,
        Err(_) => {
            // the configuration as the last start saw it, for the chips' names and the pins it uses
            let mut f = IndexMap::new();
            for p in crate::cfg::matching(&m.dir.join("cfg-now"), "*.cfg") {
                f.insert(p.file_name().unwrap().to_string_lossy().to_string(), std::fs::read_to_string(&p).unwrap_or_default());
            }
            f
        }
    };
    let names = klipper::Names::of(&hw, &files);
    let taken = taken(m, &hw, &files);
    let text = |k: &str| op[k].as_str().map(str::to_string).unwrap_or_else(|| if op[k].is_null() { String::new() } else { op[k].to_string() });
    let (part, what) = match op["op"].as_str().unwrap_or("") {
        "add" => {
            let values = op["values"].as_object().cloned().unwrap_or_default();
            let id = super::edit::add(&mut hw, &text("template"), &values, &names, &taken)?;
            (id.clone(), format!("added {id}"))
        }
        "remove" => {
            let p = super::edit::remove(&mut hw, &text("part"))?;
            let id = p["id"].as_str().unwrap_or("").to_string();
            (id.clone(), format!("took out {id}"))
        }
        "set" => {
            let id = super::edit::set(&mut hw, &text("part"), &text("key"), &text("value"), &names, &taken)?;
            (id.clone(), format!("{id}: {} = {}", text("key"), text("value")))
        }
        other => bail!("\"{other}\": add, remove or set"),
    };
    let issues = super::check::check(&hw);
    if let Some(e) = issues.iter().find(|i| i.level == "error") {
        bail!("the machine file would not run: {}: {}", e.at, e.what);
    }
    super::save(&m.dir, &hw)?;
    let mut notes = Vec::new();
    if !own {
        notes.push("the printer had no machine file: made from its printer.json, then changed".to_string());
    }
    if !super::switched_on(&m.meta["settings"]) {
        m.set_settings(&json!({super::SWITCH_SETTING: "on"}))?;
        notes.push("the printer now follows its machine file (machine_file=on): printer.json is made from hardware.json at each start".to_string());
    }
    if m.running() {
        notes.push("the printer is on: the simulated hardware changes at its next start (switch it off and on)".to_string());
    }
    let plan = plan(m, &hw).map(|p| p.json()).unwrap_or_else(|e| json!({"via": "none", "why_not": format!("{e:#}")}));
    Ok(json!({"part": part, "did": what, "notes": notes,
              "issues": issues.iter().filter(|i| i.level != "info").map(|i| i.json()).collect::<Vec<_>>(), "printer_cfg": plan}))
}

/// Everything the window's Hardware page shows: the machine file (or one made from printer.json,
/// not saved: `own` false), its tree as lines, each chip's pins with their functions, the parts on
/// them, how printer.cfg names them and whether printer.cfg uses them, the templates for "Add",
/// what `check` says.
pub fn view(m: &Machine) -> Result<Value> {
    let (hw, own) = super::of_printer(m)?;
    let running = m.running();
    let files: IndexMap<String, String> = if running {
        // (the printer's storage is its own while it runs: the configuration as its last start saw it)
        crate::cfg::matching(&m.dir.join("cfg-now"), "*.cfg").into_iter()
            .map(|p| (p.file_name().unwrap().to_string_lossy().to_string(), std::fs::read_to_string(&p).unwrap_or_default())).collect()
    } else {
        m.read_config().0
    };
    let names = klipper::Names::of(&hw, &files);
    let taken = taken(m, &hw, &files);
    let mut pins = super::show::pin_table(&hw);
    for c in pins.iter_mut() {
        let chip = c["chip"].as_str().unwrap_or("").to_string();
        c["cfg_name"] = json!(names.cfg_pin(&format!("{chip}:PA0")).and_then(|p| p.rsplit_once(':').map(|(k, _)| k.to_string())).unwrap_or_else(|| "mcu".into()));
        for p in c["pins"].as_array_mut().into_iter().flatten() {
            let r = format!("{chip}:{}", p["pin"].as_str().unwrap_or(""));
            p["cfg"] = json!(names.cfg_pin(&r));
            p["in_config"] = json!(taken.contains(&r));
        }
    }
    Ok(json!({"own": own, "running": running, "file": hw, "tree": super::show::tree(&hw), "pins": pins,
              "templates": super::edit::templates_json(), "thermistor_types": super::edit::thermistor_types(),
              "follows": super::switched_on(&m.meta["settings"]),
              "issues": super::check::check(&hw).iter().filter(|i| i.level != "info").map(|i| i.json()).collect::<Vec<_>>()}))
}

/// The window's printer.cfg actions: "plan" (what updating would do), "apply", "backups",
/// "restore" (the newest backup) or "restore:STAMP".
pub fn action(m: &Machine, what: &str) -> Result<Value> {
    match what {
        "plan" => Ok(plan(m, &super::of_printer(m)?.0)?.json()),
        "apply" => {
            let p = plan(m, &super::of_printer(m)?.0)?;
            if let Via::No(why) = &p.via {
                bail!("{why}");
            }
            apply(m, &p)
        }
        "backups" => Ok(json!({"backups": backups(m)})),
        "restore" => restore(m, None),
        w => match w.strip_prefix("restore:") {
            Some(stamp) => restore(m, Some(stamp)),
            None => bail!("\"{w}\": plan, apply, backups, restore[:STAMP]"),
        },
    }
}
