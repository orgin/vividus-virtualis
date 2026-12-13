#!/usr/bin/env python3
"""guestprof: where the emulated AmigaOS CPU spends its time, sampled through QEMU's monitor.

Python 3.8 or later, standard library only; Linux, macOS and Windows.

  1. In the guest: `pcname` (no arguments) prints "thistask XXXXXXXX".
  2. On the host, while the guest runs the test:
         guestprof.py sample --qmp 127.0.0.1:14450 --thistask XXXXXXXX --seconds 10 --out video.txt
     (or --hmp-unix PATH / --hmp-tcp HOST:PORT for a human monitor). It writes video.txt (one line a
     sample) and video.txt.pcs (every address seen).
  3. In the guest, in the same boot: `pcname RAM:video.txt.pcs >RAM:video.names`.
  4. On the host: guestprof.py report video.txt video.names [other.txt other.names ...]

Each sample stops the virtual machine (QMP "stop", as the monitor's own "stop" command), reads the
CPU's registers and the running task, and lets it go on ("cont"). While it is stopped the guest's
clock stands still, so programs in the guest do not see the pauses; the host's own threads (the
GPU's, for example) go on meanwhile.
"""
import argparse
import collections
import json
import re
import socket
import sys
import time


class Monitor:
    def cmd(self, line):
        raise NotImplementedError


class QMP(Monitor):
    def __init__(self, host, port):
        self.s = socket.create_connection((host, port), timeout=10)
        self.f = self.s.makefile("rb")
        self.n = 0
        self._read()  # greeting
        self._exec("qmp_capabilities")

    def _read(self):
        while True:
            line = self.f.readline()
            if not line:
                raise SystemExit("guestprof: QMP connection closed")
            msg = json.loads(line)
            if "event" not in msg:
                return msg

    def _exec(self, name, args=None):
        self.n += 1
        req = {"execute": name, "id": self.n}
        if args:
            req["arguments"] = args
        self.s.sendall(json.dumps(req).encode() + b"\n")
        while True:
            msg = self._read()
            if msg.get("id") == self.n:
                if "error" in msg:
                    raise SystemExit("guestprof: QMP %s: %s" % (name, msg["error"].get("desc")))
                return msg.get("return")

    def stop(self):
        self._exec("stop")

    def cont(self):
        self._exec("cont")

    def running(self):
        return self._exec("query-status").get("running", False)

    def cmd(self, line):
        return self._exec("human-monitor-command", {"command-line": line})

    def snapshot(self, thistask):
        """stop, info registers and the ThisTask word in one write; the VM stays stopped."""
        reqs = [{"execute": "stop"},
                {"execute": "human-monitor-command", "arguments": {"command-line": "info registers"}}]
        if thistask is not None:
            reqs.append({"execute": "human-monitor-command", "arguments": {"command-line": "x/1wx 0x%x" % thistask}})
        first = self.n + 1
        for r in reqs:
            self.n += 1
            r["id"] = self.n
        self.s.sendall(b"".join(json.dumps(r).encode() + b"\n" for r in reqs))
        got = {}
        while len(got) < len(reqs):
            msg = self._read()
            if "error" in msg:
                raise SystemExit("guestprof: QMP: %s" % msg["error"].get("desc"))
            got[msg.get("id")] = msg.get("return")
        regs = got[first + 1]
        w = words(got[first + 2]) if thistask is not None else []
        return regs, (w[0] if w else 0)


class HMP(Monitor):
    def __init__(self, sock):
        self.s = sock
        self.s.settimeout(10)
        self._until_prompt()

    def _until_prompt(self):
        buf = b""
        while not buf.endswith(b"(qemu) "):
            d = self.s.recv(65536)
            if not d:
                raise SystemExit("guestprof: monitor connection closed")
            buf += d
        return buf.decode("latin-1")

    def cmd(self, line):
        self.s.sendall(line.encode() + b"\n")
        out = self._until_prompt()
        # drop the echoed command line, if any
        i = out.find(line)
        return out[i + len(line):] if i >= 0 else out

    def stop(self):
        self.cmd("stop")

    def cont(self):
        self.cmd("cont")

    def running(self):
        return "running" in self.cmd("info status")

    def snapshot(self, thistask):
        self.stop()
        regs = self.cmd("info registers")
        w = words(self.cmd("x/1wx 0x%x" % thistask)) if thistask is not None else []
        return regs, (w[0] if w else 0)


