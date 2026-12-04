#!/usr/bin/env python3
"""The Creator 5 chip models' register-level tests: the vector files (*.json beside this file)
run against a qemu-system-arm build.

usage: python3 -I tools/n32-vectors/run_vectors.py QEMU_SYSTEM_ARM [VECTOR.json ...] [--record] [-j N]

Each case starts a fresh emulator: machine "printer-boards" with the vector file's board
description, QEMU's qtest accelerator (no processor runs: the steps are the bus master, and the
virtual clock moves only by the steps), the chip's serial line (USART1) and the qtest line on
TCP connections to 127.0.0.1 that QEMU makes to this script (so it runs alike on Linux, macOS
and Windows).  Steps:
  ["w", SIZE, ADDR, VALUE]          write SIZE (1, 2, 4) bytes
  ["r", SIZE, ADDR, EXPECT(, MASK)] read; EXPECT null: only recorded
  ["step", NS]                      advance the virtual clock
  ["in", "HEX"]                     bytes from the printer's system on the chip's serial line
  ["out", "HEX"]                    the bytes the chip has sent on its serial line since the last
                                    "out" / "drain" must be exactly these
  ["out_has", "HEX", MIN]           ... must contain HEX at least MIN times
  ["drain"]                         forget what the chip has sent so far
A vector file may carry "firmware": {"records": [[ADDR, "HEX"], ...]}: written as an Intel HEX
file and given to the machine as its firmware (-kernel).

The files without "cases" are tables of facts, checked here against the repository's own copies
when this script sits in the repository: n32g455-adc-pins.json against host/core/src/cfg.rs
(N32G455_ADC), gd32h737-creator5-routes.json against qemu/hw/arm/gd32h737.c (c5_samples,
c5_motor_timer), tmc2209-frames.json against the TMC2209's CRC.

--record prints the values read (and the serial output) instead of checking them; -j N runs N
cases at once (default 4).  Exit status 0: every case and table passed.  gen_vectors.py (beside
this file) writes the vector files; where an expected value is the model's own design rather
than a vendor document's, its case says "observed".
"""
import concurrent.futures, json, os, re, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))


def ihex(records):
    lines, upper = [], None
    for addr, data in records:
        data = bytes.fromhex(data)
        for off in range(0, len(data), 16):
            a, chunk = addr + off, data[off:off + 16]
            if a >> 16 != upper:
                upper = a >> 16
                rec = bytes([2, 0, 0, 4, upper >> 8, upper & 0xff])
                lines.append(':' + (rec + bytes([-sum(rec) & 0xff])).hex().upper())
            rec = bytes([len(chunk), (a >> 8) & 0xff, a & 0xff, 0]) + chunk
            lines.append(':' + (rec + bytes([-sum(rec) & 0xff])).hex().upper())
    lines.append(':00000001FF')
    return '\n'.join(lines) + '\n'


def listener():
    l = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    l.bind(('127.0.0.1', 0))
    l.listen(1)
    l.settimeout(0.1)
    return l


class Emu:
    def __init__(self, qemu, desc, firmware, tmp, extra):
        self.tmp = tmp
        desc_path = os.path.join(tmp, 'desc.json')
        with open(desc_path, 'w') as f:
            json.dump(desc, f)
        lq, ls = listener(), listener()
        args = [qemu, '-M', 'printer-boards,desc=' + desc_path + extra, '-accel', 'qtest',
                '-qtest', 'tcp:127.0.0.1:%d,nodelay=on' % lq.getsockname()[1],
                '-display', 'none', '-nodefaults',
                '-chardev', 'socket,id=s0,host=127.0.0.1,port=%d,nodelay=on' % ls.getsockname()[1],
                '-serial', 'chardev:s0']
        if firmware:
            fw = os.path.join(tmp, 'fw.hex')
            with open(fw, 'w') as f:
                f.write(ihex(firmware['records']))
            args += ['-kernel', fw]
        self.log = open(os.path.join(tmp, 'qemu.log'), 'w')
        # bytes from the printer straight to the chip, not held until the virtual clock reaches the
        # host's time of their coming (the virtual clock moves only by "step" here)
        env = dict(os.environ, SCRIBBLER_LINE_HOLD='0')
        self.p = subprocess.Popen(args, stdout=self.log, stderr=subprocess.STDOUT, env=env)
        try:
            self.q = self._accept(lq)
            self.s = self._accept(ls)
        except BaseException:
            self.close()
            raise
        finally:
            lq.close()
            ls.close()
        self.q.settimeout(5)
        self.s.settimeout(0.02)
        self.qbuf, self.got = b'', b''

    def _accept(self, l):
        end = time.time() + 10
        while True:
            try:
                c, _ = l.accept()
                c.setblocking(True)
                c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                return c
            except socket.timeout:
                if time.time() > end or self.p.poll() is not None:
                    self.log.flush()
                    with open(os.path.join(self.tmp, 'qemu.log')) as f:
                        said = f.read().strip()
                    raise RuntimeError('the emulator did not start' + (': ' + said if said else ''))

    def cmd(self, line):
        self.q.sendall((line + '\n').encode())
        while b'\n' not in self.qbuf:
            b = self.q.recv(4096)
            if not b:
                raise RuntimeError('%s: the emulator closed its qtest line' % line)
            self.qbuf += b
        reply, self.qbuf = self.qbuf.split(b'\n', 1)
        reply = reply.decode()
        if not reply.startswith('OK'):
            raise RuntimeError('%s -> %s' % (line, reply))
        return reply

    def serial_poll(self):
        # (QEMU stops polling a serial line while the chip cannot take a byte, and looks again
        # only when its main loop turns: two harmless commands, a little apart, make it turn)
        for _ in range(2):
            time.sleep(0.03)
            self.cmd('readb 0x20000000')
        while True:
            try:
                b = self.s.recv(4096)
            except socket.timeout:
                return
            if not b:
                return
            self.got += b

    def close(self):
        if self.p.poll() is None:
            self.p.kill()
        self.p.wait()
        for c in ('q', 's'):
            if hasattr(self, c):
                getattr(self, c).close()
        self.log.close()


