//! The printers' sounds: what their buzzers do, read from the emulators' notes, and made into
//! samples for this computer's sound card.
//!
//! The emulators make no sound. Where a printer has a buzzer - on a pin of a controller chip
//! that Klipper drives (the SV08's beeper), on a pin or a PWM channel of its Linux board (the
//! Nebula Pad's, the Allwinner printers') - its emulator writes each change of what the buzzer
//! does into `sound-<process id>.log` in the printer's run directory
//! (qemu/hw/misc/scribbler_sound.h), one line a change:
//!
//! ```text
//! <wall ms> <machine ms> <buzzer> <hz> <duty %>
//! ```
//!
//! wall: this computer's clock (ms since 1970) when it happened; machine: the emulator's own
//! time; hz 0: silent. `Log` reads them as they come, `tones` pairs them into tones (for
//! `scribbler sound ID` and for tests on a computer with no sound card), and `Mixer` makes the
//! samples: every printer that was added, each with its own switch and volume, mixed into one
//! stream that the launcher's window hands to the sound card (gui/sound.h).
//!
//! Time: a tone is played at its real pitch (the frequency the firmware set, in the machine's
//! time) for as long as it lasted on this computer's clock. A printer that runs slower than a
//! real one for a while beeps longer, not lower: the sound stays in step with what its screen
//! and the picture show. Everything is played `DELAY_MS` late, so that a change read a little
//! late still starts and ends on time against the others; a change that comes later than that
//! moves the ones after it on the same buzzer by as much, so a short beep keeps its length.
//!
//! The wave: a pulse wave of the buzzer's duty with its edges smoothed (PolyBLEP) and a gentle
//! low-pass, so a 2 to 4 kHz square is not as harsh as the bare one; 4 ms of fade in and out
//! against clicks; quiet (a fifth of full scale at volume 1).

use std::collections::{BTreeMap, VecDeque};
use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};

/// How late everything is played, ms.
pub const DELAY_MS: f64 = 80.0;
/// A buzzer that has been sounding this long with no news is taken to have been cut off (its
/// emulator ended in the middle of a tone), ms.
pub const STUCK_MS: f64 = 60_000.0;
const FADE_MS: f32 = 4.0;
const FULL: f32 = 0.2;

/// One change of one buzzer.
#[derive(Clone, Debug, PartialEq)]
pub struct Event {
    pub wall_ms: f64,
    pub machine_ms: f64,
    pub source: String,
    /// 0: silent
    pub hz: u32,
    pub duty: u32,
    /// a buzzer used as a DAC: a block of its samples, the first at this event's time (hz and duty 0)
    pub pcm: Option<Pcm>,
}

/// Samples of a buzzer driven as a DAC (a PWM above hearing whose duty is the sound: the Creator 5's
/// melodies): each a byte, its mean level over the sample's time (0 low, 255 high). A line of the
/// notes: `<wall ms> <machine ms> <buzzer> pcm <rate> <samples in base64>`.
#[derive(Clone, Debug, PartialEq)]
pub struct Pcm {
    pub rate: u32,
    pub samples: Vec<u8>,
}

impl Pcm {
    /// how long the samples last, ms
    pub fn ms(&self) -> f64 {
        self.samples.len() as f64 * 1000.0 / self.rate as f64
    }
}

fn unbase64(text: &str) -> Option<Vec<u8>> {
    let mut out = Vec::with_capacity(text.len() * 3 / 4);
    let (mut acc, mut bits) = (0u32, 0);
    for c in text.bytes().filter(|c| *c != b'=') {
        let v = match c {
            b'A'..=b'Z' => c - b'A',
            b'a'..=b'z' => c - b'a' + 26,
            b'0'..=b'9' => c - b'0' + 52,
            b'+' => 62,
            b'/' => 63,
            _ => return None,
        } as u32;
        acc = (acc << 6 | v) & 0xffff;
        bits += 6;
        if bits >= 8 {
            bits -= 8;
            out.push((acc >> bits) as u8);
        }
    }
    Some(out)
}

pub fn parse_line(line: &str) -> Option<Event> {
    let mut w = line.split_whitespace();
    let (wall_ms, machine_ms, source) = (w.next()?.parse().ok()?, w.next()?.parse().ok()?, w.next()?.to_string());
    let what = w.next()?;
    let e = if what == "pcm" {
        let rate: u32 = w.next()?.parse().ok()?;
        let samples = unbase64(w.next()?)?;
        if !(4000..=96_000).contains(&rate) || samples.is_empty() {
            return None;
        }
        Event { wall_ms, machine_ms, source, hz: 0, duty: 0, pcm: Some(Pcm { rate, samples }) }
    } else {
        Event { wall_ms, machine_ms, source, hz: what.parse().ok()?, duty: w.next()?.parse().ok()?, pcm: None }
    };
    (e.hz <= 20_000 && e.duty <= 100 && e.wall_ms.is_finite() && e.machine_ms.is_finite()).then_some(e)
}

/// The sound notes of one printer's emulators, read as they grow.
pub struct Log {
    dir: PathBuf,
    files: BTreeMap<PathBuf, (u64, Vec<u8>)>,
    polls: u32,
    from_end: bool,
}

impl Log {
    /// from_end: only what is written from now on (a player); else all of it (a list).
    pub fn new(dir: &Path, from_end: bool) -> Log {
        let mut l = Log { dir: dir.to_path_buf(), files: BTreeMap::new(), polls: 0, from_end };
        l.scan(from_end);
        l
    }

