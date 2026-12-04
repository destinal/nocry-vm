/*
 * Ingenic X2000E (and X2600): the parts of the chip every program touches.
 *
 *   CPM   clocks, power and reset
 *   TCU   the watchdog
 *   INTC  interrupt controller, one set of masks per core
 *   CCU   core control: reset of the cores, their mailboxes, which core takes which interrupt
 *   OST   the 64-bit system timer and one event timer per core
 *   GPIO  ports A to E and the shadow port (X2600: a shadow in every port)
 *   DDR   memory controller and PHY: enough for the memory set-up of a boot loader to end
 *
 * Register layouts are those the Linux drivers of Ingenic's kernel and the U-Boot SPL use.
 * Everything else in the chip's address range reads back what was written (0 at first);
 * "-d unimp" logs those accesses.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "system/runstate.h"
#include "hw/core/cpu.h"
#include "x2000.h"
#include "../misc/scribbler_sound.h"

/* ---- registers of devices that have no model ---- */

static uint64_t other_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    hwaddr reg = (0x10000000 + addr) & ~3;
    uint32_t v = GPOINTER_TO_UINT(g_hash_table_lookup(s->other, GUINT_TO_POINTER(reg)));

    qemu_log_mask(LOG_UNIMP, "x2000: read  %08" HWADDR_PRIx " -> %08x\n", reg, v);
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void other_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;
    hwaddr reg = (0x10000000 + addr) & ~3;
    uint32_t v = GPOINTER_TO_UINT(g_hash_table_lookup(s->other, GUINT_TO_POINTER(reg)));

    v = deposit64(v, (addr & 3) * 8, size * 8, val);
    qemu_log_mask(LOG_UNIMP, "x2000: write %08" HWADDR_PRIx " = %08x\n", reg, v);
    g_hash_table_insert(s->other, GUINT_TO_POINTER(reg), GUINT_TO_POINTER(v));
    if (reg == s->soc->efuse && (v & 3)) {
        /*
         * The efuse's control register (X2000E 0x13540000, X2600 0x13480000): a read (RDEN, bit 0)
         * or a write (WREN, bit 1) is done at once - RD_DONE / WR_DONE in its state register (+8); the data registers
         * read what was last written to them (0: a blank efuse). The CFS-C line's Linux 5.10
         * reads the SOCINFO segment in setup_arch and waits for RD_DONE; from the blank
         * efuse it concludes "invalid soc id 0", "SOC: UNKNOWN", and goes on.
         */
        uint32_t st = GPOINTER_TO_UINT(g_hash_table_lookup(s->other, GUINT_TO_POINTER(s->soc->efuse + 8)));
        g_hash_table_insert(s->other, GUINT_TO_POINTER(s->soc->efuse + 8), GUINT_TO_POINTER(st | (v & 3)));
    }
}

