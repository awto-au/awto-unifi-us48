#!/usr/bin/env python3
"""canary — one-command regression run of the existing board checks in a fixed order (skeleton ported from st1008f canary.py).

- Bench unit only: refuses any host that is not us48-boot / us48-mgmt / us48-br0 in the ip-registry, and refuses to run while
  tmp/board-busy-* exists (another session owns the board). Never powers, reboots or flashes anything.
- Order: read-only first (selftest, boot_log), then copper_check, then the datapath tests (switchdev, stp_loop, route_nat_fw).
- Each check: own stall timeout (no output line) + total cap; whole run has a backstop. Caps and their basis in CHECKS.
- Verdicts PASS / WARN / FAIL / NOTRUN (not run is never a pass or a fail). Exit 0 = no FAIL, 1 = a FAIL, 2 = refused/usage.
- Usage: canary.py [--only id,id] [--list] [--dry-run] [--ip IP] [--selftest]. The datapath checks are a full regression
  (docs: CLAUDE.md "Board tests are scoped"): run them only for datapath/kernel changes; use --only for a scoped run.
- Output: tmp/logs/canary.log, one CSV row per run in tmp/logs/canary.csv.
"""
from __future__ import annotations

import argparse
import csv
import os
import re
import select
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import _ipreg  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/canary.log"
CSV_PATH = ROOT / "tmp/logs/canary.csv"
LOCK = ROOT / "tmp/canary.lock"
PY = sys.executable
S = ROOT / "scripts"
BENCH_NAMES = ("us48-boot", "us48-mgmt", "us48-br0")
V_ORDER = {"PASS": 0, "WARN": 1, "NOTRUN": 2, "FAIL": 3}
KILLED = ("stall", "total")
# Sum of the total caps is ~1.3 ks; backstop = sum + margin. Expiry = remaining checks NOTRUN.
BACKSTOP_S = 1500

# id: (summary, stall s, total s, basis). Runtimes = longest run in the tool's own tmp/logs/<tool>.log (2026-11-19..2026-12-08).
# Rule for host processes: stall = no output line for 60 s; total = 3x the longest logged run (floor 20 s for ssh start-up).
CHECKS = {
    "selftest": ("us48-selftest on the board (read-only, PASS/WARN/FAIL lines)", 20, 20,
                 "docs/selftest.md: 0.37 s on the board; ssh connect 8 s + run; total = floor"),
    "boot_log": ("saved console boot log vs allowlist (offline)", 10, 10, "local scan < 2 s (boot_log_check.py); rc 125 = no log = NOTRUN"),
    "copper": ("copper_check: loop pairs link, octal, xe49/xe50, temperatures", 60, 85,
               "longest logged run 28 s x3; prints a line per step"),
    "switchdev": ("switchdev_test all --apply: ASIC offload, FDB, VLAN, STP, burst", 60, 800,
                  "longest logged run 265 s x3; stall rule 60 s (its step lines are < 30 s apart)"),
    "stp_loop": ("stp_loop_test all --apply: kernel STP on both loop cables, storm guards", 60, 105,
                 "longest logged run 35 s x3 (own board-side deadman 40 s)"),
    "route_nat_fw": ("route_nat_fw_test all --apply: routing, NAT, firewall, flowtable", 60, 300,
                     "longest logged run 100 s x3"),
}
ORDER = list(CHECKS)