    fn scan(&mut self, at_end: bool) {
        let Ok(rd) = std::fs::read_dir(&self.dir) else { return };
        for e in rd.flatten() {
            let name = e.file_name().to_string_lossy().to_string();
            if name.starts_with("sound-") && name.ends_with(".log") && !self.files.contains_key(&e.path()) {
                let at = if at_end { e.metadata().map(|m| m.len()).unwrap_or(0) } else { 0 };
                self.files.insert(e.path(), (at, Vec::new()));
            }
        }
    }

    /// The changes written since the last call, in the order of this computer's clock.
    pub fn poll(&mut self) -> Vec<Event> {
        // a file that appears later is a new emulator's: all of it is new
        if self.polls % 25 == 0 && (self.polls > 0 || !self.from_end) {
            self.scan(false);
        }
        self.polls = self.polls.wrapping_add(1);
        let mut out = Vec::new();
        for (path, (at, rest)) in self.files.iter_mut() {
            let Ok(mut f) = File::open(path) else { continue };
            let len = f.metadata().map(|m| m.len()).unwrap_or(0);
            if len < *at {
                *at = 0; // made anew
                rest.clear();
            }
            if len == *at || f.seek(SeekFrom::Start(*at)).is_err() {
                continue;
            }
            let mut buf = Vec::new();
            if f.take(1 << 20).read_to_end(&mut buf).is_err() {
                continue;
            }
            *at += buf.len() as u64;
            rest.extend_from_slice(&buf);
            while let Some(nl) = rest.iter().position(|b| *b == b'\n') {
                let line: Vec<u8> = rest.drain(..=nl).collect();
                if let Some(e) = std::str::from_utf8(&line).ok().and_then(parse_line) {
                    out.push(e);
                }
            }
        }
        out.sort_by(|a, b| a.wall_ms.total_cmp(&b.wall_ms));
        out
    }
}

/// A tone: a buzzer sounding at one pitch from a start to an end.
#[derive(Clone, Debug, PartialEq)]
pub struct Tone {
    pub source: String,
    pub hz: u32,
    pub duty: u32,
    /// when it began, in the machine's time and on this computer's clock
    pub machine_ms: f64,
    pub wall_ms: f64,
    /// how long it lasted in the machine's time and here; None: it still sounds
    pub ms: Option<f64>,
    pub here_ms: Option<f64>,
    /// a run of a DAC's samples instead (hz and duty 0): all of them, one after the other
    pub pcm: Option<Pcm>,
}

/// Blocks of samples less than this far apart (machine time, ms) are one run.
const RUN_GAP_MS: f64 = 30.0;

/// The tones that a list of changes makes (in the order they began). A DAC's blocks of samples
/// make one tone a run, done at a gap.
pub fn tones(events: &[Event]) -> Vec<Tone> {
    let mut out: Vec<Tone> = Vec::new();
    let mut open: BTreeMap<String, usize> = BTreeMap::new();
    let mut runs: BTreeMap<String, usize> = BTreeMap::new();
    let close = |t: &mut Tone| {
        let len = t.pcm.as_ref().map_or(0.0, Pcm::ms);
        t.ms = Some(len);
        t.here_ms = Some(len);
    };
    for e in events {
        if let Some(p) = &e.pcm {
            if let Some(&i) = runs.get(&e.source) {
                let t = &mut out[i];
                let run = t.pcm.as_mut().unwrap();
                let gap = e.machine_ms - (t.machine_ms + run.ms());
                if gap < RUN_GAP_MS && run.rate == p.rate {
                    // (a short gap holds the level, an overlap is cut)
                    let hold = *run.samples.last().unwrap_or(&128);
                    let at = ((e.machine_ms - t.machine_ms) * run.rate as f64 / 1000.0).round().max(0.0) as usize;
                    run.samples.resize(at, hold);
                    run.samples.extend_from_slice(&p.samples);
                    continue;
                }
                close(t);
                runs.remove(&e.source);
            }
            runs.insert(e.source.clone(), out.len());
            out.push(Tone { source: e.source.clone(), hz: 0, duty: 0, machine_ms: e.machine_ms, wall_ms: e.wall_ms, ms: None, here_ms: None,
                            pcm: Some(p.clone()) });
            continue;
        }
        if let Some(i) = open.remove(&e.source) {
            out[i].ms = Some(e.machine_ms - out[i].machine_ms);
            out[i].here_ms = Some(e.wall_ms - out[i].wall_ms);
        }
        if e.hz > 0 {
            open.insert(e.source.clone(), out.len());
            out.push(Tone { source: e.source.clone(), hz: e.hz, duty: e.duty, machine_ms: e.machine_ms, wall_ms: e.wall_ms, ms: None, here_ms: None,
                            pcm: None });
        }
    }
    // (a run at the end may go on: its ms are not said yet, its samples are all there are so far)
    out
}

/// All the tones a printer has made since it was switched on (its run directory's notes).
pub fn tones_of(run_dir: &Path) -> Vec<Tone> {
    tones(&Log::new(run_dir, false).poll())
}

/// A line for a person: "12.345 s  beeper  2400 Hz  100 %  10.0 ms"; a DAC's run:
/// "12.345 s  buzzer   samples, 16000 a second  1520.0 ms".
pub fn tone_line(t: &Tone) -> String {
    if let Some(p) = &t.pcm {
        let so_far = if t.ms.is_some() { "" } else { " so far" };
        return format!("{:10.3} s  {:<8} samples, {} a second  {:.1} ms{so_far}", t.machine_ms / 1e3, t.source, p.rate, p.ms());
    }
    let len = match (t.ms, t.here_ms) {
        (Some(ms), Some(here)) if (here - ms).abs() > ms.max(1.0) * 0.2 + 2.0 => format!("{ms:.1} ms ({here:.1} ms here)"),
        (Some(ms), _) => format!("{ms:.1} ms"),
        _ => "sounding".to_string(),
    };
    format!("{:10.3} s  {:<8} {:5} Hz  {:3} %  {len}", t.machine_ms / 1e3, t.source, t.hz, t.duty)
}