static const MemoryRegionOps other_ops = {
    .read = other_read, .write = other_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- CPM ---- */

#define CPM_LCR     0x04
#define CPM_RSR     0x08
#define CPM_CPAPCR  0x10
#define CPM_CPMPCR  0x14
#define CPM_CPEPCR  0x18
#define CPM_SLPC    0xcc    /* "software boot select": survives a reset */
#define CPM_CPCSR   0xd4

static uint64_t cpm_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    uint32_t v = s->cpm[addr >> 2];

    switch (addr & ~3) {
    case CPM_CPAPCR: case CPM_CPMPCR: case CPM_CPEPCR:
        v = v & 1 ? v | 8 : v & ~8;         /* "on" follows "enable" at once */
        break;
    case CPM_LCR:                           /* power domains: status (bits 24-27) follows control (28-31) */
        v = (v & 0xf0ffffff) | ((v >> 4) & 0x0f000000);
        break;
    case CPM_CPCSR:
        v = (v & 0x0fffffff) | 0xf0000000;  /* every clock stable, no divider change under way */
        v &= ~7u;
        break;
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void cpm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;
    uint32_t old = s->cpm[addr >> 2];

    s->cpm[addr >> 2] = deposit64(s->cpm[addr >> 2], (addr & 3) * 8, size * 8, val);
    if (s->eth) {
        x2000_eth_cpm(s, addr & ~3, old, s->cpm[addr >> 2]);     /* the Ethernet trace */
    }
}

static const MemoryRegionOps cpm_ops = {
    .read = cpm_read, .write = cpm_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- watchdog (first registers of the TCU) ---- */

#define WDT_TDR     0x0
#define WDT_TCER    0x4
#define WDT_TCNT    0x8
#define WDT_TCSR    0xc

static unsigned wdt_hz(X2000State *s)
{
    uint32_t tcsr = s->tcu[WDT_TCSR >> 2];
    unsigned hz = tcsr & 2 ? 32768 : tcsr & 4 ? X2000_EXT_HZ : 100000000;   /* RTC, crystal, bus clock */

    return MAX(hz >> (2 * MIN((tcsr >> 3) & 7, 5)), 1);
}

static void wdt_rearm(X2000State *s)
{
    uint32_t tdr = s->tcu[WDT_TDR >> 2] & 0xffff, cnt = s->tcu[WDT_TCNT >> 2] & 0xffff;

    if (!(s->tcu[WDT_TCER >> 2] & 1)) {
        timer_del(s->wdt_timer);
        return;
    }
    s->wdt_since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    timer_mod(s->wdt_timer, s->wdt_since +
              muldiv64(tdr > cnt ? tdr - cnt : 1, NANOSECONDS_PER_SECOND, wdt_hz(s)));
}

static void wdt_expired(void *opaque)
{
    X2000State *s = opaque;

    s->reset_status = 2;                    /* watchdog reset */
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

/*
 * The TCU block also holds a free-running 64-bit counter of crystal ticks (enable: bit 15 of
 * the timer enable register).  Creality's boot-logo program keeps its time with it.
 */
#define TCU_TER     0x10    /* +4 sets bits, +8 clears bits */
#define TCU_CNT_LO  0x104
#define TCU_CNT_HI  0x108

static uint64_t tcu_counter(X2000State *s)
{
    if (!(s->tcu[TCU_TER >> 2] & 0x8000)) {
        return s->tcu_cnt;
    }
    return s->tcu_cnt + muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->tcu_since, X2000_EXT_HZ,
                                 NANOSECONDS_PER_SECOND);
}

static uint64_t tcu_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    uint32_t v = s->tcu[addr >> 2];

    switch (addr & ~3) {
    case WDT_TCNT:
        if (s->tcu[WDT_TCER >> 2] & 1) {
            v += muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->wdt_since, wdt_hz(s),
                          NANOSECONDS_PER_SECOND);
            v &= 0xffff;
        }
        break;
    case TCU_CNT_LO: v = tcu_counter(s); break;
    case TCU_CNT_HI: v = tcu_counter(s) >> 32; break;
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void tcu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;
    uint64_t cnt = tcu_counter(s);

    s->tcu_cnt = cnt;
    s->tcu_since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    switch (addr) {
    case TCU_TER + 4: s->tcu[TCU_TER >> 2] |= val; return;
    case TCU_TER + 8: s->tcu[TCU_TER >> 2] &= ~val; return;
    case TCU_CNT_LO: s->tcu_cnt = deposit64(cnt, 0, 32, val); return;
    case TCU_CNT_HI: s->tcu_cnt = deposit64(cnt, 32, 32, val); return;
    }
    s->tcu[addr >> 2] = deposit64(s->tcu[addr >> 2], (addr & 3) * 8, size * 8, val);
    if (addr < 0x10) {
        wdt_rearm(s);
    }
}

static const MemoryRegionOps tcu_ops = {
    .read = tcu_read, .write = tcu_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- real-time clock: seconds from the host, registers always ready to be written ---- */

#define RTC_RTCCR   0x00
#define RTC_RTCSR   0x04
#define RTC_WENR    0x3c

static uint64_t rtc_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    uint32_t v = s->rtc[addr >> 2];

    switch (addr & ~3) {
    case RTC_RTCCR: v |= 0x80; break;                           /* last write finished */
    case RTC_RTCSR: v += qemu_clock_get_ms(QEMU_CLOCK_HOST) / 1000; break;
    case RTC_WENR: v = v == 0xa55a ? 0x80000000 : 0; break;     /* writes enabled after the pattern */
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void rtc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;

    if ((addr & ~3) == RTC_RTCSR) {                             /* setting the time: keep the offset */
        s->rtc[addr >> 2] = (uint32_t)val - qemu_clock_get_ms(QEMU_CLOCK_HOST) / 1000;
        return;
    }
    s->rtc[addr >> 2] = deposit64(s->rtc[addr >> 2], (addr & 3) * 8, size * 8, val);
}

static const MemoryRegionOps rtc_ops = {
    .read = rtc_read, .write = rtc_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- interrupt lines of the cores: INTC, mailbox, timer ---- */

#define CCU_CSSR    0x020   /* which cores sleep */
#define CCU_CSRR    0x040   /* which cores are held in reset */
#define CCU_PIPR    0x100
#define CCU_PIMR    0x120   /* which cores take peripheral interrupts */
#define CCU_MIPR    0x140
#define CCU_MIMR    0x160   /* ... mailbox interrupts */
#define CCU_OIPR    0x180
#define CCU_OIMR    0x1a0   /* ... timer interrupts */
#define CCU_RER     0xf00   /* where a core starts when its reset is released */

static bool core_ost_pending(X2000State *s, int n)
{
    return s->core_ost[n].fr && !(s->core_ost[n].mr & 1);
}

void x2000_update_irq(X2000State *s)
{
    int n;

    for (n = 0; n < X2000_NCPU; n++) {
        CPUMIPSState *env = &s->cpu[n]->env;
        bool on = !s->in_reset[n];
        bool periph = (s->irq_raw[0] & ~s->irq_mask[n][0]) || (s->irq_raw[1] & ~s->irq_mask[n][1]);

        qemu_set_irq(env->irq[2], on && periph && (s->ccu[CCU_PIMR >> 2] >> n & 1));
        qemu_set_irq(env->irq[3], on && s->mailbox[n] && (s->ccu[CCU_MIMR >> 2] >> n & 1));
        qemu_set_irq(env->irq[4], on && core_ost_pending(s, n) && (s->ccu[CCU_OIMR >> 2] >> n & 1));
    }
}

static void x2000_set_irq(void *opaque, int irq, int level)
{
    X2000State *s = opaque;

    s->irq_raw[irq / 32] = deposit32(s->irq_raw[irq / 32], irq % 32, 1, !!level);
    x2000_update_irq(s);
}

/* One block of 0x100 per core; in it one group of registers per 32 interrupts. */
static uint64_t intc_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    unsigned n = (addr >> 8) % X2000_NCPU, g = (addr >> 5) & 7;

    if (g > 1) {
        return 0;
    }
    switch (addr & 0x1c) {
    case 0x00: return s->irq_raw[g];
    case 0x04: return s->irq_mask[n][g];
    case 0x10: return s->irq_raw[g] & ~s->irq_mask[n][g];
    }
    return 0;
}

static void intc_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;
    unsigned n = (addr >> 8) % X2000_NCPU, g = (addr >> 5) & 7;

    if (g > 1) {
        return;
    }
    switch (addr & 0x1c) {
    case 0x04: s->irq_mask[n][g] = val; break;
    case 0x08: s->irq_mask[n][g] |= val; break;
    case 0x0c: s->irq_mask[n][g] &= ~val; break;
    }
    x2000_update_irq(s);
}

static const MemoryRegionOps intc_ops = {
    .read = intc_read, .write = intc_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- CCU ---- */

static void core_set_reset(CPUState *cs, run_on_cpu_data data)
{
    X2000State *s = X2000_MACHINE(qdev_get_machine());
    bool start = data.host_int;

    cpu_reset(cs);
    if (start) {
        cpu_set_pc(cs, (int32_t)s->ccu[CCU_RER >> 2]);
        cs->halted = 0;
    } else {
        cs->halted = 1;
    }
    s->in_reset[cs->cpu_index] = !start;
    x2000_update_irq(s);
}

static uint64_t ccu_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    uint32_t v = 0;
    int n;

    if (addr >= 0x1000) {
        n = (addr - 0x1000) / 4;
        return n < X2000_NCPU ? s->mailbox[n] : 0;
    }
    switch (addr) {
    case CCU_CSSR:
        for (n = 0; n < X2000_NCPU; n++) {
            v |= (!s->in_reset[n] && CPU(s->cpu[n])->halted) << n;
        }
        return v;
    case CCU_PIPR:
        for (n = 0; n < X2000_NCPU; n++) {
            v |= ((s->irq_raw[0] & ~s->irq_mask[n][0]) || (s->irq_raw[1] & ~s->irq_mask[n][1])) << n;
        }
        return v;
    case CCU_MIPR:
        for (n = 0; n < X2000_NCPU; n++) {
            v |= !!s->mailbox[n] << n;
        }
        return v;
    case CCU_OIPR:
        for (n = 0; n < X2000_NCPU; n++) {
            v |= core_ost_pending(s, n) << n;
        }
        return v;
    }
    return s->ccu[addr >> 2];
}

static void ccu_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;
    uint32_t old;
    int n;

    if (addr >= 0x1000) {
        n = (addr - 0x1000) / 4;
        if (n < X2000_NCPU) {
            s->mailbox[n] = val;
            x2000_update_irq(s);
        }
        return;
    }
    old = s->ccu[addr >> 2];
    s->ccu[addr >> 2] = val;
    if (addr == CCU_CSRR) {
        for (n = 1; n < X2000_NCPU; n++) {      /* core 0 cannot be held */
            if ((old ^ val) >> n & 1) {
                async_run_on_cpu(CPU(s->cpu[n]), core_set_reset, RUN_ON_CPU_HOST_INT(!(val >> n & 1)));
            }
        }
    }
    x2000_update_irq(s);
}

