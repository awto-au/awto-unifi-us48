#!/usr/bin/env python3
"""image_apb — copy of a mainline uImage (zImage + appended DTB) with the DT APB clock set to N MHz (#17 AXI trial).

Usage: scripts/image_apb.py [--image tmp/mainline/us48-mainline-normal.bin] [--mhz 100]
- Out: <image stem>-apb<N>.bin next to the input. RAM boot only (pair with awto-uboot --axi-mhz 400, APB = AXI/4).
- /clocks/clock-apb clock-frequency feeds UART, SP804, SP805, PL330 (bcm-hr2.dtsi). Log: tmp/logs/image_apb.log
"""
import argparse
import os
import struct
import subprocess
import sys
import time
import zlib
from pathlib import Path



def repo_root() -> Path:
    env = os.environ.get("AWTO_UNIFI_US48_REPO")
    if env:
        return Path(env)
    r = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True,
                       cwd=Path(__file__).resolve().parent)
    return Path(r.stdout.strip()) if r.returncode == 0 and r.stdout.strip() else Path(__file__).resolve().parent.parent


ROOT = repo_root()
LOG = ROOT / "tmp/logs/image_apb.log"
NODE = "/clocks/clock-apb"


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--image", type=Path, default=ROOT / "tmp/mainline/us48-mainline-normal.bin")
    ap.add_argument("--mhz", type=int, default=100)
    a = ap.parse_args()
    raw = a.image.read_bytes()
    hdr, data = raw[:64], raw[64:]
    magic, _, _, size, load, entry, dcrc, os_, arch, typ, comp, name = struct.unpack(">IIIIIIIBBBB32s", hdr)
    if magic != 0x27051956 or size != len(data) or zlib.crc32(data) != dcrc:
        log(f"{a.image}: not a valid legacy uImage")
        return 1
    off = data.rfind(b"\xd0\x0d\xfe\xed")
    while off >= 0 and off + struct.unpack(">I", data[off + 4:off + 8])[0] != len(data):
        off = data.rfind(b"\xd0\x0d\xfe\xed", 0, off)
    if off < 0:
        log("no appended DTB ending at the image end")
        return 1
    dtb = ROOT / "tmp/image_apb.dtb"
    dtb.write_bytes(data[off:])
    old = subprocess.run(["fdtget", str(dtb), NODE, "clock-frequency"], capture_output=True, text=True, check=True)
    subprocess.run(["fdtput", "-t", "u", str(dtb), NODE, "clock-frequency", str(a.mhz * 1000000)], check=True)
    new = dtb.read_bytes()
    if len(new) != len(data) - off:
        log(f"DTB size changed {len(data) - off} -> {len(new)}: refusing")
        return 1
    data = data[:off] + new

    def header(hcrc: int) -> bytes:
        return struct.pack(">IIIIIIIBBBB32s", magic, hcrc, int(time.time()), len(data), load, entry, zlib.crc32(data),
                           os_, arch, typ, comp, name)

    out = a.image.with_name(f"{a.image.stem}-apb{a.mhz}.bin")
    out.write_bytes(header(zlib.crc32(header(0))) + data)
    log(f"{out.relative_to(ROOT)}: {NODE} {old.stdout.strip()} -> {a.mhz * 1000000} (DTB at +{off:#x}, {len(new)} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
