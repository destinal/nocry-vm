/*
 * Creality's pressure probe of the K1 family's CFS-C line ("prtouch_v3"), its firmware side, for
 * a simulated chip (klipper_sim_prtouch.c.inc includes this).
 *
 * Unlike prtouch_v2 the chips do not step Z themselves: Klipper homes Z with an ordinary end
 * switch on the mainboard's "swap" pin, and the two halves only decide and record:
 *   - the gauges' half (the bed chip): up to four strain gauges' converters (HX711s on this line),
 *     each read as its conversion is ready while a probing runs; every reading goes through the
 *     firmware's filters, and when one gauge's filtered readings rise as the rule below wants,
 *     sampling stops and the swap pin is pulled low.  The last 64 readings of each gauge, raw
 *     and filtered, with their clocks, are kept for Klipper to read afterwards;
 *   - the motor's half (the mainboard chip): every aqc_tick clocks the Z stepper's position and
 *     the clock are kept, the last 64; when the swap pin reads low one more is kept and it stops.
 * Klipper's side (Creality's prtouch_v3_wrapper) finds the touch in the gauges' record and the Z
 * position at that moment in the motor's.
 *
 * Learnt from the CFS-C line's chip files (bed0_110_G21, mcu0_120_G32: the command handlers and
 * the main loop's probe task) and from the Hi's notes (hi-prtouch-v3.md: the same code), nothing
 * copied.  Per reading of a gauge (64-long records, newest last):
 *   high pass (ned_hftr): a line of 21 is fed from the raw reading 43 back; its 16 oldest are
 *     summed, its newest five are trimmed to the one nearest the 16th; filtered = reading -
 *     sum / 16;
 *   trim (ned_tftr): filtered[59] := whichever of filtered[59..63] is nearest filtered[58];
 *   low pass (|k| > 0.001, from the 6th reading): filtered[59] = k f[59] + (1 - k) f[58];
 *   touched (from the lmt_dead-th reading, at least 64): a = filtered[59..63], a[1] and a[2] each
 *     the nearest of the three after it; all negated if filtered[0] > filtered[63]; a[4] >= a[3]
 *     >= a[2], a[2] >= min_hold, a[3] >= min_hold + add_hold, a[4] >= min_hold + 2 add_hold, and
 *     no filtered[0..60] above a[2].
 * The records go out packed (pr3_pack: a count, two bits of length per value, then each value's
 * difference from the one before in 1 to 4 bytes), as many as fit in about 41 bytes a message.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define KS_PR3_LEN      64
#define KS_PR3_VERSION  0x54            /* what this firmware's probe code says of itself (stop's expar1) */

struct KsPr3 {
    /* the gauges' half */
    int nch, swap_pin;
    struct {
        int clk, sdo;
        uint32_t tick[KS_PR3_LEN];
        int32_t src[KS_PR3_LEN], ftr[KS_PR3_LEN];
        int32_t line[21];               /* the high pass's line */
        int32_t sum;
        uint32_t count;
        uint64_t last_read, not_before;
    } ch[4];
    bool run;
    uint8_t cfg_regs, tftr, tri_chxs;
    uint32_t acq, hftr, dead;
    float k;
    int32_t min_hold, max_hold, add_hold;
    /* the motor's half */
    int stepper[3], step_swap;
    bool srun;
    uint32_t aqc;
    uint64_t last;
    uint32_t stick[KS_PR3_LEN];
    int32_t sdata[KS_PR3_LEN];
};

static KsObj *ks_pr3_obj(KSim *k, int64_t oid, int kind, bool make)
{
    KsObj *o;

    /* config_prtouch_pres comes once a gauge, on the same oid */
    if (make && !(oid >= 0 && oid < k->noid && k->oid[oid] && k->oid[oid]->kind == kind)) {
        o = ks_obj_new(k, oid, kind);
        if (o) {
            o->u.pr3 = calloc(1, sizeof(*o->u.pr3));
        }
        return o;
    }
    return ks_obj(k, oid, kind);
}

