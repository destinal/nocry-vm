/*
 * The FlashForge Creator 5's four chips as Kalico's Creator 5 builds have them (OpenCreator):
 * what their firmware does beyond Klipper's own commands.  Included by klipper_sim.c.inc; no
 * QEMU in it.  Which chip a dictionary is comes from its commands: config_mclib - the mainboard
 * (GD32H737), get_emcu_pa_value - the eBoard on the carriage (N32G455), get_basic_param without it
 * - the levelBoard (N32G430).  The heaterBoard (N32G455) needs nothing of this file.
 *
 * Written from the protocol (the dictionaries' formats, what Kalico's host modules send and
 * expect) and from facts about what the firmware does, in our own words - no firmware code is
 * copied or translated (Kalico is GPL-3.0; docs/creator5-provenance.md).
 *
 * The mainboard turns its motors itself, by field-oriented control; its steppers' step and
 * direction "pins" (port J) are the firmware's own.  The simulated mainboard is a perfect motor
 * controller: each step moves the rotor one microstep - the board is told by a whole pulse on
 * the step pin (KSim.step_pulse), which moves the axis as a driver's step does (the board then
 * does not turn the rotor by its currents).  No slip, no stall, no coil currents; the motor
 * commands (config_mclib, mclib_*) are kept and answered as such a motor would:
 *   config_mclib oid stepper rs ls km       stepper 0-2 (X, Y, Z); 3: "Unsupported mainBoardGD motor"
 *   mclib_set_current, _config_microstep, _config_stalldetect, _set_vfa_delay,
 *   _set_resonance_damp, _config_slip, _set_feedforward, _set_pi_scale, _set_ripple,
 *   _clear_slip_log                          taken (nothing of them changes a perfect motor)
 *   mclib_query_status                       mclib_status: no stall, no slips, no samples
 *   mclib_query_slip_event                   mclib_slip_event valid=0 (none logged)
 *   mclib_query_timing                       mclib_timing, mclib_timing_run, mclib_quality: zeros
 *
 * The eddy detectors.  The eBoard and the levelBoard each count a coil's oscillator with a timer
 * (eBoard: 500 swings on PA12; levelBoard: 501 on PA0) and take the chip's own clock between two
 * counts as a sample - 36000 ticks of 144 MHz at 2 MHz.  The board says how fast the coil swings
 * (KsHw.count_hz).  Their firmware watches the samples for a change against a baseline and makes
 * a pin of its own of it - the eBoard's PG0 (the [probe]), the levelBoard's PD0 ([e_stop X/Y/Z]):
 * high is "nothing", low "a change".  As the firmware does it:
 *   - each sample is smoothed (a quarter of the way to it each time, in sixteenths) and compared
 *     with the baseline: the eBoard goes low when the smoothed change is at or below its threshold
 *     (a negative number: a faster swing, metal coming nearer) four samples running, high again
 *     when it is 2 above for three; the levelBoard low when the size of the change is at or above
 *     its threshold four running, high when 2 below for three;
 *   - every 500 us the latest sample goes into a ring of 11; once the ring's median has stood
 *     still (median absolute deviation 2 or less) for 2 s, the baseline is the samples' running
 *     average (each time three quarters of it and the sample) and the threshold follows the
 *     ring's noise (three times it; the eBoard -20 to -60, the levelBoard 20 to 60);
 *   - while that is watched, a sample beyond 150 of the reference fifteen times running sets the
 *     pin low at once; a moderate change held long (eBoard 200 samples: the new baseline;
 *     levelBoard 100: the new reference) is taken as the new resting value;
 *   - the eBoard calibrates over and over (the ring refills after each); the levelBoard once after
 *     its start and after GET_BASIC_PARAM / endstop_recover_state;
 *   - the eBoard's pin reads low with no samples (fewer than two, or none for 5 ms); homing
 *     (endstop_home) clears its smoothing and sets it low until three samples say otherwise; the
 *     levelBoard's reads high until samples say otherwise, and homing off sets it high.
 *   set_trigger_threshold threshold          trigger_threshold (the eBoard refuses beyond +-200)
 *   get_basic_param num                      param_value: the baseline, |sample - baseline|; then it
 *                                            calibrates anew
 *   remove_peel action                       peel_data: the last change; the baseline the last sample
 *   endstop_recover_state oid                the switch stops homing; the detector as after homing
 *                                            (eBoard) or calibrating anew (levelBoard)
 * The eBoard's flow calibration (pa_action 11: its counts stop while it samples the extruder
 * driver's load figure; another action: they go on) is taken, and get_emcu_pa_value answers 0 -
 * the driver model's load figure is 0, so the firmware's comparison would not match either.
 *
 * c5_tmc_uart_send bus write read   the eBoard's four extruder drivers share one wire on its
 *   USART3 (bus 0): a write (8 bytes) is answered with nothing, a read (4 bytes) with the request's
 *   echo and the driver's 8 bytes, as the firmware's receiver catches both.
 * config_lis2dw / query_lis2dw / query_lis2dw_status   the carriage's LIS2DW12 on SPI: every
 *   rest_ticks the queue's fill (FIFO_SAMPLES), and while 8 or more measurements wait, 8 at once
 *   (48 bytes from OUT_X_L) as one sensor_bulk_data.
 * config_pwm_out / queue_pwm_out / set_pwm_out   a timer's PWM on a pin (KsHw.pwm): the eBoard's
 *   lock motor current (A4988_REF).
 * debug_read order addr   the chip's memory (KsHw.peek): the mainboard reads its temperature
 *   sensor's calibration words so.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef MIN                             /* (QEMU's, in the emulator; the stand-alone test has none) */
