/*
 * A simulated controller chip on the simulated printer (printer_boards.c includes this).
 *
 *     -M printer-boards,desc=...,chip=N,world=...,sim=<the chip's firmware file>      (no -kernel)
 *
 * The chip's emulator runs as for an emulated chip - the same line to the printer's computer,
 * the same shared world and clock, the same reports of how far it is behind - but nothing
 * runs in its processor: the model of klipper_sim.c.inc speaks Klipper's protocol on the line
 * and works the pins, which reach the printer's parts by the very calls the chip model makes
 * for a firmware (board_pin_out(), board_adc_read(), the pins' levels).  Three kinds of part
 * are spoken to a level higher than their wires, since no firmware bangs the bits: a stepper
 * driver gets its datagram whole, an accelerometer its bytes, a strain gauge's converter is
 * asked for its conversion.
 *
 * The firmware file is not run.  It is read for the one thing the printer's computer must
 * see as the firmware's own: its dictionary (commands, their numbers, constants, version),
 * which Klipper firmware carries compressed (zlib) in its image.
 *
 * The chip's clock is the machine's time (QEMU_CLOCK_VIRTUAL: the printer's one shared,
 * slowed time) from the chip's start, at the dictionary's CLOCK_FREQ.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "klipper_sim.c.inc"
#include "klipper_sim_usb.c.inc"
#include "klipper_sim_can.c.inc"

#define SIM_WAKE_APART_NS   (50 * SCALE_US)     /* the model is woken no more often: steps in between are made together, each at its own clock */
#define SIM_USB_START_NS    (20 * SCALE_MS)     /* a chip on USB, reset: its port is back this long after (the firmware's start) */

typedef struct SimChip {
    BoardState *board;
    GD32State *mcu;
    KSim *k;
    QEMUTimer *timer, *restart_timer;
    int64_t t0;                         /* the machine's time at the chip's clock 0 */
    int64_t last_run;
    uint8_t *blob;                      /* the dictionary, compressed, as identify gives it out */
    uint32_t blob_len;
    bool as_firmware;                   /* ... byte for byte the firmware's own */
    int added;                          /* static strings added for commands without a model */
    char version[96], mcu_name[32];
    uint64_t driven[4];                 /* pins the model drives or has made inputs */
    uint64_t runs;
    /* a chip whose line is its USB port (the SV08's, the U1's heads): its device on the cable (klipper_sim_usb.c.inc) */
    KsUsb *usb;
    CharFrontend usb_chr;
    QEMUTimer *usb_timer;
    /* a chip whose line is a CAN bus (an attached toolhead board, can=): Klipper's framing (klipper_sim_can.c.inc) */
    KsCan *can;
    bool stage;                         /* an N32's boot stage has the line until it jumps (klipper_sim_c5_board.c.inc) */
} SimChip;

static uint64_t sim_clock(SimChip *c, int64_t ns)
{
    return muldiv64(MAX(ns - c->t0, 0), (uint32_t)c->k->freq, NANOSECONDS_PER_SECOND);
}

static int64_t sim_ns(SimChip *c, uint64_t clock)
{
    return c->t0 + muldiv64_round_up(clock, NANOSECONDS_PER_SECOND, (uint32_t)c->k->freq);
}

static bool sim_c5_stage_open(SimChip *c);

static void sim_send(void *opaque, const uint8_t *buf, int len)
{
    SimChip *c = opaque;

    if (c->usb) {
        if (c->mcu->line_bytes) {
            c->mcu->line_bytes(c->mcu->board, false, buf, len);
        }
        ksusb_send(c->usb, buf, len);
        return;
    }
    if (c->can) {
        if (c->mcu->line_bytes) {
            c->mcu->line_bytes(c->mcu->board, false, buf, len);
        }
        kscan_send(c->can, buf, len);
        return;
    }
    if (c->stage && sim_c5_stage_open(c)) {
        return;                         /* the boot stage has the line: the program has not begun */
    }
    gd32_sim_send(c->mcu, buf, len);
}

