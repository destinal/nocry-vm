//! The "Instant" tweaks (opt-in, off unless chosen, less faithful than the printer): a Klipper
//! extra of ours (instant/scribbler_instant.py, a loader that stays the same, and
//! scribbler_instant_impl.py, which it loads anew at each Klipper start), put into the running printer's Klipper through
//! our adb service while one of them is on, and taken out again when all are off.
//!
//! - `fake_shaper` ("Instant input shaping"): SHAPER_CALIBRATE and TEST_RESONANCES return at once
//!   with what the full test gave on this emulated printer: the firmware's own command, macros,
//!   files and saving run as they are; only the shaking sweep with the accelerometer and the
//!   analysis are replaced by their recorded results (instant/recorded.json, measured on the
//!   emulated printer with the extra's record mode - our own numbers, never a vendor's file).
//!
//! Where the files go: the extra, its recorded results and scribbler_instant.cfg (its section)
//! into the folder of Klipper's extras (found from the running klippy's command line), and two
//! lines into the main printer.cfg (a comment, then `[include <extras>/scribbler_instant*.cfg]`).
//! The include is a pattern so that a Klipper whose extras folder lost the files (a firmware
//! update, a factory reset) starts as before. Off: the files and the two lines removed.
//!
//! What the running Klipper loaded is in /tmp/scribbler_instant.state (written by the extra when
//! Klipper reads its configuration, removed when Klipper restarts or stops): Klipper is restarted
//! by `sync` when that differs from what the settings want and it is idle.

use crate::adb::Connection;
use crate::adbfiles;
use crate::machine::Machine;
use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Value};
use sha2::{Digest, Sha256};

/// The extra (our own code: Klipper's documented interfaces only): its loader - Klipper keeps an
/// extra's module across RESTART, so the loader stays the same and reloads the rest - and the rest.
pub const LOADER: &str = include_str!("instant/scribbler_instant.py");
pub const EXTRA: &str = include_str!("instant/scribbler_instant_impl.py");
/// The recorded results: {"models": {MODEL: {"shaper": [records ...], "about": ...}}}.
const RECORDED: &str = include_str!("instant/recorded.json");
/// The tweaks served by the extra.
pub const TWEAKS: [&str; 2] = ["fake_shaper", "fake_mesh"];
const STATE: &str = "/tmp/scribbler_instant.state";
const MARK: &str = "# scribbler: the emulator's Instant tweaks (a less faithful speed-up) - removed when they are off";

fn recorded() -> &'static Value {
    static R: std::sync::OnceLock<Value> = std::sync::OnceLock::new();
    R.get_or_init(|| serde_json::from_str(RECORDED).expect("instant/recorded.json"))
}

fn sha12(b: &[u8]) -> String {
    Sha256::digest(b).iter().take(6).map(|x| format!("{x:02x}")).collect()
}

fn on(settings: &Value, id: &str) -> bool {
    matches!(settings[id].as_str(), Some("on")) || settings[id] == json!(true)
}

/// Whether any of the extra's tweaks is on.
pub fn wanted(settings: &Value) -> bool {
    TWEAKS.iter().any(|t| on(settings, t))
}

/// The model's recorded results, as the printer's scribbler_instant.json holds them.
pub fn data_for(model: &Value) -> Value {
    let id = model["id"].as_str().unwrap_or("");
    let r = &recorded()["models"][id];
    json!({"model": id, "shaper": r["shaper"].as_array().cloned().unwrap_or_default(), "bed_mesh": r["bed_mesh"].as_array().cloned().unwrap_or_default()})
}

/// What the tweak can replay on the model, in words; None: nothing recorded for it (fake_shaper:
/// every call runs for real; fake_mesh: BED_MESH_CALIBRATE probes for real, SCRIBBLER_MESH_LOAD
/// NAME=flat works all the same).
pub fn recorded_for(model: &Value, tweak: &str) -> Option<String> {
    let id = model["id"].as_str().unwrap_or("");
    let r = &recorded()["models"][id];
    let list = if tweak == "fake_mesh" { "bed_mesh" } else { "shaper" };
    r[list].as_array().is_some_and(|a| !a.is_empty()).then(|| r["about"].as_str().unwrap_or("recorded").to_string())
}

/// The section of scribbler_instant.cfg.
fn cfg_text(settings: &Value) -> String {
    let (s, b) = modes(settings);
    format!("[scribbler_instant]\nshaper: {s}\nbed_mesh: {b}\n")
}

