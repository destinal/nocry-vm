//! For scripts and test jobs: waiting for a printer to reach a state (instead of sleeping and
//! guessing), running a test print and collecting what it left, a printer's logs in one folder,
//! and Klipper's messages as they come. The command line's `wait`, `run-test`, `logs` and
//! `messages --follow`; the launcher may use the same.
//!
//! What Klipper is doing is asked of the printer's Moonraker (`moonraker`), a cheap question on
//! this computer, about once a second; on a printer without one (the stock K1 family), of
//! Klipper's own socket through our adb (a printer made with adb=), every few seconds; else of
//! Creality's LAN service (`lan`), which tells less.

use crate::machine::Machine;
use crate::moonraker::Moonraker;
use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Value};
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

/// What can be waited for.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Want {
    /// the printer's emulators run
    Running,
    /// Klipper is ready
    Ready,
    /// Klipper is ready, not printing and not busy with commands
    Idle,
    /// a print runs
    Printing,
    /// a print has ended: complete, cancelled or failed
    PrintDone,
    /// the printer is switched off
    Off,
}

pub const WANTS: &str = "running|ready|idle|printing|print-done|off";

impl std::str::FromStr for Want {
    type Err = anyhow::Error;
    fn from_str(s: &str) -> Result<Want> {
        Ok(match s {
            "running" | "on" => Want::Running,
            "ready" => Want::Ready,
            "idle" => Want::Idle,
            "printing" => Want::Printing,
            "print-done" | "print_done" | "done" => Want::PrintDone,
            "off" => Want::Off,
            _ => bail!("a state to wait for: {WANTS}"),
        })
    }
}

/// The states of print_stats that a print ends in.
const ENDED: [&str; 3] = ["complete", "cancelled", "error"];

/// What a look at the printer saw.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Seen {
    pub running: bool,
    /// Klipper was asked (not by a wait for running or off, which needs only the emulators)
    pub asked: bool,
    /// Klipper's state: "ready", "startup", "shutdown", "error", "disconnected"; None: nothing
    /// answered on the printer's network (not up yet, or no network)
    pub klippy: Option<String>,
    /// Klipper's word on its state (why it shut down)
    pub klippy_message: String,
    /// print_stats' state: "standby", "printing", "paused", "complete", "cancelled", "error"
    pub print: Option<String>,
    pub file: String,
    /// print_stats' message (why a print failed)
    pub print_message: String,
    pub print_duration: f64,
    pub total_duration: f64,
    /// Klipper is running commands (idle_timeout "Printing")
    pub busy: bool,
    /// who answered: "moonraker", "creality"
    pub via: String,
}

impl Seen {
    pub fn to_json(&self) -> Value {
        json!({"running": self.running, "asked": self.asked, "klippy": self.klippy, "klippy_message": self.klippy_message, "print": self.print,
               "file": self.file, "print_message": self.print_message, "print_duration": self.print_duration,
               "total_duration": self.total_duration, "busy": self.busy, "via": self.via})
    }

    /// A short line: "running, Klipper ready, print complete (cube.gcode)".
    pub fn line(&self) -> String {
        if !self.running {
            return "off".into();
        }
        let mut s = String::from("running");
        if !self.asked {
            return s;
        }
        match &self.klippy {
            Some(k) => s += &format!(", Klipper {k}"),
            None => s += ", Klipper not answering yet",
        }
        if let Some(p) = &self.print {
            s += &format!(", print {p}");
            if !self.file.is_empty() {
                s += &format!(" ({})", self.file);
            }
        }
        if self.busy {
            s += ", busy";
        }
        if !self.via.is_empty() {
            s += &format!(" (via {})", self.via);
        }
        s
    }

    fn print_in(&self, states: &[&str]) -> bool {
        self.print.as_deref().is_some_and(|p| states.contains(&p))
    }

    /// Klipper in a state it does not leave by itself, with its reason.
    fn klippy_failed(&self) -> Option<String> {
        match self.klippy.as_deref() {
            Some(k @ ("shutdown" | "error")) => Some(format!("Klipper {k}: {}", if self.klippy_message.trim().is_empty() { "(no reason given)" } else { self.klippy_message.trim() })),
            _ => None,
        }
    }
}

// ---- asking the printer (the services job's detection may choose the way later; one place here)

/// The printer's Moonraker, where it has one (`Machine::services`).
pub fn moonraker(m: &Machine) -> Option<Moonraker> {
    m.services(false).and_then(|v| v["moonraker_port"].as_u64()).map(|p| Moonraker::at(p as u16))
}

/// Which way Klipper is asked: "moonraker", "adb" (the Klipper link), "creality", or None (nothing
/// answers yet). By the printer's services: Moonraker where it has it; on one with Creality's
/// service only (the stock K1 family) or without a network, the link where it has our adb.
fn way(m: &Machine) -> Option<&'static str> {
    let has_adb = crate::adb::has(m);
    match m.services(false) {
        None => has_adb.then_some("adb"),
        Some(v) if v["job"] == "moonraker" => Some("moonraker"),
        Some(v) if v["job"] == "creality" => Some(if has_adb { "adb" } else { "creality" }),
        // nothing answers on its network (yet: a Hi before it joins Wi-Fi): our adb, where it goes another way
        Some(_) => has_adb.then_some("adb"),
    }
}

fn from_moonraker(mk: &Moonraker, s: &mut Seen) -> bool {
    match mk.objects(&["webhooks", "print_stats", "idle_timeout"]) {
        Ok(o) if o["webhooks"].is_object() => {
            s.via = "moonraker".into();
            s.klippy = o["webhooks"]["state"].as_str().map(str::to_string);
            s.klippy_message = o["webhooks"]["state_message"].as_str().unwrap_or("").to_string();
            let ps = &o["print_stats"];
            s.print = ps["state"].as_str().map(str::to_string);
            s.file = ps["filename"].as_str().unwrap_or("").to_string();
            s.print_message = ps["message"].as_str().unwrap_or("").to_string();
            s.print_duration = ps["print_duration"].as_f64().unwrap_or(0.0);
            s.total_duration = ps["total_duration"].as_f64().unwrap_or(0.0);
            s.busy = o["idle_timeout"]["state"] == "Printing";
            true
        }
        _ => match mk.info(Duration::from_millis(1500)) {
            // Moonraker is there, Klipper is not (yet) connected to it
            Ok(i) => {
                s.via = "moonraker".into();
                s.klippy = Some(i["klippy_state"].as_str().unwrap_or("disconnected").to_string());
                true
            }
            Err(_) => false,
        },
    }
}

// ---- the Klipper link: Klipper's own API socket, reached through our adb, where Moonraker does not answer

/// Where printers keep Klipper's API socket, tried after the one klippy's command line names:
/// OpenCreator's (the Creator 5), Creality's (the K1 family), a printer_data's.
const KLIPPY_SOCKETS: [&str; 3] = ["/tmp/uds", "/tmp/klippy_uds", "/usr/data/printer_data/comms/klippy.sock"];

/// The API sockets named on klippy's command lines in `out` (one process a line, its arguments
/// separated by NULs, as /proc/PID/cmdline): "-a PATH", "--api-server PATH", "--api-server=PATH".
fn sockets_in_cmdlines(out: &[u8]) -> Vec<String> {
    let mut found = Vec::new();
    for line in out.split(|b| *b == b'\n') {
        let args: Vec<String> = line.split(|b| *b == 0).map(|a| String::from_utf8_lossy(a).trim().to_string()).collect();
        if !args.iter().any(|a| a.ends_with("klippy.py") || a.ends_with("/klippy") || a == "klippy") {
            continue;
        }
        for (i, a) in args.iter().enumerate() {
            let p = if a == "-a" || a == "--api-server" { args.get(i + 1).cloned() } else { a.strip_prefix("--api-server=").map(str::to_string) };
            if let Some(p) = p.filter(|p| p.starts_with('/') && !found.contains(p)) {
                found.push(p);
            }
        }
    }
    found
}

