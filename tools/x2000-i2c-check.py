#!/usr/bin/env python3
"""Register-level checks of the X2000 / X2600 boards' I2C controllers (QEMU's DesignWare I2C
model, hw/i2c/designware_i2c.c with this repository's patch) against the devices on their buses.

usage: python3 -I tools/x2000-i2c-check.py QEMU_SYSTEM_MIPSEL

Each machine ("creator5": the touch chip at 0x14 on I2C0; "k1": the touch chip at 0x14 on I2C4,
the configuration memory at 0x50 on I2C2) starts with QEMU's qtest accelerator (no processor
runs; this script is the bus master) and its qtest line on a TCP connection to 127.0.0.1 that
QEMU makes to this script, so it runs alike on Linux, macOS and Windows.

What is checked is the DW_apb_i2c databook's behaviour that drivers rely on:
- with IC_CON.IC_RESTART_EN a change of direction (a read command after writes, a write after
  reads) is a repeated START by itself, the RESTART bit of IC_DATA_CMD forces one; without
  IC_RESTART_EN either is a STOP and a START
- a STOP leaves the master idle and the next command starts a new transfer; the controller stays
  enabled, TX_EMPTY follows the (empty) TX FIFO and is not cleared by the STOP
- IC_STATUS: RFNE / RFF follow the RX FIFO, MST_ACTIVITY a transfer under way
- a transmit abort keeps the controller enabled, IC_TX_ABRT_SOURCE clears with IC_CLR_TX_ABRT
- the Ingenic SoCs' FIFOs hold 64 entries (IC_COMP_PARAM_1, IC_RX_TL, RX_OVER)
Exit status 0: every check passed.
"""
import os, socket, subprocess, sys, tempfile, time

I2C_BASE = 0x10050000
CON, TAR, DC, INTST, INTM, RAW, RXTL, TXTL = 0x00, 0x04, 0x10, 0x2c, 0x30, 0x34, 0x38, 0x3c
CINTR, CRXUF, CTXABRT, CSTP, CSTT, ENB, STA = 0x40, 0x44, 0x54, 0x60, 0x64, 0x6c, 0x70
TXFLR, RXFLR, TXABRT, ENSTA, PARAM1 = 0x74, 0x78, 0x80, 0x9c, 0xf4
# IC_DATA_CMD
READ, STOP, RESTART = 1 << 8, 1 << 9, 1 << 10
# interrupt bits
I_RX_UNDER, I_RX_OVER, I_RX_FULL, I_TX_EMPTY, I_TX_ABRT = 1 << 0, 1 << 1, 1 << 2, 1 << 4, 1 << 6
I_STOP_DET, I_START_DET, I_RESTART_DET = 1 << 9, 1 << 10, 1 << 12
# IC_STATUS
S_ACT, S_TFNF, S_TFE, S_RFNE, S_RFF, S_MST = 1 << 0, 1 << 1, 1 << 2, 1 << 3, 1 << 4, 1 << 5
# IC_CON: master, fast speed, slave disabled, with / without IC_RESTART_EN
CON_RESTART, CON_NO_RESTART = 0x65, 0x45


class Emu:
    def __init__(self, qemu, machine, tmp):
        l = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        l.bind(('127.0.0.1', 0))
        l.listen(1)
        l.settimeout(0.1)
        self.log = open(os.path.join(tmp, machine + '.log'), 'w')
        self.p = subprocess.Popen([qemu, '-M', machine, '-accel', 'qtest',
                                   '-qtest', 'tcp:127.0.0.1:%d,nodelay=on' % l.getsockname()[1],
                                   '-display', 'none', '-nodefaults'],
                                  stdout=self.log, stderr=subprocess.STDOUT)
        end = time.time() + 20
        try:
            while True:
                try:
                    self.q, _ = l.accept()
                    break
                except socket.timeout:
                    if time.time() > end or self.p.poll() is not None:
                        raise RuntimeError('%s: the emulator did not start' % machine)
        finally:
            l.close()
        self.q.setblocking(True)
        self.q.settimeout(10)
        self.buf = b''

    def cmd(self, line):
        self.q.sendall((line + '\n').encode())
        while b'\n' not in self.buf:
            b = self.q.recv(4096)
            if not b:
                raise RuntimeError('%s: the emulator closed its qtest line' % line)
            self.buf += b
        reply, self.buf = self.buf.split(b'\n', 1)
        reply = reply.decode()
        if not reply.startswith('OK'):
            raise RuntimeError('%s -> %s' % (line, reply))
        return reply

    def close(self):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait()
        if hasattr(self, 'q'):
            self.q.close()
        self.log.close()


class Bus:
    def __init__(self, emu, n):
        self.e, self.base = emu, I2C_BASE + n * 0x1000

    def w(self, reg, v):
        self.e.cmd('writel 0x%x 0x%x' % (self.base + reg, v))

    def r(self, reg):
        return int(self.e.cmd('readl 0x%x' % (self.base + reg)).split()[1], 16)

    def setup(self, tar, con=CON_RESTART):
        self.w(ENB, 0)
        self.w(CON, con)
        self.w(TAR, tar)
        self.w(INTM, 0)
        self.w(ENB, 1)
        self.r(CINTR)

    def take(self, n):
        return bytes(self.r(DC) & 0xff for _ in range(n))


