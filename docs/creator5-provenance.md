# Where the FlashForge Creator 5 support comes from

The Creator 5 support (the Nations N32G455/N32G430 chip models, the Creator 5's GD32H737
mainboard, the TMC2209 on a chip's USART, the X2600 board and the eMMC tool) came to scribbler
as an outside contribution, ported onto the branch `pr1-creator5`. Before it was merged, every
added or changed line was reviewed against the open firmware it could have drawn on, and its
facts were checked against the chip vendors' own documents. This note records how, and what
was found.

## Method

Every added or changed hunk of the branch against its merge base (178 hunks, 2170 added lines in
`qemu/`, `tools/`, `host/core/src/cfg.rs` and `firmware.rs`; the JSON, model and build files
read by eye) was read beside the files of the open firmware it cites or could draw on:

- Kalico (GPL-3.0), https://github.com/FlashForge-C5-Modding-Group/kalico, commit
  `10201bc7361d079f87221bc928552dab7c2aed3e`: for the N32 chips `src/stm32/{n32g45x.c,
  n32g430.c, n32g430.h, n32g45x_adc.c, n32g455_gpio.c, n32g430_gpio.c, c5_eboard.c,
  c5_levelboard.c, c5_n32g45x_reset.c, n32g430_reset.c}` and `src/{c5_eboard.c,
  c5_levelboard.c}`; for the H737 `src/stm32/{c5_mainboardgd.c, gd32h7.c, gd32h7_serial.c,
  gd32h7_watchdog.c, gd32h7.h}` and `klippy/extras/temperature_mcu.py`;
- OpenCreator's file system (MIT), https://github.com/FlashForge-C5-Modding-Group/opencreator-fs,
  commit `019099810e84e99c4b49a887561377a674153900`: for the boot stage
  `fs/usr/data/opencreator/startup/scripts/08-mcu-wake.sh` and `config-docs/CREATOR5_MCU_WAKE.md`.

Three mechanical checks went with the reading:

1. A token-shingle comparison of the added code against all of Kalico's `src/` and `klippy/`
   and OpenCreator's `fs/` and `config-docs/` (10-token windows, comments stripped, at least two
   non-keyword identifiers per window), plus a 6-word comparison of comment text. The only
   shared code shingles are C/Python boilerplate (`for (i = 0; i < n; i++)`, `if __name__ ==
   "__main__"`, a `time.time()` loop); no shared comment runs.
