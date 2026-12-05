/*
 * The Creator 5's chips simulated (klipper_sim_c5.c.inc) on the simulated printer: what
 * klipper_sim_board.c.inc needs beyond the K1 family's chips.  Included by it.
 *
 *  - the firmware is an Intel .hex (OpenCreator's and FlashForge's builds): its data put
 *    together into an image before the dictionary is looked for;
 *  - the GD32H737's and the N32G455's analogue inputs: a pin is a converter's input as their
 *    firmware sets them up (cfg.rs H737_ADC and N32G455_ADC, the same tables), numbered for the
 *    board as unit x 32 + input; the chip's own temperature sensor too;
 *  - the eBoard's coil (KsHw.count_hz: board_count_hz()), its drivers' wire (KsHw.tmc_bus: the
 *    first driver on USART3's PB10, as board_uart_out() takes them), the lock motor's current
 *    (KsHw.pwm: TIM3 channel 3 on PB0 set up as the firmware sets it, which the board reads,
 *    n32_pin_pwm()), the mainboard's calibration words (KsHw.peek: the chip's memory map);
 *  - an N32's boot stage (FlashForge's, n32g4xx.c) stays in front of the simulated firmware as
 *    in front of a real one: "Ready" until the printer says 'A'; the model starts then, as the
 *    firmware does after the jump;
 *  - the move queues the Creator 5's Kalico builds report.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* a .hex's data as one image from its lowest address (gaps 0xff); NULL if it is not one */
static uint8_t *sim_c5_hex(const char *text, size_t len, size_t *out_len)
{
    GByteArray *img = g_byte_array_new();
    uint32_t base = 0, lowest = UINT32_MAX;
    const char *p = text, *end = text + len;
    bool any = false;

    /* first the lowest address, then the bytes */
    for (int pass = 0; pass < 2; pass++) {
        base = 0;
        for (p = text; p < end; p = memchr(p, '\n', end - p) ? (const char *)memchr(p, '\n', end - p) + 1 : end) {
            uint8_t rec[300];
            size_t n, i;

            while (p < end && (*p == '\r' || *p == ' ')) {
                p++;
            }
            if (p >= end || *p != ':') {
                continue;
            }
            for (n = 0; n < sizeof(rec) && p + 1 + 2 * n + 1 < end && g_ascii_isxdigit(p[1 + 2 * n]) && g_ascii_isxdigit(p[2 + 2 * n]); n++) {
                rec[n] = g_ascii_xdigit_value(p[1 + 2 * n]) << 4 | g_ascii_xdigit_value(p[2 + 2 * n]);
            }
            if (n < 5 || n < 5u + rec[0]) {
                continue;
            }
            if (rec[3] == 4) {
                base = (uint32_t)(rec[4] << 8 | rec[5]) << 16;
            } else if (rec[3] == 2) {
                base = (uint32_t)(rec[4] << 8 | rec[5]) << 4;
            } else if (rec[3] == 0) {
                uint32_t at = base + (rec[1] << 8 | rec[2]);

                if (!pass) {
                    lowest = MIN(lowest, at);
                    any = true;
                    continue;
                }
                if (at - lowest + rec[0] > 16 * 1024 * 1024) {
                    continue;           /* (not one chip's flash) */
                }
                if (img->len < at - lowest + rec[0]) {
                    size_t was = img->len;

                    g_byte_array_set_size(img, at - lowest + rec[0]);
                    memset(img->data + was, 0xff, img->len - was);
                }
                for (i = 0; i < rec[0]; i++) {
                    img->data[at - lowest + i] = rec[4 + i];
                }
            }
        }
        if (!any) {
            break;
        }
    }
    if (!any || !img->len) {
        g_byte_array_free(img, true);
        return NULL;
    }
    *out_len = img->len;
    return g_byte_array_free(img, false);
}

/* the firmware file's contents to look for the dictionary in: a .hex as its image */
static void sim_c5_firmware(char **fw, size_t *fw_len)
{
    size_t len;
    uint8_t *img;

    if (!*fw_len || (*fw)[0] != ':' || !(img = sim_c5_hex(*fw, *fw_len, &len))) {
        return;
    }
    g_free(*fw);
    *fw = (char *)img;
    *fw_len = len;
}

