#!/usr/bin/env python3
"""egress_counters: read-only chip counters of one front port, snapshot then delta (#220, awto-unvr#413).

Usage: egress_counters.py snap FRONT     read the counters, save tmp/egress/<FRONT>.json (FRONT 1-50)
       egress_counters.py delta FRONT    read again, print the change since `snap`
- Counters (S-channel reads over ssh, us48_cmic `schan` parameter, no writes): GPORT GRPKT / GTPKT / GRXPF (pause frames received); xe ports RPKT / TPKT,
  MMU EGRDROPPKT per COS 0-7 (egress tail drop; MMU port = logical port, same addressing as the CPU port read in us48_cmic_core.c).
- Board address from _board (US48_LX_HOST for the ssh host). Log: tmp/logs/egress_counters.log.
"""
import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _board  # noqa: E402
import hwdb  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/egress_counters.log"
SNAP_DIR = ROOT / "tmp/egress"
MMU = 12
GPORT = {"GRPKT": 0x1B00, "GTPKT": 0x3800, "GRXPF": 0x200}
XLPORT = {"RPKT": 0xB00, "TPKT": 0x4C00}  # XLMAC counters of the xe ports (block 5, TSC lane)
BLK_XLPORT = 5
EGRDROP_BASE = 0x101000  # + (cos << 8) + MMU port
_DB = hwdb.lite()


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def read(front: int) -> dict[str, int]:
    p = _DB.port(front)
    unit = p["unit"]
    names, ops = [], []
    if front >= 49:  # SFP+ / SFP: XLMAC on XLPORT0, lane from the "TSC lane N" text
        blk, lane, regs = BLK_XLPORT, int(p["lane"].rsplit(" ", 1)[1]), XLPORT
    else:
        (blk, lane), regs = _DB.gport(front), GPORT
    for n, off in regs.items():
        names.append(n)
        ops.append((unit, "rreg", blk, off | lane, 2, None))
    for cos in range(8):
        names.append(f"EGRDROPPKT_cos{cos}")
        ops.append((unit, "rreg", MMU, EGRDROP_BASE + (cos << 8) + p["logical"], 1, None))
    res = _board.schan_batch(ops)
    bad = [r["line"] for r in res if r["status"] != "ok"]
    if bad:
        raise RuntimeError(f"read failed: {bad[0]}")
    return {n: r["data"][0] for n, r in zip(names, res)}


def main() -> int:
    if len(sys.argv) != 3 or sys.argv[1] not in ("snap", "delta") or not sys.argv[2].isdigit():
        print(__doc__)
        return 2
    cmd, front = sys.argv[1], int(sys.argv[2])
    now = read(front)
    path = SNAP_DIR / f"{front}.json"
    if cmd == "snap":
        SNAP_DIR.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps({"t": time.time(), "c": now}))
        log(f"front {front} snap: {now}")
        return 0
    old = json.loads(path.read_text())
    log(f"front {front} delta over {time.time() - old['t']:.1f} s: " + ", ".join(f"{k} +{now[k] - v}" for k, v in old["c"].items()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