fails, passed = [], [0]


def check(what, ok, got=None):
    if ok:
        passed[0] += 1
    else:
        fails.append(what + ('' if got is None else ' (got %r)' % (got,)))


def reg_read(bus, reg, n, restart_bit=False):
    """Ingenic SDK style: the register's address, then n read commands (the last with STOP)."""
    bus.w(DC, reg >> 8)
    bus.w(DC, reg & 0xff)
    for i in range(n):
        bus.w(DC, READ | (RESTART if restart_bit and i == 0 else 0) | (STOP if i == n - 1 else 0))
    return bus.take(n)


def creator5(e):
    b = Bus(e, 0)
    p = b.r(PARAM1)
    check('creator5: IC_COMP_PARAM_1 says 64-entry FIFOs', (p >> 8) & 0xff == 63 and (p >> 16) & 0xff == 63, hex(p))
    b.setup(0x14)
    check('enabled: IC_ENABLE_STATUS.IC_EN', b.r(ENSTA) & 1 == 1)
    check('enabled, idle: IC_STATUS = TFE | TFNF', b.r(STA) == S_TFE | S_TFNF, hex(b.r(STA)))
    check('enabled: TX_EMPTY', b.r(RAW) & I_TX_EMPTY)
    check('enabled: no START yet', not b.r(RAW) & I_START_DET)

    # the SDK driver: no RESTART bit, the direction change makes the repeated START
    b.w(RXTL, 2)
    b.w(DC, 0x81)
    b.w(DC, 0x40)
    check('a transfer under way: MST_ACTIVITY', b.r(STA) & (S_MST | S_ACT) == S_MST | S_ACT, hex(b.r(STA)))
    check('a transfer under way: START_DET', b.r(RAW) & I_START_DET)
    b.r(CINTR)
    for i in range(3):
        b.w(DC, READ | (STOP if i == 2 else 0))
    raw = b.r(RAW)
    check('direction change: a repeated START (START_DET), no STOP before it', raw & I_START_DET and raw & I_STOP_DET, hex(raw))
    check('master restart: no RESTART_DET (a slave-mode interrupt)', not raw & I_RESTART_DET, hex(raw))
    check('three read: RXFLR 3', b.r(RXFLR) == 3, b.r(RXFLR))
    check('RX_FULL above IC_RX_TL', raw & I_RX_FULL, hex(raw))
    check('STOP: TX_EMPTY stays (the TX FIFO is empty)', raw & I_TX_EMPTY, hex(raw))
    sta = b.r(STA)
    check('after the STOP: RFNE, the master idle', sta & (S_RFNE | S_MST | S_ACT | S_RFF) == S_RFNE, hex(sta))
    got = b.take(3)
    check('auto repeated START: the chip name "911" read after the address', got == b'911', got)
    check('FIFO taken: RXFLR 0, RFNE clear, RX_FULL clear',
          b.r(RXFLR) == 0 and not b.r(STA) & S_RFNE and not b.r(RAW) & I_RX_FULL)
    check('no underflow', not b.r(RAW) & I_RX_UNDER)
    check('still enabled after the STOP', b.r(ENSTA) & 1)

    # FlashForge's driver: the RESTART bit on the first read; again without re-enabling
    got = reg_read(b, 0x8140, 3, restart_bit=True)
    check('RESTART bit: "911" (a new transfer after the STOP, no re-enable)', got == b'911', got)
    b.r(CINTR)
    b.w(DC, READ | STOP)
    check('a read command alone after a STOP: a START, one byte read',
          b.r(RAW) & I_START_DET and b.r(RXFLR) == 1, (hex(b.r(RAW)), b.r(RXFLR)))
    b.take(1)

    # a write after reads: a repeated START by itself, the chip takes a new register address
    want = reg_read(b, 0x8047, 2)
    b.r(CINTR)
    b.w(DC, 0x81)
    b.w(DC, 0x40)
    b.w(DC, READ)
    b.w(DC, 0x80)
    b.w(DC, 0x47)
    b.w(DC, READ)
    b.w(DC, READ | STOP)
    got = b.take(3)
    check('write after read: repeated START, then reads from the new address', got == b'9' + want, (got, want))

    # without IC_RESTART_EN a change of direction is a STOP and a START
    b.setup(0x14, CON_NO_RESTART)
    b.w(DC, 0x81)
    b.w(DC, 0x40)
    check('no STOP yet', not b.r(RAW) & I_STOP_DET)
    b.w(DC, READ)
    check('IC_RESTART_EN = 0: the direction change is a STOP ...', b.r(RAW) & I_STOP_DET)
    check('... and a START (a transfer under way)', b.r(STA) & S_MST)
    b.w(DC, READ | STOP)
    got = b.take(2)
    check('IC_RESTART_EN = 0: "91"', got == b'91', got)
    b.r(CSTP)
    b.w(DC, 0x81)
    b.w(DC, 0x40)
    b.w(DC, READ | RESTART)
    check('IC_RESTART_EN = 0: the RESTART bit is a STOP and a START', b.r(RAW) & I_STOP_DET and b.r(STA) & S_MST)
    b.w(DC, READ | STOP)
    got = b.take(2)
    check('... "91"', got == b'91', got)

    # an address nobody answers: abort, the controller stays enabled
    b.setup(0x33)
    b.r(CINTR)
    b.w(DC, 0x00)
    raw = b.r(RAW)
    check('NACK on the address: TX_ABRT, 7B_ADDR_NOACK', raw & I_TX_ABRT and b.r(TXABRT) & 1, hex(raw))
    check('NACK: the STOP after it (STOP_DET), the master idle', raw & I_STOP_DET and not b.r(STA) & S_MST)
    check('abort: the controller stays enabled', b.r(ENSTA) & 1)
    b.w(TAR, 0x14)
    b.w(DC, 0x81)
    check('abort: the TX FIFO is held until IC_CLR_TX_ABRT', not b.r(STA) & S_MST)
    b.r(CTXABRT)
    check('IC_CLR_TX_ABRT clears IC_TX_ABRT_SOURCE and TX_ABRT', b.r(TXABRT) == 0 and not b.r(RAW) & I_TX_ABRT)
    got = reg_read(b, 0x8140, 3)
    check('after the abort, without re-enabling: "911"', got == b'911', got)

    # interrupts: what is unmasked shows in IC_INTR_STAT
    b.w(INTM, I_RX_FULL | I_TX_ABRT | I_STOP_DET)
    b.w(RXTL, 0)
    b.r(CINTR)
    b.w(DC, 0x81)
    b.w(DC, 0x4e)
    b.w(DC, READ | STOP)
    check('IC_INTR_STAT: RX_FULL | STOP_DET', b.r(INTST) == I_RX_FULL | I_STOP_DET, hex(b.r(INTST)))
    b.take(1)
    b.r(CSTP)
    check('taken and cleared: IC_INTR_STAT 0 (the line low)', b.r(INTST) == 0, hex(b.r(INTST)))
    b.w(INTM, 0)

    # 64-entry RX FIFO
    b.w(RXTL, 63)
    check('IC_RX_TL takes 63', b.r(RXTL) == 63, b.r(RXTL))
    b.w(DC, 0x80)
    b.w(DC, 0x40)
    for i in range(64):
        b.w(DC, READ | (STOP if i == 63 else 0))
    check('64 read: RXFLR 64, RFF, RX_FULL, no RX_OVER',
          b.r(RXFLR) == 64 and b.r(STA) & S_RFF and b.r(RAW) & I_RX_FULL and not b.r(RAW) & I_RX_OVER,
          (b.r(RXFLR), hex(b.r(STA)), hex(b.r(RAW))))
    b.w(DC, READ | STOP)
    check('a 65th: RX_OVER', b.r(RAW) & I_RX_OVER)
    b.take(64)

    # disabled in the middle of a transfer: it ends; the next starts afresh
    b.w(DC, 0x81)
    b.w(DC, 0x40)
    b.w(ENB, 0)
    check('disabled: IC_EN 0, the master idle', b.r(ENSTA) & 1 == 0 and not b.r(STA) & S_MST)
    b.w(ENB, 1)
    got = reg_read(b, 0x8140, 3)
    check('re-enabled after a cut transfer: "911"', got == b'911', got)