#define MIN(a, b)       ((a) < (b) ? (a) : (b))
#define MAX(a, b)       ((a) > (b) ? (a) : (b))
#endif

enum { KC5_NONE, KC5_MAINBOARD, KC5_EBOARD, KC5_LEVELBOARD };

#define KC5_RING        11
#define KC5_CAL_US      500             /* the calibration's look at the latest sample */
#define KC5_STEADY_US   2000000         /* how long the ring must stand still */
#define KC5_SILENT_US   5000            /* the eBoard: no sample for this long - no signal */
#define KC5_LARGE       150

typedef struct KsC5 {
    int coil_pin, own_pin;              /* the counted pin; the firmware's own pin */
    int swings;                         /* the oscillator's swings between two samples */
    KsTimer count_tm, cal_tm;
    double next_count;                  /* the clock of the next count, to the fraction */
    uint64_t last_count;
    /* the detector */
    uint32_t ring[KC5_RING];
    int ring_n, ring_at;
    uint32_t sample, baseline, reference, average, mad;
    int32_t smooth;                     /* sixteenths of the change */
    int32_t change;                     /* the last sample less the baseline */
    int threshold;
    int moderate, large;
    int below, above;                   /* samples in a row that say "low", "high" */
    bool low;                           /* the firmware's pin is low */
    bool at_once, fresh, calibrating, ready, watching, steady, primed;
    uint64_t steady_until;
    int counts;                         /* the eBoard: samples since the stream began, up to 2 */
    bool counting;                      /* the eBoard: its counter runs (not while it samples for pa_action) */
} KsC5;

static uint32_t kc5_abs(uint32_t a, uint32_t b)
{
    return a >= b ? a - b : b - a;
}

static void kc5_sort(uint32_t *v, int n)
{
    int i, j;

    for (i = 1; i < n; i++) {
        uint32_t x = v[i];

        for (j = i; j > 0 && v[j - 1] > x; j--) {
            v[j] = v[j - 1];
        }
        v[j] = x;
    }
}

/* the ring's median, the median of the distances from it, and the root of the mean square of those */
static void kc5_stats(KsC5 *c, uint32_t *median, uint32_t *mad, uint32_t *rms)
{
    uint32_t s[KC5_RING];
    double sq = 0;
    int i, n = c->ring_n;

    memcpy(s, c->ring, n * sizeof(s[0]));
    kc5_sort(s, n);
    *median = s[n / 2];
    for (i = 0; i < n; i++) {
        double d = (double)c->ring[i] - (double)*median;

        s[i] = kc5_abs(c->ring[i], *median);
        sq += d * d;
    }
    kc5_sort(s, n);
    *mad = s[n / 2];
    *rms = (uint32_t)sqrt(sq / n);
}

