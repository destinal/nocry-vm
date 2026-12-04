/*
 * Klipper's newer commands, as Kalico's builds for the K1 family have them (SimpleAF's chips):
 * the load cell probe of the bed chip - four HX711s read together, their sum watched on the
 * chip while it homes, through an optional filter - and the newer form of a sensor's stream
 * ("sensor_bulk_data" / "sensor_bulk_status", which the ADXL345's stream uses there too).
 * Included by klipper_sim.c.inc; no QEMU in it.
 *
 * Written from the protocol: the dictionaries' command and response formats, and what the
 * host (Kalico's klippy/extras/hx711s.py, load_cell_probe.py) sends and expects of them -
 * nothing of the firmware's code is copied.
 *
 *   config_hx711s oid sensor_count gain_channel, add_hx711s oid index dout_pin sclk_pin
 *   query_hx711s oid rest_ticks    every rest_ticks the gauges are looked at; when all have a
 *                                  reading, one sample: each gauge's count, 4 bytes little-endian;
 *                                  as many whole samples as fit in 48 bytes go out as one
 *                                  sensor_bulk_data; rest_ticks 0: stop
 *   query_hx711s_status oid        sensor_bulk_status (clock, query_ticks, next_sequence,
 *                                  buffered bytes, possible_overflows)
 *   hx711s_attach_load_cell_probe  each sample's sum also goes to that probe
 *   config_load_cell_probe oid sos_filter_oid
 *   load_cell_probe_set_range      safety_counts_min/max, tare_counts, trigger_grams,
 *                                  grams_per_count (Q2: 29 fraction bits)
 *   load_cell_probe_home oid trsync_oid trigger_reason error_reason clock rest_ticks timeout:
 *                                  from `clock` on, each sample: outside the safety range ->
 *                                  the trsync is triggered with error_reason; the filtered force
 *                                  (count - tare) * grams_per_count at or beyond trigger_grams
 *                                  either way -> triggered with trigger_reason, the sample's clock
 *                                  kept.  A trigger_reason of 0 (the host's all-zero "clear")
 *                                  ends homing.
 *   load_cell_probe_query_state    load_cell_probe_state oid is_homing_trigger trigger_ticks
 *   config_sos_filter, sos_filter_set_section/_state/_active: a cascade of second-order
 *                                  sections, coefficients with coeff_int_bits integer bits and
 *                                  states in Q16 (done here in floating point)
 *   spi_set_sw_bus                 Kalico's name for spi_set_software_bus
 * Not modelled (clear error): the ADS1220 and the single HX71x (no K1 has them), spi_angle.
 */

#define KS_BULK_BYTES   48              /* a sensor_bulk_data's payload: whole samples, at most this */

/* the dictionary's form of a command lacks the argument the engine has at `place` (Kalico's query_adxl345 has no clock) */
static bool ks_cmd_lacks(KSim *k, const char *name, int place)
{
    int i, n;

    for (i = 0; i < KS_IDS; i++) {
        if (k->cmd[i].known && !strcmp(k->cmd[i].name, name)) {
            for (n = 0; n < k->cmd[i].nargs; n++) {
                if (k->cmd[i].to[n] == place) {
                    return false;
                }
            }
            return true;
        }
    }
    return false;
}

/* ---- the load cell probe ---- */

static double ks_sos_run(KsObj *f, double x)
{
    int i;

    if (!f) {
        return x;
    }
    for (i = 0; i < f->u.sos.n; i++) {
        double *c = f->u.sos.c[i], *s = f->u.sos.s[i];
        double y = c[0] * x + s[0];

        s[0] = c[1] * x - c[3] * y + s[1];
        s[1] = c[2] * x - c[4] * y;
        x = y;
    }
    return x;
}

static void ks_lcp_trigger(KSim *k, KsObj *o, int reason)
{
    KsObj *ts = o->u.lcp.trsync >= 0 && o->u.lcp.trsync < k->noid ? k->oid[o->u.lcp.trsync] : NULL;

    o->u.lcp.homing = false;
    if (ts && ts->kind == KO_TRSYNC) {
        ks_trsync_trigger_now(k, ts, reason);
    }
}

