//! FlashForge's Creator 5 and Creator 5 Pro (the board "creator5", image kind `KIND`): a
//! printer is made from its owner's eMMC, not from a firmware file. FlashForge publishes no
//! image or update file to download, so the eMMC comes from a printer:
//!
//! - a folder of `dd` dumps, as made on the printer: `mmcblk0-first8M.img` (the GPT, the SPL and
//!   the rest of the boot area) and `mmcblk0p1.img` ... `mmcblk0p7.img` (kernel, rootfs, kernel2,
//!   rootfs2, ota, usershare, userdata) - put together into one image here (`image_from_dumps`,
//!   what tools/c5-disk.py does), each partition at its place by the GPT, the backup GPT at the
//!   end; a partition without a dump is left as zeros (the printer's start-up makes a fresh ext4
//!   on usershare or userdata when it finds none);
//! - or a whole eMMC image made before (by c5-disk.py, or a printer made here), copied.
//!
//! The four controller chips' firmware (mainBoardGD.hex, eBoard.hex, heaterBoard.hex,
//! levelBoard.hex: model "chips") comes from a folder given at `create` (chips=DIR: OpenCreator's
//! Kalico builds, or FlashForge's own .hex files), else from the image where FlashForge's
//! firmware keeps them (usershare's /PROGRAM/control/<version>/). Klipper's configuration, which
//! the simulated machine is described from, is read out of the image: OpenCreator's
//! (userdata /opencreator/klipper/config) or FlashForge's (usershare /klipper/runConfig).
//!
//! Everything read here is the printer's data and is not trusted: a GPT that does not make
//! sense is refused, sizes are bounded, nothing of it is run on this computer.

use crate::disk;
use anyhow::{anyhow, bail, Context, Result};
use serde_json::Value;
use std::fs::File;
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::Path;

pub const KIND: &str = "flashforge-emmc";

/// The dump of the start of the eMMC that a folder of dumps has.
pub const DUMP_HEAD: &str = "mmcblk0-first8M.img";

const SECTOR: u64 = 512;
/// more than any eMMC: a GPT that says more is not believed
const DISK_MAX: u64 = 1 << 40;
/// the partitions the SPL (and the emulator in its place) needs to start Linux
const NEEDED: [&str; 3] = ["ota", "kernel", "rootfs"];
/// a file of the configuration larger than this is not Klipper's
const CFG_FILE_MAX: u64 = 1 << 20;

/// A folder of a printer's eMMC dumps (it has `DUMP_HEAD`).
pub fn is_dumps(p: &Path) -> bool {
    p.is_dir() && p.join(DUMP_HEAD).is_file()
}

struct Gpt {
    header: Vec<u8>,
    alt_lba: u64,
    count: u32,
    size: u32,
    entries: Vec<u8>,
    /// (number from 1, first sector, last sector, name), in the order of their first sectors
    parts: Vec<(u32, u64, u64, String)>,
}

/// The GPT of the start of a disk (`head`: at least the primary header and its entries).
fn gpt(head: &[u8]) -> Result<Gpt> {
    let s = SECTOR as usize;
    if head.len() < s + 92 || &head[s..s + 8] != b"EFI PART" {
        bail!("no GPT at the start of the eMMC dump: not a dump of a Creator 5's eMMC?");
    }
    let h = &head[s..s + 92];
    let q = |at: usize| u64::from_le_bytes(h[at..at + 8].try_into().unwrap());
    let d = |at: usize| u32::from_le_bytes(h[at..at + 4].try_into().unwrap());
    let (alt_lba, entries_lba, count, size) = (q(32), q(72), d(80), d(84));
    if alt_lba == 0 || alt_lba >= DISK_MAX / SECTOR || size < 128 || size > 4096 || count > 1024 {
        bail!("the GPT's header does not make sense (disk size, entry count or size): not a dump of a Creator 5's eMMC?");
    }
    let from = entries_lba.checked_mul(SECTOR).filter(|f| *f < head.len() as u64).ok_or_else(|| anyhow!("the GPT's partition entries are not in the dump of the eMMC's start"))? as usize;
    let len = count as usize * size as usize;
    if from + len > head.len() {
        bail!("the GPT's partition entries are not in the dump of the eMMC's start");
    }
    let entries = head[from..from + len].to_vec();
    let mut parts = Vec::new();
    for i in 0..count as usize {
        let e = &entries[i * size as usize..(i + 1) * size as usize];
        let first = u64::from_le_bytes(e[32..40].try_into().unwrap());
        let last = u64::from_le_bytes(e[40..48].try_into().unwrap());
        if first == 0 {
            continue;
        }
        if !(first <= last && last < alt_lba) {
            bail!("GPT entry {}: sectors {first} to {last} are not on a disk of {} sectors", i + 1, alt_lba + 1);
        }
        let units: Vec<u16> = e[56..128].chunks(2).map(|c| u16::from_le_bytes([c[0], c[1]])).take_while(|u| *u != 0).collect();
        parts.push((i as u32 + 1, first, last, String::from_utf16_lossy(&units)));
    }
    if parts.is_empty() {
        bail!("the GPT has no partitions");
    }
    parts.sort_by_key(|p| p.1);
    Ok(Gpt { header: h.to_vec(), alt_lba, count, size, entries, parts })
}