def run_case(qemu, vec, case, record):
    names = {1: 'b', 2: 'w', 4: 'l'}
    fails, out = [], []
    with tempfile.TemporaryDirectory() as tmp:
        try:
            e = Emu(qemu, case.get('desc', vec['desc']), case.get('firmware', vec.get('firmware')), tmp,
                    case.get('machine_opts', vec.get('machine_opts', '')))
        except (OSError, RuntimeError) as x:
            return ['%s' % x], out
        try:
            for i, st in enumerate(case['steps']):
                op = st[0]
                if op == 'w':
                    e.cmd('write%s 0x%x 0x%x' % (names[st[1]], st[2], st[3]))
                elif op == 'r':
                    v = int(e.cmd('read%s 0x%x' % (names[st[1]], st[2])).split()[1], 16)
                    mask = st[4] if len(st) > 4 else (1 << (8 * st[1])) - 1
                    out.append('step %d: read%s 0x%x = 0x%x' % (i, names[st[1]], st[2], v))
                    if not record and st[3] is not None and (v & mask) != (st[3] & mask):
                        fails.append('step %d: read 0x%x = 0x%x, expected 0x%x (mask 0x%x)' % (i, st[2], v, st[3], mask))
                elif op == 'step':
                    e.cmd('clock_step %d' % st[1])
                elif op == 'in':
                    e.s.sendall(bytes.fromhex(st[1]))
                    e.serial_poll()
                elif op in ('out', 'out_has', 'drain'):
                    e.serial_poll()
                    out.append('step %d: serial out %s' % (i, e.got.hex()))
                    if op == 'out' and not record and e.got != bytes.fromhex(st[1]):
                        fails.append('step %d: serial %s, expected %s' % (i, e.got.hex(), st[1]))
                    if op == 'out_has' and not record and e.got.count(bytes.fromhex(st[1])) < st[2]:
                        fails.append('step %d: serial %s has %s fewer than %d times' % (i, e.got.hex(), st[1], st[2]))
                    e.got = b''
                else:
                    fails.append('step %d: unknown step %r' % (i, st))
                    break
        except (OSError, RuntimeError) as x:
            fails.append('step %d: %s' % (i, x))
        finally:
            e.close()
    return fails, out


# ---- the tables ----

def tmc_crc(data):
    """The TMC2209's datagram CRC: CRC-8, polynomial x^8 + x^2 + x + 1, each byte's bits LSB first."""
    crc = 0
    for byte in data:
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xff if (crc >> 7) ^ (byte & 1) else (crc << 1) & 0xff
            byte >>= 1
    return crc


def source(*parts):
    path = os.path.join(REPO, *parts)
    if not os.path.isfile(path):
        return None
    with open(path, encoding='utf-8') as f:
        return f.read()


