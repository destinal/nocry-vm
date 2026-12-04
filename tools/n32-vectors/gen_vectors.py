#!/usr/bin/env python3
"""Write the Creator 5 chip models' vector files (*.json beside this file; run_vectors.py runs them).

Expected values come from the vendors' documents (cited in each case's "source"; the list of
documents is in docs/creator5-provenance.md) and, where a value is the emulator's own design
(the board's answer delay, the chip's unique number ...), from the model's observed behaviour,
marked "observed".  Written for scribbler from vendor documents and the model's own behaviour.
usage: python3 -I tools/n32-vectors/gen_vectors.py
"""
import json, os

HERE = os.path.dirname(os.path.abspath(__file__))


def tmc_crc(data):
    """TMC2209 datasheet, UART interface, CRC: CRC-8, polynomial x^8+x^2+x+1, bits LSB first."""
    crc = 0
    for byte in data:
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xff if (crc >> 7) ^ (byte & 1) else (crc << 1) & 0xff
            byte >>= 1
    return crc


def tmc_read(node, reg):
    d = bytes([0x05, node, reg])
    return d + bytes([tmc_crc(d)])


def tmc_write(node, reg, value):
    d = bytes([0x05, node, reg | 0x80]) + value.to_bytes(4, 'big')
    return d + bytes([tmc_crc(d)])


def tmc_reply(reg, value):
    d = bytes([0x05, 0xff, reg]) + value.to_bytes(4, 'big')
    return d + bytes([tmc_crc(d)])


# ---- N32G455 (STM32F1 register map) ----
USART3, USART1 = 0x40004800, 0x40013800
SR, DR, BRR, CR1, CR2, CR3 = 0x00, 0x04, 0x08, 0x0c, 0x10, 0x14
UE, TE, RE, IDLEIE, RXNEIE = 1 << 13, 1 << 3, 1 << 2, 1 << 4, 1 << 5
HDSEL, DMAR, DMAT = 1 << 3, 1 << 6, 1 << 7
S_IDLE, S_RXNE, S_TC, S_TXE = 1 << 4, 1 << 5, 1 << 6, 1 << 7
DMA1 = 0x40020000
ISR, IFCR = 0x00, 0x04


def ch(n, reg):
    """DMA1 channel n (1..8): CCR +0, CNDTR +4, CPAR +8, CMAR +0xc, request select +0x10."""
    return DMA1 + 0x08 + 0x14 * (n - 1) + reg


CCR, CNDTR, CPAR, CMAR, CHSEL = 0x0, 0x4, 0x8, 0xc, 0x10
EN, TCIE, DIR, CIRC, MINC = 1, 1 << 1, 1 << 4, 1 << 5, 1 << 7
PSIZE16, MSIZE16 = 1 << 8, 1 << 10
NVIC_ISPR = 0xe000e200
SRAM = 0x20000000
IOIN, IFCNT, GCONF = 0x06, 0x02, 0x00

G455_DESC = {"name": "vectors-n32g455", "kinematics": "corexy",
             "mcus": [{"name": "eboard", "family": "n32g455"}],
             "drivers": [{"tx": "0:PB10", "rx": "0:PB10", "version": 0x21}]}


def bytes_steps(addr, data):
    return [["w", 1, addr + i, b] for i, b in enumerate(data)]


def dr_reads(data):
    return [["r", 4, USART3 + DR, b] for b in data]


