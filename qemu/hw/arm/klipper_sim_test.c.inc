/*
 * The simulated chip's protocol engine tried without an emulator and without any firmware:
 * a dictionary made up from the engine's own tables, a made-up board.
 *     cc -DKLIPPER_SIM_TEST -x c -o t klipper_sim.c.inc -lm && ./t
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define T_FREQ      1000000.0           /* a chip of 1 MHz: a tick is a microsecond */

typedef struct TMsg {
    int which;                          /* KR_..., or -1: a line the firmware prints; -2: an empty block */
    int64_t v[KS_ARGS];
    uint8_t data[64];
    int dlen;
} TMsg;

static struct {
    KSim *k;
    uint64_t wake;
    int pin[256], input[256];           /* what the chip drives (-1: nothing yet); what the board puts on inputs */
    int edges[256];
    uint64_t last_edge[256];
    unsigned adc;
    TMsg msg[4096];
    int nmsg;
    bool restart;
    int32_t gauge[4];
    int gauge_reads;
    int seq;
    char said[512];
    int output_id;
    uint8_t leds[64];
    int nleds;
} T;

static int t_failed, t_checks;

#define CHECK(cond) do { \
    t_checks++; \
    if (!(cond)) { \
        t_failed++; \
        printf("FAILED %s:%d: %s\n", __func__, __LINE__, #cond); \
    } \
} while (0)

static void t_send(void *o, const uint8_t *b, int len)
{
    int i = 2, n;
    int64_t id;

    if (T.nmsg >= 4096) {
        return;
    }
    if (len == 5) {
        T.msg[T.nmsg++].which = -2;
        return;
    }
    while (i < len - 3) {
        TMsg *m = &T.msg[T.nmsg];
        int w;

        memset(m, 0, sizeof(*m));
        ks_get_vlq(b, len - 3, &i, &id);
        m->which = -1;
        for (w = 0; w < KR_N; w++) {
            if (T.k->rsp[w].have && T.k->rsp[w].id == id) {
                m->which = w;
            }
        }
        if (m->which < 0) {
            T.nmsg++;
            return;
        }
        for (n = 0; n < T.k->rsp[m->which].nargs; n++) {
            int at = T.k->rsp[m->which].from[n];

            if (T.k->rsp[m->which].type[n] == 's') {
                m->dlen = b[i];
                memcpy(m->data, b + i + 1, m->dlen);
                i += 1 + m->dlen;
                m->v[at] = m->dlen;
            } else {
                ks_get_vlq(b, len - 3, &i, &m->v[at]);
            }
        }
        T.nmsg++;
    }
}

static void t_wake_at(void *o, uint64_t clock)
{
    T.wake = clock;
}

static void t_pin_out(void *o, int pin, int level)
{
    if (T.pin[pin] != level) {
        T.edges[pin]++;
        T.last_edge[pin] = T.k ? T.k->now : 0;
    }
    T.pin[pin] = level;
}

static void t_pin_input(void *o, int pin, int pull)
{
}

static int t_pin_in(void *o, int pin)
{
    return T.input[pin];
}

static unsigned t_adc(void *o, int pin)
{
    return T.adc;
}

static int t_tmc(void *o, int tx, int rx, const uint8_t *msg, int len, uint8_t ans[8])
{
    if (len == 4 && !(msg[2] & 0x80)) {
        uint8_t a[8] = { 0x05, 0xff, msg[2], 0x21, 0, 0, 0x40, 0x5a };

        memcpy(ans, a, 8);
        return 8;
    }
    return 0;
}

static bool t_spi(void *o, int cs, const uint8_t *out, uint8_t *in, int len)
{
    int i;

    for (i = 0; i < len; i++) {
        in[i] = out[i] ^ 0xff;
    }
    return cs == 4;
}

static bool t_gauge(void *o, int clk, int sda, int32_t *value)
{
    if (value) {
        *value = T.gauge[sda];
        T.gauge_reads++;
    }
    return true;
}

static void t_leds(void *o, int pin, const uint8_t *data, int len)
{
    memcpy(T.leds, data, len < 64 ? len : 64);
    T.nleds = len;
}

static void t_restart(void *o)
{
    T.restart = true;
}

static void t_say(void *o, const char *text)
{
    snprintf(T.said, sizeof(T.said), "%s", text);
}

static const char *t_both_edge = "STEPPER_BOTH_EDGE";     /* the dictionary's name for stepping on both edges */
static const char *t_too_close = "Timer too close";       /* the firmware's line for a late timer (not stock) */

/* command n's number (from 0; KS_NCMDS: the one without a model): 1 on, and past 127 below the responses' numbers */
static int t_cmd_number(int n)
{
    return n + 1 <= 127 ? n + 1 : -(KR_N + 1 + (n + 1 - 127));
}

/* a dictionary of every command and response the engine knows, numbered as they stand in its tables, and one command it does not */
static char *t_dictionary(bool stock)
{
    char *d = malloc(32768), *p = d;
    int i;

    p += sprintf(p, "{\"version\":\"made-up\",\"commands\":{");
    for (i = 0; i < KS_NCMDS; i++) {
        const char *a = ks_cmds[i].args;

        p += sprintf(p, "\"%s", ks_cmds[i].name);
        while (*a) {
            size_t l = strcspn(a, " ");
            bool bytes = a[l - 1] == '*';

            p += sprintf(p, " %.*s=%s", (int)(bytes ? l - 1 : l), a, bytes ? "%*s" : !strncmp(a, "add", 3) ? "%hi" : "%u");
            a += l;
            a += *a == ' ';
        }
        p += sprintf(p, "\":%d,", t_cmd_number(i));
    }
    p += sprintf(p, "\"config_thermocouple oid=%%c spi_oid=%%c thermocouple_type=%%c\":%d},\"responses\":{", t_cmd_number(KS_NCMDS));
    for (i = 0; i < KR_N; i++) {
        const char *a = ks_rsps[i].args;

        p += sprintf(p, "%s\"%s", i ? "," : "", ks_rsps[i].name);
        while (*a) {
            size_t l = strcspn(a, " ");
            bool bytes = a[l - 1] == '*';

            p += sprintf(p, " %.*s=%s", (int)(bytes ? l - 1 : l), a, bytes ? "%*s" : "%u");
            a += l;
            a += *a == ' ';
        }
        p += sprintf(p, "\":%d", i == KR_IDENTIFY ? 0 : -(i + 1));
    }
    T.output_id = 120;
    p += sprintf(p, "},\"output\":{%s%s%s},", stock ? "" : "\"", stock ? "" : t_too_close, stock ? "" : "\":120");
    p += sprintf(p, "\"config\":{\"CLOCK_FREQ\":%d,\"ADC_MAX\":4095,\"%s\":1,\"INITIAL_PINS\":\"PB3,!PA7\",\"MCU\":\"made-up\"},", (int)T_FREQ, t_both_edge);
    p += sprintf(p, "\"enumerations\":{\"pin\":{\"PA0\":[0,16],\"PB0\":[16,16],\"ADC_TEMPERATURE\":254},\"static_string_id\":{\"ADC out of range\":3,\"Move queue overflow\":4,"
                    "\"Command request\":5,\"Timer too close\":6,\"Missed scheduling of next digital out event\":7,\"Invalid oid type\":8,"
                    "\"Invalid command\":9,\"Shutdown cleared when not shutdown\":10,\"Invalid count parameter\":11}}}");
    return d;
}

