#!/usr/bin/env python3
"""port_audit: every front port in one table: netdev link/MAC state + counters, PoE state (docs/poe.md), anomalies flagged.

Usage: scripts/port_audit.py [--expect ge1,ge8,ge17,ge32,ge41,ge40]
- One ssh round trip reads sysfs on the board (no writes): per netdev operstate/carrier/speed/duplex/carrier_changes + rx/tx packets, errors, drops;
  per PoE chip (bus 7 = PoE-01..06, bus 8 = PoE-07..12; front = 4 x (chip - 1) + port) `portN_status`, `portN_counters`.
- FLAGS (need a look): netdev missing, an --expect port without link, rx/tx errors, PoE short / overload / power-denied counters non-zero.
- NOTES (explained or benign): rx drops (frames with no protocol handler, e.g. LAN broadcasts), tx drops, carrier flaps, PoE delivering while the data port is
  admin-down (only ge1, xe49, xe50 are brought up at boot), PoE `invalid_signature` (a non-PD device on the port, e.g. the uplink), SFP cage states, DMA irq counters.
- --expect default = ge1 only (uplink via sw2): the loop pairs ge8<->ge17, ge32<->ge41 and the camera ports are admin-down until a test or `ip link set up`.
Log: tmp/logs/port_audit.log
"""
import argparse
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _ipreg  # noqa: E402
from _cli import help_guard  # noqa: E402
from lx import OPTS  # noqa: E402
import hwdb  # noqa: E402

