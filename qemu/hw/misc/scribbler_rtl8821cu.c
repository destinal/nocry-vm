/*
 * A Realtek RTL8821CU Wi-Fi module on USB (the FlashForge Creator 5's), and the air around it.
 *
 * Not a radio.  The chip is modelled at the level its Linux driver talks to it: Realtek's
 * out-of-tree 8821cu driver (the printer's 8821cu.ko, v5.15.9.5, whose "halmac" layer does the
 * chip's bring-up; the public v5.12.0.4 source behaves the same where it was compared).
 *
 *   USB            vendor 0bda, one interface of class ff; endpoint 4 in (bulk: received frames
 *                  and the firmware's messages), 5, 6, 7 out (bulk: frames to send, the
 *                  firmware's commands and its image); the registers through control requests
 *                  0x05 (wValue = register, read 0xc0 / write 0x40, 1 to 254 bytes)
 *   registers      0x0000-0xffff are bytes that read as written, but for the few the driver
 *                  waits on or that do something (reg_read, reg_written): power, the efuse
 *                  behind 0x30, the firmware's start in 0x80, the reserved-page "valid" flag in
 *                  0x204, the copy engine behind 0x1200, the radio's registers (written through
 *                  0xc90, read at 0x2800 + 4 x register), the key memory behind 0x670, the
 *                  calibration engine (0x1b00) and the channel measurements (0x994): done at
 *                  once; the transmit buffer's reserved pages and command queue readable
 *                  through the window 0x8000 (page in 0x140), as the driver reads them back
 *   firmware       stored nowhere and never run.  The driver sends it as packets for the
 *                  "beacon" queue and has the copy engine move them; the check sums are
 *                  "right", and on the processor's release 0x80 says "running" (0xc078)
 *   frames         to the chip: a 48-byte description, then an 802.11 frame or a command
 *                  packet (queue 0x13); from it: 24 bytes of description, 32 of signal report,
 *                  the frame (and four bytes of check sum), or a firmware message (bit 28 of the
 *                  description's third word): "sent" for frames that ask for it, "done" for
 *                  commands that ask for it (the calibration the driver leaves to the firmware)
 *
 * The chip is a "soft MAC" one, like the RTL8189FS (../arm/t113_rtl8189fs.c, whose air this
 * shares in form): the driver itself asks who is there, authenticates, associates and wraps
 * network packets into 802.11 data frames.  So this file is also the air: on the channel the
 * radio is tuned to, the access points of scribbler_wifi_ap.c ("scribbler" with a password and
 * "scribbler-open", open) send their beacons and answer; after joining, packets go to and from
 * the network backend (-netdev, given with netdev=).
 *
 * What a real chip answers where the driver does not care is not known (the efuse's content,
 * the "hidden report", most reset values): such places say "inferred".
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "hw/usb/usb.h"
#include "hw/usb/desc.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "net/net.h"
#include "qom/object.h"
#include "scribbler_wifi_ap.h"

#define TYPE_RTL8821CU  "rtl8821cu"
OBJECT_DECLARE_SIMPLE_TYPE(Rtl8821cu, RTL8821CU)

#define EP_IN           4
#define TX_DESC         48
#define RX_DESC         24
#define RX_PHY_STATUS   32
#define RX_QUEUE_MAX    64
#define TX_BUF_MAX      (64 * 1024)

/* registers that do more than store */
enum {
    R_SYS_FUNC_EN = 0x02, R_APS_FSMCO = 0x04, R_SYS_EEPROM = 0x0a, R_EFUSE_CTRL = 0x30,
    R_WL_BT_PWR = 0x68, R_MCUFW_CTRL = 0x80, R_SYS_CFG1 = 0xf0, R_SYS_STATUS1 = 0xf4, R_SYS_CFG2 = 0xfc,
    R_CR = 0x100, R_PKTBUF_DBG = 0x140, R_C2HEVT = 0x1a0, R_HMETFR = 0x1cc, R_FIFOPAGE_CTRL2 = 0x204,
    R_AUTO_LLT = 0x208, R_TXDMA_STATUS = 0x210, R_FIFOPAGE_INFO = 0x230, R_H2C_HEAD = 0x244, R_H2C_TAIL = 0x248,
    R_FWFF_CTRL = 0x29c, R_FWFF_PKT_INFO = 0x2a0, R_TXPKT_EMPTY = 0x41a, R_COEX_IQK = 0x49c, R_TSF = 0x560,
    R_CAM_CMD = 0x670, R_CAM_WRITE = 0x674, R_CAM_READ = 0x678, R_CCX_START = 0x994, R_RF_WRITE = 0xc90,
    R_CLM_DONE = 0xfa6, R_NHM_DONE = 0xfb6, R_H2C_PKT_READ = 0x10d0, R_H2C_PKT_WRITE = 0x10d4,
    R_FW_DBG7 = 0x10fc, R_DDMA_CTRL = 0x1208, R_LTECOEX_CTRL = 0x1700, R_IQK_CMD = 0x1b00, R_IQK_RESULT = 0x1b08,
    R_RF_READ = 0x2800, R_PKTBUF_WINDOW = 0x8000,
};

/* the descriptions' queues */
enum { QSEL_BEACON = 0x10, QSEL_HIGH = 0x11, QSEL_MGMT = 0x12, QSEL_H2C = 0x13 };

typedef struct Rtl8821cu {
    USBDevice dev;
    NICState *nic;
    NICConf conf;
    int debug;                      /* SCRIBBLER_WIFI_DEBUG: 1 frames and events, 2 register writes too, 3 reads too */

    /* the chip */
    uint8_t reg[0x10000];
    uint32_t rf[0x100];
    uint32_t cam[0x200];            /* the key memory: 64 entries of 8 words */
    uint8_t efuse[512];             /* physical: headers and words */
    unsigned fw_bytes;              /* of the firmware being loaded */
    unsigned rsvd_bytes;            /* other reserved-page packets */
    uint32_t fw_pc;                 /* the firmware's "program counter", as the driver may look at it */
    uint8_t c2h_seq;
    uint8_t ccx_done;               /* channel measurements finished: bit 0 CLM, bit 1 NHM */
    uint8_t txff[64 * 1024];        /* the transmit buffer: reserved pages and the command queue, as the driver reads them back */
    uint32_t h2c_at;                /* where the next command packet goes in it */

    /* USB */
    GQueue rxq;                     /* GByteArray: transfers that wait for the system */
    USBPacket *held;                /* a read of endpoint 4 waiting for one */
    uint8_t *txbuf;                 /* a transfer to an out endpoint, while it comes in packets */
    size_t txlen;

    /* the air */
    uint8_t channel;
    QEMUTimer *beacon_timer, *eapol_timer;
    uint16_t seq;                   /* of the frames the access points send */
    const ScribblerAP *ap;          /* the network joined */
    bool joined;
    uint8_t sta[6];
    ScribblerAPLink link;
} Rtl8821cu;

