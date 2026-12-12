#!/usr/bin/env python3
"""xunit_static_fdb_test: a user static FDB entry on a unit 1 port is also in unit 0's L2X, as a HiGig destination (#202).

Usage: scripts/xunit_static_fdb_test.py [--n 50]
- Path as xunit_throughput.py: hA (netns, ge16, unit 0) -> ge17 -brx-> ge41 (unit 1) -> ge40 = hB (netns, no IP, IPv6 off:
  hB never sends, so no unit learns its MAC).
- Phase 1, no static: N pings from hA to hB's MAC (static neighbour in hA) are unknown unicast: unit 0 floods them, the
  CPU copy shows on ge17 (ethtool cpu_rx_packets).
- `bridge fdb add <hB MAC> dev ge41 master static`: L2X on unit 1 = {STATIC 1, MODULE_ID 1, PORT_NUM ge41}, on unit 0 the
  same {MODULE_ID 1, PORT_NUM ge41} (HiGig destination). Phase 2: N pings again: ge17 CPU copies ~0, hB still gets them.
- `bridge fdb del`: the entry is gone from both units. Static again, then ge41 leaves brx: gone from both. Teardown as xunit_throughput (brx deleted, ports back, admin up).
Log: tmp/logs/xunit_static_fdb_test.log
"""
import argparse
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402
import switchdev_test as sdt  # noqa: E402
import xunit_throughput as xt  # noqa: E402
L0, L1 = xt.L0, xt.L1

ROOT = Path(__file__).resolve().parent.parent
xt.LOG = ROOT / "tmp/logs/xunit_static_fdb_test.log"
log = xt.log
LP_B = xt._DB.port(xt._LP[1][2])["logical"]	# ge41's logical port on unit 1
IP_A, IP_B = "10.48.57.1", "10.48.57.2"
# N pings at -i 0.01 (~11 ms each with the RTT), whole seconds for busybox sleep, + 1 s
SEND_S = lambda n: int(n * 0.011) + 1  # noqa: E731
# hB rx is the driver's HW MIB cache, refreshed every 1 s (us48_cmic_stats.c STATS_PERIOD): wait one period - 10 %
STATS_S = 0.9
# send time + ~1 s ssh, x 1.25; expiry = FAIL
PING_S = lambda n: (SEND_S(n) + 1) * 1.25  # noqa: E731


def setup() -> str:
    hold = "setsid unshare -n sh -c 'read x <> {st}/{n}.hold' </dev/null >/dev/null 2>&1 & echo $! > {st}/{n}.pid"
    cmd = [f"mkdir -p {xt.ST}", f"brctl addbr {xt.BR}", f"brctl stp {xt.BR} off", f"brctl addif {xt.BR} {xt.PA}",
           f"brctl addif {xt.BR} {xt.PB}", f"ip link set {xt.BR} up"]
    for n, port, ip in (("A", xt.A, IP_A), ("B", xt.B, None)):
        addr = f"ip addr add {ip}/24 dev {port}; " if ip else ""
        cmd += [f"rm -f {xt.ST}/{n}.hold; mkfifo {xt.ST}/{n}.hold", hold.format(st=xt.ST, n=n), f"ip link set {port} down",
                f"ip link set {port} netns $(cat {xt.ST}/{n}.pid)",
                f"{xt.NS[n]} sh -c 'echo 1 > /proc/sys/net/ipv6/conf/{port}/disable_ipv6; ip link set lo up; {addr}"
                f"ip link set {port} up'"]
    log("setup: " + xt.sh("; ".join(cmd) + "; echo setup done"))
    dt = xt.wait("carrier", f"{xt.NS['A']} ip -o link show {xt.A}; {xt.NS['B']} ip -o link show {xt.B}",
                 lambda o: o.count("LOWER_UP") == 2, xt.LINK_S)
    log(f"carrier {xt.A}/{xt.B} after {dt:.1f} s")
    xt.wait(f"{xt.BR} forwarding", f"cat /sys/class/net/{xt.BR}/brif/{xt.PA}/state /sys/class/net/{xt.BR}/brif/{xt.PB}/state",
            lambda o: o.split() == ["3", "3"], xt.FWD_S)
    mac = xt.sh(f"{xt.NS['B']} cat /sys/class/net/{xt.B}/address 2>/dev/null || "
                f"{xt.NS['B']} ip -o link show {xt.B} | sed -n 's/.*link\\/ether \\([0-9a-f:]*\\).*/\\1/p'")
    xt.sh(f"{xt.NS['A']} arp -i {xt.A} -s {IP_B} {mac}")	# busybox ip has no 'neigh replace'
    return mac


