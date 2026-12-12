#!/usr/bin/env python3
"""stock_pause_trace: S-channel writes stock makes when 802.3x flow control is switched on / off (#172).

Usage: stock_pause_trace.py [PORT]    (default 0/3 = front 3; stock RAM-booted and ready: stock_ramboot.py, stock_wait_ready.py)
- Per step: tools/schan_trace.c attached to switchdrvr (-p PID), FastPath CLI lines via stock_cli.py, tracer stopped, log fetched,
  writes summarised by schan_summarize.py. Steps: baseline (no change, noise floor), symmetric, off, asymmetric, off, global flowcontrol, global off.
- Output: tmp/stock_pause/<step>.log + .txt. Log: tmp/logs/stock_pause_trace.log. Stock needs ssh ubnt:ubnt on us48-mgmt (US48_SWITCH_IP).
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
import tsc_lane_dump as d  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "tmp/stock_pause"
LOG = ROOT / "tmp/logs/stock_pause_trace.log"
HOST = os.environ.get("US48_SWITCH_IP", _ipreg.ip("us48-mgmt"))
SETTLE_S = 4.0   # CLI answers in <1 s; the driver programs the MAC within the same call, 4 s = margin for the RPC to the units


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def sh(cmd: str, stdin=None, timeout: int = 30) -> str:
    r = d.ssh(HOST, cmd, stdin=stdin, timeout=timeout)
    return (r.stdout + r.stderr).decode(errors="replace")


def step(name: str, lines: list[str], pid: str) -> None:
    sh("rm -f /tmp/pause.log")
    sh(f"nohup /tmp/schan_trace -p {pid} -o /tmp/pause.log >/tmp/trace.out 2>&1 &")
    time.sleep(2)
    if lines:
        r = subprocess.run([sys.executable, str(ROOT / "scripts/stock_cli.py"), *lines], capture_output=True, text=True, timeout=60)
        (OUT / f"{name}.cli").write_text(r.stdout + r.stderr)
    time.sleep(SETTLE_S)
    sh("pkill -INT schan_trace; sleep 1; pkill schan_trace; true")
    data = d.ssh(HOST, "cat /tmp/pause.log", timeout=30).stdout
    (OUT / f"{name}.log").write_bytes(data)
    s = subprocess.run([sys.executable, str(ROOT / "scripts/schan_summarize.py"), str(OUT / f"{name}.log")], capture_output=True, text=True)
    (OUT / f"{name}.txt").write_text(s.stdout + s.stderr)
    log(f"{name}: {len(data.splitlines())} trace lines, {len(s.stdout.splitlines())} summary lines")


def main() -> int:
    port = sys.argv[1] if len(sys.argv) > 1 else "0/3"
    OUT.mkdir(parents=True, exist_ok=True)
    pid = sh("pidof switchdrvr").split()[0]
    sh("cat > /tmp/schan_trace && chmod +x /tmp/schan_trace", stdin=(ROOT / "tmp/schan_trace").read_bytes(), timeout=60)
    log(f"stock {HOST}, switchdrvr pid {pid}, port {port}")
    cfg = ["enable", "configure", f"interface {port}"]
    step("baseline", [], pid)
    step("sym", [*cfg, "flowcontrol symmetric", "exit", "exit"], pid)
    step("off1", [*cfg, "no flowcontrol", "exit", "exit"], pid)
    step("asym", [*cfg, "flowcontrol asymmetric", "exit", "exit"], pid)
    step("off2", [*cfg, "no flowcontrol", "exit", "exit"], pid)
    step("global_on", ["enable", "configure", "flowcontrol", "exit"], pid)
    step("global_off", ["enable", "configure", "no flowcontrol", "exit"], pid)
    sh("rm -f /tmp/pause.log /tmp/schan_trace /tmp/trace.out")
    return 0


if __name__ == "__main__":
    sys.exit(main())
