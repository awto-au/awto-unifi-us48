#!/usr/bin/env python3
"""Recover a wedged unit 1 from running Linux, no power cycle (#167, #17).

Usage: unit1_perst.py [--no-rescan]
Removes 01:00.x, pulses PERST# from the unit 0 root port (PAXB CLK_CONTROL, as awto-uboot pcie.c perst_cycle), waits for
the link, clears the DRAM marker, rescans so us48_pci probes again. A still-wedged unit 1 hangs a1 on the probe's first
BAR read (same state as before: power cycle). Host $US48_LX_HOST (lx.py). Log: tmp/logs/unit1_perst.log.
"""
import _ipreg  # noqa: E402
import os
import pathlib
import subprocess
import sys
from _cli import help_guard  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/unit1_perst.log"
HOST = os.environ.get("US48_LX_HOST") or _ipreg.ip("us48-boot")
SSH = ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
       "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=5", f"root@{HOST}"]
# Board-side bounds: link wait 150 ms (PCIe Base r6 6.6.1: 100 ms + 20 ms Detect, x1.25); 1 ms poll -> 150 tries.
# Config wait 90 ms after release (100 ms minus 10 %). ssh call: stall 60 s (host-process rule).
BOARD = r"""
set -e
P=0x18012000
for d in 0000:01:00.1 0000:01:00.0; do [ -e /sys/bus/pci/devices/$d ] && echo 1 > /sys/bus/pci/devices/$d/remove; done
v=$(devmem $P); echo "CLK_CONTROL before $v LINK_STATUS $(devmem $((P+0xf0c)))"
devmem $P 32 $((v & ~7)); usleep 90; devmem $P 32 $(((v & ~7) | 1))
n=0; while [ $(( $(devmem $((P+0xf0c))) & 0xc )) -ne 12 ]; do n=$((n+1)); [ $n -gt 150 ] && { echo "FAIL no link after $n ms"; exit 3; }; usleep 1000; done
echo "link up after ~$n ms; CLK_CONTROL $(devmem $P) LINK_STATUS $(devmem $((P+0xf0c)))"
usleep 90000
devmem 0x6e0ff000 32 0; devmem 0x6e0ff004 32 0
"""
RESCAN = r"""
echo 1 > /sys/bus/pci/rescan
dmesg | tail -n 15
ls /sys/class/net | tr '\n' ' '; echo
"""


def main() -> int:
    help_guard(__doc__)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    script = BOARD + ("" if "--no-rescan" in sys.argv else RESCAN)
    with LOG.open("a") as log:
        log.write(f"--- unit1_perst host {HOST}\n")
        log.flush()
        try:
            r = subprocess.run(SSH + [script], stdout=log, stderr=subprocess.STDOUT, timeout=60)
        except subprocess.TimeoutExpired:
            log.write("FAIL ssh silent 60 s: a1 likely hung on the unit 1 probe (still wedged); console + power cycle\n")
            r = None
    print(LOG.read_text().rsplit("--- unit1_perst", 1)[-1])
    return 2 if r is None else r.returncode


if __name__ == "__main__":
    sys.exit(main())