/// Klipper's API sockets to try on the printer, in order: the running klippy's own, then the
/// usual places.
fn klippy_sockets(c: &crate::adb::Connection) -> Vec<String> {
    let out = c.run("for f in $(grep -l klippy /proc/[0-9]*/cmdline 2>/dev/null); do cat $f 2>/dev/null; echo; done").unwrap_or_default();
    let mut v = sockets_in_cmdlines(&out);
    for s in KLIPPY_SOCKETS {
        if !v.iter().any(|x| x == s) {
            v.push(s.to_string());
        }
    }
    v
}

/// Klipper's socket, opened through the adb daemon's localfilesystem: service (as `adb forward
/// tcp:N localfilesystem:PATH` does): the first of `klippy_sockets` that opens.
fn open_klippy_socket(c: &crate::adb::Connection) -> Option<crate::adb::AdbStream> {
    klippy_sockets(c).into_iter().find_map(|p| c.open(&format!("localfilesystem:{p}")).ok())
}

/// Klipper's API requests (JSON, each ended by 0x03): the objects a look needs, subscribed
/// (answered as {"st": 1, "params": {"status"}}); its output, subscribed ({"gc": 1, "params": {"response"}}).
fn api_requests() -> (Vec<u8>, Vec<u8>) {
    let end = |v: Value| {
        let mut b = v.to_string().into_bytes();
        b.push(3);
        b
    };
    (end(json!({"id": 1, "method": "objects/subscribe", "params": {"objects": {"webhooks": null, "print_stats": null, "idle_timeout": null}, "response_template": {"st": 1}}})),
     end(json!({"id": 2, "method": "gcode/subscribe_output", "params": {"response_template": {"gc": 1}}})))
}

/// Where printers keep Klipper's log: klippy.log in a printer_data's logs, OpenCreator's printer.log,
/// the Snapmaker U1's (its klippy's -l; printer_data/logs reaches it only through two links).
const KLIPPY_LOGS: [&str; 6] = ["/usr/data/printer_data/logs/klippy.log", "/mnt/UDISK/printer_data/logs/klippy.log", "/cxsw/printer_data/logs/klippy.log",
                                "/home/*/printer_data/logs/klippy.log", "/usr/data/opencreator/klipper/logs/printer.log", "/oem/klippylogs/klippy.log"];

/// Where Klipper's socket does not open: Klipper's log, followed.
fn log_follow_cmd() -> String {
    let paths = KLIPPY_LOGS.join(" ");
    format!("for f in {paths}; do if [ -f \"$f\" ]; then exec tail -n 0 -f \"$f\"; fi; done; echo no-klippy-log; exit 3")
}

/// How long a link lives without being asked.
const LINK_IDLE: Duration = Duration::from_secs(60);
/// Klipper's lines a link keeps.
const LINK_KEEP: usize = 2000;

#[derive(Default)]
struct LinkState {
    /// the program on the printer runs and has said something
    started: bool,
    /// Klipper's socket is connected
    up: bool,
    /// Klipper's objects as subscribed: {"webhooks": {...}, "print_stats": {...}, "idle_timeout": {...}}
    status: Value,
    messages: std::collections::VecDeque<Value>,
    last_time: f64,
    /// "adb" (Klipper's socket) or "log" (Klipper's log followed)
    way: &'static str,
}

struct Link {
    made: Instant,
    state: std::sync::Mutex<LinkState>,
    asked: std::sync::Mutex<Instant>,
    gone: std::sync::atomic::AtomicBool,
}

fn links() -> &'static std::sync::Mutex<std::collections::HashMap<String, std::sync::Arc<Link>>> {
    static LINKS: std::sync::OnceLock<std::sync::Mutex<std::collections::HashMap<String, std::sync::Arc<Link>>>> = std::sync::OnceLock::new();
    LINKS.get_or_init(Default::default)
}

pub fn unix_now() -> f64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs_f64()).unwrap_or(0.0)
}

impl LinkState {
    fn say(&mut self, kind: &str, message: &str) {
        // this computer's time, each later than the last: the cursor of `klipper_messages`
        let t = unix_now().max(self.last_time + 1e-6);
        self.last_time = t;
        let error = kind != "command" && crate::machine::message_is_error(message);
        self.messages.push_back(json!({"time": t, "type": kind, "message": message, "error": error}));
        while self.messages.len() > LINK_KEEP {
            self.messages.pop_front();
        }
    }

    /// One line of the link: of Klipper's log where it is followed, else an event (`event`) as JSON.
    fn take(&mut self, line: &str) {
        if self.way == "log" {
            if !line.is_empty() && !line.starts_with("Stats ") && !line.contains("] Stats ") {
                self.say("log", line);
            }
            return;
        }
        if let Ok(v) = serde_json::from_str::<Value>(line) {
            self.event(&v);
        }
    }

    /// One message of Klipper's API socket: its subscribed objects (the subscription's answer, or
    /// a change), or a line of its output.
    fn api(&mut self, r: &Value) {
        if r.get("gc").is_some() {
            if let Some(m) = r["params"]["response"].as_str() {
                self.event(&json!({"m": m}));
            }
        } else if r["id"] == 1 && r["result"]["status"].is_object() {
            self.event(&json!({"st": r["result"]["status"]}));
        } else if r.get("st").is_some() && r["params"]["status"].is_object() {
            self.event(&json!({"st": r["params"]["status"]}));
        }
    }

    /// What happened: {"up"} (the socket connected), {"down": why} (closed, or not there),
    /// {"st": changed objects}, {"m": a line Klipper said}.
    fn event(&mut self, v: &Value) {
        // (known once Klipper's state has come, or that its socket is not there)
        self.started |= v.get("up").is_none();
        if v.get("up").is_some() {
            self.up = true;
            self.status = json!({});
        } else if v.get("down").is_some() {
            if self.up {
                self.say("note", "// (Klipper's socket closed: Klipper restarts)");
            }
            self.up = false;
            self.status = Value::Null;
        } else if let Some(st) = v.get("st").and_then(Value::as_object) {
            if !self.status.is_object() {
                self.status = json!({});
            }
            for (obj, fields) in st {
                match (self.status.get_mut(obj), fields.as_object()) {
                    (Some(Value::Object(have)), Some(f)) => have.extend(f.clone()),
                    _ => self.status[obj] = fields.clone(),
                }
            }
        } else if let Some(m) = v.get("m").and_then(Value::as_str) {
            self.say("response", m);
        }
    }
}

/// Whether the link is still wanted.
fn link_asked(link: &Link) -> bool {
    !link.gone.load(std::sync::atomic::Ordering::SeqCst) && link.asked.lock().unwrap().elapsed() <= LINK_IDLE
}

/// How long Klipper's socket may not open before its log is followed instead.
const LOG_AFTER: Duration = Duration::from_secs(20);
/// How often the socket is tried again while the log is followed.
const SOCKET_AGAIN: Duration = Duration::from_secs(15);

