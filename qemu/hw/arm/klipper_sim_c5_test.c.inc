/*
 * The Creator 5's chips (klipper_sim_c5.c.inc) in the engine's stand-alone test: a made-up
 * dictionary given the Creator 5 builds' constants and pins, a made-up coil.
 * Included by klipper_sim_test.c.inc.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

static struct {
    double hz;                          /* what the coil swings at */
    int tmc_reads, tmc_writes;
    int pwm_pin;
    uint32_t pwm_value, pwm_max;
    uint64_t pwm_at;
    uint8_t lis_fill;                   /* the accelerometer's queue: measurements */
    int lis_reads;
} TC;

static double tc_count_hz(void *o, int pin)
{
    return pin == 12 || pin == 0 ? TC.hz : 0;     /* (the eBoard's PA12, the levelBoard's PA0) */
}

static int tc_tmc_bus(void *o, int bus, const uint8_t *msg, int len, uint8_t answer[8])
{
    static const uint8_t a[8] = { 0x05, 0xff, 0x6f, 0, 0, 0, 0x21, 0x9e };

    if (len == 8) {
        TC.tmc_writes++;
        return 0;
    }
    TC.tmc_reads++;
    memcpy(answer, a, 8);
    return 8;
}

static void tc_pwm(void *o, int pin, uint32_t cycle, uint32_t value, uint32_t max)
{
    TC.pwm_pin = pin;
    TC.pwm_value = value;
    TC.pwm_max = max;
    TC.pwm_at = T.k ? T.k->now : 0;
}

static bool tc_peek(void *o, uint32_t addr, int size, uint32_t *value)
{
    *value = addr == 0x1ff0f7c0 ? 819 : addr == 0x1ff0f7c2 ? 671 : 0;
    return addr >> 24 == 0x1f;
}

/* the LIS2DW: its queue's fill at 0x2f; measurements of six bytes 1..6 from 0x28 */
static bool tc_spi(void *o, int cs, const uint8_t *out, uint8_t *in, int len)
{
    int i;

    if (cs != 4) {
        return false;
    }
    in[0] = 0;
    if (out[0] == (0x2f | 0x80)) {
        in[1] = TC.lis_fill;
    } else if (out[0] == (0x28 | 0x80)) {
        for (i = 1; i < len; i++) {
            in[i] = 1 + (i - 1) % 6;
        }
        TC.lis_fill -= (len - 1) / 6;
        TC.lis_reads++;
    }
    return true;
}

/* a chip of the made-up dictionary with `config` among its constants (",\"C5_...\":1") and pins PD0 and PG0 too */
static void tc_new(const char *config, const char *mcu)
{
    static const uint8_t blob[100] = { 1, 2, 3 };
    KsHw hw = { NULL, t_send, t_wake_at, t_pin_out, t_pin_input, t_pin_in, t_adc, t_tmc, tc_spi, t_gauge, t_leds, t_restart, t_say,
                tc_count_hz, tc_tmc_bus, tc_pwm, tc_peek };
    char *d = t_dictionary(false), *e = malloc(strlen(d) + 512), *more;
    const char *at = strstr(d, "\"MCU\":\"made-up\""), *pins = strstr(d, "\"ADC_TEMPERATURE\":254");
    int added;

    /* the dictionary with the MCU's name and the constants put in, and two more pins */
    sprintf(e, "%.*s\"MCU\":\"%s\"%s,\"PWM_MAX\":256%.*s\"PD0\":48,\"PG0\":96,%s", (int)(at - d), d, mcu, config,
            (int)(pins - (at + strlen("\"MCU\":\"made-up\""))), at + strlen("\"MCU\":\"made-up\""), pins);
    memset(&T, 0, sizeof(T));
    memset(T.pin, -1, sizeof(T.pin));
    more = ks_dict_augment(e, strlen(e), "eboard", &added);
    T.k = ksim_new(&hw, "eboard", more ? more : e, strlen(more ? more : e), blob, sizeof(blob), 16);
    CHECK(T.k != NULL);
    ksim_restart(T.k, 0);
    free(d);
    free(e);
    free(more);
}