static void t_new(bool stock)
{
    static const uint8_t blob[100] = { 1, 2, 3, 4, 5, [99] = 99 };
    KsHw hw = { NULL, t_send, t_wake_at, t_pin_out, t_pin_input, t_pin_in, t_adc, t_tmc, t_spi, t_gauge, t_leds, t_restart, t_say };
    char *d = t_dictionary(stock), *more;
    int added;

    memset(&T, 0, sizeof(T));
    memset(T.pin, -1, sizeof(T.pin));
    more = ks_dict_augment(d, strlen(d), "nozzle", &added);
    CHECK(more && added == 1);
    T.k = ksim_new(&hw, "nozzle", more ? more : d, strlen(more ? more : d), blob, sizeof(blob), 16);
    CHECK(T.k != NULL);
    ksim_restart(T.k, 0);
    free(d);
    free(more);
}

static int t_cmd_id(const char *name)
{
    int i;

    for (i = 0; i < KS_NCMDS; i++) {
        if (!strcmp(ks_cmds[i].name, name)) {
            return t_cmd_number(i);
        }
    }
    return t_cmd_number(KS_NCMDS);
}

static void t_run(uint64_t until)
{
    while (T.wake <= until) {
        ksim_run(T.k, T.wake);
    }
    ksim_run(T.k, until);
}

/* a command at clock `now`: its numbers, then (data != NULL) its bytes in the place `at` */
static void t_cmd_data(uint64_t now, const char *name, const uint8_t *data, int dlen, int at, int n, ...)
{
    uint8_t b[KS_BLOCK_MAX];
    uint16_t crc;
    va_list ap;
    int len = 2, i;

    t_run(now);
    len += ks_put_vlq(b + len, t_cmd_id(name));
    va_start(ap, n);
    for (i = 0; i < n; i++) {
        if (data && i == at) {
            b[len++] = dlen;
            memcpy(b + len, data, dlen);
            len += dlen;
            (void)va_arg(ap, int64_t);
        } else {
            len += ks_put_vlq(b + len, va_arg(ap, int64_t));
        }
    }
    va_end(ap);
    b[0] = len + 3;
    b[1] = 0x10 | (T.seq++ & 0xf);
    crc = ks_crc16(b, len);
    b[len++] = crc >> 8;
    b[len++] = crc & 0xff;
    b[len++] = 0x7e;
    ksim_rx(T.k, b, len, now);
}

#define CMD(now, name, ...) t_cmd_data(now, name, NULL, 0, -1, (int)(sizeof((int64_t[]){ 0, ##__VA_ARGS__ }) / sizeof(int64_t)) - 1, ##__VA_ARGS__)
#define L(x) ((int64_t)(x))

static TMsg *t_last(int which)
{
    int i;

    for (i = T.nmsg - 1; i >= 0; i--) {
        if (T.msg[i].which == which) {
            return &T.msg[i];
        }
    }
    return NULL;
}

static int t_count(int which)
{
    int i, n = 0;

    for (i = 0; i < T.nmsg; i++) {
        n += T.msg[i].which == which;
    }
    return n;
}

static void t_configure(int oids)
{
    CMD(100, "allocate_oids", L(oids));
}

static void test_numbers(void)
{
    static const int64_t v[] = { 0, 1, -1, 95, 96, -32, -33, 0x2fff, 0x3000, -0x1000, -0x1001, 0x17ffff, 0x180000, 0xbffffff, 0xc000000,
                                 -0x4000000, -0x4000001, 0x7fffffff, -0x80000000LL, 0xffffffffLL };
    static const uint8_t crc_of[] = { 0x05, 0x10 };
    unsigned i;

    for (i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
        uint8_t b[8];
        int n = ks_put_vlq(b, v[i]), at = 0;
        int64_t back;

        CHECK(ks_get_vlq(b, n, &at, &back) && at == n && (int32_t)back == (int32_t)v[i]);
    }
    {
        uint8_t b[8];

        CHECK(ks_put_vlq(b, 95) == 1 && ks_put_vlq(b, 96) == 2 && ks_put_vlq(b, -32) == 1 && ks_put_vlq(b, -33) == 2);
    }
    /* an empty block of sequence 0 as every Klipper sends it: 05 10 then its check 0x.. - the check of "123456789" is CCITT's 0x6f91 */
    CHECK(ks_crc16((const uint8_t *)"123456789", 9) == 0x6f91);
    CHECK(ks_crc16(crc_of, 2) != 0);
}

static void test_basics(void)
{
    TMsg *m;

    t_new(false);
    CHECK(t_count(KR_STARTING) == 1);
    /* the pins the firmware sets at its start, and pins by name */
    CHECK(T.pin[19] == 1 && T.pin[7] == 0 && ks_pin_number(T.k, "ADC_TEMPERATURE", 15) == 254 && ks_pin_number(T.k, "PB15", 4) == 31
          && ks_pin_number(T.k, "PC1", 3) == -1);
    CMD(10, "identify", L(96), L(40));
    m = t_last(KR_IDENTIFY);
    CHECK(m && m->v[0] == 96 && m->dlen == 4 && m->data[3] == 99);
    CMD(20, "get_clock");
    CHECK(t_last(KR_CLOCK)->v[0] == 20);
    CMD(0x100000005ULL, "get_uptime");
    CHECK(t_last(KR_UPTIME)->v[0] == 1 && t_last(KR_UPTIME)->v[1] == 5);
    CMD(0x100000006ULL, "get_config");
    CHECK(t_last(KR_CONFIG)->v[0] == 0);
    CMD(0x100000007ULL, "allocate_oids", L(3));
    CMD(0x100000008ULL, "finalize_config", L(1234));
    CMD(0x100000009ULL, "get_config");
    m = t_last(KR_CONFIG);
    CHECK(m->v[0] == 1 && m->v[1] == 1234 && m->v[2] == 0 && m->v[3] == 16);
    CMD(0x10000000aULL, "debug_ping", L(0));
    /* the stats line every five seconds */
    t_run(0x100000000ULL + 6000000);
    CHECK(t_count(KR_STATS) >= 1 && t_last(KR_STATS)->v[0] == 1000);
    /* the chip stops when told, says so, and refuses what moves */
    CMD(0x100000000ULL + 6000001, "emergency_stop");
    CHECK(T.k->shutdown && t_last(KR_SHUTDOWN)->v[1] == 5);
    CMD(0x100000000ULL + 6000002, "set_digital_out", L(3), L(1));
    CHECK(t_last(KR_IS_SHUTDOWN) && t_last(KR_IS_SHUTDOWN)->v[0] == 5 && T.pin[3] == -1);
    CMD(0x100000000ULL + 6000003, "get_config");
    CHECK(t_last(KR_CONFIG)->v[2] == 1);
    CMD(0x100000000ULL + 6000004, "reset");
    CHECK(T.restart);
    ksim_restart(T.k, 0);
    T.seq = 0;
    CHECK(!T.k->shutdown && !T.k->configured && t_count(KR_STARTING) == 2);
}