static void ks_pr3_ack(KSim *k, int oid, int64_t expar0, int64_t expar1)
{
    KS_SEND(k, KR_ACK_PRTOUCH, oid, 0, expar0, expar1);
}

/* ---- packing ---- */

typedef struct KsPack {
    int32_t last;
    int n, used, size;                  /* values; bytes of differences; what it comes to (the message's length) */
    uint8_t lens[KS_PR3_LEN / 4 + 1];
    uint8_t data[KS_PR3_LEN * 4];
} KsPack;

static void ks_pack_add(KsPack *p, int32_t v)
{
    int32_t d = (int32_t)((uint32_t)v - (uint32_t)p->last);
    int bytes = d >= -128 && d <= 127 ? 1 : d >= -32768 && d <= 32767 ? 2 : d >= -8388608 && d <= 8388607 ? 3 : 4, i;

    if ((uint32_t)v == 0x80000000u || p->n >= KS_PR3_LEN) {
        return;                         /* (the firmware's "no reading") */
    }
    for (i = 0; i < bytes; i++) {
        p->data[p->used + i] = (uint32_t)d >> (8 * i);
    }
    p->lens[p->n >> 2] |= (bytes - 1) << ((p->n & 3) * 2);
    p->used += bytes;
    p->size = p->used + 2 + (p->n >> 2);
    p->last = v;
    p->n++;
}

/* the count, the length bytes (the first four values' last), the differences */
static int ks_pack_out(const KsPack *p, uint8_t *out)
{
    int h = (p->n + 3) / 4, i, n = 0;

    if (!p->n) {
        return 0;
    }
    out[n++] = p->n;
    for (i = h - 1; i >= 0; i--) {
        out[n++] = p->lens[i];
    }
    memcpy(out + n, p->data, p->used);
    return n + p->used;
}

/* a response with two strings of bytes (ticks, datas): v[] in ks_rsps' order, the strings' places holding 0 and 1 */
static void ks_pr3_send(KSim *k, int which, const int64_t *v, const uint8_t *s0, int l0, const uint8_t *s1, int l1)
{
    const KsRspSlot *r = &k->rsp[which];
    uint8_t m[KS_BLOCK_MAX + 16];
    int n, i;

    if (!r->have) {
        ks_send(k, which, v, NULL, 0);  /* (says so and stops) */
        return;
    }
    n = ks_put_vlq(m, r->id);
    for (i = 0; i < r->nargs; i++) {
        if (r->type[i] == 's') {
            bool first = r->from[i] >= 0 && v[r->from[i]] == 0;
            const uint8_t *s = first ? s0 : s1;
            int len = first ? l0 : l1;

            if (n + 1 + len > KS_BLOCK_MAX - 5) {
                len = KS_BLOCK_MAX - 5 - n - 1;
            }
            m[n++] = len;
            memcpy(m + n, s, len);
            n += len;
        } else {
            n += ks_put_vlq(m + n, r->from[i] >= 0 ? v[r->from[i]] : 0);
        }
    }
    ks_send_block(k, m, n);
}

/* entries idx.. of a record into one message: as many as come to more than 41 bytes, that one included */
static int ks_pr3_pack(const uint32_t *ticks, const int32_t *vals, int idx, int end, uint8_t *t_out, int *t_len, uint8_t *d_out, int *d_len)
{
    KsPack t = { 0 }, d = { 0 };
    int i = idx;

    for (; i < end; i++) {
        ks_pack_add(&t, ticks[i]);
        ks_pack_add(&d, vals[i]);
        if (t.size + d.size > 41) {
            break;
        }
    }
    ks_pack_out(&t, t_out);
    ks_pack_out(&d, d_out);
    *t_len = t.size;
    *d_len = d.size;
    return i - idx + 1;
}

/* ---- the gauges' half ---- */

static void ks_pr3_swap(KSim *k, KsObj *o, int level)
{
    k->hw.pin_out(k->hw.opaque, o->u.pr3->swap_pin, level);
}