/// The backup header (at alt_lba) and where its entries go (just before it).
fn backup_gpt(g: &Gpt) -> (u64, Vec<u8>) {
    let entries_sectors = (g.count as u64 * g.size as u64).div_ceil(SECTOR);
    let entries_lba = g.alt_lba - entries_sectors;
    let mut b = g.header.clone();
    let my_lba = u64::from_le_bytes(b[24..32].try_into().unwrap());
    b[24..32].copy_from_slice(&g.alt_lba.to_le_bytes());
    b[32..40].copy_from_slice(&my_lba.to_le_bytes());
    b[72..80].copy_from_slice(&entries_lba.to_le_bytes());
    b[16..20].copy_from_slice(&[0; 4]);
    let crc = crc32(&b);
    b[16..20].copy_from_slice(&crc.to_le_bytes());
    (entries_lba, b)
}

/// CRC-32 (IEEE, as zlib's crc32 and the GPT's).
fn crc32(data: &[u8]) -> u32 {
    let mut c = 0xffff_ffffu32;
    for &b in data {
        c ^= b as u32;
        for _ in 0..8 {
            c = if c & 1 != 0 { (c >> 1) ^ 0xedb8_8320 } else { c >> 1 };
        }
    }
    !c
}

/// Writes `src` into `out` at `at`, leaving out runs of zeros (holes: `out` was made sparse).
fn copy_into(src: &Path, out: &mut File, at: u64, limit: u64, what: &str) -> Result<u64> {
    let n = std::fs::metadata(src)?.len();
    if n > limit {
        bail!("{what}: the dump's {n} bytes do not fit the partition's {limit}");
    }
    let mut f = File::open(src).with_context(|| format!("reading {}", src.display()))?;
    let mut buf = vec![0u8; 1 << 20];
    let mut pos = 0u64;
    loop {
        let k = f.read(&mut buf)?;
        if k == 0 {
            break;
        }
        if buf[..k].iter().any(|&b| b != 0) {
            out.seek(SeekFrom::Start(at + pos))?;
            out.write_all(&buf[..k])?;
        }
        pos += k as u64;
    }
    Ok(n)
}

/// The whole eMMC from a folder of dumps (see the top): as large as the GPT says the disk is.
pub fn image_from_dumps(dumps: &Path, out: &Path, say: &dyn Fn(&str)) -> Result<()> {
    if out.starts_with(dumps) {
        bail!("the image may not go into the dumps' folder");
    }
    let mut head = Vec::new();
    File::open(dumps.join(DUMP_HEAD))?.take(64 << 20).read_to_end(&mut head)?;
    let g = gpt(&head)?;
    let disk = (g.alt_lba + 1) * SECTOR;
    let mut f = File::create(out)?;
    disk::make_sparse(&f);
    f.set_len(disk)?;
    // up to the first partition: the boot area (the 8 MiB dump runs on into p1)
    let boot = ((g.parts[0].1 * SECTOR) as usize).min(head.len());
    f.write_all(&head[..boot])?;
    for (num, first, last, name) in &g.parts {
        let src = dumps.join(format!("mmcblk0p{num}.img"));
        let limit = (last + 1 - first) * SECTOR;
        if !src.is_file() {
            say(&format!("p{num} {name}: no dump, left empty (the printer makes a fresh file system there)"));
            continue;
        }
        let n = copy_into(&src, &mut f, first * SECTOR, limit, &format!("p{num} {name}"))?;
        say(&format!("p{num} {name}: {} MiB{}", n >> 20, if n < limit { format!(" of {} MiB (the rest zeros)", limit >> 20) } else { String::new() }));
    }
    let (entries_lba, b) = backup_gpt(&g);
    f.seek(SeekFrom::Start(entries_lba * SECTOR))?;
    f.write_all(&g.entries)?;
    f.seek(SeekFrom::Start(g.alt_lba * SECTOR))?;
    f.write_all(&b)?;
    say(&format!("the eMMC: {:.2} GiB", disk as f64 / (1u64 << 30) as f64));
    Ok(())
}

/// An image the board can start: a GPT with the partitions the SPL reads.
pub fn check_image(image: &Path) -> Result<()> {
    let missing: Vec<&str> = NEEDED.iter().copied().filter(|p| disk::partition(image, p).is_none()).collect();
    if !missing.is_empty() {
        bail!("{} is not a Creator 5's eMMC: its GPT has no partition {}", image.display(), missing.join(", "));
    }
    Ok(())
}

/// What the image's start-up says the printer is (FlashForge's app_startup.sh: MACHINE=Creator5Pro).
pub fn machine_of(image: &Path) -> Option<String> {
    let fs = disk::Fs::open(image, "usershare")?;
    let text = String::from_utf8_lossy(&fs.read("/app_startup.sh")).to_string();
    text.lines().find_map(|l| l.trim().strip_prefix("MACHINE=")).map(|m| m.chars().take_while(|c| c.is_ascii_alphanumeric()).collect())
}

