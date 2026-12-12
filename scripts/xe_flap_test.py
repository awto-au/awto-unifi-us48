#!/usr/bin/env python3
"""xe_flap_test: SFP+ port still sends and receives after N admin link flaps (#171 MAC link up/down sequence).

Usage: scripts/xe_flap_test.py [--port xe49] [--peer xe50] [--n 20] [--frames 20]
- Per flap: `ip link set PORT down`, wait carrier 0, `up`, wait carrier 1 (phylink: SFP TX_DISABLE, so the far end
  really loses light), then FRAMES unicast frames out PORT to PEER's MAC (tools/l2_burst, /tmp/l2_burst as switchdev_test
  pushes it). Through sw1 (lan7 = SFP+ 1, lan6 = SFP+ 2, same VLAN) they reach PEER: its ethtool cpu_rx_packets must rise
  by >= 90 % of FRAMES (PORT TX MIB by all of them). sw1 learns FRAMES source MACs 02:75:73:71:00:xx (age out, 300 s).
- sw1's end relinks a few s after our TX_DISABLE release (old modules: 5.9-7.4 s, 2026-12-12), so after each up the probe
  repeats until it passes: logged = recovery time; no pass within RECOVER_S = TX stalled (FAIL).
- Also logged: PORT carrier_changes, XLMAC TX/RX MIB deltas (/proc/net/dev = HW MIB, #220).
- First a baseline round with no flap. PEER is never touched (read only). Log: tmp/logs/xe_flap_test.log
"""
import argparse
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _ipreg  # noqa: E402
from _cli import help_guard  # noqa: E402
from lx import OPTS  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/xe_flap_test.log"
# SFP+ link up after admin up (TX_DISABLE release, far-end lock, phylink poll 1 s): not yet measured, 4 s first guess;
# the log prints every up time, set this to 1.25 x the worst one
UP_S = 4.0
# carrier 0 after admin down: phylink_stop is synchronous; 1 s for the ssh poll, x 1.25
DOWN_S = 1.25
# l2_burst back to back: FRAMES x ~10 us, + ~1 s ssh, x 1.25; expiry raises
SEND_S = 2.5
SRC = "02:75:73:71:00:00"
# sw1 lan7 relink: worst 7.4 s with the old modules (no MAC link sequence, 2026-12-12) x 1.25; expiry = FAIL
RECOVER_S = 9.25


def log(msg):
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as fh:
        fh.write(line + "\n")


def sh(cmd, timeout=10):
    """10 s: one ssh round trip (~1 s) + short board commands; expiry raises (caller logs)."""
    r = subprocess.run(["ssh", *OPTS, f"root@{_ipreg.ip('us48-boot')}", cmd], capture_output=True, text=True, timeout=timeout)
    return (r.stdout + r.stderr).strip()


def wait_carrier(port, want, limit):
    """Carrier = LOWER_UP in ip link (sysfs carrier reads EINVAL on an admin-down port)."""
    t0 = time.monotonic()
    while time.monotonic() - t0 < limit:
        if ("LOWER_UP" in sh(f"ip -o link show {port}")) == bool(want):
            return time.monotonic() - t0
        time.sleep(0.2)
    raise RuntimeError(f"{port} carrier != {want} after {limit} s")


def snap(port, peer):
    out = sh(f"cat /sys/class/net/{port}/carrier_changes; awk '/ {port}:/{{print $3, $11}}' /proc/net/dev; "
             f"ethtool -S {peer} | awk '/ cpu_rx_packets:/{{print $2}}'").split()
    return {"cc": int(out[0]), "rx": int(out[1]), "tx": int(out[2]), "peer": int(out[3])}


def probe(port, peer, frames, dst):
    a = snap(port, peer)
    sh(f"/tmp/l2_burst {port} {frames} {SRC} {dst} >/dev/null 2>&1; true", timeout=SEND_S)
    time.sleep(0.9)	# HW MIB cache period 1 s (us48_cmic_stats.c) - 10 %
    b = snap(port, peer)
    d = {k: b[k] - a[k] for k in a}
    # PEER CPU RX of a back-to-back burst drops a few (191/200 seen on old modules too): >= 90 %
    return d, d["peer"] >= frames * 0.9 and d["tx"] >= frames


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--port", default="xe49")
    ap.add_argument("--peer", default="xe50")
    ap.add_argument("--n", type=int, default=20)
    ap.add_argument("--frames", type=int, default=200)
    a = ap.parse_args()
    log(f"=== xe_flap_test {a.port} x {a.n}, probe {a.frames} frames -> {a.peer}: " + sh("uname -v"))
    dst = sh(f"cat /sys/class/net/{a.peer}/address")
    if "ok" not in sh("test -x /tmp/l2_burst && echo ok"):
        log("STOP: /tmp/l2_burst missing (switchdev_test.py tool_push puts it there)")
        return 1
    fails = 0
    try:
        d, ok = probe(a.port, a.peer, a.frames, dst)
        log(f"baseline: {'PASS' if ok else 'FAIL'} {d}")
        fails += not ok
        for i in range(1, a.n + 1):
            sh(f"ip link set {a.port} down")
            td = wait_carrier(a.port, 0, DOWN_S)
            sh(f"ip link set {a.port} up")
            tu = wait_carrier(a.port, 1, UP_S)
            t0, ok = time.monotonic(), False
            while not ok and time.monotonic() - t0 < RECOVER_S:
                d, ok = probe(a.port, a.peer, a.frames, dst)
            fails += not ok
            log(f"flap {i}: down {td:.1f} s, carrier {tu:.1f} s, TX through sw1 after {time.monotonic() - t0:.1f} s: "
                f"{'PASS' if ok else 'FAIL'} {d}")
    except (RuntimeError, subprocess.SubprocessError) as e:
        log(f"FAIL: {e}")
        fails += 1
    finally:
        log("restore: " + sh(f"ip link set {a.port} up; "
                             f"cat /sys/class/net/{a.port}/operstate"))
        log(sh(f"dmesg | grep -E '{a.port}.*(MAC link|failed)' | tail -3") or "no MAC link errors in dmesg")
    log(f"result: {'PASS' if not fails else 'FAIL'} ({fails} failed)")
    return 1 if fails else 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