#define DPRINT(w, ...) do { if ((w)->debug) { fprintf(stderr, "rtl8821cu: " __VA_ARGS__); } } while (0)
#define DPRINT2(w, ...) do { if ((w)->debug > 1) { fprintf(stderr, "rtl8821cu: " __VA_ARGS__); } } while (0)
#define DPRINT3(w, ...) do { if ((w)->debug > 2) { fprintf(stderr, "rtl8821cu: " __VA_ARGS__); } } while (0)

/* ---- to the system ---- */

static bool chip_receives(Rtl8821cu *w)
{
    return (w->reg[R_CR] & 0xc0) == 0xc0 && w->reg[R_CR] != 0xea;     /* the MAC's two directions switched on */
}

static void rx_drop_all(Rtl8821cu *w)
{
    GByteArray *t;

    while ((t = g_queue_pop_head(&w->rxq))) {
        g_byte_array_unref(t);
    }
}

/* the waiting read of endpoint 4 takes what waits first, whole */
static void rx_deliver(Rtl8821cu *w)
{
    USBPacket *p = w->held;
    GByteArray *t;

    if (!p || !(t = g_queue_pop_head(&w->rxq))) {
        return;
    }
    w->held = NULL;
    usb_packet_copy(p, t->data, MIN(t->len, p->iov.size));
    p->status = USB_RET_SUCCESS;
    g_byte_array_unref(t);
    usb_packet_complete(&w->dev, p);
    if (g_queue_get_length(&w->rxq) == RX_QUEUE_MAX * 3 / 4 - 1) {
        qemu_flush_queued_packets(qemu_get_queue(w->nic));
    }
}

static void rx_queue(Rtl8821cu *w, GByteArray *t)
{
    if (g_queue_get_length(&w->rxq) >= RX_QUEUE_MAX) {
        g_byte_array_unref(t);                  /* nobody reads: the chip's buffer is full */
        return;
    }
    g_queue_push_tail(&w->rxq, t);
    rx_deliver(w);
}

/*
 * A frame from the air, as the chip hands it on: description, signal report, the frame, four
 * bytes of check sum (the driver has the chip append it and takes four bytes off).  Sent as
 * at 6 Mbit/s (rate 4), so that the signal report is the OFDM one: its byte 1 is the level
 * + 110 dBm.  SECURITY: the cipher the chip decrypted with.
 */
static void rx_frame(Rtl8821cu *w, uint8_t *frame, size_t len, unsigned security, int rssi)
{
    GByteArray *t = g_byte_array_sized_new(RX_DESC + RX_PHY_STATUS + len + 4);
    uint8_t d[RX_DESC + RX_PHY_STATUS] = { 0 }, *phy = d + RX_DESC;
    uint16_t seq = w->seq++ & 0xfff;

    stw_le_p(frame + 22, seq << 4);
    /* length; signal report of 4 x 8 bytes, present; cipher.  Bit 27 ("not decrypted") stays 0 */
    stl_le_p(d, (len + 4) | 4 << 16 | security << 20 | 1 << 26);
    stl_le_p(d + 8, seq);
    stl_le_p(d + 12, 4);                        /* the rate: OFDM 6 Mbit/s; one frame in this transfer (inferred) */
    stl_le_p(d + 20, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL));
    phy[0] = 1;                                 /* report page 1: an OFDM frame's */
    phy[1] = CLAMP(rssi + 110, 0, 127);         /* path A's level */
    phy[6] = w->channel;
    phy[13] = 0x50;                             /* signal over noise, path A (inferred) */
    g_byte_array_append(t, d, sizeof(d));
    g_byte_array_append(t, frame, len);
    g_byte_array_append(t, (const uint8_t *)"\0\0\0\0", 4);
    DPRINT(w, "<- frame %02x%02x, %zu bytes, seq %u\n", frame[1], frame[0], len, seq);
    rx_queue(w, t);
}

/* a message of the firmware: ID 0xff, sequence, SUB, length, and the rest of 16 bytes */
static void rx_c2h(Rtl8821cu *w, uint8_t sub, const uint8_t *data, size_t len)
{
    GByteArray *t = g_byte_array_sized_new(RX_DESC + 16);
    uint8_t d[RX_DESC + 16] = { 0 };

    len = MIN(len, 12);
    stl_le_p(d, 16);
    stl_le_p(d + 8, 1 << 28);                   /* not a frame: a message of the firmware */
    d[RX_DESC] = 0xff;
    d[RX_DESC + 1] = w->c2h_seq++;
    d[RX_DESC + 2] = sub;
    d[RX_DESC + 3] = len;
    memcpy(d + RX_DESC + 4, data, len);
    g_byte_array_append(t, d, sizeof(d));
    rx_queue(w, t);
}

/*
 * The firmware's word that a frame went out and was acknowledged, for a frame that asked to
 * hear it: sub-message 0x0f; the driver reads bits 31:30 of its third word (0: sent).
 */
static void rx_tx_report(Rtl8821cu *w, uint8_t macid)
{
    uint8_t r[12] = { 0 };

    r[0] = macid;                               /* (the driver does not look at it; inferred) */
    DPRINT(w, "<- report: sent\n");
    rx_c2h(w, 0x0f, r, sizeof(r));
}

/* ---- the air ---- */

static void air_leave(Rtl8821cu *w)
{
    if (w->joined) {
        DPRINT(w, "left %s\n", w->ap->ssid);
    }
    w->joined = false;
    w->link.state = 0;
    timer_del(w->eapol_timer);
}