def k1(e):
    t = Bus(e, 4)
    t.setup(0x14)
    got = reg_read(t, 0x8140, 3)
    check('k1 I2C4 touch chip: "911" (auto repeated START)', got == b'911', got)
    got = reg_read(t, 0x8140, 3, restart_bit=True)
    check('k1 I2C4 touch chip: "911" (RESTART bit)', got == b'911', got)
    m = Bus(e, 2)
    m.setup(0x50)
    m.w(DC, 0x10)
    m.w(DC, 0xa5)
    m.w(DC, 0x5a | STOP)
    m.w(DC, 0x10)
    m.w(DC, READ)
    m.w(DC, READ | STOP)
    got = m.take(2)
    check('k1 I2C2 memory: written, read back with an auto repeated START', got == b'\xa5\x5a', got)
    m.w(DC, 0x10)
    m.w(DC, READ | RESTART)
    m.w(DC, READ | STOP)
    got = m.take(2)
    check('k1 I2C2 memory: read back with the RESTART bit', got == b'\xa5\x5a', got)
    m.setup(0x50, CON_NO_RESTART)
    m.w(DC, 0x11)
    m.w(DC, READ | STOP)
    got = m.take(1)
    check('k1 I2C2 memory: IC_RESTART_EN = 0, STOP and START', got == b'\x5a', got)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory() as tmp:
        for machine, fn in (('creator5', creator5), ('k1', k1)):
            e = Emu(sys.argv[1], machine, tmp)
            try:
                fn(e)
            except (OSError, RuntimeError) as x:
                fails.append('%s: %s' % (machine, x))
            finally:
                e.close()
    for f in fails:
        print('FAIL', f)
    print('%d passed, %d failed' % (passed[0], len(fails)))
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