/// One connection to Klipper's API socket, until it closes (Klipper restarts) or the link is
/// no longer asked for.
fn api_session(link: &Link, mut s: crate::adb::AdbStream) {
    use std::io::{Read, Write};
    let (sub, out) = api_requests();
    if s.write_all(&sub).and_then(|_| s.write_all(&out)).is_err() {
        return;
    }
    {
        let mut st = link.state.lock().unwrap();
        st.way = "adb";
        st.event(&json!({"up": 1}));
    }
    let mut pending: Vec<u8> = Vec::new();
    let mut buf = vec![0u8; 64 * 1024];
    let mut beat = Instant::now();
    while link_asked(link) {
        // until Klipper is ready, its objects are asked for again (print_stats comes with ready)
        let ready = link.state.lock().unwrap().status["webhooks"]["state"] == "ready";
        if !ready && beat.elapsed() >= Duration::from_secs(2) {
            beat = Instant::now();
            if s.write_all(&sub).is_err() {
                break;
            }
        }
        if s.pending() == 0 {
            if s.closed() {
                break;
            }
            std::thread::sleep(Duration::from_millis(100));
            continue;
        }
        let n = match s.read(&mut buf) {
            Ok(0) | Err(_) => break,
            Ok(n) => n,
        };
        pending.extend_from_slice(&buf[..n]);
        while let Some(i) = pending.iter().position(|b| *b == 3) {
            let one: Vec<u8> = pending.drain(..=i).collect();
            if let Ok(r) = serde_json::from_slice::<Value>(&one[..one.len() - 1]) {
                link.state.lock().unwrap().api(&r);
            }
        }
    }
    // (dropping the stream closes Klipper's end of it)
    drop(s);
    link.state.lock().unwrap().event(&json!({"down": "closed"}));
}

/// Klipper's log followed (where its socket does not open), until the socket opens - tried every
/// `SOCKET_AGAIN` - or the log ends. Returns the socket when it opened. Says once that no log
/// was found (`said`); quietly after.
fn follow_log(link: &Link, c: &crate::adb::Connection, said: &mut bool) -> Option<crate::adb::AdbStream> {
    use std::io::Read;
    let mut s = c.open(&format!("shell:{}", log_follow_cmd())).ok()?;
    let mut pending = String::new();
    let mut buf = vec![0u8; 64 * 1024];
    let mut tried = Instant::now();
    let mut following = false;
    while link_asked(link) {
        if tried.elapsed() >= SOCKET_AGAIN {
            tried = Instant::now();
            if let Some(k) = open_klippy_socket(c) {
                return Some(k);
            }
        }
        if s.pending() == 0 {
            if s.closed() {
                break;
            }
            std::thread::sleep(Duration::from_millis(100));
            continue;
        }
        let n = match s.read(&mut buf) {
            Ok(0) | Err(_) => break,
            Ok(n) => n,
        };
        pending.push_str(&String::from_utf8_lossy(&buf[..n]).replace('\r', ""));
        while let Some(i) = pending.find('\n') {
            let line: String = pending.drain(..=i).collect();
            let line = line.trim_end();
            let mut st = link.state.lock().unwrap();
            if line == "no-klippy-log" {
                if !*said {
                    *said = true;
                    st.say("note", &format!("// (Klipper's socket does not open and its log is not there: {}; looked for again quietly)", KLIPPY_LOGS.join(", ")));
                }
                continue;
            }
            if !following {
                following = true;
                *said = false;
                st.way = "log";
                st.say("note", "// (Klipper's socket does not open: Klipper's log, followed)");
            }
            st.take(line);
        }
    }
    None
}

/// Runs the link while it is asked for: Klipper's API socket through our adb, again after Klipper
/// or the printer restarts; where the socket does not open for a while (`LOG_AFTER`), Klipper's
/// log followed, the socket tried again now and then.
fn link_run(id: String, link: std::sync::Arc<Link>) {
    let mut no_socket_since = Instant::now();
    let mut said = false;
    while link_asked(&link) {
        let Some(conn) = Machine::open(&id).ok().filter(|m| m.running()).and_then(|m| crate::adb::Connection::to(&m).ok()) else {
            std::thread::sleep(Duration::from_secs(3));
            continue;
        };
        let mut socket = open_klippy_socket(&conn);
        if socket.is_none() {
            // (known now: Klipper's socket is not there, yet)
            link.state.lock().unwrap().event(&json!({"down": "no socket"}));
            if no_socket_since.elapsed() >= LOG_AFTER {
                socket = follow_log(&link, &conn, &mut said);
                if socket.is_none() && said {
                    // (no log either: asked again seldom)
                    std::thread::sleep(Duration::from_secs(8));
                }
            }
        }
        if let Some(s) = socket {
            api_session(&link, s);
            no_socket_since = Instant::now();
        }
        conn.close();
        std::thread::sleep(Duration::from_secs(2));
    }
    link.gone.store(true, std::sync::atomic::Ordering::SeqCst);
    links().lock().unwrap().retain(|_, l| !std::sync::Arc::ptr_eq(l, &link));
}

/// The printer's Klipper link, started if need be: on a printer made with adb=ADBD.
fn link(m: &Machine) -> Option<std::sync::Arc<Link>> {
    crate::adb::has(m).then_some(())?;
    let mut all = links().lock().unwrap();
    if let Some(l) = all.get(&m.id).filter(|l| !l.gone.load(std::sync::atomic::Ordering::SeqCst)) {
        *l.asked.lock().unwrap() = Instant::now();
        return Some(l.clone());
    }
    let l = std::sync::Arc::new(Link { made: Instant::now(), state: Default::default(), asked: std::sync::Mutex::new(Instant::now()), gone: Default::default() });
    {
        let mut st = l.state.lock().unwrap();
        st.way = "adb";
        st.say("note", "// Klipper's output from its own socket through our adb (Moonraker does not answer), from now on");
    }
    all.insert(m.id.clone(), l.clone());
    let (id, run) = (m.id.clone(), l.clone());
    std::thread::spawn(move || link_run(id, run));
    Some(l)
}

fn from_adb(m: &Machine, s: &mut Seen) -> bool {
    let Some(l) = link(m) else { return false };
    // a new link: its program starts on the printer (a second or two); later looks do not wait
    let until = l.made + Duration::from_secs(10);
    while !l.state.lock().unwrap().started && Instant::now() < until && !l.gone.load(std::sync::atomic::Ordering::SeqCst) {
        std::thread::sleep(Duration::from_millis(100));
    }
    let st = l.state.lock().unwrap();
    seen_of_link(&st, s)
}

/// What the link has seen, into `s`; false where the link does not reach the printer. Where it
/// does (its program said something, or Klipper's socket took the connection): Klipper's own
/// word or none - never Creality's service, which calls Klipper ready from temperatures (it did
/// while klippy hung at "Resetting MCU...").
fn seen_of_link(st: &LinkState, s: &mut Seen) -> bool {
    if !st.started && !st.up {
        return false;
    }
    s.via = "adb".into();
    let o = &st.status;
    if st.way == "log" {
        s.klippy = Some("disconnected".into());
        s.klippy_message = "Klipper's socket does not open (its log is followed)".into();
        return true;
    }
    if !st.up || !o["webhooks"].is_object() {
        s.klippy = Some(if st.up { "startup" } else { "disconnected" }.into());
        if st.up {
            // connected, and Klipper has not answered (busy or hung: its socket still takes connections)
            s.klippy_message = "Klipper's socket answers nothing yet".into();
        }
        return true;
    }
    s.klippy = o["webhooks"]["state"].as_str().map(str::to_string);
    s.klippy_message = o["webhooks"]["state_message"].as_str().unwrap_or("").to_string();
    let ps = &o["print_stats"];
    s.print = ps["state"].as_str().map(str::to_string);
    s.file = ps["filename"].as_str().unwrap_or("").to_string();
    s.print_message = ps["message"].as_str().unwrap_or("").to_string();
    s.print_duration = ps["print_duration"].as_f64().unwrap_or(0.0);
    s.total_duration = ps["total_duration"].as_f64().unwrap_or(0.0);
    s.busy = o["idle_timeout"]["state"] == "Printing";
    true
}