/* ---- a chip on a CAN bus ---- */

static void sim_can_send(void *opaque, uint32_t id, const uint8_t *data, int len)
{
    SimChip *c = opaque;
    BxCanFrame f = { .id = id, .len = len };

    memcpy(f.data, data, len);
    if (c->mcu->can_sent) {
        c->mcu->can_sent(c->mcu->board, &f);    /* (printer_boards.c boards_can_join(): the bus's socket) */
    }
}

static void sim_can_rx(void *opaque, const uint8_t *buf, int len)
{
    SimChip *c = opaque;

    if (c->mcu->line_bytes) {
        c->mcu->line_bytes(c->mcu->board, true, buf, len);
    }
    ksim_rx(c->k, buf, len, sim_clock(c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
}

/* a frame from the bus, for a simulated chip on one (printer_boards.c boards_can_receive()) */
static void sim_can_receive(SimChip *c, const BxCanFrame *f)
{
    kscan_frame(c->can, f->id, f->ext, f->rtr, f->data, MIN(f->len, 8));
}

/* for the engine's get_canbus_id: the uuid and the node id the host gave (-1: none) */
static int sim_canbus_id(void *opaque, uint8_t uuid[6])
{
    SimChip *c = opaque;

    if (!c->can) {
        return -1;
    }
    memcpy(uuid, c->can->uuid, 6);
    return c->can->node;
}

/* ---- the USB port of a chip on USB: the cable's socket ---- */

static void sim_usb_cable(void *opaque, const uint8_t *msg, int len)
{
    SimChip *c = opaque;

    qemu_chr_fe_write_all(&c->usb_chr, msg, len);
}

static void sim_usb_rx(void *opaque, const uint8_t *buf, int len)
{
    SimChip *c = opaque;

    if (c->mcu->line_bytes) {
        c->mcu->line_bytes(c->mcu->board, true, buf, len);
    }
    ksim_rx(c->k, buf, len, sim_clock(c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
}

static int sim_usb_can_receive(void *opaque)
{
    return 4096;
}

static void sim_usb_receive(void *opaque, const uint8_t *buf, int size)
{
    SimChip *c = opaque;

    ksusb_cable_in(c->usb, buf, size);
}

static void sim_usb_event(void *opaque, QEMUChrEvent event)
{
    SimChip *c = opaque;

    if (event == CHR_EVENT_OPENED) {
        ksusb_opened(c->usb);
    }
}

/* the firmware has started its USB again after a reset: the device is plugged in */
static void sim_usb_up(void *opaque)
{
    SimChip *c = opaque;

    ksusb_plug(c->usb, true);
}

static void sim_wake_at(void *opaque, uint64_t clock)
{
    SimChip *c = opaque;

    if (clock == UINT64_MAX) {
        timer_del(c->timer);
    } else {
        timer_mod(c->timer, MAX(sim_ns(c, clock), c->last_run + SIM_WAKE_APART_NS));
    }
}

static void sim_run(void *opaque)
{
    SimChip *c = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    c->last_run = now;
    c->runs++;
    ksim_run(c->k, sim_clock(c, now));
}

static void sim_pin_out(void *opaque, int pin, int level)
{
    SimChip *c = opaque;

    c->driven[pin >> 6 & 3] |= 1ull << (pin & 63);
    gd32_sim_pin(c->mcu, pin, level > 0, false);
}

static void sim_pin_input(void *opaque, int pin, int pull)
{
    SimChip *c = opaque;

    c->driven[pin >> 6 & 3] |= 1ull << (pin & 63);
    gd32_sim_pin(c->mcu, pin, -1, pull);
}

static int sim_pin_in(void *opaque, int pin)
{
    SimChip *c = opaque;

    return gd32_get_pin(c->mcu, pin);
}

/* the converter's input on a pin: PA0-7 are inputs 0-7, PB0-1 8 and 9, PC0-5 10 to 15; the chip's own temperature 16 */
static int sim_c5_adc_channel(SimChip *c, int pin);

static unsigned sim_adc(void *opaque, int pin)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int port = pin / 16, n = pin % 16, channel = sim_c5_adc_channel(c, pin);

    if (channel >= 0) {
        return channel < 1000 ? board_adc_read(&s->link[s->chip], channel) : 0;
    }
    if (s->rp) {
        /* an RP2040: gpio26-29 are inputs 0-3 (the BTT Eddy's thermistor on 0); its temperature sensor 4, 0.706 V at 27 C, -1.721 mV/C */
        if (pin == ks_pin_number(c->k, "ADC_TEMPERATURE", 15)) {
            double t = ap_eddy_index(s) >= 0 ? ap_eddy_temp(s) : 25.0;

            return MIN((unsigned)lround((0.706 - 0.001721 * (t - 27)) / 3.3 * 4096), 4095u);
        }
        return pin >= 26 && pin <= 29 && c->mcu->adc_read ? MIN(c->mcu->adc_read(c->mcu->board, pin - 26), 4095u) : 0;
    }
    if (pin == ks_pin_number(c->k, "ADC_TEMPERATURE", 15)) {
        channel = 16;
    } else if (port == 0 && n < 8) {
        channel = n;
    } else if (port == 1 && n < 2) {
        channel = 8 + n;
    } else if (port == 2 && n < 6) {
        channel = 10 + n;
    }
    return channel < 0 ? 0 : board_adc_read(&s->link[s->chip], channel);
}

/*
 * A datagram to the stepper driver whose line is on these pins.  The driver model takes it as
 * it takes one read off the wire; for a read, its answer is made as for the wire and taken
 * back out of the bits it would have sent.
 */
static int sim_tmc(void *opaque, int tx_pin, int rx_pin, const uint8_t *msg, int len, uint8_t answer[8])
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int i, b;

    for (i = 0; i < s->d->ndriver; i++) {
        Driver *d = &s->driver[i];

        if (!d->timer || d->tx_pin != (s->chip << 8 | tx_pin) || (len != 4 && len != 8)) {
            continue;
        }
        d->read_waits = false;
        driver_datagram(d, msg, len, c->mcu->hz / 40000, gd32_cycles(c->mcu));
        if (!d->read_waits) {
            return 0;
        }
        driver_answer(d, gd32_cycles(c->mcu));
        timer_del(d->timer);
        for (b = 0; b < 8; b++) {
            int bit, v = 0;

            for (bit = 0; bit < 8; bit++) {
                int at = b * 10 + 1 + bit;

                v |= (int)(d->bits[at / 64] >> (at % 64) & 1) << bit;
            }
            answer[b] = v;
        }
        d->nbits = d->sent = 0;
        d->read_waits = false;
        return 8;
    }
    return 0;
}

/* bytes to the accelerometer whose select line is this pin; each byte's answer comes with the next, as on the wire */
static bool sim_spi(void *opaque, int cs_pin, const uint8_t *out, uint8_t *in, int len)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int i, n;

    if (s->d->lcd.clk != NOPIN && cs_pin >= 0 && s->d->lcd.cs == (s->chip << 8 | cs_pin)) {
        /* the screen the chip draws (the SV08's UC1701): its bytes, a command or picture by the A0 line Klipper has set */
        bool picture = s->d->lcd.a0 != NOPIN && pin_get(s, s->d->lcd.a0);

        for (n = 0; n < len; n++) {
            lcd_byte(s, out[n], picture);
        }
        memset(in, 0xff, len);
        return true;
    }
    for (i = 0; i < NACCEL; i++) {
        Accel *a = &s->accel[i];

        if (!a->timer || cs_pin < 0 || a->d->cs != (s->chip << 8 | cs_pin)) {
            continue;
        }
        a->selected = true;
        a->nbit = a->nbyte = 0;
        a->out = 0;
        for (n = 0; n < len; n++) {
            in[n] = accel_spi_byte(a, out[n]);
        }
        a->selected = false;
        return true;
    }
    return false;
}

/*
 * An I2C transfer of the simulated chip: the BTT Eddy's LDC1612 (an RP2040's, on gpio20/21 at
 * 0x2a: probe_attached.c.inc's eddy kind) - the same sensor model the emulated chip's I2C
 * reaches, brought up to the machine's time before each part of the transfer.
 */
static void sim_ldc_catch_up(BoardState *s)
{
    ldc_advance(&s->ldc, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) / 1e9, ap_eddy_gap(s), ap_eddy_temp(s));
}