static int32_t ks_pr3_nearest(const int32_t *v, int n, int32_t to)
{
    int32_t best = v[0];
    uint32_t bd = UINT32_MAX;
    int i;

    for (i = 0; i < n; i++) {
        int64_t d = (int64_t)v[i] - to;
        uint32_t ad = d < 0 ? -d : d;

        if (ad < bd) {
            bd = ad;
            best = v[i];
        }
    }
    return best;
}

/* one reading of gauge c: filtered, kept, tested; true: it says "touched" */
static bool ks_pr3_reading(KSim *k, struct KsPr3 *p, int c, int32_t v)
{
    __typeof__(p->ch[0]) *g = &p->ch[c];
    int32_t a[5];
    int i;

    memmove(g->tick, g->tick + 1, (KS_PR3_LEN - 1) * sizeof(g->tick[0]));
    memmove(g->src, g->src + 1, (KS_PR3_LEN - 1) * sizeof(g->src[0]));
    memmove(g->ftr, g->ftr + 1, (KS_PR3_LEN - 1) * sizeof(g->ftr[0]));
    g->tick[63] = (uint32_t)k->now;
    g->src[63] = g->ftr[63] = v;
    g->count++;
    if (p->hftr) {
        int32_t old = g->line[0];

        memmove(g->line, g->line + 1, 20 * sizeof(g->line[0]));
        g->line[20] = g->src[20];
        g->sum = g->sum - old + g->line[15];
        g->line[16] = ks_pr3_nearest(g->line + 16, 5, g->line[15]);
        g->ftr[63] -= g->sum / 16;
    }
    if (p->tftr) {
        g->ftr[59] = ks_pr3_nearest(g->ftr + 59, 5, g->ftr[58]);
    }
    if ((p->k > 0.001f || p->k < -0.001f) && g->count > 5) {
        g->ftr[59] = (int32_t)((float)g->ftr[58] * (1.0f - p->k) + (float)g->ftr[59] * p->k);
    }
    if (g->count < p->dead || p->min_hold == p->max_hold) {
        return false;
    }
    memcpy(a, g->ftr + 59, sizeof(a));
    for (i = 0; i < 2; i++) {
        a[i + 1] = ks_pr3_nearest(a + i + 1, 3, a[i]);
    }
    if (g->ftr[0] > g->ftr[63]) {
        for (i = 0; i < 5; i++) {
            a[i] = -a[i];
        }
    }
    if (!(a[4] >= a[3] && a[3] >= a[2] && a[4] >= p->min_hold + 2 * p->add_hold && a[3] >= p->min_hold + p->add_hold && a[2] >= p->min_hold)) {
        return false;
    }
    for (i = 0; i <= 60; i++) {
        if (g->ftr[i] > a[2]) {
            return false;
        }
    }
    return true;
}

/* every millisecond while a probing runs: the gauges whose conversion is ready are read */
static void ks_pr3_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    struct KsPr3 *p = o->u.pr3;
    uint8_t hit = 0;
    int c;

    if (!p->run) {
        return;
    }
    ks_timer_set(k, tm, tm->t + ks_us(k, 1000));
    for (c = 0; c < p->nch && k->hw.gauge; c++) {
        int32_t v;

        /* (no gauge read sooner than 6 ms after its last) */
        if (k->now - p->ch[c].last_read < ks_us(k, 6000) || k->now < p->ch[c].not_before ||
            !k->hw.gauge(k->hw.opaque, p->ch[c].clk, p->ch[c].sdo, NULL)) {
            continue;
        }
        k->hw.gauge(k->hw.opaque, p->ch[c].clk, p->ch[c].sdo, &v);
        p->ch[c].last_read = k->now;
        p->tri_chxs = 0;
        if (ks_pr3_reading(k, p, c, v)) {
            p->tri_chxs = 1 << c;
            hit |= 1 << c;
        }
    }
    if (hit) {
        p->run = false;
        ks_pr3_swap(k, o, 0);
    }
}

