//! Klipper's printer.cfg from the machine file (design 2.5): what the parts say, as printer.cfg's
//! sections and keys, and a printer's configuration files updated to say it - everything
//! understood, nothing else touched, what was left listed.
//!
//! - Parts added with `hw add` carry their section (`"klipper": {"section": ..., keys}`): the
//!   whole section is written, into a block of its own at the end of printer.cfg (ahead of
//!   Klipper's SAVE_CONFIG block) - or, where a file of the configuration has that section
//!   already, its keys are set there.
//! - The parts of the stock configuration that this program understands (steppers, the hot end's
//!   and the bed's heaters, further heaters, thermistors that feel the room, the built-in servo
//!   probe, the accelerometer) have their pins set in their own sections where they differ,
//!   the pin's modifiers (`^`, `!`, `~`) as they were.
//! - Sections of parts taken out (`firmware_config.removed_sections`) are commented out, marked,
//!   and come back when the part comes back.
//! - Anything else - and parts whose section is not known - is left as it is and listed.

use super::split_ref;
use indexmap::IndexMap;
use serde_json::Value;

/// The block of printer.cfg that holds the sections of added parts.
pub const BEGIN: &str = "# >>> scribbler hardware (hardware.json; `scribbler hw ID config` writes it)";
pub const END: &str = "# <<< scribbler hardware";
/// A line of a section commented out because its part was taken out.
pub const OFF_TAG: &str = "#scribbler:hw:";
const SAVE_MARK: &str = "#*# <---------------------- SAVE_CONFIG ---------------------->";

/// The printer's chips as printer.cfg names them: (chip id in the machine file, name in printer.cfg).
pub struct Names(Vec<(String, String)>);

impl Names {
    /// From the configuration's [mcu] / [mcu NAME] sections (cfg.rs names a chip by the part of
    /// that name before "_mcu", "leveling_mcu" being "bed") and the chips' own "klipper" names.
    pub fn of(hw: &Value, files: &IndexMap<String, String>) -> Names {
        let mut out: Vec<(String, String)> = Vec::new();
        for c in hw["boards"].as_array().into_iter().flatten().flat_map(|b| b["chips"].as_array().cloned().unwrap_or_default()) {
            if let (Some(id), Some(k)) = (c["id"].as_str(), c["klipper"].as_str()) {
                out.push((id.to_string(), k.to_string()));
            }
        }
        for text in files.values() {
            for (name, _) in sections(text) {
                let Some(rest) = name.strip_prefix("mcu") else { continue };
                let k = rest.trim();
                let k = if k.is_empty() { "mcu" } else { k };
                if rest.is_empty() || rest.starts_with(' ') {
                    let id = super::import::short_name(k).to_string();
                    if !out.iter().any(|(i, _)| *i == id) {
                        out.push((id, k.to_string()));
                    }
                }
            }
        }
        Names(out)
    }

    fn klipper(&self, id: &str) -> String {
        self.0.iter().find(|(i, _)| i == id).map(|(_, k)| k.clone()).unwrap_or_else(|| id.to_string())
    }

    fn id(&self, klipper: &str) -> String {
        self.0.iter().find(|(_, k)| k == klipper).map(|(i, _)| i.clone()).unwrap_or_else(|| super::import::short_name(klipper).to_string())
    }

    /// "nozzle:PC0" -> "nozzle_mcu:PC0", "mcu:PC1" -> "PC1".
    pub fn cfg_pin(&self, r: &str) -> Option<String> {
        let (chip, pin) = split_ref(r)?;
        let k = self.klipper(chip);
        Some(if k == "mcu" { pin.to_string() } else { format!("{k}:{pin}") })
    }