static bool sim_i2c(void *opaque, int sda_pin, int scl_pin, int address, const uint8_t *out, int outlen, uint8_t *in, int inlen)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int n;

    if (!s->rp || ap_eddy_index(s) < 0 || sda_pin != RP2040_PIN(20) || scl_pin != RP2040_PIN(21)) {
        return false;
    }
    sim_ldc_catch_up(s);
    if (!ldc_i2c_start(&s->ldc, address, false, 0x2a)) {
        return false;
    }
    for (n = 0; n < outlen; n++) {
        ldc_i2c_write(&s->ldc, out[n]);
        sim_ldc_catch_up(s);            /* (out of sleep: its conversions are timed from now) */
    }
    if (inlen > 0) {
        ldc_i2c_start(&s->ldc, address, true, 0x2a);
        for (n = 0; n < inlen; n++) {
            in[n] = ldc_i2c_read(&s->ldc);
        }
    }
    return true;
}

/* an HX711: is a conversion ready; and (value != NULL) it is read, which starts the next */
static bool sim_gauge(void *opaque, int clk_pin, int data_pin, int32_t *value)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int i;

    for (i = 0; i < s->d->ngauge; i++) {
        Gauge *g = &s->gauge[i];

        if (!g->timer || s->d->gauge[i].cs1237 || s->d->gauge[i].clock_pin != (s->chip << 8 | clk_pin)) {
            continue;
        }
        if (g->hx.converting) {
            return false;
        }
        if (value) {
            *value = (int32_t)(g->hx.value << 8) >> 8;
            g->hx.converting = true;
            pin_set(s, s->d->gauge[i].data_pin, 1);
            timer_mod(g->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + NANOSECONDS_PER_SECOND / GAUGE_HZ);
        }
        return true;
    }
    return false;
}