/* the threshold from the ring's noise: three times the larger of its rms and 1.5 x its deviation */
static int kc5_noise_threshold(KSim *k, uint32_t rms, uint32_t mad)
{
    uint32_t noise = MAX(rms, mad * 3 / 2);
    int t = 3 * (int)MAX(noise, 1u);

    t = MIN(MAX(t, 20), 60);
    return k->c5_kind == KC5_EBOARD ? -t : t;
}

static void kc5_ring_clear(KsC5 *c)
{
    c->ring_n = c->ring_at = 0;
    c->moderate = c->large = 0;
    c->steady = false;
}

/* the eBoard: the stream of samples begins again (counting: whether its counter runs) */
static void kc5_restream(KsC5 *c, bool counting)
{
    c->counting = counting;
    c->counts = 0;
    c->fresh = false;
    kc5_ring_clear(c);
    c->average = 0;
    c->mad = 0;
    c->at_once = false;
    c->low = true;
}

/* a new baseline from the sample now, and a calibration begins (get_basic_param; the levelBoard's recover) */
static void kc5_calibrate_anew(KsC5 *c)
{
    c->baseline = c->reference = c->sample;
    c->average = c->sample * 4;
    kc5_ring_clear(c);
    c->smooth = 0;
    c->below = c->above = 0;
    c->at_once = false;
    c->change = 0;
    c->low = false;
    c->calibrating = true;
    c->ready = true;
    c->primed = true;
}

/* which sample the calibration takes: the sample, or (a moderate change not yet held long) the resting value */
static uint32_t kc5_pick(KSim *k, KsC5 *c, uint32_t s)
{
    bool eb = k->c5_kind == KC5_EBOARD;
    uint32_t d = (uint16_t)kc5_abs(s, c->reference);
    uint32_t limit = (uint32_t)abs(c->threshold);

    if (eb && !c->watching) {
        c->moderate = c->large = 0;
        return s;
    }
    if (d <= limit && d <= KC5_LARGE) {
        c->moderate = c->large = 0;
        return s;
    }
    if (d <= KC5_LARGE) {
        c->large = 0;
        if (++c->moderate == (eb ? 200 : 100)) {
            c->moderate = 0;
            c->reference = s;
            if (eb) {
                c->baseline = s;
            }
            return s;
        }
        return eb ? c->baseline : c->reference;
    }
    if (++c->large == 15) {
        c->at_once = true;
        if (eb) {
            c->large = 0;
        }
    } else if (!eb && c->large > 255) {
        c->large = 0;                   /* (a byte's count) */
    }
    return s;
}

static void kc5_finish(KSim *k, KsC5 *c, uint32_t median, uint32_t mad, uint32_t rms)
{
    c->baseline = c->reference = c->average / 4;
    c->threshold = kc5_noise_threshold(k, rms, mad);
    c->calibrating = false;
    if (k->c5_kind == KC5_EBOARD) {
        kc5_ring_clear(c);
        c->ready = true;
    }
}