NIP = re.compile(r"\bNIP\s+([0-9a-fA-F]+)")
LR = re.compile(r"\bLR\s+([0-9a-fA-F]+)")
MSR = re.compile(r"\bMSR\s+([0-9a-fA-F]+)")
SRR0 = re.compile(r"\bSRR0\s+([0-9a-fA-F]+)")
SRR1 = re.compile(r"\bSRR1\s+([0-9a-fA-F]+)")
MSR_DR = 0x10      # data address translation on: the monitor's x reads virtual addresses as AmigaOS sees them
VECTOR_END = 0x3000  # below this: the exception vectors; SRR0/SRR1 say where the CPU came from
WORDS = re.compile(r"^\s*[0-9a-fA-F]+:((?:\s+0x[0-9a-fA-F]+)+)", re.M)


def words(out):
    w = []
    for m in WORDS.finditer(out):
        w += [int(x, 16) for x in m.group(1).split()]
    return w


def plausible(addr, align=1):
    """an address AmigaOS's RAM can have: guestprof follows no other pointer. A monitor read through a
    page table that is not set up can crash QEMU itself (seen with QEMU 10.2's ppc_hash32_xlate)."""
    return 0x1000 <= addr < 0x80000000 and addr % align == 0


def read_name(mon, task):
    """ln_Name of the task's node (struct Node: ln_Name at offset 10), up to 47 characters."""
    if not plausible(task, 2):
        return "?"
    w = words(mon.cmd("x/2wx 0x%x" % (task + 8)))
    if len(w) < 2:
        return "?"
    p = ((w[0] & 0xFFFF) << 16) | (w[1] >> 16)
    if p == 0:
        return "-"
    if not plausible(p):
        return "?"
    w = words(mon.cmd("x/12wx 0x%x" % p))
    b = b"".join(x.to_bytes(4, "big") for x in w)
    b = b.split(b"\0")[0]
    s = b.decode("latin-1")
    return "".join(c if 32 <= ord(c) < 127 and c != "\t" else "?" for c in s) or "-"


def do_sample(a):
    thistask = int(a.thistask, 16) if a.thistask else None
    if thistask is not None and not plausible(thistask, 2):
        raise SystemExit("guestprof: --thistask %s is not an AmigaOS RAM address; use what pcname prints" % a.thistask)
    if a.qmp:
        h, p = a.qmp.rsplit(":", 1)
        mon = QMP(h, int(p))
    elif a.hmp_unix:
        if not hasattr(socket, "AF_UNIX"):  # Windows' Python: no Unix sockets
            raise SystemExit("guestprof: --hmp-unix needs Unix sockets, which this Python lacks; use --qmp or --hmp-tcp")
        s = socket.socket(socket.AF_UNIX)
        s.connect(a.hmp_unix)
        mon = HMP(s)
    elif a.hmp_tcp:
        h, p = a.hmp_tcp.rsplit(":", 1)
        mon = HMP(socket.create_connection((h, int(p)), timeout=10))
    else:
        raise SystemExit("guestprof: give --qmp, --hmp-unix or --hmp-tcp")
    if not mon.running():
        raise SystemExit("guestprof: the virtual machine is not running; not touching it")
    names = {}       # task pointer -> name, read only while data translation is on
    pending = set()  # task pointers seen while it was off (a vector's entry): read at the next chance
    rows = []
    period = 1.0 / a.rate

    def learn(task, msr):
        """read the names of new task pointers; only with data translation on (else x reads physical memory)"""
        if task and task not in names:
            pending.add(task)
        if msr & MSR_DR:
            for t in list(pending):
                names[t] = read_name(mon, t)
                pending.discard(t)

    def field(rx, regs):
        m = rx.search(regs)
        return int(m.group(1), 16) if m else 0
    addrs = set()
    n = 0
    stopped_total = 0.0
    longest = 0.0
    t0 = time.monotonic()
    nxt = t0
    try:
        while True:
            now = time.monotonic()
            if now - t0 >= a.seconds:
                break
            if now < nxt:
                time.sleep(nxt - now)
            nxt += period
            ts = time.monotonic()
            try:
                regs, task = mon.snapshot(thistask)
                learn(task, field(MSR, regs))
            finally:
                mon.cont()
            dt = time.monotonic() - ts
            stopped_total += dt
            longest = max(longest, dt)
            if not NIP.search(regs):
                continue
            pc, lr, msr = field(NIP, regs), field(LR, regs), field(MSR, regs)
            srr0, srr1 = field(SRR0, regs), field(SRR1, regs)
            rows.append((ts - t0, pc, lr, msr, task, srr0, srr1))
            addrs.update((pc, lr))
            if pc < VECTOR_END:
                addrs.add(srr0)
            n += 1
    except KeyboardInterrupt:
        pass
    wall = time.monotonic() - t0
    tries = 0
    while pending and tries < 200:  # names still unread: stop until data translation is on
        tries += 1
        try:
            regs, _ = mon.snapshot(None)
            learn(0, field(MSR, regs))
        finally:
            mon.cont()
        time.sleep(0.005)
    out = open(a.out, "w")
    out.write("# guestprof samples: t pc lr msr task name srr0 srr1; rate %g, seconds %g, thistask %s\n"
              % (a.rate, a.seconds, a.thistask or "-"))
    for t, pc, lr, msr, task, srr0, srr1 in rows:
        name = names.get(task, "?") if task else "-"
        out.write("%.4f\t%08x\t%08x\t%08x\t%08x\t%s\t%08x\t%08x\n" % (t, pc, lr, msr, task, name, srr0, srr1))
    out.write("# %d samples in %.2f s; stopped %.2f s in all (%.1f%%), longest stop %.1f ms\n"
              % (n, wall, stopped_total, 100.0 * stopped_total / wall if wall else 0, longest * 1000))
    out.close()
    with open(a.out + ".pcs", "w") as f:
        for x in sorted(addrs):
            f.write("%08x\n" % x)
    if n and stopped_total / n > 0.015 and a.qmp:
        print("guestprof: each stop took %.0f ms on average; add nodelay=on to QEMU's -qmp option "
              "(-qmp tcp:HOST:PORT,server=on,wait=off,nodelay=on)" % (1000 * stopped_total / n))
    print("guestprof: %d samples in %.2f s; the VM was stopped %.1f%% of the time (longest %.1f ms); "
          "%d addresses in %s.pcs" % (n, wall, 100.0 * stopped_total / wall if wall else 0, longest * 1000,
                                       len(addrs), a.out))


