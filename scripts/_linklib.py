"""_linklib — shared helpers of switch_check / link_bounce / boot_link_check (ssh via lx.py, cabled ports from the lab file).

- run(cmd, call_s): one `lx.py` call (honours US48_LX_HOST); returns (rc, output). A call over call_s = rc 255 + message.
- host(): board address (US48_LX_HOST, else ip-registry us48-boot); ping(ip, wait_s).
- cabled(): netdevs with a cable that must link after boot = us48 ends of awto-dan docs/lab/lab.toml cabling (via _lab),
  the management port (hwdb) and the loop pairs (hwdb, scripts/cabling.json); xe51/xe52 are admin down at boot (S04), so
  a cabled one is reported but not expected up (`admin_down_at_boot`).
- protected(): netdevs never bounced (lab.toml protected rows of unit us48, the management port).
"""
import os
import subprocess
import time
from pathlib import Path

import _ipreg
import _lab
import hwdb

ROOT = Path(__file__).resolve().parent.parent
LX = ROOT / "scripts/lx.py"
UNIT = "us48"
PING_S = 1  # LAN RTT < 1 ms; 1 s per probe names a dead host quickly
ADMIN_DOWN_AT_BOOT = ("xe51", "xe52")  # S04us48-net leaves SFP 1/2 down until used


def make_log(path: Path):
    def log(msg: str) -> None:
        line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
        print(line, flush=True)
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("a") as fh:
            fh.write(line + "\n")
    return log


def host() -> str:
    return os.environ.get("US48_LX_HOST") or _ipreg.ip("us48-boot")


def ping(ip: str) -> bool:
    return subprocess.run(["ping", "-c", "1", "-W", str(PING_S), ip], capture_output=True).returncode == 0


def run(cmd: str, call_s: float) -> tuple[int, str]:
    try:
        r = subprocess.run(["python3", str(LX), cmd], capture_output=True, text=True, timeout=call_s)
    except subprocess.TimeoutExpired:
        return 255, f"call exceeded {call_s} s: {cmd[:100]}"
    return r.returncode, r.stdout + r.stderr


def mgmt() -> str:
    return hwdb.lite().mgmt_netdev()


def cabled() -> list[str]:
    db = hwdb.lite()
    ports = {mgmt()}
    for r in _lab.cabling(UNIT):
        for e in (r["a"], r["b"]):
            u, p = _lab.end(e)
            if u == UNIT:
                ports.add(p)
    for _, a, b in db.loop_pairs():
        ports |= {db.netdev(a), db.netdev(b)}
    return sorted(ports, key=lambda n: (n[:2] != "ge", int(n[2:])))


def expected_up() -> list[str]:
    return [p for p in cabled() if p not in ADMIN_DOWN_AT_BOOT]


def protected() -> set[str]:
    return {mgmt()} | {p["port"] for p in _lab.protected(UNIT)}


def parse_carriers(out: str) -> dict[str, str]:
    """`grep . /sys/class/net/<p>/carrier` lines -> {port: '0'|'1'}; a down port has no line (EINVAL)."""
    res = {}
    for ln in out.splitlines():
        if ln.startswith("/sys/class/net/") and "/carrier:" in ln:
            res[ln.split("/")[4]] = ln.rsplit(":", 1)[1].strip()
    return res