/// What `status` says of a printer's sounds: how many tones, and the last one.
pub fn summary(run_dir: &Path) -> Option<serde_json::Value> {
    let t = tones_of(run_dir);
    let last = t.last()?;
    let mut v = serde_json::json!({"tones": t.len(), "last": {"source": last.source, "hz": last.hz, "duty": last.duty,
                                                              "at_ms": last.machine_ms, "ms": last.ms}});
    if let Some(p) = &last.pcm {
        // a DAC's run: its samples a second and how long they last
        v["last"]["samples"] = serde_json::json!(p.rate);
        v["last"]["ms"] = serde_json::json!(p.ms());
    }
    Some(v)
}

/// One buzzer being played.
#[derive(Default)]
struct Voice {
    /// changes to come: (when on the player's clock, hz, duty)
    queue: VecDeque<(f64, u32, u32)>,
    hz: u32,
    /// the pitch being played: kept while a tone fades out after its buzzer went silent
    pitch: f32,
    duty: f32,
    phase: f32,
    gain: f32,
    low: f32,
    /// how much later than DELAY_MS this buzzer's changes are played, after one came too late
    late: f64,
    last_at: f64,
    since: f64,
}

/// PolyBLEP: what smooths a step of a wave at phase t (0..1), dt a sample's share of the wave.
fn blep(t: f32, dt: f32) -> f32 {
    if t < dt {
        let x = t / dt;
        2.0 * x - x * x - 1.0
    } else if t > 1.0 - dt {
        let x = (t - 1.0) / dt;
        x * x + 2.0 * x + 1.0
    } else {
        0.0
    }
}

impl Voice {
    fn add(&mut self, e: &Event, cursor: f64) {
        if self.queue.is_empty() && self.hz == 0 {
            self.late = 0.0;
        }
        let mut at = (e.wall_ms + DELAY_MS + self.late).max(self.last_at);
        if at < cursor {
            self.late += cursor - at;
            at = cursor;
        }
        self.last_at = at;
        self.queue.push_back((at, e.hz, e.duty));
    }

    fn silent(&self) -> bool {
        self.queue.is_empty() && self.hz == 0 && self.gain <= 0.0
    }

    /// Adds this buzzer's samples from `from` (ms) on to `out`, at `rate` samples a second.
    fn render(&mut self, from: f64, rate: f32, level: f32, out: &mut [f32]) {
        let step = 1.0 / (rate * FADE_MS / 1000.0);
        let ms = 1000.0 / rate as f64;
        // the low-pass: one pole at 5 kHz
        let k = 1.0 - (-2.0 * std::f32::consts::PI * 5000.0 / rate).exp();
        for (i, o) in out.iter_mut().enumerate() {
            let t = from + i as f64 * ms;
            while self.queue.front().is_some_and(|q| q.0 <= t) {
                let (at, hz, duty) = self.queue.pop_front().unwrap();
                // a new pitch goes on from where the wave is; silence lets the tone fade
                if hz > 0 {
                    if self.hz == 0 {
                        self.since = at;
                    }
                    // (an active buzzer, told with duty 100, is given an even wave)
                    self.duty = if duty >= 100 { 0.5 } else { (duty as f32 / 100.0).clamp(0.05, 0.95) };
                    self.pitch = hz as f32;
                }
                self.hz = hz;
            }
            if self.hz > 0 && t - self.since > STUCK_MS {
                self.hz = 0;
                self.queue.clear();
            }
            let want = if self.hz > 0 { 1.0 } else { 0.0 };
            if self.gain < want {
                self.gain = (self.gain + step).min(1.0);
            } else if self.gain > want {
                self.gain = (self.gain - step).max(0.0);
            }
            if self.gain <= 0.0 {
                self.low = 0.0;
                continue;
            }
            let dt = (self.pitch / rate).min(0.45);
            let mut v = if self.phase < self.duty { 1.0 } else { -1.0 };
            v += blep(self.phase, dt);
            v -= blep((self.phase - self.duty).rem_euclid(1.0), dt);
            v -= 2.0 * self.duty - 1.0; // no steady part
            self.phase += dt;
            if self.phase >= 1.0 {
                self.phase -= 1.0;
            }
            self.low += k * (v - self.low);
            *o += self.low * self.gain * level * FULL;
        }
    }
}

/// A buzzer used as a DAC, being played: its blocks of samples one after the other.
#[derive(Default)]
struct Stream {
    /// blocks to come: (when its first sample is played on the player's clock, samples a second, samples)
    queue: VecDeque<(f64, u32, Vec<u8>)>,
    /// how much later than DELAY_MS they are played, after one came too late
    late: f64,
    /// where the last block queued ends on the player's clock
    end: f64,
    gain: f32,
    /// the sample being played (-1..1), the level it stands around (taken off: a level held makes no
    /// sound), and the low-pass
    now: f32,
    mean: f32,
    low: f32,
    /// the last block played and where it ended: while the next is late (a printer that runs slower
    /// than this computer makes its samples slower than they are played), it is played again, for
    /// HOLD_MS at most - the sound goes on at its pitch, longer, as a tone does
    last: (u32, Vec<u8>),
    last_end: f64,
}

/// How long a stream's last block is played again while the next is late, ms.
const HOLD_MS: f64 = 150.0;

