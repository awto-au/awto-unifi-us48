#!/usr/bin/env python3
"""cmic_swap — replace us48_cmic + us48_cmic_xe on the running board with copies in /tmp, bridge and daemons restored.

Usage: cmic_swap.py [--core-args "zc=1"] [--xe-args ""]   (modules already copied: lx.py --put ... /tmp/us48_cmic.ko)
- Over the console socket: br0 (the ssh path) goes away during the swap.
- Board order: stop lldpd/sfpwatch, br0 down + delbr, all ge/xe down (an attached PHY pins the module), rmmod xe + core,
  insmod /tmp copies, then the S04 link-up tail, S06 bridge, S07 lldpd, S08 sfpwatch.
- Pass = ping 192.168.25.210 from the host afterwards. Log: tmp/logs/cmic_swap.log
"""
import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import console  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/cmic_swap.log"
MGMT = "192.168.25.210"
TIO_TAIL = ROOT / "tmp/logs/tio-us48.log"
# Board side: swaps measured 24.1, 24.1, ~29 s (2026-12-09, tmp/logs/cmic_swap.log); 1.25x 29 s. Expiry = no marker.
SWAP_S = 36.0
# br0 ports forward after STP forward delay 4 s x2 (S06) + link-up; 1.25x of 10 s. Expiry = ping failed, console still works.
PING_S = 12.5

BOARD = r"""
for p in $(pidof lldpd sfpwatch.sh 2>/dev/null); do kill $p; done
pkill -f sfpwatch 2>/dev/null
ip link set br0 down 2>/dev/null; brctl delbr br0 2>/dev/null
for i in /sys/class/net/ge* /sys/class/net/xe*; do ip link set ${i##*/} down; done
rmmod us48_cmic_xe && rmmod us48_cmic && insmod /tmp/us48_cmic.ko unit0=1 CORE && insmod /tmp/us48_cmic_xe.ko XE
echo SWAP_""RC=$?
for i in ge1 xe49 xe50; do echo 1 > /proc/sys/net/ipv6/conf/$i/disable_ipv6; ip link set $i up; done
ip addr add 192.168.25.207/24 dev ge1
ip route add 192.168.25.0/24 dev ge1 table 207 2>/dev/null
ip rule del from 192.168.25.210 lookup 210 2>/dev/null
/etc/rc.d/S06us48-bridge; /etc/rc.d/S07us48-lldpd; /etc/rc.d/S08us48-sfpwatch
echo SWAP_""DONE
"""


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--core-args", default="")
    ap.add_argument("--xe-args", default="")
    a = ap.parse_args()
    script = BOARD.replace("CORE", a.core_args).replace("XE", a.xe_args)
    cmd = "; ".join(ln for ln in script.strip().splitlines())
    if not console.start():
        log("console not available")
        return 2
    t0 = time.monotonic()
    with console.Session() as s:
        # Both copies must exist before anything is unloaded: a failed copy + rmmod = no ge1 = wdt-guard reboot (#208)
        s.send_line('ls /tmp/us48_cmic.ko /tmp/us48_cmic_xe.ko >/dev/null && echo KO_""PRESENT || echo KO_""MISSING')
        try:
            hit = s.expect([b"KO_PRESENT", b"KO_MISSING"], 2.5, "module copy check")  # shell answers in ms; console 0.3 s
        except console.Timeout as e:
            log(f"module copy check: {e}")
            return 1
        if hit != b"KO_PRESENT":
            log("/tmp/us48_cmic.ko or /tmp/us48_cmic_xe.ko missing on the board: nothing unloaded")
            return 1
        s.send_line(cmd)
        try:
            s.expect([b"SWAP_DONE"], SWAP_S, "swap marker")  # kmsg can land before its CRLF
        except console.Timeout as e:
            log(f"no SWAP_DONE: {e}")
            return 1
    text = TIO_TAIL.read_bytes()[-20000:].decode(errors="replace")  # expect() returns only the pattern
    rc = text.split("SWAP_RC=")[-1][:3].strip() if "SWAP_RC=" in text else "?"
    log(f"board swap rc={rc} in {time.monotonic() - t0:.1f} s")
    t1 = time.monotonic()
    while time.monotonic() - t1 < PING_S:
        if subprocess.run(["ping", "-c", "1", "-W", "1", MGMT], capture_output=True).returncode == 0:
            log(f"{MGMT} answers {time.monotonic() - t1:.1f} s after the swap")
            return 0 if rc.startswith("0") else 1
    log(f"{MGMT} silent {PING_S} s after the swap (console still up)")
    return 1


if __name__ == "__main__":
    sys.exit(main())
