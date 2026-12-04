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
//! On the K1 family and the Nebula Pad only under SimpleAF (`check_firmware`: Creality's stock
//! camera service wants the camera behind the board's hub), and re-plugged at once (`replug`).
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
        bail!("usb_composite: only on boards whose USB has it (the Ingenic ones: the Creator 5's, the K1 family's, the Nebula Pad's): EXPERIMENTAL");
    }
    match v.as_str().map(|s| s.trim().to_ascii_lowercase()) {
        Some(s) if s == "on" || s == "off" => Ok(json!(s)),
        _ if v.is_boolean() => Ok(json!(if v == &json!(true) { "on" } else { "off" })),
        _ => bail!("usb_composite: on (EXPERIMENTAL: camera and USB socket as one bulk-only device on the root port, no hub) or off (the board's hub, as the printer has; the default)"),
    }
}

/// Refuses usb_composite=on where the printer's firmware needs the board's hub for its camera
/// (boards.json "usb": {"composite_firmware": "simpleaf"}: the K1 family, the Nebula Pad).
/// Creality's stock firmware starts its camera service (auto_uvc.sh: cam_app, the identity in
/// /tmp/.cam_version, the web camera) from a udev rule that matches only a camera behind the
/// board's hub (ID_PATH ...otg_new-usb-0:1.*, i.e. 1-1.N); the composite device is 1-1, so the
/// rule never fires (seen on a K1C: no /dev/v4l/by-id/main-video-*, no cam_app). SimpleAF runs
/// its own streamer, which takes the camera wherever it is. The firmware's flavour is read from
/// the printer's configuration as tweaks.rs reads it (SimpleAF's start_end.cfg or its heat soak pin).
pub fn check_firmware(m: &Machine, value: &Value) -> Result<()> {
    let Some(need) = m.board().ok().and_then(|b| b.usb_composite_firmware().map(str::to_string)) else { return Ok(()) };
    if !setting_on(value) || need != "simpleaf" {
        return Ok(());
    }
    let (files, own) = m.read_config();
    if own && (files.contains_key("start_end.cfg") || files.values().any(|t| t.contains("Bed_Warp_Stabilisation"))) {
        return Ok(());
    }
    bail!("usb_composite: not on Creality's stock firmware - its camera service only starts a camera behind the board's hub \
           (1-1.N); with usb_composite the stock camera would not start. It is for SimpleAF, whose own streamer takes the camera \
           wherever it is (EXPERIMENTAL)")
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
    // (the firmware may have changed since the setting was made: refused then, with the reason)
    check_firmware(m, &json!("on")).map_err(|e| anyhow!("{e:#} - scribbler set ID usb_composite=off"))?;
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
/// Refused, not the hub put back by itself: the printer starts as its settings say or not at all,
/// with the reason, never silently in the other mode. Such devices (a USB serial or CAN adapter,
/// an eddy probe's USB cable, the K1 CFS kit's CH340 cable, the CFS-C kit's adapter, a USB
/// network adapter, this computer's own devices) mostly have interrupt endpoints - the
/// start-of-frame interrupts would come back - and would need a hub to be plugged into.
pub fn check_bus(board: &Board, args: &[std::ffi::OsString]) -> Result<()> {
    let bus = board.usb_stick().unwrap_or_default();
    let off = "Turn usb_composite off to have it (scribbler set ID usb_composite=off).";
    let mut prev = String::new();
    for a in args.iter().map(|a| a.to_string_lossy()) {
        if prev == "-device" && !a.starts_with("scribbler-composite,") && a.split(',').any(|o| o == format!("bus={bus}")) {
            let what = a.split(',').next().unwrap_or("");
            let id = a.split(',').find_map(|o| o.strip_prefix("id=")).map(|i| format!(" ({i})")).unwrap_or_default();
            bail!("usb_composite is on: {what}{id} would need {bus} too, which has no hub then (the composite device is its only one).{} {off}",
                  if what == "usb-net" { " The Creator 5's network=ethernet adapter is one: choose network=wifi." } else { "" });
        }
        // the Ingenic boards' emulator plugs the filament boxes' USB adapter in by itself (x2000.c)
        if (prev == "-M" || prev == "-machine") && board.family().starts_with("ingenic-") {
            if let Some(o) = a.split(',').find(|o| o.starts_with("cfs-usb=") || o.starts_with("cfs=")) {
                bail!("usb_composite is on: {} would need {bus} too, which has no hub then. {off}",
                      if o.starts_with("cfs-usb=") { "the K1 CFS kit's CH340 cable" } else { "the filament boxes' USB adapter (CFS-C)" });
            }
        }
        prev = a.into_owned();
    }
    Ok(())
}

/// Refuses a device put into the running printer on the composite's bus (`attach`, `usbhost`): the
/// composite device holds the controller's one port, and there is no hub.
pub fn refuse_live(m: &Machine, bus: Option<&str>, what: &str) -> Result<()> {
    let ours = m.board().ok().and_then(|b| b.usb_stick().map(str::to_string));
    if bus.is_some() && bus == ours.as_deref() && running_with(m) {
        bail!("usb_composite is on: {what} would need {} too, which has no hub (the composite device holds its one port). \
               Stop the printer, turn usb_composite off (scribbler set ID usb_composite=off), start it again.", ours.unwrap_or_default());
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
///
/// Boards with "composite_gap_ms": 0 (the K1 family, the Nebula Pad) have the medium changed
/// first and the device out and back in at once, on one QMP connection: their 4.4 kernel puts
/// the root hub to sleep the moment its port is empty (autosuspend delay 0) and its dwc2 driver
/// does not wake it for a device plugged in then - seen: the device never came back. Out and in
/// at once, the hub driver sees one connect change with a device there: the old one goes, the
/// new one is enumerated (seen, the stick automounted).
fn replug(m: &Machine, pad: &Endpoint, change: impl FnOnce() -> Result<()>) -> Result<()> {
    let path = format!("/machine/peripheral/{}", device_id(m));
    let out = |q: &mut crate::qmp::Qmp| q.cmd("qom-set", json!({"path": path, "property": "attached", "value": false}))
        .map_err(|e| anyhow!("usb_composite: the device would not come out of its port: {e:#}"));
    let back = |q: &mut crate::qmp::Qmp| q.cmd("qom-set", json!({"path": path, "property": "attached", "value": true}))
        .map_err(|e| anyhow!("usb_composite: the device would not go back into its port: {e:#}"));
    let gap = m.board().ok().and_then(|b| b.usb_composite_gap_ms()).unwrap_or(REPLUG_MS);
    if gap == 0 {
        change()?;
        let mut q = crate::qmp::Qmp::connect(pad, std::time::Duration::from_secs(3))?;
        out(&mut q)?;
        back(&mut q)?;
        return Ok(());
    }
    out(&mut crate::qmp::Qmp::connect(pad, std::time::Duration::from_secs(3))?)?;
    let began = std::time::Instant::now();
    let changed = change();
    // (out long enough for the guest's hub driver to see the port empty: its debounce is 100 ms)
    std::thread::sleep(std::time::Duration::from_millis(gap).saturating_sub(began.elapsed()));
    back(&mut crate::qmp::Qmp::connect(pad, std::time::Duration::from_secs(3))?)?;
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

    #[test]
    fn the_ingenic_boards() {
        for b in ["creator5", "k1", "nebula"] {
            let board = Board::by_id(b).unwrap();
            assert_eq!(board.usb_composite().unwrap(), ["camera", "storage"], "{b}");
            assert!(check_setting(Some(&board), &json!("on")).is_ok());
        }
        assert!(check_setting(Board::by_id("t113").as_ref(), &json!("on")).is_err());
        // the X2000E boards: re-plugged at once, and only under SimpleAF; the Creator 5 as it was
        for b in ["k1", "nebula"] {
            let board = Board::by_id(b).unwrap();
            assert_eq!((board.usb_composite_gap_ms(), board.usb_composite_firmware()), (Some(0), Some("simpleaf")), "{b}");
        }
        let c5 = Board::by_id("creator5").unwrap();
        assert_eq!((c5.usb_composite_gap_ms(), c5.usb_composite_firmware()), (None, None));
        let args = |a: &[&str]| a.iter().map(std::ffi::OsString::from).collect::<Vec<_>>();
        let k1 = Board::by_id("k1").unwrap();
        let ok = args(&["-M", "k1,usb=on,usb-hub=none", "-device", "scribbler-composite,bus=usb-bus.0,port=1", "-device", "x2000-wifi,bus=other"]);
        assert!(check_bus(&k1, &ok).is_ok());
        let eddy = args(&["-M", "k1,usb=on,usb-hub=none", "-device", "scribbler-usb-chip-link,bus=usb-bus.0,id=eddy"]);
        assert!(check_bus(&k1, &eddy).unwrap_err().to_string().contains("(eddy) would need usb-bus.0"));
        let kit = args(&["-M", "k1,usb=on,usb-hub=none,cfs-usb=ch341,cfs=/x/cfs.txt"]);
        assert!(check_bus(&k1, &kit).unwrap_err().to_string().contains("CH340"));
        let cfsc = args(&["-M", "k1,usb=on,usb-hub=none,cfs=/x/cfs.txt"]);
        assert!(check_bus(&k1, &cfsc).unwrap_err().to_string().contains("CFS-C"));
    }
}