static void sim_leds(void *opaque, int pin, const uint8_t *data, int len)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int n;

    for (n = 0; n < NLED; n++) {
        if (s->d->led[n].pin == (s->chip << 8 | pin)) {
            len = MIN(len, LED_MAX * 4);
            memcpy(s->w->led[n], data, len);
            s->w->led_bytes[n] = len;
        }
    }
}

static void sim_say(void *opaque, const char *text)
{
    SimChip *c = opaque;

    info_report("simulated chip \"%s\": %s", c->board->d->mcu_name[c->board->chip], text);
}

/* the chip starts again: every pin let go (heaters off), the clock at 0, nothing configured */
static void sim_restart_now(void *opaque)
{
    SimChip *c = opaque;
    int pin;

    for (pin = 0; pin < 256; pin++) {
        if (c->driven[pin >> 6] >> (pin & 63) & 1) {
            gd32_sim_pin(c->mcu, pin, -1, false);
        }
    }
    memset(c->driven, 0, sizeof(c->driven));
    c->stage = sim_c5_stage_open(c);    /* an N32's boot stage that has the line again after the reset: until it jumps */
    c->t0 = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    c->last_run = c->t0;
    ksim_restart(c->k, 0);
    if (c->usb) {
        /* a chip on USB leaves the bus when it is reset, and comes back once its firmware has started */
        ksusb_plug(c->usb, false);
        timer_mod(c->usb_timer, c->t0 + SIM_USB_START_NS);
    }
    if (c->can) {
        kscan_reset(c->can);                    /* a chip on CAN forgets its node id */
    }
}