/* every 500 us: the latest sample, if one came, into the calibration */
static void kc5_cal_event(KSim *k, KsTimer *tm)
{
    KsC5 *c = k->c5;
    bool eb = k->c5_kind == KC5_EBOARD;
    uint32_t median, mad, rms, picked;

    ks_timer_set(k, tm, tm->t + ks_us(k, KC5_CAL_US));
    if (eb && c->counting && c->counts && k->now - c->last_count > ks_us(k, KC5_SILENT_US)) {
        kc5_restream(c, true);
    }
    if (!c->fresh) {
        goto out;
    }
    c->fresh = false;
    if (!eb && !c->calibrating) {
        return;
    }
    if (!eb && !c->primed) {
        c->baseline = c->reference = c->sample;
        c->average = c->sample * 4;
        c->primed = true;
    }
    picked = kc5_pick(k, c, c->sample);
    c->ring[c->ring_at] = picked;
    c->ring_at = (c->ring_at + 1) % KC5_RING;
    c->ring_n = MIN(c->ring_n + 1, KC5_RING);
    if (!eb) {
        c->average = c->sample + 3 * c->average / 4;
    }
    if (c->ring_n < KC5_RING) {
        goto out;
    }
    kc5_stats(c, &median, &mad, &rms);
    if (eb && !c->calibrating) {
        c->average = median * 4;
        c->calibrating = c->steady = true;
        c->steady_until = k->now + ks_us(k, KC5_STEADY_US);
        goto out;
    }
    c->mad = mad;
    if (mad > 2) {
        c->steady = false;
        goto out;
    }
    if (!c->steady) {
        c->steady = true;
        c->steady_until = k->now + ks_us(k, KC5_STEADY_US);
        if (eb) {
            c->average = median * 4;
        } else {
            return;
        }
    } else if (eb) {
        c->average = picked + 3 * c->average / 4;
    }
    if (k->now >= c->steady_until) {
        kc5_finish(k, c, median, mad, rms);
    }
out:
    if (eb && c->ready && !c->watching) {
        c->watching = true;
        c->reference = c->baseline;
    }
}

/* a sample, as the firmware's pin follows it */
static void kc5_classify(KSim *k, KsC5 *c)
{
    bool at_once = c->at_once;
    int32_t metric;

    c->at_once = false;
    if (k->c5_kind == KC5_EBOARD) {
        if (c->sample == 0 || c->sample > 0xffff) {
            return;
        }
        if (at_once) {
            c->low = true;
            c->below = c->above = 0;
            return;
        }
        c->change = (int32_t)(c->sample - c->baseline);
        c->smooth += (c->change * 16 - c->smooth) >> 2;
        metric = c->smooth >> 4;
        if (metric <= c->threshold) {
            c->above = 0;
            if (++c->below >= 4) {
                c->below = 4;
                c->low = true;
            }
        } else if (metric >= c->threshold + 2) {
            c->below = 0;
            if (++c->above >= 3) {
                c->above = 3;
                c->low = false;
            }
        } else if (!c->low) {
            c->below = 0;
        } else {
            c->above = 0;
        }
        return;
    }
    if (!c->sample) {
        return;
    }
    c->change = (int32_t)(c->sample - c->baseline);
    if (at_once) {
        c->low = true;
        c->below = c->above = 0;
        return;
    }
    c->smooth += ((int32_t)(16 * (uint16_t)kc5_abs(c->sample, c->baseline)) - c->smooth) >> 2;
    metric = c->smooth >> 4;
    if (metric >= c->threshold) {
        c->above = 0;
        if (++c->below >= 4) {
            c->low = true;
            c->below = 0;
        }
    } else if (metric < c->threshold - 2) {
        c->below = 0;
        if (++c->above >= 3) {
            c->low = false;
            c->above = 0;
        }
    } else {
        c->below = c->above = 0;
    }
}

/* the counter's update: the chip's clock since the last one is the sample */
static void kc5_count_event(KSim *k, KsTimer *tm)
{
    KsC5 *c = k->c5;
    double hz = k->hw.count_hz ? k->hw.count_hz(k->hw.opaque, c->coil_pin) : 0;
    uint64_t elapsed = k->now - c->last_count;

    if (hz < 1000) {
        /* nothing swings: no counts; looked at again in a millisecond */
        c->next_count = (double)(k->now + ks_us(k, 1000));
        ks_timer_set(k, tm, (uint64_t)c->next_count);
        return;
    }
    c->next_count += c->swings * k->freq / hz;
    if (c->next_count < (double)k->now + 1) {
        c->next_count = (double)k->now + 1;
    }
    ks_timer_set(k, tm, (uint64_t)c->next_count);
    c->last_count = k->now;
    if (k->c5_kind == KC5_EBOARD) {
        if (!c->counting) {
            return;
        }
        if (!c->counts) {
            c->counts = 1;              /* the first update only starts the stream */
            return;
        }
        if (elapsed > 0xffff) {
            kc5_restream(c, true);
            return;
        }
        c->counts = 2;
        c->sample = (uint32_t)elapsed;
    } else {
        c->sample = (uint16_t)elapsed;
    }
    c->fresh = true;
    kc5_classify(k, c);
}

