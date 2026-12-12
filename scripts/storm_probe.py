#!/usr/bin/env python3
"""storm_probe: which storm-control meter setup drops broadcasts on HR2? (#221)

Usage: storm_probe.py FRONT_IN FRONT_OUT NIC|board:NETDEV [VARIANT...]   e.g. storm_probe.py 50 3 enp7s0 base A B
- Writes CONFIG / MAPPING / meter entry of FRONT_IN over the us48_cmic `schan` parameter, floods broadcast out of NIC for 2 s,
  counts egress packets of FRONT_OUT (GTPKT, only if both are bridged) and CPU rx of FRONT_IN's netdev. Always restores the original CONFIG, MAPPING and zero meter entries.
- Variants: base (nothing written), A (BCAST bit only), B (byte mode quantum 0x100, our driver), C (packet mode quantum 4000),
  D (B + bucket preset full), E (B + max refresh), F (B but BCAST meter index 1), G (byte mode, quantum 4000 = what the driver wrote on the board).
- Board: $US48_SSH / _board; NIC needs SO_BINDTODEVICE (unprivileged on Linux >= 5.7). Log: tmp/logs/storm_probe.log.
"""
import os
import socket
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _board  # noqa: E402
import egress_counters  # noqa: E402
import hwdb  # noqa: E402

LOG = Path(__file__).resolve().parent.parent / "tmp/logs/storm_probe.log"
IPIPE = 10
AUX2 = 0x2000100
CFG_BASE, MAP, METERS = 0x38000200, 0x3A000100, 0x3C1C0000
BCAST_EN, BYTE_MODE = 1 << 13, 1 << 12
FLOOD_S, FLOOD_PAYLOAD = 2.0, 1000
FLOOD_CLASS = os.environ.get("STORM_CLASS", "bc")  # bc | mc | dlf (dlf = pktblast default unknown unicast)


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def entry(refresh: int, bucket: int = 4, count: int = 0) -> list[int]:
    """FP_STORM_CONTROL_METERS: BUCKETCOUNT 0:29, BUCKETSIZE 30:32, REFRESHCOUNT 33:51, EVEN_PARITY 53."""
    w0 = (count & 0x3FFFFFFF) | (bucket & 3) << 30
    w1 = (bucket >> 2) & 1 | refresh << 1
    if (bin(w0).count("1") + bin(w1).count("1")) & 1:
        w1 |= 1 << 21
    return [w0, w1]


def wr(unit: int, op: str, addr: int, words: int, data: list[int]) -> None:
    r = _board.schan_batch([(unit, op, IPIPE, addr, words, data)])[0]
    if r["status"] != "ok":
        raise RuntimeError(r["line"])


def rd(unit: int, op: str, addr: int, words: int) -> list[int]:
    return _board.schan_batch([(unit, op, IPIPE, addr, words, None)])[0]["data"]


def netrx(front: int) -> int:
    """CPU-side rx packets of the port netdev (frames that passed the ingress pipeline to the CPU)."""
    name = f"xe{front}" if front >= 49 else f"ge{front}"
    rc, out = _board.ssh(f"grep '{name}:' /proc/net/dev")
    return int(out.split(":", 1)[1].split()[1])


def flood(nic: str) -> int:
    if nic.startswith("board:"):  # frames from a board netdev (loop-cable partner of FRONT_IN), /tmp/pktblast IF SIZE MS bc
        rc, out = _board.ssh(f"/tmp/pktblast {nic[6:]} {FLOOD_PAYLOAD} {int(FLOOD_S * 1000)} {"" if FLOOD_CLASS == "dlf" else FLOOD_CLASS}", 15)
        return int(out.split(" sent ")[1].split()[0])
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, nic.encode())
    buf, n, end = b"x" * FLOOD_PAYLOAD, 0, time.monotonic() + FLOOD_S
    while time.monotonic() < end:
        for _ in range(200):
            s.sendto(buf, ("255.255.255.255", 9))
        n += 200
    return n