static const MemoryRegionOps ccu_ops = {
    .read = ccu_read, .write = ccu_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- OST ---- */

static unsigned ost_hz(uint32_t ccr)
{
    return X2000_EXT_HZ >> (2 * (ccr & 3));     /* divide by 1, 4 or 16 */
}

static uint64_t ost_now(X2000State *s)
{
    if (!(s->ost_er & 1)) {
        return s->ost_cnt;
    }
    return s->ost_cnt + muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->ost_since,
                                 ost_hz(s->ost_ccr), NANOSECONDS_PER_SECOND);
}

static uint64_t ost_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    uint64_t now;

    switch (addr) {
    case 0x00: return s->ost_ccr;
    case 0x04: return s->ost_er;
    case 0x0c: return ost_now(s) >> 32;
    case 0x10:                                  /* low half; keeps the matching high half for 0x14 */
        now = ost_now(s);
        s->ost_latch = now >> 32;
        return (uint32_t)now;
    case 0x14: return s->ost_latch;
    }
    return 0;
}

static void ost_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;

    s->ost_cnt = ost_now(s);
    s->ost_since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    switch (addr) {
    case 0x00: s->ost_ccr = val; break;
    case 0x04: s->ost_er = val & 1; break;
    case 0x08: if (val & 1) { s->ost_cnt = 0; } break;
    }
}