impl Stream {
    /// whether nothing is queued or being played (or played again while the next block is late)
    fn idle(&self, cursor: f64) -> bool {
        self.queue.is_empty() && self.end + HOLD_MS < cursor
    }

    fn add(&mut self, e: &Event, p: &Pcm, cursor: f64) {
        if self.idle(cursor) {
            self.late = 0.0;
        }
        let mut at = e.wall_ms + DELAY_MS + self.late;
        // the next block of a run goes right after the one before: its time here is only near it
        if (at - self.end).abs() < RUN_GAP_MS || at < self.end {
            at = self.end;
        }
        if at < cursor {
            self.late += cursor - at;
            at = cursor;
        }
        self.end = at + p.ms();
        self.queue.push_back((at, p.rate, p.samples.clone()));
    }

    fn silent(&self) -> bool {
        self.queue.is_empty() && self.gain <= 0.0
    }

    /// Adds the samples from `from` (ms) on to `out`, at `rate` a second.
    fn render(&mut self, from: f64, rate: f32, level: f32, out: &mut [f32]) {
        let step = 1.0 / (rate * FADE_MS / 1000.0);
        let ms = 1000.0 / rate as f64;
        let low = 1.0 - (-2.0 * std::f32::consts::PI * 5000.0 / rate).exp();
        let mean = 1.0 - (-2.0 * std::f32::consts::PI * 20.0 / rate).exp();
        for (i, o) in out.iter_mut().enumerate() {
            let t = from + i as f64 * ms;
            while self.queue.front().is_some_and(|(at, r, s)| t >= at + s.len() as f64 * 1000.0 / *r as f64) {
                let (at, r, s) = self.queue.pop_front().unwrap();
                self.last_end = at + s.len() as f64 * 1000.0 / r as f64;
                self.last = (r, s);
            }
            // the block that has t, or the last one again while the next is late
            let (x, s) = match self.queue.front() {
                Some((at, r, s)) if t >= *at => ((t - at) * *r as f64 / 1000.0, Some(s)),
                _ if !self.last.1.is_empty() && t < self.last_end + HOLD_MS => {
                    let (r, s) = (self.last.0, &self.last.1);
                    (((t - self.last_end) * r as f64 / 1000.0).rem_euclid(s.len() as f64), Some(s))
                }
                _ => (0.0, None),
            };
            let mut have = false;
            if let Some(s) = s {
                // between two samples, the line between them
                let k = (x as usize).min(s.len() - 1);
                let (a, b) = (s[k] as f32, *s.get(k + 1).unwrap_or(&s[k]) as f32);
                let v = (a + (b - a) * (x - k as f64) as f32) / 127.5 - 1.0;
                if self.gain <= 0.0 {
                    self.mean = v;      // (a stream that begins at some level does not thump)
                }
                self.now = v;
                have = true;
            }
            let want = if have { 1.0 } else { 0.0 };
            if self.gain < want {
                self.gain = (self.gain + step).min(1.0);
            } else if self.gain > want {
                self.gain = (self.gain - step).max(0.0);
            }
            if self.gain <= 0.0 {
                self.low = 0.0;
                continue;
            }
            self.mean += mean * (self.now - self.mean);
            self.low += low * (self.now - self.mean - self.low);
            *o += self.low * self.gain * level * FULL * 2.0;
        }
    }
}

/// One printer's sounds in the mix.
struct Player {
    log: Log,
    voices: BTreeMap<String, Voice>,
    streams: BTreeMap<String, Stream>,
    on: bool,
    volume: f32,
    /// changes read, tones begun: for whoever asks whether anything was heard
    events: u64,
    tones: u64,
}

/// Every printer's sounds, mixed into one stream of samples.
#[derive(Default)]
pub struct Mixer {
    players: BTreeMap<String, Player>,
    /// the player's clock: the time (ms, this computer's) of the next sample to make
    cursor: Option<f64>,
    polled: f64,
}

impl Mixer {
    pub fn new() -> Mixer {
        Mixer::default()
    }

    /// Takes a printer into the mix, from what its emulators write from now on.
    pub fn add(&mut self, id: &str, run_dir: &Path, on: bool, volume: f32) {
        self.players.insert(id.to_string(), Player { log: Log::new(run_dir, true), voices: BTreeMap::new(), streams: BTreeMap::new(), on,
                                                     volume: volume.clamp(0.0, 1.0), events: 0, tones: 0 });
    }

    pub fn remove(&mut self, id: &str) {
        self.players.remove(id);
    }

    /// A printer's switch and volume (0..1). Off: its changes are still followed, so switching it
    /// on in the middle of a tone lets the rest of that tone be heard.
    pub fn set(&mut self, id: &str, on: bool, volume: f32) {
        if let Some(p) = self.players.get_mut(id) {
            p.on = on;
            p.volume = volume.clamp(0.0, 1.0);
        }
    }

    /// (changes read, tones begun, a buzzer sounds now) of a printer in the mix.
    pub fn heard(&self, id: &str) -> (u64, u64, bool) {
        let cursor = self.cursor.unwrap_or(f64::MIN);
        self.players.get(id).map(|p| (p.events, p.tones, p.voices.values().any(|v| v.hz > 0) || p.streams.values().any(|s| !s.idle(cursor))))
            .unwrap_or((0, 0, false))
    }