/// Klipper's output after `since`, as `Machine::gcode_messages` gives it ({"via", "messages":
/// [{"time", "type" (command|response, also note and log here), "message", "error"}]}): from
/// Moonraker's store where the printer has Moonraker; else live from Klipper's own socket through
/// our adb ("via": "adb": what came since the first call, this computer's time); else Klipper's log
/// followed ("via": "log"). The next call takes the last one's time. For the window's Klipper tab
/// and `messages`.
pub fn klipper_messages(m: &Machine, since: f64) -> Result<Value> {
    let moon = m.gcode_messages(since);
    if moon.is_ok() || way(m) != Some("adb") {
        return moon;
    }
    let l = link(m).ok_or_else(|| anyhow!("no adb"))?;
    let st = l.state.lock().unwrap();
    let messages: Vec<Value> = st.messages.iter().filter(|x| x["time"].as_f64().unwrap_or(0.0) > since).cloned().collect();
    Ok(json!({"via": st.way, "connected": st.up || st.way == "log", "messages": messages}))
}

fn from_creality(m: &Machine, s: &mut Seen) -> bool {
    let Some(port) = m.meta["net_port"].as_u64().filter(|_| m.meta["settings"]["network"].as_str().unwrap_or("none") != "none") else { return false };
    let Ok(p) = crate::lan::Printer::connect(port as u16 + 1, port as u16) else { return false };
    let j = p.summary();
    s.via = "creality".into();
    // Creality's service answers before Klipper is ready behind it; temperatures come from Klipper once it is
    let temp = |k: &str| p.status.state.get(k).and_then(|v| v.as_f64().or_else(|| v.as_str().and_then(|t| t.parse().ok()))).unwrap_or(0.0);
    s.klippy = Some(if temp("nozzleTemp") > 0.0 || temp("bedTemp0") > 0.0 { "ready" } else { "startup" }.into());
    s.print = Some(match j["state"].as_str().unwrap_or("") {
        "printing" | "starting" | "pausing" | "resuming" | "stopping" => "printing",
        "paused" => "paused",
        "finished" => "complete",
        "stopped" => "cancelled",
        "failed" => "error",
        _ => "standby",
    }.into());
    s.file = j["file"].as_str().unwrap_or("").to_string();
    s.print_duration = j["seconds"].as_f64().unwrap_or(0.0);
    if j["error"].as_i64().unwrap_or(0) != 0 {
        s.print_message = format!("error code {}", j["error"]);
    }
    true
}

/// One look at the printer.
pub fn look(m: &Machine) -> Seen {
    let mut s = Seen { running: m.running(), asked: true, ..Seen::default() };
    if s.running {
        match way(m) {
            Some("moonraker") => drop(moonraker(m).is_some_and(|mk| from_moonraker(&mk, &mut s))),
            Some("adb") => drop(from_adb(m, &mut s) || from_creality(m, &mut s)),
            Some(_) => drop(from_creality(m, &mut s)),
            None => {}
        }
    }
    s
}

// ---- waiting

/// What a wait ended with.
#[derive(Debug)]
pub enum Outcome {
    Reached(Seen),
    TimedOut(Seen),
    /// a state the printer does not leave by itself (Klipper shut down, the printer off): why
    Failed(String, Seen),
}

impl Outcome {
    /// The command line's exit status: 0 reached, 1 timed out, 2 an error state.
    pub fn code(&self) -> i32 {
        match self {
            Outcome::Reached(_) => 0,
            Outcome::TimedOut(_) => 1,
            Outcome::Failed(..) => 2,
        }
    }

    pub fn seen(&self) -> &Seen {
        match self {
            Outcome::Reached(s) | Outcome::TimedOut(s) | Outcome::Failed(_, s) => s,
        }
    }
}

/// What a look means for a wait: there, not yet, or an error state.
#[derive(Debug, PartialEq)]
pub enum Verdict {
    There,
    NotYet,
    Failed(String),
}

/// Whether `s` is the state wanted.
pub fn judge(want: Want, s: &Seen) -> Verdict {
    match want {
        Want::Off => return if s.running { Verdict::NotYet } else { Verdict::There },
        Want::Running => return if s.running { Verdict::There } else { Verdict::NotYet },
        _ => {}
    }
    if !s.running {
        return Verdict::Failed("the printer is off".into());
    }
    if let Some(why) = s.klippy_failed() {
        return Verdict::Failed(why);
    }
    let ready = s.klippy.as_deref() == Some("ready");
    let there = match want {
        Want::Ready => ready,
        // (print_stats there too: Klipper just ready has not all its objects yet, and starts its own macros)
        Want::Idle => ready && s.print.is_some() && !s.print_in(&["printing", "paused"]) && !s.busy,
        Want::Printing => ready && s.print_in(&["printing"]),
        Want::PrintDone => s.print_in(&ENDED),
        Want::Off | Want::Running => unreachable!(),
    };
    if there { Verdict::There } else { Verdict::NotYet }
}

/// How a wait goes: its limit; how long an error state must last to count (Klipper restarts
/// itself now and then while a printer starts, and SimpleAF's firmware update restarts it).
#[derive(Clone, Copy, Debug)]
pub struct Waiting {
    pub timeout: Duration,
    pub grace: Duration,
}

impl Default for Waiting {
    fn default() -> Waiting {
        Waiting { timeout: Duration::from_secs(3600), grace: Duration::from_secs(30) }
    }
}

/// Waits until `judge` says there, looking about once a second (four times a second for
/// running/off, which needs no network). `on_change` hears each new state.
pub fn wait(id: &str, want: Want, w: Waiting, on_change: &mut dyn FnMut(&Seen)) -> Result<Outcome> {
    wait_for(id, w, on_change, &mut |s| judge(want, s), if matches!(want, Want::Running | Want::Off) { Duration::from_millis(250) } else { Duration::from_secs(1) })
}

/// The same with a judgement of one's own.
pub fn wait_for(id: &str, w: Waiting, on_change: &mut dyn FnMut(&Seen), judge: &mut dyn FnMut(&Seen) -> Verdict, every: Duration) -> Result<Outcome> {
    let quick = every < Duration::from_secs(1);
    wait_with(&mut || {
        // read anew each time: a printer just started gets its ports at its start
        let m = Machine::open(id)?;
        Ok(if quick { Seen { running: m.running(), ..Seen::default() } } else { look(&m) })
    }, w, on_change, judge, every)
}

/// The loop of a wait, given how to look.
pub fn wait_with(look: &mut dyn FnMut() -> Result<Seen>, w: Waiting, on_change: &mut dyn FnMut(&Seen), judge: &mut dyn FnMut(&Seen) -> Verdict, every: Duration) -> Result<Outcome> {
    let until = Instant::now() + w.timeout;
    let mut last: Option<Seen> = None;
    let mut failing: Option<Instant> = None;
    loop {
        let started = Instant::now();
        let s = look()?;
        // (said when what it says changes: not for each second of a print)
        if last.as_ref().map(Seen::line) != Some(s.line()) {
            on_change(&s);
        }
        match judge(&s) {
            Verdict::There => return Ok(Outcome::Reached(s)),
            Verdict::Failed(why) => {
                let since = *failing.get_or_insert(started);
                if started.duration_since(since) >= w.grace {
                    return Ok(Outcome::Failed(why, s));
                }
            }
            Verdict::NotYet => failing = None,
        }
        if Instant::now() >= until {
            return Ok(Outcome::TimedOut(s));
        }
        let pause = every.saturating_sub(started.elapsed());
        last = Some(s);
        std::thread::sleep(pause.min(until.saturating_duration_since(Instant::now())));
    }
}

// ---- Klipper's messages