def load_samples(fn):
    s = []
    for line in open(fn, encoding="latin-1"):
        if line.startswith("#") or not line.strip():
            continue
        f = line.rstrip("\n").split("\t")
        # pc, lr, msr, task name, task pointer, srr0, srr1 (srr0/srr1: None in files before they were recorded)
        s.append((int(f[1], 16), int(f[2], 16), int(f[3], 16), f[5] if len(f) > 5 else "-",
                  int(f[4], 16) if len(f) > 4 else 0,
                  int(f[6], 16) if len(f) > 7 else None, int(f[7], 16) if len(f) > 7 else None))
    return s


def fix_names(sets):
    """one name per task pointer: the most frequent real name over all sets (files from before the
    data-translation check could hold "-" for a name read while it was off)"""
    seen = collections.defaultdict(collections.Counter)
    for s, _ in sets:
        for x in s:
            if x[4] and x[3] not in ("-", "?"):
                seen[x[4]][x[3]] += 1
    best = {t: c.most_common(1)[0][0] for t, c in seen.items()}
    return [([x[:3] + (best.get(x[4], x[3]),) + x[4:] for x in s], n) for s, n in sets]


def at_vector(x):
    return x[0] < VECTOR_END


def where(x):
    """the code the time belongs to: for a sample at an exception vector, the address the CPU came from"""
    return x[5] if at_vector(x) and x[5] is not None else x[0]


def state_of(x):
    """the CPU state of that code: for a sample at a vector, the state before the exception (SRR1)"""
    return x[6] if at_vector(x) and x[6] is not None else x[2]


# PowerPC exception vectors (the CPU enters them at these addresses; AmigaOS's handlers start there)
VECTORS = {0x100: "system reset", 0x200: "machine check", 0x300: "DSI (data access)",
           0x400: "ISI (instruction access)", 0x500: "external interrupt", 0x600: "alignment",
           0x700: "program", 0x800: "FP unavailable", 0x900: "decrementer", 0xc00: "system call",
           0xd00: "trace", 0xf00: "performance monitor", 0xf20: "AltiVec unavailable"}


def vector_of(a):
    base = a & ~0xff
    if a < 0x3000:
        for v in (a & ~0x1f, base):  # 0xf20 sits inside the 0xf00 block
            if v in VECTORS:
                return "%x %s" % (v, VECTORS[v])
        return "%x area" % base
    return None


