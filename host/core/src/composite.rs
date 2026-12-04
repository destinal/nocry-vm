//! EXPERIMENTAL, opt-in (the setting/tweak `usb_composite`, off by default): the board's camera
//! and its USB socket as ONE USB device on the controller's root port, in place of the board's
//! hub with the camera and the sticks behind it - the emulator's `scribbler-composite`
//! (qemu/hw/misc/scribbler_composite.c).
//!
//! Why: the X2000E's and X2600's DWC2 has one root port, so the board has a hub; the hub's status
//! endpoint is an interrupt endpoint, and Linux's dwc2 driver keeps the start-of-frame interrupt
//! unmasked while any periodic transfer is queued: 8000 interrupts a second while the camera
//! streams, each one a trip through the emulated controller. The composite device has bulk
//! endpoints only (the camera's VideoControl without its status endpoint, a card reader's
//! bulk-only transport), so nothing periodic is queued and the interrupt stays masked.
//!
//! Less faithful than the printer: the guest sees one device ("Integrated Camera" with a card
//! reader, the camera's 1d6b:0102, at 1-1) instead of a hub with a camera and sticks. A stick plugged in is a
//! card put into the reader - one at a time (the reader has one slot) - and the whole device is
//! then unplugged and plugged in again (`replug`), so the guest's kernel probes the disk as it does
//! a new stick's; the camera is gone for that moment. Only on boards that list it (boards.json "usb":
//! {"composite": [functions]}); refused at the start when something else would need that bus
//! (the ethernet adapter of network=ethernet, a hardware mod's or this computer's USB device).
//!
//! To take it out: this file, its `mod` line, the hooks marked "composite" in usb.rs,
//! webcam.rs, runner.rs and machine.rs, the tweak in tweaks.json, boards.json's "composite"
//! and Board::usb_composite; in QEMU scribbler_composite.c and its meson line.

use crate::board::Board;
use crate::machine::Machine;
use crate::qmp::{ask, Endpoint};
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use std::path::Path;

/// The printer's setting (and the tweak's id).
pub const KEY: &str = "usb_composite";
/// The card reader's drive (a -drive if=none: empty when no stick is in).
pub const DRIVE: &str = "usbslot";
/// The composite device's USB serial number: how the guest's disk is found (usb.rs' scripts).
pub const SERIAL: &str = "SCRIBBLERUSBC";
/// The device's id when it has no camera (with one: the camera's name, which the run process's
/// camera socket and the camera's status go by).
const ID: &str = "usbc";

/// The setting's value as on/off.
pub fn setting_on(v: &Value) -> bool {
    match v {
        Value::Bool(b) => *b,
        Value::String(s) => matches!(s.trim().to_ascii_lowercase().as_str(), "on" | "true" | "yes" | "1"),
        Value::Number(n) => n.as_f64() == Some(1.0),
        _ => false,
    }
}

/// Checks a value for the setting on this board.
pub fn check_setting(board: Option<&Board>, v: &Value) -> Result<Value> {
    if board.and_then(|b| b.usb_composite()).is_none() {
        bail!("usb_composite: only on boards whose USB has it (the Creator 5's): EXPERIMENTAL");
    }
    match v.as_str().map(|s| s.trim().to_ascii_lowercase()) {
        Some(s) if s == "on" || s == "off" => Ok(json!(s)),
        _ if v.is_boolean() => Ok(json!(if v == &json!(true) { "on" } else { "off" })),
        _ => bail!("usb_composite: on (EXPERIMENTAL: camera and USB socket as one bulk-only device on the root port, no hub) or off (the board's hub, as the printer has; the default)"),
    }
}

/// The composite's functions on this printer now, where the setting is on and its board has one.
pub fn functions(m: &Machine, board: &Board) -> Option<Vec<String>> {
    setting_on(&m.meta["settings"][KEY]).then(|| board.usb_composite()).flatten().filter(|_| board.usb_stick().is_some())
}

pub fn on(m: &Machine) -> bool {
    m.board().ok().is_some_and(|b| functions(m, &b).is_some())
}

fn has(funcs: &[String], f: &str) -> bool {
    funcs.iter().any(|x| x == f)
}

/// The device's id: the camera's name when it has the camera.
pub fn device_id(m: &Machine) -> String {
    crate::webcam::stored(m).first().and_then(|c| c["name"].as_str().map(str::to_string)).unwrap_or_else(|| ID.to_string())
}

/// What a start gives the board's emulator: the machine option that leaves the board's hub out
/// and the device (its camera's socket and its card reader's drive come from webcam.rs and usb.rs).
/// None where it is not on.
pub fn start(m: &Machine, board: &Board, say: &dyn Fn(&str)) -> Result<Option<(String, Vec<String>)>> {
    let Some(funcs) = functions(m, board) else { return Ok(None) };
    let bus = board.usb_stick().unwrap_or_default();
    let mut d = format!("scribbler-composite,bus={bus},port=1,serial={SERIAL}");
    let mut fs = Vec::new();
    let cams = crate::webcam::stored(m);
    if has(&funcs, "camera") {
        if let Some(cam) = cams.first() {
            let c = crate::webcam::device(m, cam, 0)?;
            fs.push("camera");
            for k in ["chardev", "res", "fps", "identity"] {
                if let Some(v) = c.get(k).filter(|v| !v.is_null()) {
                    d += &format!(",{k}={}", v.as_str().map(str::to_string).unwrap_or_else(|| v.to_string()).replace(',', ",,"));
                }
            }
            if c["transfer"] == "iso" {
                say(&format!("usb_composite: the camera {} streams by bulk in the composite device (transfer=iso would be periodic)", cam["name"].as_str().unwrap_or("")));
            }
        }
    }
    if has(&funcs, "storage") {
        fs.push("storage");
        d += &format!(",drive={DRIVE}");
    }
    if fs.is_empty() {
        return Ok(None);
    }
    d += &format!(",functions={},id={}", fs.join(",,"), device_id(m));
    say(&format!("usb_composite (EXPERIMENTAL): {} as one USB device on {bus}'s root port, without the board's hub", fs.join(" and ")));
    Ok(Some(("usb-hub=none".to_string(), vec!["-device".into(), d])))
}