/* the analogue inputs: pin (port x 16 + n) -> unit x 32 + input */
static const struct { uint8_t pin, unit, input; } sim_h737_adc[] = {
    { GD32_PIN('C', 2), 2, 0 }, { GD32_PIN('C', 3), 2, 1 }, { GD32_PIN('F', 9), 2, 2 }, { GD32_PIN('F', 7), 2, 3 },
    { GD32_PIN('F', 5), 2, 4 }, { GD32_PIN('F', 3), 2, 5 }, { GD32_PIN('F', 10), 2, 6 }, { GD32_PIN('F', 8), 2, 7 },
    { GD32_PIN('F', 6), 2, 8 }, { GD32_PIN('F', 4), 2, 9 }, { GD32_PIN('C', 0), 2, 10 }, { GD32_PIN('C', 1), 2, 11 },
    { GD32_PIN('A', 6), 0, 3 }, { GD32_PIN('C', 4), 0, 4 }, { GD32_PIN('B', 1), 0, 5 }, { GD32_PIN('A', 7), 0, 7 },
    { GD32_PIN('C', 5), 0, 8 }, { GD32_PIN('B', 0), 0, 9 }, { GD32_PIN('A', 2), 0, 14 }, { GD32_PIN('A', 3), 0, 15 },
    { GD32_PIN('A', 0), 0, 16 }, { GD32_PIN('A', 1), 0, 17 }, { GD32_PIN('A', 4), 0, 18 }, { GD32_PIN('A', 5), 0, 19 },
}, sim_n32g455_adc[] = {
    { GD32_PIN('A', 0), 0, 1 }, { GD32_PIN('A', 1), 0, 2 }, { GD32_PIN('A', 6), 0, 3 }, { GD32_PIN('A', 3), 0, 4 },
    { GD32_PIN('A', 4), 1, 1 }, { GD32_PIN('A', 5), 1, 2 }, { GD32_PIN('B', 1), 1, 3 }, { GD32_PIN('A', 7), 1, 4 },
    { GD32_PIN('C', 4), 1, 5 }, { GD32_PIN('C', 0), 1, 6 }, { GD32_PIN('C', 1), 1, 7 }, { GD32_PIN('C', 2), 1, 8 },
    { GD32_PIN('C', 3), 1, 9 }, { GD32_PIN('A', 2), 1, 11 }, { GD32_PIN('C', 5), 1, 12 }, { GD32_PIN('B', 2), 1, 13 },
    { GD32_PIN('B', 11), 2, 1 }, { GD32_PIN('E', 9), 2, 2 }, { GD32_PIN('E', 13), 2, 3 }, { GD32_PIN('E', 12), 2, 4 },
    { GD32_PIN('B', 13), 2, 5 }, { GD32_PIN('E', 8), 2, 6 }, { GD32_PIN('D', 10), 2, 7 }, { GD32_PIN('D', 11), 2, 8 },
    { GD32_PIN('D', 12), 2, 9 }, { GD32_PIN('D', 13), 2, 10 }, { GD32_PIN('D', 14), 2, 11 }, { GD32_PIN('B', 0), 2, 12 },
    { GD32_PIN('E', 7), 2, 13 }, { GD32_PIN('E', 10), 2, 14 }, { GD32_PIN('E', 11), 2, 15 },
    { GD32_PIN('E', 14), 3, 1 }, { GD32_PIN('E', 15), 3, 2 }, { GD32_PIN('B', 12), 3, 3 }, { GD32_PIN('B', 14), 3, 4 },
    { GD32_PIN('B', 15), 3, 5 }, { GD32_PIN('D', 8), 3, 12 }, { GD32_PIN('D', 9), 3, 13 },
};

/* the board's input number for a pin of an H737 or N32G455; -1: not one of these chips' (or no input) */
static int sim_c5_adc_channel(SimChip *c, int pin)
{
    BoardState *s = c->board;
    int family = s->d->family[s->chip];
    bool temp = pin == ks_pin_number(c->k, "ADC_TEMPERATURE", 15);
    unsigned i;

    if (family == GD32_H737) {
        if (temp) {
            return GD32H737_ADC(2, 18);
        }
        for (i = 0; i < ARRAY_SIZE(sim_h737_adc); i++) {
            if (sim_h737_adc[i].pin == pin) {
                return sim_h737_adc[i].unit * 32 + sim_h737_adc[i].input;
            }
        }
        return 1000;
    }
    if (family == GD32_N32G455 || family == GD32_N32G430) {
        if (temp) {
            return 16;                  /* ADC1's input 16 */
        }
        for (i = 0; i < ARRAY_SIZE(sim_n32g455_adc) && family == GD32_N32G455; i++) {
            if (sim_n32g455_adc[i].pin == pin) {
                return sim_n32g455_adc[i].unit * 32 + sim_n32g455_adc[i].input;
            }
        }
        return 1000;
    }
    return -1;
}

static double sim_c5_count_hz(void *opaque, int pin)
{
    SimChip *c = opaque;
    BoardState *s = c->board;

    return board_count_hz(&s->link[s->chip], pin);
}

/* the eBoard's drivers' wire (bus 0: USART3, sending on PB10): the first driver on it hears and answers */
static int sim_c5_tmc_bus(void *opaque, int bus, const uint8_t *msg, int len, uint8_t answer[8])
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    int tx = s->chip << 8 | GD32_PIN('B', 10), i;

    for (i = 0; i < s->d->ndriver && bus == 0; i++) {
        Driver *d = &s->driver[i];

        if (d->tx_pin != tx || !d->uart_timer || (len != 4 && len != 8)) {
            continue;
        }
        d->read_waits = false;
        driver_datagram(d, msg, len, 0, 0);
        if (!d->read_waits) {
            return 0;
        }
        d->read_waits = false;
        driver_reply(d, d->read_reg, answer);
        return 8;
    }
    return 0;
}

