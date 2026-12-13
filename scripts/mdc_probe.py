#!/usr/bin/env python3
"""mdc_probe: unit 1 MDIO divisor probe to failure (#129): reload us48_cmic with tsc_mdc_div=D, read the TSC download time, ucode version/CRC, xe49/xe50 carrier.

Usage: mdc_probe.py [D[:N] ...]    default 6:1 4:4 2:4  (D = divisor, N = repeats)
- Per run: mod_reload.py (~25 s), then dmesg: unit 1 `tsc: 32736 bytes downloaded in N ms` + `ucode version a042 CRC a081` (stock values), carrier of xe49/xe50 after 15 s.
- Pass = download line present, version/CRC equal, both carriers 1. Always ends with the default (6) loaded again. Board: ssh root@192.168.25.207 (US48_LX_HOST).
- Limits: mod_reload --limit-s 120 (expected ~25 s x 4.8). Log: tmp/logs/mdc_probe.log
"""
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/mdc_probe.log"
ENV = {**os.environ, "US48_LX_HOST": os.environ.get("US48_LX_HOST", "192.168.25.207")}


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def lx(cmd: str, t: int = 30) -> str:
    return subprocess.run([sys.executable, str(ROOT / "scripts/lx.py"), cmd], capture_output=True, text=True, timeout=t, env=ENV).stdout


def run(d: int) -> dict:
    subprocess.run([sys.executable, str(ROOT / "scripts/mod_reload.py"), "--host", f"root@{ENV['US48_LX_HOST']}", "--limit-s", "120", "us48_cmic",
                    "unit0=1", "linkscan=0", f"tsc_mdc_div={d}"], capture_output=True, text=True, timeout=240, env=ENV)
    time.sleep(15)
    out = lx("dmesg | grep -E 'us48_cmic_xe.xe.*(downloaded in|ucode version)' | tail -2; for p in xe49 xe50; do echo $p=$(cat /sys/class/net/$p/carrier); done")
    m = re.findall(r"downloaded in (\d+) ms", out)
    v = re.findall(r"ucode version (\w+) CRC (\w+)", out)
    return {"ms": int(m[-1]) if m else None, "ver": v[-1] if v else None, "x49": "xe49=1" in out, "x50": "xe50=1" in out}


def main() -> int:
    plan = [tuple(map(int, a.split(":") if ":" in a else (a, 1))) for a in sys.argv[1:]] or [(6, 1), (4, 4), (2, 4)]
    try:
        lx("for p in ge15 ge16 ge17 ge24 ge25 ge39 ge40 ge41; do ip link set $p down; done")
        for d, n in plan:
            for i in range(n):
                r = run(d)
                ok = r["ms"] is not None and r["ver"] == ("a042", "a081") and r["x49"] and r["x50"]
                log(f"d={d} run {i + 1}/{n}: download {r['ms']} ms, ucode {r['ver']}, xe49 {r['x49']}, xe50 {r['x50']} -> {'PASS' if ok else 'FAIL'}")
    finally:
        run(6)
        log("default divisor 6 loaded again")
    return 0


if __name__ == "__main__":
    sys.exit(main())