/// Klipper's messages as they come, from `since` (Moonraker's time; 0: all it keeps), each
/// handed to `out` once, until the printer is switched off or `stop` says so.
/// `fetch`: `Machine::gcode_messages`.
pub fn follow_messages(id: &str, since: f64, fetch: &dyn Fn(&Machine, f64) -> Result<Value>, out: &mut dyn FnMut(&Value), stop: &dyn Fn() -> bool) -> Result<()> {
    let mut last = since;
    let mut missing = 0;
    let mut via: Option<String> = None;
    while !stop() {
        let m = Machine::open(id)?;
        if !m.running() {
            return Ok(());
        }
        match fetch(&m, last) {
            Ok(mut v) => {
                missing = 0;
                // another way (Moonraker come up after a slow start, or gone): another clock, from its start
                // (our adb's two, Klipper's socket and its log, are this computer's clock: one way here)
                let now = if v["via"] == "moonraker" { "moonraker" } else { "adb" }.to_string();
                if via.as_ref().is_some_and(|w| *w != now) {
                    last = 0.0;
                    v = fetch(&m, last)?;
                    out(&json!({"type": "note", "message": format!("// (Klipper's messages now come {})", if now == "moonraker" { "from Moonraker" } else { "through our adb" })}));
                }
                via = Some(now);
                for msg in v["messages"].as_array().into_iter().flatten() {
                    out(msg);
                    last = last.max(msg["time"].as_f64().unwrap_or(last));
                }
            }
            // Moonraker not up yet or restarting: asked again
            Err(e) => {
                missing += 1;
                if missing == 30 {
                    out(&json!({"type": "note", "message": format!("(no messages: {e:#})")}));
                }
            }
        }
        std::thread::sleep(Duration::from_secs(1));
    }
    Ok(())
}

// ---- logs

/// The printer's own log files, where its printer_data keeps them (OpenCreator: its own folder,
/// Klipper's log there named printer.log: `KLIPPY_LOGS`).
const LOG_DIRS: [&str; 5] = ["/usr/data/printer_data/logs", "/mnt/UDISK/printer_data/logs", "/cxsw/printer_data/logs", "/home/*/printer_data/logs", "/usr/data/opencreator/klipper/logs"];

/// A file of Moonraker's file manager ("logs/klippy.log"), whole.
fn moonraker_file(m: &Machine, path: &str) -> Result<Vec<u8>> {
    let port = m.services(false).and_then(|v| v["moonraker_port"].as_u64()).ok_or_else(|| anyhow!("no Moonraker"))?;
    let r = ureq::get(&format!("http://127.0.0.1:{port}/server/files/{path}")).timeout(Duration::from_secs(60)).call()?;
    let mut data = Vec::new();
    std::io::Read::read_to_end(&mut r.into_reader(), &mut data)?;
    Ok(data)
}

/// A log of the printer's: through Moonraker, else adb, else (klippy.log) out of its image.
fn printer_log(m: &Machine, name: &str, running: bool) -> Result<(Vec<u8>, &'static str)> {
    if running {
        for p in [format!("logs/{name}"), name.to_string()] {
            if let Ok(d) = moonraker_file(m, &p) {
                return Ok((d, "moonraker"));
            }
        }
        if let Ok(c) = crate::adb::Connection::to(m) {
            let mut files: Vec<String> = LOG_DIRS.iter().map(|d| format!("{d}/{name}")).collect();
            if name == "klippy.log" {
                let more: Vec<String> = KLIPPY_LOGS.iter().map(|f| f.to_string()).filter(|f| !files.contains(f)).collect();
                files.extend(more);
            }
            let files = files.join(" ");
            let mut data = Vec::new();
            let status = c.exec(&format!("for f in {files}; do if [ -f \"$f\" ]; then cat \"$f\"; exit 0; fi; done; exit 3"), &mut |err, b| {
                if !err {
                    data.extend_from_slice(b);
                }
            });
            c.close();
            let status = status?;
            if status.unwrap_or(0) == 0 && !data.is_empty() {
                return Ok((data, "adb"));
            }
        }
    }
    if name == "klippy.log" {
        let text = m.log("klippy", usize::MAX);
        if !text.is_empty() {
            return Ok((text.into_bytes(), "image (its Stats lines left out; while running, what was not yet written out is missing)"));
        }
    }
    // as the printer's storage has it (a switched-off printer's moonraker.log)
    let data = m.stored_log(name);
    if !data.is_empty() {
        return Ok((data, "image (while running, what was not yet written out is missing)"));
    }
    bail!("not found (no Moonraker, adb or readable storage)")
}

/// Everything there is to know after a run, into `dir`: klippy.log and moonraker.log (from the
/// printer), the board's serial console, every emulator's errors (run/*.err), motion.log, the
/// feed unit's console, the start's log, the printer's settings and description, its status and
/// Klipper's messages (`messages`: `Machine::gcode_messages`). A manifest says what came from
/// where and what is missing. While running or off (then from what the last run left).
pub fn collect_logs(m: &Machine, dir: &Path, messages: Option<&dyn Fn(&Machine, f64) -> Result<Value>>) -> Result<Value> {
    std::fs::create_dir_all(dir).with_context(|| format!("making {}", dir.display()))?;
    let running = m.running();
    let mut got = serde_json::Map::new();
    let mut missing = serde_json::Map::new();
    let mut put = |name: &str, r: Result<(Vec<u8>, String)>| match r {
        Ok((data, from)) => match std::fs::write(dir.join(name), &data) {
            Ok(()) => drop(got.insert(name.into(), json!({"from": from, "bytes": data.len()}))),
            Err(e) => drop(missing.insert(name.into(), json!(e.to_string()))),
        },
        Err(e) => drop(missing.insert(name.into(), json!(format!("{e:#}")))),
    };
    for log in ["klippy.log", "moonraker.log"] {
        put(log, printer_log(m, log, running).map(|(d, f)| (d, f.to_string())));
    }
    let run = m.run_dir();
    let mut names: Vec<String> = std::fs::read_dir(&run).into_iter().flatten().flatten().map(|e| e.file_name().to_string_lossy().to_string()).collect();
    names.sort();
    for n in names.iter().filter(|n| n.ends_with(".err") || ["console.log", "motion.log", crate::nano::UNIT_CONSOLE, "shell.log"].contains(&n.as_str())) {
        put(n, std::fs::read(run.join(n)).map(|d| (d, "run".to_string())).map_err(Into::into));
    }
    for n in ["launch.log", "machine.json", "printer.json"] {
        if m.dir.join(n).exists() {
            put(n, std::fs::read(m.dir.join(n)).map(|d| (d, "printer".to_string())).map_err(Into::into));
        }
    }
    let status = m.status();
    put("status.json", Ok((serde_json::to_vec_pretty(&status)?, "scribbler status".into())));
    if running {
        if let Some(f) = messages {
            put("messages.json", f(m, 0.0).and_then(|v| Ok((serde_json::to_vec_pretty(&v)?, v["via"].as_str().unwrap_or("").to_string()))));
        }
    }
    let manifest = json!({"printer": m.id, "running": running, "files": got, "missing": missing});
    std::fs::write(dir.join("manifest.json"), serde_json::to_vec_pretty(&manifest)?)?;
    Ok(manifest)
}

// ---- a test print

/// What `run_test` is told.
#[derive(Default)]
pub struct Test {
    pub file: PathBuf,
    pub timeout: Option<Duration>,
    pub grace: Option<Duration>,
    /// where the logs go
    pub logs: Option<PathBuf>,
    /// the print's start line in place of the file's own START_PRINT (or PRINT_START) line, or
    /// put first where it has none: "START_PRINT EXTRUDER_TEMP=220 BED_TEMP=60 BED_MESH_PROFILE=flat"
    pub start: Option<String>,
    /// G-code run before the print (SET_PIN PIN=Bed_Warp_Stabilisation VALUE=0)
    pub before: Vec<String>,
}

/// The file with `start` in place of its own start line, or first.
pub fn with_start(gcode: &str, start: &str) -> String {
    let mut out = String::with_capacity(gcode.len() + start.len() + 1);
    let mut done = false;
    for line in gcode.split_inclusive('\n') {
        let word = line.trim_start().split(|c: char| c.is_whitespace() || c == ';').next().unwrap_or("").to_ascii_uppercase();
        if !done && (word == "START_PRINT" || word == "PRINT_START") {
            out += start.trim();
            out += if line.ends_with("\r\n") { "\r\n" } else { "\n" };
            done = true;
        } else {
            out += line;
        }
    }
    if done { out } else { format!("{}\n{gcode}", start.trim()) }
}

