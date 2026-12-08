#!/usr/bin/env python3
"""uboot_cli_repro — feed awto-uboot's CLI a long line in a host (sandbox) build of the same U-Boot tree (#210).

Usage: uboot_cli_repro.py [--build] [--len N] [--char C]
  --build   (re)configure + build sandbox in tmp/uboot-sandbox with the us48 CLI options
  --len N   characters before the CR (default 1100: overfills CONFIG_SYS_CBSIZE=1024 as on 2026-12-08)
  --char C  fill character (default space)
Pass = a fresh prompt after the CR, then `echo alive` answers. Log: tmp/logs/uboot_cli_repro.log.
"""
import argparse
import os
import pty
import select
import shutil
import subprocess
import sys
import time
from pathlib import Path


def _root() -> Path:
    if os.environ.get("US48_REPO"):
        return Path(os.environ["US48_REPO"])
    r = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True,
                       cwd=Path(__file__).parent)
    return Path(r.stdout.strip()) if r.returncode == 0 else Path(__file__).resolve().parent.parent


ROOT = _root()
TREE = Path(os.environ.get("US48_UBOOT_TREE", ROOT / "tmp/u-boot-v2026.07"))
OUT = ROOT / "tmp/uboot-sandbox"
LOG = ROOT / "tmp/logs/uboot_cli_repro.log"
# CLI options copied from the flashed build (tmp/uboot-build/.config)
CLI_OPTS = ["-e", "HUSH_PARSER", "-e", "HUSH_OLD_PARSER", "-d", "HUSH_MODERN_PARSER", "-e", "CMDLINE_EDITING",
            "-e", "AUTO_COMPLETE", "--set-val", "SYS_CBSIZE", "1024", "--set-val", "SYS_MAXARGS", "64",
            "--set-str", "SYS_PROMPT", "awto-uboot> ",
            # host swig/python and OpenSSL-without-ENGINE break pylibfdt and the signing tools; the CLI needs neither
            "-d", "PYLIBFDT", "-d", "BINMAN", "-d", "TOOLS_LIBCRYPTO", "-d", "FIT_SIGNATURE", "-d", "TOOLS_FIT_SIGNATURE",
            "-d", "TOOLS_IMAGE_PRE_LOAD", "-d", "IMAGE_PRE_LOAD", "-d", "TOOLS_RSASSA_PSS", "-d", "TOOLS_MKEFICAPSULE",
            "-d", "TOOLS_KWBIMAGE", "-d", "FIT_CIPHER", "-d", "FIT", "-d", "SPL_FIT", "-d", "AUTOBOOT_KEYED", "-d", "AUTOBOOT_ENCRYPTION",
            "-d", "EFI_LOADER", "-d", "UNIT_TEST", "-d", "CMD_UPL", "-d", "LTO"]
# Prompt after a command: sandbox answers in ms; 3 s covers start-up (DT, env) on a loaded host. Expiry = hang.
PROMPT_S = 3.0
# Pacing between typed bytes: the real UART saw 115200 baud ~ 87 us/byte; pty needs no pacing beyond chunks.
CHUNK = 64


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    with LOG.open("a") as f:
        f.write(line + "\n")


def run(cmd: list[str]) -> int:
    log("$ " + " ".join(cmd))
    with LOG.open("a") as f:
        return subprocess.run(cmd, cwd=TREE, stdout=f, stderr=subprocess.STDOUT,
                              env=dict(os.environ, NO_SDL="1")).returncode


def build() -> int:
    shutil.rmtree(OUT, ignore_errors=True)  # host tools objects do not track config changes
    OUT.mkdir(parents=True)
    if run(["make", f"O={OUT}", "sandbox_defconfig"]):
        return 1
    if run([str(TREE / "scripts/config"), "--file", str(OUT / ".config")] + CLI_OPTS):
        return 1
    if run(["make", f"O={OUT}", "olddefconfig"]):
        return 1
    # In-tree pylibfdt fails with the host python (swig output) and host dtc is too old for the test DTs:
    # build the in-tree dtc alone, then pass it as DTC; an empty stub satisfies the Makefile's `import libfdt` probe.
    run(["make", "-k", f"O={OUT}", "scripts_dtc"])  # -k: pylibfdt fails, dtc still links
    dtc = OUT / "scripts/dtc/dtc"
    if not dtc.exists():
        log(f"{dtc} not built")
        return 1
    stub = OUT / "pystub"
    stub.mkdir(exist_ok=True)
    (stub / "libfdt.py").write_text("")
    os.environ["PYTHONPATH"] = str(stub)
    return run(["make", f"O={OUT}", f"-j{os.cpu_count()}", "NO_SDL=1", f"DTC={dtc}", "u-boot"])


def expect(fd: int, want: bytes, cap: float, buf: bytearray) -> bool:
    t0 = time.monotonic()
    while time.monotonic() - t0 < cap:
        if want in buf:
            return True
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                buf += os.read(fd, 65536)
            except OSError:
                return want in buf
    return want in buf


def repro(n: int, ch: str) -> int:
    exe = OUT / "u-boot"
    if not exe.exists():
        log(f"{exe} missing: run with --build")
        return 2
    pid, fd = pty.fork()
    if pid == 0:
        os.execv(str(exe), [str(exe), "-d", str(OUT / "dts/dt.dtb")])
    buf = bytearray()
    prompt = b"awto-uboot> "
    ok = expect(fd, b"autoboot", 10.0, buf)
    os.write(fd, b" ")  # stop autoboot
    ok = ok and expect(fd, prompt, PROMPT_S, buf)
    if not ok:
        log(f"no first prompt; tail={bytes(buf[-300:])!r}")
        os.kill(pid, 9)
        return 2
    buf.clear()
    data = (ch * n).encode()
    for i in range(0, len(data), CHUNK):
        os.write(fd, data[i:i + CHUNK])
        expect(fd, b"\x00", 0.01, buf)  # drain echo
    buf.clear()
    t0 = time.monotonic()
    os.write(fd, b"\r")
    got = expect(fd, prompt, PROMPT_S, buf)
    dt = time.monotonic() - t0
    log(f"len={n} char={ch!r}: prompt after CR {'in %.3f s' % dt if got else 'NOT seen in %.1f s' % PROMPT_S}; "
        f"tail={bytes(buf[-120:])!r}")
    alive = False
    if got:
        buf.clear()
        os.write(fd, b"echo alive\r")
        alive = expect(fd, b"\nalive", PROMPT_S, buf)  # sandbox adds colour codes around line ends
        log(f"echo alive: {'answered' if alive else 'NO answer'}; tail={bytes(buf[-200:])!r}")
    os.kill(pid, 9)
    os.waitpid(pid, 0)
    log("RESULT " + ("PASS (CLI survives)" if alive else "HANG reproduced"))
    return 0 if alive else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--len", type=int, default=1100)
    ap.add_argument("--char", default=" ")
    a = ap.parse_args()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    if a.build and build():
        log("build failed: see log")
        return 2
    return repro(a.len, a.char)


if __name__ == "__main__":
    sys.exit(main())
