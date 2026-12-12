#!/usr/bin/env python3
"""storm_test: per-class storm limits through the sysfs `storm_ctl` of the module under test (#221).

Usage: storm_test.py UNIT   (0: ingress ge16, egress ge3, flood from ge17; 1: ingress ge40, egress ge26, flood from ge41)
- Temporary bridge of ingress + egress port (STP off) on the board, loop-cable partner unbridged; ingress port limited to
  20 / 64 Mbit/s per class (bc, mc, dlf) via sysfs; 2 s flood; prints egress Mbit/s per class and with the limit off.
- Always removes the bridge, resets `storm_ctl` to off, deletes /tmp/pktblast. Log: tmp/logs/storm_test.log.
"""
import os
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _board  # noqa: E402
import egress_counters  # noqa: E402
import storm_probe  # noqa: E402
import hwdb  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/storm_test.log"
EGRESS = {0: 3, 1: 26}   # non-loop copper fronts per unit
PORTS = {u: (g, EGRESS[u], o) for u, g, o in hwdb.lite().loop_pairs()}   # (ingress, egress, flood) fronts
LIMITS_KBPS = (20000, 64000)
FRAME_BYTES = storm_probe.FLOOD_PAYLOAD + 4  # pktblast SIZE excludes FCS


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def sh(cmd: str) -> str:
    rc, out = _board.ssh(cmd, 20)
    return out


def main() -> int:
    unit = int(sys.argv[1]) if len(sys.argv) == 2 else sys.exit(print(__doc__) or 2)
    fin, fout, fsrc = PORTS[unit]
    rc = os.system(f"python3 {ROOT}/scripts/lx.py --put {ROOT}/tmp/pktblast_bc /tmp/pktblast >/dev/null")
    log(f"unit {unit}: ingress ge{fin}, egress ge{fout}, flood ge{fsrc}")
    try:
        sh(f"chmod +x /tmp/pktblast; ip link set ge{fin} up; ip link set ge{fsrc} up; brctl addbr brt; brctl stp brt off; "
           f"brctl addif brt ge{fin}; brctl addif brt ge{fout}; ip link set brt up")
        time.sleep(3)
        for cls in ("bc", "mc", "dlf"):
            storm_probe.FLOOD_CLASS = cls
            for kbps in (0, *LIMITS_KBPS):
                lim = {"bc": f"{kbps} 0 0", "mc": f"0 {kbps} 0", "dlf": f"0 0 {kbps}"}[cls] if kbps else "off"
                sh(f"echo '{lim}' > /sys/class/net/ge{fin}/storm_ctl")
                time.sleep(1)
                a = egress_counters.read(fout)["GTPKT"]
                sent = storm_probe.flood(f"board:ge{fsrc}")
                time.sleep(0.5)
                got = (egress_counters.read(fout)["GTPKT"] - a) & 0xFFFFFFFF
                mbps = got * (FRAME_BYTES + 4) * 8 / storm_probe.FLOOD_S / 1e6
                log(f"{cls} limit {kbps / 1000:g} Mbit/s: sent {sent}, egress {got} pkts = {mbps:.1f} Mbit/s")
        log("storm_meters ge%d: %s" % (fin, re.sub(r"\s+", " ", sh(f"cat /sys/class/net/ge{fin}/storm_meters"))))
    finally:
        sh(f"echo off > /sys/class/net/ge{fin}/storm_ctl; ip link set brt down; brctl delbr brt; rm -f /tmp/pktblast")
        log(f"cleanup done; storm_ctl ge{fin}: {sh(f'cat /sys/class/net/ge{fin}/storm_ctl').strip()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