/// The speed-ups of the printer's settings that were on, in words.
pub fn speedups(m: &Machine) -> Vec<String> {
    let s = &m.meta["settings"];
    let mut out = Vec::new();
    if !s["fast_heat"].is_null() && s["fast_heat"] != "off" {
        out.push(format!("fast_heat={}", s["fast_heat"].as_str().map(str::to_string).unwrap_or_else(|| s["fast_heat"].to_string())));
    }
    if s["heat_scale"].as_f64().is_some_and(|x| x > 1.0) {
        out.push(format!("heat_scale={}", s["heat_scale"]));
    }
    // the live tweaks (heat_soak=off)
    out.extend(crate::tweaks::speedups(s).into_iter().filter(|w| !w.starts_with("fast_heat=") && !w.starts_with("heat_scale=")));
    out
}

/// How long a print sent through Creality's service may take to begin before Klipper is told
/// to print it itself.
const START_WAIT: Duration = Duration::from_secs(60);

/// Uploads a G-code file, starts it, waits until it has ended and, with `logs`, collects the
/// logs there: {"state": complete|cancelled|error|klipper-error|off|timeout|not-ready|refused,
/// "ok", "file", "seconds" (all of it, wall clock), "print_seconds" (Klipper's), "errors": [...],
/// ...}; also result.json among the logs. `say` hears how it goes.
pub fn run_test(id: &str, t: &Test, messages: Option<&dyn Fn(&Machine, f64) -> Result<Value>>, say: &mut dyn FnMut(&str)) -> Result<Value> {
    let began = Instant::now();
    let timeout = t.timeout.unwrap_or(Duration::from_secs(4 * 3600));
    let grace = t.grace.unwrap_or(Waiting::default().grace);
    let left = || Waiting { timeout: timeout.saturating_sub(began.elapsed()), grace };
    let m = Machine::open(id)?;
    if !m.running() {
        bail!("the printer is off (scribbler start {id})");
    }
    let text = std::fs::read(&t.file).with_context(|| format!("reading {}", t.file.display()))?;
    let name: String = t.file.file_name().unwrap_or_default().to_string_lossy().chars().map(|c| if c.is_ascii_alphanumeric() || "._-".contains(c) { c } else { '_' }).collect();
    let mut result = json!({"printer": id, "file": name, "speedups": speedups(&m)});
    let mut errors: Vec<String> = Vec::new();
    let finish = |result: &mut Value, state: &str, seen: Option<&Seen>, errors: &mut Vec<String>, say: &mut dyn FnMut(&str)| -> Result<()> {
        let m = Machine::open(id)?;
        if let Some(s) = seen {
            if let Some(why) = s.klippy_failed() {
                errors.push(why);
            }
            if s.print.as_deref() == Some("error") && !s.print_message.is_empty() {
                errors.push(format!("print: {}", s.print_message));
            }
            result["print_seconds"] = json!(s.print_duration);
            result["print_total_seconds"] = json!(s.total_duration);
            result["seen"] = s.to_json();
        }
        errors.dedup();
        result["state"] = json!(state);
        result["ok"] = json!(state == "complete");
        result["seconds"] = json!((began.elapsed().as_secs_f64() * 10.0).round() / 10.0);
        result["errors"] = json!(errors);
        if let Some(dir) = &t.logs {
            say(&format!("collecting the logs into {}", dir.display()));
            result["logs"] = json!(dir.display().to_string());
            result["collected"] = collect_logs(&m, dir, messages)?;
            let mut r = result.clone();
            r.as_object_mut().map(|o| o.remove("collected"));
            std::fs::write(dir.join("result.json"), serde_json::to_vec_pretty(&r)?)?;
        }
        Ok(())
    };
    say("waiting for Klipper to be ready");
    let ready = wait(id, Want::Idle, left(), &mut |s| say(&s.line()))?;
    if let Outcome::TimedOut(s) | Outcome::Failed(_, s) = &ready {
        let state = if let Outcome::Failed(why, _) = &ready { errors.push(why.clone()); if s.running { "klipper-error" } else { "off" } } else { "not-ready" };
        finish(&mut result, state, Some(s), &mut errors, say)?;
        return Ok(result);
    }
    let m = Machine::open(id)?;
    // Klipper's messages from here on: the errors among them
    let mut since = messages.and_then(|f| f(&m, 0.0).ok()).and_then(|v| v["messages"].as_array().and_then(|a| a.last()).and_then(|l| l["time"].as_f64())).unwrap_or(0.0);
    // the file, with its start line
    let tmp = std::env::temp_dir().join(format!("scribbler-run-test-{}", std::process::id()));
    let upload = match &t.start {
        Some(start) => {
            std::fs::create_dir_all(&tmp)?;
            let p = tmp.join(&name);
            std::fs::write(&p, with_start(&String::from_utf8_lossy(&text), start))?;
            p
        }
        None => t.file.clone(),
    };
    let before = look(&m);
    let started = (|| -> Result<()> {
        for g in &t.before {
            say(&format!("> {g}"));
            m.gcode(g)?;
        }
        say(&format!("uploading and starting {name}"));
        match moonraker(&m).filter(|_| before.via == "moonraker") {
            Some(mk) => {
                let stored = mk.upload(&upload, false)?;
                mk.start(&stored)
            }
            None => {
                let sent = m.lan("send", &upload.to_string_lossy())?;
                // Creality's service hands the print to the screen app, which does not start it
                // while its first-start pages are not done (a fresh K1 stayed at standby): then
                // Klipper is told itself, as `gcode SDCARD_PRINT_FILE` does
                let stored = sent["name"].as_str().unwrap_or(&name).rsplit('/').next().unwrap_or(&name).to_string();
                let until = Instant::now() + START_WAIT;
                loop {
                    let s = look(&m);
                    let changed = s.print != before.print || s.file != before.file || s.total_duration != before.total_duration;
                    if s.print_in(&["printing", "paused"]) || (changed && s.print_in(&ENDED)) {
                        return Ok(());
                    }
                    if Instant::now() >= until {
                        break;
                    }
                    std::thread::sleep(Duration::from_secs(2));
                }
                say(&format!("not begun through Creality's service within {} s: SDCARD_PRINT_FILE FILENAME=\"{stored}\"", START_WAIT.as_secs()));
                m.gcode(&format!("SDCARD_PRINT_FILE FILENAME=\"{stored}\"")).map(drop)
            }
        }
    })();
    let _ = std::fs::remove_dir_all(&tmp);
    if let Err(e) = started {
        errors.push(format!("{e:#}"));
        let s = look(&m);
        finish(&mut result, "refused", Some(&s), &mut errors, say)?;
        return Ok(result);
    }
    // ours has begun: printing it, or already ended with it (a short file) where the state was another before
    let mut ours = false;
    let mut collect = |m: &Machine, errors: &mut Vec<String>| {
        if let Some(f) = messages {
            if let Ok(v) = f(m, since) {
                for msg in v["messages"].as_array().into_iter().flatten() {
                    since = since.max(msg["time"].as_f64().unwrap_or(since));
                    if msg["error"] == true {
                        errors.push(msg["message"].as_str().unwrap_or("").trim().to_string());
                    }
                }
            }
        }
    };
    let mut last_collect = Instant::now();
    let outcome = wait_for(id, left(), &mut |s| say(&s.line()), &mut |s| {
        let mine = s.file.is_empty() || s.file.rsplit('/').next() == Some(name.as_str()) || s.via == "creality";
        if s.print_in(&["printing", "paused"]) && mine {
            ours = true;
        }
        if !ours && s.print_in(&ENDED) && mine && (s.print != before.print || s.file != before.file || s.total_duration != before.total_duration) {
            ours = true;
        }
        if last_collect.elapsed() > Duration::from_secs(10) {
            if let Ok(m) = Machine::open(id) {
                collect(&m, &mut errors);
            }
            last_collect = Instant::now();
        }
        match judge(Want::PrintDone, s) {
            Verdict::There if ours => Verdict::There,
            Verdict::There => Verdict::NotYet,
            v => v,
        }
    }, Duration::from_secs(1))?;
    if let Ok(m) = Machine::open(id) {
        collect(&m, &mut errors);
    }
    let (state, seen) = match &outcome {
        Outcome::Reached(s) => (s.print.clone().unwrap_or_default(), s),
        Outcome::TimedOut(s) => ("timeout".to_string(), s),
        Outcome::Failed(why, s) => {
            errors.push(why.clone());
            (if s.running { "klipper-error" } else { "off" }.to_string(), s)
        }
    };
    finish(&mut result, &state, Some(seen), &mut errors, say)?;
    Ok(result)
}

