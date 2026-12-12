#!/usr/bin/env python3
"""stock_capture: read-only snapshot of a RAM-booted stock: system, configs, PCI, CLI `show`, userspace syscalls, idle S-channel (#78, #172).

Usage: stock_capture.py [--no-strace] [--strace-s 30]      (stock ready: stock_ramboot.py + stock_wait_ready.py)
Writes tmp/stock_capture/<YYYYMMDD-HHMMSS>/: sys/*.txt (proc, sysfs, PCI config space, mounts, net, mtd), cfg/ (/etc, /var/etc, /usr/etc/switch),
cli/*.txt (FastPath `show`), strace/<app>.txt (private/tools/strace-arm on every process except switchdrvr), schan_idle.log (tools/schan_trace.c, switchdrvr).
Read-only on the switch: only /tmp files are created and removed. Contents can hold passwords: stays under tmp/, never commit.
Bounds: each ssh 60 s (cat of a tree ~2 s); strace per app --strace-s (30 s default, 12 apps in parallel); log tmp/logs/stock_capture.log.
"""
import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

help_guard(__doc__)
import _ipreg  # noqa: E402
import tsc_lane_dump as d  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/stock_capture.log"
HOST = os.environ.get("US48_SWITCH_IP", _ipreg.ip("us48-mgmt"))

SYS = {
    "uname": "uname -a; uptime; date",
    "cpu_mem": "cat /proc/cpuinfo /proc/meminfo /proc/version /proc/cmdline",
    "irq_io": "cat /proc/interrupts /proc/iomem /proc/ioports /proc/devices /proc/misc /proc/modules",
    "mounts_mtd": "cat /proc/mounts /proc/partitions /proc/mtd; df",
    "net": "ifconfig -a; ip addr; ip route; ip link; bridge link; cat /proc/net/dev /proc/net/arp /proc/net/route /proc/net/vlan/config; netstat -tulpn; netstat -an",
    "ps": "ps w; for p in /proc/[0-9]*; do echo \"== $p $(cat $p/cmdline | tr '\\0' ' ')\"; grep -E 'Name|State|Uid|Threads' $p/status; ls -l $p/fd 2>/dev/null; done",
    "maps_apps": "for p in $(ps | grep -E 'ubntapp|mcad|poed|switchdrvr|syncdb|procmgr' | grep -v grep | awk '{print $1}'); do echo \"== $p\"; cat /proc/$p/maps; done",
    "pci": "for d in /sys/bus/pci/devices/*; do echo \"== $d\"; for f in vendor device class subsystem_vendor subsystem_device revision irq resource; do echo \"$f: $(cat $d/$f 2>&1)\"; done; od -A x -t x4 $d/config; done; cat /proc/bus/pci/devices",
    "sysfs_dev": "ls -la /sys/bus/*/devices /sys/class; cat /sys/class/gpio/gpiochip*/label /sys/class/gpio/gpiochip*/base 2>&1; ls /sys/bcm /sys/bus/i2c/devices 2>&1",
    "dmesg": "dmesg",
    "leds_env": "ls -R /sys/class/leds /sys/class/hwmon 2>&1 | head -200; cat /proc/iproc-pse/* 2>&1 | head -100",
    "ubnt": "swctrl port show 2>&1; swctrl poe show 2>&1; swctrl env show 2>&1; swctrl sfp show 2>&1; swctrl vlan show 2>&1; swctrl lldp show 2>&1; swctrl led show 2>&1",
}
CFG = ["/etc", "/var/etc", "/usr/etc/switch", "/tmp", "/var/run/fastpath"]
CLI = ["show running-config", "show hardware", "show version", "show interface status all", "show flowcontrol all", "show vlan", "show spanning-tree summary",
       "show port-channel all", "show lldp", "show mac-address-table", "show storm-control all", "show poe", "show sysinfo", "show interface switchport"]


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(line + "\n")
    print(line, flush=True)


def sh(cmd: str, stdin=None, timeout: int = 60) -> str:
    try:
        r = d.ssh(HOST, cmd, stdin=stdin, timeout=timeout)
    except subprocess.TimeoutExpired:
        log(f"TIMEOUT {timeout}s: {cmd[:80]}")
        return ""
    return (r.stdout + r.stderr).decode(errors="replace")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--no-strace", action="store_true")
    ap.add_argument("--strace-s", type=int, default=30)
    a = ap.parse_args()
    out = ROOT / "tmp/stock_capture" / time.strftime("%Y%m%d-%H%M%S")
    for sub in ("sys", "cfg", "cli", "strace"):
        (out / sub).mkdir(parents=True, exist_ok=True)
    log(f"stock {HOST} -> {out}")
    for name, cmd in SYS.items():
        (out / "sys" / f"{name}.txt").write_text(sh(cmd))
        log(f"sys/{name}")
    for p in CFG:
        data = d.ssh(HOST, f"tar -c {p} 2>/dev/null", timeout=120).stdout
        (out / "cfg" / (p.strip("/").replace("/", "_") + ".tar")).write_bytes(data)
        log(f"cfg {p}: {len(data)} B")
    r = subprocess.run([sys.executable, str(ROOT / "scripts/stock_cli.py"), "--idle", "4", "enable", *CLI], capture_output=True, text=True, timeout=300)
    (out / "cli" / "show.txt").write_text(r.stdout + r.stderr)
    log("cli/show.txt")
    pids = sh("ps | grep -v ' \\[' | awk 'NR>1{print $1, $5}'").split("\n")
    apps = {}
    for ln in pids:
        f = ln.split()
        if len(f) == 2 and f[1] and "switchdrvr" not in f[1] and "ps" != f[1] and "sshd" not in f[1] and "dropbear" not in f[1]:
            apps.setdefault(os.path.basename(f[1]), f[0])
    sh("cat > /tmp/strace && chmod +x /tmp/strace", stdin=(ROOT / "private/tools/strace-arm").read_bytes(), timeout=60)
    sh("cat > /tmp/schan_trace && chmod +x /tmp/schan_trace", stdin=(ROOT / "tmp/schan_trace").read_bytes(), timeout=60)
    pid = sh("pidof switchdrvr").split()[0]
    sh(f"nohup /tmp/schan_trace -p {pid} -o /tmp/schan_idle.log >/dev/null 2>&1 &")
    if not a.no_strace:
        for app, p in apps.items():
            sh(f"nohup /tmp/strace -f -tt -s 96 -p {p} -o /tmp/st_{app}.txt >/dev/null 2>&1 &")
        log(f"strace on {sorted(apps)} for {a.strace_s} s")
    time.sleep(a.strace_s)
    sh("pkill -INT strace; pkill -INT schan_trace; sleep 1; pkill strace; pkill schan_trace; true")
    for app in apps:
        if not a.no_strace:
            (out / "strace" / f"{app}.txt").write_bytes(d.ssh(HOST, f"cat /tmp/st_{app}.txt", timeout=60).stdout)
    (out / "schan_idle.log").write_bytes(d.ssh(HOST, "cat /tmp/schan_idle.log", timeout=60).stdout)
    sh("rm -f /tmp/strace /tmp/schan_trace /tmp/schan_idle.log /tmp/st_*.txt")
    log("done")
    return 0


if __name__ == "__main__":
    sys.exit(main())