static void test_line(void)
{
    uint8_t bad[] = { 0x05, 0x10, 0x00, 0x00, 0x7e };
    int before;

    t_new(false);
    CMD(10, "get_clock");
    before = t_count(-2);
    /* a block whose check is wrong is not run, and the chip says where it is */
    ksim_rx(T.k, bad, sizeof(bad), 20);
    CHECK(t_count(-2) == before + 1 && t_count(KR_CLOCK) == 1);
    /* a block sent again (its number already seen) is acknowledged and not run again */
    T.seq--;
    CMD(30, "get_clock");
    CHECK(t_count(KR_CLOCK) == 1);
    CMD(40, "get_clock");
    CHECK(t_count(KR_CLOCK) == 2);
}

static void test_steppers(void)
{
    t_new(false);
    t_configure(4);
    CMD(110, "config_stepper", L(0), L(20), L(21), L(-1), L(0));
    CMD(111, "config_trsync", L(1));
    CMD(112, "config_endstop", L(2), L(30), L(1));
    CMD(120, "finalize_config", L(1));
    T.edges[20] = 0;
    /* ten steps 100 apart from 1000 on, then five that slow down by 10 each */
    CMD(200, "reset_step_clock", L(0), L(1000));
    CMD(201, "set_next_step_dir", L(0), L(1));
    CMD(202, "queue_step", L(0), L(100), L(10), L(0));
    CMD(203, "queue_step", L(0), L(110), L(5), L(10));
    CHECK(T.k->moves == 1);
    t_run(1550);
    CHECK(T.edges[20] == 5 && T.last_edge[20] == 1500 && T.pin[21] == 1);
    t_run(2000);
    CHECK(T.edges[20] == 10 && T.last_edge[20] == 2000);
    t_run(5000);
    /* 2110, 2230, 2360, 2500, 2650 */
    CHECK(T.edges[20] == 15 && T.last_edge[20] == 2650 && T.k->moves == 0);
    CMD(5001, "stepper_get_position", L(0));
    CHECK(t_last(KR_STEPPER_POSITION)->v[1] == 15);
    /* back three */
    CMD(5002, "set_next_step_dir", L(0), L(0));
    CMD(5003, "reset_step_clock", L(0), L(6000));
    CMD(5004, "queue_step", L(0), L(100), L(3), L(0));
    t_run(7000);
    CMD(7001, "stepper_get_position", L(0));
    CHECK(t_last(KR_STEPPER_POSITION)->v[1] == 12 && T.pin[21] == 0);
    /* as Klipper does after a homing: the step clock set to 0, the next move's interval counted from there in 32 bits */
    CMD(7002, "reset_step_clock", L(0), L(0));
    CMD(7003, "set_next_step_dir", L(0), L(1));
    CMD(7004, "queue_step", L(0), L(8000), L(1), L(0));
    t_run(7999);
    CHECK(T.last_edge[20] < 7000);
    t_run(8000);
    CHECK(T.last_edge[20] == 8000 && !T.k->too_close);
    t_run(9000);
    CMD(9001, "set_next_step_dir", L(0), L(0));
    CMD(9002, "reset_step_clock", L(0), L(9100));
    CMD(9003, "queue_step", L(0), L(100), L(1), L(0));
    t_run(9900);

    /* homing: a long move, the switch closes at 20000, the stepper stops within the samples' time */
    CMD(10000, "trsync_start", L(1), L(11000), L(5000), L(4));
    CMD(10001, "stepper_stop_on_trigger", L(0), L(1));
    CMD(10002, "trsync_set_timeout", L(1), L(100000));
    CMD(10003, "endstop_home", L(2), L(11000), L(15), L(4), L(250), L(1), L(1), L(1));
    CMD(10004, "reset_step_clock", L(0), L(11000));
    CMD(10005, "queue_step", L(0), L(100), L(1000), L(0));
    t_run(19999);
    CHECK(t_count(KR_TRSYNC_STATE) == 2 && t_last(KR_TRSYNC_STATE)->v[1] == 1 && t_last(KR_TRSYNC_STATE)->v[3] == 16000);
    T.input[30] = 1;
    t_run(30000);
    {
        TMsg *m = t_last(KR_TRSYNC_STATE);

        /* seen at the first look after 20000 (looks at 11000 + n * 250), held for three more samples 15 apart */
        CHECK(m->v[1] == 0 && m->v[2] == 1 && m->v[3] == 20000 + 45);
        CHECK(T.last_edge[20] <= 20045 && T.last_edge[20] > 19900);
    }
    /* a move that was on its way when the switch closed is not made */
    CMD(30000, "queue_step", L(0), L(100), L(50), L(0));
    t_run(30000);
    CMD(30001, "trsync_trigger", L(1), L(3));
    CHECK(t_last(KR_TRSYNC_STATE)->v[2] == 1 && t_last(KR_TRSYNC_STATE)->v[3] == 0);
    CMD(30002, "stepper_get_position", L(0));
    CHECK(t_last(KR_STEPPER_POSITION)->v[1] == 12 - 90);
    CHECK(T.last_edge[20] <= 20045);
    CMD(30003, "endstop_query_state", L(2));
    CHECK(t_last(KR_ENDSTOP_STATE)->v[1] == 0 && t_last(KR_ENDSTOP_STATE)->v[3] == 1);
    /* next_clock: the look after the one that saw it (Klipper takes the trigger as that less rest_ticks: 20000), not the question's time */
    CHECK(t_last(KR_ENDSTOP_STATE)->v[2] == 20000 + 250);

    /* nobody renews the timeout: it triggers by itself with the reason given for that */
    T.input[30] = 0;
    CMD(40000, "trsync_start", L(1), L(41000), L(5000), L(4));
    CMD(40001, "trsync_set_timeout", L(1), L(45000));
    t_run(50000);
    CHECK(t_last(KR_TRSYNC_STATE)->v[1] == 0 && t_last(KR_TRSYNC_STATE)->v[2] == 4 && t_last(KR_TRSYNC_STATE)->v[3] == 45000);
}