/* the access point's part of the key agreement goes out as data frames, not encrypted */
static void air_eapol_out(void *opaque, const uint8_t *eapol, size_t len)
{
    Rtl8821cu *w = opaque;
    g_autofree uint8_t *eth = g_malloc(14 + len), *f = g_malloc(14 + len + SCRIBBLER_AP_DATA_ROOM);
    size_t n;

    memcpy(eth, w->sta, 6);
    memcpy(eth + 6, w->ap->bssid, 6);
    eth[12] = 0x88; eth[13] = 0x8e;
    memcpy(eth + 14, eapol, len);
    n = scribbler_ap_data_frame(&w->link, eth, 14 + len, false, false, f);
    rx_frame(w, f, n, 0, w->ap->rssi);
}

static void air_eapol_start(void *opaque)
{
    Rtl8821cu *w = opaque;

    if (w->joined) {
        scribbler_ap_link_start(&w->link, w->ap, w->sta, air_eapol_out, w);
    }
}

static void air_beacons(void *opaque)
{
    Rtl8821cu *w = opaque;
    int i;

    if (!chip_receives(w)) {
        return;                                 /* started again when the MAC is switched on */
    }
    for (i = 0; i < SCRIBBLER_AP_COUNT; i++) {
        const ScribblerAP *ap = scribbler_ap(i);
        uint8_t f[SCRIBBLER_AP_MGMT_MAX];

        /* everything on the channel is handed on; the driver sorts out what is not for it */
        if (ap->channel == w->channel && g_queue_get_length(&w->rxq) < RX_QUEUE_MAX / 4) {
            rx_frame(w, f, scribbler_ap_beacon(ap, f), 0, ap->rssi);
        }
    }
    timer_mod(w->beacon_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 102400);
}

static void air_tuned(Rtl8821cu *w, uint8_t channel)
{
    if (channel != w->channel) {
        DPRINT2(w, "channel %u\n", channel);
        w->channel = channel;
        /* whoever is there is heard a moment after arriving */
        if (chip_receives(w)) {
            timer_mod(w->beacon_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 3000);
        }
    }
}

/* an 802.11 frame the chip was given to send; ENCRYPT: and to encrypt before */
static void air_sent(Rtl8821cu *w, const uint8_t *f, size_t len, bool encrypt)
{
    uint8_t out[SCRIBBLER_AP_MGMT_MAX];
    const ScribblerAP *ap;
    int i;

    if (len < 24) {
        return;
    }
    DPRINT(w, "-> frame %02x%02x, %zu bytes%s\n", f[1], f[0], len, encrypt ? ", for the chip to encrypt" : "");
    switch (f[0] & 0xfc) {
    case 0x40:                                  /* "who is there?": to all, or to one network by name */
        for (i = 0; i < SCRIBBLER_AP_COUNT; i++) {
            const uint8_t *e = f + 24;

            ap = scribbler_ap(i);
            while (e + 2 <= f + len && e[0] != 0) {
                e += 2 + e[1];
            }
            if (ap->channel != w->channel || e + 2 > f + len || e + 2 + e[1] > f + len ||
                (e[1] && (e[1] != strlen(ap->ssid) || memcmp(e + 2, ap->ssid, e[1])))) {
                continue;
            }
            if ((f[4] & 1) || !memcmp(f + 4, ap->bssid, 6)) {
                rx_frame(w, out, scribbler_ap_probe_response(ap, f + 10, out), 0, ap->rssi);
            }
        }
        return;
    case 0xb0:                                  /* authentication: the first frame of an open one is answered "yes" */
        ap = scribbler_ap_by_bssid(f + 4);
        if (ap && ap->channel == w->channel && len >= 30 && lduw_le_p(f + 26) == 1) {
            uint16_t alg = lduw_le_p(f + 24);

            /* 13: "that way of authenticating is not done here" */
            rx_frame(w, out, scribbler_ap_auth_response(ap, f + 10, alg, alg ? 13 : 0, out), 0, ap->rssi);
        }
        return;
    case 0x00:                                  /* association, and association anew */
    case 0x20:
        ap = scribbler_ap_by_bssid(f + 4);
        if (!ap || ap->channel != w->channel) {
            return;
        }
        air_leave(w);
        w->ap = ap;
        w->joined = true;
        memcpy(w->sta, f + 10, 6);
        DPRINT(w, "joined %s\n", ap->ssid);
        rx_frame(w, out, scribbler_ap_assoc_response(ap, f + 10, (f[0] & 0xfc) == 0x20, 0, out), 0, ap->rssi);
        if (ap->password) {
            /* the access point opens the key agreement, a moment after it has said yes */
            timer_mod(w->eapol_timer, qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL) + 30);
        } else {
            scribbler_ap_link_start(&w->link, ap, w->sta, air_eapol_out, w);
            qemu_flush_queued_packets(qemu_get_queue(w->nic));
        }
        return;
    case 0xa0:                                  /* the client leaves */
    case 0xc0:
        if (w->joined && !memcmp(f + 4, w->ap->bssid, 6)) {
            air_leave(w);
        }
        return;
    }
    if ((f[0] & 0x0c) == 0x08 && w->joined && !memcmp(f + 10, w->sta, 6)) {
        /*
         * Data.  A protected frame that the chip was not asked to encrypt was encrypted by
         * the driver: what the access point receives, to be decrypted.  One it was asked to
         * encrypt has its payload in clear and no check sum yet: taken as it is.
         */
        g_autofree uint8_t *eth = g_malloc(len);
        size_t n = scribbler_ap_data_to_eth(&w->link, f, len, !encrypt, eth);

        if (!n) {
            if ((f[0] & 0x4c) == 0x08) {
                DPRINT(w, "a data frame that is not understood%s\n", f[1] & 0x40 ? " (protected)" : "");
            }
            return;
        }
        if ((f[1] & 0x40) && !encrypt) {
            DPRINT(w, "encrypted by the driver: decrypted, its check sum is right\n");
        }
        if (eth[12] == 0x88 && eth[13] == 0x8e) {
            int r = scribbler_ap_eapol(&w->link, eth + 14, n - 14);

            DPRINT(w, "key agreement: %d\n", r);
            if (r < 0) {
                /* as an access point does: "the 4-way handshake timed out", and the client is out */
                rx_frame(w, out, scribbler_ap_deauth(w->ap, w->sta, 15, out), 0, w->ap->rssi);
                air_leave(w);
            } else if (r > 0) {
                qemu_flush_queued_packets(qemu_get_queue(w->nic));
            }
            return;
        }
        if (w->link.state != 3 || (w->ap->password && !(f[1] & 0x40))) {
            return;                             /* the access point lets nothing through before the keys are agreed */
        }
        qemu_send_packet(qemu_get_queue(w->nic), eth, n);
    }
}

