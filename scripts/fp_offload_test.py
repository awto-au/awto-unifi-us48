#!/usr/bin/env python3
"""fp_offload_test: board test of the ingress field-processor offload (kernel/us48-cmic/us48_cmic_fp.c, #241).

Usage: fp_offload_test.py [--loop ge16|ge40]
- Per loop cable (hwdb loops(): unit 0 ge16<->ge17, unit 1 ge40<->ge41): end A in holder netns fpa (10.48.41.1), end B in fpb (.2).
- Rules: nft table netdev fpt, chain on B ingress with `flags offload` (TC_SETUP_BLOCK -> FP_TCAM).
- Steps: baseline ping; ICMP drop (ping fails, FP_COUNTER of the entry counts it); drop of the replies' source on B (ping
  passes: replies enter on A, the port is in the key); accept before drop (ping passes);
  MAC drop in slice 1 (ping fails); table deleted (ping passes, FP_TCAM entries of slices 0/1 index 0 invalid);
  port leaves the netns with a live chain (entry invalid: nft sends no unbind, the driver flushes on NETDEV_UNREGISTER).
- Teardown: holder netns killed, ports back in the root ns. Log: tmp/logs/fp_offload_test.log. Exit 0 pass, 1 fail.
"""
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__, strict=True, known=("--loop",))

import _board  # noqa: E402
import hwdb  # noqa: E402

LOG = Path(__file__).resolve().parent.parent / "tmp/logs/fp_offload_test.log"
FP_TCAM, FP_COUNTER, BLK_IPIPE = 0x3c040000, 0x3c140000, 10
# copper autoneg after a netns move: ~3 s typical; poll 0.2 s, give up at 6 s (2x) = FAIL naming the port
CARRIER_S = 6.0
ST = "/tmp/fpt"


def ns(n: str) -> str:
    return f"nsenter -t $(cat {ST}/{n}.pid) -n"


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def sh(cmd: str, ok: bool = True) -> str:
    rc, out = _board.ssh(cmd)
    if ok and rc:
        raise RuntimeError(f"rc {rc}: {cmd}\n{out[-400:]}")
    return out


def ping() -> bool:
    rc, _ = _board.ssh(f"{ns('fpa')} ping -c 2 -i 0.2 -W 1 10.48.41.2")
    return rc == 0


def nft(rules: str) -> None:
    n = ns("fpb")
    adds = "; ".join(f"{n} nft add rule netdev fpt in {r}" for r in rules.splitlines())
    sh(f"{n} nft delete table netdev fpt 2>/dev/null; {n} nft add table netdev fpt && {n} nft add chain netdev fpt in "
       f"'{{ type filter hook ingress device {B} priority 1; flags offload; }}' && {adds}")


def rmem(unit: int, addr: int, words: int) -> list[int]:
    r = _board.schan_batch([(unit, "rmem", BLK_IPIPE, addr, words, None)])[0]
    return r["data"]


def setup(a: str, b: str) -> None:
    teardown(a, b)
    sh(f"mkdir -p {ST}")
    for n, port, ip in (("fpa", a, "10.48.41.1"), ("fpb", b, "10.48.41.2")):
        sh(f"rm -f {ST}/{n}.hold; mkfifo {ST}/{n}.hold; setsid unshare -n sh -c 'read x <> {ST}/{n}.hold' "
           f"</dev/null >/dev/null 2>&1 & echo $! > {ST}/{n}.pid")
        sh(f"ip link set {port} down; ip link set {port} netns $(cat {ST}/{n}.pid); {ns(n)} sh -c "
           f"'echo 1 > /proc/sys/net/ipv6/conf/{port}/disable_ipv6; ip link set lo up; ip link set {port} up; "
           f"ip addr add {ip}/24 dev {port}'")
    t0 = time.monotonic()
    while time.monotonic() - t0 < CARRIER_S:
        out = sh(f"{ns('fpa')} ip link show {a}; {ns('fpb')} ip link show {b}", ok=False)
        if out.count("LOWER_UP") == 2:
            return
        time.sleep(0.2)
    raise RuntimeError(f"no carrier on {a}/{b} within {CARRIER_S} s")


