#!/usr/bin/env python3
"""xloop_test: board test of the cross-unit cable front 24 (unit 0, octal PHY) <-> front 25 (unit 1, GPHY), docs/xloop.md.

Usage: xloop_test.py <preflight|bpdu|traffic|move|all> [--apply]
- Dry-run by default: prints every board command, never opens an ssh connection. all = preflight, bpdu, traffic (move only when named).
- Ports from hwdb (`xloop()`, `loops()`): X0 = ge24 (unit 0), X1 = ge25 (unit 1); move also uses the unit 1 loop ge40 <-> ge41.
- No bridge ever holds both cable ends: every join goes through join(), which refuses it (X0 + X1 in one bridge = a loop).
- preflight (read only): carrier 1 on X0/X1 (+ ge40/ge41), equal speed, not bridged, private PORT_TAB (PVID, CML 0, EN_IFILTER 1)
  on each unit, bridge-slot VLANs free on both units, module params.
- bpdu: xlA{X0} + xlB{X1}, STP on (kernel-minimum timers, forward_delay as switchdev_test bpdu). The cable joins the two bridges.
  Pass = one root both sides, exactly one bridge root, ports forwarding, STG read back = 3 on both units, VLAN bitmaps.
- traffic: X0 and X1 each in a netns (hosts A, B, unbridged), 10.48.40.1/24 and 10.48.40.2/24. Pass = 20 pings each way, 0 loss;
  TCP (dd | nc) each way: Mb/s and pps, rx packets >= 99 % of tx packets, 0 egress drops (GPORT GRPKT/GTPKT, MMU EGRDROPPKT).
- move: one bridge xlx{ge24 (unit 0), ge41 (unit 1)} (HiGig between the units, STP off, no loop: the cable ends X1 and ge40 are
  hosts in netns). One frame from a locally administered MAC from host X1 (enters via X0), then from host ge40 (enters via
  ge41), then X1 again. Pass = L2X (looked up per unit VLAN) owner unit = {module, lport}; other unit absent or module = owner, else STALE (FAIL);
  bridge fdb `dev` + `master xlx` follow (flags logged as INFO); no stale entry after teardown.
- Guards: board deadman (1 s steps) deletes the bridges and returns the ports; host sampler pps/CPU guard on bridged steps.
- Teardown after every step: bridges deleted, holders killed, ports back in the root ns, ASIC VLANs invalid, PORT_TAB private.
- Temps before/after each step. Exit 0 pass, 1 fail, 2 usage/precondition. Log: tmp/logs/xloop_test.log
"""
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__, strict=True, known=("--apply",))

import _board  # noqa: E402
import egress_counters  # noqa: E402
import switchdev_test as sdt  # noqa: E402
from switchdev_test import Board, Fail, Sampler, field, log, snapshot, thermal  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
sdt.LOG = ROOT / "tmp/logs/xloop_test.log"
_DB = sdt._DB
XL = _DB.xloop()[0]
X0, X1 = XL.a, XL.b                      # cable ends: unit 0 octal end, unit 1 GPHY end
H1, B1 = sdt.L1.g, sdt.L1.o              # unit 1 loop: ge40 = host, ge41 = bridge member (as xunit_throughput)
ST = sdt.STATE
BRIDGES = ("xlA", "xlB", "xlx")
TCP_PORT = 5057
NET_A, NET_B = "10.48.40.1", "10.48.40.2"
MAC_S = "02:75:73:34:48:a0"              # move step: the moving station (locally administered)
MAC_DA = "02:75:73:34:48:ee"             # move step: unknown unicast DA (floods; nothing answers)
PING_N, PING_GAP_S = 20, 0.2
MB = 10                                  # TCP payload per direction
RATE_FLOOR_MBIT = 40                     # CPU-path floor (xunit_throughput.py), sizes the transfer limit
LINK_S = 6.5                             # copper AN after a netns move x 1.25 (xunit_throughput.py LINK_S)
PING_RUN_S = (PING_N * PING_GAP_S + 1) * 1.25 + 2     # sends + 1 s last reply wait, x1.25, + ssh
XFER_S = (MB * 8 / RATE_FLOOR_MBIT + 1) * 1.25 + 2    # transfer at the floor + 1 s, x1.25, + ssh
DEADMAN_BPDU_S = 70      # step ~33 s (setup 6 + settle 16.25 + reads 6 + teardown 4) x2 for stalled ssh round trips
DEADMAN_TRAFFIC_S = 100  # step ~50 s (setup 10 + 2 pings 2 x 8 + 2 TCP 2 x 8 + counters 6) x2
DEADMAN_MOVE_S = 70      # step ~35 s (setup 10 + 3 phases x 6 + teardown 4) x2
RETRY_S = sdt.FIFO_WAIT_S  # one L2X re-read after this: HW learning is synchronous, the retry covers the ssh/HiGig order only
LOCK = ROOT / "tmp/board-busy-mgmt"