static void sim_restart(void *opaque)
{
    SimChip *c = opaque;

    timer_mod(c->restart_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
}

static void sim_c5_reset_command(SimChip *c);

/* the firmware's "reset" command: the chip resets itself (an N32 as its firmware does it, klipper_sim_c5_board.c.inc) */
static void sim_reset_command(void *opaque)
{
    SimChip *c = opaque;

    sim_c5_reset_command(c);
    sim_restart(c);
}

static void sim_rx(void *board, const uint8_t *buf, int size)
{
    McuLink *l = board;
    SimChip *c = l->board->sim;

    if (c->stage) {
        /* the boot stage has jumped to the program: it starts now, its clock at 0 */
        c->stage = false;
        sim_restart_now(c);
    }
    ksim_rx(c->k, buf, size, sim_clock(c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
}

/*
 * The dictionary in a Klipper firmware image: a zlib stream that unpacks to JSON with
 * "commands" in it.  Found by trying every place a zlib stream could begin.  The text
 * (to free), and where the stream is in the image.
 */
static char *sim_find_dictionary(const uint8_t *fw, size_t len, size_t *text_len, size_t *at, size_t *zlen)
{
    size_t i;

    for (i = 0; i + 2 < len; i++) {
        z_stream z = { 0 };
        size_t cap = 256 * 1024;
        char *out;
        int r;

        if (fw[i] != 0x78 || (fw[i] << 8 | fw[i + 1]) % 31) {
            continue;
        }
        out = g_malloc(cap + 1);
        z.next_in = (Bytef *)(fw + i);
        z.avail_in = MIN(len - i, (size_t)UINT_MAX);
        z.next_out = (Bytef *)out;
        z.avail_out = cap;
        if (inflateInit(&z) != Z_OK) {
            g_free(out);
            continue;
        }
        r = inflate(&z, Z_FINISH);
        inflateEnd(&z);
        out[z.total_out] = 0;
        if (r == Z_STREAM_END && z.total_out > 64 && out[0] == '{' && strstr(out, "\"commands\"") && strstr(out, "\"responses\"")) {
            *text_len = z.total_out;
            *at = i;
            *zlen = z.total_in;
            return out;
        }
        g_free(out);
    }
    return NULL;
}

/* a string value of the dictionary's top ("version") or of its "config" ("MCU"), for the status line */
static void sim_dict_value(const char *json, const char *key, char *out, size_t size)
{
    g_autofree char *pat = g_strdup_printf("\"%s\"", key);
    const char *p = strstr(json, pat);

    out[0] = 0;
    p = p ? strchr(p + strlen(pat), '"') : NULL;
    if (p) {
        snprintf(out, size, "%.*s", (int)strcspn(p + 1, "\""), p + 1);
    }
}

/*
 * How many moves the firmware's queue holds (its "config" answer's move_count): what is left
 * of the chip's memory, so a number of the firmware build.  Those of Creality's K1 firmware
 * as their emulated chips say them, and of Kalico's builds for them (SimpleAF's: "v2026..."
 * versions; as a real K1's klippy.log says them); else Klipper's usual order of size for the chip.
 */
static int sim_move_count(const char *mcu, const char *version, const char *chip)
{
    static const struct { const char *mcu; bool kalico; int moves; } known[] = {
        { "gd32f303xe", false, 3794 }, { "gd32f303xb", false, 1790 }, { "gd32e230x8", false, 1193 },
        { "gd32f303xe", true, 3949 }, { "gd32f303xb", true, 1914 }, { "gd32e230x8", true, 1650 },
    };
    /* one firmware for two chips that are configured differently (the SV08's: Sovol's 7.22, as its klippy.log says) */
    static const struct { const char *version, *chip; int moves; } per_chip[] = {
        { "v0.12.0-4-g3bfe0b7-dirty-20250722_062209-SPI-XI", "mcu", 948 },
        { "v0.12.0-4-g3bfe0b7-dirty-20250722_062209-SPI-XI", "extra_mcu", 1032 },
    };
    bool kalico = version[0] == 'v' && version[1] >= '0' && version[1] <= '9';
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(per_chip); i++) {
        if (!strcmp(version, per_chip[i].version) && !strcmp(chip, per_chip[i].chip)) {
            return per_chip[i].moves;
        }
    }
    for (i = 0; i < ARRAY_SIZE(known); i++) {
        if (!strcmp(mcu, known[i].mcu) && known[i].kalico == kalico) {
            return known[i].moves;
        }
    }
    return 1024;
}

/* the machine is reset: the chip starts again once everything else has been (its pins among it) */
static void sim_chip_reset(void *opaque)
{
    sim_restart(opaque);
}

#include "klipper_sim_c5_board.c.inc"

/*
 * A .uf2 file (an RP2040's: the BTT Eddy's firmware) as the flash it writes: its blocks of 512
 * bytes each carry up to 476 bytes for a flash address (UF2's format: magic numbers at 0, 4
 * and 508, the address at 12, the count at 16, the bytes from 32).  The image begins at the
 * lowest address (an RP2040's flash: 0x10000000), gaps erased (0xff).  Anything else is left.
 */
static bool sim_uf2_block(const uint8_t *b)
{
    return ldl_le_p(b) == 0x0a324655 && ldl_le_p(b + 4) == 0x9e5d5157 && ldl_le_p(b + 508) == 0x0ab16f30 &&
           ldl_le_p(b + 16) <= 476 && !(ldl_le_p(b + 8) & 1);     /* (flag 1: not for the main flash) */
}

static void sim_uf2_image(char **fw, size_t *len)
{
    const uint8_t *b = (const uint8_t *)*fw;
    uint32_t lo = UINT32_MAX, hi = 0;
    size_t at;
    uint8_t *img;

    if (*len < 512 || *len % 512 || !sim_uf2_block(b)) {
        return;
    }
    for (at = 0; at + 512 <= *len; at += 512) {
        if (sim_uf2_block(b + at)) {
            lo = MIN(lo, ldl_le_p(b + at + 12));
            hi = MAX(hi, ldl_le_p(b + at + 12) + ldl_le_p(b + at + 16));
        }
    }
    if (lo >= hi || hi - lo > 16 * 1024 * 1024) {
        return;
    }
    img = g_malloc(hi - lo);
    memset(img, 0xff, hi - lo);
    for (at = 0; at + 512 <= *len; at += 512) {
        if (sim_uf2_block(b + at)) {
            memcpy(img + (ldl_le_p(b + at + 12) - lo), b + at + 32, ldl_le_p(b + at + 16));
        }
    }
    g_free(*fw);
    *fw = (char *)img;
    *len = hi - lo;
}


static void sim_chip_init(BoardState *s)
{
    static const KsHw hw = {
        .send = sim_send, .wake_at = sim_wake_at, .pin_out = sim_pin_out, .pin_input = sim_pin_input, .pin_in = sim_pin_in,
        .adc = sim_adc, .tmc = sim_tmc, .spi = sim_spi, .gauge = sim_gauge, .leds = sim_leds, .restart = sim_reset_command, .say = sim_say,
        .i2c = sim_i2c,
    };
    SimChip *c = g_new0(SimChip, 1);
    const char *name = s->d->mcu_name[s->chip];
    g_autofree char *fw = NULL, *more = NULL;
    char *json;
    size_t fw_len, json_len, at, zlen;
    unsigned long baud;
    KsHw mine = hw;
    GError *err = NULL;

    /* a chip whose only line is its USB port (an STM32F103: the SV08's; an AT32F415: a U1 head) is simulated on that port */
    bool on_can = s->can_id && *s->can_id;
    bool on_usb = (s->d->stm32[s->chip] || s->d->at32[s->chip] == AT32_F415 || s->rp) && !on_can;

    if ((s->d->at32[s->chip] && !on_usb) || (s->d->family[s->chip] == GD32_H737 && !s->d->creator5[s->chip])) {
        error_report("sim: chip \"%s\" is of a kind that has no simulated model yet (the K1 family's chips have, those on USB and the Creator 5's)", name);
        exit(1);
    }
    if (!g_file_get_contents(s->sim_fw, &fw, &fw_len, &err)) {
        error_report("sim: the firmware of chip \"%s\", whose dictionary a simulated chip gives out, cannot be read: %s", name, err->message);
        exit(1);
    }
    sim_c5_firmware(&fw, &fw_len);      /* (a .hex: its image) */
    sim_uf2_image(&fw, &fw_len);        /* (a .uf2: the flash it writes) */
    json = sim_find_dictionary((const uint8_t *)fw, fw_len, &json_len, &at, &zlen);
    if (!json) {
        error_report("sim: no Klipper dictionary in %s: chip \"%s\" cannot be simulated (emulate it)", s->sim_fw, name);
        exit(1);
    }
    c->board = s;
    c->mcu = &s->mcu[s->chip];
    sim_dict_value(json, "version", c->version, sizeof(c->version));
    sim_dict_value(json, "MCU", c->mcu_name, sizeof(c->mcu_name));
    {
        /* the line's rate, for when it is paced (line-rate=on): the dictionary's SERIAL_BAUD */
        const char *b = strstr(json, "\"SERIAL_BAUD\"");

        baud = b && strchr(b, ':') ? strtoul(strchr(b, ':') + 1, NULL, 10) : 0;
    }
    more = ks_dict_augment(json, json_len, name, &c->added);
    if (more) {
        uLongf zcap = compressBound(strlen(more));

        c->blob = g_malloc(zcap);
        compress2(c->blob, &zcap, (const Bytef *)more, strlen(more), 9);
        c->blob_len = zcap;
    } else {
        c->blob = g_memdup2(fw + at, zlen);
        c->blob_len = zlen;
        c->as_firmware = true;
    }
    mine.opaque = c;
    if (on_can) {
        mine.canbus_id = sim_canbus_id;
    }
    sim_c5_init(c, &mine);
    c->k = ksim_new(&mine, name, more ?: json, strlen(more ?: json), c->blob, c->blob_len,
                    sim_c5_move_count(c->mcu_name) ?: sim_move_count(c->mcu_name, c->version, name));
    g_free(json);
    if (!c->k) {
        error_report("sim: the dictionary in %s is not one a simulated chip can speak by (no CLOCK_FREQ, or no identify)", s->sim_fw);
        exit(1);
    }
    c->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sim_run, c);
    c->restart_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sim_restart_now, c);
    s->sim = c;
    /* the processor never starts */
    CPU(c->mcu->armv7m.cpu)->start_powered_off = true;
    if (on_usb) {
        /* the cable to the board is ours (printer_boards.c gave the chip's USB controller none); the device is the firmware's own */
        static const KsUsbHw usb_hw = { .cable = sim_usb_cable, .rx = sim_usb_rx };
        KsUsbHw hw_usb = usb_hw;
        char why[200];

        hw_usb.opaque = c;
        c->usb = g_new0(KsUsb, 1);
        if (!ksusb_init(c->usb, &hw_usb, (const uint8_t *)fw, fw_len, c->mcu->uid, why, sizeof(why))) {
            error_report("sim: chip \"%s\" (%s): %s - emulate it", name, s->sim_fw, why);
            exit(1);
        }
        if (s->rp) {
            /* an RP2040's serial number: its flash's unique id in 16 hex digits, as the emulated chip has it (rp2040.c) */
            int d = ku_find(c->usb, 0x0100, 0), si = d >= 0 && c->usb->desc[d].data[16] ? ku_find(c->usb, 0x0300 | c->usb->desc[d].data[16], 0x0409) : -1;
            char hex[17];
            uint8_t str[2 + 32];
            int i;

            rp2040_serial(s->rp, hex);
            str[0] = sizeof(str);
            str[1] = 3;
            for (i = 0; i < 16; i++) {
                str[2 + 2 * i] = hex[i];
                str[3 + 2 * i] = 0;
            }
            if (si >= 0) {
                memcpy(c->usb->desc[si].data, str, sizeof(str));
                c->usb->desc[si].len = sizeof(str);
            }
        }
        c->usb_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sim_usb_up, c);
        qemu_chr_fe_init(&c->usb_chr, serial_hd(0), &error_fatal);
        qemu_chr_fe_set_handlers(&c->usb_chr, sim_usb_can_receive, sim_usb_receive, sim_usb_event, NULL, c, NULL, true);
    } else if (on_can) {
        /* Klipper on CAN (an attached toolhead board): its frames to and from the bus that boards_can_join() joins */
        static const KsCanHw can_hw = { .send = sim_can_send, .rx = sim_can_rx };
        KsCanHw hw_can = can_hw;

        hw_can.opaque = c;
        c->can = g_new0(KsCan, 1);
        kscan_init(c->can, &hw_can, c->mcu->uid);
    } else {
        gd32_sim(c->mcu, sim_rx);
        gd32_sim_baud(c->mcu, baud);
    }
    qemu_register_reset(sim_chip_reset, c);
    info_report("simulated chip \"%s\": Klipper %s for %s at %.0f Hz, from %s%s", name, c->version, c->mcu_name, c->k->freq, s->sim_fw,
                c->added ? "; commands without a model are named in the dictionary's static strings" : "; the dictionary as the firmware has it");
}