/*
 * Stepping on both edges by either of the dictionary's names: Creality's STEPPER_BOTH_EDGE and
 * Kalico's (today's Klipper's) STEPPER_STEP_BOTH_EDGE - one edge a step.  A whole pulse a step
 * there was SimpleAF's K1C losing its X/Y place: its drivers step on both edges (dedge), so
 * each step was two microsteps, and after the sensorless homing the carriage was wedged in the
 * home corner while Klipper thought it at the centre.  (A dictionary with neither: pulses.)
 */
static void test_both_edge_names(void)
{
    static const struct { const char *name; int edges; } c[] = {
        { "STEPPER_BOTH_EDGE", 10 }, { "STEPPER_STEP_BOTH_EDGE", 10 }, { "NO_SUCH_CONSTANT", 20 },
    };
    int i;

    for (i = 0; i < 3; i++) {
        t_both_edge = c[i].name;
        t_new(false);
        t_configure(2);
        CMD(110, "config_stepper", L(0), L(20), L(21), L(-1), L(12));
        CMD(111, "config_trsync", L(1));
        CMD(120, "finalize_config", L(1));
        T.edges[20] = 0;
        /* as Kalico after a homing: the clock to 0, the direction, the interval counted from 0 */
        CMD(200, "reset_step_clock", L(0), L(0));
        CMD(201, "set_next_step_dir", L(0), L(1));
        CMD(202, "queue_step", L(0), L(1000), L(10), L(0));
        t_run(20000);
        CMD(20001, "stepper_get_position", L(0));
        CHECK(t_last(KR_STEPPER_POSITION)->v[1] == 10);
        CHECK(T.edges[20] == c[i].edges);
        CHECK(T.last_edge[20] == 10000 && T.pin[21] == 1 && !T.k->shutdown);
    }
    t_both_edge = "STEPPER_BOTH_EDGE";
}

static void test_late_and_full(void)
{
    int i;

    /* Creality's way: a step whose time has passed is said ("Timer too close") and made late */
    t_new(false);
    t_configure(1);
    CMD(110, "config_stepper", L(0), L(20), L(21), L(-1), L(0));
    CMD(120, "finalize_config", L(1));
    T.edges[20] = 0;
    CMD(5000, "queue_step", L(0), L(100), L(2), L(0));
    CHECK(!T.k->shutdown && T.k->too_close == 1 && t_count(-1) == 1);
    t_run(6000);
    CHECK(T.edges[20] == 2);
    /* the queue of moves has 16 places: the 17th waiting move is one too many */
    CMD(6001, "reset_step_clock", L(0), L(1000000));
    for (i = 0; i < 17; i++) {
        CMD(6002 + i, "queue_step", L(0), L(1000), L(100), L(0));
    }
    CHECK(!T.k->shutdown);
    CMD(6100, "queue_step", L(0), L(1000), L(100), L(0));
    CHECK(T.k->shutdown && t_last(KR_SHUTDOWN)->v[1] == 4);

    /* Klipper's own way: the chip stops */
    t_new(true);
    t_configure(1);
    CMD(110, "config_stepper", L(0), L(20), L(21), L(-1), L(0));
    CMD(120, "finalize_config", L(1));
    CMD(5000, "queue_step", L(0), L(100), L(2), L(0));
    CHECK(T.k->shutdown && t_last(KR_SHUTDOWN)->v[1] == 6);
    CMD(5001, "queue_step", L(0), L(0), L(0), L(0));
    CHECK(t_last(KR_IS_SHUTDOWN) != NULL);

    /* Kalico's Creator 5 builds: late timers run late, counted, the count said at most once a second */
    t_too_close = "Timer too close count=%u";
    t_new(false);
    t_configure(1);
    CMD(110, "config_stepper", L(0), L(20), L(21), L(-1), L(0));
    CMD(120, "finalize_config", L(1));
    T.edges[20] = 0;
    CMD(5000, "queue_step", L(0), L(100), L(2), L(0));
    CHECK(!T.k->shutdown && T.k->late_count == 1 && t_count(-1) == 0);
    t_run(999999);
    CHECK(T.edges[20] == 2 && t_count(-1) == 0);
    t_run(1000000);
    CHECK(t_count(-1) == 1 && T.k->late_count == 0 && !T.k->shutdown);
    CMD(1000001, "queue_step", L(0), L(1), L(2), L(0));
    CHECK(T.k->late_count == 1);
    t_run(1500000);
    CHECK(t_count(-1) == 1 && T.edges[20] == 4);
    t_run(2000000);
    CHECK(t_count(-1) == 2 && T.k->late_count == 0 && !T.k->shutdown);
    t_too_close = "Timer too close";
}

static void test_outputs(void)
{
    t_new(false);
    t_configure(2);
    CMD(110, "config_digital_out", L(0), L(40), L(0), L(0), L(50000));
    CMD(111, "set_digital_out_pwm_cycle", L(0), L(1000));
    CMD(112, "config_digital_out", L(1), L(41), L(1), L(1), L(0));
    CMD(113, "set_digital_out", L(42), L(1));
    CMD(120, "finalize_config", L(1));
    CHECK(T.pin[40] == 0 && T.pin[41] == 1 && T.pin[42] == 1);
    T.edges[40] = 0;
    /* a quarter on from 2000: on at 2000, 3000, ... off 250 later */
    CMD(1000, "queue_digital_out", L(0), L(2000), L(250));
    t_run(2100);
    CHECK(T.pin[40] == 1 && T.last_edge[40] == 2000);
    t_run(2300);
    CHECK(T.pin[40] == 0 && T.last_edge[40] == 2250);
    t_run(10100);
    CHECK(T.pin[40] == 1 && T.last_edge[40] == 10000 && T.edges[40] == 17);
    /* fully on, then off */
    CMD(10200, "queue_digital_out", L(0), L(11000), L(1000));
    CMD(10201, "queue_digital_out", L(0), L(20000), L(0));
    t_run(19000);
    CHECK(T.pin[40] == 1 && T.last_edge[40] == 11000);
    t_run(30000);
    CHECK(T.pin[40] == 0 && T.last_edge[40] == 20000 && !T.k->shutdown);
    /* a heater left on and not told again: off, and the chip stops (max_duration 50000) */
    CMD(30001, "queue_digital_out", L(0), L(31000), L(1000));
    t_run(80000);
    CHECK(T.pin[40] == 1 && !T.k->shutdown);
    t_run(82000);
    CHECK(T.k->shutdown && t_last(KR_SHUTDOWN)->v[1] == 7 && T.pin[40] == 0 && T.pin[41] == 1);
}