static int ks_c5_pin(KSim *k, int pin)
{
    KsC5 *c = k->c5;

    if (!c || pin != c->own_pin || !k->hw.count_hz) {
        return -1;                      /* (no coil to count - the replay comparison: the pin as the board says) */
    }
    if (k->c5_kind == KC5_EBOARD) {
        if (!c->counting || c->counts < 2) {
            return 0;
        }
        if (k->now - c->last_count > ks_us(k, KC5_SILENT_US)) {
            kc5_restream(c, true);
            return 0;
        }
    }
    return !c->low;
}

static void ks_c5_endstop_home(KSim *k, bool on)
{
    KsC5 *c = k->c5;

    if (!c) {
        return;
    }
    if (k->c5_kind == KC5_EBOARD && on) {
        c->low = true;                  /* armed: low until three samples say otherwise */
        c->smooth = 0;
        c->below = c->above = 0;
        c->at_once = false;
        c->change = 0;
    } else if (k->c5_kind == KC5_LEVELBOARD && !on) {
        c->low = false;
    }
}

/* which of the Creator 5's chips this dictionary is (by the commands it has) */
static bool kc5_has(KSim *k, const char *name)
{
    int i;

    for (i = 0; i < KS_IDS; i++) {
        if (k->cmd[i].known && !strcmp(k->cmd[i].name, name)) {
            return true;
        }
    }
    return false;
}

/* the builds' own constants: C5_MAINBOARD_STEP_BOTH_EDGE (the mainboard's virtual step pins), C5_EBOARD_TMC_UART (the eBoard) */
static void ks_c5_constant(KSim *k, const char *name)
{
    if (!strcmp(name, "C5_MAINBOARD_STEP_BOTH_EDGE")) {
        k->c5_kind = KC5_MAINBOARD;
    } else if (!strcmp(name, "C5_EBOARD_TMC_UART")) {
        k->c5_kind = KC5_EBOARD;
    }
}

static void ks_c5_init(KSim *k)
{
    KsC5 *c;

    if (k->c5_kind == KC5_MAINBOARD) {
        k->step_pulse = true;
        return;
    }
    if (k->c5_kind != KC5_EBOARD) {
        /* the levelBoard says no constant of its own: an N32G430 with the detector's commands */
        if (strncmp(k->mcu, "n32g430", 7) || !kc5_has(k, "get_basic_param")) {
            k->c5_kind = KC5_NONE;
            return;
        }
        k->c5_kind = KC5_LEVELBOARD;
    }
    c = k->c5 = calloc(1, sizeof(*c));
    c->count_tm.fn = kc5_count_event;
    c->cal_tm.fn = kc5_cal_event;
    c->count_tm.obj = c->cal_tm.obj = c;
    if (k->c5_kind == KC5_EBOARD) {
        c->coil_pin = ks_pin_number(k, "PA12", 4);
        c->own_pin = ks_pin_number(k, "PG0", 3);
        c->swings = 500;
    } else {
        c->coil_pin = ks_pin_number(k, "PA0", 3);
        c->own_pin = ks_pin_number(k, "PD0", 3);
        c->swings = 501;
    }
}

/* the chip starts: its counter and the detector as the firmware sets them up */
static void ks_c5_start(KSim *k)
{
    KsC5 *c = k->c5;

    if (!c) {
        return;
    }
    memset(c->ring, 0, sizeof(c->ring));
    c->sample = c->baseline = c->reference = c->average = c->mad = 0;
    c->smooth = c->change = 0;
    c->below = c->above = 0;
    c->ready = c->watching = c->steady = false;
    c->last_count = k->now;
    c->next_count = (double)k->now;
    c->count_tm.at = c->cal_tm.at = 0;  /* (the heap was emptied) */
    if (k->c5_kind == KC5_EBOARD) {
        c->threshold = -20;
        c->calibrating = c->primed = false;
        kc5_restream(c, true);
    } else {
        c->threshold = 25;
        kc5_calibrate_anew(c);          /* (from a sample of 0: the first samples are far from it) */
        c->fresh = false;
    }
    ks_timer_set(k, &c->count_tm, k->now + 1);
    ks_timer_set(k, &c->cal_tm, k->now + ks_us(k, KC5_CAL_US));
}

