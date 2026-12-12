#!/usr/bin/env python3
"""init_oracle_phase: SDK hooks alone vs the stock ops of their phases, per op (not last-write-only) (#233).

Usage: python3 scripts/init_oracle_phase.py [A5,A10]
- Builds bcm_hr2_sdk_init.c with tools/init_oracle_hooks_entry.c (MISCCONFIG preloaded with the stock skid value), runs port maps + MMU init.
- Compares the final value per key inside each phase with the stock ops of that phase (blk 5/6 excluded: dropped-write list); also ours-only keys.
- Exit 0 only with no mismatch. Log: tmp/logs/init_oracle.log
"""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import init_oracle as io  # noqa: E402
from _cli import help_guard  # noqa: E402

PRELOAD = "12 02025a00 1d6d\n"   # MISCCONFIG as written before A10 (SKIDMARKER = 3)


def main() -> int:
    phases = (sys.argv[1] if len(sys.argv) > 1 else "A5,A10").split(",")
    pre = io.BUILD / "hooks_preload.txt"
    io.BUILD.mkdir(parents=True, exist_ok=True)
    pre.write_text(PRELOAD)
    _seq, st, _info = io.build_ours(["tools/init_oracle_hooks_entry.c", "common/bcm-cmic/bcm_hr2_sdk_init.c"], "hooks_only", io.DEFAULT_MASK, str(pre))
    ops = io.load_stock()
    ph, _ids = io.assign_phases(ops, io.Namer())
    bad = 0
    seen = set()
    for p in phases:
        ex = {o.key: o.words for i, o in enumerate(ops) if ph[i] == p and o.blk not in (5, 6)}
        seen |= set(ex)
        mm = [k for k in ex if st.get(k) != ex[k]]
        io.say(f"{p}: {len(ex)} stock keys, {len(mm)} mismatches {mm[:3]}")
        bad += len(mm)
    extra = [k for k in st if k not in seen]
    io.say(f"ours-only keys: {len(extra)} {extra[:3]}")
    return 1 if bad + len(extra) else 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