def setup(unit: int, lport: int, v: str, orig_cfg: int) -> None:
    if v.startswith("R"):  # R<variant>: <variant>, then AUX_ARB_CONTROL_2.FP_REFRESH_ENABLE (bit 26) last: a live meter fails the write read-back
        setup(unit, lport, v[1:], orig_cfg)
        wr(unit, "wreg", AUX2, 1, [rd(unit, "rreg", AUX2, 1)[0] | 1 << 26])
        return
    if v == "base":
        return
    cfg_addr = CFG_BASE + lport
    m0 = METERS + lport * 4
    if v == "A":
        wr(unit, "wreg", cfg_addr, 1, [orig_cfg | BCAST_EN])
    elif v in ("B", "D", "E", "F"):
        wr(unit, "wreg", MAP, 1, [0xE64 if v != "F" else 0xE65])
        e = {"B": entry(140625), "D": entry(140625, count=0x3FFFFFFF), "E": entry(0x7FFFF), "F": entry(140625)}[v]
        wr(unit, "wmem", m0 + (1 if v == "F" else 0), 2, e)
        wr(unit, "wreg", cfg_addr, 1, [BYTE_MODE | 0x100 | BCAST_EN])
    elif v == "G":
        wr(unit, "wreg", MAP, 1, [0xE64])
        wr(unit, "wmem", m0, 2, entry(140625))
        wr(unit, "wreg", cfg_addr, 1, [BYTE_MODE | 0xFA0 | BCAST_EN])
    elif v.startswith("ALL"):
        # ALL = every entry of the table a fast meter; ALLn:m = only entries n..m-1
        lo, hi = (0, 120) if v == "ALL" else map(int, v[3:].split(":"))
        wr(unit, "wreg", MAP, 1, [0xE64])
        for i in range(lo, hi):
            wr(unit, "wmem", METERS + i, 2, entry(0x7FFFF, count=0x3FFFFFFF))
        wr(unit, "wreg", cfg_addr, 1, [BYTE_MODE | 0x100 | BCAST_EN])
    elif v.startswith("BIT"):
        # BITn = CONFIG |= 1 << n alone (13 BCAST, 14 KNOWN_L2MC, 15 UNKNOWN_L2MC, 16 KNOWN_IPMC, 17 UNKNOWN_IPMC, 18 DLFBC)
        wr(unit, "wreg", cfg_addr, 1, [orig_cfg | 1 << int(v[3:])])
    elif v.startswith("K"):
        # Kb,r = byte mode quantum 0x100, meter 0 bucketsize b refresh r, count preset 0
        b, r = map(int, v[1:].split(","))
        wr(unit, "wreg", MAP, 1, [0xE64])
        wr(unit, "wmem", m0, 2, entry(r, bucket=b))
        wr(unit, "wreg", cfg_addr, 1, [BYTE_MODE | 0x100 | BCAST_EN])
    elif v == "C":
        wr(unit, "wreg", MAP, 1, [0xE64])
        wr(unit, "wmem", m0, 2, entry(100000))
        wr(unit, "wreg", cfg_addr, 1, [0xFA0 | BCAST_EN])
    else:
        raise SystemExit(f"unknown variant {v}")


def main() -> int:
    if len(sys.argv) < 5:
        print(__doc__)
        return 2
    fin, fout, nic, variants = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3], sys.argv[4:]
    db = hwdb.lite()
    pin, unit, lport = db.port(fin), db.port(fin)["unit"], db.port(fin)["logical"]
    cfg_addr = CFG_BASE + lport
    orig_cfg, orig_map, orig_aux = rd(unit, "rreg", cfg_addr, 1)[0], rd(unit, "rreg", MAP, 1)[0], rd(unit, "rreg", AUX2, 1)[0]
    log(f"front {fin} unit {unit} lport {lport}: CONFIG {orig_cfg:#x} MAPPING {orig_map:#x}; egress counted on front {fout}")
    try:
        for v in variants:
            setup(unit, lport, v, orig_cfg)
            a = egress_counters.read(fout)["GTPKT"]
            c0 = netrx(fin)
            b0 = egress_counters.read(fin)
            sent = flood(nic)
            time.sleep(0.5)
            b = egress_counters.read(fout)["GTPKT"]
            b1 = egress_counters.read(fin)
            c1 = netrx(fin)
            meters = [rd(unit, "rmem", METERS + lport * 4 + i, 2) for i in range(2)]
            log(f"variant {v}: sent {sent} pkts, front {fout} GTPKT +{(b - a) & 0xFFFFFFFF}, front {fin} CPU rx +{c1 - c0}, front {fin} RPKT "
                f"+{(b1.get('RPKT', b1.get('GRPKT', 0)) - b0.get('RPKT', b0.get('GRPKT', 0))) & 0xFFFFFFFF}, meters0..1 {meters}")
            wr(unit, "wreg", cfg_addr, 1, [orig_cfg])
            wr(unit, "wreg", MAP, 1, [orig_map])
            wr(unit, "wreg", AUX2, 1, [orig_aux])
            for i in range(120 if v.startswith("ALL") else 4):
                wr(unit, "wmem", METERS + (i if v.startswith("ALL") else lport * 4 + i), 2, [0, 0])
            time.sleep(1.0)
    finally:
        wr(unit, "wreg", AUX2, 1, [orig_aux])
        wr(unit, "wreg", cfg_addr, 1, [orig_cfg])
        wr(unit, "wreg", MAP, 1, [orig_map])
        for i in range(4):
            wr(unit, "wmem", METERS + lport * 4 + i, 2, [0, 0])
        log(f"restored: CONFIG {rd(unit, 'rreg', cfg_addr, 1)[0]:#x} MAPPING {rd(unit, 'rreg', MAP, 1)[0]:#x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