LOG = Path(__file__).resolve().parent.parent / "tmp/logs/port_audit.log"
NETS = [f"ge{i}" for i in range(1, 49)] + ["xe49", "xe50", "xe51", "xe52"]
CHIPS = [(f"7-00{a:02x}") for a in range(0x28, 0x2e)] + [(f"8-00{a:02x}") for a in range(0x28, 0x2e)]
GRAB = (
    'for n in {nets}; do d=/sys/class/net/$n; [ -d $d ] || {{ echo "NET $n missing"; continue; }}; '
    'echo "NET $n $(cat $d/operstate) $(cat $d/carrier 2>/dev/null) $(cat $d/speed 2>/dev/null) $(cat $d/duplex 2>/dev/null) '
    '$(cat $d/carrier_changes) $(cat $d/statistics/rx_packets) $(cat $d/statistics/tx_packets) $(cat $d/statistics/rx_errors) '
    '$(cat $d/statistics/tx_errors) $(cat $d/statistics/rx_dropped) $(cat $d/statistics/tx_dropped)"; done; '
    'for c in {chips}; do for p in 1 2 3 4; do echo "POE $c $p $(cat /sys/bus/i2c/devices/$c/port${{p}}_status 2>&1 | tr " " "_")"; '
    'echo "POC $c $p $(cat /sys/bus/i2c/devices/$c/port${{p}}_counters 2>&1 | tr " " "_")"; done; done; '
    'for x in xe49 xe50 xe51 xe52; do echo "SFP $x $(cat /sys/class/net/$x/sfp_state 2>&1 | tr " " "_")"; done; '
    'echo "DMA $(cat /sys/module/us48_cmic/parameters/dma_irq_stats | tr "\n" ";" | tr " " "_")"; read u _ < /proc/uptime; echo "UP $u"'
)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--expect", default=hwdb.lite().mgmt_netdev())
    a = ap.parse_args()
    expect = set(a.expect.split(","))
    cmd = GRAB.format(nets=" ".join(NETS), chips=" ".join(CHIPS))
    r = subprocess.run(["ssh", *OPTS, f"root@{_ipreg.ip('us48-boot')}", cmd], capture_output=True, text=True, timeout=60)
    net, poe, poc, sfp, dma, up = {}, {}, {}, {}, "", "?"
    for ln in r.stdout.splitlines():
        t = ln.split(" ", 4 if ln.startswith(("POE", "POC")) else 13)
        if ln.startswith("SFP"):
            sfp[t[1]] = t[2] if len(t) > 2 else ""
            continue
        if ln.startswith("DMA"):
            dma = ln[4:].replace("_", " ")
            continue
        if ln.startswith("UP"):
            up = t[1]
            continue
        if ln.startswith("NET") and len(t) >= 13:
            net[t[1]] = dict(zip(("op", "car", "spd", "dup", "chg", "rxp", "txp", "rxe", "txe", "rxd", "txd"), t[2:13]))
        elif ln.startswith("NET"):
            net[t[1]] = {"op": "missing"}
        elif ln.startswith("POE"):
            poe[(t[1], int(t[2]))] = t[3] if len(t) > 3 else ""
        elif ln.startswith("POC"):
            poc[(t[1], int(t[2]))] = t[3] if len(t) > 3 else ""
    out, flags, notes = [], [], []

    def fr(chip, port):
        return 4 * (CHIPS.index(chip)) + port
    poe_by_front = {fr(c, p): (poe.get((c, p), "?"), poc.get((c, p), "?")) for c in CHIPS for p in (1, 2, 3, 4)}
    out.append(f"uptime {up} s")
    out.append(f"{'port':6} {'op':8} {'car':3} {'Mb/s':5} {'dup':5} {'chg':3} {'rx_pkt':>9} {'tx_pkt':>9} {'rxe':>3} {'txe':>3} {'rxd':>4} {'txd':>4}  PoE")
    for n in NETS:
        d = net.get(n, {"op": "missing"})
        if d["op"] == "missing":
            out.append(f"{n:6} MISSING")
            flags.append(f"{n}: netdev missing")
            continue
        front = int(n[2:]) if n.startswith("ge") else None
        pe, pc = poe_by_front.get(front, ("", ""))
        pshort = re.sub(r"voltage_uV_\d+_power_mW_(\d+)_reserved_mW_\d+", r"\1 mW", pe).replace("_", " ")[:34] if front else ""
        out.append(f"{n:6} {d['op']:8} {d['car']:3} {d['spd']:5} {d['dup']:5} {d['chg']:3} {d['rxp']:>9} {d['txp']:>9} {d['rxe']:>3} {d['txe']:>3} {d['rxd']:>4} {d['txd']:>4}  {pshort}")
        up_ = d["car"] == "1"
        if not up_ and n in expect:
            flags.append(f"{n}: expected link, carrier {d['car'] or 'none'} ({d['op']})")
        for k, lab in (("rxe", "rx errors"), ("txe", "tx errors")):
            if d[k] not in ("0", ""):
                flags.append(f"{n}: {lab} {d[k]}")
        for k, lab in (("rxd", "rx drops (no protocol handler, benign)"), ("txd", "tx drops")):
            if d[k] not in ("0", ""):
                notes.append(f"{n}: {lab} {d[k]}")
        if d["chg"].isdigit() and int(d["chg"]) > 4:
            notes.append(f"{n}: carrier changed {d['chg']} times since boot")
    for f, (pe, pc) in sorted(poe_by_front.items()):
        if "delivering" in pe and net.get(f"ge{f}", {}).get("car") != "1":
            notes.append(f"front {f}: PoE delivering while the data port is {net.get(f'ge{f}', {}).get('op', '?')} (admin-down at boot by design)")
        cnt = dict(re.findall(r"([a-z_]+)_(\d+)", pc))
        for k in ("short", "overload", "power_denied"):
            if cnt.get(k, "0") != "0":
                flags.append(f"front {f}: PoE {k} {cnt[k]}")
        if pe.startswith("fault"):   # empty ports read `searching` (their invalid_signature counter just counts detect cycles)
            notes.append(f"front {f}: PoE {pe.replace('_', ' ')[:40]}, invalid_signature {cnt.get('invalid_signature', '?')} (a non-PD device on the port)")
    deliv = sorted(f for f, (pe, _c) in poe_by_front.items() if "delivering" in pe)
    out.append("")
    out.append(f"PoE delivering on front ports: {deliv or 'none'}")
    out.append("SFP cages: " + ", ".join(f"{k} {v}" for k, v in sorted(sfp.items())))
    out.append("DMA irq: " + dma)
    out.append("FLAGS: " + ("none" if not flags else ""))
    out += [f"  - {x}" for x in flags]
    out.append("NOTES: " + ("none" if not notes else ""))
    out += [f"  - {x}" for x in notes]
    text = "\n".join(out)
    print(text)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as fh:
        fh.write(time.strftime("%Y-%m-%dT%H:%M:%S%z\n") + text + "\n")
    return 1 if flags else 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