2. The identifiers the added lines share with those Kalico files and that scribbler did not
   have before: 32, every one a vendor register or peripheral name (CNDTR, DIER, SMCR, RSEQ3,
   CTRL3, TIM1, TIM8, USART3, IWDG, ADC3, TIMER22 ...), a product or file name cited (eBoard,
   c5_eboard ...) or "resident" (also OpenCreator's word) - none of Kalico's own variable or
   function names.
3. Structure and order: scribbler's code is the device side (registers that answer), Kalico
   the driver side (code that writes them), so a shared sequence would show as an emulated
   routine replaying a driver's steps. Each candidate was looked at.

The facts were then checked against vendor documents (below) and against FlashForge's own
firmware files (their Intel HEX record addresses and the peripheral addresses in their literal
pools, read with a scanner of our own; nothing run). The expected values of the test vectors
(`tools/n32-vectors/`) come from vendor documents or from running the emulator under QEMU's
qtest accelerator, never from Kalico.

## Result: A 9, B 13, C 0

**A**: original expression from facts (no Kalico or OpenCreator source needed, or general
knowledge). **B**: facts taken from Kalico or OpenCreator, expression our own. **C**: expression
derived from Kalico - none found. No hunk reproduces Kalico's or OpenCreator's expression.

| Item | Class | Where (scribbler) | Facts, and where they came from |
|---|---|---|---|
| B1 | B | n32g4xx.h, n32g4xx.c: constants, memory map, file comment | clocks 144/128 MHz, USART1 interrupt 37/36, application addresses, peripheral bases, the clock-wait behaviour: Kalico `n32g430.h`, `n32g45x.c`, `c5_eboard.c`; independently V1-V4, V8-V10, and the first data record of FlashForge's `eBoard.hex`/`heaterBoard.hex` (0x08010000) and `levelBoard.hex` (0x08004000) |
| B2 | B | n32g4xx.c: FlashForge's boot stage | "Ready" banner, "A" answered 0x06, up to 4 s: OpenCreator `08-mcu-wake.sh`, `CREATOR5_MCU_WAKE.md` (MIT); 0x1234 in BKP data register 1 starts the application after a reset: Kalico `c5_n32g45x_reset.c`; the N32G430 stays after every reset: Kalico `n32g430_reset.c`. The model itself (banner timer, stub loop, VTOR, asynchronous start) has no Kalico counterpart |
| B3 | B | n32g4xx.c: timers | TIM1 counting the probe on PA12 (eBoard), TIM8 on PA0 AF8 (levelBoard), both at the system clock: Kalico `c5_eboard.c`, `c5_levelboard.c`; independently V9, V10, V12 |
| B4 | B | n32g4xx.c: DMA1 | CHSEL at +0x10, enable at +0xA8, request codes 0x18, 5, 11, 0x32, channels 5/2/3 and 1: Kalico `c5_eboard.c`, `c5_levelboard.c`, `n32g430.h`; independently V1-V3, V13, V20 |
| B5 | B | n32g4xx.c: USART2/USART3 | the eBoard's TMC2209 on USART3 (PB10), DMA channels 2/3, IDLE ending an answer, receive re-armed per request: Kalico `c5_eboard.c`; independently V5, V19-V21 |
| B6 | B | n32g4xx.c: converters | STS/CTRL2/RSEQ3/DAT/CTRL3 offsets and bits as Klipper's `n32g45x_adc.c` uses them (an upstream Klipper file); independently V4 |
| B7 | B | n32g4xx.c: dispatch, RCC/IWDG/BKP, reset values, system memory, interrupts | RCC reset values, UID at 0x1FFFF7E8 (an STM32F1's place, where Kalico's chip id reads it) and 0x1FFFF7F0 (Nations'), N32G430 GPIO registers: Kalico `chipid.c`, `n32g430.h`; independently V6-V8, V11, V22 |
| B8 | B | gd32h737.c/.h: Creator 5 USART0, DMA0 channel 0 interrupt, TIMER22, system memory base | Kalico `gd32h7_serial.c`, `c5_mainboardgd.c`; independently V15-V18; USART0 also seen with FlashForge's own `mainBoardGD.hex` in the emulator |
| B9 | B | gd32h737.c: the Creator 5's sampling routes | TIMER4 channels to converter groups and DMA0 channels, motor timers TIMER7/3/1: Kalico `c5_mainboardgd.c`. scribbler's table follows its own K3 model, not Kalico's route lists. No public vendor source (firmware configuration) |
| B10 | B | gd32h737.c: RCU_RSTSCK IRC32KSTB follows IRC32KEN | that the firmware waits for it: Kalico `gd32h7_watchdog.c`; independently V16 |
| B11 | B | gd32h737.c: system memory with the temperature calibration half-words | addresses 0x1FF0F7C0/C2 and their use: Kalico `klippy/extras/temperature_mcu.py`; independently V15. The values 819/671 are the datasheet's typical sensor (V23), not factory values (until 2026-12-04: 1650/1100, chosen) |
| B12 | B | printer_boards.c: `driver_uart_answer()`, `board_uart_out()` | TMC2209 framing and CRC (V19, already in scribbler); four drivers on one wire at one address, receive re-armed per request: Kalico `c5_eboard.c`. The 50 us answer delay, the clear on a sync byte and "the first driver is the wire's voice" are scribbler's design |
| B13 | B | cfg.rs: `N32G455_ADC` | the 40 pin -> (converter, input) pairs of Klipper's `src/stm32/n32g45x_adc.c` (upstream Klipper's table, as a fact), reshaped; independently V5 |
| B14 | B | (added after the review) printer_boards.c: the chips' temperatures and the Creator 5's odd inputs (`chip_heat`, `c5_sense_read`); n32g4xx.c `n32_pin_pwm()`; cfg.rs `c5_sense` | the sensors' lines V23, V24; PB0 = TIM3_CH3 V25 and the timer registers as V22's; that Kalico's hardware PWM drives PB0 by TIM3 channel 3: Kalico `src/stm32/hard_pwm.c`; which pins and sections (PA0 extruder_servo_value, PA1 motor_value with `[adc_temperature motor_current_sensor]`, PC1 adc_current_value, `[manual_stepper gear_stepper]`, `[output_pin A4988_REF]`, `[c5_board_fans]`): OpenCreator's and FlashForge's printer.cfg files; that FlashForge's screen program asks for query_adc and motor_value: strings in its firmwareExe. What those inputs are on, the warming figures and the A4988 reading (I Rs = VREF / 8, the A4988's usual current setting) are our guesses, said as such in cfg.rs |
| A1 | A | gd32f303.c/.h: family, glue, N32 hooks, `gd32_load_image()` (Intel HEX) | - |
| A2 | A | printer_boards.c: desc fields, firmware loading, `board_uart_out` registration | - |
| A3 | A | printer_boards.c: `driver_reply()` split out of `driver_answer()` | - |
| A4 | A | cfg.rs: describer plumbing, the Creator 5's end-switch case (FlashForge's printer.cfg), tests | - |
| A5 | A | firmware.rs: Intel HEX data records for the dictionary scan | - |
| A6 | A | models.json, boards.json, parts library, library_files.rs, cli main.rs, build.sh, the QEMU patch | - |
| A7 | A | chip-check.py: `wake()` | the line protocol is OpenCreator's (B2); the code is a small loop of our own |
| A8 | A | klipper-proto.py: a dictionary message word without "=" | an observed property of the firmware's dictionaries |
| A9 | A | c5-disk.py, qemu/hw/mips/x2600.c/.h, x2000*.c | no overlap with Kalico or OpenCreator; facts from the printer's eMMC and Ingenic's Linux kernel (GPL-2.0) |

Found while writing the vectors and fixed since: in half-duplex mode (USART3 CR3 HDSEL) the
echo of a datagram's sync byte was lost, because the board emptied the receiver after the
USART had already heard the byte (vector `tmc-read-half-duplex-polled`).

## Vendor references

Page numbers are the PDFs' physical pages.

- [N-UM] Nations, N32G45x Series User Manual V3.1.0 (2022-09-07):
  https://www.nationstech.com/uploads/%E9%80%9A%E7%94%A8MCU/N32G455/%E8%8A%AF%E7%89%87%E6%96%87%E6%A1%A3/%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C/EN_UM_N32G45x_Series_User_Manual.pdf
- [N-DS] Nations, N32G455 Series Datasheet V2.2.0 (2022-08-30):
  https://www.nationstech.com/uploads/%E9%80%9A%E7%94%A8MCU/N32G455/%E8%8A%AF%E7%89%87%E6%96%87%E6%A1%A3/%E6%95%B0%E6%8D%AE%E6%89%8B%E5%86%8C/EN_DS_N32G455_Series_Datasheet.pdf
  (the N32G457 Datasheet V2.2.0 at the same path with N32G457, for port F)
- [N-SDK] Nations N32G45x firmware library, CMSIS/device/n32g45x.h v1.0.3, n32g45x_dma.h,
  n32g45x_adc.h (community copy in RT-Thread):
  https://github.com/RT-Thread/rt-thread/tree/master/bsp/n32/n32gxx_lxx/libraries/N32G45x_Firmware_Library
- [N430-DS] Nations, N32G430 Series Datasheet V2.0.0; [N430-UM] N32G430 Series User Manual V2.0.0:
  https://www.nationstech.com/uploads/%E9%80%9A%E7%94%A8MCU/N32G430/%E8%8A%AF%E7%89%87%E6%96%87%E6%A1%A3/%E6%95%B0%E6%8D%AE%E6%89%8B%E5%86%8C/EN_DS_N32G430_Series_Datasheet.pdf,
  https://www.nationstech.com/uploads/%E9%80%9A%E7%94%A8MCU/N32G430/%E8%8A%AF%E7%89%87%E6%96%87%E6%A1%A3/%E7%94%A8%E6%88%B7%E6%89%8B%E5%86%8C/EN_UM_N32G430_Series_User_Manual.pdf
- [N430-SDK] Nations N32G430 firmware library (community copy): https://github.com/SoCXin/N32G430/tree/master/src/firmware
- [GD-DS] GigaDevice, GD32H737xx Datasheet Rev1.9:
  https://download.gigadevice.com/Datasheet/GD32H737xx%20Datasheet_Rev1.9.pdf
- [GD-SDK] GigaDevice GD32H7xx firmware library V1.4.0, community copies: gd32h7xx.h
  (https://github.com/betaflight/betaflight/blob/master/src/platform/GD32/startup/gd32h7xx.h),
  gd32h7xx_rcu.h (https://github.com/Ze-Hou/Multi_Function_Debugger/blob/HEAD/FIRMWARE/Include/gd32h7xx_rcu.h).
  The GD32H7xx User Manual could not be fetched.
- [RM0008] ST, RM0008 Rev 21 (STM32F10x reference manual):
  https://www.st.com/resource/en/reference_manual/rm0008-stm32f101xx-stm32f102xx-stm32f103xx-stm32f105xx-and-stm32f107xx-advanced-armbased-32bit-mcus-stmicroelectronics.pdf
- [TMC-API] Analog Devices TMC-API: https://github.com/analogdevicesinc/TMC-API/tree/master/tmc/ic/TMC2209
  (TMC2209.c, TMC2209_HW_Abstraction.h). The TMC2209 datasheet's "UART single wire interface"
  chapter is the primary source; it was not fetched in this review.
- [ST-LIS] ST, LIS2DW12 datasheet DS11811 Rev 9 (September 2024):
  https://www.st.com/resource/en/datasheet/lis2dw12.pdf

| # | Fact (items) | Status | Where |
|---|---|---|---|
| V1 | DMA1 channel block 0x14 apart from +0x08: CHCFG, TXNUM, PADDR, MADDR, CHSEL at +0x10 (B4) | confirmed | [N-UM] 8.5.8 DMA1_CHSELx p193, map Table 8-6 p187; [N-SDK] DMA_ChannelType |
| V2 | DMA_CHMAPEN at +0xA8, bit 0 MAP_EN (B4) | confirmed for the N32G45x; the N32G430 has none | [N-UM] 8.5.10 p196; [N430-UM] |
| V3 | Request codes TIM1_UP 0x18, USART3_TX 0x05, USART3_RX 0x0B (B4) | confirmed | [N-SDK] n32g45x_dma.h DMA1_REMAP_*; [N-UM] p194 |
| V4 | ADC1-4 bases 0x40020800/0C00/1800/1C00; STS/CTRL2/RSEQ3/DAT/CTRL3 offsets and bits; EXTRSEL 7 = software (B6) | confirmed (bit 2 is named ENCAL) | [N-SDK] n32g45x.h ADC_Module and bit masks, n32g45x_adc.h ADC_EXT_TRIGCONV_NONE |
| V5 | ADC pin -> input map (B13) | confirmed; PC0-3, PA2 are ADC12_INx and PE8, PD10-14 ADC34_INx (two converters each); PF2/PF4 only on the N32G457 (LQFP128) | [N-DS] Table 3-1 pp35-41 and notes 9/10 p41; N32G457 DS Table 3-1 p36; [N-UM] Figure 9-3 p202 |
| V6 | UID 96 bits at 0x1FFFF7F0 (B7) | confirmed; 0x1FFFF7E8 is the STM32F1's location, not Nations'; the flash-size word at 0x1FFFF7E0 is only in RM0008 | [N-UM] "Unique device serial number" p814; [N-SDK] UID_BASE; [RM0008] "Device electronic signature" |
| V7 | BKP 0x40006C00, DAT1 at +0x04; PWR 0x40007000 (B2, B7) | confirmed | [N-SDK] BKP_Module, PWR_BASE |
| V8 | Interrupts USART1 37, USART2 38, USART3 39, DMA1 ch1-7 11-17, TIM1_UP 25, TIM8_UP 44, TIM2-4 28-30, TIM5 50, TIM6 54, TIM7 55 (B1, B7) | confirmed (85 external interrupts; DMA1 ch8 = 76) | [N-SDK] n32g45x.h IRQn_Type |
| V9 | TIM1_ETR on PA12 (B3) | confirmed | [N-DS] Table 3-1 p39 |
| V10 | 144 MHz system clock, APB2 72 MHz, APB1 36 MHz; RCC_CFG2 bit 29 TIMCLKSEL (1 = SYSCLK for TIM1/8) (B1, B3) | confirmed | [N-DS] 2.4 p13; [N-UM] RCC_CFG2 p128 (map p105); [N-SDK] RCC_CFG2_TIMCLKSEL |
| V11 | N32G430 GPIO A-D at 0x40023400.., PMODE..PBC 0x28, DS 0x2C (B1, B7) | confirmed | [N430-SDK] GPIO_Module; [N430-UM] pp133-141, memory map p31 |
| V12 | N32G430 TIM8_ETR on PA0, AF8 (B3) | confirmed | [N430-UM] Table 5-13 p117; [N430-DS] Table 3-1 p35 |
| V13 | N32G430 USART1 0x40013800 / IRQ 36; DMA ch1 IRQ 11; CHSEL at +0x10; TIM8_UP code 0x32 (B1, B4) | confirmed | [N430-SDK] n32g430.h, n32g430_dma.h DMA_REMAP_TIM8_UP; [N430-UM] vector table pp179-180, DMA_CHSELx pp205-206 |
| V14 | N32G430F8: 128 MHz, 64 KiB flash, 16 KiB SRAM (B1) | confirmed | [N430-DS] p1, selection table p10 |
| V15 | GD32H737 TS_CAL1 at 0x1FF0F7C0 (25 C), TS_CAL2 at 0x1FF0F7C2 (-40 C), raw at VREFP 3.3 V (B11) | confirmed (the values 1650/1100 are ours) | [GD-DS] 4.18 Table 4-49 p141 |
| V16 | RCU_RSTSCK = RCU + 0x74, IRC32KEN bit 0, IRC32KSTB bit 1 (B10) | confirmed (firmware library copy) | [GD-SDK] gd32h7xx_rcu.h |
| V17 | USART0 0x40011000; TIMER22 0x4000E000, 32-bit; USART0 IRQ 37, DMA0 ch0 11, ch1 12 (B8) | confirmed | [GD-DS] Table 2-2 p22, p95; [GD-SDK] gd32h7xx.h |
| V18 | System memory at 0x1FF00000 (B8, B11) | base confirmed; size not (the table's end address is misprinted): 128 KiB is our choice | [GD-DS] Table 2-2 p24 |
| V19 | TMC2209 UART: read 4 bytes (0x05, node, reg, CRC), write 8 (reg or 0x80, data MSB first), reply 8 with 0xFF; CRC-8 poly 0x07 reflected; IFCNT 0x02, IOIN 0x06 VERSION bits 31:24 (B12) | confirmed from ADI's code; VERSION = 0x21 is the datasheet's | [TMC-API] TMC2209.c, TMC2209_HW_Abstraction.h |
| V20 | STM32F1 DMA1 map: TIM1_UP ch5, USART3_TX ch2 / RX ch3, USART2_TX ch7 / RX ch6; CCR bits; ISR/IFCR (B4, B5) | confirmed | [RM0008] Table 78 p282, 13.4.1-13.4.3 pp284-287 |
| V21 | USART SR TXE 7, TC 6, RXNE 5, IDLE 4 (IDLE cleared by SR-then-DR read; RXNE/TC by writing 0); CR1 UE 13, IDLEIE 4, TE 3, RE 2; CR3 DMAT 7, DMAR 6, HDSEL 3 (B5) | confirmed | [RM0008] 27.6.1 pp818-819, 27.6.4 pp821-822, 27.6.6 p825 |
| V22 | TIM SMCR ECE 14, DIER UDE 8 / UIE 0, EGR UG 0; RCC reset values (CR 0x83, AHBENR 0x14) (B3, B7) | confirmed | [RM0008] 14.4 pp342-348, 15.4.3-15.4.6 pp407-412; RCC chapter |
| V23 | GD32H737 temperature sensor: V25 0.66 V typical, Avg_Slope +1.84 mV/C (the calibration words 819/671, the model's readings: B11, B14) | confirmed (typical values, by characterisation) | [GD-DS] 4.18 Table 4-48 p141 |
| V24 | N32G455 temperature sensor on ADC1_IN16; V30 1.32 V typical at 30 C, Avg_Slope -4.1 mV/C (B14) | confirmed; Kalico's `temperature_mcu.py` takes 1.32 V for 25 C, so Klipper shows the chip 5 C cooler (on the real chip too) | [N-DS] 2.27 p27, 4.3.25 Table 4-50 p78 |
| V25 | N32G455 PB0's alternate function TIM3_CH3 (B14) | confirmed | [N-DS] Table 3-1 p37 |
| V26 | N32G455 SPI1 0x40013000, SPI2 0x40003800, SPI3 0x40003C00; SPI1_NSS/SCK/MISO/MOSI on PA4/PA5/PA6/PA7 (the accelerometer, below) | confirmed | [N-DS] memory map p12, Table 3-1 p36; [N-UM] memory map p49 |
| V27 | SPI registers CTRL1 0x00, CTRL2 0x04, STS 0x08, DAT 0x0C, CRCPOLY 0x10 (reset 7), I2SPREDIV 0x20 (reset 2); CTRL1 CLKPHA 0, CLKPOL 1, MSEL 2, BR 5:3, SPIEN 6, LSBFF 7, SSEL 8, SSMEN 9, DATFF 11; STS RNE 0, TE 1, OVER 6, BUSY 7, reset 0x0002; OVER cleared by reading DAT then STS (the accelerometer, below) | confirmed | [N-UM] 21.5.1-21.5.6 pp582-587, 21.3.7 p568 |
| V28 | LIS2DW12: WHO_AM_I (0Fh) 0x44; with the FIFO on, OUT (28h-2Dh) gives the oldest sample and an auto-incremented read rolls back from 0x2D to 0x28; 32 samples; SPI read: bit 7 of the first byte (the accelerometer, below) | confirmed | [ST-LIS] 5.3 p23, 6.2.1, register 0Fh p35 |

## What rests on firmware behaviour, not on a document

No vendor document can say how a particular firmware uses the hardware. These facts come from
how the Creator 5's firmware and FlashForge's boot stage behave, and can be confirmed from
FlashForge's own firmware run in the emulator (`-d unimp`, a write trace):

- the boot stage's behaviour (B2; its line protocol is OpenCreator's, MIT);
- which timers and pins count the probe frequency (B3);
- which converter the firmware uses for a pin that is on two (B13);
- the mainboard's sampling routes and motor timers (B9): log its TRIGSEL (0x40018400) and
  DMAMUX writes and decode them with the GD32H7xx user manual's TRIGSEL tables;
- the TMC wiring (four drivers, one wire, one address) and the receive-per-request behaviour
  (B12); whether FlashForge's own build sets USART3's HDSEL (its CR3 write);
- that the firmware waits for IRC32KSTB (B10).

## Licences

- scribbler's QEMU code (`qemu/hw/arm/n32g4xx.c` and the rest of `qemu/hw/`) is
  GPL-2.0-or-later.
- Kalico is GPL-3.0. It was used only for facts (register addresses and bits, which channel
  and pin the firmware uses), never for expression: no code or comment text was copied or
  translated.
- OpenCreator's file system is MIT (its root LICENSE); its wake script and notes are cited for
  the boot stage's line protocol.
- The N32G455 analogue pin table (`N32G455_ADC` in cfg.rs) is the content of Klipper's
  `src/stm32/n32g45x_adc.c` table, taken as a table of hardware facts and checked against the
  N32G455 datasheet.
- The test vectors and their runner (`tools/n32-vectors/`) were written for scribbler from vendor
  documents and the emulator's observed behaviour; they contain no third-party code.

## Later: the eddy pins (2026-12-04)

The model of the Creator 5's two eddy sensors (printer_boards.c `eddy_tip()`, `eddy_count_hz()`;
cfg.rs `creator5_eddy()`) was written for scribbler from facts, in our own words; no Kalico code
was copied or translated. Facts and where they came from:

| Fact | Source |
|---|---|
| The eBoard counts the probe's oscillator with TIM1 in external-clock mode on PA12 (ARR 499: an update each 500 edges) and has the update's DMA request copy TIM8's free-running count (144 MHz) - so it reads the chip's clock over 500 swings; the levelBoard the same with TIM8 on PA0 (ARR 500) and TIM1 at 128 MHz | Kalico `src/stm32/c5_eboard.c`, `src/stm32/c5_levelboard.c` (already B3) |
| Both firmwares watch that count for a change against a baseline taken while it has stood still (median/MAD of 11, 2 s): the eBoard triggers on a drop of 20 counts (a rising frequency), the levelBoard on a change of 25 either way; with no counts the eBoard reads "triggered", the levelBoard "open"; a count must come within 0xffff of the chip's clock (so the oscillator must swing faster than about 1.1 MHz) | Kalico `src/c5_eboard.c`, `src/c5_levelboard.c`, `src/c5_endstop.c` |
| The probe is a pin on the bare carriage ([probe] pin `^!eboard:PG0`, a virtual pin of the eBoard's firmware, x_offset -13, z_offset 0), the levelBoard is read as `[e_stop X/Y/Z]` on `levelboard:PD0` | OpenCreator `printer.probe.cfg`, `printer.base.cfg` (MIT) |
| The levelBoard is a round cup the offset calibration touches on its bottom (Z first), then on its wall from the middle outwards (X+, Y+, X-, Y-, up to 10 mm, 0.6 mm over the bottom); the bare carriage's pin measures the same cup ("station"), each head's nozzle at station_x + tool_fixture_shift_x; the plate covers it (the pin's heights at X43/Y226 and at the cup differ by 0.8 mm or more only with the plate off) | Kalico `klippy/extras/creator5_toolchanger.py`; OpenCreator `config-docs/CREATOR5_TOOLCHANGER.md`, `printer.creator5.cfg` (t0..t3_measure_x/y/z, station_x/y) |
| `[ff_eddy]` only sets the threshold at connect; GET_BASIC_PARAM_* (value = baseline, diff = |count - baseline|; it also restarts the calibration) and REMOVE_PEEL_* are manual | Kalico `klippy/extras/ff_eddy.py`; OpenCreator `CREATOR5_TOOLCHANGER.md` |

Not from any source (guesses, said so in the description's guesses): the frequencies (2.0 and
2.2 MHz), 60 kHz for each millimetre pushed in, the cup's radius (4 mm for a tip's middle),
its depth (1 mm under the bed's top) and wall (1 mm), that the pin feels only a push from below,
and the pin's place taken from the factory pair (t0_measure - station) rather than [probe]'s
y_offset.

## Later: the tool docks and the mainboard's motors (2026-12-04)

The docks (printer_boards.c `c5_pins()`, `c5_docks_carriage()`, `c5_lock_step()`; cfg.rs, the
`[creator5_toolchanger]` docks) and the mainboard's motors (`rotor_turn()`, `rotor_steps()`,
gd32h737.c `h7_coil_volts()`'s Creator 5 branch; cfg.rs the sense scale, the frame, the X
switch's polarity) were written for scribbler from facts, in our own words; no Kalico code was
copied or translated. Facts and where they came from:

| Fact | Source |
|---|---|
| Each head has a holder switch (`[gcode_button extruder_posN]`) and a mount/grab switch (`extruder_grabN`), on the heaterBoard, `^!` (closed = low); a head is attached when its grab switch is closed and its holder switch open, docked the other way round, and both closed is "the carriage resting on a docked head"; the four holders' X/Y (tN_dock_x/y), the approach along +X, MOTOR_GRAB / MOTOR_GRAB2 / MOTOR_RELEASE as the lock's turns | Kalico `klippy/extras/creator5_toolchanger.py`; OpenCreator `printer.creator5.cfg`, `printer.motor.cfg`, `config-docs/CREATOR5_TOOLCHANGER.md` (MIT) |
| The lock's motor is `[manual_stepper gear_stepper]` on the eBoard (step PC14, dir PA2, end switch `!PC15` at the open end); it turns +0.07 to lock, +0.03 more, and back to its switch to release | OpenCreator `printer.motor.cfg` |
| Kalico's mainboard keeps its motors' step/direction "pins" (port J) inside the firmware and runs field-oriented control with a speed loop and a back-EMF observer; its motor timers count up (CAR 14999) in composite PWM mode, a channel high from CV to COMV_ADD, half the period at 7500 | Kalico `src/stm32/c5_mainboardgd.c` (`setup_pwm_timer()`, `write_control_output()`), `src/c5_mclib.c` (`pwm_phase()`, the observer), `src/stm32/c5_mainboardgd_gpio.c` (virtual port J) |
| The current sense: 4096 of the converter's counts for 1.1 A, the zero level learned from the first 2000 samples (8192 nominal) | Kalico `src/c5_mclib.c` (`c5_mclib_acq_init()`, `c5_mclib_acquire()`) |
| Kalico sets up the configuration's extras before the toolhead's axes; a pin shared under `[duplicate_pin_override]` is given its first user's parameters - so X's switch (`endstop_pin: PA15`) is read with `[hd_home X]`'s `!PA15` | Kalico `klippy/printer.py` (`_read_config()`), `klippy/pins.py` (`lookup_pin()`); OpenCreator `printer.base.cfg`, `printer.override.cfg` |

Not from any source (guesses, said so in the description's guesses or the code): the holder
tolerances (2 mm in Y, 1 mm short in X), where in its turn the lock takes hold (half its first
turn) and where its end switch closes (a quarter of that from the open end), its stroke (12/7 of
the first turn), the rotor's inertia (2e-5 kg m^2) and friction (2e-4 N m s/rad), the frame half
a millimetre beyond the configured travel, the build plate's thickness (1 mm).

## Later: the eBoard's accelerometer (2026-12-04)

The N32G455's SPI (n32g4xx.c, "SPI"), the LIS2DW12 on the eBoard's SPI1 (printer_boards.c: the
existing LIS2DW12 model, now with the read address rolling back from 0x2D to 0x28 while its queue
is on, and a description's own resonances, "hz"; cfg.rs: an `[lis2dw]` on a hardware `spi_bus`)
and the vector cases `tools/n32-vectors/n32g455-spi.json` were written for scribbler from facts,
in our own words; no Kalico code was copied or translated. The register facts are V26-V28 above.
Facts about the printer and its firmware, and where they came from:

| Fact | Source |
|---|---|
| The accelerometer is `[lis2dw]` with `cs_pin: eboard:PA4`, `spi_bus: spi1`, `spi_speed: 4000000`, `axes_map: -x, z, y` (the chip's y points up); `[resonance_tester]` uses it for both axes (`accel_chip: lis2dw`, probe point 130,130,100); `[stepper_resonance_tester]` and the VFA macros use it too | OpenCreator `printer.vibration.cfg` (MIT) |
| Kalico's `spi1` on an STM32F1-style chip (the N32G455 build) is PA6/PA7/PA5 (MISO, MOSI, SCK); a transfer writes DAT, waits for RNE, reads DAT, and at the end waits for TE with BUSY clear; on the N32G45x it waits 1 us after changing CTRL1 | Kalico `src/stm32/spi.c` |
| Kalico's host side speaks SPI mode 3, checks WHO_AM_I = 0x44, writes CTRL2 0x06, CTRL6 0x34, FIFO_CTRL 0xC0 and CTRL1 0x94 (1600 a second, 14 bits, +-16 g), each read back; its firmware asks FIFO_SAMPLES (count in bits 5-0, overrun in bit 6) and reads eight measurements in one transfer of 48 bytes from 0x28 when at least eight are queued, sent with the newer sensor_bulk messages | Kalico `klippy/extras/lis2dw.py`, `src/sensor_lis2dw.c` |

Not from any source (guesses, said so in the description's guesses): the carriage's resonances,
50 Hz in X and 40 Hz in Y (no measurement of a real Creator 5 seen; the simulator's default for
other printers is 52/43), and its damping (the simulator's 0.07 for every printer).

## Later: the four chips simulated (2026-12-04)

The simulated chips' models of Kalico's Creator 5 builds (qemu/hw/arm `klipper_sim_c5.c.inc`,
`klipper_sim_c5_board.c.inc`, tests `klipper_sim_c5_test.c.inc`) were written for scribbler
from facts, in our own words; no Kalico code was copied or translated. Facts and where they came
from:

| Fact | Source |
|---|---|
| The four builds' commands, responses, constants (C5_MAINBOARD_STEP_BOTH_EDGE, C5_EBOARD_TMC_UART), pins (PG0 and PD0 named on their own) and move queues (4096, the levelBoard 3712) | the builds' own dictionaries; the emulated chips' answers |
| The eBoard's and levelBoard's detectors: a sample each 500 (eBoard) or 501 (levelBoard) swings of the coil, the chip's clock between two; a ring of 11 looked at every 500 us; median and median absolute deviation; 2 s standing still (deviation 2 or less) before the baseline is the running average (a quarter of each sample) and the threshold three times the noise (eBoard -20..-60, levelBoard 20..60); a smoothing of a quarter in sixteenths; eBoard low at or below the threshold four samples running, high 2 above it for three; levelBoard low at or above it four running, high 2 below for three; 150+ fifteen times running: low at once; a moderate change held 200 (eBoard: the new baseline) or 100 samples (levelBoard: the new reference); the eBoard calibrates again and again, the levelBoard once; the eBoard's pin low with fewer than two samples or none for 5 ms; homing arms (eBoard: low, smoothing cleared) or ends (levelBoard: high); GET_BASIC_PARAM, REMOVE_PEEL, endstop_recover_state, set_trigger_threshold (the eBoard refuses beyond +-200) | Kalico `src/c5_eboard.c`, `src/c5_levelboard.c`, `src/c5_endstop.c`, `src/stm32/c5_eboard.c`, `src/stm32/c5_levelboard.c` |
| c5_tmc_uart_send: bus 0 only, a write of 8 or a read of 4 (answered 8); the reply is what the receiver caught - the request's echo and the driver's answer | Kalico `src/stm32/c5_eboard.c` |
| pa_action 11 stops the counter while the extruder driver's load figure is sampled; another action starts it again; get_emcu_pa_value answers a verdict | Kalico `src/c5_eboard.c` |
| config_mclib's motor 3 is refused ("Unsupported mainBoardGD motor"), above 3 or without an inductance "Invalid mclib configuration"; mclib_query_status / _slip_event / _timing answer with mclib_status, mclib_slip_event (valid 0 when none), and mclib_timing + mclib_timing_run + mclib_quality | Kalico `src/c5_mainboardgd.c` |
| The LIS2DW's stream: FIFO_SAMPLES (0x2F, count bits 5-0, overrun bit 6) each rest_ticks; at 48 bytes or more one read of 48 from 0x28; status with the queue's bytes | Kalico `src/sensor_lis2dw.c` |
| The mainboard reads its temperature sensor's calibration words with debug_read at 0x1FF0F7C0/2 | the emulated chip's tap |

What the models leave out (said in the file): the mainboard's motor control - a simulated mainboard
is a perfect motor controller, each step a microstep of the rotor (no slip, stall or coil current);
the flow calibration's load comparison (always 0); the LIS3DH and I2C variants.