/* a command packet for the firmware (queue 0x13): none wants more than to be taken (so far) */
static void h2c_sent(Rtl8821cu *w, const uint8_t *c, size_t len)
{
    /* into the command queue of the transmit buffer (0x244 its start, 0x248 its end), where the firmware reads it */
    uint32_t head = ldl_le_p(w->reg + R_H2C_HEAD) & 0x3ffff, tail = ldl_le_p(w->reg + R_H2C_TAIL) & 0x3ffff;

    if (w->h2c_at < head || w->h2c_at + len > tail) {
        w->h2c_at = head;
    }
    if (w->h2c_at + len <= sizeof(w->txff)) {
        memcpy(w->txff + w->h2c_at, c, len);
        w->h2c_at += len;
    }
    if (len >= 8 && (c[0] & 0x80) && c[1] == 0xff) {
        /*
         * A command that asks to hear it was done (bit 7 of its first byte; command 0xff with a
         * sub-command in bytes 2-3, its sequence number in bytes 6-7): the firmware's answer,
         * sub-message 1 - return code 0 ("done"), the command, the sub-command, the sequence
         * number.  So for the calibration the driver leaves to the firmware (sub-command 0x0e),
         * whose results are not modelled: the driver keeps its own.
         */
        uint8_t ack[8] = { 0, 0xff, c[2], c[3], c[6], c[7] };

        DPRINT(w, "<- done: command %02x%02x, number %u\n", c[3], c[2], lduw_le_p(c + 6));
        rx_c2h(w, 0x01, ack, sizeof(ack));
    }
    DPRINT(w, "-> command %02x %02x %02x %02x %02x %02x %02x %02x (%zu bytes)\n", c[0], len > 1 ? c[1] : 0,
           len > 2 ? c[2] : 0, len > 3 ? c[3] : 0, len > 4 ? c[4] : 0, len > 5 ? c[5] : 0, len > 6 ? c[6] : 0,
           len > 7 ? c[7] : 0, len);
}

/* what the system wrote to an out endpoint: descriptions and frames, each on a multiple of 8 */
static void tx_written(Rtl8821cu *w, const uint8_t *buf, size_t len)
{
    size_t at = 0;
    unsigned frames = 1, i;

    for (i = 0; i < frames && at + TX_DESC <= len; i++) {
        const uint8_t *d = buf + at;
        size_t at_pg;
        uint32_t d0 = ldl_le_p(d), d1 = ldl_le_p(d + 4), d2 = ldl_le_p(d + 8);
        size_t size = d0 & 0xffff, offset = ((d0 >> 16) & 0xff) + ((d1 >> 24) & 0x1f) * 8;
        unsigned queue = (d1 >> 8) & 0x1f, sec = (d1 >> 22) & 3;

        if (i == 0 && d[31]) {
            frames = d[31];                     /* the first says how many share the transfer */
        }
        if (queue == QSEL_H2C && offset == 0) {
            offset = TX_DESC;                   /* the driver leaves a command's offset 0: the description's size is meant */
        }
        if (offset < TX_DESC || at + offset + size > len || !size) {
            DPRINT(w, "-> a transfer of %zu bytes that is not understood at %zu\n", len, at);
            break;
        }
        DPRINT2(w, "-> description: %zu bytes, queue %02x, cipher %u%s\n", size, queue, sec, d2 & (1 << 19) ? ", report" : "");
        if (queue == QSEL_BEACON) {
            /*
             * Into the reserved pages: the firmware's image at each start (the copy engine
             * takes it on), or what the firmware is to send by itself later (null frames, a
             * probe response).  Kept nowhere; "it is in" (0x204 bit 15).
             */
            if (w->reg[R_MCUFW_CTRL] & 0x01) {
                w->fw_bytes += size;
            } else {
                w->rsvd_bytes += size;
                DPRINT(w, "-> %zu bytes for the reserved pages\n", size);
            }
            w->reg[R_FIFOPAGE_CTRL2 + 1] |= 0x80;
            /* at the page 0x204 names (128-byte pages), description and all, as the copy engine finds it */
            at_pg = (lduw_le_p(w->reg + R_FIFOPAGE_CTRL2) & 0xfff) * 128;
            if (at_pg + offset + size <= sizeof(w->txff)) {
                memcpy(w->txff + at_pg, d, offset + size);
            }
        } else if (queue == QSEL_H2C) {
            h2c_sent(w, d + offset, size);
        } else {
            air_sent(w, d + offset, size, sec != 0);
        }
        if (d2 & (1 << 19)) {
            rx_tx_report(w, d1 & 0x7f);
        }
        at = ROUND_UP(at + offset + size, 8);
    }
}

/* ---- network backend ---- */

static bool nic_can_receive(NetClientState *nc)
{
    Rtl8821cu *w = qemu_get_nic_opaque(nc);

    /* with no client the access point has nobody to send to: taken and dropped, not kept for later */
    return !w->joined || w->link.state != 3 || g_queue_get_length(&w->rxq) < RX_QUEUE_MAX * 3 / 4;
}

static ssize_t nic_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    Rtl8821cu *w = qemu_get_nic_opaque(nc);
    g_autofree uint8_t *f = NULL;
    bool protect;
    size_t n;

    if (!w->joined || w->link.state != 3 || size < 14 || size > 2000) {
        return size;
    }
    if (!(buf[0] & 1) && memcmp(buf, w->sta, 6)) {
        return size;                            /* for another station */
    }
    /*
     * On the network with a password: as the chip hands a frame on that it has decrypted -
     * payload in clear, the CCMP header before it and the check sum after it still there,
     * and "decrypted" in the description.
     */
    protect = w->ap->password != NULL;
    f = g_malloc(size + SCRIBBLER_AP_DATA_ROOM);
    n = scribbler_ap_data_frame(&w->link, buf, size, protect, true, f);
    /* cipher 4: AES, as the driver numbers them (inferred) */
    rx_frame(w, f, n, protect ? 4 : 0, w->ap->rssi);
    return size;
}

