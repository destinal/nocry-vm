//! Changing a machine file (`scribbler hw ID add|remove|set`, the window's Hardware page): parts
//! added from a template, taken out, their pins and figures changed. Pins are given as
//! printer.cfg writes them ("nozzle_mcu:PC0", "!PB2"). What the simulator makes of a part is
//! its "sim", in the form cfg.rs gives the same part when printer.cfg names it - so that the
//! printer.cfg this program writes for it (klipper.rs) is read back to the same machine.
//!
//! The templates are the parts the simulator wires today without a change of its tables:
//! a thermistor that feels the room ([temperature_sensor]), a further heater with its thermistor
//! ([heater_generic]), a fan with or without a speed signal ([fan_generic]). Probes are fitted with
//! `scribbler attach` (they live in the printer's attachments); `hw add` hands them on.

use super::klipper::Names;
use super::{library, slot_of_part};
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Map, Value};

/// A value a template asks for.
pub struct Param {
    pub key: &'static str,
    pub label: &'static str,
    /// "name", "pin", "analog" (a pin with an analogue input), "text", "number", or a list of
    /// choices "a|b"
    pub what: &'static str,
    pub default: &'static str,
}

pub struct Template {
    pub id: &'static str,
    pub name: &'static str,
    pub about: &'static str,
    pub kind: &'static str,
    pub use_: &'static str,
    pub part: &'static str,
    pub params: &'static [Param],
}

const fn param(key: &'static str, label: &'static str, what: &'static str, default: &'static str) -> Param {
    Param { key, label, what, default }
}

pub const TEMPLATES: &[Template] = &[
    Template {
        id: "temperature_sensor",
        name: "Thermistor",
        about: "A 100k thermistor on a free analogue input ([temperature_sensor NAME]): it feels the room, a little warmed by the bed.",
        kind: "thermistor",
        use_: "room",
        part: "thermistor/ntc-100k",
        params: &[param("name", "Name", "name", "enclosure"), param("sensor_pin", "Analogue pin", "analog", ""),
                  param("sensor_type", "Thermistor type", "thermistor", "EPCOS 100K B57560G104F"),
                  param("min_temp", "Lowest", "number", "0"), param("max_temp", "Highest", "number", "100")],
    },
    Template {
        id: "heater_generic",
        name: "Further heater",
        about: "A heater and its thermistor ([heater_generic NAME]): a filament dryer or anything else (\"body\": 40 W on a lump of its own), or an enclosure heater (\"chamber\": 200 W into the chamber's air). Figures are guesses.",
        kind: "heater",
        use_: "generic",
        part: "heater/generic",
        params: &[param("name", "Name", "name", "dryer"), param("heater_pin", "Heater pin", "pin", ""), param("sensor_pin", "Thermistor's analogue pin", "analog", ""),
                  param("sensor_type", "Thermistor type", "thermistor", "EPCOS 100K B57560G104F"), param("role", "Heats", "body|chamber", "body"),
                  param("control", "Control", "watermark|pid", "watermark"), param("min_temp", "Lowest", "number", "0"), param("max_temp", "Highest", "number", "120")],
    },
    Template {
        id: "fan_generic",
        name: "Fan",
        about: "A fan switched by a pin ([fan_generic NAME], SET_FAN_SPEED FAN=NAME), with a speed signal if a pin is given for it (4800 rpm while it runs).",
        kind: "fan",
        use_: "",
        part: "fan/fan-tach",
        params: &[param("name", "Name", "name", "aux"), param("pin", "Pin", "pin", ""), param("tachometer_pin", "Speed signal pin (none: no signal)", "pin?", ""),
                  param("tachometer_ppr", "Pulses a turn", "number", "2")],
    },
];

pub fn template(id: &str) -> Option<&'static Template> {
    TEMPLATES.iter().find(|t| t.id == id)
}

/// The templates as the window and `hw ID add` list them.
pub fn templates_json() -> Value {
    json!(TEMPLATES.iter().map(|t| json!({"id": t.id, "name": t.name, "about": t.about, "kind": t.kind,
        "params": t.params.iter().map(|p| json!({"key": p.key, "label": p.label, "what": p.what, "default": p.default})).collect::<Vec<_>>()})).collect::<Vec<_>>())
}