def log(msg: str) -> None:
    line = f"{time.strftime('%Y-%m-%dT%H:%M:%S%z')} {msg}"
    print(line, flush=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as fh:
        fh.write(line + "\n")


# ---------------------------------------------------------------- pure verdict logic (tested by --selftest)
def judge_selftest(rc: int, out: str, killed: str | None) -> tuple[str, str]:
    rows = re.findall(r"^(PASS|WARN|FAIL) (\S+)", out, re.M)
    n = {v: sum(1 for r in rows if r[0] == v) for v in ("PASS", "WARN", "FAIL")}
    d = f"{n['PASS']} pass, {n['WARN']} warn, {n['FAIL']} fail"
    if killed:
        return "FAIL", f"killed ({killed}); " + d
    if not rows:
        return "FAIL", f"no result lines (rc {rc}): " + " ".join(out.split()[-10:])
    bad = [r[1] for r in rows if r[0] == "FAIL"]
    if bad:
        return "FAIL", d + f" [{', '.join(bad)}]"
    return ("WARN" if n["WARN"] else "PASS"), d


def judge_rc(rc: int, out: str, killed: str | None, rc2_notrun: bool = True) -> tuple[str, str]:
    """Test tools: 0 pass, 1 fail, 2 usage/precondition (not run). Detail = last output line."""
    last = (out.strip().splitlines() or [""])[-1][-160:]
    if killed:
        return "FAIL", f"killed ({killed}): {last}"
    if rc == 0:
        return "PASS", last
    if rc == 2 and rc2_notrun:
        return "NOTRUN", f"precondition/usage (rc 2): {last}"
    return "FAIL", f"rc {rc}: {last}"


def judge_boot_log(rc: int, out: str, killed: str | None) -> tuple[str, str]:
    last = (out.strip().splitlines() or [""])[-1][-160:]
    if killed:
        return "FAIL", f"killed ({killed}): {last}"
    if rc == 125:
        return "NOTRUN", "no saved boot log (tmp/logs/console/us48-*.log)"
    return ("PASS" if rc == 0 else "FAIL"), f"rc {rc}: {last}"


def summary(res: dict, ids: list[str]) -> tuple[str, str]:
    allv = {i: res.get(i, ("NOTRUN", "", 0))[0] for i in ORDER}
    ran = [allv[i] for i in ids]
    overall = "FAIL" if "FAIL" in ran else ("NOTRUN" if "NOTRUN" in ran else ("WARN" if "WARN" in ran else "PASS"))
    n = lambda v: sum(1 for i in ids if allv[i] == v)  # noqa: E731
    line = f"canary {overall}: {n('PASS')} pass, {n('WARN')} warn, {n('FAIL')} fail, {n('NOTRUN')} not run of {len(ids)}"
    bad = [f"{i}={allv[i]}" for i in ids if allv[i] in ("FAIL", "WARN", "NOTRUN")]
    return overall, line + (" [" + ", ".join(bad) + "]" if bad else "")


def select_ids(only: str | None) -> list[str]:
    if not only:
        return ORDER[:]
    toks = [t.strip().lower() for t in only.split(",") if t.strip()]
    bad = [t for t in toks if t not in CHECKS]
    if bad:
        sys.exit(f"unknown --only id(s): {bad}; ids: {' '.join(ORDER)}")
    return [i for i in ORDER if i in toks]


def refuse(ip: str) -> None:
    ok = {_ipreg.ip(n) for n in BENCH_NAMES}
    if ip not in ok:
        print(f"refused: {ip} is not the US-48 bench unit ({', '.join(sorted(ok))})", file=sys.stderr)
        sys.exit(2)
    busy = sorted(p.name for p in (ROOT / "tmp").glob("board-busy-*"))
    if busy:
        print(f"refused: board busy marker(s) tmp/{busy}: another session owns the board", file=sys.stderr)
        sys.exit(2)


def plan(cid: str) -> list[str]:
    return {
        "selftest": [PY, str(S / "lx.py"), "/usr/sbin/us48-selftest"],
        "boot_log": [PY, str(S / "boot_log_check.py"), "--skip-missing"],
        "copper": [PY, str(S / "copper_check.py")],
        "switchdev": [PY, str(S / "switchdev_test.py"), "all", "--apply"],
        "stp_loop": [PY, str(S / "stp_loop_test.py"), "all", "--apply"],
        "route_nat_fw": [PY, str(S / "route_nat_fw_test.py"), "all", "--apply"],
    }[cid]


def judge(cid: str, rc: int, out: str, killed: str | None) -> tuple[str, str]:
    if cid == "selftest":
        return judge_selftest(rc, out, killed)
    if cid == "boot_log":
        return judge_boot_log(rc, out, killed)
    return judge_rc(rc, out, killed)


# ---------------------------------------------------------------- running
def run_capped(cid: str, argv: list[str], stall_s: float, total_s: float, env: dict) -> tuple[int, str, float, str | None]:
    """Run argv, kill on no output line for stall_s or total_s. Returns (rc, output, secs, killed). Expiry logs op, limit, elapsed, loadavg."""
    t0 = last = time.monotonic()
    p = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env, cwd=ROOT, bufsize=1)
    out: list[str] = []
    killed = None
    while True:
        now = time.monotonic()
        if now - last >= stall_s:
            killed = "stall"
        elif now - t0 >= total_s:
            killed = "total"
        if killed:
            p.kill()
            la = Path("/proc/loadavg").read_text().split()[:3]
            log(f"{cid}: KILLED {killed} after {now - t0:.0f} s (stall limit {stall_s:.0f} s, total {total_s:.0f} s), "
                f"silent {now - last:.0f} s, loadavg {' '.join(la)}, last line: {(out[-1].strip() if out else '-')[:120]}")
            break
        r, _, _ = select.select([p.stdout], [], [], 1.0)
        if r:
            ln = p.stdout.readline()
            if ln == "":
                break
            out.append(ln)
            last = time.monotonic()
        elif p.poll() is not None:
            break
    p.wait()
    return p.returncode, "".join(out), time.monotonic() - t0, killed


