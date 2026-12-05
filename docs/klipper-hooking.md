# Hooking Klipper on a scribbler printer

scribbler keeps the emulated printer (the guest) vanilla: it never changes the guest's disk
except to put down nocry-adbd, and it never writes the printer's `printer.cfg` or touches any
Klipper file (not Klipper's Python, its venv or `site-packages`, no `.pth`, no start scripts).
People develop against these printers, so a changed guest would no longer be the real system.

That means scribbler does **not** install a hook into Klipper for you, and does not inject code
(no ptrace, no Frida, no module dropped into the guest). What scribbler does is make hooking
possible *from the emulator side*: it tells you where Klipper runs and how to reach it, and it
offers a clean way to stop the whole printer's virtual clock while your own tool attaches, so the
emulated chips do not time out. The attach itself is yours to do, with your own tools.

This guide covers:

1. [Freezing the clock to attach safely](#freezing-the-clock)
2. [Where klippy runs, per firmware](#where-klippy-runs)
3. [Klipper's API socket, and reaching it from the host over adb](#klippers-api-socket)
4. [The loadable "Instant" component (recorded shaper / bed-mesh results)](#the-instant-component)

---

## Freezing the clock

The problem: a controller chip's firmware (Klipper's MCU code) keeps hard deadlines against the
board where klippy runs - a command carrying a timestamp must arrive before that time, a homing
trsync must be renewed in time. If klippy is stopped for a moment (your debugger pauses it, a
breakpoint is hit, the host swaps) while the chips keep running, the chips' clocks run on and
Klipper reports **"Timer too close"** or **"Lost communication with MCU"** and shuts down.

scribbler owns one shared virtual clock across all of a printer's emulators (the board and every
chip; the QEMU patch's `ScribblerClock`). `scribbler freeze` stops that clock for the whole
printer at once - board and chips together - with QEMU's `stop`, so no virtual time passes for
anyone while it is frozen; `scribbler thaw` resumes them all with `cont`. Because QEMU holds the
guest clock across a stop/cont (it disables and re-enables the ticks, taking the host wall time
spent paused back off the offset), a thaw applies **no** wall-time jump to virtual time: on thaw
the printer is exactly where it was, Klipper stays ready, and the chips see no gap.

```
scribbler freeze ID [--timeout SECONDS] [-- COMMAND ...]
scribbler thaw ID
```

- `scribbler freeze ID` pauses the printer and then holds the freeze so you can attach your tool.
  It resumes when you press Enter, when you run `scribbler thaw ID` from another terminal, or when
  the safety timeout runs out (default 120 s; `--timeout`). It always thaws before it returns.
- `scribbler freeze ID -- COMMAND ...` freezes, runs your `COMMAND` (which attaches your tool, does
  its work, and returns), then thaws - whether the command succeeds or fails.
- `scribbler thaw ID` resumes a printer early, or one whose `freeze` command has gone away (it is
  idempotent - safe to run on a printer that is already running).

The safety timeout is there so a printer **never** stays frozen if your tool or the `freeze`
command dies. If the `freeze` command is killed outright (SIGKILL) it cannot thaw on the way out;
the timeout still resumes the printer, and `scribbler thaw ID` resumes it at once. `scribbler
status ID` shows `"frozen": true` and how many seconds until the auto-thaw while a printer is
frozen.

**What freeze is and is not.** Freeze stops the *entire* virtual machine: while it is frozen
nothing in the guest runs either, so klippy, the kernel and any gdbserver inside the guest are all
paused too. Use it to hold the whole printer still as a unit - so that a step which would
otherwise stall the emulators relative to each other (attaching a tool, a long inspection over
QMP, a snapshot) does not break the chips' timing - and thaw to let the guest run again. It does
not keep klippy running while only the chips are held; it holds everything.

> Owner's printers (for example `U1`, `creator5-pro`) - as with every command, `freeze`/`thaw`
> act only on the printer you name. Name a scratch printer, not someone's work printer.

---

## Where klippy runs

klippy (Klipper's host process, `klippy.py`) runs on the printer's main board, inside the guest
Linux - not in a controller chip. Each firmware starts it a little differently: its own Python
(usually a venv), its own `klippy.py` path, its own config and API-socket path. The reliable way
to find all of this at run time is to read the klippy process's command line in the guest:

```
scribbler adb ID shell "cat /proc/$(pgrep -f klippy.py | head -1)/cmdline | tr '\0' ' '; echo"
```

(needs a printer made with `adb=on`, or Developer access from the window; `scribbler console ID
shell` gives the same root shell on the board's spare UART where the printer was made with
`shell=on`.) The command line names the interpreter (argv[0]), the `klippy.py` path, the
`printer.cfg` it was given, and the API socket (`-a PATH` / `--api-server PATH` /
`--api-server=PATH`). scribbler itself finds the socket exactly this way (`host/core/src/tools.rs`,
`sockets_in_cmdlines`).

Known examples (read the live command line to be sure for a given image):

| Firmware | interpreter (example) | klippy.py (example) | API socket | klippy log |
|---|---|---|---|---|
| Creality stock - K1 / K1C / K1 Max / KE / CR-10 SE | `/usr/share/klippy-env/bin/python` | `/usr/share/klipper/klippy/klippy.py` | `/tmp/klippy_uds` | `/usr/data/printer_data/logs/klippy.log` |
| SimpleAF (Kalico, on K1-family hardware) | a klippy venv python under `printer_data`'s install | `.../klipper/klippy/klippy.py` | `printer_data/comms/klippy.sock` (read the cmdline) | `/usr/data/printer_data/logs/klippy.log` |
| Snapmaker U1 | the image's klippy venv python | `.../klippy/klippy.py` | read the cmdline (`-a`) | `/oem/klippylogs/klippy.log` |
| Sovol SV08 | `/home/sovol/klippy-env/bin/python` | `klippy/klippy.py` (cwd `/home/sovol`) | `/home/sovol/printer_data/comms/klippy.sock` (read the cmdline) | `/home/sovol/printer_data/logs/klippy.log` |
| OpenCreator / Kalico - Creator 5 (Pro) | `/usr/data/python-hf/bin/python3` | `/usr/data/opencreator/klipper/klippy/klippy.py` | `/tmp/uds` | `/usr/data/opencreator/klipper/logs/printer.log` |

When scribbler cannot read a live socket it falls back to these usual places, in order: `/tmp/uds`
(OpenCreator), `/tmp/klippy_uds` (Creality), `/usr/data/printer_data/comms/klippy.sock`
(`host/core/src/tools.rs`, `KLIPPY_SOCKETS`).

Your own tool (gdb, Frida, a Python debugger, ...) runs **inside the guest**, since klippy does.
Reach a root shell in the guest with `scribbler adb ID shell ...` or `scribbler console ID shell`,
and run your tool there against the klippy PID. Freeze the printer first (above) if the act of
attaching would otherwise pause klippy long enough for the chips to time out.

---

## Klipper's API socket

Klipper's API server is a Unix-domain socket in the guest (the path above). It speaks Klipper's
own JSON API (each request/response ends with a `0x03` byte): `objects/subscribe`,
`gcode/subscribe_output`, `gcode/script`, and so on. This is the same socket Moonraker uses, and
the same one scribbler's `scribbler log` and `scribbler wait` read when a printer has no Moonraker
answering.

Reaching it from the host over our adb: the nocry-adbd daemon serves a guest Unix socket to the
host through adb's `localfilesystem:` service - the same thing `adb forward tcp:N
localfilesystem:/tmp/klippy_uds` does. scribbler does this internally (`host/core/src/tools.rs`,
`open_klippy_socket` opens `localfilesystem:PATH` over the adb connection). For your own host-side
client, forward the socket to a local TCP port with your adb and connect your tool to that port,
or - simpler for most tools - run inside the guest shell and talk to the socket directly.

Klipper's log, if the socket is not reachable, is followed from the per-firmware path in the table
above (`host/core/src/tools.rs`, `KLIPPY_LOGS`).

---

## The Instant component

scribbler used to ship two "Instant" speed-up tweaks, `fake_shaper` (Instant input shaping) and
`fake_mesh` (Instant bed mesh), which replayed recorded results in place of a real resonance sweep
or bed probe. Making them work needed a hook *inside* Klipper, so they are no longer part of the
shipped tweak set - installing a hook would break the vanilla-printer rule.

The recorded data and a loadable Klipper module are kept in the repository for anyone who wants
that behaviour through their **own** hook. scribbler does not install or load any of it; you do.

```
host/core/src/instant/scribbler_instant.py        a Klipper [extras] loader: its load_config(config)
                                                   re-loads the implementation beside it at each start
host/core/src/instant/scribbler_instant_impl.py    the implementation (replays SHAPER_CALIBRATE /
                                                   TEST_RESONANCES / BED_MESH_CALIBRATE results, adds
                                                   SCRIBBLER_MESH_LOAD / SCRIBBLER_MESH_DEFINE)
host/core/src/instant/recorded.json                the recorded results, measured on the emulated
                                                   printers: {"models": {MODEL: {"shaper": [...],
                                                   "bed_mesh": [...], "about": ...}}}
tools/instant-record.py                            records new results from a real run, to add to
                                                   recorded.json (scribbler's own numbers, never a
                                                   vendor's file)
```

To use it with your own hook: place `scribbler_instant.py` and `scribbler_instant_impl.py` on
Klipper's extras path in files of your own, and load the extra with a `[scribbler_instant]` section
from a config of your own (your own `[include]`, not the printer's shipped `printer.cfg`):

```
[scribbler_instant]
shaper: replay          # replay | record | off
bed_mesh: replay        # replay | record | off
# data: /path/to/scribbler_instant.json   (default: scribbler_instant.json beside the module)
```

The data file is your model's slice of `recorded.json` - its `{"shaper": [...], "bed_mesh": [...]}`
arrays (the records have `"kind": "sweep" | "analysis" | "mesh"`) - written as `scribbler_instant.json`
beside the module, or pointed at with `data:`. `record` mode writes fresh results to
`/tmp/scribbler_instant_record.jsonl` instead of replaying, which `tools/instant-record.py` turns
into a `recorded.json` entry. Because this is your hook in your own files, it does not change the
vanilla printer, and it is yours to maintain.

These results are **less faithful than the printer**: they are the numbers recorded once on the
emulated model, not measured again. Do not rely on them when you are testing the accelerometers,
the resonance test, probing, load cells, the bed's shape, or the meshing itself.