static void test_inputs(void)
{
    TMsg *m;

    t_new(false);
    t_configure(5);
    CMD(110, "config_analog_in", L(0), L(3));
    CMD(111, "config_buttons", L(1), L(1));
    CMD(112, "config_fancheck", L(2), L(5), L(50), L(0), L(50), L(0), L(50), L(0), L(51), L(0), L(50), L(0));
    CMD(113, "config_counter", L(3), L(52), L(0));
    CMD(120, "finalize_config", L(1));
    T.adc = 1000;
    CMD(200, "query_analog_in", L(0), L(1000), L(10), L(8), L(5000), L(4000), L(12000), L(2));
    t_run(1100);
    m = t_last(KR_ANALOG_IN_STATE);
    CHECK(m && m->v[1] == 6000 && m->v[2] == 8000 && t_count(KR_ANALOG_IN_STATE) == 1);
    t_run(6100);
    CHECK(t_count(KR_ANALOG_IN_STATE) == 2 && t_last(KR_ANALOG_IN_STATE)->v[1] == 11000);
    /* out of range once is let pass, twice in a row stops the chip */
    T.adc = 4095;
    t_run(11100);
    CHECK(!T.k->shutdown && t_count(KR_ANALOG_IN_STATE) == 3);
    t_run(16100);
    CHECK(T.k->shutdown && t_last(KR_SHUTDOWN)->v[1] == 3);

    t_new(false);
    t_configure(5);
    CMD(111, "config_buttons", L(1), L(1));
    CMD(112, "config_fancheck", L(2), L(5), L(50), L(0), L(50), L(0), L(50), L(0), L(51), L(0), L(50), L(0));
    CMD(113, "config_counter", L(3), L(52), L(0));
    CMD(120, "finalize_config", L(1));
    /* a switch read low while "pressed" is high to begin with (invert): said once, again until acknowledged */
    CMD(130, "buttons_add", L(1), L(0), L(60), L(0));
    CMD(131, "buttons_query", L(1), L(1000), L(2000), L(50), L(1));
    t_run(4000);
    m = t_last(KR_BUTTONS_STATE);
    CHECK(m && m->v[1] == 0 && m->dlen == 1 && m->data[0] == 0 && t_count(KR_BUTTONS_STATE) == 1);
    t_run(120000);
    CHECK(t_count(KR_BUTTONS_STATE) == 2);
    CMD(120001, "buttons_ack", L(1), L(1));
    T.input[60] = 1;
    t_run(130000);
    m = t_last(KR_BUTTONS_STATE);
    CHECK(t_count(KR_BUTTONS_STATE) == 3 && m->v[1] == 1 && m->data[0] == 1);
    CMD(130001, "buttons_ack", L(1), L(1));

    /* a fan at 4800 turns a minute: its signal changes every 3125 us; one that stands reads 0 */
    {
        uint64_t t = 200000, end;

        CMD(t, "query_fancheck", L(2), L(8 | 1));
        end = t + 500 + 121 * 312 + 1000;
        while (t < end) {
            T.input[51] = (t / 3125) & 1;
            t += 100;
            t_run(t);
        }
        m = t_last(KR_FAN_STATUS);
        CHECK(m && m->v[1] == 0 && m->v[4] >= 4700 && m->v[4] <= 4900);
    }
    /* Klipper's counter: every change counted */
    {
        uint64_t t = 300000;

        CMD(t, "query_counter", L(3), L(301000), L(100), L(10000));
        while (t < 325000) {
            T.input[52] = (t / 1000) & 1;
            t += 50;
            t_run(t);
        }
        m = t_last(KR_COUNTER_STATE);
        CHECK(m && m->v[2] >= 19 && m->v[2] <= 21 && t_count(KR_COUNTER_STATE) == 3);
    }
}

static void test_buses(void)
{
    /* a read of a driver's register 0x06 as Klipper packs it, and the driver's answer packed back */
    static const uint8_t read6[] = { 0x05, 0x00, 0x06, 0x6f };
    uint8_t packed[10], back[8], ans[8] = { 0x05, 0xff, 0x06, 0x21, 0, 0, 0x40, 0x5a };
    uint8_t leds[6] = { 1, 2, 3, 4, 5, 6 }, spi[3] = { 0x0f, 0xf0, 0x55 };
    TMsg *m;
    int n;

    n = ks_tmc_pack(read6, 4, packed);
    CHECK(n == 5 && packed[0] == 0x0a && ks_tmc_unpack(packed, 5, back) == 4 && !memcmp(back, read6, 4));
    t_new(false);
    t_configure(4);
    CMD(110, "config_tmcuart", L(0), L(9), L(0), L(9), L(25));
    CMD(111, "config_spi", L(1), L(4), L(0));
    CMD(112, "config_neopixel", L(2), L(70), L(6), L(1), L(1));
    CMD(120, "finalize_config", L(1));
    t_cmd_data(1000, "tmcuart_send", packed, 5, 1, 3, L(0), L(5), L(10));
    CHECK(t_count(KR_TMCUART) == 0);
    t_run(1000 + 25 * 150);
    m = t_last(KR_TMCUART);
    CHECK(m && m->dlen == 10 && ks_tmc_unpack(m->data, 10, back) == 8 && !memcmp(back, ans, 8));
    /* a write: an empty answer */
    n = ks_tmc_pack(ans, 8, packed);
    t_cmd_data(10000, "tmcuart_send", packed, 10, 1, 3, L(0), L(10), L(0));
    t_run(20000);
    CHECK(t_count(KR_TMCUART) == 2 && t_last(KR_TMCUART)->dlen == 0);
    t_cmd_data(20001, "spi_transfer", spi, 3, 1, 2, L(1), L(3));
    m = t_last(KR_SPI_TRANSFER);
    CHECK(m && m->dlen == 3 && m->data[0] == 0xf0 && m->data[2] == 0xaa);
    t_cmd_data(20002, "neopixel_update", leds, 6, 2, 3, L(2), L(0), L(6));
    CMD(20003, "neopixel_send", L(2));
    CHECK(T.nleds == 6 && T.leds[5] == 6 && t_last(KR_NEOPIXEL_RESULT)->v[1] == 1);
}

static void test_no_model(void)
{
    t_new(false);
    t_configure(2);
    CHECK(ks_string_id(T.k, "config_thermocouple: no model in the simulated chip - set chip.nozzle=emulated") == 12);
    CMD(110, "config_thermocouple", L(0), L(1), L(2));
    CHECK(T.k->shutdown && t_last(KR_SHUTDOWN)->v[1] == 12);
    CHECK(strstr(T.k->error, "config_thermocouple") && strstr(T.k->error, "chip.nozzle=emulated"));
    CMD(111, "get_config");
    CHECK(t_last(KR_CONFIG)->v[2] == 1);
}