def alive(ip: str) -> bool:
    return subprocess.run(["ping", "-c2", "-W1", ip], capture_output=True, timeout=5).returncode == 0  # 2 x 1 s


def lock() -> None:
    LOCK.parent.mkdir(parents=True, exist_ok=True)
    if LOCK.exists():
        try:
            pid = int(LOCK.read_text())
            os.kill(pid, 0)
            print(f"refused: canary already running (pid {pid}, {LOCK})", file=sys.stderr)
            sys.exit(2)
        except (ValueError, ProcessLookupError):
            pass
    LOCK.write_text(str(os.getpid()))


def write_csv(res: dict, overall: str, secs: float) -> None:
    CSV_PATH.parent.mkdir(parents=True, exist_ok=True)
    new = not CSV_PATH.exists()
    with CSV_PATH.open("a", newline="") as fh:
        w = csv.writer(fh)
        if new:
            w.writerow(["ts", "overall", *ORDER, "secs"])
        w.writerow([time.strftime("%Y-%m-%dT%H:%M:%S%z"), overall, *[res.get(i, ("NOTRUN",))[0] for i in ORDER], f"{secs:.0f}"])


# ---------------------------------------------------------------- selftest
def selftest() -> int:
    n = 0

    def eq(got, want, what):
        nonlocal n
        n += 1
        if got != want:
            sys.exit(f"selftest FAIL {what}: got {got!r} want {want!r}")
    ok = "PASS cpu 1 core\nPASS mem 100 kB\n"
    eq(judge_selftest(0, ok, None)[0], "PASS", "selftest pass")
    eq(judge_selftest(0, ok + "WARN thermal hot\n", None)[0], "WARN", "selftest warn")
    eq(judge_selftest(1, ok + "FAIL fan no frame\n", None), ("FAIL", "2 pass, 0 warn, 1 fail [fan]"), "selftest fail")
    eq(judge_selftest(255, "ssh: connect refused", None)[0], "FAIL", "selftest no lines")
    eq(judge_selftest(0, ok, "stall")[0], "FAIL", "selftest killed")
    eq(judge_rc(0, "ok\nall passed", None), ("PASS", "all passed"), "rc 0")
    eq(judge_rc(1, "FAIL x", None)[0], "FAIL", "rc 1")
    eq(judge_rc(2, "no board", None)[0], "NOTRUN", "rc 2 notrun")
    eq(judge_rc(2, "x", None, rc2_notrun=False)[0], "FAIL", "rc 2 fail when asked")
    eq(judge_rc(0, "x", "total")[0], "FAIL", "killed total")
    eq(judge_boot_log(125, "", None)[0], "NOTRUN", "boot_log no log")
    eq(judge_boot_log(2, "unlisted", None)[0], "FAIL", "boot_log unlisted")
    eq(judge_boot_log(0, "clean", None)[0], "PASS", "boot_log clean")
    res = {i: ("PASS", "", 0) for i in ORDER}
    eq(summary(res, ORDER)[0], "PASS", "summary pass")
    res["copper"] = ("FAIL", "", 0)
    res["stp_loop"] = ("NOTRUN", "", 0)
    eq(summary(res, ORDER)[0], "FAIL", "summary fail beats notrun")
    eq(summary({"selftest": ("PASS", "", 0)}, ["selftest"])[0], "PASS", "summary subset")
    eq(summary({}, ["selftest"])[0], "NOTRUN", "summary not run")
    eq(select_ids("copper,selftest"), ["selftest", "copper"], "select keeps order")
    eq(select_ids(None), ORDER, "select all")
    for ip in ("192.168.25.1", "192.168.25.211"):
        try:
            refuse(ip)
        except SystemExit:
            n += 1
        else:
            sys.exit(f"selftest FAIL refuse {ip}")
    # killer: a silent child hits the stall limit, a chatty one the total cap, a normal one passes
    rc, out, s, k = run_capped("t", [PY, "-c", "import time; print('a', flush=True); time.sleep(30)"], 2, 20, dict(os.environ))
    eq((k, out), ("stall", "a\n"), "stall kill")
    rc, out, s, k = run_capped("t", [PY, "-c", "import time\nwhile True: print('x', flush=True); time.sleep(0.2)"], 5, 2, dict(os.environ))
    eq(k, "total", "total kill")
    rc, out, s, k = run_capped("t", [PY, "-c", "print('done')"], 5, 10, dict(os.environ))
    eq((rc, k, out), (0, None, "done\n"), "normal run")
    print(f"canary selftest: {n} checks OK")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--ip", default=os.environ.get("US48_LX_HOST") or _ipreg.ip("us48-boot"), help="must be the bench unit")
    ap.add_argument("--only", help="check ids, comma separated (see --list); order is fixed")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--dry-run", action="store_true", help="print every command and cap, touch nothing")
    ap.add_argument("--selftest", action="store_true", help="unit tests of the verdict logic and the stall killer, no board")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    ids = select_ids(a.only)
    if a.list:
        print(f"{'id':13s} stall total  what")
        for i in ORDER:
            s, st, tt, why = CHECKS[i]
            print(f"{i:13s} {st:5d} {tt:5d}  {s}{'' if i in ids else '  [not selected]'}\n{'':25s}basis: {why}")
        print(f"backstop {BACKSTOP_S} s; sum of total caps {sum(CHECKS[i][2] for i in ORDER)} s")
        return 0
    if a.dry_run:
        for i in ids:
            print(f"[dry-run] {i}: stall {CHECKS[i][1]} s, total {CHECKS[i][2]} s\n    $ " + " ".join(plan(i)))
        print(f"[dry-run] backstop {BACKSTOP_S} s; board {a.ip}; nothing touched")
        return 0
    refuse(a.ip)
    env = dict(os.environ, US48_LX_HOST=a.ip, US48_SSH=f"root@{a.ip}")
    lock()
    try:
        t0 = time.monotonic()
        res: dict[str, tuple[str, str, float]] = {}
        dead = ""
        log(f"=== canary on {a.ip}: {' '.join(ids)}")
        for i in ids:
            if dead:
                res[i] = ("NOTRUN", f"board dead after {dead}", 0)
            elif time.monotonic() - t0 > BACKSTOP_S:
                res[i] = ("NOTRUN", "run backstop reached", 0)
            else:
                _, stall, total, _ = CHECKS[i]
                left = int(BACKSTOP_S - (time.monotonic() - t0))
                rc, out, secs, killed = run_capped(i, plan(i), stall, min(total, max(left, 1)), env)
                v, d = judge(i, rc, out, killed)
                res[i] = (v, d, secs)
                log(f"CHECK {i}: {v} {secs:.0f}s {d}")
                if v == "FAIL" and not alive(a.ip):
                    dead = i
                    log(f"DEAD: {a.ip} does not answer ping after {i}; remaining checks NOT RUN (no power action here)")
                continue
            log(f"CHECK {i}: NOTRUN {res[i][1]}")
        secs = time.monotonic() - t0
        overall, line = summary(res, ids)
        write_csv(res, overall, secs)
        log(line + f" in {secs:.0f} s; csv {CSV_PATH.relative_to(ROOT)}")
        return 1 if overall == "FAIL" else 0
    finally:
        LOCK.unlink(missing_ok=True)


if __name__ == "__main__":
    sys.exit(main())