/// Klipper's thermistor types this program knows the curve of (cfg.rs).
pub fn thermistor_types() -> Vec<&'static str> {
    crate::cfg::KLIPPER_THERMISTORS.iter().map(|(n, _)| *n).collect()
}

/// A Klipper thermistor type's curve as three (degrees, ohms) points, as cfg.rs reads it.
fn thermistor_points(kind: &str) -> Option<Value> {
    let (_, v) = crate::cfg::KLIPPER_THERMISTORS.iter().find(|(n, _)| n.eq_ignore_ascii_case(kind.trim()))?;
    if v[3] == 0.0 {
        let (t0, r0, beta) = (v[0], v[1], v[2]);
        let at = |t: f64| json!([t, (r0 * (beta * (1.0 / (t + 273.15) - 1.0 / (t0 + 273.15))).exp() * 1000.0).round() / 1000.0]);
        Some(json!([at(t0), at(t0 + 75.0), at(t0 + 175.0)]))
    } else {
        Some(json!([[v[0], v[1]], [v[2], v[3]], [v[4], v[5]]]))
    }
}

/// The chips' pins the machine file's parts are on: "chip:PIN" -> part ids.
pub fn pins_in_use(hw: &Value) -> Vec<(String, String)> {
    let mut out = Vec::new();
    fn walk(v: &Value, id: &str, out: &mut Vec<(String, String)>) {
        match v {
            Value::String(s) if super::split_ref(s).is_some_and(|(_, p)| super::is_port_pin(p)) => out.push((s.clone(), id.to_string())),
            Value::Array(a) => a.iter().for_each(|x| walk(x, id, out)),
            Value::Object(o) => o.values().for_each(|x| walk(x, id, out)),
            _ => {}
        }
    }
    for p in hw["parts"].as_array().into_iter().flatten() {
        walk(&p["sim"], p["id"].as_str().unwrap_or(""), &mut out);
    }
    for a in hw["attachments"].as_array().into_iter().flatten() {
        walk(&a["pins"], a["record"]["name"].as_str().unwrap_or("attached"), &mut out);
    }
    out
}

fn chip_family(hw: &Value, chip: &str) -> Option<String> {
    hw["boards"].as_array()?.iter().flat_map(|b| b["chips"].as_array().cloned().unwrap_or_default())
        .find(|c| c["id"] == chip && c["run"] != "absent").and_then(|c| c["family"].as_str().map(str::to_string))
}

/// A pin as printer.cfg writes it -> the machine file's reference and whether it is inverted;
/// checked: the chip is fitted and has the pin (an analogue input where one is asked for), and no
/// part of the machine file is on it (`also_in_config`: pins printer.cfg uses, as "chip:PIN").
fn pin(hw: &Value, names: &Names, key: &str, text: &str, analog: bool, taken: &[String]) -> Result<(String, bool)> {
    let (r, mods) = names.pin_ref(text).ok_or_else(|| anyhow!("{key}: \"{text}\" is not a pin as printer.cfg writes one (PA1, nozzle_mcu:PC0)"))?;
    let (chip, p) = super::split_ref(&r).unwrap();
    let fam = chip_family(hw, chip).ok_or_else(|| anyhow!("{key}: the printer has no chip \"{}\"", text.split(':').next().unwrap_or("")))?;
    if !library::chip_has_pin(&fam, p) {
        bail!("{key}: a {fam} has no pin {p}");
    }
    if analog && library::adc_channel(&fam, p).is_none() {
        bail!("{key}: {p} is not an analogue input of a {fam}");
    }
    if let Some((_, by)) = pins_in_use(hw).into_iter().find(|(x, _)| *x == r) {
        bail!("{key}: {text} is taken (by {by})");
    }
    if taken.iter().any(|t| *t == r) {
        bail!("{key}: {text} is used by the printer's configuration (printer.cfg)");
    }
    Ok((r, mods.contains('!')))
}

fn number(key: &str, v: &str) -> Result<Value> {
    let f: f64 = v.trim().parse().map_err(|_| anyhow!("{key}: \"{v}\" is not a number"))?;
    Ok(if f.fract() == 0.0 && f.abs() < 1e15 { json!(f as i64) } else { json!(f) })
}