/* Kalico's load cell probe on four HX711s (klipper_sim_kalico.c.inc), and the newer form of a sensor's stream */
static void test_kalico(void)
{
    TMsg *m;
    int i;

    t_new(true);
    t_configure(4);
    CMD(110, "config_trsync", L(0));
    CMD(111, "config_sos_filter", L(1), L(4));
    CMD(112, "config_load_cell_probe", L(2), L(1));
    CMD(113, "config_hx711s", L(3), L(4), L(1));
    for (i = 0; i < 4; i++) {
        CMD(114 + i, "add_hx711s", L(3), L(i), L(i), L(16 + i));
    }
    CMD(120, "finalize_config", L(1));
    CMD(121, "hx711s_attach_load_cell_probe", L(3), L(2));
    CMD(122, "sos_filter_set_active", L(1), L(0), L(2));
    for (i = 0; i < 4; i++) {
        T.gauge[i] = 1000 + i;
    }
    /* 100 counts a gram (grams_per_count 0.01 in Q2), trigger at 50 g: a sum 5000 above the tare */
    CMD(130, "load_cell_probe_set_range", L(2), L(-100000), L(100000), L(4006), L(50), L((int64_t)(0.01 * (1 << 29))));
    CMD(1000, "query_hx711s", L(3), L(1250));
    t_run(20000);
    m = t_last(KR_BULK_DATA);
    CHECK(m && m->dlen == 48 && m->data[0] == (1000 & 0xff) && m->data[4] == (1001 & 0xff) && m->v[1] == t_count(KR_BULK_DATA) - 1);
    CHECK(t_count(KR_BULK_DATA) == 15 / 3);
    CMD(20001, "query_hx711s_status", L(3));
    m = t_last(KR_BULK_STATUS);
    CHECK(m && m->v[1] == 20001 && m->v[3] == 5 && m->v[4] == 0);
    /* homing from 30000: nothing until the force passes 50 g */
    CMD(25000, "trsync_start", L(0), L(26000), L(5000), L(4));
    CMD(25001, "load_cell_probe_home", L(2), L(0), L(1), L(5), L(30000), L(1250), L(3));
    T.gauge[0] = 1000 + 4000;               /* 40 g */
    t_run(40000);
    CHECK(!t_last(KR_TRSYNC_STATE) || t_last(KR_TRSYNC_STATE)->v[1] == 1);
    T.gauge[0] = 1000 + 6000;               /* 60 g */
    t_run(42500);
    m = t_last(KR_TRSYNC_STATE);
    CHECK(m && m->v[1] == 0 && m->v[2] == 1);
    CMD(42501, "load_cell_probe_query_state", L(2));
    m = t_last(KR_LCP_STATE);
    CHECK(m && m->v[1] == 1 && m->v[2] > 40000 && m->v[2] <= 42500);
    CMD(42502, "load_cell_probe_home", L(2), L(0), L(0), L(0), L(0), L(0), L(0));
    CMD(42503, "query_hx711s", L(3), L(0));
    t_run(60000);
    CHECK(!T.k->shutdown);
    /* the safety range: a sum outside it stops homing with the error reason */
    CMD(60000, "trsync_start", L(0), L(61000), L(5000), L(4));
    CMD(60001, "load_cell_probe_set_range", L(2), L(0), L(8000), L(4006), L(50), L((int64_t)(0.01 * (1 << 29))));
    CMD(60002, "load_cell_probe_home", L(2), L(0), L(1), L(5), L(60002), L(1250), L(3));
    CMD(60003, "query_hx711s", L(3), L(1250));
    t_run(70000);
    m = t_last(KR_TRSYNC_STATE);
    CHECK(m && m->v[1] == 0 && m->v[2] == 5);
}

/* the probe: gauges on one chip, the Z motor on another, the swap line between them (here: one made-up board, pin 80) */
static void test_probe(void)
{
    TMsg *m;
    uint64_t t;
    int i, steps_at_touch = 0;

    t_new(false);
    t_configure(2);
    CMD(110, "config_pres_prtouch", L(0), L(0), L(4), L(80), L(100));
    for (i = 0; i < 4; i++) {
        CMD(111 + i, "add_pres_prtouch", L(0), L(i), L(90 + i), L(i));
    }
    CMD(115, "config_step_prtouch", L(1), L(1), L(81), L(100));
    CMD(116, "add_step_prtouch", L(1), L(0), L(21), L(22), L(1), L(0));
    CMD(120, "finalize_config", L(1));
    CHECK(t_count(KR_DEBUG_PRTOUCH) == 7 && T.pin[80] == 0);
    for (i = 0; i < 4; i++) {
        T.gauge[i] = 83000 + i;
    }
    {
        /* the averaging holds the line: no acknowledgement, and the next command not run, until its answer is out */
        int acks = t_count(-2);

        CMD(1000, "deal_avgs_prtouch", L(0), L(8));
        CMD(1001, "get_clock");
        CHECK(t_count(-2) == acks && t_count(KR_CLOCK) == 0);
        t_run(20000);
        CHECK(t_count(-2) == acks + 2 && t_count(KR_CLOCK) == 1 && t_last(KR_CLOCK)->v[0] > 8000);
    }
    m = t_last(KR_DEAL_AVGS);
    CHECK(m && m->v[1] == 83000 && m->v[4] == 83003);
    CMD(20001, "read_pres_prtouch", L(0), L(12), L(3));
    t_run(30000);
    CHECK(t_count(KR_READ_PRES) == 3 && t_last(KR_READ_PRES)->v[2] == 0);
    T.edges[22] = 0;
    CMD(30001, "start_pres_prtouch", L(0), L(0), L(12), L(10), L(1), L(2000), L(700), L(2500), L(6000));
    CMD(30002, "start_step_prtouch", L(1), L(0), L(10), L(100000), L(312), L(160), L(5), L(16), L(0));
    /* the nozzle touches at 2 000 000: the gauges rise 3000 a millisecond from there */
    for (t = 31000; t < 3000000 && !t_count(KR_RUN_PRES); t += 1000) {
        for (i = 0; i < 4; i++) {
            T.gauge[i] = 83000 + i + (t > 2000000 ? (int)((t - 2000000) * 3) : 0);
        }
        T.input[81] = T.pin[80];        /* the wire */
        if (T.pin[80] && !steps_at_touch) {
            steps_at_touch = T.edges[22];
        }
        t_run(t);
    }
    t_run(t + 400000);
    CHECK(T.pin[80] == 1 && T.pin[21] == 1);
    CHECK(t_count(KR_RUN_PRES) == 16 && t_count(KR_RUN_STEP) == 8);
    m = t_last(KR_RUN_PRES);
    /* the last reading is the one that triggered; all four gauges; times in ticks of 100 us */
    CHECK(m->v[1] == 30 && m->v[3] == 15 && m->v[10] == m->v[2] && m->v[11] > 2500 && m->v[2] > 20000 && m->v[2] < 20100);
    m = t_last(KR_RUN_STEP);
    /* the motor stopped within a step or two of the wire: its last record is the stop */
    CHECK(m->v[1] == 28 && m->v[6] == m->v[2] && T.edges[22] - steps_at_touch <= 8 && T.edges[22] > 10000);
    CHECK((int)m->v[10] == 100000 - T.edges[22] / 2);
    CMD(t + 400001, "manual_get_steps", L(1), L(28));
    CHECK(t_last(KR_MANUAL_STEPS) && t_last(KR_MANUAL_STEPS)->v[10] == m->v[10]);
    CMD(t + 400002, "start_pres_prtouch", L(0), L(0), L(0), L(0), L(0), L(0), L(0), L(0), L(0));
    CHECK(T.pin[80] == 0);
}