static const MemoryRegionOps ost_ops = {
    .read = ost_read, .write = ost_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* A core's timer counts up from 0, raises its flag when it reaches the compare value and starts again. */
static uint64_t core_ost_now(X2000CoreOst *t)
{
    if (!(t->er & 1)) {
        return t->cnt;
    }
    return t->cnt + muldiv64(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - t->since, ost_hz(t->ccr),
                             NANOSECONDS_PER_SECOND);
}

static void core_ost_rearm(X2000CoreOst *t)
{
    uint64_t now = t->cnt, left;

    /*
     * While the flag waits to be taken nothing more is scheduled: with a compare value of a
     * few ticks (the kernel asks for events 1 us ahead) the timer would otherwise fire
     * a million times a second.  Writing the flag back to 0 arms it again.
     */
    if (!(t->er & 1) || t->fr) {
        timer_del(t->timer);
        return;
    }
    left = t->dfr > now ? t->dfr - now : 1;     /* already past the compare value: fire now */
    timer_mod(t->timer, t->since + muldiv64(MAX(left, 1), NANOSECONDS_PER_SECOND, ost_hz(t->ccr)));
}

static void core_ost_sync(X2000CoreOst *t)
{
    t->cnt = core_ost_now(t);
    t->since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void core_ost_expired(void *opaque)
{
    X2000CoreOst *t = opaque;

    t->fr = 1;
    t->cnt = 0;
    t->since = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    core_ost_rearm(t);
    x2000_update_irq(t->s);
}

static uint64_t core_ost_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    X2000CoreOst *t = &s->core_ost[(addr >> 8) % X2000_NCPU];

    switch (addr & 0xff) {
    case 0x00: return t->ccr;
    case 0x04: return t->er;
    case 0x0c: return t->fr;
    case 0x10: return t->mr;
    case 0x14: return t->dfr;
    case 0x18: return (uint32_t)core_ost_now(t);
    }
    return 0;
}

static void core_ost_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;
    X2000CoreOst *t = &s->core_ost[(addr >> 8) % X2000_NCPU];

    core_ost_sync(t);
    switch (addr & 0xff) {
    case 0x00: t->ccr = val; break;
    case 0x04: t->er = val & 1; break;
    case 0x08: if (val & 1) { t->cnt = 0; } break;
    case 0x0c: t->fr = val & 1; break;
    case 0x10: t->mr = val & 1; break;
    case 0x14: t->dfr = val; break;
    }
    core_ost_rearm(t);
    x2000_update_irq(s);
}

static const MemoryRegionOps core_ost_ops = {
    .read = core_ost_read, .write = core_ost_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- GPIO ---- */

#define GPIO_PIN    0x00
#define GPIO_INT    0x10
#define GPIO_MSK    0x20
#define GPIO_PAT1   0x30
#define GPIO_PAT0   0x40
#define GPIO_FLG    0x50
#define GPIO_Z      0x700   /* X2000E shadow port: its four registers are copied to a port in one step */
#define GPIO_ZLOAD  0x7f0
#define GPIO_PSHADOW 0x800  /* X2600: each port's own shadow of the four (set +4, clear +8), */
#define GPIO_PLOAD  0x8f0   /* ... copied to the port by writing 1 here (pinctrl-ingenic.h, PxINTSS..PxGLD) */

static void gpio_update(X2000State *s, int p)
{
    X2000Gpio *g = &s->gpio[p];
    /* a pin is an output when it is a plain GPIO (no interrupt, no device function) with direction "out" */
    uint32_t out = ~g->intr & g->mask & ~g->pat1;
    uint32_t level = (out & g->pat0) | (~out & g->in);
    uint32_t changed = level ^ g->level, was = g->level;
    int buzzer = X2000_MACHINE_GET_CLASS(s)->buzzer_gpio;
    uint32_t irq_pins = g->intr, rise = changed & level, fall = changed & ~level;
    int i;

    g->level = level;
    /* interrupt pins: pat1 = 0 level, 1 edge; pat0 = 1 high or rising */
    g->flag |= irq_pins & ~g->pat1 & ~(level ^ g->pat0);
    g->flag |= irq_pins & g->pat1 & ((g->pat0 & rise) | (~g->pat0 & fall));
    for (i = 0; changed & out; i++) {
        if (changed & out & (1u << i)) {
            qemu_set_irq(s->gpio_out[p * 32 + i], level >> i & 1);
            changed &= ~(1u << i);
        }
    }
    qemu_set_irq(s->irq[X2000_IRQ_GPIO0 - p], !!(g->flag & ~g->mask));
    /*
     * The Nebula Pad's buzzer (the Ender-3 V3 KE, the CR-10 SE): on a pin that the screen's
     * programs switch with /usr/bin/beep.  It sounds by itself while the pin is high; at which
     * pitch is not known - TONE_ACTIVE_HZ is taken.  Told to the launcher, which plays it
     * (../misc/scribbler_sound.h).
     */
    if (buzzer && buzzer / 32 == p && (was ^ level) & out & (1u << buzzer % 32)) {
        sound_log("buzzer", g_get_real_time(), qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL), level >> buzzer % 32 & 1 ? TONE_ACTIVE_HZ : 0, 100);
    }
    if (s->eth) {
        x2000_eth_gpio(s, p);           /* the Ethernet PHY's lines, and the trace */
    }
}

static void x2000_gpio_set(void *opaque, int n, int level)
{
    X2000State *s = opaque;

    s->gpio[n / 32].in = deposit32(s->gpio[n / 32].in, n % 32, 1, !!level);
    gpio_update(s, n / 32);
}

/* the shadow registers' load: only the bits written since the last load are applied, the port's other pins keep theirs */
static void gpio_load(X2000State *s, unsigned p, const uint32_t *shadow, uint32_t *set)
{
    uint32_t *dst[4] = { &s->gpio[p].intr, &s->gpio[p].mask, &s->gpio[p].pat1, &s->gpio[p].pat0 };
    int i;

    for (i = 0; i < 4; i++) {
        *dst[i] = (*dst[i] & ~set[i]) | (shadow[i] & set[i]);
        set[i] = 0;
    }
    gpio_update(s, p);
}