/// The chips' firmware files the model names (models.json "chips"), in a stable order.
fn chip_files(model: &Value) -> Vec<String> {
    let mut f: Vec<String> = model["chips"].as_object().into_iter().flatten().filter_map(|(_, c)| c["firmware"].as_str().map(str::to_string)).collect();
    f.sort();
    f
}

/// The chips' firmware into `fw`: from `chips` (a folder of this computer), else from the
/// image's FlashForge firmware. Says where it came from.
pub fn chip_firmware(model: &Value, image: &Path, chips: Option<&Path>, fw: &Path, say: &dyn Fn(&str)) -> Result<()> {
    let files = chip_files(model);
    std::fs::create_dir_all(fw)?;
    if let Some(dir) = chips {
        let missing: Vec<&String> = files.iter().filter(|f| !dir.join(f).is_file()).collect();
        if !missing.is_empty() {
            bail!("the chips' firmware folder {} lacks {}", dir.display(), missing.iter().map(|s| s.as_str()).collect::<Vec<_>>().join(", "));
        }
        for f in &files {
            std::fs::copy(dir.join(f), fw.join(f)).with_context(|| format!("copying {f}"))?;
        }
        say(&format!("the chips' firmware: {} from {}", files.join(", "), dir.display()));
        return Ok(());
    }
    // FlashForge's own, in the image: /PROGRAM/control/<version>/ on usershare, the newest that has all
    if let Some(fs) = disk::Fs::open(image, "usershare") {
        let mut versions: Vec<String> = fs.list("/PROGRAM/control").into_iter().filter(|e| e.dir).map(|e| e.name).collect();
        versions.sort_by(|a, b| version_key(b).cmp(&version_key(a)));
        for v in versions {
            let dir = format!("/PROGRAM/control/{v}");
            let there: Vec<String> = fs.list(&dir).into_iter().filter(|e| !e.dir && e.bytes > 0 && e.bytes < 8 << 20).map(|e| e.name).collect();
            if files.iter().all(|f| there.contains(f)) {
                for f in &files {
                    std::fs::write(fw.join(f), fs.read(&format!("{dir}/{f}")))?;
                }
                say(&format!("the chips' firmware: FlashForge's {v} from the image ({})", files.join(", ")));
                return Ok(());
            }
        }
    }
    bail!("no firmware for the controller chips: the image has no FlashForge chip firmware (/PROGRAM/control/<version>/ on usershare); \
           give a folder with {} (chips=DIR: OpenCreator's Kalico builds or FlashForge's own .hex files)", files.join(", "))
}

/// "1.3.0" sorts below "1.10.0".
fn version_key(v: &str) -> Vec<u64> {
    v.split(|c: char| !c.is_ascii_digit()).filter(|s| !s.is_empty()).map(|s| s.parse().unwrap_or(0)).collect()
}

/// Where Klipper's configuration is on a Creator 5's eMMC: (partition, directory, whose).
const CONFIGS: [(&str, &str, &str); 2] = [("userdata", "/opencreator/klipper/config", "OpenCreator's"), ("usershare", "/klipper/runConfig", "FlashForge's")];

/// Copies a directory of the image's file system (files up to CFG_FILE_MAX, three levels).
fn copy_tree(fs: &disk::Fs, from: &str, to: &Path, depth: u32) -> Result<usize> {
    std::fs::create_dir_all(to)?;
    let mut n = 0;
    for e in fs.list(from) {
        if e.name.contains(['/', '\\']) || e.name.starts_with('.') || e.name == ".." {
            continue;
        }
        let path = format!("{from}/{}", e.name);
        if e.dir {
            if depth > 0 {
                n += copy_tree(fs, &path, &to.join(&e.name), depth - 1)?;
            }
        } else if !e.link && e.bytes <= CFG_FILE_MAX {
            std::fs::write(to.join(&e.name), fs.read(&path))?;
            n += 1;
        }
    }
    Ok(n)
}

/// Klipper's configuration out of the image into `cfg`, and printer.model.cfg as the model has
/// it (OpenCreator writes that file at each start from what the image says the printer is; the
/// description is made for the model chosen here). Returns whose configuration it is.
pub fn config(model: &Value, image: &Path, cfg: &Path, say: &dyn Fn(&str)) -> Result<String> {
    for (part, dir, whose) in CONFIGS {
        let Some(fs) = disk::Fs::open(image, part) else { continue };
        if !fs.list(dir).iter().any(|e| e.name == "printer.cfg" && !e.dir) {
            continue;
        }
        let n = copy_tree(&fs, dir, cfg, 2)?;
        let pro = model["id"].as_str().is_some_and(|id| id.ends_with("-pro"));
        if cfg.join("printer.pro.cfg").is_file() {
            std::fs::write(cfg.join("printer.model.cfg"), if pro { "# The Creator 5 Pro (scribbler's description)\n[include printer.pro.cfg]\n" }
                                                           else { "# The Creator 5 (scribbler's description): no chamber heater, chamber fans or aux fan\n" })?;
        }
        say(&format!("Klipper's configuration: {whose} ({n} files, {part}:{dir})"));
        return Ok(whose.to_string());
    }
    bail!("the image has no Klipper configuration where OpenCreator or FlashForge keep it ({})",
          CONFIGS.iter().map(|(p, d, _)| format!("{p}:{d}")).collect::<Vec<_>>().join(", "))
}

