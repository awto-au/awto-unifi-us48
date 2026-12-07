#!/usr/bin/env python3
"""die_watch — sample die0/die1 for N s under a label (thermal step tests, #204/#117).

Usage: scripts/die_watch.py --label "stack 0, ports down" [--secs 240] [--every 15]
- Stops early at STOP_C. Board access via scripts/lx.py (US48_LX_HOST honoured). Log: tmp/logs/die_watch.log
"""
import argparse
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from apd_thermal import STOP_C, temps  # noqa: E402

LOG = Path(__file__).resolve().parent.parent / "tmp/logs/die_watch.log"


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--label", required=True)
    ap.add_argument("--secs", type=int, default=240)
    ap.add_argument("--every", type=int, default=15)   # die0 moves <= ~4 C/min (#204): 15 s = ~1 C resolution
    a = ap.parse_args()
    t0 = time.monotonic()
    while True:
        d0, d1 = temps()
        log(f"{a.label}: +{time.monotonic() - t0:.0f} s die0 {d0:.1f} die1 {d1:.1f}")
        if d0 >= STOP_C:
            log(f"{a.label}: STOP die0 {d0:.1f} >= {STOP_C}")
            return 1
        if time.monotonic() - t0 >= a.secs:
            return 0
        time.sleep(a.every)


if __name__ == "__main__":
    sys.exit(main())
