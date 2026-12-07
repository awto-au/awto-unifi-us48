#!/usr/bin/env python3
"""linerate_test — ASIC forwarding with both endpoints off the board (#203).

Path: Selwyn enp8s0 (10G) -> sw1 -> xe50 (unit 1) -> HiGig -> unit 0 -> front port -> Selwyn enp6s0 (netns; 1G link).
- Board: bridge `brlr` = xe50 + the front port only (STP off, two ports, no loop); deleted again after the run.
- Host: enp7s0f1 moved into netns `lr` (10.99.0.2/24), 10.99.0.1/24 added to enp8s0; both undone after the run.
- iperf3 TCP, both directions, plus board CPU busy % and die temperatures over the run.
Usage: scripts/linerate_test.py [--port ge4] [--secs 10]. Log: tmp/logs/linerate_test.log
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
LOG = ROOT / "tmp/logs/linerate_test.log"
NS, HOST_NIC, UPLINK_NIC = "lr", "enp6s0", "enp8s0"   # enp6s0 <-> front 4: awto-dan docs/lab/lab.toml
A_IP, B_IP = "10.99.0.1", "10.99.0.2"   # test subnet, not house LAN (no registry claim needed)
BOARD_CMD_S = 15        # one board shell command: busybox/brctl < 1 s; ssh setup ~1 s
DIE = "cat /sys/class/thermal/thermal_zone*/temp"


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
    cmd = ["iperf3", "-c", B_IP, "-B", A_IP, "-t", str(secs), "-J"] + (["-R"] if reverse else [])
    out = json.loads(sh(cmd, limit_s=secs + 5))
    return out["end"]["sum_received"]["bits_per_second"] / 1e6


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", default="ge4")
    ap.add_argument("--secs", type=int, default=10)
    a = ap.parse_args()
    log(f"setup: board brlr = xe50 + {a.port}; host {HOST_NIC} -> netns {NS}")
    board(f"brctl addbr brlr; brctl stp brlr off; brctl setfd brlr 0; for p in xe50 {a.port}; do "
          f"ip link set $p up; brctl addif brlr $p; done; ip link set brlr up")
    try:
        sh(["sudo", "ip", "netns", "add", NS])
        sh(["sudo", "ip", "link", "set", HOST_NIC, "netns", NS])
        sh(["sudo", "ip", "-n", NS, "addr", "add", f"{B_IP}/24", "dev", HOST_NIC])
        sh(["sudo", "ip", "-n", NS, "link", "set", HOST_NIC, "up"])
        sh(["sudo", "ip", "addr", "add", f"{A_IP}/24", "dev", UPLINK_NIC])
        srv = subprocess.Popen(["sudo", "ip", "netns", "exec", NS, "iperf3", "-s"],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        # link-up (1G AN ~3 s) + bridge learn: wait for ping, 1 s per try, 10 tries = 1.25 x 8 s
        for i in range(10):
            if subprocess.run(["ping", "-c1", "-W1", "-I", A_IP, B_IP], capture_output=True).returncode == 0:
                break
        else:
            log(f"FAIL no ping {A_IP} -> {B_IP} after 10 tries")
            return 1
        log(f"ping ok after {i + 1} tries; board: {board(DIE).split()}")
        for rev in (False, True):
            c0 = cpu_sample()
            mbps = iperf(a.secs, rev)
            c1 = cpu_sample()
            d = "front->uplink (unit 0 -> unit 1)" if rev else "uplink->front (unit 1 -> unit 0)"
            log(f"RESULT {d}: {mbps:.0f} Mb/s, board CPU busy {busy_pct(c0, c1):.1f} %, die {board(DIE).split()}")
        board(f"ip -s link show {a.port}; ip -s link show xe50")
        srv.terminate()
    finally:
        sh(["sudo", "pkill", "-f", "iperf3 -s"], check=False)
        sh(["sudo", "ip", "addr", "del", f"{A_IP}/24", "dev", UPLINK_NIC], check=False)
        sh(["sudo", "ip", "netns", "del", NS], check=False)
        board(f"ip link set brlr down; brctl delbr brlr; ip link set {a.port} down", check=False)
        log("teardown done (xe50 stays up)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