/// A new printer's directory: its eMMC (`disk.img`) from the dumps or the image `source`, the
/// chips' firmware (`chips`, or the image's) and the configuration. Returns the firmware's
/// name for the printer's record.
pub fn new_printer(model: &Value, source: &Path, chips: Option<&Path>, dir: &Path, say: &dyn Fn(&str)) -> Result<String> {
    let image = dir.join("disk.img");
    let from = if is_dumps(source) {
        say(&format!("putting the eMMC together from the dumps in {}", source.display()));
        image_from_dumps(source, &image, say)?;
        "dumps"
    } else if source.is_file() {
        // (a whole image: checked before minutes of copying)
        check_image(source)?;
        say(&format!("copying {}", source.file_name().unwrap_or_default().to_string_lossy()));
        crate::machine::copy_sparse(source, &image, say)?;
        "image"
    } else {
        bail!("{} is neither a folder of eMMC dumps (with {DUMP_HEAD}) nor an image file", source.display());
    };
    check_image(&image)?;
    let name = model["name"].as_str().unwrap_or("Creator 5");
    // OpenCreator chooses its Klipper configuration by the start-up's MACHINE= at every boot
    match keep_machine(&image, model)? {
        Some(was) => say(&format!("the image's start-up said MACHINE={was}: set to {} for a {name} (usershare /app_startup.sh, that line only; \
                                   the file as it was kept as app_startup.sh.scribbler-orig)", machine_value(model))),
        None if machine_of(&image).is_none_or(|m| m.is_empty()) => {
            say(&format!("note: the image's start-up names no MACHINE=: OpenCreator keeps the Klipper configuration it has (the Pro's where it has none), the simulated machine is the {name}"))
        }
        None => {}
    }
    chip_firmware(model, &image, chips, &dir.join("fw"), say)?;
    let whose = config(model, &image, &dir.join("cfg"), say)?;
    Ok(format!("{} eMMC ({from}), {whose} Klipper", name))
}

/// Where adb goes on usershare (/usr/prog on the printer): the daemon and its start-up script.
pub const ADB_DIR: &str = "/scribbler";
/// The hook FlashForge's rootfs runs early from usershare (S11module_driver_default: `sh
/// /usr/prog/module/driver.sh`, OpenCreator's early boot hook where it is installed). The
/// rootfs's own adb (S90adb) is Ingenic's USB-gadget one and looks for an `adbd` in the
/// read-only squashfs's PATH, which has none ("adbd not installed, exit").
pub const ADB_HOOK: &str = "/module/driver.sh";
/// The line put in as the hook's second (before anything of its own can end it).
const ADB_HOOK_LINE: &str = "[ -x /usr/prog/scribbler/adb.sh ] && /usr/prog/scribbler/adb.sh start # scribbler: adb (development, chosen when the printer was made)";

/// The start-up script of the daemon, as the K1 family's (`ingenic::ADB_SERVICE`), from usershare.
const ADB_SERVICE: &str = "#!/bin/sh
# scribbler: adb over the network for development (chosen when the printer was made). The
# daemon is one's own build (tools/hi/build-adbd.sh --mips: nocry-adbd, static, NaN-2008, no
# authentication, its shell /bin/sh). The emulator forwards the printer's port 5555 to this
# computer on the printer's own network (the USB Ethernet adapter: usb0).
case \"$1\" in
start)
\tstart-stop-daemon -S -b -m -p /tmp/nocry-adbd.pid -a /bin/sh -- -c \\
\t\t'exec </dev/null >/tmp/nocry-adbd.log 2>&1; while :; do /usr/prog/scribbler/nocry-adbd --tcp 0.0.0.0:5555; sleep 2; done'
\t;;
esac
exit 0
";

/// The early hook `hook` with the adb line as its second (after its #! line), or as its first.
fn with_adb_line(hook: &str) -> String {
    match hook.split_once('\n') {
        Some((first, rest)) if first.starts_with("#!") => format!("{first}\n{ADB_HOOK_LINE}\n{rest}"),
        _ if hook.is_empty() => format!("#!/bin/sh\n{ADB_HOOK_LINE}\n"),
        _ => format!("{ADB_HOOK_LINE}\n{hook}"),
    }
}

/// Before each start of a printer made with adb (switched off): the adb line put back into the
/// early hook where it is gone - OpenCreator's installer and its updates write a driver.sh of their
/// own. Ok(true) when it was put back; nothing where adb's start-up script is not on usershare.
pub fn keep_adb(image: &Path) -> Result<bool> {
    let fs = disk::Fs::open(image, "usershare").ok_or_else(|| anyhow!("the eMMC has no usershare partition"))?;
    if fs.read(&format!("{ADB_DIR}/adb.sh")).is_empty() {
        return Ok(false);
    }
    let hook = String::from_utf8_lossy(&fs.read(ADB_HOOK)).to_string();
    if hook.contains(ADB_HOOK_LINE) {
        return Ok(false);
    }
    let text = with_adb_line(&hook);
    let tmp = std::env::temp_dir().join(format!("scribbler-c5-hook-{}", std::process::id()));
    std::fs::write(&tmp, &text)?;
    let r = fs.mkdirs("/module").and_then(|_| fs.write(ADB_HOOK, &tmp));
    let _ = std::fs::remove_file(&tmp);
    r?;
    fs.script(&[format!("sif {ADB_HOOK} mode 0100755"), format!("sif {ADB_HOOK} uid 0"), format!("sif {ADB_HOOK} gid 0")])?;
    if fs.read(ADB_HOOK) != text.as_bytes() {
        bail!("could not put the adb line back into {ADB_HOOK}");
    }
    Ok(true)
}

