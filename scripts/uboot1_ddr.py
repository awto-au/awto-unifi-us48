#!/usr/bin/env python3
"""uboot1_ddr — patched copy of uboot-1 (stock) that inits DDR at 800 MHz, for XIP from the kernel0 tail (#55, #17).

Usage: scripts/uboot1_ddr.py [--base 0xd00000]
- In: the mtd0 u-boot dump from private/backups. Out: tmp/ddr/uboot1-ddr800.bin, an image for flash offset --base
  (inside the kernel0 linux slot, past the kernel). Stock u-boot, bootsel, and kernel1 are not written.
- Entry (from uboot-2, caches off): `go <0x1c000000 + base + STUB_OFF>`. The stub stops the SP805, puts the DDR IDM
  in reset (cold state), and jumps to the copy's reset vector.
- Pre-relocation code runs from the copy (bl is PC-relative). Two GOT slots are redirected into the copy: the
  init_sequence slot (DRAM entry only) and the timing-table slot (1600 table). Log: tmp/logs/uboot1_ddr.log
"""
import argparse
import os
import struct
import subprocess
import sys
import time
from pathlib import Path


def repo_root() -> Path:
    env = os.environ.get("AWTO_UNIFI_US48_REPO")
    if env:
        return Path(env)
    r = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True,
                       cwd=Path(__file__).resolve().parent)
    return Path(r.stdout.strip()) if r.returncode == 0 and r.stdout.strip() else Path(__file__).resolve().parent.parent


ROOT = repo_root()
LOG = ROOT / "tmp/logs/uboot1_ddr.log"
SRC = ROOT / "private/backups/20261012T055324Z/mtd0-u-boot.bin"
OUT = ROOT / "tmp/ddr/uboot1-ddr800.bin"
LINK = 0x1c000000
IMG_LEN = 0x6e000           # used part of mtd0 (flash_regions.py)
STUB_OFF = 0x6f000

# (address, old, new): movw r0/r1/r2 #667 -> #800 (Route B, #55)
WORDS = [
    (0x1c0035ac, 0xe300029b, 0xe3000320),   # change_ddr_clock(667) arg
    (0x1c0035a0, 0xe300129b, 0xe3001320),   # "DDR speed = %d" print
    (0x1c002b10, 0xe300229b, 0xe3002320),   # shmoo blob signature ddr_clock
    (0x1c002eac, 0xe300029b, 0xe3000320),   # second (unreached) call site
    (0x1c0001c4, 0xe24f1f73, 0xe3a01307),   # board_init_r lr: `sub r1, pc` (running base) -> link base 0x1c000000
]
GOT_TABLE = 0x1c0541e4       # -> 1333 table 0x1c05174c; only user: DDR init literal @0x1c003978
GOT_INITSEQ = 0x1c054208     # -> init_sequence 0x1c054c2c; only user: board_init_f @0x1c00d49c
TAB1333, TAB1600 = 0x1c05174c, 0x1c051c40
INITSEQ_DRAM = 0x1c054c4c    # init_sequence entry -> 0x1c034ca4 (DRAM init wrapper)
# 1600 table power-up counts (CTL 3/4) are 0xa0/0x190 cycles; JEDEC RESET 200 us / CKE 500 us, -10 % at 800 MHz
PWRUP = {3: 180 * 800, 4: 450 * 800}


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


STUB = """
    .arm
    cpsid   if
    ldr     r0, =0x18039000     @ SP805
    ldr     r1, =0x1acce551
    str     r1, [r0, #0xc00]    @ unlock
    mov     r1, #0
    str     r1, [r0, #0x8]      @ CONTROL = 0 (stop)
    mov     r1, #1
    ldr     r0, =0x18109800     @ DDR_S1_IDM_RESET_CONTROL
    str     r1, [r0]
    ldr     r0, =0x1810a800     @ DDR_S2_IDM_RESET_CONTROL
    str     r1, [r0]
    dsb
    ldr     pc, =ENTRY
    .ltorg
"""


def build_stub(entry: int) -> bytes:
    d = OUT.parent
    s, o, b = d / "uboot1_stub.S", d / "uboot1_stub.o", d / "uboot1_stub.bin"
    s.write_text(STUB.replace("ENTRY", hex(entry)))
    subprocess.run(["arm-linux-gnu-as", "-march=armv7-a", "-o", str(o), str(s)], check=True)
    subprocess.run(["arm-linux-gnu-objcopy", "-O", "binary", str(o), str(b)], check=True)
    return b.read_bytes()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--base", type=lambda v: int(v, 0), default=0xd00000)
    a = ap.parse_args()
    if not (0x2e0000 <= a.base and a.base + STUB_OFF + 0x1000 <= 0xee0000) or a.base & 0xffff:
        log(f"base 0x{a.base:x}: must be 64 KiB aligned inside the kernel0 linux slot 0x2e0000..0xee0000")
        return 1
    img = bytearray(SRC.read_bytes()[:IMG_LEN])
    off = a.base                                  # copy runs at LINK + base
    rd = lambda adr: struct.unpack_from("<I", img, adr - LINK)[0]

    def wr(adr: int, val: int, what: str) -> None:
        log(f"  0x{adr:08x}: 0x{rd(adr):08x} -> 0x{val:08x}  {what}")
        struct.pack_into("<I", img, adr - LINK, val)

    for adr, old, new in WORDS:
        if rd(adr) != old:
            log(f"0x{adr:x} = 0x{rd(adr):08x}, expected 0x{old:08x}: wrong source image")
            return 1
    checks = [(GOT_TABLE, TAB1333), (GOT_INITSEQ, 0x1c054c2c), (INITSEQ_DRAM, 0x1c034ca4)]
    for adr, exp in checks:
        if rd(adr) != exp:
            log(f"0x{adr:x} = 0x{rd(adr):08x}, expected 0x{exp:08x}: wrong source image")
            return 1
    log(f"source {SRC.relative_to(ROOT)}, copy at flash 0x{a.base:x} (XIP 0x{LINK + off:08x})")
    for adr, _, new in WORDS:
        wr(adr, new, "code word")
    # 1600 table (idx, value) pairs: set power-up counts
    for i in range(0, 8, 2):
        idx, val = rd(TAB1600 + 4 * i), rd(TAB1600 + 4 * i + 4)
        if idx in PWRUP:
            wr(TAB1600 + 4 * i + 4, PWRUP[idx], f"1600 table CTL_{idx:02d} power-up count (was 0x{val:x})")
    wr(GOT_TABLE, TAB1600 + off, "timing table -> copy's 1600 table")
    wr(GOT_INITSEQ, 0x1c054c2c + off, "init_sequence -> copy")
    wr(INITSEQ_DRAM, 0x1c034ca4 + off, "init_sequence DRAM entry -> copy")
    img += b"\xff" * (STUB_OFF - len(img))
    stub = build_stub(LINK + off)
    img += stub
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_bytes(bytes(img))
    log(f"wrote {OUT.relative_to(ROOT)} ({len(img)} B); entry: go 0x{LINK + off + STUB_OFF:08x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
