#!/usr/bin/env python3
"""cpu_path_budget: CPU packet-path cost budget for the CMIC DMA ports (#203).

Usage: scripts/cpu_path_budget.py ops                  per-op costs (us48_costbench.ko: syncs, uncached/AXI/PCIe reads, copies)
       scripts/cpu_path_budget.py blast [--ms 2000]   raw-frame pps, 60 B and 1514 B, unit 0 (ge16->ge17) and unit 1 (ge41->ge40)
       scripts/cpu_path_budget.py tcp [--mb 20]       TCP over the same loops (receiver in a netns), with the CPU split
       scripts/cpu_path_budget.py lo [--mb 20]        same dd | nc over a netns loopback, MTU 1500, offloads off (stack + tools, no driver)
- blast/tcp per run: pps/Mb/s, /proc/stat split (user/sys/irq/softirq/idle %), NET_RX/NET_TX softirq and us48-cmic-dma
  IRQ deltas, softnet drops/squeeze, per-frame CPU time. Ports leave br0 for the run and are put back (master + admin state).
- Board lock: refuses while tmp/board-busy-mgmt exists; holds tmp/board-busy-budget while it runs. Stops if any hwmon temp >= 105 C.
- Needs on the board: /tmp/pktblast (tools/pktblast.c), /tmp/us48_costbench.ko (kernel/us48-costbench); copied here if absent.
Log: tmp/logs/cpu_path_budget.log
"""
import argparse
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _ipreg  # noqa: E402
from _cli import help_guard  # noqa: E402
from lx import OPTS  # noqa: E402
import hwdb  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/cpu_path_budget.log"
BUSY_OTHER = ROOT / "tmp/board-busy-mgmt"
BUSY_MINE = ROOT / "tmp/board-busy-budget"
FILES = {"/tmp/pktblast": ROOT / "tmp/rootfs/tools-bin/pktblast",
         "/tmp/us48_costbench.ko": ROOT / "kernel/us48-costbench/us48_costbench.ko"}
_DB = hwdb.lite()
# loop cables (hwdb/board/ports.toml), TX first: unit 0 GPHY->octal end, unit 1 octal->GPHY end
_LP = _DB.loop_pairs()
PAIRS = ((_DB.netdev(_LP[0][1]), _DB.netdev(_LP[0][2])), (_DB.netdev(_LP[1][2]), _DB.netdev(_LP[1][1])))
TEMP_STOP_MC = 105000
# copper AN after admin up / netns move (#57 measured, x1.25) + 1 s ssh poll granularity; expiry = FAIL
LINK_S = 6.5
ST = "/tmp/cpb"
# holder process for a netns; the wait (bounded spin, ~ms) stops nsenter from racing unshare into the root ns
NS_HOLD = ("rm -f {st}/{n}.hold; mkfifo {st}/{n}.hold; "
           "setsid unshare -n sh -c 'read x <> {st}/{n}.hold' </dev/null >/dev/null 2>&1 & echo $! > {st}/{n}.pid; "
           "i=0; while [ \"$(readlink /proc/$(cat {st}/{n}.pid)/ns/net)\" = \"$(readlink /proc/1/ns/net)\" ] && [ $i -lt 2000 ]; "
           "do i=$((i+1)); done; [ $i -lt 2000 ] || echo NS_FAIL; ")


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as fh:
        fh.write(line + "\n")


def sh(cmd, timeout=15):
    """15 s: one ssh round trip (~1 s) + short board commands; expiry raises (caller logs)."""
    r = subprocess.run(["ssh", *OPTS, f"root@{_ipreg.ip('us48-boot')}", cmd], capture_output=True, text=True, timeout=timeout)
    return (r.stdout + r.stderr).strip()


def put(remote, local):
    if sh(f"test -e {remote} && echo y") != "y":
        subprocess.run(["scp", "-O", *OPTS, str(local), f"root@{_ipreg.ip('us48-boot')}:{remote}"], check=True, timeout=30)


def temp_check():
    t = [int(x) for x in sh("cat /sys/class/hwmon/*/temp*_input").split() if x.lstrip("-").isdigit()]
    if t and max(t) >= TEMP_STOP_MC:
        raise RuntimeError(f"STOP: hwmon max {max(t)} mC >= {TEMP_STOP_MC}")
    return max(t) if t else -1


SNAP = ("head -1 /proc/stat; grep -E 'NET_RX|NET_TX' /proc/softirqs | tr -s ' ' | cut -d' ' -f3 | tr '\\n' ' '; echo; "
        "grep us48-cmic /proc/interrupts | tr -s ' ' | cut -d' ' -f3 | tr '\\n' ' '; echo; "
        "head -1 /proc/net/softnet_stat | cut -d' ' -f2,3")


def snap(text):
    ln = text.splitlines()
    cpu = [int(x) for x in ln[0].split()[1:8]]
    return {"cpu": cpu, "sirq": [int(x) for x in ln[1].split()], "irq": [int(x) for x in ln[2].split()],
            "snet": [int(x, 16) for x in ln[3].split()]}


