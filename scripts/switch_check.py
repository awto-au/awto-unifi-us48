#!/usr/bin/env python3
"""switch_check — is the running mainline image usable as a managed switch? Network only, no serial, read-only.

- ping the board, then ssh: kernel, uptime, bridge br0 + STP state, per-port admin/carrier/speed/STP state,
  management addresses, lldpd + sfpwatch running, last us48-selftest lines, cabled ports (lab.toml + hwdb) and their link.
- PASS = ping + ssh + br0 with STP on + at least one port forwarding + a management address on ge1 or br0
  + every cabled port that is admin up has carrier.
- `--wait S`: poll ping up to S seconds first (after a power-up). Log: tmp/logs/switch_check.log
"""
import argparse
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _linklib as L  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
log = L.make_log(ROOT / "tmp/logs/switch_check.log")
# ~110 sysfs reads + ps + 2 greps on a 1 GHz A9, < 1 s measured by hand; 15 s = stall guard (ssh connect 8 s + run)
CALL_S = 15
REMOTE = r"""
echo "kernel=$(uname -r)"; echo "uptime=$(cut -d. -f1 /proc/uptime)s"
for b in /sys/class/net/*/bridge; do [ -d $b ] && echo "bridge=$(basename $(dirname $b)) stp=$(cat $b/stp_state)"; done
for p in /sys/class/net/ge* /sys/class/net/xe*; do n=${p##*/}
  echo "port=$n flags=$(cat $p/flags) carrier=$(cat $p/carrier 2>/dev/null) speed=$(cat $p/speed 2>/dev/null) stp=$(cat $p/brport/state 2>/dev/null)"; done
ip -4 -o addr show | sed 's/^[0-9]*: //; s/^/addr=/'
echo "lldpd=$(pidof lldpd | cut -d' ' -f1)"
ps | grep '[s]fpwatch' > /dev/null && echo sfpwatch=yes || echo sfpwatch=no
sed 's/^/selftest=/' /tmp/us48-selftest.log 2>/dev/null | tail -20
"""


def parse(out: list[str]) -> dict:
    ports = {}
    for ln in out:
        if ln.startswith("port="):
            f = dict(kv.split("=", 1) for kv in ln.split() if "=" in kv)
            ports[f["port"]] = f
    return {"ports": ports,
            "stp_on": any(ln.startswith("bridge=br0") and ln.endswith("stp=1") for ln in out),
            "fwd": sum(1 for p in ports.values() if p.get("stp") == "3"),
            "mgmt_addr": any(ln.startswith("addr=") and (" ge1 " in ln or " br0 " in ln) and "inet 192.168." in ln for ln in out)}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--wait", type=float, default=0, help="poll ping up to S s (power-up: ~25 s to ssh)")
    a = ap.parse_args()
    ip = L.host()
    t0 = time.monotonic()
    while not L.ping(ip):
        if time.monotonic() - t0 >= a.wait:
            log(f"FAIL ping {ip}: no reply after {time.monotonic() - t0:.0f} s (limit {a.wait:.0f} s)")
            return 1
    log(f"ping {ip} OK after {time.monotonic() - t0:.0f} s")
    rc, txt = L.run(REMOTE, CALL_S)
    if rc:
        log(f"FAIL ssh root@{ip}: rc {rc} {txt.strip()[-200:]}")
        return 1
    out = txt.strip().splitlines()
    for ln in out:
        if not ln.startswith("port=") or "carrier=1" in ln:  # 52 ports: only linked ones listed
            log(ln)
    r = parse(out)
    cab = L.cabled()
    bad = [p for p in cab if p not in L.ADMIN_DOWN_AT_BOOT and r["ports"].get(p, {}).get("flags", "0x0") and
           int(r["ports"].get(p, {}).get("flags", "0x0"), 16) & 1 and r["ports"][p].get("carrier") != "1"]
    log(f"cabled (lab.toml + hwdb): {' '.join(cab)}; admin up without carrier: {bad or 'none'}")
    ok = r["stp_on"] and r["fwd"] > 0 and r["mgmt_addr"] and not bad
    log(f"{'PASS' if ok else 'FAIL'}: br0 STP on {r['stp_on']}, ports forwarding {r['fwd']}, mgmt address {r['mgmt_addr']}, cabled down {len(bad)}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
