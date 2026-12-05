# How faithful is each part of a printer? The four levels

scribbler runs a printer's own software: the vendor's Linux system with its Klipper, Moonraker
and screen program. Around that software, each piece of hardware is reproduced at one of four
levels. Each level trades faithfulness for this computer's processor time. This page says what
each level is, how each is checked, and how to choose.

| Level | What runs | Faithful to | Cost | How it is checked |
|---|---|---|---|---|
| 1. Emulated | the device's real firmware, on an emulated processor | everything the firmware does | highest | it is the firmware itself |
| 2. Simulated | our engine, speaking Klipper's protocol with the firmware build's own dictionary | what Klipper sees of the chip | about a quarter of level 1 | against level 1 on the same printer |
| 3. Behavioural model | hand-written code that answers the device's bus | the protocol as read from the vendor's programs | lowest | against our reading of those programs (and level 1 where one exists) |
| 4. Shortcut (tweak) | nothing: the work is skipped and its result given | the result only | none | the result recorded at levels 1-3 |

Two things are the same at every level:

- **The printer's main computer is always level 1.** The Linux board (Creality's Ingenic or
  Allwinner board, the Snapmaker U1's, the FlashForge Creator 5's Ingenic X2600) runs the
  vendor's real system image: kernel, Klipper, Moonraker, the screen program, the
  vendor's services. That is the point of scribbler.
- **The physical world is always a model:** motors and belts, the bed and the frame, heaters
  and thermistors, fans, filament, the camera's view. Every level drives the same physical
  models, so a simulated chip moves the same carriage that an emulated one moves.

## 1. Emulated: the real firmware

The device's own firmware binary runs instruction by instruction on an emulated processor
(QEMU), with emulated peripherals: timers, UARTs, SPI, ADCs, GPIO, DMA, USB, CAN.

- **Faithful to:** everything the firmware does, including its timing, its quirks and its
  bugs. A firmware update installs and runs as on the real device, and a vendor's own
  additions (Creality's prtouch, FlashForge's motor commands) work without being modelled.
- **Limits:** it is only as faithful as the peripheral models. A peripheral the firmware
  uses in a way we did not model shows up as a fault in emulation, not on the real device.
- **Cost:** the most processor time. Controller firmware rarely sleeps, so an emulated chip
  costs time even while the printer is idle. As measured on a SimpleAF K1C, three emulated
  chips take 22-32 % of one core together.
- **Where:** every printer's main computer; every controller chip by default; filament
  units and add-ons that can run their own program (see the table below).

## 2. Simulated: a generic Klipper chip

No firmware runs. Our engine (`qemu/hw/arm/klipper_sim.c.inc`) stands in for a controller
chip running Klipper or Kalico: it speaks Klipper's chip protocol and does what that firmware
does (steps, endstops, ADC reports, PWM, trsync, SPI and UART buses) on the same pins and
physical models as level 1.

- **Tied to the real build:** a simulated chip reads the data dictionary out of the
  printer's own firmware file. It reports that build's commands, constants, buffer sizes
  and version, so Klipper sees the chip it expects.
- **Faithful to:** what Klipper sees of the chip. **Not faithful to:** the firmware's
  internals. Firmware bugs are absent, a firmware update is not installed, and vendor
  additions must be written into the engine and checked. A command the engine has no model
  of stops the chip with an error naming the command; set that chip back to emulated.
- **Cost:** about a quarter of level 1. The same SimpleAF K1C's three chips take 6-9 % of
  one core simulated (6.1 % idle, 9.4 % on the first layer), against 21.6 % and 32.3 %
  emulated. The main computer takes 81-101 % of a core in both cases.
- **How it is checked:** each printer model is proven against level 1 on the same printer:
  homing, moves to the commanded place, probing and a bed mesh, and a print. For example,
  simulated and emulated chips print the same test square to within 0.01 mm. The replay
  tool (`tools/simchip-replay.py`) compares the messages each chip sends.
- **Where:** the Hardware dial's "Simulated" switches the chips of proven models
  (`host/core/src/simchips.rs`, `PROVEN`). By hand: `scribbler set ID chips=simulated`, or
  `chip.NAME=simulated` for one chip; any mix runs. It takes effect from the next start.

## 3. Behavioural model: a device of its own

