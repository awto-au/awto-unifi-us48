#!/usr/bin/env python3
"""reg_sweep: read regdb registers (gen + per-port) of both chips on ours or stock, and diff them (#172, #78).

Usage:
  reg_sweep.py ours  [--out tmp/regsweep/ours.txt]  [--pattern RE] [--blocks 0xa,0xb,0xc] [--ports 30] [--extras]
  reg_sweep.py stock [--out tmp/regsweep/stock.txt] [--host IP] [same filters]     stock: tmp/tsc_read pushed over ssh ubnt
  reg_sweep.py diff A B                              keys whose values differ
- Default pattern: pause / flow control / thresholds (PAUSE|FLOW|XOFF|IBP|E2EFC|HOL|DYN|PGSTATE|MISCCONFIG|COMMAND_CONFIG|XLMAC_PAUSE|PFC|LLFC|BKP|THRESH|LIMIT).
- Skips write-only rows (flags 0x20). Per-port rows are read at offset|port for ports 0..N-1. Reads only (tools/tsc_read.c B lines).
- Output "<unit> <name>[<port>] <addr-hex> <value-hex...>" ('-' = read failed). Log tmp/logs/reg_sweep.log.
"""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _board  # noqa: E402
import higig_dump as hg  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PATTERN = (r"PAUSE|FLOW|XOFF|IBP|E2EFC|HOL|DYN|PGSTATE|MISCCONFIG|COMMAND_CONFIG|PFC|LLFC|BKP|THRESH|LIMIT|SHARED|"
                   r"OP_PORT_CONFIG|OP_QUEUE|PORT_SHARED")


def rows(pattern: str, blocks: set[int], nports: int):
    """[(blk, name, idx|None, addr, words)] from regdb/hr2_regs.tsv."""
    pat = re.compile(pattern)
    out = []
    for ln in (ROOT / "regdb/hr2_regs.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        name, rtype, off, flags = f[1], f[3], int(f[7], 16), int(f[9], 16)
        hit = [b for b in (int(x, 16) for x in f[6].split(",")) if b in blocks]
        if not hit or not pat.search(name) or flags & 0x20 or rtype not in ("gen", "port"):
            continue
        sch = hit[0]
        words = 2 if int(f[12], 16) > 0xFFFFFFFF or int(f[13], 16) else 1
        if rtype == "port":
            out += [(sch, name, p, off | p, words) for p in range(nports)]
        else:
            out.append((sch, name, None, off, words))
    return out


def extras():
    """MAC pause registers addressed per lane: GPORT blocks 2-4 x lanes 0-7 (UniMAC COMMAND_CONFIG, PAUSE_CONTROL, PAUSE_QUANT), XLPORT 5-7 x 4 lanes XLMAC_PAUSE_CTRL."""
    out = []
    for blk in (2, 3, 4):
        for lane in range(8):
            out += [(blk, "UNIMAC_COMMAND_CONFIG", f"b{blk}/l{lane}", 0x10200 | lane, 1), (blk, "UNIMAC_PAUSE_CONTROL", f"b{blk}/l{lane}", 0x1CC00 | lane, 1),
                    (blk, "UNIMAC_PAUSE_QUANT", f"b{blk}/l{lane}", 0x10600 | lane, 1)]
    for blk in (5, 6, 7):
        out += [(blk, "XLMAC_PAUSE_CTRL", f"b{blk}/l{lane}", 0x60D00 | lane, 2) for lane in range(4)]
    return out


def sweep(kind: str, a) -> None:
    lines = []
    rs = rows(a.pattern, {int(x, 0) for x in a.blocks.split(",")}, a.ports) + (extras() if a.extras else [])
    for unit in (0, 1):
        if kind == "ours":  # through the driver's locked schan parameter, not /dev/mem
            vals = []
            for i in range(0, len(rs), 100):
                res = _board.schan_batch([(unit, "rreg", blk, addr, w, None) for blk, _, _, addr, w in rs[i:i + 100]])
                vals += ["-" if r["status"] != "ok" else " ".join(f"{x:08x}" for x in r["data"]) for r in res]
        else:
            txt = hg.run_stock(unit, [f"B {blk} {w} {addr:x}" for blk, _, _, addr, w in rs], a.host)
            got = [ln.split() for ln in txt.splitlines() if ln.startswith("B ")]
            if len(got) != len(rs):
                raise SystemExit(f"unit {unit}: {len(got)} replies for {len(rs)} reads")
            vals = ["-" if g[3] == "ffffffff" or "timeout" in g else " ".join(f"{int(x, 16):08x}" for x in g[4:4 + w]) for (_, _, _, _, w), g in zip(rs, got)]
        for (blk, name, idx, addr, w), v in zip(rs, vals):
            lines.append(f"{unit} {name}{'' if idx is None else f'[{idx}]'} {addr:#x} {v}")
    Path(a.out).parent.mkdir(parents=True, exist_ok=True)
    Path(a.out).write_text("\n".join(lines) + "\n")
    print(f"{len(lines)} registers -> {a.out}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("cmd", choices=("ours", "stock", "diff"))
    ap.add_argument("files", nargs="*")
    ap.add_argument("--out")
    ap.add_argument("--pattern", default=DEFAULT_PATTERN)
    ap.add_argument("--blocks", default="0xa,0xb,0xc")
    ap.add_argument("--ports", type=int, default=30)
    ap.add_argument("--extras", action="store_true", help="add per-lane UniMAC / XLMAC pause registers")
    ap.add_argument("--host", default=hg.tld._ipreg.ip("us48-mgmt") if hasattr(hg.tld, "_ipreg") else None)
    a = ap.parse_args()
    if a.cmd == "diff":
        x, y = [dict((" ".join(ln.split()[:2]), ln.split(None, 2)[2]) for ln in Path(p).read_text().splitlines()) for p in a.files]
        n = 0
        for k in sorted(set(x) | set(y)):
            if x.get(k) != y.get(k):
                print(f"{k}: {x.get(k)} | {y.get(k)}")
                n += 1
        print(f"{n} differ of {len(set(x) | set(y))}")
        return 0
    a.out = a.out or f"tmp/regsweep/{a.cmd}.txt"
    sweep(a.cmd, a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