/// The id a part of a template gets: its section in printer.cfg ("heater_generic dryer").
pub fn id_of(template: &str, name: &str) -> String {
    format!("{template} {name}")
}

/// Adds a part made from a template, with `values` (its params: pins as printer.cfg writes
/// them). `taken`: the pins printer.cfg already uses, as references. Returns the part's id.
pub fn add(hw: &mut Value, template_id: &str, values: &Map<String, Value>, names: &Names, taken: &[String]) -> Result<String> {
    let t = template(template_id).ok_or_else(|| anyhow!("no template \"{template_id}\" ({})", TEMPLATES.iter().map(|t| t.id).collect::<Vec<_>>().join(", ")))?;
    let get = |k: &str| -> String {
        let p = t.params.iter().find(|p| p.key == k);
        values.get(k).map(|v| v.as_str().map(str::to_string).unwrap_or_else(|| v.to_string())).unwrap_or_else(|| p.map(|p| p.default.to_string()).unwrap_or_default())
    };
    for k in values.keys() {
        if !t.params.iter().any(|p| p.key == k) {
            bail!("{template_id} has no \"{k}\" ({})", t.params.iter().map(|p| p.key).collect::<Vec<_>>().join(", "));
        }
    }
    let name = get("name");
    if name.is_empty() || !name.chars().all(|c| c.is_ascii_alphanumeric() || c == '_') {
        bail!("name: \"{name}\" - letters, digits and _ only");
    }
    let id = id_of(t.id, &name);
    if hw["parts"].as_array().into_iter().flatten().any(|p| p["id"] == id.as_str() || p["klipper"]["section"] == id.as_str()
        || (p["kind"] == t.kind && p["sim"]["section"] == id.as_str())) {
        bail!("the machine has a part \"{id}\" already");
    }
    for p in t.params.iter().filter(|p| p.what == "pin" || p.what == "analog") {
        if get(p.key).is_empty() {
            bail!("{}: a pin is needed ({})", p.key, p.label);
        }
    }
    // each choice one of its own
    for p in t.params.iter().filter(|p| p.what.contains('|')) {
        let v = get(p.key);
        if !p.what.split('|').any(|c| c == v) {
            bail!("{}: \"{v}\" - one of {}", p.key, p.what.replace('|', ", "));
        }
    }
    let mut klipper = Map::new();
    klipper.insert("section".into(), json!(id));
    let sim = match t.id {
        "temperature_sensor" => {
            let (adc, _) = pin(hw, names, "sensor_pin", &get("sensor_pin"), true, taken)?;
            let kind = get("sensor_type");
            thermistor_points(&kind).ok_or_else(|| anyhow!("sensor_type: \"{kind}\" - one of {}", thermistor_types().join(", ")))?;
            klipper.insert("sensor_type".into(), json!(kind));
            klipper.insert("min_temp".into(), number("min_temp", &get("min_temp"))?);
            klipper.insert("max_temp".into(), number("max_temp", &get("max_temp"))?);
            json!({"analog_in": adc, "name": name})
        }
        "heater_generic" => {
            let (heat, low) = pin(hw, names, "heater_pin", &get("heater_pin"), false, taken)?;
            let (adc, _) = pin(hw, names, "sensor_pin", &get("sensor_pin"), true, taken)?;
            if heat == adc {
                bail!("heater_pin and sensor_pin are one pin");
            }
            let kind = get("sensor_type");
            let points = thermistor_points(&kind).ok_or_else(|| anyhow!("sensor_type: \"{kind}\" - one of {}", thermistor_types().join(", ")))?;
            klipper.insert("sensor_type".into(), json!(kind));
            klipper.insert("control".into(), json!(get("control")));
            if get("control") == "pid" {
                // Klipper's defaults for a heater nobody calibrated (PID_CALIBRATE gives better ones)
                klipper.insert("pid_Kp".into(), json!(22.2));
                klipper.insert("pid_Ki".into(), json!(1.08));
                klipper.insert("pid_Kd".into(), json!(114));
            }
            klipper.insert("min_temp".into(), number("min_temp", &get("min_temp"))?);
            klipper.insert("max_temp".into(), number("max_temp", &get("max_temp"))?);
            // as cfg.rs generic_heaters makes it
            let chamber = get("role") == "chamber";
            let (role, watts, k_per_watt, joule_per_k) = if chamber { ("chamber", 200.0, 0.5, 100.0) } else { ("body", 40.0, 2.0, 150.0) };
            let mut s = json!({"name": name, "section": id, "pin": heat, "adc": adc, "sensor": {"points": points, "pullup": 4700.0},
                               "role": role, "watts": watts, "k_per_watt": k_per_watt, "joule_per_k": joule_per_k});
            if low {
                s["heat_low"] = json!(true);
            }
            s
        }
        "fan_generic" => {
            let (drive, low) = pin(hw, names, "pin", &get("pin"), false, taken)?;
            let tach_text = get("tachometer_pin");
            let tach = if tach_text.is_empty() || tach_text == "none" {
                Value::Null
            } else {
                let (r, _) = pin(hw, names, "tachometer_pin", &tach_text, false, taken)?;
                if r == drive {
                    bail!("pin and tachometer_pin are one pin");
                }
                json!(r)
            };
            let ppr = number("tachometer_ppr", &get("tachometer_ppr"))?;
            if !tach.is_null() {
                klipper.insert("tachometer_ppr".into(), ppr.clone());
            }
            let fans = hw["parts"].as_array().into_iter().flatten().filter(|p| p["kind"] == "fan" && p["empty"] != true).count();
            if fans >= 10 {
                bail!("the simulator has room for 10 fans, and this printer has them");
            }
            json!({"drive0": drive, "drive1": null, "tach": tach, "drive_low": low, "ppr": ppr})
        }
        _ => unreachable!(),
    };
    let mut part = json!({"id": id, "kind": t.kind});
    if !t.use_.is_empty() {
        part["use"] = json!(t.use_);
    }
    part["part"] = json!(if t.id == "fan_generic" && sim["tach"].is_null() { "fan/fan" } else { t.part });
    part["klipper"] = Value::Object(klipper);
    part["sim"] = sim;
    debug_assert!(slot_of_part(t.kind, t.use_).is_some());
    let parts = hw["parts"].as_array_mut().ok_or_else(|| anyhow!("the machine file has no parts"))?;
    parts.push(part);
    // a part come back: its section is no longer one taken out
    unremove(hw, &id);
    Ok(id)
}