/// The extra's modes for the settings: (shaper, bed_mesh), each "replay" or "off".
fn modes(settings: &Value) -> (&'static str, &'static str) {
    let m = |id| if on(settings, id) { "replay" } else { "off" };
    (m("fake_shaper"), m("fake_mesh"))
}

/// The line the extra writes when it is loaded with these files.
fn state_line(settings: &Value, data: &[u8]) -> String {
    let (s, b) = modes(settings);
    format!("shaper={s} bed_mesh={b} data={} code={}", sha12(data), sha12(EXTRA.as_bytes()))
}

/// Where the running Klipper lives on the printer: (its extras folder, its main config file),
/// from klippy's command line (relative paths against its working folder).
fn klipper_paths(c: &Connection) -> Result<(String, String)> {
    let out = c.run("for p in $(grep -l klippy /proc/[0-9]*/cmdline 2>/dev/null); do d=${p%/cmdline}; echo \"@@CWD $(readlink $d/cwd)\"; cat $p; echo; echo @@END; done")?;
    parse_paths(&String::from_utf8_lossy(&out)).ok_or_else(|| anyhow!("Klipper is not running on the printer (no klippy.py process)"))
}

fn parse_paths(out: &str) -> Option<(String, String)> {
    for block in out.split("@@END") {
        let Some(rest) = block.trim_start().strip_prefix("@@CWD ") else { continue };
        let (cwd, cmd) = rest.split_once('\n').unwrap_or((rest, ""));
        let args: Vec<&str> = cmd.trim_end_matches('\n').split('\0').map(str::trim).collect();
        let Some(i) = args.iter().position(|a| a.ends_with("klippy.py") && !a.contains(' ')) else { continue };
        let abs = |p: &str| if p.starts_with('/') { p.to_string() } else { format!("{}/{p}", cwd.trim()) };
        let klippy = abs(args[i]);
        let cfg = args[i + 1..].iter().find(|a| !a.starts_with('-') && a.ends_with(".cfg")).map(|a| abs(a))?;
        let extras = format!("{}/extras", klippy.rsplit_once('/').map(|x| x.0).unwrap_or("."));
        return Some((extras, cfg));
    }
    None
}

fn read(c: &Connection, path: &str) -> Result<Option<Vec<u8>>> {
    let q = adbfiles::quote(path)?;
    let (out, _) = c.run_status(&format!("if [ -f {q} ]; then echo Y; cat {q}; else echo N; fi"))?;
    Ok(match out.strip_prefix(b"Y\n") {
        Some(b) => Some(b.to_vec()),
        None => None,
    })
}

fn write(c: &Connection, path: &str, data: &[u8]) -> Result<()> {
    let mut s = adbfiles::Sync::open(c)?;
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs() as u32).unwrap_or(0);
    s.send(path, 0o644, now, &mut std::io::Cursor::new(data), &mut |_| true).with_context(|| format!("writing {path} on the printer"))?;
    Ok(())
}

/// printer.cfg with our two lines added at its top (`on`) or taken out; None: as it is.
fn edited_cfg(text: &str, include: &str, on: bool) -> Option<String> {
    let ours = |l: &str| l.trim() == MARK || (l.trim_start().starts_with("[include") && l.contains("scribbler_instant"));
    let kept: Vec<&str> = text.lines().filter(|l| !ours(l)).collect();
    let mut out = String::new();
    if on {
        out += MARK;
        out += "\n";
        out += include;
        out += "\n";
    }
    for l in kept {
        out += l;
        out += "\n";
    }
    if !text.ends_with('\n') && !text.is_empty() {
        out.pop();
    }
    (out != text).then_some(out)
}