def counts() -> tuple[int, int]:
    """(ge17 CPU-path rx, hB wire rx = ge40 HW MIB rx in hB's netns)."""
    out = xt.sh(f"ethtool -S {xt.PA} | awk '/ cpu_rx_packets:/{{print $2}}'; "
                f"{xt.NS['B']} cat /proc/net/dev | awk '/ {xt.B}:/{{print $3}}'").split()
    return int(out[0]), int(out[1])


def phase(name: str, n: int) -> tuple[int, int]:
    c0 = counts()
    # hB never answers: busybox ping then waits 10 s (-W default) whatever -w says, so stop it once N are out
    xt.sh(f"{xt.NS['A']} ping -c {n} -i 0.01 {IP_B} >/dev/null 2>&1 & p=$!; sleep {SEND_S(n)}; kill $p 2>/dev/null; true",
          timeout=PING_S(n))
    time.sleep(STATS_S)
    c1 = counts()
    d = (c1[0] - c0[0], c1[1] - c0[1])
    log(f"{name}: {n} pings hA -> hB MAC: {L0.o} CPU rx +{d[0]}, hB wire rx +{d[1]}")
    return d


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--n", type=int, default=50)
    a = ap.parse_args()
    if xt.LOCK.exists() or xt.sh(f"ls /sys/class/net | grep -c '^{xt.BR}$'") != "0":
        log(f"STOP: {xt.LOCK} exists or {xt.BR} already exists")
        return 1
    b = sdt.Board(True)
    fails = 0

    def check(name: str, ok: bool, detail: str) -> None:
        nonlocal fails
        fails += not ok
        log(f"{'PASS' if ok else 'FAIL'} {name}: {detail}")

    log(f"=== xunit_static_fdb_test n {a.n}: {xt.A}(hA) -> {xt.PA} -{xt.BR}-> {xt.PB} (unit 1 lport {LP_B}) -> {xt.B}(hB)")
    try:
        mac = setup()
        vid, _ = sdt.offload_info(b, xt.BR)
        pre = [b.l2_lookup(vid, mac, u) for u in (0, 1)]
        check("hB unknown before the static (no unit learned it)", pre == [None, None], f"vid {vid} {mac}: {pre}")
        d1 = phase("no static", a.n)
        check("no static: unknown unicast flooded to unit 0 CPU", d1[0] >= a.n * 0.9 and d1[1] >= a.n * 0.9, str(d1))
        xt.sh(f"bridge fdb add {mac} dev {xt.PB} master static")
        e = [b.l2_lookup(vid, mac, u) for u in (0, 1)]
        want = lambda x: bool(x) and x["STATIC_BIT"] == 1 and x["MODULE_ID"] == 1 and x["PORT_NUM"] == LP_B and not x["CPU"]  # noqa: E731
        check("static on unit 1 (own port)", want(e[1]), str(e[1]))
        check("static on unit 0 (HiGig destination, #202)", want(e[0]), str(e[0]))
        d2 = phase("static", a.n)
        check("static: no flood to unit 0 CPU, hB gets every frame", d2[0] <= a.n * 0.1 and d2[1] >= a.n * 0.9, str(d2))
        xt.sh(f"bridge fdb del {mac} dev {xt.PB} master")
        e = [b.l2_lookup(vid, mac, u) for u in (0, 1)]
        check("static del: gone from both units", e == [None, None], str(e))
        xt.sh(f"bridge fdb add {mac} dev {xt.PB} master static; brctl delif {xt.BR} {xt.PB}")
        e = [b.l2_lookup(vid, mac, u) for u in (0, 1)]
        check(f"static, then {L1.o} leaves brx: gone from both units (peer_flush all)", e == [None, None], str(e))
    except Exception as ex:  # noqa: BLE001
        log(f"FAIL: {ex}")
        fails += 1
    finally:
        xt.teardown()
    log(f"result: {'PASS' if not fails else 'FAIL'} ({fails} failed)")
    return 1 if fails else 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