    /// A pin as printer.cfg writes it ("^!nozzle_mcu: PA9") -> (the machine file's reference,
    /// the modifiers): None for what is not a chip's pin.
    pub fn pin_ref(&self, text: &str) -> Option<(String, String)> {
        let t: String = text.split('#').next().unwrap_or("").chars().filter(|c| !c.is_whitespace()).collect();
        let mods: String = t.chars().take_while(|c| "^!~".contains(*c)).collect();
        let rest = &t[mods.len()..];
        let (chip, pin) = match rest.split_once(':') {
            Some((c, p)) => (self.id(c), p),
            None => ("mcu".to_string(), rest),
        };
        let pin = pin.trim_start_matches(['^', '!', '~']);
        super::is_port_pin(pin).then(|| (format!("{chip}:{pin}"), mods))
    }
}

/// A file's sections: (name with its words joined by one space, the line numbers of its header
/// and of its last line), up to Klipper's SAVE_CONFIG block.
pub fn sections(text: &str) -> Vec<(String, (usize, usize))> {
    let mut out: Vec<(String, (usize, usize))> = Vec::new();
    for (i, line) in text.split('\n').enumerate() {
        if line.starts_with(SAVE_MARK) || line.starts_with("#*#") {
            break;
        }
        let l = line.trim_start();
        if l.starts_with('[') {
            if let Some(end) = l.find(']') {
                let name = l[1..end].split_whitespace().collect::<Vec<_>>().join(" ");
                out.push((name, (i, i)));
                continue;
            }
        }
        if let Some(last) = out.last_mut() {
            if !line.trim().is_empty() && !line.trim_start().starts_with('#') {
                last.1 .1 = i;
            }
        }
    }
    out
}

fn glob_match(pattern: &str, name: &str) -> bool {
    match pattern.split_once('*') {
        None => pattern == name,
        Some((a, rest)) => name.starts_with(a) && (0..=name.len() - a.len()).any(|i| glob_match(rest, &name[a.len() + i..])),
    }
}

/// The files Klipper reads: printer.cfg and what it includes ([include NAME], with `*`), in
/// the configuration's folder (a file beside printer.cfg that it does not include - Creality's
/// factory_printer.cfg - is not the printer's configuration).
pub fn included(files: &IndexMap<String, String>) -> Vec<String> {
    let mut out = vec!["printer.cfg".to_string()];
    let mut i = 0;
    while i < out.len() {
        let text = files.get(&out[i]).cloned().unwrap_or_default();
        for (name, _) in sections(&text) {
            let Some(pat) = name.strip_prefix("include ") else { continue };
            let pat = pat.trim().trim_start_matches("./");
            for f in files.keys() {
                if glob_match(pat, f) && !out.contains(f) {
                    out.push(f.clone());
                }
            }
        }
        i += 1;
    }
    out.retain(|f| files.contains_key(f));
    out
}

/// What the machine file wants printer.cfg to say of one part.
#[derive(Debug, Clone, PartialEq)]
pub struct Want {
    pub part: String,
    pub section: String,
    pub keys: Vec<(String, String)>,
    /// the whole section is the part's (added with `hw add`): written in full where it is missing
    pub whole: bool,
}

fn num_text(v: &Value) -> String {
    match v {
        Value::String(s) => s.clone(),
        Value::Number(n) => n.to_string(),
        Value::Bool(b) => if *b { "True".into() } else { "False".into() },
        _ => v.to_string(),
    }
}