/* a sample of the gauges' sum, taken at the chip's clock now */
static void ks_lcp_sample(KSim *k, KsObj *o, int64_t counts)
{
    KsObj *f = o->u.lcp.sos >= 0 && o->u.lcp.sos < k->noid && k->oid[o->u.lcp.sos] && k->oid[o->u.lcp.sos]->kind == KO_SOS ? k->oid[o->u.lcp.sos] : NULL;
    double force;

    force = ks_sos_run(f, (double)(counts - o->u.lcp.tare)) * o->u.lcp.grams_per_count / (double)(1u << 29);
    if (!o->u.lcp.homing || k->now < o->u.lcp.home_clock) {
        return;
    }
    if (counts < o->u.lcp.safety_min || counts > o->u.lcp.safety_max) {
        ks_lcp_trigger(k, o, o->u.lcp.error_reason);
        return;
    }
    if (fabs(force) >= o->u.lcp.trigger_grams) {
        o->u.lcp.trigger_ticks = (uint32_t)k->now;
        o->u.lcp.is_homing_trigger = true;
        ks_lcp_trigger(k, o, o->u.lcp.reason);
    }
}

static void ks_config_load_cell_probe(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_LCP);

    if (o) {
        o->u.lcp.sos = a[1];
        o->u.lcp.trsync = -1;
        o->u.lcp.safety_min = INT32_MIN;
        o->u.lcp.safety_max = INT32_MAX;
    }
}

static void ks_lcp_set_range(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LCP);

    if (o) {
        o->u.lcp.safety_min = (int32_t)a[1];
        o->u.lcp.safety_max = (int32_t)a[2];
        o->u.lcp.tare = (int32_t)a[3];
        o->u.lcp.trigger_grams = (uint32_t)a[4];
        o->u.lcp.grams_per_count = (int32_t)a[5];
    }
}

static void ks_lcp_home(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LCP);

    if (!o) {
        return;
    }
    if (!a[2]) {
        o->u.lcp.homing = false;            /* the host's "clear" after it has asked what happened */
        return;
    }
    o->u.lcp.trsync = a[1];
    o->u.lcp.reason = a[2];
    o->u.lcp.error_reason = a[3];
    o->u.lcp.home_clock = ks_clock64(k, a[4]);
    o->u.lcp.is_homing_trigger = false;
    o->u.lcp.trigger_ticks = 0;
    o->u.lcp.homing = true;
}

static void ks_lcp_query_state(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LCP);

    if (o) {
        KS_SEND(k, KR_LCP_STATE, o->oid, o->u.lcp.is_homing_trigger, o->u.lcp.trigger_ticks);
    }
}

static void ks_config_sos_filter(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_SOS);

    if (o) {
        o->u.sos.max = a[1] < 4 ? a[1] : 4;
        o->u.sos.int_bits = 2;
    }
}

static void ks_sos_set_section(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_SOS);
    int i;

    if (!o || a[1] < 0 || a[1] >= o->u.sos.max) {
        return;
    }
    for (i = 0; i < 5; i++) {
        o->u.sos.raw[a[1]][i] = (int32_t)a[2 + i];
    }
}

static void ks_sos_set_state(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_SOS);

    if (o && a[1] >= 0 && a[1] < o->u.sos.max) {
        o->u.sos.s[a[1]][0] = (int32_t)a[2] / (double)(1u << 15);
        o->u.sos.s[a[1]][1] = (int32_t)a[3] / (double)(1u << 15);
    }
}

static void ks_sos_set_active(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_SOS);
    int i, j;

    if (!o) {
        return;
    }
    o->u.sos.n = a[1] < o->u.sos.max ? a[1] : o->u.sos.max;
    o->u.sos.int_bits = a[2];
    for (i = 0; i < o->u.sos.n; i++) {
        for (j = 0; j < 5; j++) {
            o->u.sos.c[i][j] = o->u.sos.raw[i][j] / ldexp(1.0, 31 - o->u.sos.int_bits);
        }
    }
}

/* ---- four HX711s read together ---- */

static void ks_hx_send(KSim *k, KsObj *o)
{
    ks_send(k, KR_BULK_DATA, (const int64_t[]){ o->oid, o->u.hx.sequence, o->u.hx.data_count }, o->u.hx.data, o->u.hx.data_count);
    o->u.hx.data_count = 0;
    o->u.hx.sequence++;
}

