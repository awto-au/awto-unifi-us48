#!/usr/bin/env python3
"""route_linerate — board routing / NAT throughput with both endpoints off the board (#203, #40).

Path: Selwyn macvlan on enp8s0 in netns `rla` (10.99.1.1) -> sw1 -> xe50 (10.99.1.254) -> board IP forward -> ge4 (10.99.2.254) -> Selwyn macvlan on enp6s0 in netns `rl` (10.99.2.2).
- Cases: route, nat (nft masquerade out xe50), each without and with the nft software flowtable (-ft), and with the
  flowtable `flags offload` feeding the us48_cmic zero-copy fast path (-zc: `zc=1` for the case, 0 after; #208).
- Both ends are macvlans in netns: the host firewall drops 5201 from a routed subnet, and a moved physical NIC takes up to 90 s to come back after `netns del`; iperf3 client in `rl`, server in `rla`, both directions (-R), board CPU busy % and die temps per run.
- Board changes undone after the run: test addresses, nft table `rl`, ip_forward, ge4/xe50 back into br0 (or ge4 down).
Env: US48_HOST_NIC (front host NIC), US48_UPLINK_NIC, US48_FRONT_PORT (board front port, default ge4).
Usage: scripts/route_linerate.py [--secs 10] [--only route,nat,route-ft,nat-ft,route-zc,nat-zc]. Log: tmp/logs/route_linerate.log
"""
import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path


def repo_root() -> Path:
    env = os.environ.get("AWTO_UNIFI_US48_REPO")
    if env:
        return Path(env)
    r = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True,
                       cwd=Path(__file__).resolve().parent)
    return Path(r.stdout.strip()) if r.returncode == 0 and r.stdout.strip() else Path(__file__).resolve().parent.parent


ROOT = repo_root()
LOG = ROOT / "tmp/logs/route_linerate.log"
NS, NSA = "rl", "rla"
# lab.toml names (enp6s0 <-> front 4, enp8s0 = mlx4 on sw1 lan5); names shift with Selwyn's kernel: env overrides
HOST_NIC = os.environ.get("US48_HOST_NIC", "enp6s0")
UPLINK_NIC = os.environ.get("US48_UPLINK_NIC", "enp8s0")
PORT = os.environ.get("US48_FRONT_PORT", "ge4")   # xe49 = 10G front via sw2 lan4 -> sw1 lan8 -> lan7 (host enp6s0)
MGMT = "192.168.25.210"   # ip-registry us48-br0
H_A, B_A, B_B, H_B = "10.99.1.1", "10.99.1.254", "10.99.2.254", "10.99.2.2"   # test subnets, not house LAN
BOARD_CMD_S = 15        # one board command: busybox/nft/modprobe < 1 s; ssh setup ~1 s
DIE = "cat /sys/class/thermal/thermal_zone*/temp"
MODULES = "nf_conntrack nf_nat nf_tables nft_ct nft_chain_nat nft_nat nft_masq nf_flow_table nf_flow_table_inet nft_flow_offload"
CASES = ["route", "route-ft", "nat", "nat-ft", "route-zc", "nat-zc"]
ZC = "/sys/module/us48_cmic/parameters/zc"


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def sh(cmd: list[str], check: bool = True, limit_s: float = 30) -> str:
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=limit_s)
    if check and r.returncode:
        raise SystemExit(f"FAIL {' '.join(cmd)}: rc {r.returncode}: {r.stderr.strip()}")
    return r.stdout


def board(cmd: str, check: bool = True) -> str:
    return sh([sys.executable, str(ROOT / "scripts/lx.py"), cmd], check=check, limit_s=BOARD_CMD_S)


def cpu_sample() -> list[int]:
    return [int(x) for x in board("head -1 /proc/stat").split()[1:]]


def busy_pct(a: list[int], b: list[int]) -> float:
    d = [y - x for x, y in zip(a, b)]
    idle = d[3] + d[4]
    return 100.0 * (sum(d) - idle) / sum(d) if sum(d) else 0.0


def iperf(secs: int, reverse: bool) -> float:
    # iperf3 -t secs: run limit = secs + 1.25 x (connect + teardown ~4 s)
    cmd = ["sudo", "ip", "netns", "exec", NS, "iperf3", "-c", H_A, "-t", str(secs), "-J"] + (["-R"] if reverse else [])
    out = json.loads(sh(cmd, limit_s=secs + 5))
    return out["end"]["sum_received"]["bits_per_second"] / 1e6


