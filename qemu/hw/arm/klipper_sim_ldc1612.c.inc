/*
 * I2C and the LDC1612 eddy-current sensor, as Klipper's (and Kalico's) firmware for the BTT
 * Eddy has them: the chip's I2C buses, a device on one by its address, and the LDC1612's own
 * commands - its readings streamed, and the chip watching them while Z homes on the coil.
 * Included by klipper_sim.c.inc; no QEMU in it.  The sensor itself (its registers, the coil
 * over the bed) is the board's (scribbler_ldc1612.h behind KsHw.i2c): what is modelled here is
 * what the firmware does with it, register reads and all, so the readings, their timing and
 * the trigger come out of the same sensor model as for the emulated chip.
 *
 * Written from the protocol: the dictionaries' command and response formats, what the host
 * (klippy/extras/bus.py, ldc1612.py, probe_eddy_current.py) sends and expects of them, and the
 * LDC1612's datasheet (SNOSCZ5) - nothing of the firmware's code is copied.
 *
 *   config_i2c oid                     a device on a bus
 *   i2c_set_bus oid i2c_bus rate address   which bus (the dictionary's i2c_bus enumeration; its
 *                                      pins are the config's BUS_PINS_<name>), the device's address
 *   i2c_set_sw_bus oid scl_pin sda_pin pulse_ticks address    (bit-banged: the pins themselves)
 *   i2c_write oid data                 bytes to the device; not acknowledged: "I2C START NACK"
 *   i2c_read oid reg read_len          the register's address written, then read_len bytes read:
 *                                      i2c_read_response oid response
 *   config_ldc1612 oid i2c_oid         (config_ldc1612_with_intb: the INTB line is not wired on the
 *                                      board's sensor - read as the sensor without it, by polling)
 *   query_ldc1612 oid rest_ticks       every rest_ticks a look: STATUS read (2 bytes at 0x18); if
 *                                      UNREADCONV0 (bit 3), DATA0_MSB and DATA0_LSB are read, a
 *                                      sample of 4 bytes (MSB first, as on the bus); 12 samples (48
 *                                      bytes - what fits in the firmware's 51) go out as one
 *                                      sensor_bulk_data; rest_ticks 0: stop
 *   query_status_ldc1612 oid           STATUS read: sensor_bulk_status oid clock (before the read)
 *                                      query_ticks (the read's time) next_sequence buffered (bytes
 *                                      held, plus 4 if a conversion is unread) possible_overflows
 *   ldc1612_setup_home oid clock threshold trsync_oid trigger_reason error_reason
 *                                      threshold 0: homing off.  Else from `clock` on, each sample:
 *                                      an error bit or over-range (above 0x0fffffff) -> the trsync
 *                                      triggered with error_reason; a reading above threshold (the
 *                                      coil nearer the bed) -> triggered with trigger_reason, the
 *                                      time of that look (after its reads) kept
 *   query_ldc1612_home_state oid       ldc1612_home_state oid homing trigger_clock
 * A look's reads take the bus's time (9 bit times a byte, at the bus's rate): the trigger's time
 * is when the last read is done, as on the chip.
 * Not modelled (the chip stops with an error naming the command): eddy-ng's *_ng commands.
 */

#define KS_LDC_STATUS       0x18
#define KS_LDC_UNREADCONV0  0x08
#define KS_LDC_SAMPLE       4
#define KS_LDC_BULK         48          /* whole samples that fit in the firmware's 51 bytes */

/* ---- the I2C buses ---- */

/* the dictionary's i2c_bus enumeration and the config's BUS_PINS_<name>, as ks_dict_leaf() meets them */
static void ks_i2c_leaf(KSim *k, int depth, char key[4][192], const char *text, bool is_string)
{
    const char *name;
    int i;

    if (depth == 3 && !strcmp(key[0], "enumerations") && !strcmp(key[1], "i2c_bus") && !is_string) {
        name = key[2];
    } else if (depth == 2 && !strcmp(key[0], "config") && !strncmp(key[1], "BUS_PINS_i2c", 12) && is_string) {
        name = key[1] + 9;
    } else {
        return;
    }
    for (i = 0; i < k->ni2c_bus && strcmp(k->i2c_bus[i].name, name); i++) {
    }
    if (i == k->ni2c_bus) {
        if (i == (int)(sizeof(k->i2c_bus) / sizeof(k->i2c_bus[0]))) {
            return;
        }
        memset(&k->i2c_bus[i], 0, sizeof(k->i2c_bus[i]));
        snprintf(k->i2c_bus[i].name, sizeof(k->i2c_bus[i].name), "%s", name);
        k->i2c_bus[i].value = -1;
        k->ni2c_bus++;
    }
    if (is_string) {
        snprintf(k->i2c_bus[i].pins, sizeof(k->i2c_bus[i].pins), "%s", text);
    } else {
        k->i2c_bus[i].value = atoi(text);
    }
}

