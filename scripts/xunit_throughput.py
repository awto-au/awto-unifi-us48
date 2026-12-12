#!/usr/bin/env python3
"""xunit_throughput: TCP rate + CPU load across the two switch units through a bridge (#57 stage 2, #200, #201).

Usage: scripts/xunit_throughput.py [--mb 20] [--runs 3]
- Path: netns hA on ge16 (unit 0) -> loop cable -> ge17 (unit 0) -> bridge brx -> ge41 (unit 1) -> loop cable -> ge40 in
  netns hB (unit 1). brx (STP off) is made for the run with only ge17/ge41: no loop. Needs both loop cables (hwdb ports.toml).
- Per run: Mb/s, CPU busy % (/proc/stat over the transfer), DMA irq deltas, ge17/ge41 CPU-path rx/tx deltas
  (ethtool -S cpu_*; /proc/net/dev is the HW MIB since #220). CPU path: every frame; HiGig offload: ~0.
- Then: hA/hB MACs each in brx's FDB once, on ge17/ge41 (each unit reports only its own ports' entries).
- On exit, also after a failure: brx deleted, all four ports back in the root netns, admin up, unbridged (solo loop ends,
  11098d1). Refuses while tmp/board-busy-mgmt exists or brx already exists.
Log: tmp/logs/xunit_throughput.log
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
LOG = ROOT / "tmp/logs/xunit_throughput.log"
LOCK = ROOT / "tmp/board-busy-mgmt"
_DB = hwdb.lite()
L0, L1 = _DB.loops()   # loop cable netdev names (.g GPHY end, .o octal end)
_LP = _DB.loop_pairs()  # loop cables (hwdb/board/ports.toml): unit 0, unit 1
A, PA, B, PB = (_DB.netdev(f) for f in (_LP[0][1], _LP[0][2], _LP[1][1], _LP[1][2]))
ST = "/tmp/xut"
NS = {n: f"nsenter -t $(cat {ST}/{n}.pid) -n" for n in ("A", "B")}
# copper AN after a netns move (measured, #57) x 1.25 + 1 s ssh poll granularity; expiry = FAIL
LINK_S = 6.5
BR = "brx"
# brx has STP off: forwarding as soon as a port has carrier; 1 s ssh poll granularity x 1.25; expiry = FAIL
FWD_S = 1.25
# transfer: --mb at 40 Mb/s (below the CPU-path rate in #57) + 1 s ssh, x 1.25; expiry = FAIL, logged
XFER_S = lambda mb: (mb * 8 / 40 + 1) * 1.25  # noqa: E731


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


def wait(what, cmd, ok, limit):
    t0 = time.monotonic()
    while time.monotonic() - t0 < limit:
        out = sh(cmd)
        if ok(out):
            return time.monotonic() - t0
    raise RuntimeError(f"{what}: not reached in {limit} s (last: {out!r})")


def setup():
    hold = "setsid unshare -n sh -c 'read x <> {st}/{n}.hold' </dev/null >/dev/null 2>&1 & echo $! > {st}/{n}.pid"
    cmd = [f"mkdir -p {ST}", f"brctl addbr {BR}", f"brctl stp {BR} off", f"brctl addif {BR} {PA}", f"brctl addif {BR} {PB}",
           f"ip link set {BR} up"]
    for n, port, ip in (("A", A, "10.48.57.1"), ("B", B, "10.48.57.2")):
        cmd += [f"rm -f {ST}/{n}.hold; mkfifo {ST}/{n}.hold", hold.format(st=ST, n=n), f"ip link set {port} down",
                f"ip link set {port} netns $(cat {ST}/{n}.pid)",
                f"{NS[n]} sh -c 'ip link set lo up; ip addr add {ip}/24 dev {port}; ip link set {port} up'"]
    log("setup: " + sh("; ".join(cmd) + "; echo setup done"))
    dt = wait("carrier", f"{NS['A']} ip -o link show {A}; {NS['B']} ip -o link show {B}",
              lambda o: o.count("LOWER_UP") == 2, LINK_S)
    log(f"carrier {A}/{B} after {dt:.1f} s")
    dt = wait(f"{BR} forwarding", f"cat /sys/class/net/{BR}/brif/{PA}/state /sys/class/net/{BR}/brif/{PB}/state",
              lambda o: o.split() == ["3", "3"], FWD_S)
    log(f"{PA}/{PB} forwarding after {dt:.1f} s")
    out = sh(f"{NS['A']} ping -c 3 -w 3 10.48.57.2 | tail -2")
    log("ping: " + out)
    if " 0% packet loss" not in out:
        raise RuntimeError("ping hA -> hB lost packets: no cross-unit path (#201)")


def teardown():
    cmd = [f"{NS['A']} ip link set {A} netns 1", f"{NS['B']} ip link set {B} netns 1",
           f"kill $(cat {ST}/A.pid) $(cat {ST}/B.pid)", f"rm -f {ST}/*",
           f"ip addr flush dev {A}", f"ip addr flush dev {B}",
           f"ip link set {BR} down", f"brctl delbr {BR}", f"ip link set {A} up", f"ip link set {B} up",
           f"ip link set {PA} up", f"ip link set {PB} up"]
    log("teardown: " + sh("; ".join(c + " 2>&1" for c in cmd) + f"; ls /sys/class/net | grep -c '^{BR}$'"))


SNAP = ("cat /proc/stat | head -1; grep us48-cmic-dma /proc/interrupts | tr -s ' ' | cut -d' ' -f3 | tr '\\n' ' '; echo; "
        + "; ".join(f"ethtool -S {p} | awk '/ cpu_rx_packets:/{{r=$2}} / cpu_tx_packets:/{{t=$2}} END{{printf r+0\" \"t+0\" \"}}'"
                    for p in (PA, PB)))


def snap(text):
    lines = text.splitlines()
    cpu = [int(x) for x in lines[0].split()[1:]]
    return {"busy": sum(cpu) - cpu[3] - cpu[4], "all": sum(cpu), "irq": [int(x) for x in lines[1].split()],
            "pk": [int(x) for x in lines[2].split()]}


def run(mb):
    sh(f"({NS['B']} sh -c 'nc -l -p 5057 > /dev/null' > /dev/null 2>&1 &)")	# listening before the next ssh round trip
    cmd = (f"{SNAP}; echo; read up _ < /proc/uptime; echo T0 $up; "
           f"dd if=/dev/zero bs=1M count={mb} 2>/dev/null | {NS['A']} nc 10.48.57.2 5057 2>&1; "
           f"read up _ < /proc/uptime; echo T1 $up; {SNAP}")
    out = sh(cmd, timeout=XFER_S(mb))
    pre, rest = out.split("\nT0 ", 1)
    t0, rest = rest.split("\n", 1)
    mid, post = rest.split("T1 ", 1)
    t1, post = post.split("\n", 1)
    a, b = snap(pre), snap(post)
    secs = float(t1) - float(t0)
    busy = 100 * (b["busy"] - a["busy"]) / max(1, b["all"] - a["all"])
    pk = [y - x for x, y in zip(a["pk"], b["pk"])]
    irq = [y - x for x, y in zip(a["irq"], b["irq"])]
    log(f"{mb} MB in {secs:.2f} s = {mb * 8 / secs:.0f} Mb/s, CPU busy {busy:.0f} %, "
        f"{PA} rx/tx {pk[0]}/{pk[1]}, {PB} rx/tx {pk[2]}/{pk[3]}, dma irq deltas {irq}{' | ' + mid.strip() if mid.strip() else ''}")
    return mb * 8 / secs, busy


def learn_check():
    """Each end's MAC in brx's FDB once, on its own cable end (extern_learn from that unit); PASS/FAIL logged, False = FAIL."""
    # /sys under nsenter -n still shows the root ns (sysfs mounted there): MAC from ip link
    macs = {n: sh(f"{NS[n]} ip -o link show {port} | sed -n 's/.*link\\/ether \\([0-9a-f:]*\\).*/\\1/p'")
            for n, port in (("A", A), ("B", B))}
    fdb = sh(f"bridge fdb show br {BR}")
    ok = True
    for n, want in (("A", PA), ("B", PB)):
        # bridge entries only; the driver's own L2X dump (`self`) repeats each one
        lines = [ln for ln in fdb.splitlines() if ln.startswith(macs[n]) and f"master {BR}" in ln]
        good = len(lines) == 1 and f"dev {want} " in lines[0]
        ok &= good
        log(f"{'PASS' if good else 'FAIL'} learn h{n} {macs[n]}: want once on {want}: {lines}")
    return ok


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--mb", type=int, default=20)
    ap.add_argument("--runs", type=int, default=3)
    a = ap.parse_args()
    if LOCK.exists():
        log(f"STOP: {LOCK} exists (board busy)")
        return 1
    if sh(f"ls /sys/class/net | grep -c '^{BR}$'") != "0":
        log(f"STOP: {BR} already exists (another run, or left over): not touching it")
        return 1
    log(f"=== xunit_throughput {a.mb} MB x {a.runs}: {A}(hA) -> {PA} -{BR}-> {PB} -> {B}(hB); "
        + sh("uname -v; cat /sys/module/us48_cmic/parameters/switchdev").replace("\n", " "))
    rc = 0
    try:
        setup()
        res = [run(a.mb) for _ in range(a.runs)]
        log("summary: " + ", ".join(f"{r:.0f} Mb/s @ {c:.0f} % CPU" for r, c in res))
        rc = 0 if learn_check() else 1
    except Exception as e:  # noqa: BLE001
        log(f"FAIL: {e}")
        rc = 1
    finally:
        teardown()
    return rc


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