def nft_rules(case: str) -> str:
    r = "table inet rl {\n"
    if case.endswith(("-ft", "-zc")):
        offload = " flags offload;" if case.endswith("-zc") else ""
        r += f"  flowtable ft {{ hook ingress priority 0; devices = {{ xe50, {PORT} }};{offload} }}\n"
        r += "  chain fw { type filter hook forward priority 0; meta l4proto tcp flow add @ft; }\n"
    if case.startswith("nat"):
        r += "  chain natpost { type nat hook postrouting priority 100; oifname xe50 ip saddr 10.99.2.0/24 masquerade; }\n"
    return r + "}\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--secs", type=int, default=10)
    ap.add_argument("--only", default=",".join(CASES))
    a = ap.parse_args()
    cases = [c for c in a.only.split(",") if c]
    bad = [c for c in cases if c not in CASES]
    if bad:
        ap.error(f"unknown case {bad}; known {CASES}")
    fwd_old = board("cat /proc/sys/net/ipv4/ip_forward").strip()
    log(f"setup: board xe50 +{B_A}, {PORT} {B_B}, ip_forward was {fwd_old}; host {HOST_NIC} -> netns {NS}")
    # Default bridge (S06) holds ge4 + xe50: take them out for routing; mgmt .210 moves to xe50 for the run (ssh path)
    bridged = board(f"[ -e /sys/class/net/{PORT}/master ] && echo y; true").strip() == "y"
    if bridged:
        board(f"brctl delif br0 {PORT}; brctl delif br0 xe50; ip addr add {MGMT}/24 dev xe50; "
              f"ip route replace 192.168.25.0/24 dev xe50 table 210", check=False)
    board(f"for m in {MODULES}; do modprobe $m; done; ip addr add {B_A}/24 dev xe50; "
          f"ip link set {PORT} up; ip addr add {B_B}/24 dev {PORT}; echo 1 > /proc/sys/net/ipv4/ip_forward")
    try:
        sh(["sudo", "ip", "netns", "add", NS])
        sh(["sudo", "ip", "link", "set", HOST_NIC, "up"])
        sh(["sudo", "ip", "link", "add", "rl0", "link", HOST_NIC, "type", "macvlan", "mode", "bridge"])
        sh(["sudo", "ip", "link", "set", "rl0", "netns", NS])
        sh(["sudo", "ip", "-n", NS, "addr", "add", f"{H_B}/24", "dev", "rl0"])
        sh(["sudo", "ip", "-n", NS, "link", "set", "rl0", "up"])
        sh(["sudo", "ip", "-n", NS, "route", "add", "default", "via", B_B])
        sh(["sudo", "ip", "netns", "add", NSA])
        sh(["sudo", "ip", "link", "add", "rla0", "link", UPLINK_NIC, "type", "macvlan", "mode", "bridge"])
        sh(["sudo", "ip", "link", "set", "rla0", "netns", NSA])
        sh(["sudo", "ip", "-n", NSA, "addr", "add", f"{H_A}/24", "dev", "rla0"])
        sh(["sudo", "ip", "-n", NSA, "link", "set", "rla0", "up"])
        sh(["sudo", "ip", "-n", NSA, "route", "add", "10.99.2.0/24", "via", B_A])
        subprocess.Popen(["sudo", "ip", "netns", "exec", NSA, "iperf3", "-s", "-B", H_A],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # link-up (ge4 ~4 s seen) + ARP on both board legs (~3 s each, first run failed at 10): 15 tries = 1.25 x 12 s
        for i in range(15):
            if subprocess.run(["sudo", "ip", "netns", "exec", NS, "ping", "-c1", "-W1", H_A],
                              capture_output=True).returncode == 0:
                break
        else:
            hops = {ns_ip: subprocess.run(["sudo", "ip", "netns", "exec", ns, "ping", "-c2", "-W1", ns_ip],
                                          capture_output=True).returncode == 0
                    for ns, ns_ip in ((NS, B_B), (NSA, B_A))}
            log(f"FAIL no ping {H_B} -> {H_A} after 15 tries; hop ping ok: {hops}")
            return 1
        log(f"ping ok after {i + 1} tries")
        for case in cases:
            board("nft delete table inet rl 2>/dev/null; true")
            board(f"echo {int(case.endswith('-zc'))} > {ZC}")
            if case != "route":
                board(f"nft -f - <<'EOF'\n{nft_rules(case)}EOF")
            for rev in (False, True):
                c0 = cpu_sample()
                try:
                    mbps = iperf(a.secs, rev)
                except (SystemExit, subprocess.TimeoutExpired, json.JSONDecodeError, KeyError) as e:
                    log(f"FAIL {case} reverse={rev}: {e}")
                    raise
                c1 = cpu_sample()
                d = "uplink->front" if rev else "front->uplink"
                log(f"RESULT {case:8} {d}: {mbps:.0f} Mb/s, board CPU busy {busy_pct(c0, c1):.1f} %, die {board(DIE).split()[-2:]}")
                if case.endswith("-zc"):
                    log(f"zc_stats: {board('cat /sys/module/us48_cmic/parameters/zc_stats').strip()}")
    finally:
        # a netns with a live process keeps enp6s0 captive after `netns del`: kill its pids first
        for ns in (NS, NSA):
            pids = sh(["sudo", "ip", "netns", "pids", ns], check=False).split()
            if pids:
                sh(["sudo", "kill", "-9"] + pids, check=False)
            sh(["sudo", "ip", "netns", "del", ns], check=False)
        board(f"nft delete table inet rl 2>/dev/null; echo 0 > {ZC}; echo {fwd_old} > /proc/sys/net/ipv4/ip_forward; "
              f"ip addr del {B_A}/24 dev xe50; ip addr del {B_B}/24 dev {PORT}" +
              (f"; brctl addif br0 {PORT}; brctl addif br0 xe50; ip route replace 192.168.25.0/24 dev br0 table 210; "
               f"ip addr del {MGMT}/24 dev xe50" if bridged else f"; ip link set {PORT} down"), check=False)
        log("teardown done")
    return 0


if __name__ == "__main__":
    sys.exit(main())
