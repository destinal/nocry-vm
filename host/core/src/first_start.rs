//! The tweak "Skip the first-start pages and calibration" (`skip_setup`; opt-in, off unless
//! chosen): a printer made from its maker's firmware starts at its home screen, ready, instead
//! of with the long first-start guide and the device calibration. It is less faithful than the
//! printer - a new printer asks for both - so it is a visible choice (the New printer dialog,
//! the Tweaks tab, `create ... skip_setup=on`, `set ID skip_setup=on`), shown in the printer's
//! window while it is on, and listed among the speed-ups a test run reports.
//!
//! What it writes is what the firmware's own pages and calibration leave in the printer's
//! storage when they end, and nothing else: found by comparing a printer taken through them by
//! its recipe (the golden printer) with a new one, and in the firmware's own code. The written
//! calibration results are what that calibration measures on the simulated printer, never a
//! printer's real ones: each value says where it comes from. The printer must be off.
//!
//! The Snapmaker U1 (recipe u1-stock): in the `oem` partition, /oem/printer_data/config -
//! - gui_config.json, the screen program's state: the guide passed, the top cover's hints shown,
//!   the three calibrations passed (`gui_config`);
//! - snapmaker/extruder_base_position.json: where each tool head's nozzle was found in the bed's
//!   calibration hole (the offset calibration; Klipper's extruders take their G-code offsets
//!   from the differences);
//! - snapmaker/bed_mesh_default.json: the heated bed leveling's 13 x 13 mesh;
//! - snapmaker/input_shaper.json: the vibration compensation's result.
//!
//! The region (Global, "int") the guide sends to Snapmaker's cloud service is not written: it
//! lives beside the LAN access code in printer_data/mqtt/client.json, which unisrv keeps; it
//! matters only for Snapmaker's cloud. The Wi-Fi network is joined as for every U1 (`snapmaker::join_wifi`).

use crate::disk;
use crate::machine::Machine;
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use std::path::Path;

/// The setting.
pub const KEY: &str = "skip_setup";

/// The printers it has been worked out for.
#[derive(Clone, Copy, PartialEq, Debug)]
enum Kind {
    SnapmakerU1,
}

fn kind(model: &Value) -> Option<Kind> {
    let id = model["line_of"].as_str().or(model["id"].as_str()).unwrap_or("");
    match id {
        "snapmaker-u1" => Some(Kind::SnapmakerU1),
        _ => None,
    }
}

pub fn supported(model: &Value) -> bool {
    kind(model).is_some()
}

/// For the New printer dialog (the model list's "skip_setup"): whether it can be chosen for the
/// model, and what it skips.
pub fn offer(model: &Value) -> Value {
    match kind(model) {
        Some(Kind::SnapmakerU1) => json!({"can": true, "skips": "the first-start pages (language, region, terms, network, account) and the Device Calibration (nozzle cleaning, tool head offsets, bed leveling, vibration compensation)"}),
        None => json!({"can": false, "why": "Not worked out for this printer yet."}),
    }
}

// ---- the Snapmaker U1

const U1_PART: &str = "oem";
const U1_CONFIG: &str = "/printer_data/config";
const U1_GUI_CONFIG: &str = "/printer_data/config/gui_config.json";
const U1_SNAPMAKER: &str = "/printer_data/config/snapmaker";
/// The calibration results, in /oem/printer_data/config/snapmaker (Klipper's `get_snapmaker_config_dir`).
const U1_RESULTS: [&str; 3] = ["extruder_base_position.json", "bed_mesh_default.json", "input_shaper.json"];