def teardown(a: str, b: str) -> None:
    back = "; ".join(f"if [ -e {ST}/{n}.pid ]; then {ns(n)} sh -c 'ip addr flush dev {p}; ip link set {p} netns 1' "
                     f"2>/dev/null; kill $(cat {ST}/{n}.pid) 2>/dev/null; rm -f {ST}/{n}.pid; fi"
                     for n, p in (("fpa", a), ("fpb", b)))
    sh(f"{back}; rm -rf {ST}; true", ok=False)


def run_loop(unit: int, a: str, b: str) -> list[str]:
    global B
    B = b
    fails = []

    def check(name: str, cond: bool, detail: str = "") -> None:
        log(f"{'PASS' if cond else 'FAIL'} unit {unit} {name} {detail}")
        if not cond:
            fails.append(f"unit {unit} {name}")

    setup(a, b)
    check("baseline ping", ping())
    nft("ip protocol icmp counter drop")
    c0 = rmem(unit, FP_COUNTER, 3)
    blocked = not ping()
    c1 = rmem(unit, FP_COUNTER, 3)
    tc = rmem(unit, FP_TCAM, 15)
    check("icmp drop blocks ping", blocked)
    check("FP_TCAM[0] valid", tc[0] & 3 == 3, f"w0={tc[0]:#x}")
    check("FP_COUNTER[0] counts", (c1[0] & 0x1fffffff) - (c0[0] & 0x1fffffff) >= 2, f"{c0[0]:#x} -> {c1[0]:#x}")
    log(sh(f"{ns('fpb')} nft list table netdev fpt", ok=False).strip())
    nft("ip saddr 10.48.41.2 ip protocol icmp drop")	# replies enter on A: a rule on B must not see them
    check("rule on B ignores A's ingress (port in key)", ping())
    nft("ip saddr 10.48.41.1 ip protocol icmp accept\nip protocol icmp drop")
    check("accept before drop passes", ping())
    mac = sh(f"{ns('fpa')} ip link show {a}").split("link/ether")[1].split()[0]
    nft(f"@ll,48,48 0x{mac.replace(':', '')} drop")	# `ether saddr` adds meta iiftype: not offloadable
    check("MAC drop (slice 1) blocks ping", not ping())
    sh(f"{ns('fpb')} nft delete table netdev fpt")
    check("ping after table delete", ping())
    t0, t1 = rmem(unit, FP_TCAM, 15), rmem(unit, FP_TCAM + 256, 15)
    check("FP_TCAM slices 0/1 index 0 cleared", not (t0[0] & 3) and not (t1[0] & 3))
    nft("ip protocol icmp drop")
    teardown(a, b)	# port leaves the netns with its chain live: nft sends no unbind, the driver flushes on unregister
    t0 = rmem(unit, FP_TCAM, 15)
    check("netns exit with a live chain clears FP_TCAM", not (t0[0] & 3), f"w0={t0[0]:#x}")
    return fails


def main() -> int:
    loops = hwdb.load().loops() if hasattr(hwdb, "load") else hwdb.HwDb().loops()
    want = sys.argv[sys.argv.index("--loop") + 1] if "--loop" in sys.argv else None
    fails = []
    for lp in loops:
        if want and lp.g != want:
            continue
        try:
            fails += run_loop(lp.unit, lp.g, lp.o)
        except Exception as e:  # noqa: BLE001 - logged, then teardown
            log(f"FAIL unit {lp.unit} exception: {e}")
            fails.append(f"unit {lp.unit} exception")
            teardown(lp.g, lp.o)
    log(f"RESULT {'OK' if not fails else 'FAIL: ' + ', '.join(fails)}")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