/// nocry-adbd onto usershare of a printer's new eMMC (a copy: the dumps or image it was made
/// from are not touched), started from FlashForge's early hook.
pub fn add_adb(image: &Path, adbd: &Path, say: &dyn Fn(&str)) -> Result<()> {
    let fs = disk::Fs::open(image, "usershare").ok_or_else(|| anyhow!("the eMMC has no usershare partition for adb"))?;
    if fs.list("/").is_empty() {
        bail!("adb: usershare of this eMMC has no file system (FlashForge's firmware is not on it)");
    }
    let data = std::fs::read(adbd).with_context(|| format!("{}: the adb daemon to put on the printer was not found", adbd.display()))?;
    let tmp = std::env::temp_dir().join(format!("scribbler-c5-adb-{}", std::process::id()));
    let put = |path: &str, bytes: &[u8], mode: &str| -> Result<()> {
        std::fs::write(&tmp, bytes)?;
        let r = fs.write(path, &tmp);
        let _ = std::fs::remove_file(&tmp);
        r?;
        fs.script(&[format!("sif {path} mode {mode}"), format!("sif {path} uid 0"), format!("sif {path} gid 0")])?;
        if fs.read(path) != bytes {
            bail!("could not put {path} on the printer");
        }
        Ok(())
    };
    fs.mkdirs(ADB_DIR)?;
    put(&format!("{ADB_DIR}/nocry-adbd"), &data, "0100755")?;
    put(&format!("{ADB_DIR}/adb.sh"), ADB_SERVICE.as_bytes(), "0100755")?;
    let hook = String::from_utf8_lossy(&fs.read(ADB_HOOK)).to_string();
    if !hook.contains(ADB_HOOK_LINE) {
        let text = with_adb_line(&hook);
        fs.mkdirs("/module")?;
        put(ADB_HOOK, text.as_bytes(), "0100755")?;
    }
    say("adb: nocry-adbd on usershare (/usr/prog/scribbler), started from FlashForge's early hook (/usr/prog/module/driver.sh) on port 5555 of the printer's network");
    Ok(())
}

/// Where the Wi-Fi networks a printer joins are kept on usershare (/usr/prog/wifi on the
/// printer): OpenCreator's firmwareExe starts wpa_supplicant with it - only once it names a
/// network - and the screen's Network tab saves the networks joined there.
pub const WIFI_CONF: &str = "/wifi/wpa_supplicant.conf";
/// The emulated network a new printer joins by itself: the open one, so that nothing secret is
/// written into the image ("scribbler", with its password, is joined from the screen).
pub const WIFI_SSID: &str = "scribbler-open";

/// A new printer's Wi-Fi: joins `WIFI_SSID` from its first start, as one that was on Wi-Fi with
/// FlashForge's firmware before OpenCreator came (its screen then lists the networks and joins
/// others). A configuration that is there already (the image's own) is left as it is.
pub fn join_wifi(image: &Path, say: &dyn Fn(&str)) -> Result<()> {
    let fs = disk::Fs::open(image, "usershare").ok_or_else(|| anyhow!("the eMMC has no usershare partition for the Wi-Fi settings"))?;
    if fs.list("/").is_empty() {
        bail!("Wi-Fi: usershare of this eMMC has no file system (FlashForge's firmware is not on it)");
    }
    if String::from_utf8_lossy(&fs.read(WIFI_CONF)).contains("network=") {
        say("Wi-Fi: the image's own networks (usershare /wifi/wpa_supplicant.conf) kept");
        return Ok(());
    }
    let text = format!("ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\n\nnetwork={{\n\tssid=\"{WIFI_SSID}\"\n\tkey_mgmt=NONE\n}}\n");
    let tmp = std::env::temp_dir().join(format!("scribbler-c5-wifi-{}", std::process::id()));
    std::fs::write(&tmp, &text)?;
    let r = fs.mkdirs("/wifi").and_then(|_| fs.write(WIFI_CONF, &tmp));
    let _ = std::fs::remove_file(&tmp);
    r?;
    fs.script(&[format!("sif {WIFI_CONF} mode 0100600"), format!("sif {WIFI_CONF} uid 0"), format!("sif {WIFI_CONF} gid 0")])?;
    if fs.read(WIFI_CONF) != text.as_bytes() {
        bail!("could not put the Wi-Fi settings on the printer");
    }
    say(&format!("Wi-Fi: joins \"{WIFI_SSID}\" from its first start (usershare /wifi/wpa_supplicant.conf); \"scribbler\" with its password from the screen"));
    Ok(())
}

