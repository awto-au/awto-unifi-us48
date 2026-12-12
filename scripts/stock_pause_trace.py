#!/usr/bin/env python3
"""stock_pause_trace: which registers change when stock switches 802.3x flow control on / off? (#172)

Usage: stock_pause_trace.py [PORT]    (default 0/3 = front 3; stock RAM-booted and settled: stock_ramboot.py, then ~5 min)
- No ptrace (the S-channel tracer hung stock, 2026-12-12): reg_sweep.py reads (tools/tsc_read.c, both units) before and after each FastPath CLI change,
  then the sweeps are diffed. Steps: base, base2 (noise floor), sym, off1, asym, off2, global_on, global_off.
- Output: tmp/stock_pause/<step>.txt (sweep), <step>.cli, diff_<step>.txt vs the previous step. Log: tmp/logs/stock_pause_trace.log.
"""
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _ipreg  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "tmp/stock_pause"
LOG = ROOT / "tmp/logs/stock_pause_trace.log"
HOST = os.environ.get("US48_SWITCH_IP", _ipreg.ip("us48-mgmt"))
SETTLE_S = 5.0  # CLI answers in <1 s and the driver applies it in the same call; 5 s margin for the unit RPC
PY = sys.executable


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def run(args: list[str], timeout: int) -> str:
    r = subprocess.run([PY, *args], capture_output=True, text=True, timeout=timeout)
    return r.stdout + r.stderr


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "0/3"
    OUT.mkdir(parents=True, exist_ok=True)
    cfg = ["enable", "configure", f"interface {port}"]
    steps = [("base", []), ("base2", []), ("sym", [*cfg, "flowcontrol symmetric", "exit", "exit"]), ("off1", [*cfg, "no flowcontrol", "exit", "exit"]),
             ("asym", [*cfg, "flowcontrol asymmetric", "exit", "exit"]), ("off2", [*cfg, "no flowcontrol", "exit", "exit"]),
             ("global_on", ["enable", "configure", "flowcontrol", "exit"]), ("global_off", ["enable", "configure", "no flowcontrol", "exit"])]
    prev = None
    for name, lines in steps:
        if lines:
            (OUT / f"{name}.cli").write_text(run([str(ROOT / "scripts/stock_cli.py"), *lines], 60))
            time.sleep(SETTLE_S)
        f = OUT / f"{name}.txt"
        msg = run([str(ROOT / "scripts/reg_sweep.py"), "stock", "--extras", "--host", HOST, "--out", str(f)], 180)
        log(f"{name}: {msg.strip().splitlines()[-1] if msg.strip() else 'no output'}")
        if prev:
            d = run([str(ROOT / "scripts/reg_sweep.py"), "diff", str(prev), str(f)], 60)
            (OUT / f"diff_{name}.txt").write_text(d)
            log(f"{name} vs previous: {d.strip().splitlines()[-1]}")
        prev = f
    return 0


if __name__ == "__main__":
    sys.exit(main())