/* the probe with its sensor on an analogue input (use_adc: the CR-10 SE's piezo), the Z motor on the same chip, one pin between */
static void test_probe_adc(void)
{
    TMsg *m;
    uint64_t t;

    t_new(false);
    t_configure(2);
    CMD(110, "config_pres_prtouch", L(0), L(1), L(1), L(80), L(100));
    CMD(111, "add_pres_prtouch", L(0), L(0), L(17), L(0));
    CMD(115, "config_step_prtouch", L(1), L(1), L(81), L(100));
    CMD(116, "add_step_prtouch", L(1), L(0), L(21), L(22), L(1), L(0));
    CMD(120, "finalize_config", L(1));
    CHECK(!T.k->shutdown && t_count(KR_DEBUG_PRTOUCH) == 4);
    T.adc = 0;
    /* readings as they are, every acq_ms (here 4: three in 12 ms) */
    CMD(1000, "read_pres_prtouch", L(0), L(4), L(3));
    t_run(13000);
    CHECK(t_count(KR_READ_PRES) == 3 && t_last(KR_READ_PRES)->v[2] == 0);
    CMD(20000, "read_pres_prtouch", L(0), L(1), L(0));
    T.adc = 7;
    CMD(20001, "read_pres_prtouch", L(0), L(1), L(1));
    t_run(23000);
    CHECK(t_count(KR_READ_PRES) == 4 && t_last(KR_READ_PRES)->v[2] == 7);
    /* touched: the last 2 smoothed readings at or above 2800 */
    T.adc = 0;
    CMD(30001, "start_pres_prtouch", L(0), L(0), L(1), L(10), L(1), L(0), L(1000), L(2), L(2800));
    CMD(30002, "start_step_prtouch", L(1), L(0), L(10), L(100000), L(312), L(160), L(5), L(16), L(0));
    for (t = 31000; t < 3000000 && !t_count(KR_RUN_PRES); t += 1000) {
        T.adc = t > 1000000 ? (t - 1000000) / 100 < 4095 ? (t - 1000000) / 100 : 4095 : 0;     /* pressed from 1 s: 10 a millisecond */
        T.input[81] = T.pin[80];
        t_run(t);
    }
    t_run(t + 400000);
    m = t_last(KR_RUN_PRES);
    CHECK(m && T.pin[80] == 1 && t_count(KR_RUN_STEP) == 8);
    /* the second reading at 2800 triggered: 1.28 s from the start of the press, give or take the steps of a ms */
    CHECK(m && m->v[3] == 1 && m->v[10] == m->v[2] && m->v[11] >= 2800 && m->v[11] < 2830 && m->v[2] >= 12790 && m->v[2] < 12900);
    /*
     * a falling record is turned over (4096 less each reading): a steady 1000 is no touch, but
     * once it falls below where it began, 1000 counts as 3096 - a touch (the firmware's own way;
     * a steady 3500 likewise is one, its "mistrigger")
     */
    T.adc = 1000;
    CMD(t + 400001, "start_pres_prtouch", L(0), L(0), L(0), L(0), L(0), L(0), L(0), L(0), L(0));
    CMD(t + 400002, "start_pres_prtouch", L(0), L(0), L(1), L(10), L(1), L(0), L(1000), L(2), L(2800));
    t_run(t + 450000);
    CHECK(T.pin[80] == 0);
    T.adc = 990;
    t_run(t + 452500);
    CHECK(T.pin[80] == 1);
}

/* prtouch_v3 (the CFS-C line): the records packed as an emulated bed chip packed them; the touch rule */
static void test_prtouch3(void)
{
    static const uint32_t ticks[10] = { 3601716235u, 3602624491u, 3603532747u, 3604441003u, 3605349437u, 3606257693u,
                                        3607165949u, 3608074205u, 3608982461u, 3609890717u };
    static const int32_t vals[10] = { 175, 187, 218, 224, 225, 187, 179, 178, 110, 100 };
    static const uint8_t want_t[] = { 0x09, 0x02, 0xaa, 0xab, 0x0b, 0xd4, 0xad, 0xd6, 0xe0, 0xdb, 0x0d, 0xe0, 0xdb, 0x0d, 0xe0, 0xdb,
                                      0x0d, 0x92, 0xdc, 0x0d, 0xe0, 0xdb, 0x0d, 0xe0, 0xdb, 0x0d, 0xe0, 0xdb, 0x0d, 0xe0, 0xdb, 0x0d };
    static const uint8_t want_d[] = { 0x09, 0x00, 0x00, 0x01, 0xaf, 0x00, 0x0c, 0x1f, 0x06, 0x01, 0xda, 0xf8, 0xff, 0xbc };
    static KSim kk;
    static struct KsPr3 p;
    uint8_t t[400], d[400];
    int tl, dl, len, i, hit = -1;

    /* the ninth makes it more than 41 bytes and goes with them */
    len = ks_pr3_pack(ticks, vals, 0, 10, t, &tl, d, &dl);
    CHECK(len == 9 && tl == (int)sizeof(want_t) && dl == (int)sizeof(want_d) && !memcmp(t, want_t, tl) && !memcmp(d, want_d, dl));
    /* the last message: one more than there are, as the firmware says it */
    CHECK(ks_pr3_pack(ticks, vals, 8, 10, t, &tl, d, &dl) == 3 && t[0] == 2 && d[0] == 2);
    /*
     * a steady reading, then a press of 7000 counts a reading: touched at the fourth rising reading
     * (the third newest, after the trim, must be 9000 or more; then 9500 and 10000).  The press comes
     * after 200: the first readings of a probing are filtered against an empty line and stand high in
     * the record for 64 more, which turns the record over (its oldest above its newest)
     */
    p.nch = 1;
    p.hftr = 1000;
    p.tftr = 5;
    p.k = 0.8f;
    p.min_hold = 9000;
    p.max_hold = 15000;
    p.add_hold = 500;
    p.dead = 64;
    for (i = 0; i < 220 && hit < 0; i++) {
        if (ks_pr3_reading(&kk, &p, 0, 83000 + (i >= 200 ? 7000 * (i - 199) : 0) + (i & 1) * 40)) {
            hit = i;
        }
    }
    CHECK(hit == 203);
    /* no touch on a steady reading however long */
    memset(&p.ch[0], 0, sizeof(p.ch[0]));
    for (i = 0, hit = -1; i < 300 && hit < 0; i++) {
        if (ks_pr3_reading(&kk, &p, 0, 83000 + (i % 3) * 50)) {
            hit = i;
        }
    }
    CHECK(hit < 0);
}

