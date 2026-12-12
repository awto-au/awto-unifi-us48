#!/usr/bin/env python3
"""link_bounce — failure rate of link bring-up: N admin bounces of a port pair over ssh.

- Default pair = the first hwdb loop pair (ge16 <-> ge17, cabled to each other). Refuses the management port and any port
  in lab.toml `protected` for this unit. Needs both ends of the pair cabled to each other (a bounce only tests link-up with a partner).
- Per round on the board: both down, 1 s, both up, poll carrier every loop pass (tight read loop, no usleep in busybox)
  with a cap, record the time each comes up. A port without carrier at the cap = a failed bring-up.
- Changes admin state of the pair only (ends admin up, as S06 leaves them). Not for a thermal-test window (die0 heat, #204).
- Usage: link_bounce.py [--pair A B] [--rounds N]. Log: tmp/logs/link_bounce.log. Exit 0 = no failed round.
"""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _linklib as L  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
log = L.make_log(ROOT / "tmp/logs/link_bounce.log")
UP_CAP_S = 10  # 1G copper autoneg ~3 s, 10G SerDes ~2 s per port; x3-5
DOWN_S = 1     # both ports down before the next up: partner sees loss of link
ROUND = r'''
a={A}; b={B}; ip link set $a down; ip link set $b down; sleep {DOWN}
t0=$(cut -d' ' -f1 /proc/uptime); ip link set $a up; ip link set $b up; ta=""; tb=""
while :; do t=$(cut -d' ' -f1 /proc/uptime)
  [ -z "$ta" ] && [ "$(cat /sys/class/net/$a/carrier 2>/dev/null)" = 1 ] && ta=$t
  [ -z "$tb" ] && [ "$(cat /sys/class/net/$b/carrier 2>/dev/null)" = 1 ] && tb=$t
  [ -n "$ta" ] && [ -n "$tb" ] && break
  [ $(echo "$t $t0" | awk '{{print ($1-$2 > {CAP})}}') = 1 ] && break
done
echo "R $t0 ${{ta:--}} ${{tb:--}}"
'''


def parse_round(out: str):
    """-> (t0, [ta, tb]) with None for a port that never came up, or None when the board gave no result line."""
    m = re.search(r"R ([\d.]+) (\S+) (\S+)", out)
    if not m:
        return None
    t0 = float(m[1])
    return t0, [None if x == "-" else float(x) - t0 for x in (m[2], m[3])]


def selftest() -> int:
    ok = parse_round("R 100.50 103.50 -") == (100.5, [3.0, None]) and parse_round("garbage") is None
    print("PASS selftest" if ok else "FAIL selftest")
    return 0 if ok else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--pair", nargs=2)
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--selftest", action="store_true", help="parser check, no board")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    import hwdb
    db = hwdb.lite()
    pair = a.pair or [db.netdev(db.loop_pairs()[0][1]), db.netdev(db.loop_pairs()[0][2])]
    prot = [p for p in pair if p in L.protected()]
    if prot:
        log(f"FAIL: {prot} protected (management / lab.toml): refused")
        return 2
    cmd = ROUND.format(A=pair[0], B=pair[1], DOWN=DOWN_S, CAP=UP_CAP_S)
    fails, times = 0, []
    for i in range(1, a.rounds + 1):
        rc, out = L.run(cmd, UP_CAP_S + DOWN_S + 15)  # + ssh connect 8 s and the remote start-up
        res = parse_round(out)
        if res is None:
            log(f"round {i}: no result (rc {rc}: {out.strip()[-120:]})")
            fails += 1
            continue
        t = res[1]
        fails += None in t
        times += [x for x in t if x is not None]
        log(f"round {i}: {pair[0]} {'FAIL' if t[0] is None else f'{t[0]:.1f} s'}, {pair[1]} {'FAIL' if t[1] is None else f'{t[1]:.1f} s'}")
    rng = f"{min(times):.1f}-{max(times):.1f} s" if times else "-"
    log(f"result: {fails}/{a.rounds} rounds with a port not up in {UP_CAP_S} s; link-up {rng}")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