static void ks_c5_shutdown(KSim *k)
{
    if (k->c5 && k->c5_kind == KC5_EBOARD) {
        kc5_restream(k->c5, true);
    }
}

/* ---- the detectors' commands ---- */

static void ks_c5_set_threshold(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    int32_t t = (int32_t)a[0];

    if (!k->c5) {
        return;
    }
    if (k->c5_kind == KC5_EBOARD && (t < -200 || t > 200)) {
        ks_shutdown(k, "Invalid trigger threshold");
        return;
    }
    k->c5->threshold = t;
    KS_SEND(k, KR_TRIGGER_THRESHOLD, t);
}

static void ks_c5_basic_param(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsC5 *c = k->c5;
    uint32_t was;

    if (!c) {
        return;
    }
    was = c->baseline;
    kc5_calibrate_anew(c);
    KS_SEND(k, KR_PARAM_VALUE, was, kc5_abs(c->sample, was));
}

static void ks_c5_remove_peel(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsC5 *c = k->c5;
    int32_t change;

    if (!c) {
        return;
    }
    change = c->change;
    c->baseline = c->sample;
    KS_SEND(k, KR_PEEL_DATA, change);
}

static void ks_c5_endstop_recover(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_ENDSTOP);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    o->u.es.homing = o->u.es.over = false;
    o->u.es.trsync = -1;
    if (k->c5_kind == KC5_LEVELBOARD) {
        kc5_calibrate_anew(k->c5);
    } else {
        ks_c5_endstop_home(k, true);
    }
}

static void ks_c5_pa_action(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (k->c5 && k->c5_kind == KC5_EBOARD) {
        kc5_restream(k->c5, a[0] != 11);
    }
}

static void ks_c5_pa_value(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KS_SEND(k, KR_PA_VALUE, 0);
}

/* ---- the eBoard's drivers' wire ---- */

static void ks_c5_tmc(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    uint8_t reply[12], answer[8];
    int n = 0;

    if (a[0] == 0 && ((dlen == 4 && a[2] == 8) || (dlen == 8 && a[2] == 0)) && k->hw.tmc_bus) {
        int got = k->hw.tmc_bus(k->hw.opaque, a[0], data, dlen, answer);

        if (dlen == 4) {
            memcpy(reply, data, 4);     /* the request's echo on the one wire */
            n = 4;
            if (got == 8) {
                memcpy(reply + 4, answer, 8);
                n = 12;
            }
        }
    }
    ks_send(k, KR_C5_TMC, (const int64_t[]){ a[0], n }, reply, n);
}

/* ---- a timer's PWM ---- */

static void ks_pwm_apply(KSim *k, KsObj *o, uint32_t value)
{
    o->u.pwm.value = value;
    if (k->hw.pwm) {
        k->hw.pwm(k->hw.opaque, o->u.pwm.pin, o->u.pwm.cycle, value, k->pwm_max ? k->pwm_max : 255);
    }
}

static void ks_pwm_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    if (o->u.pwm.pending) {
        o->u.pwm.pending = false;
        ks_pwm_apply(k, o, o->u.pwm.next);
        if (o->u.pwm.max_duration && o->u.pwm.value != o->u.pwm.def) {
            ks_timer_set(k, tm, tm->t + o->u.pwm.max_duration);
        }
        return;
    }
    ks_shutdown(k, "Missed scheduling of next hard pwm event");
}

static void ks_config_pwm_out(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_PWM);

    if (!o) {
        return;
    }
    o->tm.fn = ks_pwm_event;
    o->u.pwm.pin = a[1];
    o->u.pwm.cycle = a[2];
    o->u.pwm.def = a[4];
    o->u.pwm.max_duration = a[5];
    ks_pwm_apply(k, o, a[3]);
}