/// The sections the machine file's parts make, and the parts this program cannot say in
/// printer.cfg (their ids, with why).
pub fn wants(hw: &Value, names: &Names) -> (Vec<Want>, Vec<String>) {
    let mut out = Vec::new();
    let mut left = Vec::new();
    for p in hw["parts"].as_array().into_iter().flatten() {
        if p["empty"] == true {
            continue;
        }
        let id = p["id"].as_str().unwrap_or("").to_string();
        let sim = &p["sim"];
        let pin = |k: &str| sim[k].as_str().and_then(|r| names.cfg_pin(r));
        let kind = p["kind"].as_str().unwrap_or("");
        let use_ = p["use"].as_str().unwrap_or("");
        if let Some(k) = p["klipper"].as_object() {
            // a part of ours: its whole section
            let section = k.get("section").and_then(Value::as_str).unwrap_or(&id).to_string();
            let mut keys: Vec<(String, String)> = Vec::new();
            let not = |b: bool| if b { "!" } else { "" };
            match kind {
                "heater" => {
                    keys.push(("heater_pin".into(), format!("{}{}", not(sim["heat_low"] == true), pin("pin").unwrap_or_default())));
                    keys.push(("sensor_type".into(), k.get("sensor_type").map(num_text).unwrap_or_else(|| "EPCOS 100K B57560G104F".into())));
                    keys.push(("sensor_pin".into(), pin("adc").unwrap_or_default()));
                }
                "thermistor" => {
                    keys.push(("sensor_type".into(), k.get("sensor_type").map(num_text).unwrap_or_else(|| "EPCOS 100K B57560G104F".into())));
                    keys.push(("sensor_pin".into(), pin("analog_in").unwrap_or_default()));
                }
                "fan" => {
                    keys.push(("pin".into(), format!("{}{}", not(sim["drive_low"] == true), pin("drive0").unwrap_or_default())));
                    if let Some(t) = pin("tach") {
                        keys.push(("tachometer_pin".into(), format!("^{t}")));
                    }
                }
                _ => {}
            }
            for (key, v) in k {
                if key != "section" && key != "sensor_type" {
                    keys.push((key.clone(), num_text(v)));
                }
            }
            out.push(Want { part: id, section, keys, whole: true });
            continue;
        }
        // a part of the stock configuration: its pins, in its own section
        let (section, keys): (Option<String>, Vec<(&str, &str)>) = match (kind, use_) {
            ("stepper", _) if matches!(id.as_str(), "stepper_x" | "stepper_y" | "stepper_z" | "extruder") || id.starts_with("stepper_") || id.starts_with("extruder") => {
                let mut k = vec![("step_pin", "step"), ("dir_pin", "dir")];
                if !sim["stop"].is_null() {
                    k.push(("endstop_pin", "stop"));
                }
                (Some(id.clone()), k)
            }
            ("stepper-driver", _) => {
                let chip = p["part"].as_str().and_then(|r| r.rsplit('/').next()).unwrap_or("tmc2209");
                (id.strip_suffix("_driver").map(|s| format!("{chip} {s}")), vec![("uart_pin", "rx"), ("diag_pin", "diag")])
            }
            ("heater", "hotend") => (Some("extruder".into()), vec![("heater_pin", "pin"), ("sensor_pin", "adc")]),
            ("heater", "bed") => (Some("heater_bed".into()), vec![("heater_pin", "pin"), ("sensor_pin", "adc")]),
            ("heater", "generic") => (sim["section"].as_str().map(str::to_string), vec![("heater_pin", "pin"), ("sensor_pin", "adc")]),
            ("thermistor", "room") => (sim["name"].as_str().map(|n| format!("temperature_sensor {n}")), vec![("sensor_pin", "analog_in")]),
            ("probe", "touch") => (Some("bltouch".into()), vec![("sensor_pin", "signal"), ("control_pin", "control")]),
            ("accelerometer", "legacy") => (Some("adxl345".into()), vec![("cs_pin", "cs"), ("spi_software_sclk_pin", "clk"), ("spi_software_mosi_pin", "mosi"), ("spi_software_miso_pin", "miso")]),
            _ => (None, vec![]),
        };
        match section {
            Some(section) => {
                let keys: Vec<(String, String)> = keys.iter().filter_map(|(k, f)| Some((k.to_string(), pin(f)?))).collect();
                out.push(Want { part: id, section, keys, whole: false });
            }
            None => left.push(id),
        }
    }
    (out, left)
}

/// What an update did, in words, and what it left.
#[derive(Debug, Default, Clone, PartialEq)]
pub struct Update {
    /// file name -> its new text (only files that change)
    pub files: IndexMap<String, String>,
    pub changes: Vec<String>,
    /// parts whose sections this program does not know: left as they are
    pub left: Vec<String>,
}