static void ks_config_i2c(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_I2C);

    if (o) {
        o->u.i2c.sda = o->u.i2c.scl = -1;
        o->u.i2c.rate = 100000;
    }
}

static void ks_i2c_set_bus(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_I2C);
    int i;

    if (!o) {
        return;
    }
    for (i = 0; i < k->ni2c_bus; i++) {
        const char *p = k->i2c_bus[i].pins;
        size_t l = strcspn(p, ",");

        if (k->i2c_bus[i].value != a[1] || !p[l]) {
            continue;
        }
        o->u.i2c.sda = ks_pin_number(k, p, l);              /* "gpio20,gpio21": SDA, then SCL */
        o->u.i2c.scl = ks_pin_number(k, p + l + 1, strlen(p + l + 1));
    }
    if (o->u.i2c.sda < 0 || o->u.i2c.scl < 0) {
        ks_shutdown(k, "Unsupported i2c bus");
        return;
    }
    o->u.i2c.rate = a[2] > 0 ? a[2] : 100000;
    o->u.i2c.address = a[3];
}

static void ks_i2c_set_sw_bus(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_I2C);

    if (o) {
        o->u.i2c.scl = a[1];
        o->u.i2c.sda = a[2];
        o->u.i2c.rate = a[3] > 0 ? (uint32_t)(k->freq / (2.0 * a[3])) : 100000;
        o->u.i2c.address = a[4];
    }
}

/* a transfer: `out` written, then (inlen > 0) inlen bytes read; false (and the chip shut down) if not acknowledged */
static bool ks_i2c_do(KSim *k, KsObj *o, const uint8_t *out, int outlen, uint8_t *in, int inlen)
{
    if (!k->hw.i2c || o->u.i2c.sda < 0 || !k->hw.i2c(k->hw.opaque, o->u.i2c.sda, o->u.i2c.scl, o->u.i2c.address, out, outlen, in, inlen)) {
        ks_shutdown(k, "I2C START NACK");
        return false;
    }
    return true;
}

/* how long that transfer keeps the bus, in the chip's ticks: 9 bit times a byte, the address once a direction */
static uint64_t ks_i2c_ticks(KSim *k, KsObj *o, int outlen, int inlen)
{
    int bits = 9 * (1 + outlen) + (inlen ? 9 * (1 + inlen) : 0) + 2;

    return (uint64_t)(bits * k->freq / o->u.i2c.rate + 0.5);
}

static void ks_i2c_write(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_I2C);

    if (o) {
        ks_i2c_do(k, o, data, dlen, NULL, 0);
    }
}

static void ks_i2c_read(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_I2C);
    uint8_t in[KS_BLOCK_MAX];
    int n = a[2] > (int64_t)sizeof(in) - 8 ? (int)sizeof(in) - 8 : (int)a[2];

    if (o && ks_i2c_do(k, o, data, dlen, in, n)) {
        ks_send(k, KR_I2C_READ, (const int64_t[]){ o->oid, n }, in, n);
    }
}

/* ---- the LDC1612 ---- */

static KsObj *ks_ldc_bus(KSim *k, KsObj *o)
{
    int b = o->u.ldc.i2c;

    return b >= 0 && b < k->noid && k->oid[b] && k->oid[b]->kind == KO_I2C ? k->oid[b] : NULL;
}

/* a 16-bit register; *ticks += the bus's time */
static bool ks_ldc_reg(KSim *k, KsObj *o, uint8_t reg, uint8_t out[2], uint64_t *ticks)
{
    KsObj *bus = ks_ldc_bus(k, o);

    if (!bus || !ks_i2c_do(k, bus, &reg, 1, out, 2)) {
        return false;
    }
    *ticks += ks_i2c_ticks(k, bus, 1, 2);
    return true;
}

static void ks_ldc_send(KSim *k, KsObj *o)
{
    ks_send(k, KR_BULK_DATA, (const int64_t[]){ o->oid, o->u.ldc.sequence, o->u.ldc.count }, o->u.ldc.data, o->u.ldc.count);
    o->u.ldc.count = 0;
    o->u.ldc.sequence++;
}

static void ks_ldc_trigger(KSim *k, KsObj *o, int reason)
{
    int t = o->u.ldc.trsync;

    o->u.ldc.homing = 0;
    if (t >= 0 && t < k->noid && k->oid[t] && k->oid[t]->kind == KO_TRSYNC) {
        ks_trsync_trigger_now(k, k->oid[t], reason);
    }
}

/* a reading, at the end of the look that read it (now): whether it ends homing */
static void ks_ldc_home_check(KSim *k, KsObj *o, uint32_t value, uint64_t clock)
{
    if (!o->u.ldc.homing) {
        return;
    }
    if (value > 0x0fffffff) {
        ks_ldc_trigger(k, o, o->u.ldc.error_reason);       /* an error bit, or over range */
        return;
    }
    if (clock < o->u.ldc.home_clock) {
        return;                                             /* not yet: homing begins at its clock */
    }
    if (value > o->u.ldc.threshold) {
        o->u.ldc.trigger_clock = (uint32_t)clock;
        ks_ldc_trigger(k, o, o->u.ldc.reason);
    }
}