static void ks_hx_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    int32_t v[4] = { 0 };
    int64_t sum = 0;
    int i;

    ks_timer_set(k, tm, tm->t + o->u.hx.rest_ticks);
    if (!k->hw.gauge || !o->u.hx.n) {
        return;
    }
    for (i = 0; i < o->u.hx.n; i++) {
        if (!k->hw.gauge(k->hw.opaque, o->u.hx.sclk[i], o->u.hx.dout[i], NULL)) {
            return;                     /* all are read together, when the last is ready */
        }
    }
    for (i = 0; i < o->u.hx.n; i++) {
        k->hw.gauge(k->hw.opaque, o->u.hx.sclk[i], o->u.hx.dout[i], &v[i]);
        sum += v[i];
        o->u.hx.data[o->u.hx.data_count++] = v[i];
        o->u.hx.data[o->u.hx.data_count++] = v[i] >> 8;
        o->u.hx.data[o->u.hx.data_count++] = v[i] >> 16;
        o->u.hx.data[o->u.hx.data_count++] = v[i] >> 24;
    }
    if (o->u.hx.data_count + 4 * o->u.hx.n > KS_BULK_BYTES) {
        ks_hx_send(k, o);
    }
    if (o->u.hx.lcp >= 0 && o->u.hx.lcp < k->noid && k->oid[o->u.hx.lcp] && k->oid[o->u.hx.lcp]->kind == KO_LCP) {
        ks_lcp_sample(k, k->oid[o->u.hx.lcp], sum);
    }
}

static void ks_config_hx711s(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_HX711S);

    if (o) {
        o->tm.fn = ks_hx_event;
        o->u.hx.n = a[1] > 0 && a[1] <= 4 ? a[1] : 0;
        o->u.hx.lcp = -1;
    }
}

static void ks_add_hx711s(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_HX711S);

    if (!o || a[1] < 0 || a[1] >= o->u.hx.n) {
        return;
    }
    o->u.hx.dout[a[1]] = a[2];
    o->u.hx.sclk[a[1]] = a[3];
    k->hw.pin_input(k->hw.opaque, a[2], 0);
    ks_pin_out(k, a[3], 0);
}

static void ks_query_hx711s(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_HX711S);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    o->u.hx.rest_ticks = a[1];
    o->u.hx.data_count = 0;
    o->u.hx.sequence = 0;
    if (a[1]) {
        ks_timer_set(k, &o->tm, k->now + a[1]);
    }
}

static void ks_query_hx711s_status(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_HX711S);

    if (o) {
        KS_SEND(k, KR_BULK_STATUS, o->oid, (uint32_t)k->now, (uint32_t)ks_us(k, 20), o->u.hx.sequence, o->u.hx.data_count, 0);
    }
}

static void ks_hx711s_attach(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_HX711S);

    if (o && ks_obj(k, a[1], KO_LCP)) {
        o->u.hx.lcp = a[1];
    }
}

#define KS_KALICO_COMMANDS \
    { "spi_set_sw_bus", "oid miso_pin mosi_pin sclk_pin mode rate", ks_spi_set_bus }, \
    { "config_hx711s", "oid sensor_count gain_channel", ks_config_hx711s }, \
    { "add_hx711s", "oid index dout_pin sclk_pin", ks_add_hx711s }, \
    { "query_hx711s", "oid rest_ticks", ks_query_hx711s }, \
    { "query_hx711s_status", "oid", ks_query_hx711s_status }, \
    { "hx711s_attach_load_cell_probe", "oid load_cell_probe_oid", ks_hx711s_attach }, \
    { "config_load_cell_probe", "oid sos_filter_oid", ks_config_load_cell_probe }, \
    { "load_cell_probe_set_range", "oid safety_counts_min safety_counts_max tare_counts trigger_grams grams_per_count", ks_lcp_set_range }, \
    { "load_cell_probe_home", "oid trsync_oid trigger_reason error_reason clock rest_ticks timeout", ks_lcp_home }, \
    { "load_cell_probe_query_state", "oid", ks_lcp_query_state }, \
    { "config_sos_filter", "oid max_sections", ks_config_sos_filter }, \
    { "sos_filter_set_section", "oid section_idx sos0 sos1 sos2 sos3 sos4", ks_sos_set_section }, \
    { "sos_filter_set_state", "oid section_idx state0 state1", ks_sos_set_state }, \
    { "sos_filter_set_active", "oid n_sections coeff_int_bits", ks_sos_set_active },