static uint32_t *gpio_reg(X2000State *s, hwaddr addr)
{
    unsigned p = addr / s->soc->gpio_port, r = (addr % s->soc->gpio_port) & ~0xf;
    X2000Gpio *g;

    if (!s->soc->gpio_port_shadow && addr >= GPIO_Z) {
        r = addr & 0xf0;
        return r >= GPIO_INT && r <= GPIO_PAT0 ? &s->gpio_shadow[(r - GPIO_INT) >> 4] : NULL;
    }
    if (p >= X2000_NGPIO) {
        return NULL;
    }
    g = &s->gpio[p];
    if (s->soc->gpio_port_shadow && r >= GPIO_PSHADOW + GPIO_INT && r <= GPIO_PSHADOW + GPIO_PAT0) {
        return &g->shadow[(r - GPIO_PSHADOW - GPIO_INT) >> 4];
    }
    switch (r) {
    case GPIO_PIN: return NULL;
    case GPIO_INT: return &g->intr;
    case GPIO_MSK: return &g->mask;
    case GPIO_PAT1: return &g->pat1;
    case GPIO_PAT0: return &g->pat0;
    case GPIO_FLG: return &g->flag;
    }
    return r < sizeof(g->other) ? &g->other[r >> 2] : NULL;
}

static uint64_t gpio_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000State *s = opaque;
    uint32_t *reg = gpio_reg(s, addr);
    unsigned p = addr / s->soc->gpio_port;

    if (p < X2000_NGPIO && ((addr % s->soc->gpio_port) & ~0xf) == GPIO_PIN) {
        return s->gpio[p].level;
    }
    return reg ? *reg : 0;
}

static void gpio_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000State *s = opaque;
    uint32_t *reg = gpio_reg(s, addr);
    unsigned p = addr / s->soc->gpio_port;
    X2000Gpio *g = p < X2000_NGPIO ? &s->gpio[p] : NULL;

    if (!s->soc->gpio_port_shadow && addr == GPIO_ZLOAD) {
        /* the shadow port changes function and direction of pins in one step */
        if ((val & 7) < X2000_NGPIO) {
            gpio_load(s, val & 7, s->gpio_shadow, s->gpio_shadow_set);
        }
        memset(s->gpio_shadow_set, 0, sizeof(s->gpio_shadow_set));
        return;
    }
    if (s->soc->gpio_port_shadow && g && addr % s->soc->gpio_port == GPIO_PLOAD) {
        if (val & 1) {
            gpio_load(s, p, g->shadow, g->shadow_set);
        }
        return;
    }
    if (!reg) {
        return;
    }
    switch (addr & 0xc) {
    case 0x0: *reg = val; break;
    case 0x4: *reg |= val; break;
    case 0x8: *reg &= ~val; break;
    }
    if (reg >= s->gpio_shadow && reg < s->gpio_shadow + 4) {
        s->gpio_shadow_set[reg - s->gpio_shadow] |= addr & 0xc ? val : 0xffffffff;
    } else if (g && reg >= g->shadow && reg < g->shadow + 4) {
        g->shadow_set[reg - g->shadow] |= addr & 0xc ? val : 0xffffffff;
    } else if (g) {
        gpio_update(s, p);
    }
}