static NetClientInfo nic_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = nic_can_receive,
    .receive = nic_receive,
};

/* ---- the chip's registers ---- */

static void fw_started(Rtl8821cu *w)
{
    /*
     * The "hidden report" the driver asks for at its first start (0x1a0 = 0xfd before, 0x19
     * after, 13 bytes from 0x1a2): no maker's numbers; host interface 2 (a Wi-Fi-only USB
     * part: no Bluetooth to share the antenna with), every Wi-Fi function, 80 MHz, one
     * antenna, 802.11ac.  All inferred: what makes the driver set up a 1x1 802.11ac chip.
     */
    static const uint8_t hidden_report[13] = { 0, 0, 0, 0, 0x02, 0x0f, 0x07 | 1 << 5, 3 << 2, 0, 0, 0, 0, 0 };

    DPRINT(w, "firmware started (%u bytes loaded)\n", w->fw_bytes);
    w->fw_bytes = 0;
    stw_le_p(w->reg + R_MCUFW_CTRL, 0xc078);    /* checked, loaded, "initialised" */
    if (w->reg[R_C2HEVT] == 0xfd) {
        w->reg[R_C2HEVT] = 0x19;
        memcpy(w->reg + R_C2HEVT + 2, hidden_report, sizeof(hidden_report));
    }
}

static void mac_off(Rtl8821cu *w)
{
    /*
     * The MAC's power is taken away: what it held is gone (inferred - the driver writes
     * everything anew after each power-on).  The power control's own bytes stay; the MAC's
     * command register reads 0xea, which the driver takes for "off".
     */
    DPRINT(w, "MAC off\n");
    memset(w->reg + 0x100, 0, 0x1000 - 0x100);
    memset(w->reg + 0x1100, 0, sizeof(w->reg) - 0x1100);
    w->reg[R_CR] = 0xea;
    stw_le_p(w->reg + R_MCUFW_CTRL, 0);
    memset(w->rf, 0, sizeof(w->rf));
    w->channel = 0;
    w->ccx_done = 0;
    timer_del(w->beacon_timer);
    air_leave(w);
    rx_drop_all(w);
}

static void mac_on(Rtl8821cu *w)
{
    DPRINT(w, "MAC on\n");
    w->reg[R_CR] = 0;
    w->reg[R_SYS_STATUS1 + 1] |= 0x01;          /* "was off", which the driver clears */
    /* the radio's registers after power-on: read by the driver before it writes some (inferred) */
    w->rf[0x00] = 0x30000;
    w->rf[0x18] = 0x00c01;
}

static uint8_t reg_read(Rtl8821cu *w, unsigned r)
{
    uint8_t v = w->reg[r];

    switch (r) {
    case R_APS_FSMCO + 2:
        return v | 0x02;                        /* power is there */
    case R_SYS_EEPROM:
        return (v & ~0x30) | 0x20;              /* the efuse was loaded at power-on */
    case R_WL_BT_PWR ... R_WL_BT_PWR + 3:
        /* Wi-Fi's function switched on (bit 2), Bluetooth's not (bit 18): a Wi-Fi-only part (inferred) */
        return r == R_WL_BT_PWR ? v | 0x04 : r == R_WL_BT_PWR + 2 ? v & ~0x04 : v;
    case R_SYS_CFG1 ... R_SYS_CFG1 + 3:
        /*
         * What the chip is: bit 23 0 (not a test chip), 19:16 the silicon's maker (TSMC),
         * 15:12 the cut (B), 27 one path.  Of a real chip's other bits nothing is known.
         */
        return 0x00001000 >> (r - R_SYS_CFG1) * 8;
    case R_SYS_CFG2:
        return 0x09;                            /* the chip's number: 8821C */
    case R_HMETFR ... R_HMETFR + 3:
        return 0;                               /* the firmware has taken every command box */
    case R_AUTO_LLT:
        return v & ~0x01;                       /* the buffer's page list is made at once */
    case R_TXDMA_STATUS ... R_TXDMA_STATUS + 3:
        return 0;                               /* no transmit error, ever */
    case R_FWFF_PKT_INFO ... R_FWFF_PKT_INFO + 1:
        return w->reg[r - R_FWFF_PKT_INFO + R_FWFF_CTRL];  /* the firmware's queue: empty */
    case 0x286:
        return v | (v & 0x04 ? 0x02 : 0);       /* 0x284: bit 18 "stop receiving to the system", bit 17 "stopped" */
    case R_CLM_DONE:                            /* 0xfa4 bit 16: the channel-load measurement (CLM) is done */
        return v | (w->ccx_done & 1);
    case R_NHM_DONE:                            /* 0xfb4 bit 16: the noise histogram (NHM) is done */
        return v | (w->ccx_done >> 1 & 1);
    case R_COEX_IQK:
        /* bit 0: the firmware lets the driver calibrate (after its command 0x6d); bit 1: Bluetooth is not calibrating */
        return (v | 0x01) & ~0x02;
    case R_FIFOPAGE_INFO ... R_FIFOPAGE_INFO + 19:
        /*
         * Pages of the five transmit queues (0x230-0x240): given (bits 11:0) and free (27:16).
         * All of them free: nothing waits in the chip to be sent.
         */
        return (r & 3) >= 2 ? w->reg[r - 2] : v;
    case R_TXPKT_EMPTY:
        return 0xff;                            /* every transmit queue empty */
    case R_TXPKT_EMPTY + 1:
        return v | 0x07;
    case R_TSF ... R_TSF + 7:
        return qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) >> (r - R_TSF) * 8;    /* the chip's clock (inferred) */
    case 0x5f8 ... 0x5fa:
        return 0;                               /* nothing left in any queue */
    case R_CAM_CMD + 3:
        return v & 0x7f;                        /* the key memory is done at once */
    case R_H2C_PKT_READ ... R_H2C_PKT_WRITE + 3:
        return 0;                               /* the command queue: the firmware has read all there is */
    case R_FW_DBG7 ... R_FW_DBG7 + 3:
        if (r == R_FW_DBG7) {
            w->fw_pc += 4;                      /* it moves while the firmware runs */
        }
        return (w->reg[R_MCUFW_CTRL + 1] & 0x80 ? 0x00080000 + w->fw_pc : 0) >> (r - R_FW_DBG7) * 8;
    case R_DDMA_CTRL + 3:
        return v & 0x7f;                        /* the copy engine: done at once (bit 31) */
    case R_PKTBUF_WINDOW ... R_PKTBUF_WINDOW + 0xfff: {
        /* 4 KiB of one of the chip's buffers, chosen by 0x140: from 0x780 the transmit buffer's */
        unsigned pg = lduw_le_p(w->reg + R_PKTBUF_DBG) & 0xfff;

        return pg >= 0x780 && pg < 0x790 ? w->txff[(pg - 0x780) << 12 | (r - R_PKTBUF_WINDOW)] : 0;
    }
    case R_LTECOEX_CTRL + 3:
        return v | 0x20;                        /* the indirect access is ready */
    case R_RF_READ ... R_RF_READ + 0x3ff:
        return w->rf[(r - R_RF_READ) >> 2] >> (r & 3) * 8;
    }
    return v;
}