/// A text with the lines this program commented out back, and (printer.cfg) its block taken out.
fn restored(text: &str) -> String {
    let (mut out, mut skip) = (Vec::new(), false);
    for line in text.split('\n') {
        if line.trim() == BEGIN || line.trim_start().starts_with("# >>> scribbler hardware") {
            skip = true;
            // (the blank line the block was put after)
            if out.last().is_some_and(|l: &&str| l.trim().is_empty()) {
                out.pop();
            }
        } else if skip && line.trim() == END {
            skip = false;
        } else if !skip {
            out.push(line.strip_prefix(OFF_TAG).unwrap_or(line));
        }
    }
    out.join("\n")
}

fn same_pin(names: &Names, a: &str, b: &str) -> bool {
    match (names.pin_ref(a), names.pin_ref(b)) {
        (Some((x, _)), Some((y, _))) => x == y,
        _ => a.trim() == b.trim(),
    }
}

/// The configuration's files (printer.cfg and the files beside it, as `Machine::read_config`
/// gives them) made to say what the machine file says.
pub fn update(hw: &Value, all: &IndexMap<String, String>) -> Update {
    let inc = included(all);
    let read: IndexMap<String, String> = all.iter().filter(|(n, _)| inc.contains(n)).map(|(n, t)| (n.clone(), t.clone())).collect();
    let files = &read;
    let names = Names::of(hw, files);
    let (wants, unknown) = wants(hw, &names);
    let mut left: Vec<String> = unknown.into_iter().map(|id| format!("{id} (no section of printer.cfg known for it)")).collect();
    let removed: Vec<String> = hw["firmware_config"]["removed_sections"].as_array().into_iter().flatten().filter_map(Value::as_str).map(str::to_string).collect();
    let mut texts: IndexMap<String, Vec<String>> = files.iter().map(|(n, t)| (n.clone(), restored(t).split('\n').map(str::to_string).collect())).collect();
    // the block as it is: its sections' lines, to say what changes in it
    let mut had: IndexMap<String, Vec<String>> = IndexMap::new();
    {
        let mut inside = false;
        let mut cur: Option<String> = None;
        for line in files.get("printer.cfg").map(String::as_str).unwrap_or("").split('\n') {
            if line.trim_start().starts_with("# >>> scribbler hardware") {
                inside = true;
            } else if line.trim() == END {
                inside = false;
            } else if inside && !line.trim().is_empty() {
                if let Some(s) = line.trim().strip_prefix('[').and_then(|l| l.strip_suffix(']')) {
                    cur = Some(s.to_string());
                    had.insert(s.to_string(), Vec::new());
                } else if let Some(c) = &cur {
                    had[c].push(line.trim().to_string());
                }
            }
        }
    }
    let mut changes = Vec::new();
    let mut block: Vec<String> = Vec::new();
    // printer.cfg first: what it says wins over the files it includes
    let mut order: Vec<String> = texts.keys().cloned().collect();
    order.sort_by_key(|n| n != "printer.cfg");
    let find = |texts: &IndexMap<String, Vec<String>>, section: &str| -> Option<(String, (usize, usize))> {
        order.iter().find_map(|n| sections(&texts[n].join("\n")).into_iter().find(|(s, _)| s == section).map(|(_, r)| (n.clone(), r)))
    };
    for w in &wants {
        match find(&texts, &w.section) {
            Some((file, (head, mut last))) => {
                for (key, value) in &w.keys {
                    let lines = &mut texts[&file];
                    let at = (head + 1..=last).find(|&i| {
                        let l = lines[i].trim_start();
                        !l.starts_with('#') && l.split([':', '=']).next().map(str::trim) == Some(key.as_str())
                    });
                    match at {
                        Some(i) => {
                            let line = lines[i].clone();
                            let sep = line.find([':', '=']).unwrap();
                            let old = line[sep + 1..].split('#').next().unwrap_or("").trim().to_string();
                            let is_pin = key.ends_with("_pin") || key == "pin";
                            if is_pin && !w.whole && names.pin_ref(&old).is_none() {
                                // not a chip's pin there (a driver's virtual end stop, a probe's): left
                                continue;
                            }
                            let new = if is_pin && !w.whole {
                                // the pin itself, with the modifiers the line has
                                if same_pin(&names, &old, value) {
                                    continue;
                                }
                                let mods = names.pin_ref(&old).map(|(_, m)| m).unwrap_or_default();
                                format!("{mods}{}", value.trim_start_matches(['^', '!', '~']))
                            } else {
                                if old == *value || (is_pin && names.pin_ref(&old) == names.pin_ref(value) && names.pin_ref(value).is_some()) {
                                    continue;
                                }
                                value.clone()
                            };
                            let comment = line[sep + 1..].find('#').map(|c| format!("  {}", line[sep + 1 + c..].trim_end())).unwrap_or_default();
                            lines[i] = format!("{}{} {new}{comment}", &line[..sep], &line[sep..=sep]);
                            changes.push(format!("[{}] {key}: {old} -> {new} ({file})", w.section));
                        }
                        None if w.whole => {
                            lines.insert(last + 1, format!("{key}: {value}"));
                            last += 1;
                            changes.push(format!("[{}] {key}: {value} added ({file})", w.section));
                        }
                        None => {}
                    }
                }
            }
            None if w.whole => {
                block.push(format!("[{}]", w.section));
                let lines: Vec<String> = w.keys.iter().map(|(k, v)| format!("{k}: {v}")).collect();
                block.extend(lines.iter().cloned());
                block.push(String::new());
                match had.get(&w.section) {
                    Some(old) if *old == lines => {}
                    Some(_) => changes.push(format!("[{}] changed (part {})", w.section, w.part)),
                    None => changes.push(format!("[{}] added (part {})", w.section, w.part)),
                }
            }
            None => left.push(format!("{} ([{}] is not in the configuration)", w.part, w.section)),
        }
    }
    for s in had.keys() {
        if !wants.iter().any(|w| w.whole && &w.section == s) {
            changes.push(format!("[{s}] taken out: its part was taken out"));
        }
    }
    // sections of parts taken out
    for section in &removed {
        if wants.iter().any(|w| &w.section == section) {
            continue;
        }
        if let Some((file, (head, last))) = find(&texts, section) {
            let lines = &mut texts[&file];
            for line in lines.iter_mut().take(last + 1).skip(head) {
                if !line.trim().is_empty() {
                    *line = format!("{OFF_TAG}{line}");
                }
            }
            let already = files[&file].split('\n').any(|l| l.strip_prefix(OFF_TAG).is_some_and(|l| l.trim_start().starts_with('[')
                && l.trim_start()[1..].split(']').next().map(|s| s.split_whitespace().collect::<Vec<_>>().join(" ")) == Some(section.clone())));
            if !already {
                changes.push(format!("[{section}] commented out: its part was taken out ({file})"));
            }
        }
    }
    // sections commented out before whose parts are back
    for (file, text) in files {
        for l in text.split('\n').filter_map(|l| l.strip_prefix(OFF_TAG)) {
            let l = l.trim_start();
            if let Some(s) = l.strip_prefix('[').and_then(|r| r.split(']').next()).map(|s| s.split_whitespace().collect::<Vec<_>>().join(" ")) {
                if !removed.contains(&s) || wants.iter().any(|w| w.section == s) {
                    changes.push(format!("[{s}] back: its part is back ({file})"));
                }
            }
        }
    }
    let mut out = IndexMap::new();
    for (name, lines) in texts {
        let mut t = lines.join("\n");
        if name == "printer.cfg" && !block.is_empty() {
            let body = format!("{BEGIN}\n{}\n{END}\n", block.join("\n").trim_end_matches('\n'));
            t = match t.find(SAVE_MARK) {
                None => format!("{}\n\n{body}", t.trim_end_matches('\n')),
                Some(at) => format!("{}\n\n{body}\n{}", t[..at].trim_end_matches('\n'), &t[at..]),
            };
        }
        if files.get(&name) != Some(&t) {
            out.insert(name, t);
        }
    }
    // the block or a commented section put back as it was: not a change to speak of
    if changes.is_empty() && !out.is_empty() {
        changes.push("sections this program had written or commented out, put back as the machine file has them now".into());
    }
    Update { files: out, changes, left }
}