fn unremove(hw: &mut Value, section: &str) {
    if let Some(r) = hw["firmware_config"]["removed_sections"].as_array_mut() {
        r.retain(|s| s != section);
        if r.is_empty() {
            hw["firmware_config"].as_object_mut().map(|o| o.remove("removed_sections"));
        }
    }
}

/// A part by its id, or by the name a template part has ("dryer" for "heater_generic dryer"),
/// where that is one part's.
pub fn find(hw: &Value, name: &str) -> Result<String> {
    let parts: Vec<&Value> = hw["parts"].as_array().into_iter().flatten().filter(|p| p["empty"] != true).collect();
    if parts.iter().any(|p| p["id"] == name) {
        return Ok(name.to_string());
    }
    let by: Vec<&str> = parts.iter().filter_map(|p| p["id"].as_str()).filter(|id| id.split_once(' ').is_some_and(|(_, n)| n == name)).collect();
    match by.as_slice() {
        [one] => Ok(one.to_string()),
        [] => bail!("no part \"{name}\" (scribbler hw ID lists them)"),
        more => bail!("\"{name}\" is {}: say which", more.join(", ")),
    }
}

/// Takes a part out. A part of the stock configuration whose section printer.cfg has is noted
/// (firmware_config.removed_sections), so that the section is commented out when printer.cfg is
/// updated. Returns the part.
pub fn remove(hw: &mut Value, name: &str) -> Result<Value> {
    let id = find(hw, name)?;
    let parts = hw["parts"].as_array_mut().unwrap();
    let at = parts.iter().position(|p| p["id"] == id.as_str()).unwrap();
    let p = parts[at].clone();
    let kind = p["kind"].as_str().unwrap_or("");
    if matches!(kind, "stepper" | "stepper-driver") || (kind == "heater" && matches!(p["use"].as_str(), Some("hotend" | "bed"))) {
        bail!("\"{id}\" is one of the machine's own motors or heaters: those are replaced, not taken out (not yet)");
    }
    // the slot keeps its empty marker where the description had an empty list
    let slot = slot_of_part(kind, p["use"].as_str().unwrap_or(""));
    parts.remove(at);
    if let Some(s) = slot {
        let others = parts.iter().any(|q| slot_of_part(q["kind"].as_str().unwrap_or(""), q["use"].as_str().unwrap_or("")).is_some_and(|t| t.key == s.key));
        if !others && p["klipper"].is_null() && s.shape == super::Shape::Many {
            // the stock part was the slot's last: an empty list, as cfg.rs would make it
            parts.push(json!({"id": format!("no_{}", s.key), "kind": kind, "use": p["use"], "empty": true}));
            if p["use"].is_null() {
                parts.last_mut().unwrap().as_object_mut().unwrap().remove("use");
            }
        }
    }
    if p["klipper"].is_null() {
        let section = match (kind, p["use"].as_str().unwrap_or("")) {
            ("heater", "generic") => p["sim"]["section"].as_str().map(str::to_string),
            ("thermistor", "room") => p["sim"]["name"].as_str().map(|n| format!("temperature_sensor {n}")),
            ("probe", "touch") => Some("bltouch".to_string()),
            ("accelerometer", "legacy") => Some("adxl345".to_string()),
            _ => None,
        };
        if let Some(s) = section {
            if !hw["firmware_config"].is_object() {
                hw["firmware_config"] = json!({});
            }
            let list = hw["firmware_config"].as_object_mut().unwrap().entry("removed_sections").or_insert(json!([]));
            if let Some(l) = list.as_array_mut() {
                if !l.iter().any(|x| x == s.as_str()) {
                    l.push(json!(s));
                }
            }
        }
    }
    Ok(p)
}