/// The printer's files made as the settings want them (through adb; the printer runs).
/// {"changed": [what], "loaded": the running Klipper's line or null, "want": the line wanted or
/// null, "restart": whether Klipper must restart to load what is there}.
pub fn put(m: &Machine) -> Result<Value> {
    let c = Connection::to(m).context("this needs the printer's adb service (made with adb=on, or the window's Developer access)")?;
    let (extras, cfg) = klipper_paths(&c)?;
    let settings = &m.meta["settings"];
    let want = wanted(settings);
    let data = serde_json::to_vec(&data_for(&m.model()))?;
    let include = format!("[include {extras}/scribbler_instant*.cfg]");
    let mut changed = Vec::new();
    let files: [(String, Vec<u8>); 4] = [(format!("{extras}/scribbler_instant.py"), LOADER.as_bytes().to_vec()),
                                         (format!("{extras}/scribbler_instant_impl.py"), EXTRA.as_bytes().to_vec()),
                                         (format!("{extras}/scribbler_instant.json"), data.clone()),
                                         (format!("{extras}/scribbler_instant.cfg"), cfg_text(settings).into_bytes())];
    // (a compiled copy of an older extra beside it would be taken in its place by some
    // firmwares' Python - Creality's keeps .pyc files next to the sources)
    let q = adbfiles::quote(&extras)?;
    let compiled = format!("rm -f {q}/scribbler_instant.pyc {q}/scribbler_instant_impl.pyc {q}/__pycache__/scribbler_instant.* {q}/__pycache__/scribbler_instant_impl.*");
    if want {
        for (p, b) in &files {
            if read(&c, p)?.as_deref() != Some(b.as_slice()) {
                write(&c, p, b)?;
                changed.push(format!("wrote {p}"));
            }
        }
        if !changed.is_empty() {
            adbfiles::sh(&c, &compiled)?;
        }
    }
    let text = read(&c, &cfg)?.ok_or_else(|| anyhow!("{cfg} is not there"))?;
    if let Some(new) = edited_cfg(&String::from_utf8_lossy(&text), &include, want) {
        write(&c, &cfg, new.as_bytes())?;
        changed.push(format!("{} {include} in {cfg}", if want { "put" } else { "took out" }));
    }
    if !want {
        for (p, _) in &files {
            if read(&c, p)?.is_some() {
                adbfiles::sh(&c, &format!("rm -f {}", adbfiles::quote(p)?))?;
                changed.push(format!("removed {p}"));
            }
        }
        adbfiles::sh(&c, &compiled)?;
    }
    if !changed.is_empty() {
        let _ = c.run("sync");
    }
    let loaded = read(&c, STATE)?.map(|b| String::from_utf8_lossy(&b).trim().to_string());
    let want_line = want.then(|| state_line(settings, &data));
    let restart = loaded != want_line;
    Ok(json!({"changed": changed, "loaded": loaded, "want": want_line, "restart": restart, "extras": extras, "config": cfg}))
}

/// Klipper's RESTART, sent until Klipper is seen to leave "ready" (a second time when it is not
/// within 30 s: Creality's LAN service can lose a command while Klipper reconnects to it).
fn restart(m: &Machine) -> bool {
    for _ in 0..2 {
        // (Klipper restarts while answering: the answer may be lost)
        let _ = m.gcode("RESTART");
        for _ in 0..30 {
            if crate::tools::look(m).klippy.as_deref() != Some("ready") {
                return true;
            }
            std::thread::sleep(std::time::Duration::from_secs(1));
        }
    }
    false
}

/// `put`, then Klipper's RESTART where what it loaded differs and it is ready and idle (never
/// during a print or a running command). {"changed", "restarted": bool, "why_not": ...}.
pub fn sync(m: &Machine) -> Result<Value> {
    if !m.running() {
        bail!("the printer is off: applied when it runs");
    }
    let mut r = put(m)?;
    r["restarted"] = json!(false);
    if r["restart"] == true {
        let s = crate::tools::look(m);
        // (Klipper stopped by our own extra's section - an older extra, a wrong file: restarted all the same)
        let ours = s.klippy.as_deref() == Some("error") && s.klippy_message.contains("scribbler_instant");
        if ours {
            r["restarted"] = json!(restart(m));
        } else if s.klippy.as_deref() != Some("ready") {
            r["why_not"] = json!(format!("Klipper is not ready ({})", s.klippy.as_deref().unwrap_or("not answering")));
        } else if s.busy || s.print.as_deref().is_some_and(|p| p == "printing" || p == "paused") {
            r["why_not"] = json!("pending until idle: a print or commands are running");
        } else {
            // (Klipper restarts while answering: the answer may be lost)
            r["restarted"] = json!(restart(m));
        }
    }
    Ok(r)
}

/// What the running printer has, without changing anything: {"loaded": the running Klipper's
/// line or null, "want": the line wanted or null, "applied": bool}.
pub fn state(m: &Machine) -> Result<Value> {
    let c = Connection::to(m).context("no adb service on this printer")?;
    let loaded = read(&c, STATE)?.map(|b| String::from_utf8_lossy(&b).trim().to_string());
    let settings = &m.meta["settings"];
    let data = serde_json::to_vec(&data_for(&m.model()))?;
    let want = wanted(settings).then(|| state_line(settings, &data));
    Ok(json!({"applied": loaded == want, "loaded": loaded, "want": want}))
}