def load_names(fn):
    d = {}
    for line in open(fn, encoding="latin-1"):
        f = line.rstrip("\r\n").split("\t")
        if len(f) >= 4:
            try:
                a = int(f[0], 16)
            except ValueError:
                continue
            if f[1] == "-" and vector_of(a):
                d[a] = ("exception vector", vector_of(a), "-")
            else:
                d[a] = (f[1] if f[1] != "-" else "(no name)", f[3], f[2])
    return d


def mod_of(names, a):
    n = names.get(a)
    return n[0] if n else "?"


def fn_of(names, a):
    n = names.get(a)
    if not n:
        return "? %08x" % a
    if n[1] != "-":
        return "%s %s" % (n[0], n[1])
    # no function name: group by 256-byte block of the module
    try:
        off = int(n[2], 16)
        return "%s +%x" % (n[0], off & ~0xFF)
    except ValueError:
        return n[0]


def table(title, sets, keyf, top):
    """keyf(names, sample) -> key; one column per set, sorted by the mean share."""
    counts = [collections.Counter(keyf(n, x) for x in s) for s, n in sets]
    mean = collections.Counter()
    for i, c in enumerate(counts):
        for k, v in c.items():
            mean[k] += v / max(1, len(sets[i][0]))
    keys = [k for k, _ in mean.most_common(top)]
    print("\n== %s" % title)
    w = max([len(k) for k in keys] + [10])
    print("%-*s %s" % (w, "", " ".join("%9s" % ("set %d" % (i + 1)) for i in range(len(sets)))))
    for k in keys:
        print("%-*s %s" % (w, k, " ".join("%8.1f%%" % (100.0 * c[k] / max(1, len(sets[i][0])))
                                           for i, c in enumerate(counts))))


def cpu_state(msr):
    s = "supervisor" if not (msr & 0x4000) else "user"
    return s + (", interrupts off" if not (msr & 0x8000) else "")


def do_report(a):
    if len(a.files) % 2:
        raise SystemExit("guestprof report: give SAMPLES NAMES pairs")
    sets = fix_names([(load_samples(a.files[i]), load_names(a.files[i + 1])) for i in range(0, len(a.files), 2)])
    for i, (s, names) in enumerate(sets):
        if a.task:
            s = [x for x in s if x[3] == a.task]
        if a.not_task:
            s = [x for x in s if x[3] != a.not_task]
        sets[i] = (s, names)
        print("set %d: %s (%d samples)" % (i + 1, a.files[2 * i], len(s)))
    print("(a sample taken at an exception vector counts for the code the CPU came from, SRR0, where the file has it)")
    table("running task", sets, lambda n, x: x[3], a.top)
    table("CPU state", sets, lambda n, x: cpu_state(state_of(x)), a.top)
    table("exception vector the CPU had just entered", sets,
          lambda n, x: vector_of(x[0]) if at_vector(x) else "(none)", a.top)
    table("module", sets, lambda n, x: mod_of(n, where(x)), a.top)
    table("function (module and function, or module and 256-byte block)", sets,
          lambda n, x: fn_of(n, where(x)), a.top)
    table("function <- caller (from LR)", sets,
          lambda n, x: fn_of(n, where(x)) + "  <-  " + fn_of(n, x[1]), a.top)
    table("task / module", sets, lambda n, x: x[3] + " / " + mod_of(n, where(x)), a.top)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="what", required=True)
    s = sub.add_parser("sample", help="sample the guest's CPU")
    s.add_argument("--qmp", help="HOST:PORT of a QMP socket (-qmp tcp:HOST:PORT,server=on,wait=off)")
    s.add_argument("--hmp-unix", help="path of a human monitor's Unix socket")
    s.add_argument("--hmp-tcp", help="HOST:PORT of a human monitor's TCP socket")
    s.add_argument("--thistask", help="address of SysBase->ThisTask, from pcname without arguments")
    s.add_argument("--seconds", type=float, default=10)
    s.add_argument("--rate", type=float, default=50, help="samples a second (default 50)")
    s.add_argument("--out", required=True)
    r = sub.add_parser("report", help="shares by task, CPU state, module and function")
    r.add_argument("files", nargs="+", help="SAMPLES NAMES [SAMPLES NAMES ...]")
    r.add_argument("--top", type=int, default=25)
    r.add_argument("--task", help="only samples with this task running")
    r.add_argument("--not-task", help="leave out samples with this task running")
    a = ap.parse_args()
    do_sample(a) if a.what == "sample" else do_report(a)


if __name__ == "__main__":
    main()
