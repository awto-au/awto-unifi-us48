#!/usr/bin/env python3
"""reg_snap: read-only snapshot of every regdb register of some S-channel blocks on one unit, and a diff of two snapshots.

Usage:
  reg_snap.py snap --unit 0 [--blk 11,12] [--ports 2,28,29] --out tmp/regsnap/NAME.tsv
  reg_snap.py diff A.tsv B.tsv                       keys whose value differs (counters too: read them as "moved")
- Registers from regdb/hr2_regs.tsv: gen regs once, port regs per --ports (addr | port); arrays (numels > 1) at
  offset + i * 0x100 (the MMU per-CoS layout, docs/driver-internals.md). Reads only (schan rreg, 1 word, 2 if a field passes bit 31).
- A read that NACKs is kept as "err" (not every regdb register exists on HR2).
Log: tmp/logs/reg_snap.log
"""
import argparse
import csv
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _board  # noqa: E402
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/reg_snap.log"
REGDB = ROOT / "regdb/hr2_regs.tsv"


def log(msg: str) -> None:
    LOG.parent.mkdir(parents=True, exist_ok=True)
    print(msg, flush=True)
    with LOG.open("a") as f:
        f.write(time.strftime("%Y-%m-%dT%H:%M:%S%z ") + msg + "\n")


def regs(blks: set[int], ports: list[int]) -> list[tuple[str, int, int, int]]:
    out = []
    with REGDB.open() as f:
        for r in csv.DictReader(f, delimiter="\t"):
            hit = blks & {int(b, 16) for b in r["schan"].split(",")}	# GPORT/XLPORT regs list every instance
            if not hit or r["regtype_name"] not in ("gen", "port"):
                continue
            blk = min(hit)
            off, n = int(r["offset"], 16), int(r["numels"])
            # 64-bit if a field reaches past bit 31; else the second word is a stale buffer word, not data
            w = 2 if any(int(f.split(":")[1]) + int(f.split(":")[2]) > 32 for f in r["fields"].split(",") if f.count(":") == 2) else 1
            for i in range(n):
                a = off + i * 0x100
                tag = f"{r['name']}[{i}]" if n > 1 else r["name"]
                if r["regtype_name"] == "gen":
                    out.append((tag, blk, a, w))
                else:
                    out += [(f"{tag}.p{p}", blk, a | p, w) for p in ports]
    return out


def snap(a) -> int:
    rl = regs({int(b) for b in a.blk.split(",")}, [int(p) for p in a.ports.split(",")])
    res = _board.schan_batch([(a.unit, "rreg", blk, addr, w, None) for _, blk, addr, w in rl])
    out = ROOT / a.out if not Path(a.out).is_absolute() else Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    nerr = 0
    with out.open("w") as f:
        for (name, blk, addr, w), r in zip(rl, res):
            v = "_".join(f"{d:08x}" for d in reversed(r["data"][:w])) if r["status"] == "ok" else "err"
            nerr += v == "err"
            f.write(f"{name}\t{blk}\t{addr:#x}\t{v}\n")
    log(f"snap unit {a.unit} blk {a.blk} ports {a.ports}: {len(rl)} regs, {nerr} err -> {out}")
    return 0


def load(p: str) -> dict[str, str]:
    return {ln.split("\t")[0]: ln.rstrip("\n").split("\t")[3] for ln in Path(p).read_text().splitlines()}


def diff(a) -> int:
    x, y = load(a.a), load(a.b)
    n = 0
    for k in x:
        if k in y and x[k] != y[k]:
            log(f"{k}\t{x[k]}\t{y[k]}")
            n += 1
    log(f"diff {a.a} {a.b}: {n} differ")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sp = ap.add_subparsers(dest="cmd", required=True)
    s = sp.add_parser("snap")
    s.add_argument("--unit", type=int, default=0)
    s.add_argument("--blk", default="11,12")
    s.add_argument("--ports", default="2,28,29")
    s.add_argument("--out", required=True)
    d = sp.add_parser("diff")
    d.add_argument("a")
    d.add_argument("b")
    a = ap.parse_args()
    return snap(a) if a.cmd == "snap" else diff(a)


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