static void ks_queue_pwm_out(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_PWM);
    uint64_t clock = ks_clock64(k, a[1]);

    if (!o || !ks_too_close(k, clock)) {
        return;
    }
    o->u.pwm.pending = true;
    o->u.pwm.next = a[2];
    o->u.pwm.clock = clock;
    ks_timer_set(k, &o->tm, clock < k->now ? k->now : clock);
}

static void ks_set_pwm_out(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (k->hw.pwm) {
        k->hw.pwm(k->hw.opaque, a[0], a[1], a[2], k->pwm_max ? k->pwm_max : 255);
    }
}

/* ---- the chip's memory ---- */

static void ks_debug_read(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    uint32_t v = 0;
    int size = a[0] == 0 ? 1 : a[0] == 1 ? 2 : 4;

    if (!k->hw.peek || !k->hw.peek(k->hw.opaque, (uint32_t)a[1], size, &v)) {
        v = 0;
    }
    KS_SEND(k, KR_DEBUG_RESULT, v);
}

/* ---- the mainboard's motors ---- */

static void ks_config_mclib(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o;

    if (a[1] == 3) {
        ks_shutdown(k, "Unsupported mainBoardGD motor");
        return;
    }
    if (a[1] > 3 || !a[3]) {
        ks_shutdown(k, "Invalid mclib configuration");
        return;
    }
    o = ks_obj_new(k, a[0], KO_MCLIB);
    if (o) {
        o->u.mclib.stepper = a[1];
    }
}

static void ks_mclib_take(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    ks_obj(k, a[0], KO_MCLIB);
}

static void ks_mclib_set_current(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_MCLIB);

    if (o) {
        o->u.mclib.run_ma = a[1];
        o->u.mclib.hold_ma = a[2];
    }
}

static void ks_mclib_status(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (ks_obj(k, a[0], KO_MCLIB)) {
        KS_SEND(k, KR_MCLIB_STATUS, a[0], 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    }
}

static void ks_mclib_slip_event(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (ks_obj(k, a[0], KO_MCLIB)) {
        KS_SEND(k, KR_MCLIB_SLIP, a[0], a[1], 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    }
}

static void ks_mclib_timing(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (ks_obj(k, a[0], KO_MCLIB)) {
        KS_SEND(k, KR_MCLIB_TIMING, a[0], 0, 0, 0, 0, 0, 0, 0);
        KS_SEND(k, KR_MCLIB_TIMING_RUN, a[0], 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
        KS_SEND(k, KR_MCLIB_QUALITY, a[0], 0, 0);
    }
}

/* ---- the carriage's accelerometer: an LIS2DW12 on SPI ---- */

#define LIS_FIFO_SAMPLES    0x2f
#define LIS_OUT_X_L         0x28
#define LIS_READ            0x80

static KsObj *ks_lis_spi(KSim *k, KsObj *o)
{
    int s = o->u.lis.spi_oid;

    return s >= 0 && s < k->noid && k->oid[s] && k->oid[s]->kind == KO_SPI ? k->oid[s] : NULL;
}

/* the queue's fill, asked of the chip */
static void ks_lis_fill(KSim *k, KsObj *o)
{
    uint8_t out[2] = { LIS_FIFO_SAMPLES | LIS_READ, 0 }, in[2] = { 0, 0 };
    KsObj *spi = ks_lis_spi(k, o);

    if (spi) {
        ks_spi_do(k, spi, out, in, 2);
    }
    if (in[1] & 0x40) {
        o->u.lis.overflows++;
    }
    o->u.lis.pending = (in[1] & 0x3f) * 6;
}

static void ks_lis_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    KsObj *spi = ks_lis_spi(k, o);

    if (o->u.lis.pending < KS_BULK_BYTES) {
        ks_lis_fill(k, o);
    }
    if (o->u.lis.pending >= KS_BULK_BYTES && spi) {
        uint8_t out[KS_BULK_BYTES + 1] = { LIS_OUT_X_L | LIS_READ }, in[KS_BULK_BYTES + 1] = { 0 };

        ks_spi_do(k, spi, out, in, sizeof(out));
        ks_send(k, KR_BULK_DATA, (const int64_t[]){ o->oid, o->u.lis.sequence, KS_BULK_BYTES }, in + 1, KS_BULK_BYTES);
        o->u.lis.sequence++;
        o->u.lis.pending -= KS_BULK_BYTES;
    }
    /* more waiting: at once (the firmware's task runs again); else after rest_ticks */
    ks_timer_set(k, tm, o->u.lis.pending >= KS_BULK_BYTES ? k->now + ks_us(k, 50) : k->now + o->u.lis.rest_ticks);
}

static void ks_config_lis2dw(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o;

    if (a[2] != 0) {
        ks_shutdown(k, "bus_type i2c unsupported");     /* (the Creator 5's is on SPI; no I2C model here) */
        return;
    }
    if (a[3] != 0 && a[3] != 1) {
        ks_shutdown(k, "model type invalid");
        return;
    }
    o = ks_obj_new(k, a[0], KO_LIS2DW);
    if (o) {
        o->tm.fn = ks_lis_event;
        o->u.lis.spi_oid = a[1];
    }
}

static void ks_query_lis2dw(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LIS2DW);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    if (!a[1]) {
        return;
    }
    o->u.lis.rest_ticks = a[1];
    o->u.lis.pending = 0;
    o->u.lis.sequence = 0;
    o->u.lis.overflows = 0;
    ks_timer_set(k, &o->tm, k->now + a[1]);
}

static void ks_query_lis2dw_status(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LIS2DW);

    if (o) {
        ks_lis_fill(k, o);
        /* (the two bytes' transfer at 4 MHz: some 5 us) */
        KS_SEND(k, KR_BULK_STATUS, o->oid, (uint32_t)k->now, (uint32_t)ks_us(k, 5), o->u.lis.sequence, o->u.lis.pending, o->u.lis.overflows);
    }
}