/* the register at R was written (already stored); OLD: what it held */
static void reg_written(Rtl8821cu *w, unsigned r, uint8_t old)
{
    uint8_t v = w->reg[r];
    uint32_t d;

    switch (r) {
    case R_APS_FSMCO + 1:
        w->reg[r] &= ~0x03;                     /* "switch the MAC on", "off": done at once */
        if (v & 0x02) {
            mac_off(w);
        } else if (v & 0x01) {
            mac_on(w);
        }
        break;
    case R_SYS_FUNC_EN + 1:
        if ((v & ~old & 0x04) && (w->reg[R_MCUFW_CTRL + 1] & 0x40)) {
            /* the chip's processor let go, with the firmware said to be loaded */
            fw_started(w);
        } else if (!(v & 0x04) && (old & 0x04)) {
            w->reg[R_MCUFW_CTRL + 1] &= ~0x80;  /* the processor held: the firmware stops */
        }
        break;
    case R_EFUSE_CTRL + 3:
        if (!(v & 0x80)) {
            /* read one byte of the efuse: its address in bits 17:8, done at once */
            unsigned a = (ldl_le_p(w->reg + R_EFUSE_CTRL) >> 8) & 0x3ff;

            w->reg[R_EFUSE_CTRL] = a < sizeof(w->efuse) ? w->efuse[a] : 0xff;
            w->reg[r] |= 0x80;
        }
        break;
    case R_CCX_START:
        /*
         * Bits 0, 1 start a measurement of how busy the channel is.  Done at once; "done"
         * stays when the driver takes the bit back, as it does before it looks.  The counts
         * stay 0: nobody else is on the air.
         */
        w->ccx_done |= v & ~old & 0x03;
        break;
    case R_H2C_HEAD + 3:
        w->h2c_at = ldl_le_p(w->reg + R_H2C_HEAD) & 0x3ffff;   /* the queue set up anew: from its start */
        break;
    case R_CR:
        if (chip_receives(w) && !timer_pending(w->beacon_timer)) {
            timer_mod(w->beacon_timer, qemu_clock_get_us(QEMU_CLOCK_VIRTUAL) + 3000);
        }
        break;
    case R_FIFOPAGE_CTRL2 + 1:
        /* bit 15, "what was written for the reserved pages is in": cleared by writing 1 */
        w->reg[r] = (v & 0x7f) | (old & ~v & 0x80);
        break;
    case R_DDMA_CTRL + 3:
        if (v & 0x80) {
            d = ldl_le_p(w->reg + R_DDMA_CTRL);
            DPRINT2(w, "copy engine: %u bytes from %08x to %08x\n", d & 0x3ffff,
                    ldl_le_p(w->reg + R_DDMA_CTRL - 8), ldl_le_p(w->reg + R_DDMA_CTRL - 4));
            w->reg[r] &= 0x3f;                  /* done, and its check sum is never "wrong" */
        }
        break;
    case R_CAM_CMD + 3:
        if (v & 0x80) {
            d = ldl_le_p(w->reg + R_CAM_CMD);
            if (d & (1 << 16)) {
                w->cam[d & 0x1ff] = ldl_le_p(w->reg + R_CAM_WRITE);
                DPRINT2(w, "key memory %03x = %08x\n", d & 0x1ff, w->cam[d & 0x1ff]);
            } else {
                stl_le_p(w->reg + R_CAM_READ, w->cam[d & 0x1ff]);
            }
        }
        break;
    case R_IQK_CMD + 3:
        d = ldl_le_p(w->reg + R_IQK_CMD);
        if (d & 1) {
            /*
             * The calibration engine started (bit 0; the command in the rest): done at once.
             * Its "done" is a word it leaves in the radio's register 8 - 0x1a3b5 for the
             * commands of kind 0xc, 0x12345 for the others - and "failed" bit 26 of 0x1b08,
             * which stays 0.  The results are left as the driver's tables have them.
             */
            w->rf[0x08] = ((d >> 8) & 0xf) == 0xc ? 0x1a3b5 : 0x12345;
            w->reg[R_IQK_RESULT + 3] &= ~0x04;
            DPRINT2(w, "calibration %08x: done\n", d);
        }
        break;
    case R_RF_WRITE + 3:
        d = ldl_le_p(w->reg + R_RF_WRITE);
        r = (d >> 20) & 0xff;
        w->rf[r] = d & 0xfffff;
        DPRINT3(w, "radio %02x = %05x\n", r, d & 0xfffff);
        if (r == 0x18) {
            air_tuned(w, d & 0xff);
        }
        break;
    }
}

static void reg_write(Rtl8821cu *w, unsigned a, const uint8_t *data, unsigned len)
{
    unsigned i;

    if (w->debug > 1 && !(a >= R_RF_WRITE && a < R_RF_WRITE + 4)) {
        uint32_t v = 0;

        for (i = 0; i < MIN(len, 4u); i++) {
            v |= data[i] << 8 * i;
        }
        fprintf(stderr, "rtl8821cu: write %04x = %0*x%s\n", a, MIN(len, 4u) * 2, v, len > 4 ? " ..." : "");
    }
    for (i = 0; i < len && a + i < sizeof(w->reg); i++) {
        uint8_t old = w->reg[a + i];

        w->reg[a + i] = data[i];
        reg_written(w, a + i, old);
    }
}

