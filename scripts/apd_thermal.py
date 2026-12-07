#!/usr/bin/env python3
"""apd_thermal — die temperature with all copper ports admin up, PHY auto power-down off vs on (#204, #117).

Steps (fan level held as found): baseline (ports down) -> ge2..ge48 up with phy_apd=1 -> down, phy_apd=0 -> up (hot step last).
- Each step: die0/die1 every SAMPLE_S for STEP_S; carrier count at the end; abort + ports down at STOP_C.
- Needs us48_cmic with the `phy_apd` parameter loaded. Ports are left down; ge1 untouched.
Usage: scripts/apd_thermal.py [--step-s 150]. Log: tmp/logs/apd_thermal.log
"""
import argparse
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
LOG = ROOT / "tmp/logs/apd_thermal.log"
STOP_C = 106.0          # die trip 110 C (mainline/0013), 4 C margin for one sample period of rise
SAMPLE_S = 10           # die0 rose ~2 C/min with all ports up (#117 2026-12-08): 10 s = ~0.3 C per sample
BOARD_CMD_S = 15        # one board shell command over ssh: < 2 s measured; stall guard
PORTS = " ".join(f"ge{i}" for i in range(2, 49))
APD = "/sys/module/us48_cmic/parameters/phy_apd"


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def board(cmd: str) -> str:
    r = subprocess.run([sys.executable, str(ROOT / "scripts/lx.py"), cmd], capture_output=True, text=True,
                       timeout=BOARD_CMD_S)
    if r.returncode:
        raise SystemExit(f"board command failed rc {r.returncode}: {cmd}: {r.stderr.strip()}")
    return r.stdout


def temps() -> tuple[float, float]:
    t = board("cat /sys/class/thermal/thermal_zone4/temp /sys/class/thermal/thermal_zone5/temp").split()
    return int(t[0]) / 1000, int(t[1]) / 1000


def ports(up: bool) -> None:
    board(f"for p in {PORTS}; do ip link set $p {'up' if up else 'down'}; done")


def step(name: str, secs: int) -> bool:
    t0 = time.monotonic()
    first = temps()
    log(f"{name}: start die0 {first[0]:.1f} die1 {first[1]:.1f}")
    while time.monotonic() - t0 < secs:
        time.sleep(SAMPLE_S)
        d0, d1 = temps()
        log(f"{name}: +{time.monotonic() - t0:.0f} s die0 {d0:.1f} die1 {d1:.1f}")
        if d0 >= STOP_C:
            log(f"{name}: STOP die0 {d0:.1f} >= {STOP_C}")
            return False
    carr = board(f"n=0; for p in {PORTS}; do [ \"$(cat /sys/class/net/$p/carrier 2>/dev/null)\" = 1 ] && n=$((n+1)); done; echo $n")
    log(f"{name}: end die0 {d0:.1f} (delta {d0 - first[0]:+.1f}) die1 {d1:.1f}, carrier {carr.strip()} ports")
    return True


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--step-s", type=int, default=150)
    a = ap.parse_args()
    if "No such file" in board(f"cat {APD} 2>&1"):
        log("FAIL us48_cmic has no phy_apd parameter: load the #204 build")
        return 1
    log(f"fan level {board('cat /sys/module/us48_fan/parameters/level').strip()}")
    try:
        ports(False)
        board(f"echo 0 > {APD}")
        step("baseline ports down", a.step_s // 2)
        board(f"echo 1 > {APD}")
        ports(True)
        if not step("all up, apd 1", a.step_s):
            return 1
        ports(False)
        board(f"echo 0 > {APD}")
        ports(True)
        if not step("all up, apd 0", a.step_s):
            return 1
    finally:
        ports(False)
        log("ports ge2..ge48 down")
    return 0


if __name__ == "__main__":
    sys.exit(main())