static void ks_config_prtouch_pres(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_PRES3, true);
    struct KsPr3 *p;

    if (!o) {
        return;
    }
    p = o->u.pr3;
    if (a[1] < 0 || a[1] > 3) {
        ks_shutdown(k, "Max of 4 sensors");
        return;
    }
    o->tm.fn = ks_pr3_event;
    p->ch[a[1]].clk = a[3];
    p->ch[a[1]].sdo = a[4];
    if (a[1] + 1 > p->nch) {
        p->nch = a[1] + 1;
    }
    p->swap_pin = a[2];
    ks_pr3_swap(k, o, 1);
    k->hw.pin_out(k->hw.opaque, a[3], 0);
    k->hw.pin_input(k->hw.opaque, a[4], 1);
    ks_pr3_ack(k, o->oid, 0, 0);
}

static void ks_start_prtouch_pres(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_PRES3, false);
    struct KsPr3 *p;
    int c;

    if (!o) {
        return;
    }
    p = o->u.pr3;
    p->cfg_regs = a[1];
    p->acq = a[2];
    p->tftr = a[3];
    p->hftr = a[4];
    p->k = (float)a[5] / 1000.0f;
    p->min_hold = a[6];
    p->max_hold = a[7];
    p->add_hold = a[8];
    p->dead = a[9] < KS_PR3_LEN ? KS_PR3_LEN : a[9];
    p->tri_chxs = 0;
    for (c = 0; c < 4; c++) {
        int clk = p->ch[c].clk, sdo = p->ch[c].sdo;

        memset(&p->ch[c], 0, sizeof(p->ch[c]));
        p->ch[c].clk = clk;
        p->ch[c].sdo = sdo;
        p->ch[c].last_read = k->now;
        /*
         * The gauges' converters run each on its own clock, so their readings come at their own
         * moments, and the firmware reads each as it is ready: rarely two in one pass of its main
         * loop.  That matters - every reading clears the "which gauge touched" that Klipper asks
         * for afterwards, so a touch by one gauge read in the same pass as another's reading that
         * does not touch is lost (the probe is then thrown out and repeated).  The simulated
         * converters keep the same rate and all four are ready at a probing's start: their first
         * readings (6 ms after the start, as the firmware's) are taken a quarter of a conversion
         * (80 a second) apart, and so are the rest.
         */
        p->ch[c].not_before = k->now + ks_us(k, 6000 + 3125.0 * c);
    }
    p->run = p->acq != 0;
    ks_pr3_swap(k, o, 1);
    if (p->run) {
        ks_timer_set(k, &o->tm, k->now + ks_us(k, 1000));
    }
    ks_pr3_ack(k, o->oid, KS_PR3_LEN, 0);
}

static void ks_stop_prtouch_pres(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_PRES3, false);

    if (!o) {
        return;
    }
    o->u.pr3->run = false;
    ks_timer_del(k, &o->tm);
    ks_pr3_ack(k, o->oid, 0, KS_PR3_VERSION);
    ks_pr3_swap(k, o, !!a[1]);
}

static void ks_read_prtouch_pres(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_PRES3, false);
    struct KsPr3 *p;
    uint8_t t[KS_PR3_LEN * 5 + 20], d[KS_PR3_LEN * 5 + 20];
    int tl = 0, dl = 0, len = 1, ch = a[2] & 3, idx = a[3], end = a[3] + a[4];

    if (!o) {
        return;
    }
    p = o->u.pr3;
    if (a[1] > 1) {
        /* only whether it triggered, and which gauge */
        ks_pr3_send(k, KR_PR3_PRES, (const int64_t[]){ o->oid, p->tri_chxs, KS_PR3_LEN, 0, 0, 0, 0, 1 }, NULL, 0, NULL, 0);
        return;
    }
    if (end > KS_PR3_LEN) {
        end = KS_PR3_LEN;
    }
    if (idx < end) {
        len = ks_pr3_pack(p->ch[ch].tick, a[1] ? p->ch[ch].src : p->ch[ch].ftr, idx, end, t, &tl, d, &dl);
    }
    ks_pr3_send(k, KR_PR3_PRES, (const int64_t[]){ o->oid, p->tri_chxs, KS_PR3_LEN, a[2], idx, len, 0, 1 }, t, tl, d, dl);
}

