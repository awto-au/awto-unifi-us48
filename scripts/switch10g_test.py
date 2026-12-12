#!/usr/bin/env python3
"""switch10g_test: 10G L2 switching through the US-48 chip, Selwyn <-> woomera (ours; stock = same cabling after stock_ramboot).

Usage: switch10g_test.py [--apply] [--secs 10]
- Cabling (Dan): Selwyn enp7s0 (SR, 192.168.25.30) -> xe49, woomera enp0s2 (SR, 192.168.25.41, iperf3 server :5701) -> xe50; nothing else on xe49/xe50.
- Board (ours): br0 removed, bridge bt10{xe49, xe50} STP off, nothing else bridged; afterwards bt10 removed and br0 rebuilt (S06us48-bridge). Stock: skip the board part (--no-board).
- Tests: TCP 4 streams forward / reverse / both ways, UDP 1472 B and 64 B at 10 Gbit/s offered. Reports Gbit/s, retransmits, UDP loss %, and the chip's xe49/xe50 packet counters (frames forwarded in hardware) (zero CPU packets = hardware forwarding).
- Limits: iperf3 --connect-timeout 5 s, each run secs + 15 s (expiry = FAIL); log tmp/logs/switch10g_test.log. Dry run prints the commands.
"""
import argparse
import json
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _board  # noqa: E402
import egress_counters  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/switch10g_test.log"
SRC_IP, DST_IP, DST_PORT = "192.168.25.30", "192.168.25.41", "5701"
RUNS = [("tcp fwd", ["-P", "4"]), ("tcp rev", ["-P", "4", "-R"]), ("tcp both", ["-P", "4", "--bidir"]),
        ("udp 1472B", ["-u", "-b", "10G", "-l", "1472"]), ("udp 64B", ["-u", "-b", "10G", "-l", "64"])]


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def board(cmd: str, apply: bool, t: float = 30) -> str:
    log(f"$ board: {cmd[:200]}")
    return _board.ssh(cmd, t)[1] if apply else ""


def counters() -> dict:
    return {p: egress_counters.read(p) for p in (49, 50)}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--apply", action="store_true")
    ap.add_argument("--secs", type=int, default=10)
    ap.add_argument("--no-board", action="store_true", help="stock: no board commands")
    a = ap.parse_args()
    try:
        if not a.no_board:
            board("ip link set br0 down; brctl delbr br0; brctl addbr bt10; brctl stp bt10 off; brctl addif bt10 xe49; brctl addif bt10 xe50; "
                  "ip link set xe49 up; ip link set xe50 up; ip link set bt10 up", a.apply)
            time.sleep(8 if a.apply else 0)
        for name, extra in RUNS:
            cmd = ["iperf3", "-B", SRC_IP, "-c", DST_IP, "-p", DST_PORT, "-t", str(a.secs), "--connect-timeout", "5000", "-J", *extra]
            log(f"=== {name}: {' '.join(cmd)}")
            if not a.apply:
                continue
            c0 = counters() if not a.no_board else {}
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=a.secs + 15)
            c1 = counters() if not a.no_board else {}
            try:
                j = json.loads(r.stdout)
                end = j["end"]
                if "sum_sent" in end:
                    s, rcv = end["sum_sent"], end.get("sum_received", end["sum_sent"])
                    log(f"{name}: sent {s['bits_per_second'] / 1e9:.2f} Gbit/s, received {rcv['bits_per_second'] / 1e9:.2f} Gbit/s, retransmits {s.get('retransmits', '-')}")
                else:
                    s = end["sum"]
                    log(f"{name}: {s['bits_per_second'] / 1e9:.2f} Gbit/s, lost {s['lost_packets']}/{s['packets']} ({s['lost_percent']:.2f} %), jitter {s['jitter_ms']:.3f} ms")
            except (ValueError, KeyError):
                log(f"{name}: FAIL iperf3 rc={r.returncode}: {(r.stdout + r.stderr)[-300:]}")
            if c0:
                for p in (49, 50):
                    d = {k: (c1[p][k] - c0[p][k]) & 0xFFFFFFFFFF for k in ("RPKT", "TPKT") if k in c0[p]}
                    log(f"  xe{p} chip counters delta: {d}")
    finally:
        if not a.no_board:
            board("ip link set bt10 down; brctl delbr bt10; /etc/rc.d/S06us48-bridge start >/dev/null 2>&1; ip addr flush dev br0", a.apply, 60)
    return 0


if __name__ == "__main__":
    sys.exit(main())