/* every rest_ticks: a look at the sensor */
static void ks_ldc_event(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;
    uint8_t st[2], *d;
    uint64_t ticks = 0;

    ks_timer_set(k, tm, tm->t + o->u.ldc.rest_ticks);
    if (!ks_ldc_reg(k, o, KS_LDC_STATUS, st, &ticks) || !(st[1] & KS_LDC_UNREADCONV0)) {
        return;
    }
    d = &o->u.ldc.data[o->u.ldc.count];
    if (!ks_ldc_reg(k, o, 0x00, d, &ticks) || !ks_ldc_reg(k, o, 0x01, d + 2, &ticks)) {
        return;
    }
    o->u.ldc.count += KS_LDC_SAMPLE;
    if (o->u.ldc.homing && !o->tm2.at) {
        /* the reading is looked at once its reads are done (a look whose reads outlast the next: that one is not) */
        o->u.ldc.read = (uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | d[2] << 8 | d[3];
        ks_timer_set(k, &o->tm2, k->now + ticks);
    }
    if (o->u.ldc.count + KS_LDC_SAMPLE > KS_LDC_BULK) {
        ks_ldc_send(k, o);
    }
}

static void ks_ldc_looked(KSim *k, KsTimer *tm)
{
    KsObj *o = tm->obj;

    ks_ldc_home_check(k, o, o->u.ldc.read, k->now);
}

static void ks_config_ldc1612(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj_new(k, a[0], KO_LDC);

    if (o) {
        o->tm.fn = ks_ldc_event;
        o->tm2.fn = ks_ldc_looked;
        o->u.ldc.i2c = a[1];
        o->u.ldc.trsync = -1;
    }
}

static void ks_query_ldc1612(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LDC);

    if (!o) {
        return;
    }
    ks_timer_del(k, &o->tm);
    if (!a[1]) {
        return;
    }
    o->u.ldc.rest_ticks = a[1];
    o->u.ldc.count = 0;
    o->u.ldc.sequence = 0;
    ks_timer_set(k, &o->tm, k->now + a[1]);
}

static void ks_query_status_ldc1612(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LDC);
    uint8_t st[2];
    uint64_t ticks = 0;

    if (o && ks_ldc_reg(k, o, KS_LDC_STATUS, st, &ticks)) {
        KS_SEND(k, KR_BULK_STATUS, o->oid, (uint32_t)k->now, (uint32_t)ticks, o->u.ldc.sequence,
                o->u.ldc.count + (st[1] & KS_LDC_UNREADCONV0 ? KS_LDC_SAMPLE : 0), 0);
    }
}

static void ks_ldc1612_setup_home(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LDC);

    if (!o) {
        return;
    }
    o->u.ldc.threshold = (uint32_t)a[2];
    if (!o->u.ldc.threshold) {
        o->u.ldc.trsync = -1;
        o->u.ldc.homing = 0;
        return;
    }
    o->u.ldc.home_clock = ks_clock64(k, (uint32_t)a[1]);
    o->u.ldc.trigger_clock = (uint32_t)a[1];
    o->u.ldc.trsync = a[3];
    o->u.ldc.reason = a[4];
    o->u.ldc.error_reason = a[5];
    o->u.ldc.homing = 1;
}

static void ks_query_ldc1612_home_state(KSim *k, const int64_t *a, const uint8_t *data, int dlen)
{
    KsObj *o = ks_obj(k, a[0], KO_LDC);

    if (o) {
        KS_SEND(k, KR_LDC_HOME_STATE, o->oid, o->u.ldc.homing, o->u.ldc.trigger_clock);
    }
}

#define KS_LDC1612_COMMANDS \
    { "config_i2c", "oid", ks_config_i2c }, \
    { "i2c_set_bus", "oid i2c_bus rate address", ks_i2c_set_bus }, \
    { "i2c_set_sw_bus", "oid scl_pin sda_pin pulse_ticks address", ks_i2c_set_sw_bus }, \
    { "i2c_write", "oid data*", ks_i2c_write }, \
    { "i2c_read", "oid reg* read_len", ks_i2c_read }, \
    { "config_ldc1612", "oid i2c_oid", ks_config_ldc1612 }, \
    { "config_ldc1612_with_intb", "oid i2c_oid intb_pin", ks_config_ldc1612 }, \
    { "query_ldc1612", "oid rest_ticks", ks_query_ldc1612 }, \
    { "query_status_ldc1612", "oid", ks_query_status_ldc1612 }, \
    { "ldc1612_setup_home", "oid clock threshold trsync_oid trigger_reason error_reason", ks_ldc1612_setup_home }, \
    { "query_ldc1612_home_state", "oid", ks_query_ldc1612_home_state },