/// A text file into a file system of the eMMC, root's with `mode`, read back to be sure.
fn put_text(fs: &disk::Fs, path: &str, text: &str, mode: &str) -> Result<()> {
    let tmp = std::env::temp_dir().join(format!("scribbler-c5-text-{}", std::process::id()));
    std::fs::write(&tmp, text)?;
    let r = fs.write(path, &tmp);
    let _ = std::fs::remove_file(&tmp);
    r?;
    fs.script(&[format!("sif {path} mode {mode}"), format!("sif {path} uid 0"), format!("sif {path} gid 0")])?;
    if fs.read(path) != text.as_bytes() {
        bail!("could not write {path} on the printer");
    }
    Ok(())
}

/// FlashForge's start-up on usershare (/usr/prog/app_startup.sh). Its MACHINE= line names the
/// model (Creator5 or Creator5Pro), and OpenCreator's 10-klipper.sh reads it at every boot to
/// write printer.model.cfg: the Pro's chamber heater, chamber fans and aux fan
/// ([include printer.pro.cfg]) or not.
pub const STARTUP: &str = "/app_startup.sh";
/// The start-up as it was before its MACHINE= line was first changed here.
pub const STARTUP_BACKUP: &str = "/app_startup.sh.scribbler-orig";

/// The MACHINE= of FlashForge's start-up for a model: "Creator5Pro" for the Pro, else "Creator5".
pub fn machine_value(model: &Value) -> &'static str {
    if model["id"].as_str().is_some_and(|id| id.ends_with("-pro")) {
        "Creator5Pro"
    } else {
        "Creator5"
    }
}

/// `text` with its first MACHINE= line naming `machine` - that line only, the rest as it is;
/// None where it has no such line or names it already. (The line as OpenCreator's sed takes it:
/// spaces, MACHINE=, letters and digits.)
fn with_machine(text: &str, machine: &str) -> Option<String> {
    let mut out = String::with_capacity(text.len() + 8);
    let mut done = false;
    for line in text.split_inclusive('\n') {
        let rest = line.trim_start_matches([' ', '\t']);
        if let (false, Some(after)) = (done, rest.strip_prefix("MACHINE=")) {
            done = true;
            let value: String = after.chars().take_while(|c| c.is_ascii_alphanumeric()).collect();
            if value == machine {
                return None;
            }
            out.push_str(&line[..line.len() - rest.len()]);
            out.push_str("MACHINE=");
            out.push_str(machine);
            out.push_str(&after[value.len()..]);
        } else {
            out.push_str(line);
        }
    }
    done.then_some(out)
}

/// At `create` and before each start (while it is off): the MACHINE= line of FlashForge's
/// start-up set to the model chosen. Every eMMC comes from a printer, and OpenCreator follows
/// what its start-up says: a Creator 5 Pro's image made into a Creator 5 would otherwise boot
/// with the Pro's chamber heater and fans in Klipper (and the other way round). Only that line
/// is changed; the file as it was first is kept beside it (app_startup.sh.scribbler-orig).
/// Ok(Some(what it said)) when changed; nothing where the image's start-up has no MACHINE= line.
pub fn keep_machine(image: &Path, model: &Value) -> Result<Option<String>> {
    let fs = disk::Fs::open(image, "usershare").ok_or_else(|| anyhow!("the eMMC has no usershare partition"))?;
    fs.settle()?;
    let old = fs.read(STARTUP);
    let text = String::from_utf8_lossy(&old).to_string();
    let machine = machine_value(model);
    let Some(new) = with_machine(&text, machine) else { return Ok(None) };
    let was = text.lines().find_map(|l| l.trim().strip_prefix("MACHINE=")).map(|m| m.chars().take_while(|c| c.is_ascii_alphanumeric()).collect()).unwrap_or_default();
    if fs.read(STARTUP_BACKUP).is_empty() {
        put_text(&fs, STARTUP_BACKUP, &text, "0100644")?;
    }
    put_text(&fs, STARTUP, &new, "0100755")?;
    Ok(Some(was))
}

/// FlashForge's camera streamer on usershare (/usr/prog/mjpg-streamer): OpenCreator's
/// 30-camera.sh changes into this folder before it starts either streamer.
const MJPG_DIR: &str = "/mjpg-streamer";
/// OpenCreator's choice of camera streamer, read at boot (userdata: /usr/data on the printer).
const CAMERA_CONF: &str = "/opencreator/klipper/config/camera.conf";
/// The line that chooses ustreamer, and why it was written.
const USTREAMER_LINES: &str = "# scribbler: ustreamer, as this eMMC has no FlashForge mjpg_streamer (/usr/prog/mjpg-streamer)\nstreamer: ustreamer\n";

