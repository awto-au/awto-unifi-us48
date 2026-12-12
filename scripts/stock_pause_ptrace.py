#!/usr/bin/env python3
"""stock_pause_ptrace: S-channel writes stock makes for global 802.3x flow control on / off (#172), with the ptrace tracer.

Usage: stock_pause_ptrace.py      (stock RAM-booted and settled)
- tools/schan_trace.c patches a breakpoint into switchdrvr and NEVER restores it: the tracer must stay alive until the end, and
  the board needs a power cycle afterwards (killing it earlier crashed stock, 2026-12-12). The log is flushed per line and read while it runs.
- Steps: idle 5 s, `flowcontrol` (global on), 6 s, `no flowcontrol`, 6 s. Output tmp/stock_pause/ptrace_<step>.log + .txt. Log tmp/logs/stock_pause_ptrace.log.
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
LOG = ROOT / "tmp/logs/stock_pause_ptrace.log"
HOST = os.environ.get("US48_SWITCH_IP", _ipreg.ip("us48-mgmt"))
SETTLE_S = 6.0  # CLI answers in <1 s; the RPC to both units finishes within the same call, 6 s margin


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def sh(cmd: str, stdin=None, timeout: int = 30) -> bytes:
    r = d.ssh(HOST, cmd, stdin=stdin, timeout=timeout)
    return r.stdout + r.stderr


def main() -> int:
    OUT.mkdir(parents=True, exist_ok=True)
    pid = sh("pidof switchdrvr").decode().split()[0]
    sh("cat > /tmp/schan_trace && chmod +x /tmp/schan_trace", stdin=(ROOT / "tmp/schan_trace").read_bytes(), timeout=60)
    sh(f"rm -f /tmp/pause.log; nohup /tmp/schan_trace -p {pid} -o /tmp/pause.log >/tmp/trace.out 2>&1 &")
    log(f"tracer attached to switchdrvr {pid}; it stays attached until the power cycle")
    time.sleep(5)
    prev = 0
    for name, lines in (("idle", []), ("on", ["enable", "configure", "flowcontrol", "exit"]), ("off", ["enable", "configure", "no flowcontrol", "exit"])):
        if lines:
            subprocess.run([sys.executable, str(ROOT / "scripts/stock_cli.py"), *lines], capture_output=True, timeout=60)
        time.sleep(SETTLE_S)
        data = sh("cat /tmp/pause.log", timeout=60)
        new = b"\n".join(data.split(b"\n")[prev:])
        prev = len(data.split(b"\n"))
        (OUT / f"ptrace_{name}.log").write_bytes(new)
        s = subprocess.run([sys.executable, str(ROOT / "scripts/schan_summarize.py"), str(OUT / f"ptrace_{name}.log")], capture_output=True, text=True)
        (OUT / f"ptrace_{name}.txt").write_text(s.stdout + s.stderr)
        log(f"{name}: {len(new.splitlines())} new trace lines, {len(s.stdout.splitlines())} summary lines")
    return 0


if __name__ == "__main__":
    sys.exit(main())
