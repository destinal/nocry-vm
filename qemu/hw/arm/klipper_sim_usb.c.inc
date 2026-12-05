/*
 * A simulated controller chip whose line to the printer's computer is its USB port (the Sovol
 * SV08's two STM32F103s, the Snapmaker U1's tool heads): the chip's USB device, as its firmware
 * would be on the bus, at the chip's end of the cable that usb_chip_link.h describes.  The
 * board's end (usb_chip_link.c) is the same as for an emulated chip; only the chip's end is
 * ours instead of the chip's USB controller with the firmware behind it.
 *
 * What the device is comes from the firmware file: Klipper's firmware carries its descriptors
 * in its flash, with a table of them (what to answer for each GET_DESCRIPTOR: the request's
 * wValue and wIndex, where the descriptor is, its length).  The table is found and read; the
 * device then enumerates exactly as the firmware does - vendor and product, the configuration,
 * the strings, the maker's own product string (Snapmaker's carries the firmware's version,
 * which their updater compares).  A string that is not in the table and is the device's serial
 * number is made from the chip's own number, as the firmware makes it from the chip's
 * (hexadecimal, the high half of each byte first): the same number the emulated chip has, so
 * the device's name under /dev/serial/by-id is the same either way.
 *
 * Only a CDC-ACM device is spoken for (Klipper's "USB serial"): the bulk OUT endpoint of the
 * data interface takes the host's bytes, the bulk IN endpoint gives out the chip's, a packet of
 * up to the endpoint's size at a time and no packet of no bytes (as the firmware: a host's
 * transfer of more than a packet completes with the next short one).  The class requests are
 * taken (line coding kept and given back, the control lines); requests the device has no answer
 * for are stalled, as the firmware stalls them.
 *
 * The cable (usb_chip_link.h): the chip tells the board beforehand what each endpoint would
 * answer ('E': the bus reset's generation, the count of events for the endpoint so far, OUT
 * and IN states, an IN packet's data), and is told what crossed ('S', 'O', 'I', 'R').  A state
 * is told after every event for its endpoint, and when it changes by itself (the chip has
 * bytes to send).  A packet offered is not changed until it has been taken.
 *
 * No QEMU in here (klipper_sim_board.c.inc gives it the socket); its test:
 *     cc -DKLIPPER_SIM_USB_TEST -x c -o tu klipper_sim_usb.c.inc && ./tu
 *
 * Written from the USB 2.0 and CDC 1.1 specifications and from the firmware images' own
 * bytes; no code of Klipper's is in here.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef KLIPPER_SIM_USB_TEST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#endif
#include "usb_chip_link.h"

#define KU_DESCS        12
#define KU_DESC_MAX     255
#define KU_TXQ          8192
#define KU_FLASH        0x08000000u

enum { KU_IDLE, KU_DATA_IN, KU_DATA_OUT, KU_STATUS_IN, KU_STATUS_OUT, KU_STALL };

typedef struct KsUsbHw {
    void *opaque;
    void (*cable)(void *o, const uint8_t *msg, int len);       /* bytes down the cable to the board */
    void (*rx)(void *o, const uint8_t *buf, int len);          /* what the host wrote to the serial port */
} KsUsbHw;

typedef struct KsUsb {
    KsUsbHw hw;
    /* the firmware's descriptors: (wValue, wIndex) -> bytes */
    struct {
        uint16_t value, index;
        uint8_t len;
        uint8_t data[KU_DESC_MAX];
    } desc[KU_DESCS];
    int ndesc;
    uint8_t ep0;                        /* endpoint 0's packet size */
    int bulk_in, bulk_out;              /* endpoint numbers of the data interface */
    int bulk_in_size;
    bool found_table;                   /* the firmware's table was read (else the descriptors were found by their shapes) */

    bool alive;                         /* the chip's port: out of reset, plugged in */
    uint8_t gen;
    uint16_t seen[16];
    uint8_t config;
    UclParser parser;

    /* the control transfer on endpoint 0 */
    int phase;
    uint8_t setup[8];
    uint8_t ctl[512];
    int ctl_len, ctl_at, ctl_last;      /* what is to go (or come), how much has, the packet offered */
    bool ctl_zlp;                       /* a packet of no bytes ends the data (shorter than asked, a whole number of packets) */
    uint8_t line_coding[7];
    uint8_t lines;                      /* SET_CONTROL_LINE_STATE's bits: DTR 1, RTS 2 */

    /* the chip's bytes for the host */
    uint8_t txq[KU_TXQ];
    int txq_len;
    int offered;                        /* bytes of txq in the IN packet told to the board (0: none told) */
    uint64_t dropped, setups, stalls;
} KsUsb;