/// Where the U1's offset calibration (XYZ_OFFSET_CALIBRATE: the nozzle into the bed's hole at
/// X 13 Y 234.5, the build plate off) found the first tool head's nozzle on the golden printer
/// u1-stock (firmware 2.1.2.159): its /oem/printer_data/config/snapmaker/extruder_base_position.json.
/// The simulation has no noise; the micrometres off the hole's middle come from the probing's steps.
const U1_HOLE: [f64; 2] = [13.0, 234.5];
const U1_HEAD0: [f64; 3] = [12.997671, 234.500478, -2.684583];
/// The heated bed leveling there: 169 points of a flat simulated bed, all between 0.08875 and
/// 0.089583 mm (the coil's steps of 1/2400 mm) - their mean, at every point.
const U1_MESH_Z: f64 = 0.089359;
/// ... and its vibration compensation: the shapers Klipper chose against the simulated tool head's
/// resonances (52 Hz in X, 43 Hz in Y: printer_boards.c, accel_hz).
const U1_SHAPER: [(&str, f64); 2] = [("axis_x", 53.4), ("axis_y", 44.0)];

/// `v` pretty, each level indented by `indent` (serde_json's two spaces a level, put in its
/// place: a JSON string has no raw line breaks, so every line's leading spaces are indentation).
fn indented(v: &Value, indent: &str) -> Vec<u8> {
    let text = serde_json::to_string_pretty(v).unwrap_or_default();
    text.lines()
        .map(|l| {
            let body = l.trim_start_matches(' ');
            indent.repeat((l.len() - body.len()) / 2) + body
        })
        .collect::<Vec<_>>()
        .join("\n")
        .into_bytes()
}

/// JSON as Snapmaker's Klipper writes it (json.dumps, indent 4).
fn klipper_json(v: &Value) -> Vec<u8> {
    indented(v, "    ")
}

/// ... and as the screen program writes its own (cJSON, tabs).
fn gui_json(v: &Value) -> Vec<u8> {
    indented(v, "\t")
}

/// The screen program's state after the first start: as the golden printer's, kept where the
/// printer has a file of its own already (its language, its screen timeout ...).
fn u1_gui_config(old: &[u8]) -> Value {
    let mut c: Value = serde_json::from_slice(old).ok().filter(Value::is_object).unwrap_or_else(|| {
        json!({"system": {"guide_pass": 1, "language": "", "screen_close_time_new": 900, "wifi_compatible": 0, "wifi_opened": 1,
                          "auto_color_mapping": 1, "open_root": 0, "top_cover_guide": 1},
               "calibration": {"offset_pass": 1, "bedmesh_pass": 1, "shaper_pass": 1, "motor_denoise_pass": 0},
               "factory": {"full_test_pass": 0}})
    });
    for (section, keys) in [("system", &["guide_pass", "top_cover_guide", "wifi_opened"][..]), ("calibration", &["offset_pass", "bedmesh_pass", "shaper_pass"][..])] {
        if !c[section].is_object() {
            c[section] = json!({});
        }
        for k in keys {
            c[section][*k] = json!(1);
        }
    }
    c
}

/// Each tool head's nozzle in the calibration hole: the first head's as measured, the others
/// by how the simulated nozzles sit against the first (the description's docks: offset, mm) -
/// a nozzle that sits further +X is found further -X in the hole, as the calibration found
/// them on u1-stock (to 0.003 mm). A hole elsewhere moves them all.
fn u1_base_positions(desc: &Value) -> Result<Value> {
    let heads = desc["docks"]["heads"].as_array().filter(|h| !h.is_empty()).ok_or_else(|| anyhow!("the printer's description has no tool heads"))?;
    let hole = [desc["docks"]["hole"]["x"].as_f64().unwrap_or(U1_HOLE[0]), desc["docks"]["hole"]["y"].as_f64().unwrap_or(U1_HOLE[1])];
    let mut out = json!({});
    for (n, h) in heads.iter().enumerate() {
        let off = |i: usize| h["offset"][i].as_f64().unwrap_or(0.0);
        let p = [U1_HEAD0[0] + hole[0] - U1_HOLE[0] - off(0), U1_HEAD0[1] + hole[1] - U1_HOLE[1] - off(1), U1_HEAD0[2] - off(2)];
        let name = if n == 0 { "extruder".to_string() } else { format!("extruder{n}") };
        out[name] = json!({"base_position": p.map(|v| (v * 1e6).round() / 1e6)});
    }
    Ok(out)
}

