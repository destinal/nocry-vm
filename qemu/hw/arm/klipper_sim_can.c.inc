/*
 * A simulated controller chip whose line to the printer's computer is a CAN bus (an attached
 * Klipper toolhead board, attachments.json "klipper-toolhead"): Klipper's CAN framing in front
 * of the protocol engine, as docs/CANBUS_protocol.md of Klipper's describes it.
 *
 * - Admin frames on id 0x3f0 (from the host), answers on 0x3f1.  CMD_QUERY_UNASSIGNED (0x00):
 *   a chip with no node id answers RESP_NEED_NODEID (0x20, its 6-byte canbus_uuid, 0x01).
 *   CMD_SET_KLIPPER_NODEID (0x01, uuid, node id): the chip with that uuid takes the node id;
 *   another chip that had that node id lets it go.  CMD_REQUEST_BOOTLOADER (0x02, uuid): not
 *   taken (a simulated chip takes no new program).
 * - Data: frames to id node * 2 + 256 are bytes of Klipper's protocol, a stream that frames
 *   may cut anywhere; the chip's bytes go to node * 2 + 257, eight to a frame.
 * - A reset of the chip forgets its node id (the host assigns it again).
 *
 * The canbus_uuid is the chip's own number hashed as the firmware hashes it (the 64-bit
 * "fasthash" of its 12 bytes, the low six bytes of the result): the same uuid the emulated
 * chip has, and attach.rs toolhead_uuid() works out.
 *
 * No QEMU in here; its test:  cc -DKLIPPER_SIM_CAN_TEST -x c -o tc klipper_sim_can.c.inc && ./tc
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifdef KLIPPER_SIM_CAN_TEST
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#endif

#define KC_ADMIN        0x3f0
#define KC_ADMIN_RESP   0x3f1
#define KC_DATA_BASE    256

typedef struct KsCanHw {
    void *opaque;
    void (*send)(void *o, uint32_t id, const uint8_t *data, int len);  /* a frame onto the bus (11-bit id) */
    void (*rx)(void *o, const uint8_t *buf, int len);                  /* bytes of Klipper's protocol from the host */
} KsCanHw;

typedef struct KsCan {
    KsCanHw hw;
    uint8_t uuid[6];
    int node;                           /* the node id assigned, or -1 */
    uint64_t frames_in, frames_out;
} KsCan;

static uint64_t kc_mix(uint64_t h)
{
    h ^= h >> 23;
    h *= 0x2127599bf4325c37ull;
    return h ^ (h >> 47);
}

/* the 64-bit fasthash (MIT licence; Zilong Tan's) of 12 bytes, seed 0xA16231A7 */
static uint64_t kc_hash12(const uint8_t id[12])
{
    const uint64_t m = 0x880355f21e6d1965ull;
    uint64_t h = 0xA16231A7ull ^ (12 * m), v = 0;
    int i;

    for (i = 7; i >= 0; i--) {
        v = v << 8 | id[i];
    }
    h ^= kc_mix(v);
    h *= m;
    v = (uint64_t)id[8] | (uint64_t)id[9] << 8 | (uint64_t)id[10] << 16 | (uint64_t)id[11] << 24;
    h ^= kc_mix(v);
    h *= m;
    return kc_mix(h);
}

static void kscan_init(KsCan *c, const KsCanHw *hw, const uint8_t uid[12])
{
    uint64_t h = kc_hash12(uid);
    int i;

    memset(c, 0, sizeof(*c));
    c->hw = *hw;
    for (i = 0; i < 6; i++) {
        c->uuid[i] = h >> (8 * i);
    }
    c->node = -1;
}

/* the chip starts again: no node id */
static void kscan_reset(KsCan *c)
{
    c->node = -1;
}