def ns(n: str) -> str:
    return f"nsenter -t $(cat {ST}/{n}.pid) -n"


def info(netdev: str) -> dict:
    p = _DB.port_of(netdev)
    return {"front": p["front"], "unit": p["unit"], "lp": p["logical"], "pvid": _DB.pvid(p["front"])}


def run(b: Board, cmd: str, timeout: float, check: bool = True) -> str:
    """One board command with its own limit (pings/transfers are longer than CALL_S); expiry = Fail with the command."""
    if not b.apply:
        log("DRY " + cmd)
        return ""
    t0 = time.monotonic()
    try:
        rc, out = _board.ssh(cmd, timeout)
    except subprocess.TimeoutExpired:
        raise Fail(f"timeout {timeout:.1f} s: {cmd[:200]}")
    out = out.strip()
    log(f"$ {cmd[:300]} rc={rc} {time.monotonic() - t0:.1f}s" + (f"\n{out}" if out else ""))
    if check and rc:
        raise Fail(f"rc={rc}: {cmd[:200]}: {out[:300]}")
    return out


def join(b: Board, br: str, *ports: str) -> None:
    """brctl addif; refuses a bridge that would hold both cable ends (loop through the cable)."""
    members = set(b.members.setdefault(br, set())) | set(ports)
    if X0 in members and X1 in members:
        raise Fail(f"refused: {br} would hold {X0} and {X1} (loop through the cross-unit cable)")
    b.members[br] = members
    b.sh("; ".join(f"brctl addif {br} {p}" for p in ports))


def cleanup_cmd(ports: tuple) -> str:
    """Board-side undo, shared by the guard and teardown: bridges down + deleted, holders' ports back to the root ns, ports up."""
    brs = "; ".join(f"if [ -d /sys/class/net/{x} ]; then ip link set {x} down; brctl delbr {x}; fi" for x in BRIDGES)
    back = "; ".join(f"if [ -e {ST}/{n}.pid ]; then " + "; ".join(
        f"{ns(n)} sh -c 'ip addr flush dev {p}; ip link set {p} netns 1' 2>/dev/null" for p in ports)
        + f"; kill $(cat {ST}/{n}.pid) 2>/dev/null; rm -f {ST}/{n}.pid; fi" for n in ("A", "B"))
    up = "; ".join(f"ip link set {p} up" for p in ports)
    return f"pkill -f '[n]c -l -p {TCP_PORT}' 2>/dev/null; {brs}; {back}; {up}"


def guard_start(b: Board, ports: tuple, pps_ports: tuple, deadman_s: int) -> None:
    """Board deadman (1 s steps, as switchdev_test.guard_start) + pps limit on pps_ports (root-ns ports, bridged steps)."""
    pk = "; ".join(sdt.cpu_pk(p) for p in pps_ports) or "echo 0 0"
    loop = (f"i=0; p0=; while [ $i -lt {deadman_s} ]; do read -t 1 x <> {ST}/f; i=$((i+1)); "
            f"n=$( ({pk}) | awk '{{s+=$1+$2}} END{{print s+0}}'); "
            f"if [ -n \"$p0\" ] && [ $((n-p0)) -gt {sdt.PPS_LIMIT} ]; then echo \"storm $((n-p0)) pkt/s at ${{i}} s\" > {ST}/guard; break; fi; "
            f"p0=$n; done; [ -f {ST}/guard ] || echo \"deadman ${{i}} s\" > {ST}/guard; {cleanup_cmd(ports)}")
    b.sh(f"mkdir -p {ST}; rm -f {ST}/guard {ST}/f; mkfifo {ST}/f; "
         f"sh -c '{loop.replace(chr(39), chr(39) + chr(92) + chr(39) + chr(39))}' </dev/null >/dev/null 2>&1 & "
         f"echo $! > {ST}/guard.pid", allow_ge1=True)