/* the end switch on the firmware's own pin, as Klipper asks it */
static int tc_pin_now(uint64_t now)
{
    CMD(now, "endstop_query_state", L(0));
    return (int)t_last(KR_ENDSTOP_STATE)->v[3];
}

static void test_c5_eboard(void)
{
    TMsg *m;

    TC.hz = 200000;                     /* a 1 MHz chip: 500 swings are 2500 ticks (the real one: 36000 of 144 MHz) */
    tc_new(",\"C5_EBOARD_TMC_UART\":1", "n32g455ccl7");
    CHECK(T.k->c5_kind == KC5_EBOARD && T.k->c5 && T.k->c5->own_pin == 96 && T.k->c5->coil_pin == 12 && T.k->pwm_max == 256);
    t_configure(4);
    CMD(110, "config_endstop", L(0), L(96), L(1));
    CMD(111, "config_trsync", L(1));
    CMD(112, "set_trigger_threshold", L(-20));
    CHECK(t_last(KR_TRIGGER_THRESHOLD) && t_last(KR_TRIGGER_THRESHOLD)->v[0] == -20);
    CMD(120, "finalize_config", L(1));
    /* no counts yet: the pin reads low ("triggered" to the [probe]'s ^!) */
    CHECK(tc_pin_now(1000) == 0);
    t_run(20000);
    CHECK(tc_pin_now(20001) == 1);
    /* calibrated after the ring stood still 2 s: the baseline is the sample */
    t_run(3000000);
    CHECK(T.k->c5->baseline == 2500 && T.k->c5->watching && T.k->c5->threshold == -20);
    CMD(3000001, "get_basic_param", L(0));
    m = t_last(KR_PARAM_VALUE);
    CHECK(m && m->v[0] == 2500 && m->v[1] == 0);
    /* the plate comes nearer: the coil faster, 50 ticks less - low at the fifth sample (the smoothing) */
    TC.hz = 200000 * 2500.0 / 2450;
    /* (the count under way when it changed is the old one: the new ones end at 3004951, 3007401, ...) */
    CHECK(tc_pin_now(3012301) == 1);
    CHECK(tc_pin_now(3014761) == 0);
    CMD(3014762, "remove_peel", L(0));
    m = t_last(KR_PEEL_DATA);
    CHECK(m && m->v[0] == -50);
    /* the baseline is the sample now: high again */
    t_run(3040000);
    CHECK(tc_pin_now(3040001) == 1);
    /* homing on it: armed low until three samples, then a drop triggers the trsync */
    CMD(3100000, "trsync_start", L(1), L(3100000), L(0), L(4));
    CMD(3100001, "endstop_home", L(0), L(3110000), L(100), L(4), L(100), L(0), L(1), L(1));
    CHECK(tc_pin_now(3100002) == 0);
    t_run(3120000);
    CHECK(tc_pin_now(3120001) == 1 && !t_last(KR_TRSYNC_STATE));
    TC.hz = 200000 * 2500.0 / 2425;
    t_run(3140000);
    m = t_last(KR_TRSYNC_STATE);
    CHECK(m && m->v[1] == 0 && m->v[2] == 1);
    /* the coil stops: no samples for 5 ms - low */
    TC.hz = 0;
    t_run(3160000);
    CHECK(tc_pin_now(3160001) == 0);
    /* the trigger threshold is refused beyond 200 */
    CMD(3160002, "set_trigger_threshold", L(-201));
    CHECK(T.k->shutdown && !strcmp(T.k->error, "Invalid trigger threshold"));
}

