#!/usr/bin/env python3
"""hg_reup_test: cross-unit traffic survives a HiGig bring-up again on a live stack and a us48_cmic_xe-only reload (#201).

Usage: scripts/hg_reup_test.py [--steps 3,4,1,xe]
- Steps: 3 / 4 / 1 = `echo N > us48_cmic_xe/parameters/higig` (bring-up again on unit 0 / unit 1 / both, no reset);
  xe = mod_reload.py us48_cmic_xe (unit 1 cold init under a live unit 0, stack rebuilt) + loop ports up.
- After each step: xunit_throughput.py --runs 1 (cross-unit ping + TCP + learn). FAIL -> full us48_cmic reload before the next.
Log: tmp/logs/hg_reup_test.log
"""
import argparse
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402
import hwdb  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/hg_reup_test.log"
PY = sys.executable
L0, L1 = hwdb.lite().loops()
UP = f"{L0.g} {L0.o} {L1.g} {L1.o} ge4 ge25"
# xunit --runs 1: FAIL run 17 s, PASS 12 s (2026-12-12) x 1.25 = 21 s + ~1 s per ssh call for 4 extra calls; expiry = FAIL
XUNIT_S = 26
# mod_reload: ~10 s measured 2026-12-12; 60 s covers its own console fallback after a lost ssh (its limit); expiry = logged
RELOAD_S = 60


def log(msg: str) -> None:
    LOG.parent.mkdir(parents=True, exist_ok=True)
    line = time.strftime("%Y-%m-%dT%H:%M:%S%z ") + msg
    print(line, flush=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def run(args: list[str], limit: int) -> tuple[int, str]:
    try:
        r = subprocess.run(args, capture_output=True, text=True, timeout=limit)
    except subprocess.TimeoutExpired:
        log(f"TIMEOUT {limit} s: {' '.join(args)}")
        return 1, ""
    return r.returncode, r.stdout + r.stderr


def lx(cmd: str) -> str:
    return run([PY, str(ROOT / "scripts/lx.py"), cmd], 20)[1].strip()


def xunit() -> bool:
    rc, out = run([PY, str(ROOT / "scripts/xunit_throughput.py"), "--runs", "1"], XUNIT_S)
    for ln in out.splitlines():
        if any(k in ln for k in ("ping:", "Mb/s,", "FAIL")):
            log("  " + ln.split(" ", 1)[1])
    return rc == 0


def reload(mod: str = "us48_cmic") -> None:
    rc, out = run([PY, str(ROOT / "scripts/mod_reload.py"), mod], RELOAD_S)
    log(f"reload {mod} rc {rc}: {out.strip().splitlines()[-1] if out.strip() else ''}")
    lx(f"for p in {UP}; do ip link set $p up; done")
    time.sleep(6)	# copper AN on ge16/ge40 after admin up (~3 s, ge25 ~6 s; mod_reload notes)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--steps", default="3,4,1,xe")
    a = ap.parse_args()
    res = {}
    for st in a.steps.split(","):
        if st == "xe":
            reload("us48_cmic_xe")
            log("  " + lx("dmesg | grep -E 'stack: (units|not up)' | tail -1"))
        else:
            lx(f"echo {int(st)} > /sys/module/us48_cmic_xe/parameters/higig")
        ok = xunit()
        res[st] = ok
        log(f"step {st}: {'PASS' if ok else 'FAIL'}")
        if not ok:
            reload()
    log("summary: " + ", ".join(f"{k}={'PASS' if v else 'FAIL'}" for k, v in res.items()))
    return 0 if all(res.values()) else 1


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