def teardown(b: Board, ports: tuple) -> None:
    b.sh(f"kill $(cat {ST}/guard.pid 2>/dev/null) 2>/dev/null; {cleanup_cmd(ports)}; rm -rf {ST}; true", check=False, allow_ge1=True)
    b.members.clear()


def to_ns(b: Board, n: str, port: str, ip: str | None) -> None:
    """Holder namespace n (unshare + fifo) and move port into it, IPv6 off (no ND/MLD noise), optional IPv4."""
    addr = f"; ip addr add {ip}/24 dev {port}" if ip else ""
    b.sh(f"rm -f {ST}/{n}.hold; mkfifo {ST}/{n}.hold; setsid unshare -n sh -c 'read x <> {ST}/{n}.hold' </dev/null >/dev/null 2>&1 & "
         f"echo $! > {ST}/{n}.pid")
    b.sh(f"ip link set {port} down; ip link set {port} netns $(cat {ST}/{n}.pid); "
         f"{ns(n)} sh -c 'echo 1 > /proc/sys/net/ipv6/conf/{port}/disable_ipv6 2>/dev/null; ip link set lo up; "
         f"ip link set {port} up{addr}'")


def wait_carrier(b: Board, hosts: dict, roots: tuple, sm: Sampler | None = None) -> None:
    """hosts {port: holder}: LOWER_UP inside its netns; roots: carrier 1 in the root ns. Limit LINK_S; expiry = Fail."""
    cmd = "; ".join([f"{ns(n)} ip -o link show {p} | grep -c LOWER_UP" for p, n in hosts.items()] +
                    [f"cat /sys/class/net/{p}/carrier" for p in roots])
    if not b.apply:
        b.sh(cmd)
        return
    t0, c = time.monotonic(), []
    while time.monotonic() - t0 < LINK_S:
        c = b.sh(cmd, check=False, quiet=True).split()
        if sm:
            sm.next()
        if c == ["1"] * (len(hosts) + len(roots)):
            log(f"  carrier {list(hosts) + list(roots)} after {time.monotonic() - t0:.1f} s")
            return
    raise Fail(f"no carrier on {list(hosts) + list(roots)} after {LINK_S} s: {c}")


def pt_read(b: Board, ports: tuple) -> dict:
    """{port: (PORT_VID, CML_FLAGS_NEW)} from each port's own unit."""
    out = {}
    for p in ports:
        i = info(p)
        e, f = b.rmem("PORT_TAB", i["lp"], i["unit"])
        out[p] = (field(e, *f["PORT_VID"]), field(e, *f["CML_FLAGS_NEW"]))
    return out


def precondition(b: Board, ports: tuple) -> None:
    b.pt0 = pt_read(b, ports)    # a never-opened copper port keeps the init PORT_TAB (VID 1)
    out = b.sh("; ".join([f"for x in {' '.join(BRIDGES)}; do test -d /sys/class/net/$x && echo exists $x; done"] +
                         [f"echo {p} $(cat /sys/class/net/{p}/carrier 2>/dev/null) $(test -e /sys/class/net/{p}/master && echo enslaved)"
                          for p in ports] + [f"test -e {ST}/A.pid && echo holder", "true"]), quiet=True)
    if not b.apply:
        return
    if "exists" in out or "enslaved" in out or "holder" in out:
        raise Fail(f"precondition: no test bridge, no enslaved port, no holder: {out!r}")
    for p in ports:
        if f"{p} 1" not in out:
            raise Fail(f"precondition: {p} carrier 1: {out!r}")