/* ---- the motor's half ---- */

static int32_t ks_pr3_zpos(KSim *k, struct KsPr3 *p)
{
    int z = p->stepper[2];

    return z >= 0 && z < k->noid && k->oid[z] && k->oid[z]->kind == KO_STEPPER ? (int32_t)k->oid[z]->u.st.pos : 0;
}

static void ks_pr3_note(KSim *k, struct KsPr3 *p)
{
    memmove(p->stick, p->stick + 1, (KS_PR3_LEN - 1) * sizeof(p->stick[0]));
    memmove(p->sdata, p->sdata + 1, (KS_PR3_LEN - 1) * sizeof(p->sdata[0]));
    p->stick[63] = (uint32_t)k->now;
    p->sdata[63] = ks_pr3_zpos(k, p);
}

/* the main loop's look at the swap pin (every 50 us here) and the record every aqc_tick */
static void ks_pr3_step_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    struct KsPr3 *p = o->u.pr3;
    bool low;

    if (!p->srun) {
        return;
    }
    low = !k->hw.pin_in(k->hw.opaque, p->step_swap);
    if (k->now - p->last >= p->aqc) {
        p->last = k->now;
        ks_pr3_note(k, p);
    } else if (low) {
        ks_pr3_note(k, p);
    }
    if (low) {
        p->srun = false;
        return;
    }
    ks_timer_set(k, tm, tm->t + ks_us(k, 50));
}

static void ks_config_prtouch_step(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_STEP3, true);
    struct KsPr3 *p;

    if (!o) {
        return;
    }
    p = o->u.pr3;
    o->tm.fn = ks_pr3_step_event;
    p->stepper[0] = a[1];
    p->stepper[1] = a[2];
    p->stepper[2] = a[3];
    p->step_swap = a[4];
    k->hw.pin_input(k->hw.opaque, a[4], 1);
    ks_pr3_ack(k, o->oid, 0, 0);
}

static void ks_start_prtouch_step(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_STEP3, false);
    struct KsPr3 *p;

    if (!o) {
        return;
    }
    p = o->u.pr3;
    p->aqc = a[1];
    memset(p->stick, 0, sizeof(p->stick));
    memset(p->sdata, 0, sizeof(p->sdata));
    p->last = k->now;
    p->srun = p->aqc != 0;
    if (p->srun) {
        ks_timer_set(k, &o->tm, k->now + ks_us(k, 50));
    }
    ks_pr3_ack(k, o->oid, 0, 0);
}

static void ks_stop_prtouch_step(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_STEP3, false);

    if (!o) {
        return;
    }
    o->u.pr3->srun = false;
    ks_timer_del(k, &o->tm);
    ks_pr3_ack(k, o->oid, !!k->hw.pin_in(k->hw.opaque, o->u.pr3->step_swap), KS_PR3_VERSION);
}

static void ks_read_prtouch_step(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_STEP3, false);
    uint8_t t[KS_PR3_LEN * 5 + 20], d[KS_PR3_LEN * 5 + 20];
    int tl = 0, dl = 0, len = 1, idx = a[1], end = a[1] + a[2];

    if (!o) {
        return;
    }
    if (end > KS_PR3_LEN) {
        end = KS_PR3_LEN;
    }
    if (idx < end) {
        len = ks_pr3_pack(o->u.pr3->stick, o->u.pr3->sdata, idx, end, t, &tl, d, &dl);
    }
    ks_pr3_send(k, KR_PR3_STEP, (const int64_t[]){ o->oid, KS_PR3_LEN, idx, len, 0, 1 }, t, tl, d, dl);
}