static void test_c5_levelboard(void)
{
    TMsg *m;

    TC.hz = 20040;                      /* 501 swings: 25000 ticks */
    tc_new("", "n32g430f8s7");
    CHECK(T.k->c5_kind == KC5_LEVELBOARD && T.k->c5->own_pin == 48 && T.k->c5->coil_pin == 0);
    t_configure(2);
    CMD(110, "config_endstop", L(0), L(48), L(1));
    CMD(111, "config_trsync", L(1));
    CMD(120, "finalize_config", L(1));
    /* high from the start; the first samples are far from the baseline of 0: low; calibrated: high again */
    CHECK(tc_pin_now(121) == 1);
    t_run(400000);
    CHECK(tc_pin_now(400001) == 0);
    t_run(4000000);
    CHECK(tc_pin_now(4000001) == 1 && !T.k->c5->calibrating && T.k->c5->baseline >= 24999 && T.k->c5->baseline <= 25001);
    CHECK(T.k->c5->threshold == 20);
    /* a change either way: slower too */
    TC.hz = 20040 * 25000.0 / 25040;
    t_run(4400000);
    CHECK(tc_pin_now(4400001) == 0);
    /* homing off sets it high; get_basic_param: the baseline and the change, then calibration anew */
    CMD(4400002, "endstop_home", L(0), L(0), L(0), L(0), L(0), L(0), L(0), L(0));
    CHECK(tc_pin_now(4400003) == 1);
    CMD(4400004, "get_basic_param", L(0));
    m = t_last(KR_PARAM_VALUE);
    CHECK(m && m->v[0] >= 24999 && m->v[0] <= 25001 && m->v[1] >= 39 && m->v[1] <= 41 && T.k->c5->calibrating);
    t_run(8000000);
    CHECK(tc_pin_now(8000001) == 1 && !T.k->c5->calibrating && T.k->c5->baseline >= 25039 && T.k->c5->baseline <= 25041);
    CMD(8000002, "endstop_recover_state", L(0));
    CHECK(T.k->c5->calibrating && !T.k->shutdown);
}

static void test_c5_mainboard(void)
{
    TMsg *m;

    tc_new(",\"C5_MAINBOARD_STEP_BOTH_EDGE\":1", "gd32h737vgt6");
    CHECK(T.k->c5_kind == KC5_MAINBOARD && T.k->step_pulse && !T.k->c5);
    t_configure(3);
    /* the virtual step pin: every step a whole pulse, two edges, left low */
    CMD(110, "config_stepper", L(0), L(20), L(21), L(-1), L(60));
    CMD(111, "config_mclib", L(1), L(0), L(1700), L(2600), L(172900));
    CMD(112, "mclib_set_current", L(1), L(1800), L(1500));
    CMD(113, "mclib_config_microstep", L(1), L(1), L(4));
    CMD(114, "mclib_set_resonance_damp", L(1), L(1), L(12), L(3436), L(3275));
    CMD(120, "finalize_config", L(1));
    CHECK(!T.k->shutdown && T.k->oid[1]->u.mclib.run_ma == 1800);
    T.edges[20] = 0;
    CMD(200, "reset_step_clock", L(0), L(0));
    CMD(201, "set_next_step_dir", L(0), L(1));
    CMD(202, "queue_step", L(0), L(1000), L(10), L(0));
    t_run(20000);
    CMD(20001, "stepper_get_position", L(0));
    CHECK(t_last(KR_STEPPER_POSITION)->v[1] == 10 && T.edges[20] == 20 && T.pin[20] == 0);
    CMD(20002, "mclib_query_status", L(1));
    m = t_last(KR_MCLIB_STATUS);
    CHECK(m && m->v[0] == 1 && m->v[1] == 0 && m->v[2] == 0);
    CMD(20003, "mclib_query_timing", L(1));
    CHECK(t_last(KR_MCLIB_TIMING) && t_last(KR_MCLIB_TIMING_RUN) && t_last(KR_MCLIB_QUALITY));
    CMD(20004, "debug_read", L(1), L(0x1ff0f7c0));
    CHECK(t_last(KR_DEBUG_RESULT)->v[0] == 819);
    CMD(20005, "debug_read", L(1), L(0x1ff0f7c2));
    CHECK(t_last(KR_DEBUG_RESULT)->v[0] == 671);
    /* a fourth motor is not the mainboard's */
    tc_new(",\"C5_MAINBOARD_STEP_BOTH_EDGE\":1", "gd32h737vgt6");
    t_configure(1);
    CMD(110, "config_mclib", L(0), L(3), L(1700), L(2600), L(172900));
    CHECK(T.k->shutdown && !strcmp(T.k->error, "Unsupported mainBoardGD motor"));
}