// ---- freeze and thaw: pausing a printer's whole virtual clock (board and every chip together) ----
//
// A dev seam for attaching an external tool (gdb, Frida, the user's own) to Klipper without the
// emulated chips timing out ("Timer too close", "Lost communication"): `freeze` pauses every one
// of a printer's emulators with QEMU's `stop`, so the shared virtual clock (the patch's
// ScribblerClock) stops for the board and the chips together and no virtual time passes for anyone
// while the tool works; `thaw` resumes them all with `cont`. QEMU holds the guest's clock across a
// stop/cont (cpu-timers.c disables and re-enables the ticks, so the host wall time spent paused is
// taken off the offset), so a thaw applies no wall-time gap to virtual time. scribbler installs
// nothing in the guest and does not attach anything itself: it only offers the clean clock pause.

/// The marker a freeze leaves in the run directory, holding the Unix time it auto-thaws at. It lets
/// `status` say a printer is frozen and lets `thaw` resume one whose freeze command has since gone.
pub const FROZEN: &str = "frozen";

/// Every emulator of a started printer, by its monitor socket: the board's and each chip's.
fn emulator_endpoints(m: &Machine) -> Vec<crate::qmp::Endpoint> {
    crate::qmp::Endpoints::load(&m.run_dir()).all_qmp()
}

/// Opens the monitor connection to every emulator first, so that a command sent to each next stops
/// (or resumes) them close together rather than one slow connect apart. Fails if any does not answer.
fn connect_all(m: &Machine) -> Result<Vec<crate::qmp::Qmp>> {
    let ends = emulator_endpoints(m);
    if ends.is_empty() {
        bail!("the printer is not running: no emulators to freeze (scribbler status)");
    }
    ends.iter()
        .map(|e| crate::qmp::Qmp::connect(e, Duration::from_secs(3)).map_err(|err| anyhow!("an emulator does not answer: {err:#}")))
        .collect()
}

/// Pauses every emulator (QMP `stop`): the board and every chip together, so their shared virtual
/// clock stops as one. All-or-nothing - on any failure the emulators already paused are resumed -
/// so a printer is never left half-frozen by `freeze` itself. Leaves the marker with the auto-thaw
/// time. Returns how many emulators were paused.
pub fn freeze(m: &Machine, auto_thaw: Duration) -> Result<usize> {
    let mut qmps = connect_all(m)?;
    for i in 0..qmps.len() {
        if let Err(e) = qmps[i].cmd("stop", Value::Null) {
            for q in qmps.iter_mut().take(i) {
                let _ = q.cmd("cont", Value::Null);
            }
            return Err(anyhow!("stopping an emulator failed (resumed the {i} already paused): {e:#}"));
        }
    }
    let deadline = unix_now() + auto_thaw.as_secs_f64();
    let _ = std::fs::write(m.run_dir().join(FROZEN), format!("{deadline:.3}\n"));
    Ok(qmps.len())
}

/// Resumes every emulator (QMP `cont`) and clears the marker. Best effort and idempotent: it
/// resumes as many as answer and reports any that did not, so a printer frozen by a command that
/// has gone can always be recovered with `scribbler thaw ID`.
pub fn thaw(m: &Machine) -> Result<()> {
    let _ = std::fs::remove_file(m.run_dir().join(FROZEN));
    let mut qmps = connect_all(m)?;
    let mut failed = 0;
    for q in &mut qmps {
        if q.cmd("cont", Value::Null).is_err() {
            failed += 1;
        }
    }
    if failed > 0 {
        bail!("{failed} of {} emulators did not resume; try `scribbler thaw {}` again", qmps.len(), m.id);
    }
    Ok(())
}