/* ---- USB ---- */

static void rtl_handle_control(USBDevice *dev, USBPacket *p, int request, int value, int index, int length, uint8_t *data)
{
    Rtl8821cu *w = RTL8821CU(dev);
    int i;

    if (usb_desc_handle_control(dev, p, request, value, index, length, data) >= 0) {
        return;
    }
    switch (request) {
    case VendorDeviceRequest | 0x05:
        for (i = 0; i < length; i++) {
            data[i] = reg_read(w, (value + i) & 0xffff);
        }
        if (w->debug > 2) {
            fprintf(stderr, "rtl8821cu: read  %04x: %0*x\n", value, MIN(length, 4) * 2,
                    length >= 4 ? ldl_le_p(data) : length == 2 ? lduw_le_p(data) : data[0]);
        }
        p->actual_length = length;
        return;
    case VendorDeviceOutRequest | 0x05:
        reg_write(w, value, data, length);
        return;
    }
    p->status = USB_RET_STALL;
}

static void rtl_handle_data(USBDevice *dev, USBPacket *p)
{
    Rtl8821cu *w = RTL8821CU(dev);
    unsigned mps = dev->speed == USB_SPEED_HIGH ? 512 : 64;
    size_t n;

    if (p->pid == USB_TOKEN_IN && p->ep->nr == EP_IN) {
        GByteArray *t;

        if (w->held) {
            p->status = USB_RET_NAK;            /* (one is held already) */
            return;
        }
        t = g_queue_pop_head(&w->rxq);
        if (!t) {
            w->held = p;                        /* answered when something comes */
            p->status = USB_RET_ASYNC;
            return;
        }
        usb_packet_copy(p, t->data, MIN(t->len, p->iov.size));
        g_byte_array_unref(t);
        if (g_queue_get_length(&w->rxq) == RX_QUEUE_MAX * 3 / 4 - 1) {
            qemu_flush_queued_packets(qemu_get_queue(w->nic));
        }
        return;
    }
    if (p->pid == USB_TOKEN_OUT && p->ep->nr >= 5 && p->ep->nr <= 7) {
        /* a transfer ends with a packet shorter than the endpoint's largest (the driver avoids exact multiples) */
        n = MIN(p->iov.size, TX_BUF_MAX - w->txlen);
        usb_packet_copy(p, w->txbuf + w->txlen, n);
        w->txlen += n;
        if (p->iov.size % mps || w->txlen >= TX_BUF_MAX) {
            tx_written(w, w->txbuf, w->txlen);
            w->txlen = 0;
        }
        return;
    }
    p->status = USB_RET_STALL;
}

static void rtl_cancel_packet(USBDevice *dev, USBPacket *p)
{
    Rtl8821cu *w = RTL8821CU(dev);

    if (w->held == p) {
        w->held = NULL;
    }
}

static void rtl_handle_reset(USBDevice *dev)
{
    Rtl8821cu *w = RTL8821CU(dev);

    w->txlen = 0;
}

/*
 * The efuse: what the chip is told at the factory, as a map of 512 bytes written into the
 * efuse block by block (header: which 8-byte block, which of its four words follow; blocks
 * from 16 on with a two-byte header).  Made up: the mark 0x8129, transmit power values,
 * channel plan "world", crystal 0x20, thermal 0x1a, no Bluetooth, front-end type 0; the USB
 * identity; the network address (set below).
 */
static void efuse_make(Rtl8821cu *w, uint16_t vid, uint16_t pid)
{
    uint8_t map[512];
    unsigned b, i, at = 0;

    memset(map, 0xff, sizeof(map));
    stw_le_p(map + 0x00, 0x8129);
    map[0x06] = 0x00;                           /* (bit 7: a USB 3 mode switch; none) */
    memset(map + 0x10, 0x2d, 11);               /* 2.4 GHz: CCK and 40 MHz OFDM power per channel group */
    memset(map + 0x1b, 0x00, 7);                /* the differences: none */
    memset(map + 0x22, 0x2a, 14);               /* 5 GHz: 40 MHz OFDM per channel group */
    memset(map + 0x30, 0x00, 16);
    map[0xb8] = 0x20;                           /* channel plan: world (1-13) */
    map[0xb9] = 0x20;                           /* crystal */
    map[0xba] = 0x1a;                           /* thermal meter at calibration */
    map[0xc1] = 0x00;                           /* board: not a combination with Bluetooth */
    map[0xc4] = 0x01;                           /* version */
    map[0xca] = 0x00;                           /* RF front-end type */
    stw_le_p(map + 0x100, vid);
    stw_le_p(map + 0x102, pid);
    memcpy(map + 0x107, w->conf.macaddr.a, 6);
    /* the driver takes no "locally administered" address (the emulator's are): without that bit */
    map[0x107] &= ~0x02;

    memset(w->efuse, 0xff, sizeof(w->efuse));
    for (b = 0; b < sizeof(map) / 8; b++) {
        uint8_t words = 0x0f;

        for (i = 0; i < 4; i++) {
            if (map[b * 8 + 2 * i] != 0xff || map[b * 8 + 2 * i + 1] != 0xff) {
                words &= ~(1 << i);             /* 0: the word follows */
            }
        }
        if (words == 0x0f) {
            continue;
        }
        if (b < 16) {
            w->efuse[at++] = b << 4 | words;
        } else {
            w->efuse[at++] = (b & 7) << 5 | 0x0f;
            w->efuse[at++] = (b >> 3) << 4 | words;
        }
        for (i = 0; i < 4; i++) {
            if (!(words & (1 << i))) {
                w->efuse[at++] = map[b * 8 + 2 * i];
                w->efuse[at++] = map[b * 8 + 2 * i + 1];
            }
        }
    }
    assert(at < sizeof(w->efuse) - 96);         /* (the last 96 bytes are the maker's, not the map's) */
}

/* ---- the device ---- */

enum { STR_MANUFACTURER = 1, STR_PRODUCT, STR_SERIALNUMBER };

static const USBDescStrings rtl_strings = {
    [STR_MANUFACTURER] = "Realtek",
    [STR_PRODUCT] = "802.11ac NIC",
    [STR_SERIALNUMBER] = "123456",
};