def verify_restored(b: Board, name: str, ports: tuple, vids: list[int], before: list[str], macs: list[tuple[int, int, str]]) -> None:
    """vids/macs checked on both units: ASIC VLANs invalid, test MACs gone, PORT_TAB private, ports = pre-test snapshot."""
    if not b.apply:
        return
    bad = []
    for u in (0, 1):
        for v in vids:
            e, f = b.rmem("VLAN_TAB", v, u)
            if field(e, *f["VALID"]):
                bad.append(f"unit {u} VLAN_TAB[{v}] still valid")
    for p, (vid, cml) in pt_read(b, ports).items():
        if (vid, cml) not in ((info(p)["pvid"], 0), b.pt0.get(p)):
            bad.append(f"PORT_TAB {p} PORT_VID {vid} CML {cml} (before {b.pt0.get(p)})")
    for u, v, mac in macs:
        if b.l2_lookup(v, mac, u):
            bad.append(f"unit {u} L2 {v} {mac} still present")
    up = [ln.split()[1] for ln in before if ln.startswith("link ") and ln.split()[2] == "1"]
    t0 = time.monotonic()
    while up and time.monotonic() - t0 < sdt.LINK_S:    # PHY renegotiates after the netns move
        if b.sh("; ".join(f"cat /sys/class/net/{p}/carrier" for p in up), check=False, quiet=True).split() == ["1"] * len(up):
            break
        time.sleep(sdt.SAMPLE_S)
    after = snapshot(b, ports)
    if after != before:
        bad.append(f"ports differ: {sorted(set(before) ^ set(after))}")
    b.check(f"{name} teardown", not bad, "; ".join(bad) or "ASIC VLANs invalid, PORT_TAB private, L2 clean, ports = pre-test")


def stg_state(b: Board, port: str, stg: int) -> int:
    i = info(port)
    e, f = b.rmem("STG_TAB", stg, i["unit"])
    return field(e, *f[f"SP_TREE_PORT{i['lp']}"])


def vlan_bitmap(b: Board, port: str, vid: int) -> int:
    e, f = b.rmem("VLAN_TAB", vid, info(port)["unit"])
    return field(e, *f["PORT_BITMAP"])


def preflight(b: Board) -> None:
    log("=== preflight (read only)")
    ports = (X0, X1)
    out = b.sh("cat /sys/module/us48_cmic/parameters/switchdev /sys/module/us48_cmic/parameters/mgmt_bridge", quiet=True)
    b.check("module params", out.split() == ["Y", "N"], f"switchdev mgmt_bridge = {out.split()}")
    precondition(b, ports)
    sp = b.sh("; ".join(f"cat /sys/class/net/{p}/speed" for p in ports), check=False, quiet=True).split()
    b.check(f"{X0}/{X1} same speed", len(sp) == 2 and sp[0] == sp[1], f"speed {sp}")
    out = b.sh("; ".join(f"echo {p} $(cat /sys/class/net/{p}/carrier 2>/dev/null)" for p in (H1, B1)), quiet=True)
    b.check(f"{H1}/{B1} carrier 1 (move step)", out.split() == [H1, "1", B1, "1"], out.replace("\n", " "))
    for u in (0, 1):
        es, f = b.rmems("VLAN_TAB", range(sdt.SLOT0, sdt.SLOT0 + 8), u)
        b.check(f"unit {u} VLAN_TAB[{sdt.SLOT0}-{sdt.SLOT0 + 7}] (bridge slots) free", not any(field(e, *f["VALID"]) for e in es))
    for p in (X0, X1, H1, B1):
        i = info(p)
        e, f = b.rmem("PORT_TAB", i["lp"], i["unit"])
        vid, cml = field(e, *f["PORT_VID"]), field(e, *f["CML_FLAGS_NEW"])
        b.check(f"unit {i['unit']} PORT_TAB[{i['lp']}] {p} private, EN_IFILTER 1",
                ((vid == i["pvid"] and not cml) or vid == 1) and field(e, *f["EN_IFILTER"]) == 1,
                f"PORT_VID {vid} CML {cml} EN_IFILTER {field(e, *f['EN_IFILTER'])}")