    /// Changes given by hand (a test; a printer's notes read by someone else).
    pub fn feed(&mut self, id: &str, events: &[Event]) {
        let cursor = self.cursor.unwrap_or(f64::MIN);
        if let Some(p) = self.players.get_mut(id) {
            for e in events {
                p.events += 1;
                if let Some(pcm) = &e.pcm {
                    if p.streams.get(&e.source).map_or(true, |s| s.idle(cursor)) {
                        p.tones += 1;
                    }
                    let s = p.streams.entry(e.source.clone()).or_default();
                    s.add(e, pcm, cursor);
                    continue;
                }
                let v = p.voices.entry(e.source.clone()).or_default();
                if e.hz > 0 && v.queue.back().map(|q| q.1).unwrap_or(v.hz) == 0 {
                    p.tones += 1;
                }
                v.add(e, cursor);
            }
        }
    }

    /// The next samples (one channel, -1..1), `rate` a second, for the time from where the last
    /// call ended; `now_ms`: this computer's clock. Returns whether anything sounds in them.
    pub fn render(&mut self, now_ms: f64, rate: u32, out: &mut [f32]) -> bool {
        out.fill(0.0);
        // the player's clock follows the sound card's; where that stood still or ran away, it starts anew
        let cursor = match self.cursor {
            Some(c) if c > now_ms - 500.0 && c < now_ms + 1000.0 => c,
            _ => now_ms,
        };
        self.cursor = Some(cursor);
        if (now_ms - self.polled).abs() >= 15.0 {
            self.polled = now_ms;
            let ids: Vec<String> = self.players.keys().cloned().collect();
            for id in ids {
                let events = self.players.get_mut(&id).map(|p| p.log.poll()).unwrap_or_default();
                // (what is older than a few seconds was not waited for: a note read late, as after this computer slept)
                let fresh: Vec<Event> = events.into_iter().filter(|e| (e.hz == 0 && e.pcm.is_none()) || e.wall_ms > now_ms - 5000.0).collect();
                self.feed(&id, &fresh);
            }
        }
        let mut any = false;
        for p in self.players.values_mut() {
            let level = if p.on { p.volume } else { 0.0 };
            for v in p.voices.values_mut() {
                if !v.silent() {
                    v.render(cursor, rate as f32, level, out);
                    any |= level > 0.0;
                }
            }
            p.voices.retain(|_, v| !v.silent());
            for s in p.streams.values_mut() {
                if !s.silent() {
                    s.render(cursor, rate as f32, level, out);
                    any |= level > 0.0;
                }
            }
            p.streams.retain(|_, s| !s.silent() || s.end >= cursor);
        }
        self.cursor = Some(cursor + out.len() as f64 * 1000.0 / rate as f64);
        if any {
            // several buzzers at once must not clip: beyond half of full scale the sum is bent
            for o in out.iter_mut() {
                let a = o.abs();
                if a > 0.5 {
                    *o = o.signum() * (0.5 + 0.5 * ((a - 0.5) / 0.5).tanh());
                }
            }
        }
        any
    }
}

/// The tones as a sound file (WAV, one channel, 16 bits): for listening to, or looking at, what a
/// printer played on a computer with no sound card. The silence between tones is cut to
/// `gap_ms` at most.
pub fn wav(tones: &[Tone], rate: u32, gap_ms: f64) -> Vec<u8> {
    let mut mixer = Mixer::new();
    mixer.add("p", Path::new(""), true, 1.0);
    let mut events = Vec::new();
    let (mut at, mut last_end) = (0.0, None::<f64>);
    for t in tones {
        // (a DAC's run: as long as its samples, all of them at once)
        let here = match &t.pcm {
            Some(p) => p.ms().min(600_000.0),
            None => t.here_ms.or(t.ms).unwrap_or(1000.0).clamp(0.0, 30_000.0),
        };
        if let Some(end) = last_end {
            at += (t.wall_ms - end).clamp(0.0, gap_ms);
        }
        if let Some(p) = &t.pcm {
            // (and a block at its last level after it, as the emulator ends one: the stream is over, nothing held)
            let rest = Pcm { rate: p.rate, samples: vec![*p.samples.last().unwrap_or(&128); p.rate as usize / 50] };
            events.push(Event { wall_ms: at, machine_ms: t.machine_ms, source: t.source.clone(), hz: 0, duty: 0, pcm: Some(p.clone()) });
            events.push(Event { wall_ms: at + here, machine_ms: t.machine_ms + here, source: t.source.clone(), hz: 0, duty: 0, pcm: Some(rest) });
        } else {
            events.push(Event { wall_ms: at, machine_ms: t.machine_ms, source: t.source.clone(), hz: t.hz, duty: t.duty, pcm: None });
            events.push(Event { wall_ms: at + here, machine_ms: t.machine_ms + here, source: t.source.clone(), hz: 0, duty: 0, pcm: None });
        }
        at += here;
        last_end = Some(t.wall_ms + here);
    }
    events.sort_by(|a, b| a.wall_ms.total_cmp(&b.wall_ms));
    let total = ((at + DELAY_MS + 100.0) * rate as f64 / 1000.0) as usize;
    let mut samples = vec![0f32; total];
    mixer.cursor = Some(0.0);
    mixer.polled = 0.0;
    mixer.feed("p", &events);
    // (in pieces, the clock given as the piece's own time: nothing is read from any file)
    let mut done = 0;
    while done < total {
        let n = (total - done).min(rate as usize / 50);
        let now = done as f64 * 1000.0 / rate as f64;
        mixer.polled = now;
        mixer.render(now, rate, &mut samples[done..done + n]);
        done += n;
    }
    let mut out = Vec::with_capacity(44 + total * 2);
    let bytes = (total * 2) as u32;
    out.extend_from_slice(b"RIFF");
    out.extend_from_slice(&(36 + bytes).to_le_bytes());
    out.extend_from_slice(b"WAVEfmt ");
    out.extend_from_slice(&16u32.to_le_bytes());
    out.extend_from_slice(&1u16.to_le_bytes());
    out.extend_from_slice(&1u16.to_le_bytes());
    out.extend_from_slice(&rate.to_le_bytes());
    out.extend_from_slice(&(rate * 2).to_le_bytes());
    out.extend_from_slice(&2u16.to_le_bytes());
    out.extend_from_slice(&16u16.to_le_bytes());
    out.extend_from_slice(b"data");
    out.extend_from_slice(&bytes.to_le_bytes());
    for s in samples {
        out.extend_from_slice(&((s.clamp(-1.0, 1.0) * 32767.0) as i16).to_le_bytes());
    }
    out
}