def split(a, b, secs, frames):
    """CPU % per /proc/stat class and us of CPU per frame (busy only)."""
    d = [y - x for x, y in zip(a["cpu"], b["cpu"])]
    tot = max(1, sum(d))
    names = ("user", "nice", "sys", "idle", "iow", "irq", "sirq")
    pct = {n: 100 * v / tot for n, v in zip(names, d)}
    busy_s = secs * (1 - (d[3] + d[4]) / tot)
    out = " ".join(f"{n} {pct[n]:.0f}%" for n in ("user", "sys", "irq", "sirq", "idle"))
    sirq = [y - x for x, y in zip(a["sirq"], b["sirq"])]
    irq = [y - x for x, y in zip(a["irq"], b["irq"])]
    snet = [y - x for x, y in zip(a["snet"], b["snet"])]
    per = f"{busy_s * 1e6 / frames:.1f} us CPU/frame" if frames else "n/a"
    return (f"{out} | {per} | NET_TX {sirq[0]} NET_RX {sirq[1]} softirqs, dma irqs {irq}, "
            f"frames/NET_RX {frames / max(1, sirq[1]):.1f} | softnet drop {snet[0]} squeeze {snet[1]}"), pct


def ports_prep(names):
    """Ports out of br0, admin up, carrier; returns their prior state for restore."""
    prior = {}
    for n in names:
        o = sh(f"ip -o link show {n}")
        prior[n] = ("master br0" in o, ",UP" in o or "<UP" in o)
    sh("; ".join(f"ip link set {n} nomaster; ip link set {n} up" for n in names))
    t0 = time.monotonic()
    while time.monotonic() - t0 < LINK_S:
        if sh(" ".join(f"cat /sys/class/net/{n}/carrier;" for n in names)).split() == ["1"] * len(names):
            return prior
    raise RuntimeError(f"carrier {names}: not up in {LINK_S} s")


def ports_restore(prior):
    cmd = []
    for n, (br, up) in prior.items():
        cmd.append(f"ip link set {n} {'up' if up else 'down'}")
        if br:
            cmd.append(f"ip link set {n} master br0")
    log("restore: " + sh("; ".join(c + " 2>&1" for c in cmd) + "; echo done"))


def rxcount(n, ns=""):
    return int(sh(f"{ns} cat /proc/net/dev | grep ' {n}:' | tr -s ' ' | cut -d: -f2 | cut -d' ' -f3"))


def do_ops():
    put("/tmp/us48_costbench.ko", FILES["/tmp/us48_costbench.ko"])
    log("ops:\n" + sh("rmmod us48_costbench 2>/dev/null; insmod /tmp/us48_costbench.ko && "
                     "cat /sys/module/us48_costbench/parameters/run; rmmod us48_costbench"))


def do_blast(ms):
    put("/tmp/pktblast", FILES["/tmp/pktblast"])
    for tx, rx in PAIRS:
        prior = ports_prep([tx, rx])
        try:
            for size in (60, 1514):
                temp = temp_check()
                r0 = rxcount(rx)
                out = sh(f"{SNAP}; /tmp/pktblast {tx} {size} {ms}; {SNAP}", timeout=ms / 1000 * 1.25 + 10)
                r1 = rxcount(rx)
                ln = out.splitlines()
                a, b, res = snap("\n".join(ln[:4])), snap("\n".join(ln[-4:])), ln[4]
                secs = float(res.split(" ms ")[1].split()[0]) / 1000
                sent = int(res.split(" sent ")[1].split()[0])
                rxn = r1 - r0
                info, _ = split(a, b, secs, sent + rxn)
                log(f"blast {tx}->{rx} {size} B: {res} | rx {rxn} = {rxn / secs:.0f} pps "
                    f"{rxn * size * 8 / secs / 1e6:.1f} Mb/s | {info} (per tx+rx frame) | temp {temp} mC")
        finally:
            ports_restore(prior)


