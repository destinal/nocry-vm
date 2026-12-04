/*
 * Creality's nozzle-pressure probe (prtouch_v2) with its sensor on an analogue input
 * ("use_adc": the CR-10 SE's piezo piece behind the nozzle, on the tool head's chip), for a
 * simulated chip (klipper_sim_prtouch.c.inc includes this; its HX711 half is there).
 *
 * What differs from the HX711 gauges, as Creality's compiled probe object does it (learnt from
 * the object and from the taps of an emulated CR-10 SE; nothing of it copied):
 *   - add_pres_prtouch's clk_pin is the analogue input; sda_pin is not used;
 *   - a reading is one conversion of each input, taken every acq_ms milliseconds (read_pres's
 *     and start_pres's acq_ms; deal_avgs at the last one given) - not "when the converter is
 *     ready" - and is sent and kept as it is: no resting value is taken off;
 *   - "touched", an input at a time, on the record of the last 32 readings: turned over
 *     (4096 less each) when the last reading is below the first, smoothed as the gauges' are
 *     (new = k1 * reading + (1 - k1) * last), and touched when the last min_hold of them are
 *     all at or above max_hold;
 *   - the record sent after a touch is the readings as tested, turned over where they were
 *     (an emulated CR-10 SE's first probing after homing sends 4096s); its buf_cnt is 0.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* a reading of every input, at most every acq_ms (the probe's task runs each millisecond) */
static bool ks_pres_adc_take(KSim *k, KsObj *o, int32_t v[4])
{
    int i;

    if (o->u.pres.adc_wait > 1) {
        o->u.pres.adc_wait--;
        return false;
    }
    o->u.pres.adc_wait = o->u.pres.adc_every > 0 ? o->u.pres.adc_every : 1;
    memset(v, 0, 4 * sizeof(v[0]));
    for (i = 0; i < o->u.pres.n; i++) {
        v[i] = k->hw.adc ? (int32_t)k->hw.adc(k->hw.opaque, o->u.pres.clk[i]) : 0;
    }
    return true;
}

/* how many inputs say "touched" (and which, in tri_chs) */
static int ks_pres_adc_touched(KsObj *o)
{
    double k1 = o->u.pres.lftr_k1 > 0 && o->u.pres.lftr_k1 <= 1000 ? o->u.pres.lftr_k1 / 1000.0 : 1;
    int ch, i, n = 0, hold = o->u.pres.min_hold < KS_PR_RING ? (int)o->u.pres.min_hold : KS_PR_RING;

    o->u.pres.tri_chs = 0;
    for (ch = 0; ch < o->u.pres.n; ch++) {
        double f[KS_PR_RING];
        int32_t x[KS_PR_RING];
        int above = 0;

        /* oldest first; before the record is full, what is not there yet counts as 0 */
        for (i = 0; i < KS_PR_RING; i++) {
            int at = o->u.pres.ring_n - KS_PR_RING + i;

            x[i] = at >= 0 ? o->u.pres.ring[at % KS_PR_RING][ch] : 0;
        }
        if (x[KS_PR_RING - 1] < x[0]) {
            for (i = 0; i < KS_PR_RING; i++) {
                x[i] = 4096 - x[i];
            }
        }
        for (i = 0; i < KS_PR_RING; i++) {
            f[i] = i ? k1 * x[i] + (1 - k1) * f[i - 1] : x[i];
        }
        for (i = KS_PR_RING - hold; i < KS_PR_RING; i++) {
            above += f[i] >= o->u.pres.max_hold;
        }
        if (above == hold) {
            o->u.pres.tri_chs |= 1 << ch;
            n++;
        }
    }
    return n;
}

/* after a touch: the record as it was tested - turned over where it fell (the firmware sends it so) */
static void ks_pres_adc_settle(KsObj *o)
{
    int ch, i, len = o->u.pres.ring_n < KS_PR_RING ? o->u.pres.ring_n : KS_PR_RING;
    int first = (o->u.pres.ring_n - len) % KS_PR_RING, last = (o->u.pres.ring_n - 1) % KS_PR_RING;

    for (ch = 0; ch < o->u.pres.n && len > 0; ch++) {
        if (o->u.pres.ring[last][ch] < (len == KS_PR_RING ? o->u.pres.ring[first][ch] : 0)) {
            for (i = 0; i < len; i++) {
                int32_t *v = &o->u.pres.ring[(o->u.pres.ring_n - len + i) % KS_PR_RING][ch];

                *v = 4096 - *v;
            }
        }
    }
    o->u.pres.buf_cnt = 0;
}