/// The setting "sound" of a printer: on, off, or not said (None: the launcher's own default).
pub fn setting(settings: &serde_json::Value) -> Option<bool> {
    match settings["sound"].as_str() {
        Some("on") => Some(true),
        Some("off") => Some(false),
        _ => settings["sound"].as_bool(),
    }
}

/// "sound_volume": 0..100, or not said.
pub fn volume_setting(settings: &serde_json::Value) -> Option<u32> {
    settings["sound_volume"].as_u64().or_else(|| settings["sound_volume"].as_str().and_then(|s| s.parse().ok())).map(|v| v.min(100) as u32)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ev(wall: f64, source: &str, hz: u32, duty: u32) -> Event {
        Event { wall_ms: wall, machine_ms: wall - 1000.0, source: source.into(), hz, duty, pcm: None }
    }

    /// A DAC's block: a square wave of `hz` (samples at 16000 a second), `ms` long, as its line.
    fn pcm_line(wall: f64, hz: f64, ms: f64) -> String {
        let n = (ms * 16.0) as usize;
        let s: Vec<u8> = (0..n).map(|i| if (i as f64 * hz / 16000.0).fract() < 0.5 { 200 } else { 56 }).collect();
        const B: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        let mut b64 = String::new();
        for c in s.chunks(3) {
            let v = (c[0] as u32) << 16 | (*c.get(1).unwrap_or(&0) as u32) << 8 | *c.get(2).unwrap_or(&0) as u32;
            for k in 0..4 {
                b64.push(if k <= c.len() { B[(v >> (18 - 6 * k) & 63) as usize] as char } else { '=' });
            }
        }
        format!("{wall:.3} {:.3} buzzer pcm 16000 {b64}", wall - 1000.0)
    }

    #[test]
    fn a_dac_is_samples() {
        // the line: its samples back; an older kind of line beside it is still a tone
        let e = parse_line(&pcm_line(5000.0, 1000.0, 20.0)).unwrap();
        let p = e.pcm.clone().unwrap();
        assert_eq!((e.hz, e.duty, p.rate, p.samples.len()), (0, 0, 16000, 320));
        assert_eq!(&p.samples[..10], &[200, 200, 200, 200, 200, 200, 200, 200, 56, 56]);
        assert_eq!(parse_line("1 1 buzzer pcm 16000 #$%"), None);
        assert_eq!(parse_line("1 1 buzzer pcm 100 AAAA"), None);
        // blocks 20 ms apart are one run; a second's gap begins another
        let mut events: Vec<Event> = (0..5).map(|i| parse_line(&pcm_line(5000.0 + 20.0 * i as f64, 1000.0, 20.0)).unwrap()).collect();
        events.push(parse_line(&pcm_line(7000.0, 500.0, 20.0)).unwrap());
        let t = tones(&events);
        assert_eq!(t.len(), 2);
        assert_eq!((t[0].pcm.as_ref().unwrap().samples.len(), t[0].ms), (1600, Some(100.0)));
        assert_eq!(t[1].ms, None, "the last run may go on");
        assert!(tone_line(&t[0]).contains("samples, 16000 a second  100.0 ms"));
        assert!(tone_line(&t[1]).ends_with("20.0 ms so far"));
        // played: 1 kHz for 100 ms, in step, quiet otherwise
        let rate = 48000;
        let mut m = Mixer::new();
        m.add("a", Path::new("/nonexistent"), true, 1.0);
        play(&mut m, 5000.0, 20.0, rate);
        m.feed("a", &events[..5]);
        // (a stream ends with a block at one level: the emulator stops after one)
        let mut quiet = parse_line(&pcm_line(5100.0, 1000.0, 20.0)).unwrap();
        quiet.pcm.as_mut().unwrap().samples.fill(128);
        m.feed("a", &[quiet]);
        assert_eq!(m.heard("a"), (6, 1, true));
        let s = play(&mut m, 5020.0, 300.0, rate);
        let at = |ms: f64| ((ms - 20.0) * rate as f64 / 1000.0) as usize;
        assert!(s[..at(DELAY_MS - 1.0)].iter().all(|v| *v == 0.0));
        let (n, peak) = crossings(&s[at(DELAY_MS + 10.0)..at(DELAY_MS + 90.0)]);
        assert!((78..=82).contains(&n), "{n} waves in 80 ms of 1 kHz");
        assert!(peak > 0.05 && peak <= 0.3, "peak {peak}");
        // (after it the level it stood around settles: nothing to hear)
        assert!(s[at(DELAY_MS + 100.0 + FADE_MS as f64 + 2.0)..].iter().all(|v| v.abs() < 0.01));
        assert!(s[at(DELAY_MS + 140.0)..].iter().all(|v| v.abs() < 1e-3));
        // a printer that makes its samples slower than real time (20 ms of them every 30 ms here):
        // no silences between the blocks, the pitch kept, the sound longer
        let mut m = Mixer::new();
        m.add("a", Path::new("/nonexistent"), true, 1.0);
        let mut s = Vec::new();
        for i in 0..20 {
            let wall = 10_000.0 + 30.0 * i as f64;
            let mut e = parse_line(&pcm_line(wall, 1000.0, 20.0)).unwrap();
            e.machine_ms = 9000.0 + 20.0 * i as f64;
            m.feed("a", &[e]);
            s.extend(play(&mut m, wall, 30.0, rate));
        }
        let mid = &s[at(20.0 + DELAY_MS + 40.0)..at(20.0 + 600.0)];
        let flat = mid.windows(48).filter(|w| w.iter().all(|v| v.abs() < 1e-3)).count();
        assert_eq!(flat, 0, "a silence of a millisecond while the samples came late");
        assert_eq!(m.heard("a").1, 1, "one run, one tone");
        let n = crossings(mid).0 as f64 / (mid.len() as f64 / rate as f64);
        assert!((900.0..1100.0).contains(&n), "{n} waves a second");
        // and as a sound file
        let w = wav(&t[..1], 8000, 250.0);
        let s: Vec<f32> = w[44..].chunks(2).map(|b| i16::from_le_bytes([b[0], b[1]]) as f32 / 32768.0).collect();
        assert!((95..=105).contains(&crossings(&s).0));
    }

    /// How often the samples go from below to above nothing, and the largest of them.
    fn crossings(s: &[f32]) -> (usize, f32) {
        (s.windows(2).filter(|w| w[0] < 0.0 && w[1] >= 0.0).count(), s.iter().fold(0f32, |m, v| m.max(v.abs())))
    }

    #[test]
    fn lines_and_tones() {
        assert_eq!(parse_line("1764760000123.456 15234.120 beeper 2400 100\n"),
                   Some(Event { wall_ms: 1764760000123.456, machine_ms: 15234.12, source: "beeper".into(), hz: 2400, duty: 100, pcm: None }));
        assert_eq!(parse_line("x 1 beeper 2400 100"), None);
        assert_eq!(parse_line("1 1 beeper 2400"), None);
        assert_eq!(parse_line("1 1 beeper 99999 50"), None);
        let t = tones(&[ev(5000.0, "beeper", 2400, 100), ev(5010.0, "beeper", 0, 0), ev(6000.0, "buzzer", 4000, 50), ev(6100.0, "buzzer", 2000, 50),
                        ev(6200.0, "buzzer", 0, 0), ev(7000.0, "beeper", 1000, 50)]);
        assert_eq!(t.len(), 4);
        assert_eq!((t[0].hz, t[0].ms, t[0].machine_ms), (2400, Some(10.0), 4000.0));
        assert_eq!((t[1].hz, t[1].ms, t[2].hz, t[2].ms), (4000, Some(100.0), 2000, Some(100.0)));
        assert_eq!((t[3].hz, t[3].ms), (1000, None));
        assert!(tone_line(&t[0]).contains("beeper") && tone_line(&t[0]).contains("2400 Hz") && tone_line(&t[0]).ends_with("10.0 ms"));
        assert!(tone_line(&t[3]).ends_with("sounding"));
    }

    #[test]
    fn a_log_is_read_as_it_grows() {
        let dir = std::env::temp_dir().join(format!("scribbler-sound-test-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("sound-11.log"), "100.0 1.0 beeper 2400 100\n110.0 11.0 beeper 0 0\n").unwrap();
        // a list reads all; a player only what comes after it began
        assert_eq!(tones_of(&dir).len(), 1);
        assert_eq!(summary(&dir).unwrap()["last"]["hz"], 2400);
        let mut l = Log::new(&dir, true);
        assert!(l.poll().is_empty());
        let mut f = std::fs::OpenOptions::new().append(true).open(dir.join("sound-11.log")).unwrap();
        use std::io::Write;
        write!(f, "200.0 101.0 beeper 2400 100\n210.0 1").unwrap();
        assert_eq!(l.poll().len(), 1);
        writeln!(f, "11.0 beeper 0 0").unwrap();
        // another emulator's file appears: found at a later look
        std::fs::write(dir.join("sound-12.log"), "205.0 3.0 buzzer 4000 50\n").unwrap();
        let mut got = l.poll();
        for _ in 0..30 {
            got.extend(l.poll());
        }
        assert_eq!(got.iter().map(|e| (e.source.as_str(), e.hz)).collect::<Vec<_>>(), vec![("beeper", 0), ("buzzer", 4000)]);
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// Renders `ms` from the clock at `from`, in pieces of 20 ms as the window does.
    fn play(m: &mut Mixer, from: f64, ms: f64, rate: u32) -> Vec<f32> {
        let mut all = Vec::new();
        let mut t = from;
        while t < from + ms {
            let mut buf = vec![0f32; rate as usize / 50];
            m.polled = t; // (nothing to read)
            m.render(t, rate, &mut buf);
            all.extend(buf);
            t += 20.0;
        }
        all
    }

    #[test]
    fn a_tone_has_its_pitch_and_length() {
        let rate = 48000;
        let mut m = Mixer::new();
        m.add("a", Path::new("/nonexistent"), true, 1.0);
        let silence = play(&mut m, 10_000.0, 100.0, rate);
        assert_eq!(crossings(&silence), (0, 0.0));
        // 2 kHz for 200 ms, told as it began
        m.feed("a", &[ev(10_100.0, "buzzer", 2000, 50)]);
        m.feed("a", &[ev(10_300.0, "buzzer", 0, 0)]);
        assert_eq!(m.heard("a"), (2, 1, false));
        let s = play(&mut m, 10_100.0, 400.0, rate);
        let (n, peak) = crossings(&s);
        assert!((398..=410).contains(&n), "{n} waves in 200 ms of 2 kHz and the fade after it");
        assert!(peak > 0.1 && peak <= 0.25, "peak {peak}");
        // it starts DELAY_MS after it was told, fades in, and is gone 200 ms later
        let at = |ms: f64| (ms * rate as f64 / 1000.0) as usize;
        assert!(s[..at(DELAY_MS - 1.0)].iter().all(|v| *v == 0.0));
        assert!(s[at(DELAY_MS + 0.2)].abs() < 0.03, "a click at the start");
        assert!(crossings(&s[at(DELAY_MS + 50.0)..at(DELAY_MS + 150.0)]).0 >= 199);
        assert!(s[at(DELAY_MS + 200.0 + FADE_MS as f64 + 2.0)..].iter().all(|v| v.abs() < 1e-3));
        // no steady part, no step between samples as large as a bare square wave's
        let mid = &s[at(DELAY_MS + 50.0)..at(DELAY_MS + 150.0)];
        assert!((mid.iter().sum::<f32>() / mid.len() as f32).abs() < 0.01);
        let jump = mid.windows(2).fold(0f32, |m, w| m.max((w[1] - w[0]).abs()));
        assert!(jump < 0.3 * 2.0 * FULL / 0.2 * 0.5, "largest step {jump}");
    }

    #[test]
    fn a_late_beep_keeps_its_length_and_mute_is_silent() {
        let rate = 48000;
        let mut m = Mixer::new();
        m.add("a", Path::new("/nonexistent"), true, 1.0);
        m.add("b", Path::new("/nonexistent"), false, 1.0);
        play(&mut m, 20_000.0, 20.0, rate);
        // a 10 ms beep at 2.4 kHz that is read 300 ms after it happened: played at once, 10 ms long
        m.feed("a", &[ev(19_700.0, "beeper", 2400, 100), ev(19_710.0, "beeper", 0, 0)]);
        // the other printer is switched off: followed, not heard
        m.feed("b", &[ev(19_990.0, "beeper", 1000, 50), ev(20_500.0, "beeper", 0, 0)]);
        let s = play(&mut m, 20_020.0, 100.0, rate);
        let (n, peak) = crossings(&s);
        assert!((23..=35).contains(&n), "{n} waves in 10 ms of 2.4 kHz and the fade after it");
        assert!(peak > 0.05);
        assert!(s[(0.030 * rate as f64) as usize..].iter().all(|v| v.abs() < 1e-3), "it went on after its 10 ms");
        assert!(m.heard("b").2);
        // switched on in the middle of its tone: the rest is heard, with the first printer's
        m.set("b", true, 0.5);
        let s = play(&mut m, 20_120.0, 100.0, rate);
        assert!((95..=105).contains(&crossings(&s).0));
        m.remove("b");
        assert_eq!(crossings(&play(&mut m, 20_220.0, 100.0, rate)).0, 0);
    }

    #[test]
    fn two_printers_are_mixed_and_a_stuck_buzzer_ends() {
        let rate = 44100;
        let mut m = Mixer::new();
        m.add("a", Path::new("/nonexistent"), true, 1.0);
        m.add("b", Path::new("/nonexistent"), true, 1.0);
        play(&mut m, 0.0, 20.0, rate);
        m.feed("a", &[ev(0.0, "buzzer", 4000, 50)]);
        let one = crossings(&play(&mut m, 20.0, 200.0, rate)).1;
        m.feed("b", &[ev(200.0, "buzzer", 1000, 50), ev(200.0, "second", 3000, 50)]);
        let s = play(&mut m, 220.0, 400.0, rate);
        let three = crossings(&s[s.len() / 2..]).1;
        assert!(three > one * 1.5 && three <= 1.0, "one {one}, three {three}");
        assert_eq!(m.heard("b"), (2, 2, true));
        // nothing more is ever told: after STUCK_MS they are silent
        m.cursor = Some(STUCK_MS + 700.0);
        let s = play(&mut m, STUCK_MS + 700.0, 100.0, rate);
        assert!(s[s.len() / 2..].iter().all(|v| v.abs() < 1e-3));
    }

    #[test]
    fn a_sound_file() {
        let t = tones(&[ev(1000.0, "beeper", 2000, 50), ev(1100.0, "beeper", 0, 0), ev(60_000.0, "beeper", 1000, 50), ev(60_100.0, "beeper", 0, 0)]);
        let w = wav(&t, 8000, 250.0);
        assert_eq!(&w[..4], b"RIFF");
        assert_eq!(u32::from_le_bytes(w[24..28].try_into().unwrap()), 8000);
        let s: Vec<f32> = w[44..].chunks(2).map(|b| i16::from_le_bytes([b[0], b[1]]) as f32 / 32768.0).collect();
        // 100 ms, 250 ms of the minute between them, 100 ms, and the end: about 630 ms
        assert!((s.len() as f64 / 8.0 - 630.0).abs() < 5.0, "{} ms", s.len() / 8);
        let n = crossings(&s).0;
        assert!((298..=314).contains(&n), "{n} waves: 200 of 2 kHz and 100 of 1 kHz, and their fades");
    }

    #[test]
    fn settings() {
        use serde_json::json;
        assert_eq!(setting(&json!({"sound": "off"})), Some(false));
        assert_eq!(setting(&json!({"sound": "on"})), Some(true));
        assert_eq!(setting(&json!({})), None);
        assert_eq!(volume_setting(&json!({"sound_volume": 30})), Some(30));
        assert_eq!(volume_setting(&json!({"sound_volume": "250"})), Some(100));
        assert_eq!(volume_setting(&json!({})), None);
    }
}