/// Keeps the running printer's Klipper as the Instant tweaks' settings want it (in the printer's
/// own `scribbler run`, beside `tweaks::keep_applied`): each time Klipper becomes ready and when
/// one of the settings changes, `sync` - the files put in or taken out, Klipper restarted when
/// idle. Only for a printer with our adb service; a few restarts a run at most.
pub fn keep(id: String) {
    std::thread::spawn(move || {
        let mut was_ready = false;
        let mut last = Value::Null;
        let mut restarts = 0;
        let mut pending = false;
        loop {
            std::thread::sleep(std::time::Duration::from_secs(10));
            let Ok(m) = Machine::open(&id) else { return };
            if !m.running() || !crate::adb::has(&m) {
                was_ready = false;
                continue;
            }
            let now: Value = TWEAKS.iter().map(|t| (t.to_string(), m.meta["settings"][*t].clone())).collect::<serde_json::Map<_, _>>().into();
            // never set on this printer (switching one off saves "off"): nothing to look at
            if now.as_object().is_some_and(|o| o.values().all(Value::is_null)) {
                continue;
            }
            let ready = crate::tools::look(&m).klippy.as_deref() == Some("ready");
            let due = ready && (!was_ready || now != last || pending);
            was_ready = ready;
            if !due {
                continue;
            }
            last = now;
            match sync(&m) {
                Ok(r) => {
                    pending = r["restart"] == true && r["restarted"] != true;
                    if r["changed"].as_array().is_some_and(|a| !a.is_empty()) || r["restarted"] == true {
                        eprintln!("tweaks: instant: {}{}", r["changed"].as_array().map(|a| a.iter().filter_map(Value::as_str).collect::<Vec<_>>().join("; ")).unwrap_or_default(),
                                  if r["restarted"] == true { "; Klipper restarted to load or unload it" } else { "" });
                    }
                    if r["restarted"] == true {
                        restarts += 1;
                        was_ready = false;
                        if restarts >= 3 {
                            eprintln!("tweaks: instant: Klipper did not load the extra after {restarts} restarts; left as it is");
                            return;
                        }
                    }
                }
                Err(e) => {
                    pending = false;
                    eprintln!("tweaks: instant: {e:#}");
                }
            }
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn paths_from_cmdlines() {
        let out = "@@CWD /\n/usr/share/klippy-env/bin/python\0/usr/share/klipper/klippy/klippy.py\0/usr/data/printer_data/config/printer.cfg\0-l\0/x.log\0-a\0/tmp/klippy_uds\0\n@@END\n\
                   @@CWD /root\npython3\0-c\0if any(x.endswith(b\"klippy.py\") for x in a):\n  pass\0\n@@END\n";
        assert_eq!(parse_paths(out), Some(("/usr/share/klipper/klippy/extras".into(), "/usr/data/printer_data/config/printer.cfg".into())));
        let rel = "@@CWD /home/sovol\n/home/sovol/klippy-env/bin/python\0klipper/klippy/klippy.py\0printer_data/config/printer.cfg\0-a\0/tmp/x\0\n@@END\n";
        assert_eq!(parse_paths(rel), Some(("/home/sovol/klipper/klippy/extras".into(), "/home/sovol/printer_data/config/printer.cfg".into())));
        assert_eq!(parse_paths("@@CWD /\nsh\0-c\0grep klippy\0\n@@END\n"), None);
    }

    #[test]
    fn printer_cfg_lines() {
        let inc = "[include /k/extras/scribbler_instant*.cfg]";
        let cfg = "# K1C\n[include gcode_macro.cfg]\n#*# <---- SAVE_CONFIG ---->\n";
        let on = edited_cfg(cfg, inc, true).unwrap();
        assert_eq!(on, format!("{MARK}\n{inc}\n{cfg}"));
        assert_eq!(edited_cfg(&on, inc, true), None);
        assert_eq!(edited_cfg(&on, inc, false).unwrap(), cfg);
        assert_eq!(edited_cfg(cfg, inc, false), None);
        // a hand-made include of ours (an older place) is taken out too
        assert_eq!(edited_cfg(&format!("[include scribbler_instant*.cfg]\n{cfg}"), inc, false).unwrap(), cfg);
    }

    #[test]
    fn recorded_results_parse() {
        for (id, r) in recorded()["models"].as_object().unwrap() {
            for rec in r["shaper"].as_array().unwrap() {
                assert!(matches!(rec["kind"].as_str(), Some("sweep" | "analysis")), "{id}");
            }
        }
    }
}