/* a frame on the bus (every frame: the controller's filters are the firmware's, which takes these ids only) */
static void kscan_frame(KsCan *c, uint32_t id, bool ext, bool rtr, const uint8_t *data, int len)
{
    if (ext || rtr) {
        return;
    }
    if (id == KC_ADMIN && len >= 1) {
        c->frames_in++;
        if (data[0] == 0x00 && c->node < 0) {
            uint8_t r[8] = { 0x20 };

            memcpy(r + 1, c->uuid, 6);
            r[7] = 0x01;
            c->frames_out++;
            c->hw.send(c->hw.opaque, KC_ADMIN_RESP, r, 8);
        } else if (data[0] == 0x01 && len >= 8) {
            if (!memcmp(data + 1, c->uuid, 6)) {
                c->node = data[7];
            } else if (c->node == data[7]) {
                c->node = -1;                   /* another chip has it now */
            }
        }
        return;
    }
    if (c->node >= 0 && id == (uint32_t)(KC_DATA_BASE + 2 * c->node) && len > 0) {
        c->frames_in++;
        c->hw.rx(c->hw.opaque, data, len);
    }
}

/* the chip's bytes for the host, eight to a frame */
static void kscan_send(KsCan *c, const uint8_t *buf, int len)
{
    if (c->node < 0) {
        return;                                 /* no id yet: nobody listens */
    }
    while (len > 0) {
        int n = len < 8 ? len : 8;

        c->frames_out++;
        c->hw.send(c->hw.opaque, KC_DATA_BASE + 2 * c->node + 1, buf, n);
        buf += n;
        len -= n;
    }
}

#ifdef KLIPPER_SIM_CAN_TEST
static int t_checks, t_failed;
static struct { uint32_t id[64]; uint8_t data[64][8]; int len[64], n; uint8_t got[256]; int ngot; } T;

#define CHECK(c) do { t_checks++; if (!(c)) { t_failed++; printf("FAILED line %d: %s\n", __LINE__, #c); } } while (0)

static void t_send(void *o, uint32_t id, const uint8_t *d, int len)
{
    T.id[T.n] = id;
    memcpy(T.data[T.n], d, len);
    T.len[T.n++] = len;
}

static void t_rx(void *o, const uint8_t *b, int len)
{
    memcpy(T.got + T.ngot, b, len);
    T.ngot += len;
}

int main(void)
{
    static const uint8_t uid[12] = { 'n', 'o', 'c', 'r', 'y', '-', 'v', 'm', 0, 0, 1, 0 };
    static const uint8_t want[6] = { 0xef, 0x7f, 0xc2, 0xb7, 0xdf, 0x54 };      /* attach.rs toolhead_uuid(1) */
    const KsCanHw hw = { NULL, t_send, t_rx };
    KsCan c;
    uint8_t set[8] = { 0x01 }, msg[20];
    int i;

    kscan_init(&c, &hw, uid);
    CHECK(!memcmp(c.uuid, want, 6));
    kscan_send(&c, (const uint8_t *)"x", 1);
    CHECK(T.n == 0);                                                    /* no id: says nothing */
    kscan_frame(&c, KC_ADMIN, false, false, (const uint8_t[]){ 0x00 }, 1);
    CHECK(T.n == 1 && T.id[0] == KC_ADMIN_RESP && T.len[0] == 8 && T.data[0][0] == 0x20 && !memcmp(T.data[0] + 1, want, 6) && T.data[0][7] == 1);
    memcpy(set + 1, want, 6);
    set[7] = 4;
    kscan_frame(&c, KC_ADMIN, false, false, set, 8);
    CHECK(c.node == 4);
    kscan_frame(&c, KC_ADMIN, false, false, (const uint8_t[]){ 0x00 }, 1);
    CHECK(T.n == 1);                                                    /* assigned: no answer to the query */
    kscan_frame(&c, 264, false, false, (const uint8_t *)"abc", 3);
    kscan_frame(&c, 266, false, false, (const uint8_t *)"zz", 2);      /* another node's */
    CHECK(T.ngot == 3 && !memcmp(T.got, "abc", 3));
    for (i = 0; i < 20; i++) {
        msg[i] = i;
    }
    kscan_send(&c, msg, 20);
    CHECK(T.n == 4 && T.id[1] == 265 && T.len[1] == 8 && T.len[3] == 4 && T.data[3][3] == 19);
    set[1] ^= 1;                                                        /* another uuid takes node 4 */
    kscan_frame(&c, KC_ADMIN, false, false, set, 8);
    CHECK(c.node == -1);
    kscan_frame(&c, KC_ADMIN, false, false, (const uint8_t[]){ 0x00 }, 1);
    CHECK(T.n == 5 && T.data[4][0] == 0x20);
    printf("%d checks, %d failed\n", t_checks, t_failed);
    return t_failed != 0;
}
#endif