def nvic_pending(irq, on):
    return ["r", 4, NVIC_ISPR + 4 * (irq // 32), (1 << (irq % 32)) if on else 0, 1 << (irq % 32)]


def usart3_tmc():
    req, rep = tmc_read(0, IOIN), tmc_reply(IOIN, 0x21 << 24 | 0x40)
    wr = tmc_write(0, GCONF, 0x00000005)
    cases = []
    on = [["w", 4, USART3 + CR1, UE | TE | RE]]
    cases.append({
        "id": "usart3-reset-state",
        "about": "USART3 after reset: transmitter empty and done, nothing received, controls 0",
        "source": "RM0008 USART_SR reset value 0x00C0 (TXE, TC); controls reset to 0",
        "steps": [["r", 4, USART3 + SR, S_TXE | S_TC], ["r", 4, USART3 + CR1, 0], ["r", 4, USART3 + CR3, 0]]})
    cases.append({
        "id": "tmc-read-half-duplex-polled",
        "about": "USART3 in half-duplex (CR3 HDSEL): a 4-byte TMC2209 read request written byte by byte to DR "
                 "comes back on the receiver (the one wire), then the driver's 8-byte reply ~50 us later; "
                 "IDLE once the line is quiet; reading SR then DR clears IDLE",
        "source": "TMC2209 datasheet (UART: read access datagram, reply with master address 0xFF, IOIN VERSION=0x21); "
                  "RM0008 USART half-duplex, SR flags; reply delay and receive FIFO depth: observed (our board's design)",
        "steps": on + [["w", 4, USART3 + CR3, HDSEL]] + [["w", 4, USART3 + DR, b] for b in req] +
                  [["r", 4, USART3 + SR, S_TXE | S_TC | S_RXNE, S_TXE | S_TC | S_RXNE]] + dr_reads(req) +
                  [["r", 4, USART3 + SR, S_TXE | S_TC, S_RXNE | S_TXE | S_TC],
                   ["step", 40000], ["r", 4, USART3 + SR, 0, S_RXNE],
                   ["step", 20000], ["r", 4, USART3 + SR, S_RXNE, S_RXNE | S_IDLE],
                   ["step", 200000], ["r", 4, USART3 + SR, S_RXNE | S_IDLE, S_RXNE | S_IDLE]] + dr_reads(rep) +
                  [["r", 4, USART3 + SR, 0, S_RXNE | S_IDLE]]})
    cases.append({
        "id": "tmc-read-full-duplex-echo-once",
        "about": "the same request with CR3 = 0 (no HDSEL): the board puts the request on the receiver itself "
                 "(the one wire joins TX and RX) - the chip hears it exactly once, then the reply",
        "source": "TMC2209 datasheet single-wire UART; observed (our board's design: echo exactly once)",
        "steps": on + [["w", 4, USART3 + DR, b] for b in req] + [["step", 300000]] + dr_reads(req + rep) +
                  [["r", 4, USART3 + SR, 0, S_RXNE]]})
    cases.append({
        "id": "tmc-write-then-ifcnt",
        "about": "an 8-byte write datagram (GCONF = 5: its data holds a 0x05 that is not a sync byte) is taken "
                 "whole; IFCNT then reads 1 and GCONF reads 5",
        "source": "TMC2209 datasheet: write access datagram, IFCNT counts successful writes, framing by length",
        "steps": on + [["w", 4, USART3 + CR3, 0]] + [["w", 4, USART3 + DR, b] for b in wr] +
                  [["step", 300000]] + dr_reads(wr) + [["r", 4, USART3 + SR, 0, S_RXNE]] +
                  [["w", 4, USART3 + DR, b] for b in tmc_read(0, IFCNT)] + [["step", 300000]] +
                  dr_reads(tmc_read(0, IFCNT) + tmc_reply(IFCNT, 1)) +
                  [["w", 4, USART3 + DR, b] for b in tmc_read(0, GCONF)] + [["step", 300000]] +
                  dr_reads(tmc_read(0, GCONF) + tmc_reply(GCONF, 5))})
    cases.append({
        "id": "tmc-stale-cleared-at-request",
        "about": "a reply the chip did not read is dropped when the next request's sync byte goes out: "
                 "after the second request only its own echo and reply are there",
        "source": "observed (our board's design: the receiver is emptied when a datagram starts)",
        "steps": on + [["w", 4, USART3 + CR3, 0]] + [["w", 4, USART3 + DR, b] for b in req] +
                  [["step", 300000]] + [["w", 4, USART3 + DR, b] for b in tmc_read(0, IFCNT)] +
                  [["step", 300000]] + dr_reads(tmc_read(0, IFCNT) + tmc_reply(IFCNT, 0)) +
                  [["r", 4, USART3 + SR, 0, S_RXNE]]})
    cases.append({
        "id": "tmc-byte-between-datagrams",
        "about": "a byte that is not 0x05 where a datagram would start is echoed but begins nothing; "
                 "a request after it is answered normally",
        "source": "TMC2209 datasheet (sync nibble); observed (our board's design)",
        "steps": on + [["w", 4, USART3 + CR3, 0], ["w", 4, USART3 + DR, 0x00]] + dr_reads(b'\x00') +
                  [["w", 4, USART3 + DR, b] for b in req] + [["step", 300000]] + dr_reads(req + rep)})
    cases.append({
        "id": "tmc-receiver-off",
        "about": "with the receiver off (CR1 RE = 0) nothing is received, not even the echo; the request still "
                 "reaches the driver but its reply is lost",
        "source": "RM0008 (RE); observed",
        "steps": [["w", 4, USART3 + CR1, UE | TE], ["w", 4, USART3 + CR3, HDSEL]] +
                 [["w", 4, USART3 + DR, b] for b in req] + [["step", 300000], ["r", 4, USART3 + SR, 0, S_RXNE]]})
    cases.append({
        "id": "tmc-read-by-dma",
        "about": "the same exchange by DMA: channel 2 (USART3 TX, memory to peripheral) sends 4 bytes from RAM "
                 "as soon as CR3 DMAT is set; channel 3 (USART3 RX) stores echo and reply (12 bytes) into a "
                 "16-byte buffer, leaving CNDTR = 4; channel 2 ends with CNDTR 0 and its complete flag; "
                 "USART3's interrupt (39) is pending with IDLEIE once the line goes quiet",
        "source": "RM0008 DMA1 request map (USART3_TX ch2, USART3_RX ch3), CCR bits, ISR layout; TMC2209 "
                  "datasheet; NVIC ISPR (ARMv7-M ARM). Selection codes 5/11 and the +0xA8 enable are written as "
                  "firmware does but the N32G455's channels are the F1's fixed ones (observed: codes ignored)",
        "steps": bytes_steps(SRAM + 0x100, req) + [
            ["w", 4, DMA1 + 0xa8, 1],
            ["w", 4, ch(3, CPAR), USART3 + DR], ["w", 4, ch(3, CMAR), SRAM + 0x200], ["w", 4, ch(3, CNDTR), 16],
            ["w", 4, ch(3, CHSEL), 11], ["w", 4, ch(3, CCR), MINC | EN],
            ["w", 4, ch(2, CPAR), USART3 + DR], ["w", 4, ch(2, CMAR), SRAM + 0x100], ["w", 4, ch(2, CNDTR), 4],
            ["w", 4, ch(2, CHSEL), 5], ["w", 4, ch(2, CCR), MINC | DIR | TCIE | EN],
            ["w", 4, USART3 + CR1, UE | TE | RE | IDLEIE], ["w", 4, USART3 + CR3, HDSEL | DMAT | DMAR],
            ["r", 4, ch(2, CNDTR), 0], ["r", 4, DMA1 + ISR, 0x3 << 4, 0x3 << 4],
            ["step", 300000],
            ["r", 4, ch(3, CNDTR), 4], ["r", 4, USART3 + SR, S_IDLE, S_IDLE], nvic_pending(39, True)] +
            [["r", 1, SRAM + 0x200 + i, b] for i, b in enumerate(req + rep)] +
            [["w", 4, DMA1 + IFCR, 0xf << 4], ["r", 4, DMA1 + ISR, 0, 0xf << 4],
             ["r", 4, ch(2, CHSEL), 5], ["r", 4, ch(3, CHSEL), 11]]})
    return {"suite": "N32G455 USART3 and the TMC2209 on its one wire (eBoard)", "desc": G455_DESC, "cases": cases}


def dma_g455():
    cases = [{
        "id": "dma-registers-read-back",
        "about": "channel registers read back as written (CNDTR 16 bits); ISR starts 0; IFCR clears by writing 1",
        "source": "RM0008 DMA registers; N32G45x RM DMA_CHSELx at +0x10 of a channel",
        "steps": [["w", 4, ch(5, CPAR), 0x40013424], ["w", 4, ch(5, CMAR), SRAM + 0x40], ["w", 4, ch(5, CNDTR), 0x12345],
                  ["w", 4, ch(5, CHSEL), 0x18], ["w", 4, ch(5, CCR), 0x2920],
                  ["r", 4, ch(5, CPAR), 0x40013424], ["r", 4, ch(5, CMAR), SRAM + 0x40], ["r", 4, ch(5, CNDTR), 0x2345],
                  ["r", 4, ch(5, CHSEL), 0x18], ["r", 4, ch(5, CCR), 0x2920], ["r", 4, DMA1 + ISR, 0]]}]
    # TIM1 counts edges on PA12 (external clock mode 2) at the coil's 1 MHz; ARR 499: an update every 500 us;
    # its DMA request (channel 5 on the F1's map) copies TIM8's free-running count into RAM, circularly
    desc = dict(G455_DESC, coils=[{"pin": "0:PA12", "hz": 1000000}])
    TIM1, TIM8 = 0x40012c00, 0x40013400
    cases.append({
        "id": "tim1-etr-update-dma-snapshot",
        "desc": desc,
        "about": "TIM1 in external clock mode 2 (SMCR ECE) counts the 1 MHz the board puts on PA12 (TIM1_ETR); "
                 "with ARR = 499 it updates every 500 us; UDE makes each update a DMA request, served by channel 5, "
                 "which copies TIM8's count (TIM8 free-running at the 144 MHz processor clock, PSC 0) into RAM; "
                 "the channel is circular with CNDTR 1, so it stays 1 and its complete flag (ISR bit 17) is set",
        "source": "RM0008 TIM external clock mode 2, DMA request map (TIM1_UP ch5); N32G45x datasheet TIM1_ETR = PA12; "
                  "clock rates: observed (TIM1/TIM8 at the processor clock as the Creator 5 firmware selects)",
        "steps": [["w", 4, ch(5, CPAR), TIM8 + 0x24], ["w", 4, ch(5, CMAR), SRAM + 0x40], ["w", 4, ch(5, CNDTR), 1],
                  ["w", 4, ch(5, CHSEL), 0x18], ["w", 4, ch(5, CCR), 0x2920 | TCIE | EN],
                  ["w", 4, TIM8 + 0x28, 0], ["w", 4, TIM8 + 0x2c, 0xffff], ["w", 4, TIM8 + 0x00, 1],
                  ["w", 4, TIM1 + 0x28, 0], ["w", 4, TIM1 + 0x2c, 499], ["w", 4, TIM1 + 0x08, 1 << 14],
                  ["w", 4, TIM1 + 0x0c, 1 << 8], ["w", 4, TIM1 + 0x14, 1], ["w", 4, TIM1 + 0x00, 1],
                  ["step", 250000], ["r", 4, TIM1 + 0x24, 250], ["r", 4, DMA1 + ISR, 0, 0x2 << 16],
                  ["step", 260000], ["r", 4, DMA1 + ISR, 0x2 << 16, 0x2 << 16], ["r", 4, ch(5, CNDTR), 1],
                  ["r", 2, SRAM + 0x40, (500 * 144) & 0xffff],
                  nvic_pending(15, True)]})
    return {"suite": "N32G455 DMA1 and TIM1's edge counting", "desc": G455_DESC, "cases": cases}


def timers_g455():
    TIM2, TIM1 = 0x40000000, 0x40012c00
    return {"suite": "N32G455 timers (STM32F1 layout)", "desc": G455_DESC, "cases": [
        {"id": "tim2-counts-at-72mhz-over-psc",
         "about": "TIM2 with PSC 71 counts 1 MHz (72 MHz timer clock: APB1 x2); EGR UG restarts the count",
         "source": "RM0008 TIMx CNT/PSC/ARR/EGR; N32G455 clock tree (144 MHz, APB1 timers at 72 MHz) - datasheet",
         "steps": [["w", 4, TIM2 + 0x28, 71], ["w", 4, TIM2 + 0x2c, 0xffff], ["w", 4, TIM2 + 0x00, 1],
                   ["step", 1000000], ["r", 4, TIM2 + 0x24, 1000], ["w", 4, TIM2 + 0x14, 1],
                   ["r", 4, TIM2 + 0x24, 0], ["r", 4, TIM2 + 0x14, 0], ["step", 5000], ["r", 4, TIM2 + 0x24, 5]]},
        {"id": "tim1-counts-at-144mhz-over-psc",
         "about": "TIM1 with PSC 143 counts 1 MHz (TIM1/TIM8 on the processor clock)",
         "source": "observed (the Creator 5 firmware selects the system clock for TIM1/TIM8: RCC CFG2 bit 29)",
         "steps": [["w", 4, TIM1 + 0x28, 143], ["w", 4, TIM1 + 0x2c, 0xffff], ["w", 4, TIM1 + 0x00, 1],
                   ["step", 2000000], ["r", 4, TIM1 + 0x24, 2000]]},
        {"id": "tim2-update-flag-and-interrupt",
         "about": "ARR 999 at 1 MHz: an update each ms sets SR UIF; with DIER UIE TIM2's interrupt (28) is pending; "
                  "writing 0 to UIF clears it",
         "source": "RM0008 TIMx SR/DIER; STM32F1/N32G45x vector table (TIM2 = 28)",
         "steps": [["w", 4, TIM2 + 0x28, 71], ["w", 4, TIM2 + 0x2c, 999], ["w", 4, TIM2 + 0x0c, 1],
                   ["w", 4, TIM2 + 0x00, 1], ["step", 500000], ["r", 4, TIM2 + 0x10, 0, 1],
                   ["step", 600000], ["r", 4, TIM2 + 0x10, 1, 1], nvic_pending(28, True),
                   ["w", 4, TIM2 + 0x10, 0], ["r", 4, TIM2 + 0x10, 0, 1]]},
        {"id": "tim-stopped-holds-count",
         "about": "a written CNT holds while CR1 CEN = 0",
         "source": "RM0008",
         "steps": [["w", 4, TIM2 + 0x24, 1234], ["step", 1000000], ["r", 4, TIM2 + 0x24, 1234]]},
    ]}


def adc_g455():
    ADC2 = 0x40020c00
    STS, CTRL2, RSEQ3, DAT, CTRL3 = 0x00, 0x08, 0x34, 0x4c, 0x58
    sw = 1 | (7 << 17) | (1 << 20) | (1 << 22)
    return {"suite": "N32G455 converters", "desc": G455_DESC, "cases": [
        {"id": "adc-ready-calibrate-convert",
         "about": "ADC2: CTRL3 RDY (bit 5) while CTRL2 ON; the calibration bit (CTRL2 bit 2) reads back 0 at once; "
                  "a software-started conversion (ON, EXTRSEL=7 software, EXTRTRIG, SWSTRRCH) of RSEQ3's first "
                  "channel is done at once: STS STR (bit 4) and ENDC (bit 1) set, DAT the board's value for "
                  "input 32*1+1 (at most 4095), SWSTRRCH reads back 0",
         "source": "Nations N32G45x reference manual, ADC registers; DAT value: the board's (observed, not checked)",
         "steps": [["r", 4, ADC2 + CTRL3, 0, 0x20], ["w", 4, ADC2 + CTRL2, 1], ["r", 4, ADC2 + CTRL3, 0x20, 0x20],
                   ["w", 4, ADC2 + CTRL2, 1 | 4], ["r", 4, ADC2 + CTRL2, 1, 0x5],
                   ["w", 4, ADC2 + RSEQ3, 1], ["r", 4, ADC2 + STS, 0, 0x12],
                   ["w", 4, ADC2 + CTRL2, sw], ["r", 4, ADC2 + STS, 0x12, 0x12],
                   ["r", 4, ADC2 + CTRL2, 1 | (7 << 17) | (1 << 20), 0xffffffff],
                   ["r", 4, ADC2 + DAT, None], ["w", 4, ADC2 + STS, 0], ["r", 4, ADC2 + STS, 0, 0x12],
                   ["w", 4, ADC2 + DAT, 0x5a5], ["r", 4, ADC2 + DAT, None]]},
    ]}


def misc_g455():
    RCC, BKP, IWDG = 0x40021000, 0x40006c00, 0x40003000
    return {"suite": "N32G455 clocks, backup register, watchdog, identity", "desc": G455_DESC, "cases": [
        {"id": "rcc-ready-flags",
         "about": "RCC CR resets to 0x83 (HSI on and ready); each oscillator/PLL enable bit shows its ready bit; "
                  "CFGR SWS follows SW; BDCR LSERDY follows LSEON, CSR LSIRDY follows LSION; AHBENR resets to 0x14",
         "source": "RM0008 RCC register map and reset values (N32G45x the same); readiness at once: our design",
         "steps": [["r", 4, RCC + 0x00, 0x83], ["r", 4, RCC + 0x14, 0x14],
                   ["w", 4, RCC + 0x00, 0x01010081], ["r", 4, RCC + 0x00, 0x03030083, 0x03030003],
                   ["w", 4, RCC + 0x04, 2], ["r", 4, RCC + 0x04, 0x0a, 0x0f],
                   ["w", 4, RCC + 0x20, 1], ["r", 4, RCC + 0x20, 3, 3],
                   ["w", 4, RCC + 0x24, 1], ["r", 4, RCC + 0x24, 3, 3]]},
        {"id": "bkp-dat1-and-iwdg",
         "about": "BKP data register 1 (0x40006C04) keeps 16 bits; IWDG SR reads 0 (no update pending)",
         "source": "RM0008 BKP_DR1, IWDG_SR",
         "steps": [["w", 4, BKP + 0x04, 0x51234], ["r", 4, BKP + 0x04, 0x1234], ["w", 4, IWDG + 0x04, 6],
                   ["r", 4, IWDG + 0x0c, 0]]},
        {"id": "identity-words",
         "about": "flash size in KiB at 0x1FFFF7E0 (512); 12 unique-ID bytes at 0x1FFFF7E8 and 12 at 0x1FFFF7F0 "
                  "(the two overlap by 4 bytes, so they differ there), depending on the chip's name only "
                  "(values observed for the name \"eboard\")",
         "source": "RM0008 device electronic signature (0x1FFFF7E0, 0x1FFFF7E8: an STM32F1's places); N32G45x user "
                   "manual 'Unique device serial number' (0x1FFFF7F0); values: observed",
         "steps": [["r", 2, 0x1ffff7e0, 512]] +
                  [["r", 1, 0x1ffff7e8 + i, None] for i in range(12)] + [["r", 1, 0x1ffff7f0 + i, None] for i in range(12)]},
        {"id": "unhandled-registers-keep-writes",
         "about": "a register nothing models (AFIO MAPR 0x40010004, FLASH ACR 0x40022000) reads back as written",
         "source": "our design",
         "steps": [["w", 4, 0x40010004, 0x02000000], ["r", 4, 0x40010004, 0x02000000],
                   ["w", 4, 0x40022000, 0xb4], ["r", 4, 0x40022000, 0xb4]]},
    ]}


def spi_g455():
    """SPI1 (and the LIS2DW12 the eBoard has on it, PA4 its select line)."""
    SPI1, SPI2, GPIOA = 0x40013000, 0x40003800, 0x40010800
    CTRL1, CTRL2, STS, DAT, CRCPOLY = 0x00, 0x04, 0x08, 0x0c, 0x10
    RNE, TE, OVER = 1, 1 << 1, 1 << 6
    # master, software select, mode 3, pclk/8 (what Klipper's spi_setup() writes for a 4 MHz LIS2DW on 36/72 MHz)
    MASTER = 1 << 9 | 1 << 8 | 1 << 6 | 2 << 3 | 1 << 2 | 3
    DATFF = 1 << 11
    UM = "Nations N32G45x user manual V3.1.0, 21.5 (SPI registers) pp582-587"
    LIS = "ST LIS2DW12 datasheet DS11811 Rev 9"
    desc = dict(G455_DESC, accels=[{"type": "lis2dw", "cs": "0:PA4", "bus": 1, "map": [1, 2, 3]}])
    # PA4 a push-pull output (CRL bits 19-16 = 3), high (BSRR), then low (BRR): the chip selected
    select = [["w", 4, GPIOA + 0x00, 0x44434444], ["w", 4, GPIOA + 0x10, 1 << 4], ["w", 4, GPIOA + 0x14, 1 << 4]]
    deselect = [["w", 4, GPIOA + 0x10, 1 << 4]]

    def xfer(out, back=None):
        return [["w", 1, SPI1 + DAT, out], ["r", 4, SPI1 + STS, RNE | TE, RNE | TE], ["r", 4, SPI1 + DAT, back]]

    def read_regs(addr, n):
        return [["w", 1, SPI1 + DAT, 0x80 | addr], ["r", 4, SPI1 + DAT, None]] + \
               [st for _ in range(n) for st in ([["w", 1, SPI1 + DAT, 0], ["r", 4, SPI1 + DAT, None]])]

    def write_reg(addr, value):
        return select[1:] + [["w", 1, SPI1 + DAT, addr], ["r", 4, SPI1 + DAT, None],
                             ["w", 1, SPI1 + DAT, value], ["r", 4, SPI1 + DAT, None]] + deselect

    on = [["w", 4, SPI1 + CTRL1, MASTER]]
    return {"suite": "N32G455 SPI1 and the eBoard's LIS2DW12 on it", "desc": desc, "cases": [
        {"id": "spi-reset-values",
         "about": "after a reset: STS 0x0002 (TE: the send buffer is empty), CTRL1 and CTRL2 0, CRCPOLY 7; SPI2 the same",
         "source": UM + " (reset values of SPI_CTRL1, SPI_CTRL2, SPI_STS, SPI_CRCPOLY)",
         "steps": [["r", 4, SPI1 + STS, TE], ["r", 4, SPI1 + CTRL1, 0], ["r", 4, SPI1 + CTRL2, 0], ["r", 4, SPI1 + CRCPOLY, 7],
                   ["r", 4, SPI2 + STS, TE], ["r", 4, SPI2 + CRCPOLY, 7]]},
        {"id": "spi-control-kept",
         "about": "CTRL1 and CTRL2 read back as written (16 bits)",
         "source": UM + " (SPI_CTRL1, SPI_CTRL2: read/write)",
         "steps": [["w", 4, SPI1 + CTRL1, MASTER], ["r", 4, SPI1 + CTRL1, MASTER], ["w", 4, SPI1 + CTRL2, 0x04],
                   ["r", 4, SPI1 + CTRL2, 0x04]]},
        {"id": "spi-off-sends-nothing",
         "about": "with SPIEN (CTRL1 bit 6) clear a frame written to DAT goes nowhere: RNE stays clear",
         "source": UM + " (SPIEN; full-duplex master procedure 21.3.5)",
         "steps": [["w", 4, SPI1 + CTRL1, MASTER & ~(1 << 6)], ["w", 1, SPI1 + DAT, 0x8f], ["r", 4, SPI1 + STS, TE]]},
        {"id": "spi-nothing-selected",
         "about": "a master's frame with no device selected: RNE set, TE set, never BUSY; DAT reads 0xff (nothing drives "
                  "MISO: observed, our design) and the read clears RNE",
         "source": UM + " (RNE set on a received frame and cleared by reading SPI_DAT); 0xff: observed",
         "steps": on + [["w", 1, SPI1 + DAT, 0x8f], ["r", 4, SPI1 + STS, RNE | TE], ["r", 4, SPI1 + DAT, 0xff],
                        ["r", 4, SPI1 + STS, TE]]},
        {"id": "spi-overrun",
         "about": "a second frame while RNE is set is lost and sets OVER; DAT keeps the first; reading DAT then STS "
                  "clears OVER",
         "source": "Nations N32G45x user manual V3.1.0, 21.3.7 Error flag (overflow) p568",
         "steps": on + select + [["w", 1, SPI1 + DAT, 0x8f], ["w", 1, SPI1 + DAT, 0x00],
                                 ["r", 4, SPI1 + STS, RNE | TE | OVER], ["r", 4, SPI1 + DAT, 0x00],
                                 ["r", 4, SPI1 + STS, TE | OVER], ["r", 4, SPI1 + STS, TE]] + deselect},
        {"id": "lis2dw-who-am-i",
         "about": "PA4 low selects the LIS2DW12 on SPI1: read WHO_AM_I (0x8f, then a byte) answers 0x44; with PA4 high "
                  "the same frames answer 0xff",
         "source": LIS + ", WHO_AM_I (0Fh) p35, SPI read 6.2.1; the select line and bus: OpenCreator's printer.vibration.cfg "
                   "(cs_pin eboard:PA4, spi_bus spi1) and Nations' N32G455 datasheet Table 3-1 p36 (PA4-PA7 SPI1)",
         "steps": on + select + xfer(0x8f, 0x00) + xfer(0x00, 0x44) + deselect + xfer(0x8f, 0xff) + xfer(0x00, 0xff)},
        {"id": "lis2dw-16-bit-frame",
         "about": "a 16-bit frame (DATFF) is two bytes, the high one first: 0x8f00 answers 0x0044",
         "source": UM + " (DATFF; SPI_DAT 16 bits); " + LIS + " WHO_AM_I",
         "steps": [["w", 4, SPI1 + CTRL1, MASTER | DATFF]] + select +
                  [["w", 2, SPI1 + DAT, 0x8f00], ["r", 4, SPI1 + DAT, 0x0044]] + deselect},
        {"id": "lis2dw-fifo-rolls-back",
         "about": "1600 a second (CTRL1 0x94) into the queue (FIFO_CTRL 0xc0, continuous): after 50 ms it holds 32 and "
                  "has lost some (FIFO_SAMPLES 0x60); a read of 12 bytes from 0x28 goes back to 0x28 after 0x2d and so "
                  "takes two measurements (30 left, the lost bit cleared); z's high byte is 1 g at +-2 g (4098 counts "
                  "of 14 bits: 0x40xx)",
         "source": LIS + ", 5.3 FIFO p23 (the address rolls back from 0x2D to 0x28), FIFO_CTRL (2Eh), FIFO_SAMPLES (2Fh), "
                   "CTRL1 (20h), 0.244 mg/LSB at +-2 g; Kalico's sensor_lis2dw.c reads 8 measurements in one 48-byte "
                   "transfer (the use); noise of a count or two: observed",
         "steps": on + select[:1] + write_reg(0x2e, 0xc0) + write_reg(0x20, 0x94) + [["step", 50000000]] +
                  select[1:] + read_regs(0x2f, 1)[:2] + [["w", 1, SPI1 + DAT, 0], ["r", 4, SPI1 + DAT, 0x60]] + deselect +
                  select[1:] + read_regs(0x28, 12) + deselect +
                  select[1:] + [["w", 1, SPI1 + DAT, 0xaf], ["r", 4, SPI1 + DAT, None],
                                ["w", 1, SPI1 + DAT, 0], ["r", 4, SPI1 + DAT, 0x1e]] + deselect +
                  select[1:] + [["w", 1, SPI1 + DAT, 0xad], ["r", 4, SPI1 + DAT, None],
                                ["w", 1, SPI1 + DAT, 0], ["r", 4, SPI1 + DAT, 0x40]] + deselect},
    ]}


# a stand-in application for the boot stage (vector table only: SP, reset handler); no processor runs in the tests
APP455 = [[0x08010000, "00100020" + "01010108"]]
APP430 = [[0x08004000, "00100020" + "01410008"]]
AIRCR, VTOR = 0xe000ed0c, 0xe000ed08


def boot_stage():
    banner = b"Ready\r\n".hex()
    reset = ["w", 4, AIRCR, 0x05fa0004]
    return {"suite": "FlashForge boot stage in front of the N32 application", "desc": G455_DESC, "firmware": {"records": APP455},
            "cases": [
        {"id": "resident-after-power-on",
         "about": "after power-on the boot stage holds the chip: \"Ready\\r\\n\" on USART1 repeatedly; the vector "
                  "table register is the flash's start",
         "source": "OpenCreator's wake script 08-mcu-wake.sh and notes CREATOR5_MCU_WAKE.md (MIT): banner \"Ready\", waits up to 4 s; "
                   "interval 500 ms: observed (our choice)",
         "steps": [["step", 1100000000], ["out_has", banner, 2], ["r", 4, VTOR, 0x08000000]]},
        {"id": "wake-with-A",
         "about": "\"A\" is answered with 0x06 and the application starts (vector table register = 0x08010000); "
                  "no more banners",
         "source": "OpenCreator wake script (MIT): send \"A\", expect 0x06",
         "steps": [["step", 600000000], ["drain"], ["in", "41"], ["step", 2000000], ["out", "06"], ["r", 4, VTOR, 0x08010000],
                   ["step", 2000000000], ["out", ""]]},
        {"id": "other-bytes-ignored",
         "about": "a byte other than \"A\" is taken and ignored; the banner goes on",
         "source": "observed (our choice; FlashForge's flashing commands are not modelled)",
         "steps": [["step", 100000000], ["in", "55"], ["step", 2000000], ["step", 1100000000], ["out_has", banner, 2],
                   ["r", 4, VTOR, 0x08000000]]},
        {"id": "reset-with-flag-starts-application",
         "about": "BKP DR1 = 0x1234, then a system reset (AIRCR SYSRESETREQ): the eBoard/heaterBoard boot stage "
                  "starts the application at once - no banner, vector table register 0x08010000",
         "source": "the Creator 5 firmware's reset command leaves 0x1234 in BKP DR1 (a firmware fact; see docs/creator5-provenance.md)",
         "steps": [["step", 20000000], ["in", "41"], ["step", 2000000], ["drain"], ["w", 4, 0x40006c04, 0x1234], reset, ["step", 1100000000],
                   ["out", ""], ["r", 4, VTOR, 0x08010000]]},
        {"id": "reset-without-flag-resident",
         "about": "BKP DR1 = 0 then a system reset: resident again, banners",
         "source": "as above",
         "steps": [["step", 20000000], ["in", "41"], ["step", 2000000], ["drain"], ["w", 4, 0x40006c04, 0], reset, ["step", 1100000000],
                   ["out_has", banner, 2], ["r", 4, VTOR, 0x08000000]]},
        {"id": "g430-resident-even-with-flag",
         "desc": {"name": "vectors-n32g430", "kinematics": "corexy", "mcus": [{"name": "levelboard", "family": "n32g430"}]},
         "firmware": {"records": APP430},
         "about": "the levelBoard (N32G430, application at 0x08004000) stays resident after every reset",
         "source": "OpenCreator notes (MIT): boards come up in the boot stage after every reset",
         "steps": [["step", 20000000], ["drain"], ["in", "41"], ["step", 2000000], ["out", "06"], ["r", 4, VTOR, 0x08004000], reset, ["step", 1100000000],
                   ["out_has", banner, 2], ["r", 4, VTOR, 0x08000000]]},
        {"id": "no-boot-stage",
         "desc": dict(G455_DESC, mcus=[{"name": "eboard", "family": "n32g455", "boot_stage": False}]),
         "about": "desc \"boot_stage\": false: the application at once, no banner",
         "source": "our design",
         "steps": [["step", 1100000000], ["out", ""], ["r", 4, VTOR, 0x08010000]]},
    ]}


def g430():
    GA = 0x40023400
    desc = {"name": "vectors-n32g430", "kinematics": "corexy", "mcus": [{"name": "levelboard", "family": "n32g430"}]}
    TIM8, TIM1 = 0x40013400, 0x40012c00
    return {"suite": "N32G430 (levelBoard)", "desc": desc, "cases": [
        {"id": "gpio-layout",
         "about": "ports at 0x40023400 (A..D, 0x400 apart): mode 0x00, output type 0x04, pull 0x0C, input 0x10, "
                  "output 0x14, set/reset 0x18; slew 0x08, AF low/high 0x20/0x24 and drive 0x2C keep what is written; "
                  "a pin set as output reads back on the input register",
         "source": "Nations N32G430 reference manual GPIO registers",
         "steps": [["w", 4, GA + 0x00, 0x1], ["w", 4, GA + 0x18, 1], ["r", 4, GA + 0x14, 1, 1], ["r", 4, GA + 0x10, 1, 1],
                   ["w", 4, GA + 0x18, 1 << 16], ["r", 4, GA + 0x10, 0, 1],
                   ["w", 4, GA + 0x08, 0x3], ["r", 4, GA + 0x08, 0x3], ["w", 4, GA + 0x20, 0x8], ["r", 4, GA + 0x20, 0x8],
                   ["w", 4, GA + 0x24, 0x80], ["r", 4, GA + 0x24, 0x80], ["w", 4, GA + 0x2c, 0x400], ["r", 4, GA + 0x2c, 0x400],
                   ["r", 4, GA + 0x1000, 0]]},
        {"id": "usart1-sends",
         "about": "USART1 (STM32F1 layout at 0x40013800) sends a byte written to DR on the chip's serial line",
         "source": "RM0008 USART; N32G430 USART1 base",
         "steps": [["w", 4, USART1 + CR1, UE | TE | RE], ["w", 4, USART1 + DR, 0x5a], ["out", "5a"]]},
        {"id": "tim8-etr-request-0x32",
         "desc": dict(desc, coils=[{"pin": "0:PA0", "hz": 1000000}]),
         "about": "TIM8 counting PA0's 1 MHz (ETR, AF8) to ARR 500 updates every 501 us; its update DMA request is "
                  "served by the channel whose request select (+0x10) is 0x32 - here channel 1 - copying TIM1's "
                  "free-running count (128 MHz) as 16 bits",
         "source": "N32G430 datasheet AF table (TIM8_ETR on PA0, AF8), N32G430 RM DMA request map (TIM8_UP = 0x32); "
                   "count values observed",
         "steps": [["w", 4, ch(1, CPAR), TIM1 + 0x24], ["w", 4, ch(1, CMAR), SRAM + 0x40], ["w", 4, ch(1, CNDTR), 1],
                   ["w", 4, ch(1, CHSEL), 0x32], ["w", 4, ch(1, CCR), CIRC | PSIZE16 | MSIZE16 | (2 << 12) | TCIE | EN],
                   ["w", 4, TIM1 + 0x28, 0], ["w", 4, TIM1 + 0x2c, 0xffff], ["w", 4, TIM1 + 0x00, 1],
                   ["w", 4, TIM8 + 0x28, 0], ["w", 4, TIM8 + 0x2c, 500], ["w", 4, TIM8 + 0x08, 1 << 14],
                   ["w", 4, TIM8 + 0x0c, 1 << 8], ["w", 4, TIM8 + 0x00, 1],
                   ["step", 400000], ["r", 4, DMA1 + ISR, 0, 0x2], ["step", 200000], ["r", 4, DMA1 + ISR, 0x2, 0x2],
                   ["r", 2, SRAM + 0x40, (501 * 128) & 0xffff], nvic_pending(11, True)]},
        {"id": "other-request-code-not-served",
         "desc": dict(desc, coils=[{"pin": "0:PA0", "hz": 1000000}]),
         "about": "the same with request select 0x31: nothing moves",
         "source": "N32G430 RM DMA request selection",
         "steps": [["w", 4, ch(1, CPAR), TIM1 + 0x24], ["w", 4, ch(1, CMAR), SRAM + 0x40], ["w", 4, ch(1, CNDTR), 1],
                   ["w", 4, ch(1, CHSEL), 0x31], ["w", 4, ch(1, CCR), CIRC | PSIZE16 | MSIZE16 | TCIE | EN],
                   ["w", 4, TIM8 + 0x2c, 500], ["w", 4, TIM8 + 0x08, 1 << 14], ["w", 4, TIM8 + 0x0c, 1 << 8],
                   ["w", 4, TIM8 + 0x00, 1], ["step", 2000000], ["r", 4, DMA1 + ISR, 0, 0x2]]},
        {"id": "identity",
         "about": "flash size word 64 (KiB)",
         "source": "N32G430F8 datasheet (64 KiB flash)",
         "steps": [["r", 2, 0x1ffff7e0, 64]]},
    ]}


def h737():
    c5 = {"name": "vectors-h737-c5", "kinematics": "corexy", "mcus": [{"name": "mcu", "family": "gd32h737", "board": "creator5"}]}
    k3 = {"name": "vectors-h737-k3", "kinematics": "corexy", "mcus": [{"name": "mcu", "family": "gd32h737"}]}
    U0, U2, RSTSCK = 0x40011000, 0x40004800, 0x58024474
    usart = lambda base: [["w", 4, base + 0x00, 0x0d], ["w", 4, base + 0x28, 0x41], ["out", "41"],
                          ["in", "42"], ["step", 2000000], ["r", 4, base + 0x1c, 1 << 5, 1 << 5], ["r", 4, base + 0x24, 0x42]]
    return {"suite": "GD32H737 on the Creator 5's mainboard", "desc": c5, "cases": [
        {"id": "calibration-words",
         "about": "system memory at 0x1FF00000 (128 KiB, read only, 0xFF where nothing is defined): the temperature "
                  "sensor's factory calibration half-words at 0x1FF0F7C0 = 819 and 0x1FF0F7C2 = 671; a write "
                  "changes nothing",
         "source": "GD32H737 datasheet Rev1.9, 4.18 Table 4-49 (calibration addresses), Table 2-2 (system memory base; "
                   "the 128 KiB size is a choice); values: the typical sensor of Table 4-48 (0.66 V at 25 C, "
                   "+1.84 mV/C) as 12 bits of 3.3 V, not a real chip's",
         "steps": [["r", 2, 0x1ff0f7c0, 819], ["r", 2, 0x1ff0f7c2, 671], ["r", 4, 0x1ff00000, 0xffffffff],
                   ["w", 2, 0x1ff0f7c0, 0], ["r", 2, 0x1ff0f7c0, 819]]},
        {"id": "rstsck-irc32k-ready",
         "about": "RCU_RSTSCK (0x58024474): IRC32KSTB (bit 1) shows IRC32KEN (bit 0)",
         "source": "GD32H7xx firmware library gd32h7xx_rcu.h (RCU_RSTSCK at RCU + 0x74, IRC32KEN bit 0, IRC32KSTB bit 1)",
         "steps": [["w", 4, RSTSCK, 1], ["r", 4, RSTSCK, 3, 3], ["w", 4, RSTSCK, 0], ["r", 4, RSTSCK, 0, 3]]},
        {"id": "usart0-is-the-line",
         "about": "the printer's line is USART0 (0x40011000): enabled with CTL0 UEN|REN|TEN, a byte to TDATA "
                  "(+0x28) goes out; a byte in sets STAT RBNE (bit 5) and is read from RDATA (+0x24)",
         "source": "GD32H737 datasheet Rev1.9 Table 2-2 (USART0 at 0x40011000); GD32H7xx firmware library (USART registers)",
         "steps": usart(U0)},
        {"id": "k3-unchanged",
         "desc": k3,
         "about": "without \"board\": \"creator5\" (the K3): the line is USART2 (0x40004800), RSTSCK has no ready bit "
                  "set by the emulator, nothing at 0x1FF0F7C0's ROM",
         "source": "our design (the K3 stays as on main)",
         "steps": usart(U2) + [["w", 4, RSTSCK, 1], ["r", 4, RSTSCK, 1, 3]]},
    ]}


def adc_table():
    """N32G455 pin -> (converter 0..3 = ADC1..ADC4, input), from the N32G45x datasheet's pin definitions."""
    t = {
        0: ["PA0", "PA1", "PA6", "PA3", "PF4"],
        1: ["PA4", "PA5", "PB1", "PA7", "PC4", "PC0", "PC1", "PC2", "PC3", "PF2", "PA2", "PC5", "PB2"],
        2: ["PB11", "PE9", "PE13", "PE12", "PB13", "PE8", "PD10", "PD11", "PD12", "PD13", "PD14", "PB0", "PE7", "PE10", "PE11"],
        3: {1: "PE14", 2: "PE15", 3: "PB12", 4: "PB14", 5: "PB15", 12: "PD8", 13: "PD9"},
    }
    rows = []
    for unit, pins in t.items():
        items = pins.items() if isinstance(pins, dict) else enumerate(pins, 1)
        for inp, pin in items:
            rows.append({"pin": pin, "converter": unit, "input": inp, "channel": 32 * unit + inp})
    return {"suite": "N32G455 analogue inputs (host/core/src/cfg.rs N32G455_ADC)",
            "about": "pin -> converter (0 = ADC1) and input; the describer's channel number is 32 * converter + "
                     "input. Pins not listed are not analogue inputs (Printer::adc gives None). "
                     "Spot checks with an N32G455 chip named in the configuration: \"PA4\" -> 33, \"PB11\" -> 65, "
                     "\"PD9\" -> 109, \"PA8\" -> None",
            "source": "Nations N32G455 datasheet V2.2.0 Table 3-1 (ADCx_INy; ADC12_/ADC34_ pins are on two converters: the table gives the one the firmware uses), N32G457 datasheet for PF2/PF4; FlashForge's "
                      "eBoard firmware converts PA4 as ADC2 input 1 (observed from the stock firmware's use)",
            "table": rows}


def h737_routes():
    return {"suite": "GD32H737 Creator 5 motor-current sampling routes (gd32h737.c c5_samples / c5_motor_timer)",
            "about": "TIMER4's compare channel -> converter group -> how the two results reach memory -> whose "
                     "currents; and which timer drives each motor (by its step 'pin'). Firmware configuration facts, "
                     "to be confirmed from the stock firmware's TRIGSEL/DMAMUX writes (docs/creator5-provenance.md)",
            "routes": [
                {"timer4_channel": 0, "converter": 1, "group": "routine", "dma0_channel": 1, "motor": "PJ8"},
                {"timer4_channel": 1, "converter": 1, "group": "inserted", "dma0_channel": None, "motor": None},
                {"timer4_channel": 2, "converter": 0, "group": "routine", "dma0_channel": 0, "motor": "PJ0"},
                {"timer4_channel": 3, "converter": 0, "group": "inserted", "dma0_channel": None, "motor": "PJ4"}],
            "motor_timers": {"PJ0": "TIMER7", "PJ4": "TIMER3", "PJ8": "TIMER1"},
            "interrupts": {"DMA0_CH0": 11, "DMA0_CH1": 12, "ADC0_1": 18, "USART0": 37},
            "dma_flags": "routine result by DMA: the channel's full-transfer flag and half-transfer flag in DMA0 INTF0 "
                         "(channel 0: bits 5 and 4; channel 1: bits 11 and 10); two 32-bit words written at the "
                         "channel's memory-0 address (M0ADDR: channel 0 at DMA0+0x1C, channel 1 at +0x34)",
            "no_motor_value": 8192,
            "source": "GD32H737 datasheet and GD32H7xx firmware library (DMA, interrupt numbers); routing: firmware configuration"}


def tmc_frames():
    return {"suite": "TMC2209 single-wire UART frames (board_uart_out / driver_reply)",
            "source": "Analog Devices/Trinamic TMC2209 datasheet, UART single wire interface",
            "frames": [
                {"what": "read IOIN, node 0", "request": tmc_read(0, IOIN).hex(), "reply": tmc_reply(IOIN, 0x21 << 24 | 0x40).hex()},
                {"what": "read IFCNT after no writes", "request": tmc_read(0, IFCNT).hex(), "reply": tmc_reply(IFCNT, 0).hex()},
                {"what": "write GCONF = 5 (no reply)", "request": tmc_write(0, GCONF, 5).hex(), "reply": ""},
                {"what": "read IFCNT after one write", "request": tmc_read(0, IFCNT).hex(), "reply": tmc_reply(IFCNT, 1).hex()},
                {"what": "read IOIN, node 3 (every driver answers whatever the node; the first on the wire speaks)",
                 "request": tmc_read(3, IOIN).hex(), "reply": tmc_reply(IOIN, 0x21 << 24 | 0x40).hex()},
                {"what": "bad CRC: ignored, no reply", "request": (tmc_read(0, IOIN)[:3] + b'\x00').hex(), "reply": ""}],
            "crc_check": {"input": "050006", "crc": "%02x" % tmc_crc(b'\x05\x00\x06')}}


def main():
    files = {"n32g455-usart3-tmc.json": usart3_tmc(), "n32g455-dma-tim1.json": dma_g455(),
             "n32g455-timers.json": timers_g455(), "n32g455-adc.json": adc_g455(), "n32g455-misc.json": misc_g455(),
             "n32g455-spi.json": spi_g455(),
             "n32-boot-stage.json": boot_stage(), "n32g430.json": g430(), "gd32h737-creator5.json": h737(),
             "n32g455-adc-pins.json": adc_table(), "gd32h737-creator5-routes.json": h737_routes(),
             "tmc2209-frames.json": tmc_frames()}
    for name, v in files.items():
        with open(os.path.join(HERE, name), 'w') as f:
            json.dump(v, f, indent=1)
            f.write('\n')
    print('wrote', len(files), 'files')


if __name__ == '__main__':
    main()