def step_bpdu(b: Board) -> bool:
    log(f"=== bpdu: xlA{{{X0}}} + xlB{{{X1}}}, STP on: the cable joins two single-port bridges (no loop possible)")
    ports = (X0, X1)
    precondition(b, ports)
    before = snapshot(b, ports) if b.apply else []
    thermal(b, "before bpdu")
    vids, sm, ok = [], None, False
    try:
        guard_start(b, ports, ports, DEADMAN_BPDU_S)
        sdt.br_make(b, "xlA", True, sdt.BPDU_FD_CS)
        sdt.br_make(b, "xlB", True, sdt.BPDU_FD_CS)
        if b.apply:
            sm = Sampler(ports, DEADMAN_BPDU_S)
            sm.next()
        join(b, "xlA", X0)
        join(b, "xlB", X1)
        (va, sa), (vb, sb) = sdt.offload_info(b, "xlA"), sdt.offload_info(b, "xlB")
        vids = [va, vb]
        if not b.apply:
            return True
        sm.grace = 4    # S-channel reads: dropbear + schan load, not a storm
        t0, agree = sm.hist[-1]["t"], None
        settle = 1.25 * (2 * sdt.BPDU_FD_CS / 100 + sdt.HELLO_CS / 100)
        while True:
            s = sm.next()
            roots = b.sh("cat /sys/class/net/xlA/bridge/root_id /sys/class/net/xlB/bridge/root_id", quiet=True).split()
            if agree is None and len(set(roots)) == 1:
                agree = (s["t"] - t0, dict(s["state"]))
                log(f"  roots agree {agree[0]:.1f} s after the joins, port states {agree[1]}")
            if agree and all(v == "3" for v in s["state"].values()):
                log(f"  root {roots[0]}, both forwarding, {s['t'] - t0:.1f} s after the joins")
                break
            if s["t"] - t0 > settle:
                b.check("bpdu root agreement", False, f"roots {roots} states {s['state']} after {s['t'] - t0:.1f} s "
                        f"(limit {settle:.2f} s): BPDUs not crossing the cable to the CPUs")
                return False
        ids = b.sh("cat /sys/class/net/xlA/bridge/bridge_id /sys/class/net/xlB/bridge/bridge_id; "
                   "cat /sys/class/net/xlA/bridge/root_port /sys/class/net/xlB/bridge/root_port", quiet=True).split()
        own, rport = ids[:2], ids[2:]
        is_root = [own[i] == roots[0] for i in (0, 1)]
        ok = b.check("bpdu root agreement", True, f"root {roots[0]} xlA VLAN {va} STG {sa}, xlB VLAN {vb} STG {sb}")
        ok &= b.check("bpdu exactly one root bridge, other has a root port", sum(is_root) == 1 and
                      all((rp == "0") == r for rp, r in zip(rport, is_root)), f"bridge ids {own}, root ports {rport}")
        ok &= b.check("bpdu agreement while listening (HW SP_TREE 1)", all(v == "1" for v in agree[1].values()),
                      f"states at agreement {agree[1]} (forward_delay {sdt.BPDU_FD_CS / 100:.0f} s)")
        st = (stg_state(b, X0, sa), stg_state(b, X1, sb))
        ok &= b.check("bpdu STG forwarding on both units", st == (3, 3), f"unit 0 {X0} SP_TREE {st[0]}, unit 1 {X1} SP_TREE {st[1]}")
        bm = (vlan_bitmap(b, X0, va), vlan_bitmap(b, X1, vb))
        ok &= b.check("bpdu VLAN bitmaps", bm == (1 | 1 << info(X0)["lp"], 1 | 1 << info(X1)["lp"]), f"{bm[0]:#x} {bm[1]:#x}")
        return ok
    finally:
        if sm:
            sm.stop()
        teardown(b, ports)
        verify_restored(b, "bpdu", ports, vids, before, [])
        thermal(b, "after bpdu")


def ping(b: Board, n: str, dst: str, name: str) -> None:
    out = run(b, f"{ns(n)} ping -c {PING_N} -i {PING_GAP_S} -W 1 {dst}", PING_RUN_S, check=False)
    m = re.search(r"(\d+) packets transmitted, (\d+) packets received", out)
    b.check(f"traffic ping {name}", bool(m) and int(m.group(1)) == PING_N and int(m.group(2)) == PING_N,
            " | ".join(out.splitlines()[-2:]))