def do_tcp(mb):
    for tx, rx in PAIRS:
        prior = ports_prep([tx, rx])
        ns = f"nsenter -t $(cat {ST}/B.pid) -n"
        try:
            if "NS_FAIL" in sh(f"mkdir -p {ST}; " + NS_HOLD.format(st=ST, n="B")):
                raise RuntimeError("netns B not created")
            sh(f"ip link set {rx} down; ip link set {rx} netns $(cat {ST}/B.pid); "
               f"{ns} sh -c 'ip link set lo up; ip addr add 10.48.203.2/24 dev {rx}; ip link set {rx} up'; "
               f"ip addr add 10.48.203.1/24 dev {tx}")
            t0 = time.monotonic()
            while "LOWER_UP" not in sh(f"{ns} ip -o link show {rx}"):	# sysfs under nsenter -n is still the root ns
                if time.monotonic() - t0 > LINK_S:
                    raise RuntimeError(f"carrier {rx} in netns: not up in {LINK_S} s")
            sh(f"{ns} ping -c 2 -w 3 10.48.203.2 >/dev/null; ping -c 2 -w 3 10.48.203.2 >/dev/null")
            for _ in range(2):
                temp = temp_check()
                sh(f"({ns} sh -c 'nc -l -p 5203 > /dev/null' > /dev/null 2>&1 &)")
                tx0, rx0 = int(sh(f"cat /sys/class/net/{tx}/statistics/tx_packets")), rxcount(rx, ns)
                # transfer limit: mb at 40 Mb/s (below every measured CPU-path rate) + 1 s ssh, x1.25; expiry raises
                out = sh(f"{SNAP}; read up _ < /proc/uptime; echo T0 $up; "
                         f"dd if=/dev/zero bs=64k count={mb * 16} 2>/dev/null | nc 10.48.203.2 5203; "
                         f"read up _ < /proc/uptime; echo T1 $up; {SNAP}", timeout=(mb * 8 / 40 + 1) * 1.25)
                tx1, rx1 = int(sh(f"cat /sys/class/net/{tx}/statistics/tx_packets")), rxcount(rx, ns)
                ln = out.splitlines()
                a, b = snap("\n".join(ln[:4])), snap("\n".join(ln[-4:]))
                secs = float(ln[5].split()[1]) - float(ln[4].split()[1])
                frames = (tx1 - tx0) + (rx1 - rx0)
                info, _ = split(a, b, secs, frames)
                log(f"tcp {tx}->{rx} {mb} MB in {secs:.2f} s = {mb * 8 / secs:.0f} Mb/s | data frames tx {tx1 - tx0} "
                    f"rx {rx1 - rx0} | {info} (per data frame tx+rx) | temp {temp} mC")
        finally:
            log("netns teardown: " + sh(f"pkill -f 'nc -l -p 520[3]'; {ns} ip link set {rx} netns 1; kill $(cat {ST}/B.pid); "
                                        f"rm -f {ST}/*; ip addr flush dev {tx}; echo ok"))
            ports_restore(prior)


def do_lo(mb):
    """Same dd | nc TCP transfer over a netns loopback at MTU 1500: the stack + tools cost with no driver."""
    ns = f"nsenter -t $(cat {ST}/L.pid) -n"
    try:
        if "NS_FAIL" in sh(f"mkdir -p {ST}; " + NS_HOLD.format(st=ST, n="L")):
            raise RuntimeError("netns L not created")
        sh(f"{ns} sh -c 'ip link set lo mtu 1500; ip link set lo up; ethtool -K lo tso off gso off gro off sg off tx off rx off 2>/dev/null; true'")
        for what, pipe in (("pipe only (dd | cat)", "cat > /dev/null"), ("tcp lo mtu 1500 (dd | nc)", f"{ns} nc 127.0.0.1 5203")):
            for _ in range(2):
                if "nc" in pipe:
                    sh(f"({ns} sh -c 'nc -l -p 5203 > /dev/null' > /dev/null 2>&1 &)")
                lo0 = rxcount("lo", ns)
                # same limit as tcp: mb at 40 Mb/s + 1 s ssh, x1.25; expiry raises
                out = sh(f"{SNAP}; read up _ < /proc/uptime; echo T0 $up; "
                         f"dd if=/dev/zero bs=64k count={mb * 16} 2>/dev/null | {pipe}; "
                         f"read up _ < /proc/uptime; echo T1 $up; {SNAP}", timeout=(mb * 8 / 40 + 1) * 1.25)
                n = rxcount("lo", ns) - lo0
                ln = out.splitlines()
                a, b = snap("\n".join(ln[:4])), snap("\n".join(ln[-4:]))
                secs = float(ln[5].split()[1]) - float(ln[4].split()[1])
                info, _ = split(a, b, secs, n)
                log(f"lo {what}: {mb} MB in {secs:.2f} s = {mb * 8 / secs:.0f} Mb/s | lo frames {n} | {info}")
    finally:
        log("netns teardown: " + sh(f"pkill -f 'nc -l -p 520[3]'; kill $(cat {ST}/L.pid); rm -f {ST}/L.*; echo ok"))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("mode", choices=("ops", "blast", "tcp", "lo"))
    ap.add_argument("--ms", type=int, default=2000)
    ap.add_argument("--mb", type=int, default=20)
    a = ap.parse_args()
    if BUSY_OTHER.exists():
        log(f"STOP: {BUSY_OTHER} exists (board busy)")
        return 1
    BUSY_MINE.touch()
    try:
        log(f"=== cpu_path_budget {a.mode}: " + sh("uname -v").replace("\n", " "))
        {"ops": do_ops, "blast": lambda: do_blast(a.ms), "tcp": lambda: do_tcp(a.mb), "lo": lambda: do_lo(a.mb)}[a.mode]()
        return 0
    except Exception as e:  # noqa: BLE001
        log(f"FAIL: {e}")
        return 1
    finally:
        BUSY_MINE.unlink(missing_ok=True)


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
