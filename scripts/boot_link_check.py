#!/usr/bin/env python3
"""boot_link_check — does every cabled port link after a boot? N software reboots of the board over ssh.

- Expected live = cabled ports that are admin up at boot (lab.toml us48 ends + management port + hwdb loop pairs; see _linklib.cabled).
- Per round: `reboot` over ssh, wait for ping to drop, wait for ssh, then on the board poll carrier of the expected ports
  (cap LINK_S) and report time-to-link + sfpwatch resets of this boot (/tmp/messages). A port still down at the cap = failure.
- Reboots the board (warm, autochain boots kernel0): not for a thermal-test window, never while another session owns the board.
- Usage: boot_link_check.py [--rounds N] [--selftest]. Log: tmp/logs/boot_link_check.log. Exit 0 = every round linked all.
"""
import argparse
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _linklib as L  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
log = L.make_log(ROOT / "tmp/logs/boot_link_check.log")
DOWN_S = 15    # `reboot` -> board stops answering ping: shutdown ~2 s (warm_reboot_test.py); x7
UP_S = 60      # stops answering -> ssh up: banner ~1 s + autochain boot ~20 s (warm_reboot_test.py, 45 s there); x2.5
LINK_S = 20    # after ssh: S06 sets all ports up; 1G copper autoneg ~3 s, SerDes ~2 s (docs/port-map.md); x5 on the slowest
POLL_S = 0.5   # host-side ping poll period: ~LAN RTT x 1000, cheap
REMOTE = r"""
i=0; ports="{PORTS}"
while [ $i -lt {CAP} ]; do
  up=0; n=0; for p in $ports; do n=$((n+1)); [ "$(cat /sys/class/net/$p/carrier 2>/dev/null)" = 1 ] && up=$((up+1)); done
  [ $up = $n ] && break
  i=$((i+1)); sleep 1
done
echo "T $(cut -d. -f1 /proc/uptime) waited=$i"
for p in $ports; do echo "C $p $(cat /sys/class/net/$p/carrier 2>/dev/null || echo 0)"; done
echo "R $(grep -c 'down/up' /tmp/messages 2>/dev/null)"
"""


def parse(out: str):
    """-> (uptime s, waited s, {port: carrier}, sfpwatch resets) or None."""
    t = re.search(r"T (\d+) waited=(\d+)", out)
    if not t:
        return None
    car = {m[1]: m[2] for m in re.finditer(r"^C (\S+) (\d)", out, re.M)}
    r = re.search(r"^R (\d+)", out, re.M)
    return int(t[1]), int(t[2]), car, int(r[1]) if r else -1


def selftest() -> int:
    ok = parse("T 31 waited=4\nC ge1 1\nC ge8 0\nR 2\n") == (31, 4, {"ge1": "1", "ge8": "0"}, 2) and parse("x") is None
    print("PASS selftest" if ok else "FAIL selftest")
    return 0 if ok else 1


def wait_ping(want: bool, cap_s: float, ip: str) -> float | None:
    t0 = time.monotonic()
    while L.ping(ip) != want:
        if time.monotonic() - t0 >= cap_s:
            return None
        time.sleep(POLL_S)
    return time.monotonic() - t0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--rounds", type=int, default=5)
    ap.add_argument("--selftest", action="store_true", help="parser check, no board")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    ip, exp = L.host(), L.expected_up()
    bad = 0
    for i in range(1, a.rounds + 1):
        L.run("reboot", 15)  # rc 255 expected: the connection drops
        if wait_ping(False, DOWN_S, ip) is None:
            log(f"round {i}: board still answering ping {DOWN_S} s after reboot")
            bad += 1
            continue
        if wait_ping(True, UP_S, ip) is None:
            log(f"round {i}: no ping {UP_S} s after the board went down")
            bad += 1
            continue
        res, t0 = None, time.monotonic()
        while res is None and time.monotonic() - t0 < UP_S:
            rc, out = L.run(REMOTE.format(PORTS=" ".join(exp), CAP=LINK_S), LINK_S + 20)
            res = parse(out)
            if res is None:
                time.sleep(POLL_S)
        if res is None:
            log(f"round {i}: ssh not up {UP_S} s after ping")
            bad += 1
            continue
        up_s, waited, car, resets = res
        miss = [p for p in exp if car.get(p) != "1"]
        log(f"round {i}: uptime {up_s} s at check, linked after {waited} s; missing {miss or 'none'}; sfpwatch resets {resets}")
        bad += bool(miss)
    log(f"result: {bad}/{a.rounds} boots with an expected port down ({' '.join(exp)})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