/// The Unix time a frozen printer is set to auto-thaw at, or None when it is not frozen (no marker).
pub fn frozen_until(m: &Machine) -> Option<f64> {
    std::fs::read_to_string(m.run_dir().join(FROZEN)).ok().and_then(|s| s.trim().parse().ok())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn seen(klippy: &str, print: &str) -> Seen {
        Seen { running: true, asked: true, klippy: Some(klippy.into()), print: Some(print.into()), via: "moonraker".into(), ..Seen::default() }
    }

    #[test]
    fn judging() {
        assert_eq!(judge(Want::Off, &Seen::default()), Verdict::There);
        assert_eq!(judge(Want::Running, &Seen::default()), Verdict::NotYet);
        assert!(matches!(judge(Want::Ready, &Seen::default()), Verdict::Failed(_)));
        assert_eq!(judge(Want::Ready, &Seen { running: true, ..Seen::default() }), Verdict::NotYet);
        assert_eq!(judge(Want::Ready, &seen("startup", "standby")), Verdict::NotYet);
        assert_eq!(judge(Want::Ready, &seen("ready", "standby")), Verdict::There);
        assert_eq!(judge(Want::Idle, &seen("ready", "complete")), Verdict::There);
        assert_eq!(judge(Want::Idle, &Seen { print: None, ..seen("ready", "") }), Verdict::NotYet);
        assert_eq!(judge(Want::Idle, &seen("ready", "printing")), Verdict::NotYet);
        assert_eq!(judge(Want::Idle, &Seen { busy: true, ..seen("ready", "standby") }), Verdict::NotYet);
        assert_eq!(judge(Want::Printing, &seen("ready", "printing")), Verdict::There);
        assert_eq!(judge(Want::PrintDone, &seen("ready", "printing")), Verdict::NotYet);
        assert_eq!(judge(Want::PrintDone, &seen("ready", "cancelled")), Verdict::There);
        let shut = Seen { klippy_message: "MCU 'mcu' shutdown: Timer too close".into(), ..seen("shutdown", "error") };
        assert_eq!(judge(Want::PrintDone, &shut), Verdict::Failed("Klipper shutdown: MCU 'mcu' shutdown: Timer too close".into()));
        assert_eq!(judge(Want::Off, &shut), Verdict::NotYet);
        assert_eq!("print-done".parse::<Want>().unwrap(), Want::PrintDone);
        assert!("later".parse::<Want>().is_err());
    }

    /// The Klipper link's word: once it reaches the printer, never "ready" without Klipper's own
    /// (Creality's service is not asked then); a link that reaches nothing leaves it to that service.
    #[test]
    fn the_links_word() {
        let look = |st: &LinkState| {
            let mut s = Seen { running: true, asked: true, ..Seen::default() };
            let used = seen_of_link(st, &mut s);
            (used, s)
        };
        // nothing came yet: the link does not reach the printer
        assert!(!look(&LinkState::default()).0);
        // the socket took the connection and Klipper answers nothing (klippy hung, its reactor stopped)
        let (used, s) = look(&LinkState { up: true, status: json!({}), way: "adb", ..LinkState::default() });
        assert!(used);
        assert_eq!(s.klippy.as_deref(), Some("startup"));
        assert_eq!(judge(Want::Ready, &s), Verdict::NotYet);
        // no socket, Klipper's log followed
        let (used, s) = look(&LinkState { started: true, way: "log", ..LinkState::default() });
        assert!(used);
        assert_eq!(judge(Want::Ready, &s), Verdict::NotYet);
        // no socket yet
        let (used, s) = look(&LinkState { started: true, way: "adb", ..LinkState::default() });
        assert!(used && s.klippy.as_deref() == Some("disconnected"));
        // Klipper's state
        let st = LinkState { started: true, up: true, way: "adb",
                             status: json!({"webhooks": {"state": "ready"}, "print_stats": {"state": "standby"}, "idle_timeout": {"state": "Idle"}}), ..LinkState::default() };
        let (used, s) = look(&st);
        assert!(used && s.via == "adb");
        assert_eq!(judge(Want::Idle, &s), Verdict::There);
    }

    #[test]
    fn start_line() {
        let g = "; sliced\nG90\nSTART_PRINT EXTRUDER_TEMP=200 BED_TEMP=55\nG1 X1\n";
        assert_eq!(with_start(g, "START_PRINT EXTRUDER_TEMP=220 BED_MESH_PROFILE=flat"), "; sliced\nG90\nSTART_PRINT EXTRUDER_TEMP=220 BED_MESH_PROFILE=flat\nG1 X1\n");
        assert_eq!(with_start("print_start ; mine\r\nG1\r\n", "PRINT_START A=1"), "PRINT_START A=1\r\nG1\r\n");
        assert_eq!(with_start("G28\n", "START_PRINT"), "START_PRINT\nG28\n");
        // only the first; a macro of another name is not it
        assert_eq!(with_start("START_PRINTER\nSTART_PRINT\nSTART_PRINT\n", "S"), "START_PRINTER\nS\nSTART_PRINT\n");
    }

    #[test]
    fn link_lines() {
        let mut st = LinkState { way: "adb", ..LinkState::default() };
        st.take(r#"{"up": 1}"#);
        assert!(!st.started && st.up);
        st.take(r#"{"down": "[Errno 2] No such file or directory"}"#);
        assert!(st.started && !st.up && st.messages.len() == 1);
        st.take(r#"{"up": 1}"#);
        st.take(r#"{"st": {"webhooks": {"state": "ready", "state_message": "Printer is ready"}, "print_stats": {"state": "standby", "filename": ""}}}"#);
        st.take(r#"{"st": {"print_stats": {"state": "printing", "filename": "a.gcode"}}}"#);
        assert_eq!(st.status["print_stats"], json!({"state": "printing", "filename": "a.gcode"}));
        assert_eq!(st.status["webhooks"]["state"], "ready");
        st.take(r#"{"m": "// probe at 100.000,100.000 is z=0.012"}"#);
        st.take(r#"{"m": "!! Move out of range: 300.000 0.000 10.000 [0.000]"}"#);
        st.take(r#"{"hb": "ready"}"#);
        st.take("not json");
        assert_eq!(st.messages.len(), 3);
        assert_eq!(st.messages[2]["error"], true);
        assert!(st.messages[2]["time"].as_f64() > st.messages[1]["time"].as_f64());
        st.take(r#"{"down": "closed"}"#);
        assert!(!st.up && st.status.is_null() && st.messages.len() == 4);
        let mut log = LinkState { way: "log", ..LinkState::default() };
        log.take("[INFO] 2026-12-02 14:18:51,372 [root] [statistics:generate_stats:68] Stats 59.9: gcodein=0");
        log.take("[ERROR] Transition to shutdown state: MCU 'mcu' shutdown");
        assert_eq!(log.messages.len(), 1);
        assert_eq!(log.messages[0]["type"], "log");
    }

    #[test]
    fn klippy_api_messages() {
        let mut st = LinkState { way: "adb", ..LinkState::default() };
        st.event(&json!({"up": 1}));
        st.api(&json!({"id": 1, "result": {"eventtime": 1.0, "status": {"webhooks": {"state": "startup"}}}}));
        st.api(&json!({"st": 1, "params": {"eventtime": 2.0, "status": {"webhooks": {"state": "ready"}, "print_stats": {"state": "standby"}}}}));
        st.api(&json!({"gc": 1, "params": {"response": "// Klipper state: Ready"}}));
        st.api(&json!({"id": 2, "result": {}}));
        st.api(&json!({"id": 1, "error": {"error": "not ready"}}));
        assert!(st.started && st.up);
        assert_eq!(st.status["webhooks"]["state"], "ready");
        assert_eq!(st.status["print_stats"]["state"], "standby");
        assert_eq!(st.messages.len(), 1);
        assert_eq!(st.messages[0]["message"], "// Klipper state: Ready");
        // a "down" while the log is followed is not a line of the log
        let mut log = LinkState { way: "log", ..LinkState::default() };
        log.event(&json!({"down": "no socket"}));
        assert!(log.started && log.messages.is_empty());
    }

    #[test]
    fn klippy_socket_from_its_command_line() {
        // OpenCreator's (the Creator 5), Creality's, a printer_data's, and processes that are not klippy
        let out = b"/usr/data/python-hf/bin/python3\0/usr/data/opencreator/klipper/klippy/klippy.py\0/usr/data/opencreator/klipper/config/printer.cfg\0-l\0/tmp/x.log\0-a\0/tmp/uds\0\n\
                    /usr/share/klippy-env/bin/python\0/usr/share/klipper/klippy/klippy.py\0/usr/data/printer_data/config/printer.cfg\0--api-server=/tmp/klippy_uds\0\n\
                    python\0-m\0klippy\0cfg\0--api-server\0/home/pi/printer_data/comms/klippy.sock\0\n\
                    /bin/sh\0-c\0tail -a /tmp/other\0\n\
                    /usr/bin/python3\0klippy.py\0-a\0relative.sock\0\n";
        assert_eq!(sockets_in_cmdlines(out), vec!["/tmp/uds", "/tmp/klippy_uds", "/home/pi/printer_data/comms/klippy.sock"]);
        assert!(sockets_in_cmdlines(b"").is_empty());
        assert!(log_follow_cmd().contains("/usr/data/opencreator/klipper/logs/printer.log"));
        assert!(log_follow_cmd().contains("/oem/klippylogs/klippy.log"));
    }

    #[test]
    fn waiting() {
        // a printer that does not exist: an error, not a wait
        assert!(wait("no-such-printer-here", Want::Off, Waiting::default(), &mut |_| {}).is_err());
        let fast = Duration::from_millis(5);
        // Klipper shut down for a moment while starting, then ready: reached
        let mut seq = vec![seen("startup", "standby"), seen("shutdown", "standby"), seen("ready", "standby")].into_iter();
        let mut changes = 0;
        let o = wait_with(&mut || Ok(seq.next().unwrap()), Waiting { timeout: Duration::from_secs(5), grace: Duration::from_secs(5) }, &mut |_| changes += 1, &mut |s| judge(Want::Ready, s), fast).unwrap();
        assert_eq!((o.code(), changes), (0, 3));
        // shut down for good: failed once the grace is over
        let o = wait_with(&mut || Ok(seen("shutdown", "error")), Waiting { timeout: Duration::from_secs(5), grace: Duration::from_millis(30) }, &mut |_| {}, &mut |s| judge(Want::Ready, s), fast).unwrap();
        assert_eq!(o.code(), 2);
        // never there: timed out
        let o = wait_with(&mut || Ok(seen("ready", "printing")), Waiting { timeout: Duration::from_millis(30), grace: Duration::from_secs(1) }, &mut |_| {}, &mut |s| judge(Want::PrintDone, s), fast).unwrap();
        assert_eq!(o.code(), 1);
    }
}