#include "klipper_sim_c5_test.c.inc"

/* ---- I2C and the LDC1612 (klipper_sim_ldc1612.c.inc): the sensor model the board has, on gpio20/21 at 0x2a ---- */

#include "../misc/scribbler_ldc1612.h"

static Ldc1612 t_ldc;
static double t_ldc_gap;

static bool t_i2c(void *o, int sda, int scl, int address, const uint8_t *out, int outlen, uint8_t *in, int inlen)
{
    int n;

    if (sda != 20 || scl != 21) {
        return false;
    }
    ldc_advance(&t_ldc, T.k->now / T_FREQ, t_ldc_gap, 25);
    if (!ldc_i2c_start(&t_ldc, address, false, 0x2a)) {
        return false;
    }
    for (n = 0; n < outlen; n++) {
        ldc_i2c_write(&t_ldc, out[n]);
        ldc_advance(&t_ldc, T.k->now / T_FREQ, t_ldc_gap, 25);
    }
    if (inlen) {
        ldc_i2c_start(&t_ldc, address, true, 0x2a);
        for (n = 0; n < inlen; n++) {
            in[n] = ldc_i2c_read(&t_ldc);
        }
    }
    return true;
}

/* the reading the sensor gives with the coil d mm over the bed (no noise) */
static uint32_t t_ldc_code(double d)
{
    return (uint32_t)(ldc_freq(&t_ldc, d, 25) * 268435456.0 / ldc_fref(&t_ldc) + 0.5);
}

static void test_ldc1612(void)
{
    static const uint8_t id[] = { 0x7e }, wrong[] = { 0x08, 0, 0 };
    static const uint8_t setup[][3] = {
        { 0x14, 0x10, 0x01 },           /* CLOCK_DIVIDERS0: FIN 1, FREF 1 */
        { 0x08, 0x02, 0xbc },           /* RCOUNT0 700: 11200 periods of 12 MHz, about 0.93 ms a conversion */
        { 0x10, 0x00, 0x0c },           /* SETTLECOUNT0 */
        { 0x1a, 0x16, 0x01 },           /* CONFIG: awake, CLKIN's clock */
    };
    TMsg *m;
    uint32_t v, far, near;
    unsigned i;

    t_new(false);
    T.k->hw.i2c = t_i2c;
    ldc_init(&t_ldc);
    t_ldc.noise_hz = 0;
    t_ldc_gap = 3.0;
    t_configure(3);
    CMD(110, "config_trsync", L(0));
    CMD(111, "config_i2c", L(1));
    CMD(112, "config_ldc1612", L(2), L(1));
    CMD(120, "finalize_config", L(1));
    CMD(121, "i2c_set_sw_bus", L(1), L(21), L(20), L(5), L(0x2a));     /* SCL, SDA: 100 kHz at this 1 MHz chip */
    /* the ids Klipper checks */
    t_cmd_data(130, "i2c_read", id, 1, 1, 3, L(1), L(1), L(2));
    m = t_last(KR_I2C_READ);
    CHECK(m && m->v[0] == 1 && m->dlen == 2 && m->data[0] == 0x54 && m->data[1] == 0x49);
    for (i = 0; i < sizeof(setup) / sizeof(setup[0]); i++) {
        t_cmd_data(140 + i, "i2c_write", setup[i], 3, 1, 2, L(1), L(3));
    }
    CHECK(!T.k->shutdown && t_ldc.reg[0x08] == 700 && ldc_converting(&t_ldc));
    far = t_ldc_code(3.0);
    near = t_ldc_code(1.0);
    CHECK(near > far);
    /* a reading every 0.93 ms, looked for every 0.5 ms: 12 samples to a sensor_bulk_data */
    CMD(1000, "query_ldc1612", L(2), L(500));
    t_run(40000);
    m = t_last(KR_BULK_DATA);
    CHECK(m && m->dlen == 48);
    v = m ? (uint32_t)m->data[0] << 24 | m->data[1] << 16 | m->data[2] << 8 | m->data[3] : 0;
    CHECK(v == far);
    CHECK(t_count(KR_BULK_DATA) >= 3 && t_count(KR_BULK_DATA) <= 4);
    CMD(40001, "query_status_ldc1612", L(2));
    m = t_last(KR_BULK_STATUS);
    CHECK(m && m->v[1] == 40001 && m->v[2] > 0 && m->v[3] == (int64_t)t_count(KR_BULK_DATA) && m->v[4] % 4 == 0);
    /* homing from 50000: the coil comes down past the threshold (2 mm's reading) at 60000 */
    CMD(45000, "trsync_start", L(0), L(46000), L(5000), L(4));
    CMD(45001, "ldc1612_setup_home", L(2), L(50000), L(t_ldc_code(2.0)), L(0), L(1), L(2));
    t_ldc_gap = 1.0;                    /* (before homing begins: no trigger) */
    t_run(48500);
    CHECK(!t_last(KR_TRSYNC_STATE) || t_last(KR_TRSYNC_STATE)->v[1] == 1);
    t_run(52000);
    m = t_last(KR_TRSYNC_STATE);
    CHECK(m && m->v[1] == 0 && m->v[2] == 1);
    CMD(52001, "query_ldc1612_home_state", L(2));
    m = t_last(KR_LDC_HOME_STATE);
    CHECK(m && m->v[1] == 0 && m->v[2] >= 50000 && m->v[2] < 51500);
    CHECK(t_last(KR_TRSYNC_STATE)->v[3] == m->v[2]);  /* (triggered once the look's reads were done) */
    (void)near;
    /* homing off; the sensor stops; a device that does not answer stops the chip */
    CMD(52002, "ldc1612_setup_home", L(2), L(0), L(0), L(0), L(0), L(0));
    CMD(52003, "query_ldc1612", L(2), L(0));
    CHECK(!T.k->shutdown);
    CMD(52004, "i2c_set_sw_bus", L(1), L(21), L(20), L(5), L(0x2b));
    t_cmd_data(52005, "i2c_write", wrong, 3, 1, 2, L(1), L(3));
    CHECK(T.k->shutdown && strstr(T.k->error, "NACK"));
}

int main(void)
{
    test_numbers();
    test_basics();
    test_line();
    test_kalico();
    test_steppers();
    test_both_edge_names();
    test_late_and_full();
    test_outputs();
    test_inputs();
    test_buses();
    test_no_model();
    test_probe();
    test_probe_adc();
    test_prtouch3();
    test_c5();
    test_ldc1612();
    printf("%d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