fn u1_mesh() -> Value {
    let row = vec![json!(U1_MESH_Z); 13];
    json!({"version": 1, "profile": {"points": vec![json!(row); 13],
           "mesh_params": {"x_count": 13, "y_count": 13, "mesh_x_pps": 2, "mesh_y_pps": 2, "algo": "bicubic", "tension": 0.2,
                           "min_x": 3.0, "max_x": 267.0, "min_y": 3.0, "max_y": 267.0}}})
}

fn u1_shaper() -> Value {
    let mut s = json!({});
    for (axis, hz) in U1_SHAPER {
        s[axis] = json!({"type": "mzv", "freq": hz, "damping_ratio": 0.1});
    }
    s
}

/// The files, written into the image's oem partition (as root: the firmware's start-up gives
/// /oem/printer_data to its user at every start, S48setup-lava-env). What was written, in words.
fn u1_write(image: &Path, scratch: &Path, desc: &Value, fs_ok: &dyn Fn(&disk::Fs) -> Result<()>) -> Result<Vec<String>> {
    let fs = disk::Fs::open(image, U1_PART).ok_or_else(|| anyhow!("the image has no {U1_PART} partition"))?;
    fs_ok(&fs)?;
    let bases = u1_base_positions(desc)?;
    let files: Vec<(String, Vec<u8>)> = vec![
        (U1_GUI_CONFIG.to_string(), gui_json(&u1_gui_config(&fs.read(U1_GUI_CONFIG)))),
        (format!("{U1_SNAPMAKER}/{}", U1_RESULTS[0]), klipper_json(&bases)),
        (format!("{U1_SNAPMAKER}/{}", U1_RESULTS[1]), klipper_json(&u1_mesh())),
        (format!("{U1_SNAPMAKER}/{}", U1_RESULTS[2]), klipper_json(&u1_shaper())),
    ];
    fs.mkdirs(U1_CONFIG)?;
    fs.mkdirs(U1_SNAPMAKER)?;
    let tmp = scratch.join("first-start.tmp");
    for (path, data) in &files {
        std::fs::write(&tmp, data)?;
        let r = fs.write(path, &tmp);
        if r.is_err() {
            let _ = std::fs::remove_file(&tmp);
        }
        r?;
        if fs.read(path) != *data {
            let _ = std::fs::remove_file(&tmp);
            bail!("could not write {path} into the printer's storage");
        }
    }
    let _ = std::fs::remove_file(&tmp);
    let said = |n: &str| bases[n]["base_position"].as_array().map(|a| a.iter().map(|v| format!("{:.3}", v.as_f64().unwrap_or(0.0))).collect::<Vec<_>>().join("/")).unwrap_or_default();
    Ok(vec![
        "the screen's first start done: guide passed, top cover hints shown, offset, bed leveling and vibration calibrations passed (gui_config.json)".into(),
        format!("tool head offsets: the nozzles found in the calibration hole at {} mm (heads 1 to 4, X/Y/Z), as the offset calibration measures the simulated heads",
                (0..bases.as_object().map_or(0, |o| o.len())).map(|n| said(&if n == 0 { "extruder".into() } else { format!("extruder{n}") })).collect::<Vec<_>>().join(", ")),
        format!("bed leveling: a flat 13 x 13 mesh at {U1_MESH_Z} mm, as measured on the simulated flat bed"),
        format!("vibration compensation: mzv {} Hz in X, {} Hz in Y, as measured against the simulated resonances", U1_SHAPER[0].1, U1_SHAPER[1].1),
    ])
}

/// Undone: the files removed, as Snapmaker's factory reset removes them (restore-factory.sh):
/// the next start begins with the first-start pages again.
fn u1_remove(image: &Path, fs_ok: &dyn Fn(&disk::Fs) -> Result<()>) -> Result<Vec<String>> {
    let fs = disk::Fs::open(image, U1_PART).ok_or_else(|| anyhow!("the image has no {U1_PART} partition"))?;
    fs_ok(&fs)?;
    let mut lines = vec![format!("rm {U1_GUI_CONFIG}")];
    lines.extend(U1_RESULTS.iter().map(|f| format!("rm {U1_SNAPMAKER}/{f}")));
    fs.script(&lines)?;
    Ok(vec!["the screen's first-start state and the calibration results removed, as the printer's factory reset removes them: the next start shows the first-start pages".into()])
}