/*
 * A timer's PWM: on an N32G455's PB0 (TIM3 channel 3, the eBoard's lock motor current) the
 * timer's registers as the firmware sets them - mode 1 (high for the first CCR3 counts), the
 * channel on, the period PWM_MAX counts - which is what the board reads (n32_pin_pwm()).
 */
static void sim_c5_pwm(void *opaque, int pin, uint32_t cycle_ticks, uint32_t value, uint32_t value_max)
{
    SimChip *c = opaque;
    BoardState *s = c->board;
    static const hwaddr tim3 = 0x40000400;
    const struct { hwaddr reg; uint32_t v; } w[] = {
        { 0x2c, value_max - 1 }, { 0x3c, MIN(value, value_max) }, { 0x1c, 6 << 4 }, { 0x20, 1 << 8 }, { 0x00, 1 },
    };
    unsigned i;

    if (s->d->family[s->chip] != GD32_N32G455 || pin != GD32_PIN('B', 0) || !value_max) {
        return;
    }
    for (i = 0; i < ARRAY_SIZE(w); i++) {
        uint32_t v = cpu_to_le32(w[i].v);

        address_space_write(CPU(c->mcu->armv7m.cpu)->as, tim3 + w[i].reg, MEMTXATTRS_UNSPECIFIED, &v, 4);
    }
}

/* (the processor's own view of the memory: the chip's ROM words are in its container, not the system's) */
static bool sim_c5_peek(void *opaque, uint32_t addr, int size, uint32_t *value)
{
    SimChip *c = opaque;
    uint8_t b[4] = { 0 };

    if (size < 1 || size > 4 ||
        address_space_read(CPU(c->mcu->armv7m.cpu)->as, addr, MEMTXATTRS_UNSPECIFIED, b, size) != MEMTX_OK) {
        return false;
    }
    *value = ldl_le_p(b);
    return true;
}

/* the moves the Creator 5's Kalico builds hold (their emulated chips' config answers); 0: not one of them */
static int sim_c5_move_count(const char *mcu)
{
    static const struct { const char *mcu; int moves; } known[] = {
        { "gd32h737vgt6", 4096 }, { "n32g455ccl7", 4096 }, { "n32g455rel7", 4096 }, { "n32g430f8s7", 3712 },
    };
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(known); i++) {
        if (!strcmp(mcu, known[i].mcu)) {
            return known[i].moves;
        }
    }
    return 0;
}

/* an N32 with FlashForge's boot stage: it has the line until it jumps to the program */
static bool sim_c5_stage_open(SimChip *c)
{
    return c->mcu->n32 && n32_line_open(c->mcu);
}

/*
 * The firmware's "reset" command on an N32: as both firmware sets do it, the eBoard's and the
 * heaterBoard's first leave 0x1234 in the backup domain's data register 1 (their boot stage then
 * starts the program at once); then the chip resets - its peripherals as after a reset, and the
 * levelBoard's boot stage has the line again, "Ready" until the printer says 'A' (n32g4xx.c).
 * Until 2026-12-04 the simulated chip only started again by itself: a FIRMWARE_RESTART found
 * no boot stage on the levelBoard.
 */
static void sim_c5_reset_command(SimChip *c)
{
    BoardState *s = c->board;
    int family = s->d->family[s->chip];
    uint32_t flag = cpu_to_le32(0x1234);

    if (!c->mcu->n32 || s->d->no_boot_stage[s->chip]) {
        return;
    }
    if (family == GD32_N32G455) {
        address_space_write(CPU(c->mcu->armv7m.cpu)->as, 0x40006c04, MEMTXATTRS_UNSPECIFIED, &flag, 4);
    }
    n32_reset(c->mcu);
}

static void sim_c5_init(SimChip *c, KsHw *hw)
{
    BoardState *s = c->board;
    int family = s->d->family[s->chip];

    hw->count_hz = sim_c5_count_hz;
    hw->tmc_bus = sim_c5_tmc_bus;
    hw->pwm = sim_c5_pwm;
    hw->peek = sim_c5_peek;
    if (family == GD32_H737) {
        /*
         * The model sleeps between its timers, as Kalico does: the H737's emulator is left without
         * the idle catch-up (gd32_init(): the K3's firmware never sleeps), and a sleeping chip's
         * time fell behind the host's by each wake-up's cost - 0.6 ms a second, so the printer was
         * slowed for it all the way to 20 (lag_tick()).
         */
        icount_idle_catch_up = true;
    }
    if ((family == GD32_N32G455 || family == GD32_N32G430) && !s->d->no_boot_stage[s->chip]) {
        n32_set_app(c->mcu, family == GD32_N32G430 ? N32G430_APP : N32G455_APP, true);
        c->stage = true;
    }
}