/// Sets a part's value: a pin of its "sim" (as printer.cfg writes it), one of its printer.cfg
/// figures ("klipper"), or another field of its "sim" (a JSON value or text).
pub fn set(hw: &mut Value, name: &str, key: &str, value: &str, names: &Names, taken: &[String]) -> Result<String> {
    let id = find(hw, name)?;
    let at = hw["parts"].as_array().unwrap().iter().position(|p| p["id"] == id.as_str()).unwrap();
    let old_sim = hw["parts"][at]["sim"].clone();
    if old_sim.get(key).is_some_and(|v| v.as_str().is_some_and(|s| super::split_ref(s).is_some()) || (v.is_null() && matches!(key, "tach" | "stop" | "diag"))) {
        // a pin: checked as for a new part, its own old pin not counted
        let mut without = hw.clone();
        without["parts"][at]["sim"][key] = Value::Null;
        let analog = matches!(key, "adc" | "analog_in");
        let (r, low) = pin(&without, names, key, value, analog, taken)?;
        hw["parts"][at]["sim"][key] = json!(r);
        if low {
            match key {
                "pin" if hw["parts"][at]["kind"] == "heater" && hw["parts"][at]["use"] == "generic" => hw["parts"][at]["sim"]["heat_low"] = json!(true),
                "drive0" => hw["parts"][at]["sim"]["drive_low"] = json!(true),
                _ => {}
            }
        }
        return Ok(id);
    }
    if hw["parts"][at]["klipper"].get(key).is_some() {
        hw["parts"][at]["klipper"][key] = number(key, value).unwrap_or_else(|_| json!(value));
        if key == "sensor_type" {
            let points = thermistor_points(value).ok_or_else(|| anyhow!("sensor_type: \"{value}\" - one of {}", thermistor_types().join(", ")))?;
            if hw["parts"][at]["sim"].get("sensor").is_some() {
                hw["parts"][at]["sim"]["sensor"]["points"] = points;
            }
        }
        return Ok(id);
    }
    if old_sim.get(key).is_some() {
        hw["parts"][at]["sim"][key] = serde_json::from_str(value).unwrap_or_else(|_| json!(value));
        return Ok(id);
    }
    bail!("part \"{id}\" has no \"{key}\" (its keys: {})",
          old_sim.as_object().into_iter().flatten().map(|(k, _)| k.as_str()).chain(hw["parts"][at]["klipper"].as_object().into_iter().flatten().map(|(k, _)| k.as_str()).filter(|k| *k != "section")).collect::<Vec<_>>().join(", "))
}