def check_table(name, vec):
    """(failures, None) or (None, why it was skipped)"""
    fails = []
    if 'frames' in vec:
        for fr in vec['frames']:
            for key in ('request', 'reply'):
                d = bytes.fromhex(fr[key])
                if d and tmc_crc(d[:-1]) != d[-1] and 'bad CRC' not in fr['what']:
                    fails.append('%s: %s %s has a wrong CRC' % (fr['what'], key, fr[key]))
        c = vec['crc_check']
        if '%02x' % tmc_crc(bytes.fromhex(c['input'])) != c['crc']:
            fails.append('crc_check: %s' % c)
        return fails, None
    if 'table' in vec:
        text = source('host', 'core', 'src', 'cfg.rs')
        if text is None:
            return None, 'host/core/src/cfg.rs not beside'
        m = re.search(r'const N32G455_ADC: \[\(&str, i64, i64\); \d+\] = \[(.*?)\];', text, re.S)
        if not m:
            return ['N32G455_ADC not found in cfg.rs'], None
        ours = [(p, int(u), int(i)) for p, u, i in re.findall(r'\("(\w+)", (\d+), (\d+)\)', m.group(1))]
        want = [(r['pin'], r['converter'], r['input']) for r in vec['table']]
        if sorted(ours) != sorted(want):
            fails.append('cfg.rs N32G455_ADC differs: only there %s, only here %s'
                         % (sorted(set(ours) - set(want)), sorted(set(want) - set(ours))))
        for r in vec['table']:
            if r['channel'] != 32 * r['converter'] + r['input']:
                fails.append('%s: channel %d is not 32 * converter + input' % (r['pin'], r['channel']))
        return fails, None
    if 'routes' in vec:
        text = source('qemu', 'hw', 'arm', 'gd32h737.c')
        if text is None:
            return None, 'qemu/hw/arm/gd32h737.c not beside'
        m = re.search(r'c5_samples\[\] = \{(.*?)\};', text, re.S)
        t = re.search(r'c5_motor_timer\[3\] = \{(.*?)\};', text)
        if not m or not t:
            return ['c5_samples / c5_motor_timer not found in gd32h737.c'], None
        motors = ['PJ0', 'PJ4', 'PJ8']                  # the motors' step "pins", in the model's order
        ours = []
        for ch, adc, ins, dma, mot in re.findall(r'\{ *(-?\d+), *(-?\d+), *(true|false), *(-?\d+), *(-?\d+) *\}', m.group(1)):
            ours.append({'timer4_channel': int(ch), 'converter': int(adc),
                         'group': 'inserted' if ins == 'true' else 'routine',
                         'dma0_channel': None if int(dma) < 0 else int(dma),
                         'motor': None if int(mot) < 0 else motors[int(mot)]})
        if ours != vec['routes']:
            fails.append('gd32h737.c c5_samples differs: %s' % ours)
        timers = {motors[i]: 'TIMER' + x.strip()[1:] for i, x in enumerate(t.group(1).split(','))}
        if timers != vec['motor_timers']:
            fails.append('gd32h737.c c5_motor_timer differs: %s' % timers)
        return fails, None
    return None, 'nothing to check'


def main():
    argv, jobs, files = sys.argv[1:], 4, []
    record = '--record' in argv
    i = 0
    while i < len(argv):
        a = argv[i]
        if a == '-j' and i + 1 < len(argv):
            jobs, i = int(argv[i + 1]), i + 1
        elif a.startswith('-j') and a[2:].isdigit():
            jobs = int(a[2:])
        elif not a.startswith('-'):
            files.append(a)
        i += 1
    if not files or '-h' in argv or '--help' in argv:
        sys.exit(__doc__.strip())
    qemu, files = files[0], files[1:]
    if not os.path.isfile(qemu):
        sys.exit('%s: no such program' % qemu)
    if not files:
        files = sorted(os.path.join(HERE, f) for f in os.listdir(HERE) if f.endswith('.json'))
    start = time.time()
    total = bad = 0
    work = []
    for path in files:
        with open(path, encoding='utf-8') as f:
            vec = json.load(f)
        name = os.path.basename(path)
        if 'cases' not in vec:
            fails, skipped = check_table(name, vec)
            total += 1
            print('%-6s %s (table)%s' % ('skip' if skipped else 'ok' if not fails else 'FAIL', name,
                                         ': ' + skipped if skipped else ''))
            for fl in fails or []:
                print('         ' + fl)
            bad += bool(fails)
            continue
        for case in vec['cases']:
            work.append((name, vec, case))
    with concurrent.futures.ThreadPoolExecutor(max(1, jobs)) as pool:
        results = [pool.submit(run_case, qemu, vec, case, record) for _, vec, case in work]
        for (name, vec, case), r in zip(work, results):
            fails, out = r.result()
            total += 1
            status = 'RECORD' if record else ('ok' if not fails else 'FAIL')
            print('%-6s %s / %s' % (status, name, case['id']))
            if record:
                for o in out:
                    print('         ' + o)
            for fl in fails:
                print('         ' + fl)
            bad += bool(fails)
    print('%d checked (%d cases, %d tables), %d failed, %.1f s' % (total, len(work), total - len(work), bad, time.time() - start))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