Hand-written code for one particular device answers its bus the way the device's firmware
would. It is written from studying the vendor's programs on both ends: the device's own
firmware and the printer's side that talks to it.

- **Differences from level 2:** there is no generic engine and no firmware dictionary. Each
  model is bespoke and speaks the vendor's own protocol, not Klipper's. Every number not
  read from those programs is marked "chosen" in the code.
- **Faithful to:** the protocol and behaviour as we read them. Usually it is checked only
  against that reading. Where the device also has a level 1 mode, the two can be compared.
- **Cost:** the lowest of the three.
- **Where:** Creality's filament units (the CFS, the CFS lite, the K3's feed unit), the
  closed-loop motor boards and belt modules of the Hi and K2 family, and the attachable
  probes (BLTouch, CR-Touch, Cartographer, Beacon, BTT Eddy Duo). Most units choose their
  level: `cfs_emulation=model|firmware`, `feed_unit_emulation=model|firmware`, or
  `attach ID cfs kind=model|firmware`.

## 4. Shortcut: a tweak

The work is not modelled at all. It is skipped, and its result is given as the earlier levels
would have produced it. This is the least faithful level, so every shortcut is a tweak:
visible in the window's Tweaks tab and in `scribbler tweaks ID`, **off unless chosen**,
labelled as less faithful, listed under "Tweaks on" in the status, and switchable for tests.

| Tweak | What it skips | What it gives |
|---|---|---|
| `fast_heat` | waiting for heaters at full power | heating up to 20x faster, the real physics near the target |
| `skip_setup` | the first-start pages and the device calibration | the state they leave, with the calibration values measured on the simulated printer |
| `heat_soak` off | SimpleAF's heat soak | (a SimpleAF setting, live) |
| `usb_composite` (experimental) | the USB hub on the Creator 5's camera port | the camera and the USB socket as one device; about 30 % of a core saved while the camera streams |

These shortcuts never touch the emulated printer's own configuration: scribbler keeps the
guest vanilla (it changes nothing on the printer's disk except putting down nocry-adbd), so
people can develop against the real system. A shortcut that would need to run code inside
Klipper is **not** shipped as a tweak for that reason. Instead, the instant input-shaping and
bed-mesh code (`host/core/src/instant/`, with recorded per-model results) is a loadable
component a user loads with their own Klipper hook; `docs/klipper-hooking.md` covers it and
the `scribbler freeze` / `thaw` command that lets an external tool attach to Klipper safely.

## Which level is each part at?

| Part | Level 1 | Level 2 | Level 3 |
|---|---|---|---|
| Main computer (every printer) | always | - | - |
| Controller chips: K1, K1C, K1 SE, K1 Max, the K1C and K1 Max on the CFS-C line, Ender-3 V3 KE, CR-10 SE (and SimpleAF on the K1C) | default | proven | - |
| Controller chips: Hi, Ender-3 V4, SPARKX i7 / i8, K2, K2 Pro | default | the engine handles them; not yet proven | - |
| Controller chips: K3, Sovol SV08, Snapmaker U1, FlashForge Creator 5 | default | in progress | - |
| Klipper CAN toolhead board (STM32F103) | default | in progress | - |
| BTT Eddy (USB, RP2040) | default | planned | - |
| CFS (Hi, K2 family), CFS lite (SPARKX i7), K3 feed unit | `firmware` | - (not Klipper) | `model` |
| CFS mini (SPARKX i7) | only level | - | - |
| Hi / K2 closed-loop motor boards, belt modules | - | - | only level |
| Attachable probes other than the BTT Eddy | - | - | only level |

Level 2 covers only chips running Klipper or Kalico: the engine speaks Klipper's protocol.
Devices with a vendor protocol get a level 3 model instead.

## Choosing

- **Testing firmware, an update, or a fault on the real device:** level 1 for the parts
  involved. Hardware dial: "Emulated".
- **Using a printer day to day, or running many printers on one computer:** level 2 chips
  where proven. Hardware dial: "Simulated".
- **Long test runs where heating, meshing or calibration is not under test:** level 4
  tweaks. Print dial: "Fast". Say which tweaks were on when reporting a result.
- **Testing what a tweak skips** (heating, probing, meshing, calibration, the first start):
  that tweak off.

The dials are presets for these settings: `print=accurate|balanced|fast` and
`hardware=emulated|mixed|simulated`. A dial reads "custom" once its settings are changed
one by one.