/// `text` (camera.conf) choosing ustreamer: its streamer line put in its place, or added; None
/// where it chooses ustreamer already.
fn with_ustreamer(text: &str) -> Option<String> {
    let streamer = |l: &str| {
        let l = l.trim_start();
        let rest = l.strip_prefix("streamer")?.trim_start();
        let v = rest.strip_prefix([':', '='])?.trim_start();
        Some(v.chars().take_while(|c| c.is_ascii_alphanumeric() || *c == '_').collect::<String>())
    };
    match text.lines().find_map(streamer) {
        Some(v) if v == "ustreamer" => None,
        Some(_) => {
            let mut out = String::new();
            let mut done = false;
            for line in text.split_inclusive('\n') {
                if !done && streamer(line).is_some() {
                    done = true;
                    out.push_str(USTREAMER_LINES);
                } else {
                    out.push_str(line);
                }
            }
            Some(out)
        }
        None if text.is_empty() => Some(format!("# Camera streamer, read at boot: mjpg_streamer, or ustreamer (experimental)\n{USTREAMER_LINES}")),
        None => Some(format!("{}{}{USTREAMER_LINES}", text, if text.ends_with('\n') { "" } else { "\n" })),
    }
}

/// A workaround for an eMMC without FlashForge's camera streamer (one put together from public
/// parts; a printer that ran FlashForge's firmware has it): OpenCreator's 30-camera.sh `cd`s to
/// /usr/prog/mjpg-streamer first and ends where it is missing - even with ustreamer chosen - and
/// mjpg_streamer is not there to run. So, only where OpenCreator is installed and
/// /usr/prog/mjpg-streamer/mjpg_streamer is missing: the folder made (empty) and camera.conf
/// set to ustreamer, which OpenCreator then fetches (its pinned build) and starts with
/// --allow-origin='*' for Fluidd. Before each start, while off. What was done, in words.
pub fn camera_without_mjpg(image: &Path) -> Result<Option<String>> {
    let Some(data) = disk::Fs::open(image, "userdata") else { return Ok(None) };
    data.settle()?;
    let conf_dir = CAMERA_CONF.rsplit_once('/').map(|(d, _)| d).unwrap_or("/");
    if !data.list(conf_dir).iter().any(|e| e.name == "printer.cfg") {
        return Ok(None); // OpenCreator is not installed
    }
    let prog = disk::Fs::open(image, "usershare").ok_or_else(|| anyhow!("the eMMC has no usershare partition"))?;
    prog.settle()?;
    if prog.list(MJPG_DIR).iter().any(|e| e.name == "mjpg_streamer") {
        return Ok(None);
    }
    let mut did = Vec::new();
    if !prog.list("/").iter().any(|e| e.name == MJPG_DIR.trim_start_matches('/') && e.dir) {
        prog.mkdirs(MJPG_DIR)?;
        did.push("/usr/prog/mjpg-streamer made (empty: OpenCreator's camera start-up goes into it first)");
    }
    if let Some(text) = with_ustreamer(&String::from_utf8_lossy(&data.read(CAMERA_CONF))) {
        put_text(&data, CAMERA_CONF, &text, "0100644")?;
        did.push("camera.conf: streamer ustreamer (OpenCreator fetches it at boot)");
    }
    Ok((!did.is_empty()).then(|| format!("camera: this eMMC has no FlashForge mjpg_streamer - {}", did.join("; "))))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A disk of `sectors` with a GPT of two partitions, its primary header and entries in `head`.
    fn head(sectors: u64) -> Vec<u8> {
        let mut h = vec![0u8; 8 << 10];
        let s = SECTOR as usize;
        h[s..s + 8].copy_from_slice(b"EFI PART");
        h[s + 24..s + 32].copy_from_slice(&1u64.to_le_bytes());
        h[s + 32..s + 40].copy_from_slice(&(sectors - 1).to_le_bytes());
        h[s + 72..s + 80].copy_from_slice(&2u64.to_le_bytes());
        h[s + 80..s + 84].copy_from_slice(&4u32.to_le_bytes());
        h[s + 84..s + 88].copy_from_slice(&128u32.to_le_bytes());
        for (i, (first, last, name)) in [(16u64, 23u64, "ota"), (24, 39, "kernel")].iter().enumerate() {
            let e = 2 * s + i * 128;
            h[e + 32..e + 40].copy_from_slice(&first.to_le_bytes());
            h[e + 40..e + 48].copy_from_slice(&last.to_le_bytes());
            for (k, u) in name.encode_utf16().enumerate() {
                h[e + 56 + 2 * k..e + 58 + 2 * k].copy_from_slice(&u.to_le_bytes());
            }
        }
        h
    }

    #[test]
    fn crc_as_zlib() {
        assert_eq!(crc32(b"123456789"), 0xcbf4_3926);
    }

    #[test]
    fn dumps_into_one_image() {
        let base = std::env::temp_dir().join(format!("scribbler-c5-{}", std::process::id()));
        let dumps = base.join("dumps");
        std::fs::create_dir_all(&dumps).unwrap();
        let sectors = 64;
        let mut h = head(sectors);
        h[0] = 0x55;
        std::fs::write(dumps.join(DUMP_HEAD), &h).unwrap();
        std::fs::write(dumps.join("mmcblk0p1.img"), b"ota:kernel").unwrap();
        // p2 (kernel) has no dump; one that is too large is refused
        let out = base.join("disk.img");
        let said = std::cell::RefCell::new(Vec::new());
        image_from_dumps(&dumps, &out, &|l| said.borrow_mut().push(l.to_string())).unwrap();
        let img = std::fs::read(&out).unwrap();
        assert_eq!(img.len() as u64, sectors * SECTOR);
        assert_eq!(img[0], 0x55);
        assert_eq!(&img[16 * 512..16 * 512 + 10], b"ota:kernel");
        assert!(said.borrow().iter().any(|l| l.contains("p2 kernel: no dump")));
        // the backup header: at the last sector, pointing back at the first, with a right CRC
        let b = &img[(sectors as usize - 1) * 512..(sectors as usize - 1) * 512 + 92];
        assert_eq!(&b[..8], b"EFI PART");
        assert_eq!(u64::from_le_bytes(b[24..32].try_into().unwrap()), sectors - 1);
        assert_eq!(u64::from_le_bytes(b[32..40].try_into().unwrap()), 1);
        let mut z = b.to_vec();
        z[16..20].copy_from_slice(&[0; 4]);
        assert_eq!(crc32(&z), u32::from_le_bytes(b[16..20].try_into().unwrap()));
        assert_eq!(disk::partition(&out, "kernel"), Some(24 * 512));
        assert!(check_image(&out).is_err(), "no rootfs partition: not startable");
        std::fs::write(dumps.join("mmcblk0p2.img"), vec![1u8; 17 * 512]).unwrap();
        assert!(image_from_dumps(&dumps, &base.join("disk2.img"), &|_| {}).is_err());
        // a header that does not make sense
        let mut bad = head(sectors);
        bad[512 + 84..512 + 88].copy_from_slice(&1u32.to_le_bytes());
        assert!(gpt(&bad).is_err());
        assert!(image_from_dumps(&dumps, &dumps.join("in.img"), &|_| {}).is_err());
        let _ = std::fs::remove_dir_all(base);
    }

    #[test]
    fn versions_in_order() {
        let mut v = vec!["1.3.0".to_string(), "1.10.0".into(), "1.9.9".into()];
        v.sort_by(|a, b| version_key(b).cmp(&version_key(a)));
        assert_eq!(v, ["1.10.0", "1.9.9", "1.3.0"]);
    }

    #[test]
    fn adb_line_into_the_hook() {
        // OpenCreator's own driver.sh (as its installer writes it): the line second, after #!
        let oc = "#!/bin/sh\n# Run by the stock rootfs's S11\nLOG=/tmp/early.log\n";
        assert_eq!(with_adb_line(oc), format!("#!/bin/sh\n{ADB_HOOK_LINE}\n# Run by the stock rootfs's S11\nLOG=/tmp/early.log\n"));
        assert_eq!(with_adb_line(""), format!("#!/bin/sh\n{ADB_HOOK_LINE}\n"));
        assert_eq!(with_adb_line("insmod x.ko\n"), format!("{ADB_HOOK_LINE}\ninsmod x.ko\n"));
        assert!(with_adb_line(oc).contains(ADB_HOOK_LINE));
    }

    #[test]
    fn machine_line_follows_the_model() {
        let pro = serde_json::json!({"id": "flashforge-creator5-pro"});
        let plain = serde_json::json!({"id": "flashforge-creator5"});
        assert_eq!(machine_value(&pro), "Creator5Pro");
        assert_eq!(machine_value(&plain), "Creator5");
        // FlashForge's start-up (its first lines): that one line changed, the rest as it is
        let ff = "#!/bin/sh\r\n\nWORK_DIR=/usr/prog\nMACHINE=Creator5Pro\nPID=0029\n\n\t/mnt/runFirmwareExe.sh ${MACHINE} ${PID}\n";
        assert_eq!(with_machine(ff, "Creator5").unwrap(), ff.replace("MACHINE=Creator5Pro\n", "MACHINE=Creator5\n"));
        assert_eq!(with_machine(ff, "Creator5Pro"), None);
        let back = with_machine(ff, "Creator5").unwrap();
        assert_eq!(with_machine(&back, "Creator5Pro").unwrap(), ff);
        // the first only, its indent and what follows the value kept
        assert_eq!(with_machine("  MACHINE=Creator5 # x\nMACHINE=Other\n", "Creator5Pro").unwrap(), "  MACHINE=Creator5Pro # x\nMACHINE=Other\n");
        assert_eq!(with_machine("X=1\n", "Creator5"), None);
        assert_eq!(with_machine("", "Creator5"), None);
    }

    #[test]
    fn camera_conf_chooses_ustreamer() {
        let oc = "# Camera streamer, read at boot: mjpg_streamer, or ustreamer (experimental)\nstreamer: mjpg_streamer\n";
        let new = with_ustreamer(oc).unwrap();
        assert_eq!(new, format!("# Camera streamer, read at boot: mjpg_streamer, or ustreamer (experimental)\n{USTREAMER_LINES}"));
        assert_eq!(with_ustreamer(&new), None);
        assert_eq!(with_ustreamer("streamer = ustreamer\n"), None);
        assert!(with_ustreamer("").unwrap().ends_with("streamer: ustreamer\n"));
        assert_eq!(with_ustreamer("# mine").unwrap(), format!("# mine\n{USTREAMER_LINES}"));
        // what OpenCreator's sed reads from it: the first streamer line
        let first = with_ustreamer("streamer: mjpg_streamer\nstreamer: other\n").unwrap();
        assert_eq!(first.lines().find(|l| l.starts_with("streamer")), Some("streamer: ustreamer"));
    }
}
