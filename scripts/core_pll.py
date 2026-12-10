#!/usr/bin/env python3
"""Set the switch core PLL ch0 divider on both units, unit 1 first (#17). VCO 3375 MHz / mdiv = core clock.

Usage: core_pll.py MDIV        (25 = stock 135 MHz; 22/20/18 = 153/169/188)
Writes over the us48_cmic `schan` param: TOP_MISC_CONTROL_1 b11 (CMIC_TO_CORE_PLL_LOAD), CTRL4 mdiv [10:3],
CTRL2 LOAD_EN 0 -> 0x000c0000; reads back CTRL4 + STATUS_1. A us48_cmic reload rewrites CTRL4 to stock.
Host $US48_LX_HOST (lx.py). Log: tmp/logs/core_pll.log.
"""
import _ipreg  # noqa: E402
import os
import pathlib
import subprocess
import sys
from _cli import help_guard  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/core_pll.log"
HOST = os.environ.get("US48_LX_HOST") or _ipreg.ip("us48-boot")
SSH = ["ssh", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "BatchMode=yes",
       "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=5", f"root@{HOST}"]
PARAM = "/sys/module/us48_cmic/parameters/schan"
MISC1, CTRL2, CTRL4, STATUS1 = 0x02031400, 0x02038800, 0x02039000, 0x02040800
CTRL4_STOCK = 0x0006c0c9	# ch0 mdiv 25 in [10:3]
LOAD_EN = 0x000c0000


def main() -> int:
    mdiv = int(sys.argv[1])
    if not 8 <= mdiv <= 255:
        sys.exit(f"mdiv {mdiv} outside the 8-bit field / sane range 8..255")
    ctrl4 = (CTRL4_STOCK & ~(0xff << 3)) | (mdiv << 3)
    # MISC1 b11 lets the CMIC load the PLL; set it (RMW) before the CTRL writes on each unit
    sh = (f"for u in 1 0; do v=$(echo \"$u rreg 16 {MISC1:#010x} 1\" > {PARAM}; cat {PARAM} | sed 's/.*: //'); "
          f"echo \"$u wreg 16 {MISC1:#010x} 1 0x$(printf %08x $((0x$v | 0x800)))\" > {PARAM}; cat {PARAM}; "
          f"for c in \"$u wreg 16 {CTRL4:#010x} 1 {ctrl4:#010x}\" \"$u wreg 16 {CTRL2:#010x} 1 0\" "
          f"\"$u wreg 16 {CTRL2:#010x} 1 {LOAD_EN:#010x}\" \"$u rreg 16 {CTRL4:#010x} 1\" \"$u rreg 16 {STATUS1:#010x} 1\"; "
          f"do echo \"$c\" > {PARAM}; cat {PARAM}; done; done")
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as log:
        log.write(f"--- core_pll mdiv {mdiv} ctrl4 {ctrl4:#010x} host {HOST}\n")
        log.flush()
        # ssh round trip of ~20 echo/cat pairs; 60 s = host-process stall rule
        r = subprocess.run(SSH + [sh], stdout=log, stderr=subprocess.STDOUT, timeout=60)
    print(LOG.read_text().rsplit("--- core_pll", 1)[-1])
    return r.returncode


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