static void test_c5_eboard_parts(void)
{
    static const uint8_t read6f[] = { 0x05, 0x00, 0x6f, 0x8f }, write[8] = { 0x05, 0x00, 0x80, 0, 0, 0, 0xd0, 0x78 };
    TMsg *m;

    TC.hz = 200000;
    tc_new(",\"C5_EBOARD_TMC_UART\":1", "n32g455ccl7");
    t_configure(4);
    CMD(110, "config_spi", L(0), L(4), L(0));
    CMD(111, "config_lis2dw", L(1), L(0), L(0), L(0));
    CMD(112, "config_pwm_out", L(2), L(16), L(7200), L(64), L(0), L(0));
    CHECK(TC.pwm_pin == 16 && TC.pwm_value == 64 && TC.pwm_max == 256);
    CMD(120, "finalize_config", L(1));
    /* the drivers' wire: a read answered with its echo and the driver's 8 bytes; a write with nothing */
    t_cmd_data(1000, "c5_tmc_uart_send", read6f, 4, 1, 3, L(0), L(4), L(8));
    m = t_last(KR_C5_TMC);
    CHECK(m && m->dlen == 12 && !memcmp(m->data, read6f, 4) && m->data[4] == 0x05 && m->data[6] == 0x6f && TC.tmc_reads == 1);
    t_cmd_data(1001, "c5_tmc_uart_send", write, 8, 1, 3, L(0), L(8), L(0));
    CHECK(t_last(KR_C5_TMC)->dlen == 0 && TC.tmc_writes == 1);
    t_cmd_data(1002, "c5_tmc_uart_send", read6f, 4, 1, 3, L(1), L(4), L(8));
    CHECK(t_last(KR_C5_TMC)->dlen == 0 && TC.tmc_reads == 1);
    /* the lock's current: a PWM value at its clock */
    CMD(2000, "queue_pwm_out", L(2), L(5000), L(32));
    CHECK(TC.pwm_value == 64);
    t_run(6000);
    CHECK(TC.pwm_value == 32 && TC.pwm_at == 5000);
    /* the accelerometer: 10 waiting - one block of 8; then 2 left, under a block */
    TC.lis_fill = 10;
    CMD(10000, "query_lis2dw", L(1), L(1000));
    t_run(11500);
    m = t_last(KR_BULK_DATA);
    CHECK(m && m->dlen == 48 && m->data[0] == 1 && m->data[47] == 6 && TC.lis_reads == 1 && TC.lis_fill == 2);
    CMD(11501, "query_lis2dw_status", L(1));
    m = t_last(KR_BULK_STATUS);
    CHECK(m && m->v[3] == 1 && m->v[4] == 12);
    TC.lis_fill = 16;
    t_run(14000);
    CHECK(TC.lis_reads == 3 && t_count(KR_BULK_DATA) == 3);
    CMD(14001, "query_lis2dw", L(1), L(0));
    /* the flow calibration: the counter stops (the pin reads low) and starts again */
    t_run(500000);
    CMD(500002, "pa_action", L(11), L(0));
    CMD(500003, "get_emcu_pa_value");
    CHECK(t_last(KR_PA_VALUE) && t_last(KR_PA_VALUE)->v[0] == 0 && !T.k->c5->counting);
    CMD(500004, "pa_action", L(0), L(0));
    CHECK(T.k->c5->counting && !T.k->shutdown);
}

static void test_c5(void)
{
    test_c5_eboard();
    test_c5_levelboard();
    test_c5_mainboard();
    test_c5_eboard_parts();
}
