#!/usr/bin/env python3
"""u2_xe1_warm — get awto-uboot with a working xe1 (SFP+ 1) via the #213 workaround, board in mainline Linux.

Usage: scripts/u2_xe1_warm.py [--from-uboot] [--no-prep]
- --from-uboot: board at the awto-uboot prompt: `us48boot` first, wait for ssh.
- --no-prep: only ethact/ipaddr/serverip (tests whether the driver alone brings xe1 up warm).
- Linux: clear unit 1 EN_CHIP_RESET (0x18012f18) through the us48_pci window -> `dev.py uboot --reboot` (unit 1 keeps
  Linux's init) -> xe1 prep line (TX credit cycle, ethact/ipaddr/serverip) -> ping the host until alive.
- Host $US48_LX_HOST (default 192.168.25.210 = br0). Log: tmp/logs/dev.log
"""
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import u2_cold  # noqa: E402
import console  # noqa: E402
from dev import log  # noqa: E402
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
HOST = os.environ.get("US48_LX_HOST", "192.168.25.210")	# ip-registry us48-br0
SERVER = "192.168.25.30"	# ip-registry selwyn
F18_CLEAR = ("B=$(cut -c1-18 /sys/bus/pci/devices/0000:01:00.0/resource | head -1); I=$((B+0x2c1c)); W=$((B+0x7f18)); "
             "old=$(devmem $I); devmem $I 32 0x18012001; devmem $I >/dev/null; devmem $W 32 0; devmem $I 32 $old; echo f18-cleared")
PREP = ("cmic unit 1; cmic w 0x2008 0x5; mw.l 8071080 02620000;mw.l 8071088 ffde;mw.l 807108c 0;mw.l 807108c 1;"
        "mw.l 807108c 0;mw.l 8071080 02620000;mw.l 8071088 c100;mw.l 807108c 0;mw.l 807108c 1;mw.l 807108c 0;"
        "mw.l 8071080 02624021;mw.l 8071088 c100;mw.l 807108c 0;mw.l 807108c 1;mw.l 807108c 0")
ENV = f"setenv ethact ethernet@8040000; setenv ipaddr 192.168.25.207; setenv serverip {SERVER}"
# Linux boot to sshd: kernel 1.4 s + userspace 0.6 s + rc.d (autochain.md) ~20 s measured; 60 s x ~1.25 rounded = 75 s
SSH_BUDGET_S = 75
PING_TRIES = 4	# one uboot ping = ARP retries ~10 s; the far end has needed up to 3 (#213)


def ssh(cmd: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(ROOT / "scripts/lx.py"), cmd], env={**os.environ, "US48_LX_HOST": HOST},
                          capture_output=True, text=True, timeout=30)


def main() -> int:
    if "--from-uboot" in sys.argv:
        subprocess.run([sys.executable, str(ROOT / "scripts/dev.py"), "send", "us48boot", "3"])
    t0 = time.monotonic()
    while True:
        try:
            r = ssh(F18_CLEAR)
        except subprocess.TimeoutExpired:
            r = None
        if r and "f18-cleared" in r.stdout:
            break
        if time.monotonic() - t0 > SSH_BUDGET_S:
            log(f"no ssh to {HOST} in {SSH_BUDGET_S} s", "FATAL")
            return 1
    log(f"unit 1 EN_CHIP_RESET cleared after {time.monotonic() - t0:.0f} s", "ALERT")
    if subprocess.run([sys.executable, str(ROOT / "scripts/dev.py"), "uboot", "--reboot"]).returncode:
        return 1
    s = console.Session()
    try:
        u2_cold.run(s, ENV if "--no-prep" in sys.argv else PREP + "; " + ENV, 5.0)
        for i in range(PING_TRIES):
            r = u2_cold.run(s, f"ping {SERVER}", 30.0)
            if "is alive" in r:
                log(f"xe1 ping alive (try {i + 1})", "ALERT")
                return 0
        log(f"xe1 ping not alive after {PING_TRIES} tries", "FATAL")
        return 1
    finally:
        s.close()


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