def tcp(b: Board, name: str, tx_host: str, rx_host: str, tx_port: str, rx_port: str, dst: str) -> None:
    """dd | nc from tx_host's netns to a listener in rx_host's; chip counters of both ports around the transfer."""
    ft, fr = info(tx_port)["front"], info(rx_port)["front"]
    run(b, f"({ns(rx_host)} sh -c 'nc -l -p {TCP_PORT} > /dev/null' >/dev/null 2>&1 &)", 15)    # listening before the next ssh
    c0 = (egress_counters.read(ft), egress_counters.read(fr)) if b.apply else None
    out = run(b, f"read up _ < /proc/uptime; echo T0 $up; dd if=/dev/zero bs=1M count={MB} 2>/dev/null | {ns(tx_host)} nc {dst} {TCP_PORT} "
                 f"2>&1; read up _ < /proc/uptime; echo T1 $up", XFER_S, check=False)
    if not b.apply:
        return
    c1 = (egress_counters.read(ft), egress_counters.read(fr))
    t = {w: float(re.search(rf"{w} ([\d.]+)", out).group(1)) for w in ("T0", "T1") if re.search(rf"{w} ([\d.]+)", out)}
    if len(t) != 2 or t["T1"] <= t["T0"]:
        b.check(f"traffic tcp {name}", False, f"no timing in output: {out!r}")
        return
    secs = t["T1"] - t["T0"]
    d = [{k: c1[i][k] - c0[i][k] for k in c0[i]} for i in (0, 1)]
    tx, rx = d[0]["GTPKT"], d[1]["GRPKT"]
    drops = sum(v for dd in d for k, v in dd.items() if k.startswith("EGRDROPPKT"))
    log(f"  {name}: {MB} MB in {secs:.2f} s = {MB * 8 / secs:.1f} Mbit/s; {tx_port} tx {tx} pkt ({tx / secs:.0f} pps), "
        f"{rx_port} rx {rx} pkt ({rx / secs:.0f} pps); {tx_port} rx {d[0]['GRPKT']} (acks), {rx_port} tx {d[1]['GTPKT']}; egress drops {drops}; "
        f"pause rx {d[0]['GRXPF']}/{d[1]['GRXPF']}")
    b.check(f"traffic tcp {name}", tx > 0 and rx >= 0.99 * tx and drops == 0,
            f"{MB * 8 / secs:.1f} Mbit/s, tx {tx} rx {rx} pkt, egress drops {drops}")


def step_traffic(b: Board) -> None:
    log(f"=== traffic: {X0} (host A {NET_A}) <-> {X1} (host B {NET_B}), each in a netns, unbridged")
    ports = (X0, X1)
    precondition(b, ports)
    before = snapshot(b, ports) if b.apply else []
    thermal(b, "before traffic")
    try:
        guard_start(b, ports, (), DEADMAN_TRAFFIC_S)    # no pps guard: the test sends traffic; no bridge = no loop
        to_ns(b, "A", X0, NET_A)
        to_ns(b, "B", X1, NET_B)
        wait_carrier(b, {X0: "A", X1: "B"}, ())
        ping(b, "A", NET_B, f"A -> B ({X0} -> {X1})")
        ping(b, "B", NET_A, f"B -> A ({X1} -> {X0})")
        tcp(b, f"A -> B ({X0} -> {X1})", "A", "B", X0, X1, NET_B)
        tcp(b, f"B -> A ({X1} -> {X0})", "B", "A", X1, X0, NET_A)
    finally:
        teardown(b, ports)
        verify_restored(b, "traffic", ports, [], before, [])
        thermal(b, "after traffic")


def unit_vlans(b: Board, br: str, members: tuple) -> dict:
    """{unit: ASIC VLAN} of br: each member's own 'offloaded to' dmesg line (the slot VLAN is allocated per unit)."""
    if not b.apply:
        return {info(m)["unit"]: sdt.SLOT0 for m in members}
    out = {}
    for m in members:
        ln = b.sh(f"dmesg | grep '{m}: switchdev: offloaded to {br}:' | tail -n 1", quiet=True)
        mt = re.search(r"ASIC VLAN (\d+) STG", ln)
        if not mt:
            raise Fail(f"no '{m}: offloaded to {br}' line in dmesg: {ln!r}")
        out[info(m)["unit"]] = int(mt.group(1))
    return out


def l2_view(b: Board, vids: dict) -> list:
    """[(unit, entry)] of MAC_S on both units, each looked up in its own unit's bridge VLAN."""
    return [(u, b.l2_lookup(vids[u], MAC_S, u)) for u in (0, 1)]


def l2_ok(got: list, owner: int, lport: int) -> tuple[bool, bool, str]:
    """(owner entry ok, peer entry ok, peer state): peer absent = ok; peer module != owner unit = STALE."""
    own, peer = got[owner][1], got[1 - owner][1]
    own_ok = bool(own) and not own["STATIC_BIT"] and not own["CPU"] and (own["MODULE_ID"], own["PORT_NUM"]) == (owner, lport)
    if not peer:
        return own_ok, True, "absent"
    if peer["STATIC_BIT"] or peer["CPU"] or peer["MODULE_ID"] != owner:
        return own_ok, False, "STALE"
    return own_ok, True, "remote"