/* for whoever asks (qom-get /machine sim-state): "emulated", or what the simulated chip is doing */
static char *boards_get_sim_state(Object *obj, Error **errp)
{
    BoardState *s = BOARDS_MACHINE(obj);
    SimChip *c = s->sim;
    int i, objects = 0;

    if (!c) {
        return g_strdup("emulated");
    }
    for (i = 0; i < c->k->noid; i++) {
        objects += c->k->oid[i] != NULL;
    }
    return g_strdup_printf("simulated state=%s%s%s%s version=%s mcu=%s freq=%.0f objects=%d commands=%" PRIu64 " steps=%" PRIu64
                           " late=%" PRIu64 " moves=%d/%d wakes=%" PRIu64 " unmodelled=%d%s",
                           c->k->shutdown ? "shutdown" : c->k->configured ? "configured" : "waiting",
                           c->k->shutdown ? " error=\"" : "", c->k->shutdown ? c->k->error : "", c->k->shutdown ? "\"" : "",
                           c->version, c->mcu_name, c->k->freq, objects, c->k->commands, c->k->steps, c->k->too_close,
                           c->k->moves, c->k->move_count, c->runs, c->added,
                           !c->usb ? "" : !c->usb->alive ? " usb=off" : c->usb->config ? " usb=configured" : " usb=plugged");
}

static char *boards_get_sim(Object *obj, Error **errp)
{
    return g_strdup(BOARDS_MACHINE(obj)->sim_fw ?: "");
}

static void boards_set_sim(Object *obj, const char *value, Error **errp)
{
    BoardState *s = BOARDS_MACHINE(obj);

    g_free(s->sim_fw);
    s->sim_fw = value[0] ? g_strdup(value) : NULL;
}