// ---- for the printer

/// Writes the state on a printer that is off; `on` false removes it again. Lines of what was done.
pub fn apply(m: &Machine, on: bool) -> Result<Vec<String>> {
    let k = kind(&m.model()).ok_or_else(|| anyhow!("{KEY}: not worked out for the {} yet", m.model()["name"].as_str().unwrap_or("model")))?;
    if m.running() {
        bail!("{KEY}: the printer's storage is written, so only while it is off");
    }
    let ok = |fs: &disk::Fs| m.may_write(fs);
    match (k, on) {
        (Kind::SnapmakerU1, true) => {
            let mut desc = m.desc();
            if !desc["docks"].is_object() {
                // (a printer just made: described now, as a start would)
                let _ = m.prepare();
                desc = m.desc();
            }
            u1_write(&m.image(), &m.dir, &desc, &ok)
        }
        (Kind::SnapmakerU1, false) => u1_remove(&m.image(), &ok),
    }
}

/// The setting checked: on or off.
pub fn check(v: &Value) -> Result<bool> {
    match v {
        Value::Bool(b) => Ok(*b),
        Value::String(s) if matches!(s.as_str(), "on" | "true" | "yes" | "1") => Ok(true),
        Value::String(s) if matches!(s.as_str(), "off" | "false" | "no" | "0") => Ok(false),
        _ => bail!("{KEY}: on (the printer starts at its home screen, its first start and calibration done) or off"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn u1_state() {
        // the golden printer's own file, as the screen program left it
        let golden = br#"{"system": {"guide_pass": 0, "language": "de", "screen_close_time_new": 300}, "calibration": {"offset_pass": 0}}"#;
        let c = u1_gui_config(golden);
        assert_eq!(c["system"]["guide_pass"], 1);
        assert_eq!(c["system"]["language"], "de");
        assert_eq!(c["system"]["screen_close_time_new"], 300);
        assert_eq!(c["calibration"], json!({"offset_pass": 1, "bedmesh_pass": 1, "shaper_pass": 1}));
        let fresh = u1_gui_config(b"");
        assert_eq!(fresh["system"]["guide_pass"], 1);
        assert_eq!(fresh["calibration"]["motor_denoise_pass"], 0);
        assert!(String::from_utf8(gui_json(&fresh)).unwrap().contains("\n\t\"system\": {\n\t\t\"guide_pass\": 1"));
        // the simulated heads (cfg.rs's offsets): the values the offset calibration found on u1-stock, to 0.003 mm
        let desc = json!({"docks": {"heads": [{"offset": [0.0, 0.0, 0.0]}, {"offset": [0.12, -0.08, 0.04]}, {"offset": [-0.15, 0.10, -0.06]}, {"offset": [0.07, 0.18, 0.09]}],
                                    "hole": {"x": 13.0, "y": 234.5}}});
        let b = u1_base_positions(&desc).unwrap();
        let measured = [[12.997671334996772, 234.50047786028827, -2.684583333297013], [12.87572205417304, 234.57945275409094, -2.724583333294312],
                        [13.14576350918881, 234.40039910375555, -2.624583333291855], [12.925942435222057, 234.31993208071646, -2.774583333289539]];
        for (n, want) in measured.iter().enumerate() {
            let name = if n == 0 { "extruder".to_string() } else { format!("extruder{n}") };
            for i in 0..3 {
                let got = b[&name]["base_position"][i].as_f64().unwrap();
                assert!((got - want[i]).abs() < 0.003, "{name} {i}: {got} against {}", want[i]);
            }
        }
        assert_eq!(u1_mesh()["profile"]["points"].as_array().unwrap().len(), 13);
        assert_eq!(u1_shaper()["axis_y"]["freq"], 44.0);
        assert!(supported(&json!({"id": "snapmaker-u1"})) && !supported(&json!({"id": "k3"})));
        assert!(check(&json!("on")).unwrap() && !check(&json!("off")).unwrap() && check(&json!("maybe")).is_err());
    }
}