def step_move(b: Board) -> None:
    log(f"=== move: xlx{{{X0}, {B1}}} STP off; hosts {X1} (via {X0}) and {H1} (via {B1}) in netns; {MAC_S} moves between the units")
    ports = (X0, X1, H1, B1)
    precondition(b, ports)
    before = snapshot(b, ports) if b.apply else []
    thermal(b, "before move")
    vids, sm = {0: 4000, 1: 4000}, None
    try:
        guard_start(b, ports, (X0, B1), DEADMAN_MOVE_S)
        to_ns(b, "A", X1, None)
        to_ns(b, "B", H1, None)
        sdt.br_make(b, "xlx", False)
        join(b, "xlx", X0, B1)
        vids = unit_vlans(b, "xlx", (X0, B1))
        log(f"xlx ASIC VLAN per unit: {vids}")
        if b.apply:
            sm = Sampler((X0, B1), DEADMAN_MOVE_S)
            sm.next()
        wait_carrier(b, {X1: "A", H1: "B"}, (X0, B1), sm)
        sdt.tool_push(b)
        # (host holder, host port, entering bridge port): the port the HW must learn the MAC on
        phases = (("A", X1, X0), ("B", H1, B1), ("A", X1, X0))
        for i, (h, host, via) in enumerate(phases):
            vi = info(via)
            name = f"move {i + 1} ({host} -> {via}, unit {vi['unit']})"
            b.sh(f"{ns(h)} {sdt.TOOL} {host} 1 {MAC_S} {MAC_DA}")
            if not b.apply:
                continue
            sm.grace = sm.q.qsize() + 4    # L2X reads are S-channel busy-waits, no loop in this step
            got = l2_view(b, vids)
            if not all(l2_ok(got, vi["unit"], vi["lp"])[:2]):
                time.sleep(RETRY_S)
                got = l2_view(b, vids)
            own_ok, peer_ok, state = l2_ok(got, vi["unit"], vi["lp"])
            want = f"want module {vi['unit']} port {vi['lp']}"
            b.check(f"{name} learning unit L2X", own_ok, f"{want}: VLAN {vids[vi['unit']]} {got[vi['unit']][1]}")
            b.check(f"{name} peer unit L2X ({state})", peer_ok,
                    f"peer module must be {vi['unit']} or absent: VLAN {vids[1 - vi['unit']]} {got[1 - vi['unit']][1]}")
            t0, ln = sm.next()["t"], None
            while True:
                ln = sdt.fdb_line(b, MAC_S, "xlx")
                if (ln and f"dev {via} " in ln + " ") or sm.next()["t"] - t0 > sdt.FIFO_WAIT_S:
                    break
            if ln:  # no bridge entry = the FIFO event was not seen in time; L2X above is the hardware truth
                b.check(f"{name} bridge fdb follows", f"dev {via} " in ln + " " and "master xlx" in ln, repr(ln))
            log(f"INFO {name} fdb flags: {ln!r} extern_learn={'extern_learn' in (ln or '').split()}")
    finally:
        if sm:
            sm.stop()
        teardown(b, ports)
        verify_restored(b, "move", ports, sorted(set(vids.values())), before, [(u, v, MAC_S) for u, v in vids.items()])
        thermal(b, "after move")


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    steps = ("preflight", "bpdu", "traffic", "move", "all")
    if len(args) != 1 or args[0] not in steps:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    b = Board("--apply" in sys.argv[1:])
    b.members = {}
    if b.apply and LOCK.exists():
        log(f"STOP: {LOCK} exists")
        return 2
    todo = tuple(x for x in steps[:-1] if x != "move") if args[0] == "all" else (args[0],)  # move: per-unit VLAN lookups + STALE criteria untested on the board, name it to run
    rc = 0
    for name in todo:
        try:
            if name == "preflight":
                preflight(b)
                if b.failed and args[0] == "all":
                    raise Fail("preflight failed: no further steps")
            elif name == "bpdu":
                step_bpdu(b)
            elif name == "traffic":
                step_traffic(b)
            elif name == "move":
                step_move(b)
        except Fail as e:
            log(f"FAIL {name}: {e}")
            b.failed += 1
            if name == "preflight":
                break
        except (subprocess.SubprocessError, OSError, RuntimeError) as e:
            log(f"ERROR {name}: {e}")
            rc = 2
            break
    log(f"result: {'PASS' if not b.failed and not rc else 'FAIL'} ({b.failed} failed checks)")
    return rc or (1 if b.failed else 0)


if __name__ == "__main__":
    sys.exit(main())