static USBDescEndpoint rtl_eps_high[] = {
    { .bEndpointAddress = USB_DIR_IN | EP_IN, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 512 },
    { .bEndpointAddress = USB_DIR_OUT | 5, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 512 },
    { .bEndpointAddress = USB_DIR_OUT | 6, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 512 },
    { .bEndpointAddress = USB_DIR_OUT | 7, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 512 },
};

static USBDescEndpoint rtl_eps_full[] = {
    { .bEndpointAddress = USB_DIR_IN | EP_IN, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 64 },
    { .bEndpointAddress = USB_DIR_OUT | 5, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 64 },
    { .bEndpointAddress = USB_DIR_OUT | 6, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 64 },
    { .bEndpointAddress = USB_DIR_OUT | 7, .bmAttributes = USB_ENDPOINT_XFER_BULK, .wMaxPacketSize = 64 },
};

static const USBDescIface rtl_iface_high = {
    .bInterfaceNumber = 0, .bNumEndpoints = 4, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0xff,
    .bInterfaceProtocol = 0xff, .iInterface = STR_PRODUCT, .eps = rtl_eps_high,
};

static const USBDescIface rtl_iface_full = {
    .bInterfaceNumber = 0, .bNumEndpoints = 4, .bInterfaceClass = 0xff, .bInterfaceSubClass = 0xff,
    .bInterfaceProtocol = 0xff, .iInterface = STR_PRODUCT, .eps = rtl_eps_full,
};

static const USBDescDevice rtl_dev_high = {
    .bcdUSB = 0x0210, .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) { {
        .bNumInterfaces = 1, .bConfigurationValue = 1, .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_WAKEUP,
        .bMaxPower = 250, .nif = 1, .ifs = &rtl_iface_high,
    } },
};

static const USBDescDevice rtl_dev_full = {
    .bcdUSB = 0x0210, .bMaxPacketSize0 = 64, .bNumConfigurations = 1,
    .confs = (USBDescConfig[]) { {
        .bNumInterfaces = 1, .bConfigurationValue = 1, .bmAttributes = USB_CFG_ATT_ONE | USB_CFG_ATT_WAKEUP,
        .bMaxPower = 250, .nif = 1, .ifs = &rtl_iface_full,
    } },
};

/*
 * 0bda:c811: Realtek's "802.11ac NIC", the 8821CU's Wi-Fi-only identity (which identity the
 * Creator 5's module has is not known; the driver takes any of its list the same way).
 */
static const USBDesc rtl_desc = {
    .id = { .idVendor = 0x0bda, .idProduct = 0xc811, .bcdDevice = 0x0200,
            .iManufacturer = STR_MANUFACTURER, .iProduct = STR_PRODUCT, .iSerialNumber = STR_SERIALNUMBER },
    .full = &rtl_dev_full, .high = &rtl_dev_high, .str = rtl_strings,
};

static void chip_reset(Rtl8821cu *w)
{
    memset(w->reg, 0, sizeof(w->reg));
    memset(w->cam, 0, sizeof(w->cam));
    mac_off(w);
}

static void rtl_realize(USBDevice *dev, Error **errp)
{
    Rtl8821cu *w = RTL8821CU(dev);
    const char *debug = scribbler_getenv("WIFI_DEBUG");

    w->debug = debug ? MAX(1, atoi(debug)) : 0;
    dev->usb_desc = &rtl_desc;
    usb_desc_init(dev);
    g_queue_init(&w->rxq);
    w->txbuf = g_malloc(TX_BUF_MAX);
    w->beacon_timer = timer_new_us(QEMU_CLOCK_VIRTUAL, air_beacons, w);
    w->eapol_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL, air_eapol_start, w);
    qemu_macaddr_default_if_unset(&w->conf.macaddr);
    w->nic = qemu_new_nic(&nic_info, &w->conf, object_get_typename(OBJECT(w)), dev->qdev.id,
                          &dev->qdev.mem_reentrancy_guard, w);
    qemu_format_nic_info_str(qemu_get_queue(w->nic), w->conf.macaddr.a);
    efuse_make(w, rtl_desc.id.idVendor, rtl_desc.id.idProduct);
    chip_reset(w);
}

static void rtl_unrealize(USBDevice *dev)
{
    Rtl8821cu *w = RTL8821CU(dev);

    timer_free(w->beacon_timer);
    timer_free(w->eapol_timer);
    rx_drop_all(w);
    g_free(w->txbuf);
    qemu_del_nic(w->nic);
}

static char *rtl_get_status(Object *obj, Error **errp)
{
    Rtl8821cu *w = RTL8821CU(obj);

    return g_strdup_printf("{\"joined\": %s, \"network\": \"%s\", \"keys\": %s, \"channel\": %u, \"receiving\": %s}",
                           w->joined ? "true" : "false", w->joined ? w->ap->ssid : "",
                           w->joined && w->link.state == 3 ? "true" : "false", w->channel,
                           chip_receives(w) ? "true" : "false");
}

static const Property rtl_properties[] = {
    DEFINE_NIC_PROPERTIES(Rtl8821cu, conf),
};

static void rtl_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    USBDeviceClass *uc = USB_DEVICE_CLASS(oc);

    uc->realize = rtl_realize;
    uc->unrealize = rtl_unrealize;
    uc->product_desc = "Realtek RTL8821CU Wi-Fi";
    uc->handle_attach = usb_desc_attach;
    uc->handle_reset = rtl_handle_reset;
    uc->handle_control = rtl_handle_control;
    uc->handle_data = rtl_handle_data;
    uc->cancel_packet = rtl_cancel_packet;
    dc->desc = "RTL8821CU Wi-Fi (USB), and the air around it: scribbler with a password, and scribbler-open";
    dc->hotpluggable = true;
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_props(dc, rtl_properties);
    object_class_property_add_str(oc, "status", rtl_get_status, NULL);
}

static const TypeInfo rtl_type_info = {
    .name = TYPE_RTL8821CU,
    .parent = TYPE_USB_DEVICE,
    .instance_size = sizeof(Rtl8821cu),
    .class_init = rtl_class_init,
};

static void rtl_register_types(void)
{
    type_register_static(&rtl_type_info);
}

type_init(rtl_register_types)
