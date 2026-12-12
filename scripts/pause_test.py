#!/usr/bin/env python3
"""pause_test: does a 1G ingress into a 100M egress make the switch send / honour pause frames? (#172)

Usage: pause_test.py [MS [CELL [PKT]]]   (default 3000 ms flood; CELL/PKT = MMU IBPCELLSETLIMIT / IBPPKTSETLIMIT of ge16 for the run, restored after)
- Unit 0: temporary bridge ge16 + ge3 (STP off), ge3 forced to 10/100 advertise, unknown-unicast flood from ge17 (loop-cable partner of ge16, unbridged).
- Reports per run: frames sent, ge3 GTPKT, MMU egress drops of ge3, pause frames (ethtool -S tx_pause ge16, rx_pause ge17), ge17 TX stalls.
- Always: bridge removed, ge3 back to full autoneg, /tmp/pktblast removed. Log: tmp/logs/pause_test.log.
"""
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _board  # noqa: E402
import egress_counters  # noqa: E402
import hwdb  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/pause_test.log"
_DB = hwdb.lite()
_, IN, SRC = _DB.loop_pairs()[0]   # unit 0 loop cable: GPHY end, octal end (fronts)
OUT = int(_DB.xloop()[0].a[2:])  # unit 0 end of the cross-unit cable: forced to 100M, its partner ge25 follows
MMU, IBP_CELL, IBP_PKT = 12, 0x200, 0x0
PORTS = range(2, 29) if os.environ.get("PAUSE_ALL") else [_DB.port(IN)["logical"]]  # logical port of the GPHY end; PAUSE_ALL = every front lport
FRAME = 1000


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def sh(cmd: str, t: float = 20) -> str:
    return _board.ssh(cmd, t)[1]


def stat(dev: str, key: str) -> int:
    out = sh(f"ethtool -S {dev} | grep -w {key}")
    return int(out.split(":")[1]) if ":" in out else -1


def snap() -> dict:
    c = egress_counters.read(OUT)
    return {"gt": c["GTPKT"], "drop": c.get("EGRDROPPKT", 0), "txp": stat(f"ge{IN}", "tx_pause"), "rxp": stat(f"ge{SRC}", "rx_pause"),
            "txp17": stat(f"ge{SRC}", "tx_pause"), "rxp8": stat(f"ge{IN}", "rx_pause")}


def main() -> int:
    ms = int(sys.argv[1]) if len(sys.argv) > 1 else 3000
    new = {IBP_CELL: int(sys.argv[2], 0)} if len(sys.argv) > 2 else {}
    if len(sys.argv) > 3:
        new[IBP_PKT] = int(sys.argv[3], 0)
    orig = {}
    for base in new:
        for lp in PORTS:
            orig[base + lp] = _board.schan_batch([(0, "rreg", MMU, base + lp, 1, None)])[0]["data"][0]
    os.system(f"python3 {ROOT}/scripts/lx.py --put {ROOT}/tmp/pktblast_bc /tmp/pktblast >/dev/null")
    try:
        sh(f"chmod +x /tmp/pktblast; ip link set ge{IN} up; ip link set ge{SRC} up; ip link set ge{OUT} up; brctl addbr brt; brctl stp brt off; "
           f"brctl addif brt ge{IN}; brctl addif brt ge{OUT}; ip link set brt up; ethtool -s ge{OUT} autoneg on advertise 0x00f")
        time.sleep(6)
        log(f"ge{OUT}: {sh(f'cat /sys/class/net/ge{OUT}/speed').strip()} Mbit/s; ge{IN}: {sh(f'cat /sys/class/net/ge{IN}/speed').strip()}; "
            f"ge{SRC}: {sh(f'cat /sys/class/net/ge{SRC}/speed').strip()}")
        for base, v in new.items():
            for lp in PORTS:
                o = orig[base + lp]
                r = _board.schan_batch([(0, "wreg", MMU, base + lp, 1, [(o & ~0x3FFF) | v])])[0]
            log(f"MMU {base:#x}+{PORTS[0]}..{PORTS[-1]}: -> {v:#x} ({r['status']})")
        a = snap()
        out = sh(f"/tmp/pktblast ge{SRC} {FRAME} {ms}", ms / 1000 + 15)
        time.sleep(1)
        b = snap()
        d = {k: b[k] - a[k] for k in a}
        log(f"{out.strip()}")
        log(f"ge{OUT} GTPKT +{d['gt']}, ge{OUT} egress drops +{d['drop']}, ge{IN} tx_pause +{d['txp']}, ge{SRC} rx_pause +{d['rxp']}, "
            f"ge{SRC} tx_pause +{d['txp17']}, ge{IN} rx_pause +{d['rxp8']}")
    finally:
        for addr, v in orig.items():
            _board.schan_batch([(0, "wreg", MMU, addr, 1, [v])])
        sh(f"ip link set brt down; brctl delbr brt; ethtool -s ge{OUT} autoneg on advertise 0x03f; rm -f /tmp/pktblast")
        log(f"cleanup done; ge{OUT} advertise restored")
    return 0


if __name__ == "__main__":
    sys.exit(main())