#define KS_C5_COMMANDS \
    { "debug_read", "order addr", ks_debug_read, KS_IN_SHUTDOWN }, \
    { "config_pwm_out", "oid pin cycle_ticks value default_value max_duration", ks_config_pwm_out }, \
    { "queue_pwm_out", "oid clock value", ks_queue_pwm_out }, \
    { "set_pwm_out", "pin cycle_ticks value", ks_set_pwm_out }, \
    { "set_trigger_threshold", "threshold", ks_c5_set_threshold }, \
    { "get_basic_param", "num", ks_c5_basic_param }, \
    { "remove_peel", "action", ks_c5_remove_peel }, \
    { "endstop_recover_state", "oid", ks_c5_endstop_recover }, \
    { "pa_action", "action pc", ks_c5_pa_action }, \
    { "get_emcu_pa_value", "", ks_c5_pa_value }, \
    { "c5_tmc_uart_send", "bus write* read", ks_c5_tmc }, \
    { "config_lis2dw", "oid bus_oid bus_oid_type lis_chip_type", ks_config_lis2dw }, \
    { "query_lis2dw", "oid rest_ticks", ks_query_lis2dw }, \
    { "query_lis2dw_status", "oid", ks_query_lis2dw_status }, \
    { "config_mclib", "oid stepper rs ls km", ks_config_mclib }, \
    { "mclib_config_microstep", "oid interpolate mstep", ks_mclib_take }, \
    { "mclib_config_stalldetect", "oid stallthrs", ks_mclib_take }, \
    { "mclib_set_current", "oid run_current hold_current", ks_mclib_set_current }, \
    { "mclib_set_resonance_damp", "oid tdx amp phase1 phase2", ks_mclib_take }, \
    { "mclib_set_vfa_delay", "oid delay", ks_mclib_take }, \
    { "mclib_config_slip", "oid mode", ks_mclib_take }, \
    { "mclib_set_feedforward", "oid gain", ks_mclib_take }, \
    { "mclib_set_pi_scale", "oid percent", ks_mclib_take }, \
    { "mclib_set_ripple", "oid harmonic dir index count freq amp phase", ks_mclib_take }, \
    { "mclib_clear_slip_log", "oid", ks_mclib_take }, \
    { "mclib_query_status", "oid", ks_mclib_status }, \
    { "mclib_query_slip_event", "oid index", ks_mclib_slip_event }, \
    { "mclib_query_timing", "oid", ks_mclib_timing },