/// The lines a file loses ("- ") and gains ("+ "), each with its line number, for showing
/// (not a patch). A longest common subsequence: configuration files are a few hundred lines.
pub fn difference(before: &str, after: &str) -> Vec<String> {
    let a: Vec<&str> = before.split('\n').collect();
    let b: Vec<&str> = after.split('\n').collect();
    let (n, m) = (a.len(), b.len());
    let mut l = vec![vec![0u32; m + 1]; n + 1];
    for i in (0..n).rev() {
        for j in (0..m).rev() {
            l[i][j] = if a[i] == b[j] { l[i + 1][j + 1] + 1 } else { l[i + 1][j].max(l[i][j + 1]) };
        }
    }
    let (mut i, mut j, mut out) = (0, 0, Vec::new());
    while i < n || j < m {
        if i < n && j < m && a[i] == b[j] {
            i += 1;
            j += 1;
        } else if j < m && (i == n || l[i][j + 1] > l[i + 1][j]) {
            out.push(format!("+ {:4} {}", j + 1, b[j]));
            j += 1;
        } else {
            out.push(format!("- {:4} {}", i + 1, a[i]));
            i += 1;
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::super::{compile, edit, import, Stage};
    use super::*;
    use serde_json::{json, Map, Value};

    const CFG: &str = "[include sensorless.cfg]\n\n[mcu]\nserial: /dev/ttyS7\n\n[mcu nozzle_mcu]\nserial: /dev/ttyS1\n\n[mcu leveling_mcu]\nserial: /dev/ttyS9\n\n\
        [stepper_x]\nstep_pin: PC2\ndir_pin: !PB9\nendstop_pin: tmc2209_stepper_x:virtual_endstop\n\n\
        [extruder]\nstep_pin: nozzle_mcu:PB1\nheater_pin: nozzle_mcu:PB7\nsensor_pin: nozzle_mcu: PA0 # the hot end\n\n\
        [heater_bed]\nheater_pin: PB10\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: PC4\n\n\
        [adxl345]\ncs_pin: nozzle_mcu:PA4\nspi_software_sclk_pin: nozzle_mcu:PA5\nspi_software_mosi_pin: nozzle_mcu:PA7\nspi_software_miso_pin: nozzle_mcu:PA6\n\n\
        #*# <---------------------- SAVE_CONFIG ---------------------->\n#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n#*#\n#*# [heater_bed]\n#*# control = pid\n";

    fn k1c() -> Value {
        let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("src/testdata/hw/desc-k1c.json");
        let d: Value = serde_json::from_str(&std::fs::read_to_string(path).unwrap()).unwrap();
        let cx = import::Context { model: crate::machine::model("k1c").unwrap(), settings: json!({}), attachments: json!({}) };
        import::from_description(&d, &cx).unwrap()
    }

    fn files() -> IndexMap<String, String> {
        let mut f = IndexMap::new();
        f.insert("printer.cfg".to_string(), CFG.to_string());
        f.insert("sensorless.cfg".to_string(), "[gcode_macro X]\ngcode:\n".to_string());
        // beside it, not included: not the printer's configuration
        f.insert("factory_printer.cfg".to_string(), "[output_pin PC8]\npin: PC8\n".to_string());
        f
    }

    fn values(v: Value) -> Map<String, Value> {
        v.as_object().unwrap().clone()
    }

    #[test]
    fn the_stock_configuration_says_what_the_machine_file_says() {
        let u = update(&k1c(), &files());
        assert!(u.files.is_empty(), "{:?}", u.changes);
        assert_eq!(included(&files()), vec!["printer.cfg", "sensorless.cfg"]);
    }

    #[test]
    fn added_parts_are_wired_and_written_and_taken_out_again_to_the_byte() {
        let mut hw = k1c();
        let before = compile::printer_json(&hw).unwrap();
        let f = files();
        let names = Names::of(&hw, &f);
        // PC8 is in factory_printer.cfg only: free
        let taken: Vec<String> = vec!["mcu:PC4".into()];
        edit::add(&mut hw, "heater_generic", &values(json!({"name": "dryer", "heater_pin": "nozzle_mcu:PB9", "sensor_pin": "nozzle_mcu:PC0"})), &names, &taken).unwrap();
        edit::add(&mut hw, "temperature_sensor", &values(json!({"name": "box", "sensor_pin": "PC1"})), &names, &taken).unwrap();
        edit::add(&mut hw, "fan_generic", &values(json!({"name": "aux", "pin": "!PA8", "tachometer_pin": "PC8"})), &names, &taken).unwrap();
        // what the simulator gets: as cfg.rs makes them of these sections
        let d = compile::printer_json_upto(&hw, Stage::Config).unwrap();
        assert_eq!(d["heaters"], json!([{"name": "dryer", "section": "heater_generic dryer", "pin": "1:PB9", "adc_mcu": 1, "adc_channel": 10,
            "sensor": {"points": [[25.0, 100000.0], [150.0, 1641.9], [250.0, 226.15]], "pullup": 4700.0},
            "role": "body", "watts": 40.0, "k_per_watt": 2.0, "joule_per_k": 150.0}]));
        assert_eq!(d["thermistors"], json!([{"mcu": 0, "channel": 11, "name": "box"}]));
        assert_eq!(d["fans"][2], json!({"drive0": "0:PA8", "drive1": null, "tach": "0:PC8", "drive_low": true, "ppr": 2}));
        // printer.cfg: a block ahead of SAVE_CONFIG
        let u = update(&hw, &f);
        assert_eq!(u.files.keys().collect::<Vec<_>>(), vec!["printer.cfg"]);
        let t = &u.files["printer.cfg"];
        let block = format!("{BEGIN}\n[heater_generic dryer]\nheater_pin: nozzle_mcu:PB9\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: nozzle_mcu:PC0\n\
            control: watermark\nmin_temp: 0\nmax_temp: 120\n\n[temperature_sensor box]\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: PC1\nmin_temp: 0\nmax_temp: 100\n\n\
            [fan_generic aux]\npin: !PA8\ntachometer_pin: ^PC8\ntachometer_ppr: 2\n{END}\n\n#*# <----");
        assert!(t.contains(&block), "{t}");
        assert_eq!(u.changes.len(), 3, "{:?}", u.changes);
        // again: nothing to do
        let mut f2 = f.clone();
        f2.insert("printer.cfg".into(), t.clone());
        assert!(update(&hw, &f2).files.is_empty());
        assert!(update(&hw, &f2).changes.is_empty());
        // taken out again: the configuration and the description as they were
        for p in ["dryer", "box", "aux"] {
            edit::remove(&mut hw, p).unwrap();
        }
        let u = update(&hw, &f2);
        assert_eq!(u.files["printer.cfg"], CFG);
        assert_eq!(u.changes.len(), 3, "{:?}", u.changes);
        assert_eq!(compile::printer_json(&hw).unwrap(), before);
    }

    #[test]
    fn pins_of_stock_parts_are_set_in_place_with_their_modifiers() {
        let mut hw = k1c();
        let f = files();
        let names = Names::of(&hw, &f);
        edit::set(&mut hw, "bed", "adc", "PA1", &names, &[]).unwrap();
        edit::set(&mut hw, "hotend", "adc", "nozzle_mcu:PA1", &names, &[]).unwrap();
        edit::set(&mut hw, "stepper_x", "dir", "PB8", &names, &[]).unwrap_err();     // stepper_y's
        edit::set(&mut hw, "stepper_x", "dir", "PB15", &names, &[]).unwrap();
        let u = update(&hw, &f);
        let t = &u.files["printer.cfg"];
        assert!(t.contains("[heater_bed]\nheater_pin: PB10\nsensor_type: EPCOS 100K B57560G104F\nsensor_pin: PA1\n"), "{t}");
        assert!(t.contains("sensor_pin: nozzle_mcu:PA1  # the hot end\n"), "{t}");
        // the "!" kept; the virtual end stop left alone
        assert!(t.contains("dir_pin: !PB15\nendstop_pin: tmc2209_stepper_x:virtual_endstop\n"), "{t}");
        assert_eq!(u.changes.len(), 3, "{:?}", u.changes);
    }

    #[test]
    fn a_stock_part_taken_out_has_its_section_commented_out_and_back() {
        let mut hw = k1c();
        let f = files();
        edit::remove(&mut hw, "accel").unwrap();
        assert_eq!(hw["firmware_config"]["removed_sections"], json!(["adxl345"]));
        let u = update(&hw, &f);
        let t = u.files["printer.cfg"].clone();
        assert!(t.contains(&format!("{OFF_TAG}[adxl345]\n{OFF_TAG}cs_pin: nozzle_mcu:PA4\n")), "{t}");
        assert_eq!(u.changes, vec!["[adxl345] commented out: its part was taken out (printer.cfg)"]);
        let mut f2 = f.clone();
        f2.insert("printer.cfg".into(), t);
        assert!(update(&hw, &f2).files.is_empty());
        // the note gone (the part put back by hand): the section is back
        hw["firmware_config"].as_object_mut().unwrap().remove("removed_sections");
        let back = update(&hw, &f2);
        assert_eq!(back.files["printer.cfg"], CFG);
    }

    #[test]
    fn edits_refuse_what_cannot_be() {
        let mut hw = k1c();
        let f = files();
        let names = Names::of(&hw, &f);
        let add = |hw: &mut Value, t: &str, v: Value, taken: &[String]| edit::add(hw, t, &values(v), &names, taken).map(|_| ()).map_err(|e| e.to_string());
        assert!(add(&mut hw, "temperature_sensor", json!({"name": "a", "sensor_pin": "PC7"}), &[]).unwrap_err().contains("not an analogue input"));
        assert!(add(&mut hw, "temperature_sensor", json!({"name": "a", "sensor_pin": "PC5"}), &[]).unwrap_err().contains("taken (by chamber)"));
        assert!(add(&mut hw, "temperature_sensor", json!({"name": "a", "sensor_pin": "PC1"}), &["mcu:PC1".into()]).unwrap_err().contains("printer.cfg"));
        assert!(add(&mut hw, "temperature_sensor", json!({"name": "a", "sensor_pin": "toolhead_mcu:PC1"}), &[]).unwrap_err().contains("no chip"));
        assert!(add(&mut hw, "heater_generic", json!({"name": "a", "heater_pin": "PA8", "sensor_pin": "PC1", "sensor_type": "nonsense"}), &[]).unwrap_err().contains("sensor_type"));
        assert!(add(&mut hw, "heater_generic", json!({"name": "a b", "heater_pin": "PA8", "sensor_pin": "PC1"}), &[]).unwrap_err().contains("name"));
        assert!(add(&mut hw, "lamp", json!({}), &[]).unwrap_err().contains("no template"));
        add(&mut hw, "temperature_sensor", json!({"name": "a", "sensor_pin": "PC1"}), &[]).unwrap();
        assert!(add(&mut hw, "temperature_sensor", json!({"name": "a", "sensor_pin": "PA1"}), &[]).unwrap_err().contains("already"));
        assert!(edit::remove(&mut hw, "stepper_x").unwrap_err().to_string().contains("replaced"));
        assert!(super::super::check::check(&hw).iter().all(|i| i.level != "error"));
    }

    #[test]
    fn differences_are_lines_lost_and_gained() {
        assert_eq!(difference("a\nb\nc", "a\nB\nc\nd"), vec!["-    2 b", "+    2 B", "+    4 d"]);
    }
}
