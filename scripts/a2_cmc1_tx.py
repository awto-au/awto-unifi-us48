#!/usr/bin/env python3
"""a2_cmc1_tx — unit 1 CMC1 TX/RX DMA against unit 1 SRAM (0x1b000000) vs a1 host RAM, driven from a1 (#214).

Usage: a2_cmc1_tx.py [--rx] [--port LPORT=26] [--ms MS=500] [--npkt N=16] [--build] [--keep]
- --rx (step 2): TX ring to the CPU port (HG, port 0, txq 0) looped into a CMC1 ch1 RX ring in SRAM: 64 B ring x2, then
  single-pass 512 B x14 and 1518 B x6 (content checked). CMC1 ch1 admits COS 0 and takes the frames from CMC0 while armed.
  The CPU-port loop wedged the CMIC TX path in ~6 of ~20 runs (ring > 64 B, burst mode, 2 TX channels, a repeated 64 B
  ring): a1 TX on unit 1 stalls until a power cycle (us48_power.py cycle). Run it only when a cycle is acceptable.
- Board side: kernel/us48-cmc1tx (sysfs cmd/result on aux us48_pci.bustest.0; CMC1 only, CMC0 untouched), loaded for the run.
- Per case: egress MAC TPKT of xe49 (us48_cmic_xe `tsc` param) before/after + CMC1 DMA TXPKT counter; port 26 = xe49.
- Cases: SRAM / host RAM x {2 DCBs per packet, 1 DCB} x frame {64, 512, 1518} B incl. FCS. Each run = --ms of DMA.
- Module is unloaded at the end unless --keep. Log: tmp/logs/a2_cmc1_tx.log.
"""
import argparse
import os
import re
import subprocess
import sys
import time
from pathlib import Path
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/a2_cmc1_tx.log"
MOD = ROOT / "kernel/us48-cmc1tx"
BUILD = ROOT / "tmp/mainline/build-normal"
AUX = "/sys/bus/auxiliary/devices/us48_pci.bustest.0"
# one ssh round trip ~1 s + run time; 30 s = stall limit, expiry = ssh killed and logged
STALL_S = 30
CASES = [("sram", 2 * 0, "SRAM 2 DCB"), ("sram", 2, "SRAM 1 DCB"), ("host", 8, "host 2 DCB"), ("host", 10, "host 1 DCB")]


def log(s: str) -> None:
    print(s, flush=True)
    with LOG.open("a") as f:
        f.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {s}\n")


def lx(*a: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, "scripts/lx.py", *a], capture_output=True, text=True, cwd=ROOT, timeout=STALL_S)


def build() -> None:
    root = str(ROOT)
    env = dict(os.environ, ARCH="arm", CROSS_COMPILE="arm-linux-gnu-")
    r = subprocess.run(["make", "-j4", f"O={BUILD}", f"M={MOD}", f"KBUILD_EXTRA_SYMBOLS={root}/kernel/us48-pci/Module.symvers",
                        "modules", "-C", str(ROOT / "tmp/linux-mainline")], capture_output=True, text=True, env=env)
    (ROOT / "tmp/logs/cmc1tx_build.log").write_text(r.stdout + r.stderr)
    if r.returncode:
        sys.exit("build failed, see tmp/logs/cmc1tx_build.log")


def tpkt() -> str:
    return ("echo 1 > /sys/module/us48_cmic_xe/parameters/tsc; "
            "dmesg | grep 'tsc xe49 mib' | tail -1 | sed 's/.*TPKT=\\([0-9]*\\).*/\\1/'")


def run_case(length: int, flags: int, npkt: int, ms: int, port: int) -> dict | None:
    cmd = (f"{tpkt()}; echo 'tx {length} {port} {npkt} {ms} {flags} 0' > {AUX}/cmd || echo CMDFAIL; cat {AUX}/result; {tpkt()}")
    r = lx(cmd)
    out = r.stdout.strip().splitlines()
    if r.returncode or "CMDFAIL" in out or len(out) < 3:
        log(f"FAIL len={length} flags={flags}: rc={r.returncode} {out} {r.stderr.strip()}")
        return None
    m = dict(kv.split("=", 1) for kv in out[1].split()[1:] if "=" in kv)
    m["mac_tx"] = int(out[2]) - int(out[0])
    return m


def rx_cases() -> int:
    log(f"# {time.strftime('%Y-%m-%dT%H:%M:%S%z')} RX loop via CPU port, core clock as set (core_pll)")
    # (len, npkt, ms, flags): flags 18 = 1 DCB + RX ring; 22 = + single pass
    rc = 0
    for length, npkt, ms, flags in [(64, 16, 100, 18), (64, 16, 100, 18), (512, 14, 50, 22), (1518, 6, 50, 22)]:
        r = lx(f"echo 'tx {length} 0 {npkt} {ms} {flags} 0' > {AUX}/cmd || echo CMDFAIL; cat {AUX}/result")
        out = r.stdout.strip().splitlines()
        log(f"len={length} npkt={npkt} flags={flags}: {out[-1] if out else r.stderr.strip()}")
        rc |= int("CMDFAIL" in out or r.returncode != 0)
    return rc


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", type=int, default=26)
    ap.add_argument("--ms", type=int, default=500)
    ap.add_argument("--npkt", type=int, default=16)
    ap.add_argument("--rx", action="store_true")
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    if a.build:
        build()
    ko = MOD / "us48_cmc1tx.ko"
    lm = lx("lsmod").stdout
    if "us48_bustest" in lm:
        sys.exit("us48_bustest is loaded: it owns the aux device")
    if "us48_cmc1tx" in lm:
        lx("rmmod us48_cmc1tx")
    lx("--put", str(ko), "/tmp/us48_cmc1tx.ko")
    r = lx("insmod /tmp/us48_cmc1tx.ko && echo loaded")
    if "loaded" not in r.stdout:
        sys.exit(f"insmod failed: {r.stdout}{r.stderr}")
    rc = 0
    try:
        if a.rx:
            return rx_cases()
        log(f"# {time.strftime('%Y-%m-%dT%H:%M:%S%z')} port={a.port} ms={a.ms} npkt={a.npkt}")
        log(f"{'case':<11}{'len':>5}{'DMA pkts':>10}{'dt_us':>9}{'pps':>10}{'Gbit/s':>8}{'MAC TPKT':>10}  stat")
        for length in (64, 512, 1518):
            for _, flags, name in CASES:
                m = run_case(length, flags, a.npkt, a.ms, a.port)
                if not m:
                    rc = 1
                    continue
                pps = int(m["tx_pps"])
                log(f"{name:<11}{length:>5}{m['tx_pkts']:>10}{m['dt_us']:>9}{pps:>10}{pps * length * 8 / 1e9:>8.2f}{m['mac_tx']:>10}  "
                    f"end_stat={m['end_stat']} dcb0_w15={m['dcb0_w15']}")
                if re.search(r"[1-9a-f]", m["end_stat"][:5], re.I):
                    log("  DMA_STAT error bits set (decode/ECC): stop")
                    return 2
    finally:
        chk = lx("devmem 0x0a032140 32; devmem 0x0a032150 32; devmem 0x0a032474 32")
        log(f"CMC1 DMA_CTRL/STAT/REMAP0 after: {chk.stdout.split()}")
        if not a.keep:
            lx("rmmod us48_cmc1tx")
    return rc


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