static uint32_t ku_le32(const uint8_t *p)
{
    return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static void ku_add(KsUsb *u, uint16_t value, uint16_t index, const uint8_t *data, int len)
{
    if (u->ndesc < KU_DESCS && len > 0 && len <= KU_DESC_MAX) {
        u->desc[u->ndesc].value = value;
        u->desc[u->ndesc].index = index;
        u->desc[u->ndesc].len = len;
        memcpy(u->desc[u->ndesc].data, data, len);
        u->ndesc++;
    }
}

static int ku_find(KsUsb *u, uint16_t value, uint16_t index)
{
    int i;

    for (i = 0; i < u->ndesc; i++) {
        if (u->desc[i].value == value && (u->desc[i].index == index || (value >> 8) != 3)) {
            return i;
        }
    }
    return -1;
}

/* a device descriptor's shape: length 18, type 1, USB 1.x or 2.0, a control packet size USB allows, one configuration */
static bool ku_is_device(const uint8_t *d)
{
    return d[0] == 18 && d[1] == 1 && d[3] <= 2 && (d[7] == 8 || d[7] == 16 || d[7] == 32 || d[7] == 64) && d[17] == 1;
}

/* a configuration descriptor's shape: its parts' lengths add up to its total, each of two bytes or more */
static bool ku_is_config(const uint8_t *d, size_t room)
{
    unsigned total = d[2] | d[3] << 8, at = 0;

    if (d[0] != 9 || d[1] != 2 || total < 9 || total > room || total > KU_DESC_MAX || d[4] == 0) {
        return false;
    }
    while (at < total) {
        if (d[at] < 2) {
            return false;
        }
        at += d[at];
    }
    return at == total;
}

/*
 * The firmware's table of descriptors: records of four words (wValue, wIndex, the address of
 * the descriptor, its length), the device's first.  Found by the record whose address leads to
 * a device descriptor in the image; the image's address is the flash's (no boot loader) or
 * that of a loader's end, whatever makes the record's address land on that descriptor - first
 * on a boundary of 256 bytes, else anywhere: a program copied to RAM at its start (an RP2040's,
 * the BTT Eddy's) has its table and descriptors at RAM addresses, its image's place there
 * wherever its linker put it.
 */
static bool ku_read_table(KsUsb *u, const uint8_t *fw, size_t len)
{
    size_t i, j;
    int aligned;

    for (aligned = 1; aligned >= 0; aligned--)
    for (i = 0; i + 16 <= len; i += 4) {
        uint32_t ptr = ku_le32(fw + i + 8), base;

        if (ku_le32(fw + i) != 0x0100 || ku_le32(fw + i + 4) != 0 || ku_le32(fw + i + 12) != 18 || ptr < KU_FLASH) {
            continue;
        }
        for (j = 0; j + 18 <= len; j++) {
            size_t r;

            if (!ku_is_device(fw + j) || ptr - j < KU_FLASH || (aligned && ((ptr - j) & 0xff))) {
                continue;
            }
            base = ptr - j;
            u->ndesc = 0;
            for (r = i; r + 16 <= len; r += 16) {
                uint32_t value = ku_le32(fw + r), index = ku_le32(fw + r + 4), at = ku_le32(fw + r + 8) - base;
                uint32_t n = ku_le32(fw + r + 12);

                if (value > 0xffff || index > 0xffff || (value >> 8) < 1 || (value >> 8) > 0x3f || n < 2 || n > KU_DESC_MAX ||
                    at >= len || n > len - at || fw[at + 1] != (value >> 8)) {
                    break;
                }
                ku_add(u, value, index, fw + at, n);
            }
            if (ku_find(u, 0x0100, 0) >= 0 && ku_find(u, 0x0200, 0) >= 0) {
                return true;
            }
        }
    }
    u->ndesc = 0;
    return false;
}

/* without the table: the device and configuration descriptors by their shapes, the strings after the languages' (04 03 09 04) */
static bool ku_read_shapes(KsUsb *u, const uint8_t *fw, size_t len)
{
    size_t i, at;
    int dev = -1, cfg = -1, lang = -1, n;

    for (i = 0; i + 18 <= len && dev < 0; i++) {
        if (ku_is_device(fw + i)) {
            dev = i;
        }
    }
    for (i = 0; i + 9 <= len && cfg < 0; i++) {
        if (ku_is_config(fw + i, len - i)) {
            cfg = i;
        }
    }
    for (i = 0; i + 4 <= len && lang < 0; i++) {
        if (fw[i] == 4 && fw[i + 1] == 3 && fw[i + 2] == 9 && fw[i + 3] == 4) {
            lang = i;
        }
    }
    if (dev < 0 || cfg < 0) {
        return false;
    }
    ku_add(u, 0x0100, 0, fw + dev, 18);
    ku_add(u, 0x0200, 0, fw + cfg, fw[cfg + 2] | fw[cfg + 3] << 8);
    if (lang >= 0) {
        ku_add(u, 0x0300, 0, fw + lang, 4);
        /* the strings in the order of their numbers, each on a word's boundary after the one before */
        for (at = lang + 4, n = 1; n <= 2 && at + 2 <= len; n++) {
            while (at + 2 <= len && fw[at] == 0) {
                at++;
            }
            if (at + 2 > len || fw[at] < 2 || (fw[at] & 1) || fw[at + 1] != 3 || fw[at] > len - at) {
                break;
            }
            ku_add(u, 0x0300 | n, 0x0409, fw + at, fw[at]);
            at += fw[at];
        }
    }
    return true;
}

/* the endpoints of the data interface (class 0x0a): its bulk OUT and bulk IN; false if there is none */
static bool ku_endpoints(KsUsb *u)
{
    int c = ku_find(u, 0x0200, 0);
    const uint8_t *d;
    unsigned at, total;
    int cls = -1;

    if (c < 0) {
        return false;
    }
    d = u->desc[c].data;
    total = u->desc[c].len;
    u->bulk_in = u->bulk_out = -1;
    for (at = 0; at + 2 <= total && d[at] >= 2; at += d[at]) {
        if (d[at + 1] == 4 && d[at] >= 9 && at + 9 <= total) {
            cls = d[at + 5];
        } else if (d[at + 1] == 5 && d[at] >= 7 && at + 7 <= total && cls == 0x0a && (d[at + 3] & 3) == 2) {
            if (d[at + 2] & 0x80) {
                u->bulk_in = d[at + 2] & 15;
                u->bulk_in_size = MIN(d[at + 4] | d[at + 5] << 8, UCL_MAX_PACKET);
            } else {
                u->bulk_out = d[at + 2] & 15;
            }
        }
    }
    return u->bulk_in > 0 && u->bulk_out > 0 && u->bulk_in_size > 0;
}

/*
 * The device from the firmware image; uid: the chip's own number (12 bytes), from which the
 * serial number is made if the table has none.  False, with why, if it is not a device this
 * can be: no descriptors found, or not Klipper's USB serial.
 */
static bool ksusb_init(KsUsb *u, const KsUsbHw *hw, const uint8_t *fw, size_t len, const uint8_t uid[12], char *why, size_t why_len)
{
    int d, serial;

    memset(u, 0, sizeof(*u));
    u->hw = *hw;
    u->found_table = ku_read_table(u, fw, len);
    if (!u->found_table && !ku_read_shapes(u, fw, len)) {
        snprintf(why, why_len, "no USB descriptors found in the firmware");
        return false;
    }
    d = ku_find(u, 0x0100, 0);
    u->ep0 = u->desc[d].data[7];
    serial = u->desc[d].data[16];
    if (serial && ku_find(u, 0x0300 | serial, 0x0409) < 0) {
        uint8_t s[2 + 48];
        int i;

        s[0] = sizeof(s);
        s[1] = 3;
        for (i = 0; i < 24; i++) {
            unsigned v = i & 1 ? uid[i / 2] & 15 : uid[i / 2] >> 4;

            s[2 + 2 * i] = v < 10 ? '0' + v : 'A' + v - 10;
            s[3 + 2 * i] = 0;
        }
        ku_add(u, 0x0300 | serial, 0x0409, s, sizeof(s));
    }
    if (!ku_endpoints(u)) {
        snprintf(why, why_len, "the firmware's USB device is not a serial port (no CDC data interface with bulk endpoints): not one a simulated chip can be yet");
        return false;
    }
    /* 250000 baud, 1 stop bit, no parity, 8 bits: what a host reads before it has set one */
    memcpy(u->line_coding, (const uint8_t[]){ 0x90, 0xd0, 0x03, 0x00, 0, 0, 8 }, 7);
    return true;
}

/* ---- the cable ---- */

static void ku_cable(KsUsb *u, char type, unsigned ep, const uint8_t *body, unsigned len)
{
    uint8_t msg[UCL_HEADER + UCL_MAX_BODY];

    u->hw.cable(u->hw.opaque, msg, ucl_make(msg, type, ep, body, len));
}

/* what endpoint ea answers now, told */
static void ku_tell(KsUsb *u, unsigned ea)
{
    uint8_t body[UCL_MAX_BODY] = { u->gen, u->seen[ea], u->seen[ea] >> 8, UCL_NAK, UCL_NAK };
    unsigned len = 5;

    if (!u->alive) {
        return;
    }
    if (ea == 0) {
        switch (u->phase) {
        case KU_DATA_IN:
            body[4] = UCL_VALID;
            u->ctl_last = MIN(u->ep0, u->ctl_len - u->ctl_at);
            memcpy(body + 5, u->ctl + u->ctl_at, u->ctl_last);
            len += u->ctl_last;
            break;
        case KU_DATA_OUT:
        case KU_STATUS_OUT:
            body[3] = UCL_VALID;
            break;
        case KU_STATUS_IN:
            body[4] = UCL_VALID;
            break;
        case KU_STALL:
            body[3] = body[4] = UCL_STALL;
            break;
        }
    } else if (u->config && (int)ea == u->bulk_out) {
        body[3] = UCL_VALID;
    } else if (u->config && (int)ea == u->bulk_in) {
        if (!u->offered && u->txq_len) {
            u->offered = MIN(u->txq_len, u->bulk_in_size);
        }
        if (u->offered) {
            body[4] = UCL_VALID;
            memcpy(body + 5, u->txq, u->offered);
            len += u->offered;
        }
    }
    ku_cable(u, 'E', ea, body, len);
}

static void ku_tell_all(KsUsb *u)
{
    unsigned ea;

    for (ea = 0; ea < 16; ea++) {
        if (ea == 0 || (int)ea == u->bulk_in || (int)ea == u->bulk_out) {
            ku_tell(u, ea);
        }
    }
}

/* data for the IN stage: no more than the host asked for; a packet of no bytes after it if it is shorter and ends on a packet */
static void ku_reply(KsUsb *u, const uint8_t *data, int len)
{
    int want = u->setup[6] | u->setup[7] << 8;

    len = MIN(MIN(len, want), (int)sizeof(u->ctl));
    memcpy(u->ctl, data, len);
    u->ctl_len = len;
    u->ctl_at = 0;
    u->ctl_zlp = len < want && len % u->ep0 == 0;
    u->phase = len || u->ctl_zlp ? KU_DATA_IN : KU_STATUS_OUT;
}

static void ku_setup(KsUsb *u, const uint8_t *s)
{
    int type = s[0], req = s[1], value = s[2] | s[3] << 8, index = s[4] | s[5] << 8, length = s[6] | s[7] << 8, i;

    memcpy(u->setup, s, 8);
    u->setups++;
    u->ctl_at = u->ctl_len = 0;
    u->phase = KU_STATUS_IN;                    /* a request without data: done once the host has its status */
    switch (type << 8 | req) {
    case 0x8006:                                /* GET_DESCRIPTOR */
        i = ku_find(u, value, index);
        if (i < 0) {
            u->phase = KU_STALL;
        } else if (value == 0x0200) {
            ku_reply(u, u->desc[i].data, u->desc[i].data[2] | u->desc[i].data[3] << 8);
        } else {
            ku_reply(u, u->desc[i].data, u->desc[i].len);
        }
        break;
    case 0x8000:                                /* GET_STATUS of the device: bus powered, no remote wake-up */
    case 0x8100:
    case 0x8200:
        ku_reply(u, (const uint8_t[]){ 0, 0 }, 2);
        break;
    case 0x8008:                                /* GET_CONFIGURATION */
        ku_reply(u, &u->config, 1);
        break;
    case 0x0005:                                /* SET_ADDRESS: the board's end keeps the address */
    case 0x0001:                                /* CLEAR_FEATURE, SET_FEATURE */
    case 0x0003:
    case 0x0201:
    case 0x0203:
    case 0x010b:                                /* SET_INTERFACE */
        break;
    case 0x0009:                                /* SET_CONFIGURATION */
        if (value > 1) {
            u->phase = KU_STALL;
            break;
        }
        u->config = value;
        u->offered = 0;
        break;
    case 0x2120:                                /* SET_LINE_CODING: seven bytes follow */
        if (length != 7) {
            u->phase = KU_STALL;
            break;
        }
        u->ctl_len = 7;
        u->phase = KU_DATA_OUT;
        break;
    case 0xa121:                                /* GET_LINE_CODING */
        ku_reply(u, u->line_coding, 7);
        break;
    case 0x2122:                                /* SET_CONTROL_LINE_STATE */
        u->lines = value;
        break;
    case 0x2123:                                /* SEND_BREAK */
        break;
    default:
        u->phase = KU_STALL;
        break;
    }
    if (u->phase == KU_STALL) {
        u->stalls++;
    } else if (length && u->phase == KU_STATUS_IN) {
        u->phase = KU_STALL;                    /* data the request does not take */
        u->stalls++;
    }
}

static void ku_event(KsUsb *u, char type, unsigned ea, const uint8_t *body, unsigned len)
{
    if (type == 'R') {
        u->gen = len ? body[0] : 0;
        memset(u->seen, 0, sizeof(u->seen));
        u->config = 0;
        u->phase = KU_IDLE;
        u->offered = 0;
        ku_tell_all(u);
        return;
    }
    if (ea > 15 || (type != 'S' && type != 'O' && type != 'I')) {
        return;                                 /* ('W', 'F': a program through the board's DFU loader - not taken here) */
    }
    u->seen[ea]++;
    if (ea == 0) {
        bool configured = u->config;

        if (type == 'S' && len == 8) {
            ku_setup(u, body);
        } else if (type == 'I' && u->phase == KU_DATA_IN) {
            u->ctl_at += u->ctl_last;
            if (u->ctl_last < u->ep0 || (u->ctl_at >= u->ctl_len && !u->ctl_zlp)) {
                u->phase = KU_STATUS_OUT;       /* a short packet (or the zero-length one) ended it */
            } else if (u->ctl_at >= u->ctl_len) {
                u->ctl_zlp = false;             /* (the next packet, of no bytes, is the end) */
            }
        } else if (type == 'O' && u->phase == KU_DATA_OUT) {
            unsigned n = MIN(len, (unsigned)(u->ctl_len - u->ctl_at));

            memcpy(u->ctl + u->ctl_at, body, n);
            u->ctl_at += n;
            if (u->ctl_at >= u->ctl_len) {
                if (u->setup[1] == 0x20) {
                    memcpy(u->line_coding, u->ctl, 7);
                }
                u->phase = KU_STATUS_IN;
            }
        } else if ((type == 'O' && u->phase == KU_STATUS_OUT) || (type == 'I' && u->phase == KU_STATUS_IN)) {
            u->phase = KU_IDLE;
        }
        ku_tell(u, 0);
        if (configured != !!u->config) {
            ku_tell(u, u->bulk_in);
            ku_tell(u, u->bulk_out);
        }
        return;
    }
    if (type == 'O' && (int)ea == u->bulk_out && u->config) {
        if (len) {
            u->hw.rx(u->hw.opaque, body, MIN(len, UCL_MAX_PACKET));
        }
    } else if (type == 'I' && (int)ea == u->bulk_in && u->offered) {
        u->txq_len -= u->offered;
        memmove(u->txq, u->txq + u->offered, u->txq_len);
        u->offered = 0;
    }
    ku_tell(u, ea);
}

/* bytes from the board's end */
static void ksusb_cable_in(KsUsb *u, const uint8_t *buf, int size)
{
    unsigned body;

    while (ucl_parse(&u->parser, &buf, &size, &body)) {
        if (u->alive) {
            ku_event(u, u->parser.buf[0], u->parser.buf[1], u->parser.buf + UCL_HEADER, body);
        }
    }
}

/* the board's end has (re)connected: it is told whether the device is plugged in */
static void ksusb_opened(KsUsb *u)
{
    u->parser.len = u->parser.skip = 0;
    ku_cable(u, u->alive ? 'A' : 'D', 0, NULL, 0);
}

/*
 * The chip's port alive (the firmware has started its USB) or not (the chip is reset): the
 * device is plugged in or pulled out.  What waited to be sent is forgotten with a reset.
 */
static void ksusb_plug(KsUsb *u, bool in)
{
    if (!in) {
        u->txq_len = u->offered = 0;
        u->config = 0;
        u->phase = KU_IDLE;
    }
    if (in != u->alive) {
        u->alive = in;
        memset(u->seen, 0, sizeof(u->seen));
        ku_cable(u, in ? 'A' : 'D', 0, NULL, 0);
    }
}

/* the chip's bytes for the host: sent as the host takes them */
static void ksusb_send(KsUsb *u, const uint8_t *buf, int len)
{
    if (!u->alive || !u->config) {
        return;                                 /* nobody to take them: the firmware too has nowhere to put them */
    }
    if (len > KU_TXQ - u->txq_len) {
        u->dropped += len;
        return;
    }
    memcpy(u->txq + u->txq_len, buf, len);
    u->txq_len += len;
    if (!u->offered) {
        ku_tell(u, u->bulk_in);
    }
}

#ifdef KLIPPER_SIM_USB_TEST
/*
 * A made-up firmware image with Klipper's kind of table, and a host played through the
 * cable: enumeration, the line coding, bytes both ways; then the same device found by shapes.
 */
static int t_checks, t_failed;

#define CHECK(c) do { t_checks++; if (!(c)) { t_failed++; printf("FAILED line %d: %s\n", __LINE__, #c); } } while (0)

static struct {
    UclParser p;
    uint8_t gen;
    uint16_t sent[16];
    struct { bool known; uint8_t rx, tx, len, data[64]; } ep[16];
    bool alive;
    uint8_t got[4096];
    int ngot;
} H;

static void h_cable(void *o, const uint8_t *msg, int len)
{
    unsigned body;

    while (ucl_parse(&H.p, &msg, &len, &body)) {
        const uint8_t *b = H.p.buf + UCL_HEADER;
        unsigned ea = H.p.buf[1] & 15;

        if (H.p.buf[0] == 'A' || H.p.buf[0] == 'D') {
            H.alive = H.p.buf[0] == 'A';
        } else if (H.p.buf[0] == 'E' && body >= 5 && b[0] == H.gen && (b[1] | b[2] << 8) == H.sent[ea]) {
            H.ep[ea].known = true;
            H.ep[ea].rx = b[3];
            H.ep[ea].tx = b[4];
            H.ep[ea].len = body - 5;
            memcpy(H.ep[ea].data, b + 5, body - 5);
        }
    }
}

static void h_rx(void *o, const uint8_t *buf, int len)
{
    memcpy(H.got + H.ngot, buf, len);
    H.ngot += len;
}

static void h_send(KsUsb *u, char type, unsigned ea, const uint8_t *body, unsigned len)
{
    uint8_t msg[UCL_HEADER + UCL_MAX_BODY];

    if (type == 'R') {
        memset(H.ep, 0, sizeof(H.ep));
        memset(H.sent, 0, sizeof(H.sent));
    } else {
        H.sent[ea]++;
        H.ep[ea].known = false;
    }
    ksusb_cable_in(u, msg, ucl_make(msg, type, ea, body, len));
}

/* a control transfer as usb_chip_link.c plays it; returns the bytes read (or -1: stalled) */
static int h_control(KsUsb *u, int type, int req, int value, int index, uint8_t *data, int length, int mps)
{
    uint8_t s[8] = { type, req, value, value >> 8, index, index >> 8, length, length >> 8 };
    int at = 0;

    h_send(u, 'S', 0, s, 8);
    if (length && (type & 0x80)) {
        for (;;) {
            if (!H.ep[0].known || H.ep[0].tx == UCL_STALL) {
                return -1;
            }
            if (H.ep[0].tx != UCL_VALID) {
                return -2;
            }
            int got = H.ep[0].len;

            memcpy(data + at, H.ep[0].data, MIN(got, length - at));
            at += MIN(got, length - at);
            h_send(u, 'I', 0, NULL, 0);
            if (got < mps || at >= length) {
                break;
            }
        }
        if (!H.ep[0].known || H.ep[0].rx != UCL_VALID) {
            return -3;
        }
        h_send(u, 'O', 0, NULL, 0);
        return at;
    }
    while (at < length) {
        if (!H.ep[0].known || H.ep[0].rx != UCL_VALID) {
            return -1;
        }
        h_send(u, 'O', 0, data + at, MIN(mps, length - at));
        at += MIN(mps, length - at);
    }
    if (!H.ep[0].known || H.ep[0].tx != UCL_VALID || H.ep[0].len) {
        return -1;
    }
    h_send(u, 'I', 0, NULL, 0);
    return 0;
}

static const uint8_t t_dev[18] = { 18, 1, 0, 2, 2, 0, 0, 16, 0x50, 0x1d, 0x4e, 0x61, 0, 1, 1, 2, 3, 1 };
static const uint8_t t_cfg[62] = {
    9, 2, 62, 0, 2, 1, 0, 0xc0, 50,
    9, 4, 0, 0, 1, 2, 2, 1, 0, 5, 0x24, 0, 0x10, 1, 4, 0x24, 2, 6, 5, 0x24, 6, 0, 1, 7, 5, 0x83, 3, 8, 0, 255,
    9, 4, 1, 0, 2, 10, 0, 0, 0, 7, 5, 2, 2, 64, 0, 0, 7, 5, 0x81, 2, 64, 0, 0,
};

static size_t t_image(uint8_t *fw, bool table)
{
    static const char *const strs[] = { "Klipper", "stm32f103xe-test" };
    size_t at = 0x400, dev, cfg, lang, s[2];
    int i, k;

    memset(fw, 0, 0x1000);
    dev = at; memcpy(fw + at, t_dev, 18); at += 20;
    cfg = at; memcpy(fw + at, t_cfg, 62); at += 64;
    lang = at; memcpy(fw + at, (const uint8_t[]){ 4, 3, 9, 4 }, 4); at += 4;
    for (i = 0; i < 2; i++) {
        s[i] = at;
        fw[at] = 2 + 2 * strlen(strs[i]);
        fw[at + 1] = 3;
        for (k = 0; strs[i][k]; k++) {
            fw[at + 2 + 2 * k] = strs[i][k];
        }
        at += (fw[at] + 3) & ~3;
    }
    if (table) {
        const uint32_t rec[5][4] = {
            { 0x0100, 0, KU_FLASH + dev, 18 }, { 0x0200, 0, KU_FLASH + cfg, 62 }, { 0x0300, 0, KU_FLASH + lang, 4 },
            { 0x0301, 0x0409, KU_FLASH + s[0], fw[s[0]] }, { 0x0302, 0x0409, KU_FLASH + s[1], fw[s[1]] },
        };

        for (i = 0; i < 5; i++) {
            for (k = 0; k < 4; k++) {
                fw[0x800 + 16 * i + 4 * k] = rec[i][k];
                fw[0x800 + 16 * i + 4 * k + 1] = rec[i][k] >> 8;
                fw[0x800 + 16 * i + 4 * k + 2] = rec[i][k] >> 16;
                fw[0x800 + 16 * i + 4 * k + 3] = rec[i][k] >> 24;
            }
        }
    }
    return 0x1000;
}

static void t_one(bool table)
{
    static KsUsb u;
    static const uint8_t uid[12] = { 'n', 'o', 'c', 'r', 'y', '-', 'v', 'm', 0, 0, 0, 1 };
    const KsUsbHw hw = { NULL, h_cable, h_rx };
    uint8_t fw[0x1000], buf[256], msg[200];
    char why[200];
    size_t len = t_image(fw, table);
    int n, i;

    memset(&H, 0, sizeof(H));
    CHECK(ksusb_init(&u, &hw, fw, len, uid, why, sizeof(why)));
    CHECK(u.found_table == table && u.ep0 == 16 && u.bulk_in == 1 && u.bulk_out == 2 && u.bulk_in_size == 64);
    ksusb_plug(&u, true);
    CHECK(H.alive);
    H.gen = 1;
    h_send(&u, 'R', 0, &H.gen, 1);
    /* the host's first look: 64 bytes of the device descriptor asked, packets of 8 until it knows */
    n = h_control(&u, 0x80, 6, 0x0100, 0, buf, 64, 8);
    CHECK(n == 18 && !memcmp(buf, t_dev, 18));
    CHECK(h_control(&u, 0, 5, 7, 0, NULL, 0, 16) == 0);
    n = h_control(&u, 0x80, 6, 0x0200, 0, buf, 9, 16);
    CHECK(n == 9 && buf[2] == 62);
    n = h_control(&u, 0x80, 6, 0x0200, 0, buf, 255, 16);
    CHECK(n == 62 && !memcmp(buf, t_cfg, 62));
    /* exactly 64 asked of 62... and 32 asked of 62: no zero-length packet; a 16-byte string of 255 asked: one */
    n = h_control(&u, 0x80, 6, 0x0200, 0, buf, 32, 16);
    CHECK(n == 32);
    n = h_control(&u, 0x80, 6, 0x0301, 0x0409, buf, 255, 16);
    CHECK(n == 16 && buf[2] == 'K' && buf[14] == 'r');
    n = h_control(&u, 0x80, 6, 0x0302, 0x0409, buf, 255, 16);
    CHECK(n == 34 && buf[2] == 's' && buf[32] == 't');
    n = h_control(&u, 0x80, 6, 0x0303, 0x0409, buf, 255, 16);
    CHECK(n == 50 && !memcmp(buf + 2, "6\0E\0006\0F\0", 8) && buf[48] == '1');
    CHECK(h_control(&u, 0x80, 6, 0x0304, 0x0409, buf, 255, 16) == -1);         /* none: stalled */
    CHECK(h_control(&u, 0xc0, 0x55, 0, 0, buf, 4, 16) == -1);                  /* a request it has no answer for */
    /* before the configuration the data endpoints say NAK; after it, OUT takes and IN has nothing */
    CHECK(H.ep[2].known && H.ep[2].rx == UCL_NAK);
    CHECK(h_control(&u, 0, 9, 1, 0, NULL, 0, 16) == 0);
    CHECK(H.ep[2].known && H.ep[2].rx == UCL_VALID && H.ep[1].known && H.ep[1].tx == UCL_NAK);
    memcpy(buf, (const uint8_t[]){ 0x00, 0xc2, 0x01, 0, 0, 0, 8 }, 7);
    CHECK(h_control(&u, 0x21, 0x20, 0, 0, buf, 7, 16) == 0);
    CHECK(h_control(&u, 0x21, 0x22, 3, 0, NULL, 0, 16) == 0 && u.lines == 3);
    n = h_control(&u, 0xa1, 0x21, 0, 0, buf, 7, 16);
    CHECK(n == 7 && buf[1] == 0xc2 && buf[2] == 1);
    /* the host writes; the chip answers 150 bytes: 64, 64, 22, each offered once the one before is taken */
    h_send(&u, 'O', 2, (const uint8_t *)"hello", 5);
    CHECK(H.ngot == 5 && !memcmp(H.got, "hello", 5) && H.ep[2].known && H.ep[2].rx == UCL_VALID);
    for (i = 0; i < 150; i++) {
        msg[i] = i;
    }
    ksusb_send(&u, msg, 100);
    CHECK(H.ep[1].known && H.ep[1].tx == UCL_VALID && H.ep[1].len == 64);
    ksusb_send(&u, msg + 100, 50);
    CHECK(H.ep[1].len == 64 && H.ep[1].data[63] == 63);                         /* the offer stands until taken */
    h_send(&u, 'I', 1, NULL, 0);
    CHECK(H.ep[1].known && H.ep[1].len == 64 && H.ep[1].data[0] == 64);
    h_send(&u, 'I', 1, NULL, 0);
    CHECK(H.ep[1].known && H.ep[1].len == 22 && H.ep[1].data[21] == 149);
    h_send(&u, 'I', 1, NULL, 0);
    CHECK(H.ep[1].known && H.ep[1].tx == UCL_NAK && u.txq_len == 0);
    /* a reset of the chip: pulled out, its bytes forgotten; plugged in again, a bus reset, nothing configured */
    ksusb_send(&u, msg, 10);
    ksusb_plug(&u, false);
    CHECK(!H.alive && u.txq_len == 0);
    ksusb_plug(&u, true);
    H.gen = 2;
    h_send(&u, 'R', 0, &H.gen, 1);
    CHECK(H.alive && H.ep[0].known && H.ep[1].known && H.ep[1].tx == UCL_NAK && H.ep[2].rx == UCL_NAK);
    n = h_control(&u, 0x80, 6, 0x0100, 0, buf, 18, 16);
    CHECK(n == 18);
    /* an old state (of the first bus reset) is not taken by the board */
    CHECK(u.gen == 2);
}

int main(void)
{
    static KsUsb u;
    const KsUsbHw hw = { NULL, h_cable, h_rx };
    uint8_t fw[64] = { 0 };
    char why[200];

    t_one(true);
    t_one(false);
    CHECK(!ksusb_init(&u, &hw, fw, sizeof(fw), fw, why, sizeof(why)) && strstr(why, "no USB descriptors"));
    printf("%d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
#endif