/// Refuses a start where another device would be on the composite's bus: there is no hub for it.
pub fn check_bus(board: &Board, args: &[std::ffi::OsString]) -> Result<()> {
    let bus = board.usb_stick().unwrap_or_default();
    let mut prev = "";
    for a in args.iter().map(|a| a.to_string_lossy()) {
        if prev == "-device" && !a.starts_with("scribbler-composite,") && a.split(',').any(|o| o == format!("bus={bus}")) {
            let what = a.split(',').next().unwrap_or("");
            bail!("usb_composite is on: {what} would need {bus} too, which has no hub then (the composite device is its only one).{} \
                   Turn usb_composite off to have it.",
                  if what == "usb-net" { " The Creator 5's network=ethernet adapter is one: choose network=wifi." } else { "" });
        }
        prev = if a == "-device" { "-device" } else { "" };
    }
    Ok(())
}

fn pad(m: &Machine) -> Result<Endpoint> {
    m.endpoints().find("pad-qmp").filter(|_| m.running()).ok_or_else(|| anyhow!("the printer's emulator does not answer"))
}

/// The card reader's drive as QEMU says: None when there is no such drive (not started with it).
fn drive(pad: &Endpoint) -> Option<Value> {
    ask(pad, "query-block", json!({})).ok()?.as_array()?.iter().find(|b| b["device"] == DRIVE).cloned()
}

/// The image in the card reader now, if it is this one.
pub fn holds(pad: &Endpoint, image: &Path) -> bool {
    let Some(d) = drive(pad) else { return false };
    let i = &d["inserted"];
    let want = image.display().to_string();
    [&i["file"], &i["backing_file"], &i["image"]["filename"], &i["image"]["backing-filename"]].iter()
        .any(|f| f.as_str().is_some_and(|f| f == want || f.contains(&format!("\"{want}\""))))
}

/// Whether the running printer's emulator has the card reader (started with usb_composite on).
pub fn running_with(m: &Machine) -> bool {
    pad(m).ok().is_some_and(|p| drive(&p).is_some())
}

/// A stick's image into the card reader of the running printer: the guest sees a medium come.
pub fn insert(m: &Machine, image: &Path, read_only: bool) -> Result<()> {
    let pad = pad(m)?;
    let Some(d) = drive(&pad) else { bail!("usb_composite: this printer was started without the composite device: stop and start it") };
    if d["inserted"].is_object() {
        bail!("usb_composite: the composite device's one card slot is taken: unplug that stick first");
    }
    replug(m, &pad, || {
        ask(&pad, "blockdev-change-medium", json!({"device": DRIVE, "filename": image.display().to_string(), "format": "raw",
                                                    "read-only-mode": if read_only { "read-only" } else { "read-write" }}))
            .map(|_| ()).map_err(|e| anyhow!("the emulator did not take the stick: {e:#}"))
    })
}

/// The whole device out of the port and in again (QEMU's own "attached" of every USB device):
/// the guest's kernel does not look for a new medium by itself (no media polling on the printers'
/// kernels: events_poll_msecs -1, and mdev opens nothing), so a stick put into the card reader
/// would stay unseen until something opened the disk. Plugged in anew, the device is enumerated
/// again and its disk probed - the partitions appear as a stick's do. The camera is gone for the
/// re-enumeration: a streamer sees its device go and come back. The medium is changed (`change`)
/// while the device is out; plugged in again, the emulator resets the reader's disk (no stale
/// "medium not present" for the guest's probe).
fn replug(m: &Machine, pad: &Endpoint, change: impl FnOnce() -> Result<()>) -> Result<()> {
    let path = format!("/machine/peripheral/{}", device_id(m));
    ask(pad, "qom-set", json!({"path": path, "property": "attached", "value": false}))
        .map_err(|e| anyhow!("usb_composite: the device would not come out of its port: {e:#}"))?;
    let began = std::time::Instant::now();
    let changed = change();
    // (out long enough for the guest's hub driver to see the port empty: its debounce is 100 ms)
    std::thread::sleep(std::time::Duration::from_millis(REPLUG_MS).saturating_sub(began.elapsed()));
    ask(pad, "qom-set", json!({"path": path, "property": "attached", "value": true}))
        .map_err(|e| anyhow!("usb_composite: the device would not go back into its port: {e:#}"))?;
    changed
}

/// How long the device is out of its port at a re-plug.
const REPLUG_MS: u64 = 500;

/// The medium out of the card reader (forced: a card pulled out of a reader whatever the
/// guest's lock says; usb.rs asked its Linux to unmount first). Its image file is closed then.
pub fn eject(m: &Machine) -> Result<()> {
    let pad = pad(m)?;
    replug(m, &pad, || ask(&pad, "eject", json!({"device": DRIVE, "force": true})).map(|_| ()).map_err(|e| anyhow!("the emulator did not let the stick go: {e:#}")))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn values() {
        assert!(setting_on(&json!("on")) && setting_on(&json!(true)) && !setting_on(&json!("off")) && !setting_on(&Value::Null));
    }
}