static void ks_cont_prtouch_step(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_pr3_obj(k, a[0], KO_STEP3, false);
    int64_t cnt[3] = { 0, 0, 0 };
    int i;

    if (!o) {
        return;
    }
    for (i = 0; i < 3; i++) {
        int s = o->u.pr3->stepper[i];

        if (s >= 0 && s < k->noid && k->oid[s] && k->oid[s]->kind == KO_STEPPER) {
            cnt[i] = (int32_t)k->oid[s]->u.st.pos;
        }
    }
    KS_SEND(k, KR_PR3_STEP_CNT, o->oid, cnt[0], cnt[1], cnt[2]);
}

/* ---- the tunes on the motors ([motor_music]: the chip steps the motors of an axis itself, at a pitch) ---- */

#define KS_PR3_DEBUG_VERSION 71         /* what these handlers' debug lines say of themselves */

static void ks_set_step_pin_num(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    /* how many motors each axis has: kept by the firmware for the tunes */
}

static void ks_add_step_motor(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (k->rsp[KR_DEBUG_PRTOUCH].have) {
        KS_SEND(k, KR_DEBUG_PRTOUCH, a[0], KS_PR3_DEBUG_VERSION, a[0], a[1], a[2], a[3], a[4], a[5]);
    }
}

/* a tone: step_cnt steps step_us apart (in tenths of a microsecond, as it looks), the direction
 * turned every dir_swit steps - the motors hum and stay where they are.  Not played here: the
 * simulated motors make no sound, and the axis does not move. */
static void ks_control_step_freq(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    if (k->rsp[KR_DEBUG_PRTOUCH].have) {
        KS_SEND(k, KR_DEBUG_PRTOUCH, a[0], KS_PR3_DEBUG_VERSION, a[0], a[1], a[2], a[3], a[4], a[5]);
    }
}

/* the chip's clock ticks in time_us microseconds; the answer is a message of the command's own form */
static void ks_get_time_us(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    uint8_t m[16];
    int id, n;

    for (id = 0; id < KS_IDS; id++) {
        if (k->cmd[id].known && !strcmp(k->cmd[id].name, "get_time_us")) {
            break;
        }
    }
    if (id == KS_IDS) {
        return;
    }
    n = ks_put_vlq(m, id - KS_IDS / 2);         /* (the slots are KS_ID(id)) */
    n += ks_put_vlq(m + n, a[0]);
    n += ks_put_vlq(m + n, (uint32_t)((double)a[1] * k->freq / 1e6));
    ks_send_block(k, m, n);
}

#define KS_PRTOUCH3_COMMANDS \
    { "set_step_pin_num", "x y z", ks_set_step_pin_num }, \
    { "add_step_motor", "index dir_pin step_pin dir_invert step_invert axis_index", ks_add_step_motor }, \
    { "control_step_freq", "oid dir step_cnt step_us dir_swit axis", ks_control_step_freq }, \
    { "get_time_us", "oid time_us", ks_get_time_us }, \
    { "config_prtouch_pres", "oid idx swp_pin clk_pin sdo_pin", ks_config_prtouch_pres }, \
    { "start_prtouch_pres", "oid cfg_regs acq_tick ned_tftr ned_hftr ned_lftr min_hold max_hold add_hold lmt_dead", ks_start_prtouch_pres }, \
    { "stop_prtouch_pres", "oid sta_swap", ks_stop_prtouch_pres }, \
    { "read_prtouch_pres", "oid is_src ch idx len", ks_read_prtouch_pres }, \
    { "config_prtouch_step", "oid oid_xstp oid_ystp oid_zstp swp_pin", ks_config_prtouch_step }, \
    { "start_prtouch_step", "oid aqc_tick", ks_start_prtouch_step }, \
    { "stop_prtouch_step", "oid", ks_stop_prtouch_step }, \
    { "read_prtouch_step", "oid idx len", ks_read_prtouch_step }, \
    { "cont_prtouch_step", "oid", ks_cont_prtouch_step },
