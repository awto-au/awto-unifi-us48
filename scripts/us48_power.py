#!/usr/bin/env python3
"""US-48 mains power via the so-th-1 ESPHome relay (ip-registry `so-th-1-relay`, awto-dan lab.toml unit.us48).

Usage: us48_power.py status | on | off | cycle [--gap S]
Native ESPHome API (plain, port 6053), switch `relay`; ON = US-48 powered. Needs aioesphomeapi: re-runs itself
under $US48_RELAY_PY (default the awto-terminal venv) when missing.
off/cycle tripwire: the US-48 must stop answering ping within 3 s of `off`, else relay back on, exit 4 (wrong relay).
Log: tmp/logs/us48_power.log.
"""
import _ipreg  # noqa: E402
import asyncio
import os
import pathlib
import subprocess
import sys
import time
from _cli import help_guard  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/us48_power.log"
VENV_PY = os.environ.get("US48_RELAY_PY", "/mnt/2tb/git/awto-terminal/.venv/bin/python")
BOARD = os.environ.get("US48_LX_HOST") or _ipreg.ip("us48-boot")
# Off gap: Dan's manual pull ("a few seconds") cleared the unit 1 wedge on 2026-12-09; no discharge measurement yet.
GAP_S = 5.0
# Tripwire: PSU hold-up is tens of ms; 3 s = ping retries at 1 s plus slack.
DARK_S = 3.0
WRONG_RELAY = 4


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as fh:
        fh.write(line + "\n")


def pings(host: str) -> bool:
    return subprocess.run(["ping", "-c1", "-W1", host], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


async def relay(want: bool | None) -> bool | None:
    from aioesphomeapi import APIClient, SwitchInfo

    cli = APIClient(_ipreg.ip("so-th-1-relay"), 6053, None)
    await asyncio.wait_for(cli.connect(login=True), 5)	# LAN connect, ~100 ms; 5 s = ESP8266 busy with Wi-Fi
    ents, _ = await cli.list_entities_services()
    sw = next(e for e in ents if isinstance(e, SwitchInfo) and e.object_id == "relay")
    got: asyncio.Future = asyncio.get_running_loop().create_future()

    def on_state(s):
        if s.key == sw.key and (want is None or s.state == want) and not got.done():
            got.set_result(s.state)
    cli.subscribe_states(on_state)
    if want is not None:
        cli.switch_command(sw.key, want)
    try:
        return await asyncio.wait_for(got, 3)	# state echo ~50 ms; 3 s then report failure
    except asyncio.TimeoutError:
        log(f"FAIL relay state {'echo ' + str(want) if want is not None else 'read'} not seen in 3 s")
        return None
    finally:
        await cli.disconnect()


def set_relay(want: bool) -> bool:
    st = asyncio.run(relay(want))
    log(f"relay -> {'on' if want else 'off'}: state {st}")
    return st is want


def off_checked() -> int:
    if not set_relay(False):
        return 1
    t0 = time.monotonic()
    while pings(BOARD):
        if time.monotonic() - t0 > DARK_S:
            log(f"FAIL {BOARD} still answers {DARK_S} s after relay off: not the US-48 relay; relay back on")
            set_relay(True)
            return WRONG_RELAY
    log(f"{BOARD} dark after {time.monotonic() - t0:.1f} s")
    return 0


def main() -> int:
    help_guard(__doc__)
    try:
        import aioesphomeapi  # noqa: F401
    except ImportError:
        os.execv(VENV_PY, [VENV_PY, *sys.argv])
    cmd = sys.argv[1] if len(sys.argv) > 1 else "status"
    gap = float(sys.argv[sys.argv.index("--gap") + 1]) if "--gap" in sys.argv else GAP_S
    if cmd == "status":
        log(f"relay {asyncio.run(relay(None))}, board {BOARD} ping {pings(BOARD)}")
        return 0
    if cmd == "on":
        return 0 if set_relay(True) else 1
    if cmd == "off":
        return off_checked()
    if cmd == "cycle":
        rc = off_checked()
        if rc:
            return rc
        time.sleep(gap)
        return 0 if set_relay(True) else 1
    sys.exit(f"unknown command {cmd}")


if __name__ == "__main__":
    sys.exit(main())