static const MemoryRegionOps gpio_ops = {
    .read = gpio_read, .write = gpio_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/* ---- memory controller and PHY: the answers a boot loader polls for ---- */

static uint64_t ddr_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t *page = opaque;
    X2000State *s = X2000_MACHINE(qdev_get_machine());
    uint32_t v = page[(addr & 0xfff) >> 2];

    if (page == s->ddr[2]) {                    /* controller */
        if ((addr & ~3) == 0x018) {
            v &= ~1u;                           /* command done */
        }
    } else if (page == s->ddr[1]) {             /* PHY, second page (the first is page 0x13010000) */
        switch (addr & 0xffc) {
        case 0x0c8: v |= 8; break;              /* PLL locked */
        case 0x0cc: v = 3; break;               /* calibration done */
        }
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void ddr_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    uint32_t *page = opaque;
    hwaddr r = (addr & 0xfff) >> 2;

    page[r] = deposit64(page[r], (addr & 3) * 8, size * 8, val);
}

static const MemoryRegionOps ddr_ops = {
    .read = ddr_read, .write = ddr_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* The third PHY page (0x13012000): its PLL reports "locked" */
static uint64_t ddr_pll_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t *page = opaque;
    uint32_t v = page[addr >> 2];

    if ((addr & ~3) == 0x004) {
        v |= 1;
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static const MemoryRegionOps ddr_pll_ops = {
    .read = ddr_pll_read, .write = ddr_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* ---- PWM (the X2600's; on the X2000E the block keeps the catch-all) ---- */

/*
 * The X2600's PWM block (0x13610000, "ingenic,x2600-pwm" in the Creator 5's device tree), as
 * Ingenic's driver for it uses it (soc_pwm.ko, the SDK's module_driver/soc/x2600_510/pwm/pwm.c:
 * the registers below are the ones its code writes and reads).  16 channels:
 *   0x00 ENS   1s written: those channels start        0x04 ENC   1s written: those channels stop
 *   0x08 EN    the channels running                   0x10 UPT   1s written: those channels take
 *                                                                the waveform last written to WCFG
 *   0x14 BUSY  channels still taking one (never here) 0x24, 0x28 a bit a channel: its output levels
 *   0x40 + 4n  CCFG: bits 15:0 the channel's divider less one (cmd_pwm's "prescale")
 *   0x80 + 4n  WCFG: bits 31:16 the ticks the output is high in each period, 15:0 the ticks low
 * Its clock is the CPM's PWM clock (register 0x6c: bits 31:30 the source - 0 APLL, 1 MPLL, 2
 * EPLL - and bits 7:0 a divider less one; seen in the emulated kernel's clock tree): the driver
 * asks for 500 MHz and gets APLL / 3, 384 MHz from the 1152 MHz APLL the printer's SPL sets
 * (x2600.c) - the 64 MHz at prescale 6 that OpenCreator's beeper measured.  The DMA mode (0x100
 * and up: a channel fed waveforms by DMA) is not modelled; those registers read back.
 *
 * The buzzer on a channel (the class's buzzer_pwm; the Creator 5's is channel 13 on PC12, "pc12"
 * to FlashForge's cmd_pwm) is told to the launcher (../misc/scribbler_sound.h) in one of two ways:
 * - a carrier that can be heard (20 Hz to 20 kHz: a beep, OpenCreator's BEEP / C5_BUZZER) is a
 *   tone of its frequency and duty, a line a change;
 * - a carrier above hearing whose duty keeps changing is a DAC (OpenCreator's C5_MIDI: its
 *   chelper/c5_buzzer.c writes a duty 16000 times a second at a 64 kHz carrier): its output's mean
 *   level, as 16000 samples a second, a line for every 20 ms of them.  The samples begin with a
 *   change of level and end after 20 ms without one, so a channel standing still costs nothing;
 *   a single change with none after it (the beeper setting the channel up between notes at a
 *   50 MHz carrier) is a step, not told.
 * Machine time throughout: a level's share of a sample is how long it lasted in the machine.
 */
#define PWM_NCH         16
#define PWM_RATE        16000
#define PWM_SLOT_NS     (NANOSECONDS_PER_SECOND / PWM_RATE)
#define PWM_BLOCK       320             /* samples a line: 20 ms */
#define PWM_DAC_HZ      20000           /* a carrier at least this fast is not heard: its duty is the sound */
#define CPM_PWMCDR      0x6c

typedef struct X2000Pwm {
    X2000State *s;
    uint32_t regs[0x400 / 4];           /* as written (CCFG, WCFG, the levels, the DMA's) */
    uint32_t en;                        /* the channels running */
    uint32_t live[PWM_NCH];             /* the waveform each makes: WCFG as it was at its UPT or its start */
    int ch;                             /* the buzzer's channel; -1: none */
    int hz, duty;                       /* what was last told of it as a tone */
    bool dac, first;                    /* samples being made; ... the first block of them */
    bool debug;                         /* SCRIBBLER_PWM_DEBUG: the writes on stderr */
    double level;                       /* the output's mean level now, 0 to 1 */
    int64_t at;                         /* machine ns the samples are made up to */
    int64_t t0;                         /* ... the block's first sample's start */
    int64_t changed;                    /* when the level last changed */
    double acc;                         /* level x ns in the sample under way */
    int n;                              /* samples in the block */
    uint8_t buf[PWM_BLOCK];
    QEMUTimer *timer;
} X2000Pwm;

/* the block's clock, Hz (0: its source PLL is off) */
static double pwm_clock_hz(X2000State *s)
{
    uint32_t cdr = s->cpm[CPM_PWMCDR >> 2], src = cdr >> 30;
    uint32_t pll = src < 3 ? s->cpm[(CPM_CPAPCR + 4 * src) >> 2] : 0;
    unsigned m = pll >> 20 & 0xfff, n = pll >> 14 & 0x3f, od1 = pll >> 11 & 7, od0 = pll >> 8 & 7;

    if (!(pll & 1) || !m || !n || !od1 || !od0) {
        return 0;
    }
    return (double)X2000_EXT_HZ * m / n / od1 / od0 / ((cdr & 0xff) + 1);
}

static void pwm_flush(X2000Pwm *p)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    sound_log_pcm("buzzer", g_get_real_time() - (now - p->t0) / 1000, p->t0, PWM_RATE, p->buf, p->n);
    p->n = 0;
}

/* the samples up to machine time t, at the level there has been since the last call */
static void pwm_advance(X2000Pwm *p, int64_t t)
{
    while (p->dac && p->at < t) {
        int64_t end = p->t0 + (int64_t)(p->n + 1) * PWM_SLOT_NS, upto = MIN(t, end);

        p->acc += p->level * (upto - p->at);
        p->at = upto;
        if (upto < end) {
            break;
        }
        p->buf[p->n++] = (uint8_t)(MIN(MAX(p->acc / PWM_SLOT_NS, 0.0), 1.0) * 255 + 0.5);
        p->acc = 0;
        if (p->n == PWM_BLOCK) {
            int64_t began = p->t0;
            /* one change of level and nothing after it (the beeper's set-up between notes): a step, not told */
            bool step = p->first && p->changed <= began;

            if (step) {
                p->n = 0;
            } else {
                pwm_flush(p);
            }
            p->first = false;
            p->t0 = end;
            if (p->changed < began || step) {
                p->dac = false;             /* a whole block at one level: silence from here */
            }
        }
    }
}

static void pwm_tick(void *opaque)
{
    X2000Pwm *p = opaque;

    pwm_advance(p, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    if (p->dac) {
        timer_mod(p->timer, p->t0 + PWM_BLOCK * PWM_SLOT_NS);
    }
}

/* what the buzzer's channel does now: a tone, a DAC's level, or nothing */
static void pwm_buzzer(X2000Pwm *p)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int ch = p->ch, hz = 0, duty = 0;
    uint32_t high = p->live[ch] >> 16, whole = high + (p->live[ch] & 0xffff);
    bool on = p->en >> ch & 1;
    double carrier = on && whole ? pwm_clock_hz(p->s) / ((p->regs[(0x40 + 4 * ch) >> 2] & 0xffff) + 1) / whole : 0;
    double level = on && whole ? (double)high / whole : 0;

    if (carrier >= 20 && carrier < PWM_DAC_HZ && high && high < whole) {
        hz = (int)(carrier + 0.5);
        duty = (int)(high * 100.0 / whole + 0.5);
    }
    if (hz != p->hz || duty != p->duty) {
        p->hz = hz;
        p->duty = duty;
        sound_log("buzzer", g_get_real_time(), now, hz, duty);
    }
    if (level == p->level) {
        return;
    }
    pwm_advance(p, now);
    if (!p->dac && carrier >= PWM_DAC_HZ) {
        p->dac = p->first = true;           /* samples from this change on */
        p->t0 = p->at = now;
        p->n = 0;
        p->acc = 0;
        timer_mod(p->timer, p->t0 + PWM_BLOCK * PWM_SLOT_NS);
    }
    p->level = level;
    p->changed = now;
}

static uint64_t pwm_read(void *opaque, hwaddr addr, unsigned size)
{
    X2000Pwm *p = opaque;
    hwaddr reg = addr & ~3;
    uint32_t v;

    switch (reg) {
    case 0x00: case 0x04: case 0x08:
        v = p->en;
        break;
    case 0x10: case 0x14:
        v = 0;                              /* a new waveform is taken at once */
        break;
    default:
        v = reg < sizeof(p->regs) ? p->regs[reg >> 2] : 0;
    }
    return extract64(v, (addr & 3) * 8, size * 8);
}

static void pwm_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    X2000Pwm *p = opaque;
    hwaddr reg = addr & ~3;
    uint32_t v = deposit32(reg < sizeof(p->regs) ? p->regs[reg >> 2] : 0, (addr & 3) * 8, size * 8, val), mask = 0;
    int n;

    if (p->debug) {
        fprintf(stderr, "pwm: %03x = %08x\n", (unsigned)reg, v);
    }
    switch (reg) {
    case 0x00:                              /* ENS: started channels take their waveform */
        mask = v & 0xffff & ~p->en;
        p->en |= v & 0xffff;
        break;
    case 0x04:
        p->en &= ~v;
        break;
    case 0x10:
        mask = v & 0xffff;
        break;
    default:
        if (reg < sizeof(p->regs)) {
            p->regs[reg >> 2] = v;
        }
    }
    for (n = 0; mask >> n; n++) {
        if (mask >> n & 1) {
            p->live[n] = p->regs[(0x80 + 4 * n) >> 2];
        }
    }
    if (p->ch >= 0 && (reg <= 0x10 || reg == 0x40 + 4 * (hwaddr)p->ch)) {
        pwm_buzzer(p);
    }
}

static const MemoryRegionOps pwm_ops = {
    .read = pwm_read, .write = pwm_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void pwm_reset(X2000Pwm *p)
{
    memset(p->regs, 0, sizeof(p->regs));
    memset(p->live, 0, sizeof(p->live));
    p->en = 0;
    if (p->ch >= 0) {
        pwm_buzzer(p);                      /* silent, said so if it sounded */
    }
}

static void pwm_init(X2000State *s, MemoryRegion *sysmem)
{
    static MemoryRegion mr;
    X2000Pwm *p = g_new0(X2000Pwm, 1);

    p->s = s;
    p->ch = X2000_MACHINE_GET_CLASS(s)->buzzer_pwm - 1;
    p->debug = g_getenv("SCRIBBLER_PWM_DEBUG") != NULL;
    p->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pwm_tick, p);
    s->pwm = p;
    memory_region_init_io(&mr, OBJECT(s), &pwm_ops, p, "x2000.pwm", 0x1000);
    memory_region_add_subregion(sysmem, s->soc->pwm, &mr);
}

/* ---- */

void x2000_soc_reset(X2000State *s)
{
    uint32_t slpc = s->cpm[CPM_SLPC >> 2];
    int n;

    memset(s->cpm, 0, sizeof(s->cpm));
    s->cpm[CPM_RSR >> 2] = s->reset_status;
    s->reset_status = 1;                        /* unless told otherwise, the next one is a power-on */
    if (s->cpm[CPM_RSR >> 2] != 1) {
        s->cpm[CPM_SLPC >> 2] = slpc;
    }
    memset(s->tcu, 0, sizeof(s->tcu));
    s->tcu_cnt = 0;
    s->rtc[RTC_RTCCR >> 2] = 1;                 /* enabled; the time itself survives a reset */
    s->rtc[RTC_WENR >> 2] = 0;
    timer_del(s->wdt_timer);
    memset(s->irq_mask, 0xff, sizeof(s->irq_mask));
    memset(s->ccu, 0, sizeof(s->ccu));
    s->ccu[CCU_CSRR >> 2] = 0xfffe;
    s->ccu[CCU_RER >> 2] = 0xbfc00000;
    s->ccu[CCU_PIMR >> 2] = s->ccu[CCU_OIMR >> 2] = 1;
    memset(s->mailbox, 0, sizeof(s->mailbox));
    s->ost_ccr = s->ost_er = s->ost_latch = 0;
    s->ost_cnt = 0;
    for (n = 0; n < X2000_NCPU; n++) {
        X2000CoreOst *t = &s->core_ost[n];

        s->in_reset[n] = n > 0;
        t->ccr = t->er = t->fr = t->mr = t->dfr = 0;
        t->cnt = 0;
        timer_del(t->timer);
    }
    for (n = 0; n < X2000_NGPIO; n++) {
        uint32_t in = s->gpio[n].in;

        memset(&s->gpio[n], 0, sizeof(s->gpio[n]));
        s->gpio[n].in = s->gpio[n].level = in;
        s->gpio[n].mask = 0xffffffff;           /* every pin an input */
        s->gpio[n].pat1 = 0xffffffff;
    }
    memset(s->gpio_shadow, 0, sizeof(s->gpio_shadow));
    memset(s->gpio_shadow_set, 0, sizeof(s->gpio_shadow_set));
    x2000_dpu_reset(s);
    x2000_vpu_reset(s);
    memset(s->ddr, 0, sizeof(s->ddr));
    if (s->pwm) {
        pwm_reset(s->pwm);
    }
    g_hash_table_remove_all(s->other);
    x2000_update_irq(s);
}

static void io_region(X2000State *s, MemoryRegion *sysmem, MemoryRegion *mr, const MemoryRegionOps *ops,
                      void *opaque, const char *name, hwaddr base, hwaddr size)
{
    memory_region_init_io(mr, OBJECT(s), ops, opaque, name, size);
    memory_region_add_subregion(sysmem, base, mr);
}

void x2000_soc_init(X2000State *s, MemoryRegion *sysmem)
{
    static MemoryRegion ddr_pll;
    int n;

    s->other = g_hash_table_new(NULL, NULL);
    s->reset_status = 1;
    memory_region_init_io(&s->io_other, OBJECT(s), &other_ops, s, "x2000.other", 0x04000000);
    memory_region_add_subregion_overlap(sysmem, 0x10000000, &s->io_other, -1);

    io_region(s, sysmem, &s->io_cpm, &cpm_ops, s, "x2000.cpm", X2000_CPM, 0x1000);
    io_region(s, sysmem, &s->io_tcu, &tcu_ops, s, "x2000.tcu", s->soc->tcu, 0x1000);
    io_region(s, sysmem, &s->io_rtc, &rtc_ops, s, "x2000.rtc", 0x10003000, 0x100);
    io_region(s, sysmem, &s->io_intc, &intc_ops, s, "x2000.intc", X2000_INTC, 0x100);
    io_region(s, sysmem, &s->io_core_intc, &intc_ops, s, "x2000.core-intc", X2000_CORE_INTC, 0x1000);
    io_region(s, sysmem, &s->io_ccu, &ccu_ops, s, "x2000.ccu", X2000_CCU, 0x2000);
    io_region(s, sysmem, &s->io_ost, &ost_ops, s, "x2000.ost", X2000_OST, 0x100);
    /*
     * The kernel's clock is this counter, three reads for every clock_gettime(): they are let
     * through without QEMU's big lock, which the other core and the window would otherwise
     * hold up.  A read racing a (rare) write of the timer's set-up may see either state.
     */
    memory_region_enable_lockless_io(&s->io_ost);
    io_region(s, sysmem, &s->io_core_ost, &core_ost_ops, s, "x2000.core-ost", X2000_CORE_OST, 0x1000);
    io_region(s, sysmem, &s->io_gpio, &gpio_ops, s, "x2000.gpio", s->soc->gpio,
              s->soc->gpio_port_shadow ? X2000_NGPIO * s->soc->gpio_port : 0x1000);
    io_region(s, sysmem, &s->io_ddr_phy, &ddr_ops, s->ddr[1], "x2000.ddr-phy", X2000_DDR_PHY + 0x1000, 0x1000);
    io_region(s, sysmem, &ddr_pll, &ddr_pll_ops, s->ddr[0], "x2000.ddr-pll", X2000_DDR_PHY + 0x2000, 0x1000);
    io_region(s, sysmem, &s->io_ddrc, &ddr_ops, s->ddr[2], "x2000.ddrc", X2000_DDRC, 0x1000);

    x2000_dpu_init(s, sysmem);
    x2000_vpu_init(s, sysmem);
    if (s->soc->pwm) {
        pwm_init(s, sysmem);
    }

    qdev_init_gpio_in_named_with_opaque(DEVICE(s->cpu[0]), x2000_set_irq, s, "x2000-irq", X2000_NIRQ);
    qdev_init_gpio_in_named_with_opaque(DEVICE(s->cpu[0]), x2000_gpio_set, s, "x2000-gpio", X2000_NGPIO * 32);
    for (n = 0; n < X2000_NIRQ; n++) {
        s->irq[n] = qdev_get_gpio_in_named(DEVICE(s->cpu[0]), "x2000-irq", n);
    }
    for (n = 0; n < X2000_NGPIO * 32; n++) {
        s->gpio_in[n] = qdev_get_gpio_in_named(DEVICE(s->cpu[0]), "x2000-gpio", n);
    }
    s->wdt_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, wdt_expired, s);
    for (n = 0; n < X2000_NCPU; n++) {
        s->core_ost[n].s = s;
        s->core_ost[n].cpu = n;
        s->core_ost[n].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, core_ost_expired, &s->core_ost[n]);
    }
}
