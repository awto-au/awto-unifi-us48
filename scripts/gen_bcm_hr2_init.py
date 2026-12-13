#!/usr/bin/env python3
"""gen_bcm_hr2_init — filtered stock unit-0 S-channel write trace -> common/bcm-cmic/bcm_cmic_hr2_init_data.h.

Usage: scripts/gen_bcm_hr2_init.py [--unit 0|1] [--skip-phases A1,A2,A3,A4,A5,...,B6h|none]   (default 0; unit 1 -> bcm_cmic_hr2_init1_data.h, CPU + xe ports 26/27 + XLPORT0, no x file)
- --skip-phases (unit 0, default all of them, none = full replay): ops of those init_phases.PHASES ids are not emitted; one hook marker
  (cat 0xfd, index in HOOKS) stands at the first op of each run, bcm_cmic_hr2_init.c calls the C replacement there (docs/sdk-init-map.md).
- Input: tmp/schan_stock_init.log (raw S-channel trace, unit u0) + tmp/schan_stock_writes.txt (register names per seq).
- Name filter applies to the TOP block (16) only. Keeps, in trace order, the chip-global init plus the CPU port (0) and front 1 (logical 2, GPORT0 lane 7) entries.
  Drops XLPORT/HiGig (blk 5/6), GPORT1/2 (3/4), SER (19), parity/ECC/interrupt/PLL(TS,BS)/LED/EEE/debug regs,
  big all-zero table clears, other ports' per-port registers, EPC_LINK_BMAP_64 (the driver sets its own bits).
- Output entry: {cat<<24 | op<<16 | blk<<8 | words, addr, data...}; cat 0xff = hardware wait (low-16-bit ms, always run),
  0xfe = stock trace gap (10 ms, only run with env us48_init_gaps=1 / module param gaps=1; #34). cat bits: 1 TOP,
  2 global, 4 CPU/front-1 per-port, 8 non-zero tables, 16 other ports' regs, 64 parity/ECC/interrupt regs (runtime mask).
- Log: tmp/logs/gen_bcm_hr2_init.log
"""
import collections
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import schan_summarize as ss  # noqa: E402
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
def _data(rel):
    """tmp/ is gitignored: a worktree reads the main checkout's copy."""
    main = Path(subprocess.check_output(["git", "-C", str(ROOT), "rev-parse", "--git-common-dir"], text=True).strip()).resolve().parent
    return next((b / rel for b in (ROOT, main) if (b / rel).exists()), ROOT / rel)


RAW = _data("tmp/schan_stock_init.log")
NAMED = _data("tmp/schan_stock_writes.txt")
OUT = ROOT / "common/bcm-cmic/bcm_cmic_hr2_init_data.h"
OUT_X = ROOT / "common/bcm-cmic/bcm_cmic_hr2_init_x.h"
LOG = ROOT / "tmp/logs/gen_bcm_hr2_init.log"
SEQ_LO, SEQ_HI = 1108, 10**9    # whole trace: stock reconfigures MMU/ports after seq 59000 (second pass at ~124000)
MEM_SEQ_HI = 59000               # tables after this are runtime VLAN/L2 churn
CAT_HOOK = 0xfd                  # entry = 0xfd << 24 | hook index; order = hooks[] in bcm_cmic_hr2_init.c
HOOKS = ["A5", "A7", "A8", "A9", "A10", "A11", "B1", "B2", "B3", "B4", "B5", "A4", "B6a", "B6b", "B6c", "B6d", "B6e", "B6f", "B6g", "B6h", "A3", "A2", "A1", "B6i", "B6j", "B6k", "B6l", "B6m", "B6n", "A6", "A7a"]   # phase id -> hook index
HOOK_WAITS = {"A1"}             # hooks that sleep the stock hardware waits themselves
SKIP = list(HOOKS)
if "--skip-phases" in sys.argv:
    _v = sys.argv[sys.argv.index("--skip-phases") + 1]
    SKIP = [] if _v == "none" else _v.split(",")
UNIT = 1 if "--unit" in sys.argv and sys.argv[sys.argv.index("--unit") + 1] == "1" else 0
if UNIT == 1:
    # unit 1 runs the same init 23415 seqs later (first write 24523 vs 1108); names come from the u1 writes file
    NAMED = _data("tmp/schan_stock_writes_u1.txt")
    OUT = ROOT / "common/bcm-cmic/bcm_cmic_hr2_init1_data.h"
    OUT_X = ROOT / "tmp/hr2_init1_x_unused.h"
    SEQ_LO, MEM_SEQ_HI = 24523, 59000 + 24523 - 1108
    SKIP = []
if any(p not in HOOKS for p in SKIP):
    sys.exit(f"--skip-phases: only {','.join(HOOKS)} have a C hook")
SKIP_NAME = re.compile(r"PARITY|ECC|INTR|BISR|LEDUP|EEE|DEBUG|MEMFAIL|TIMESYNC|"
                       r"^SER_|CMIC_|IPMCGROUP|OTPC|GBOD|EPC_LINK_BMAP|XLPORT|XLMAC|MAXBUCKETCONFIG|"
                       r"^IARB_PKT_ECC|E2EFC|^TOP_HW_TAP|I2CM|FLUSH_CONTROL")
KEEP_PORTS = {0, 26, 27} if UNIT else {0, 2}   # CPU, front 1 logical (unit 1: CPU, xe0/xe1)
LANE = -1 if UNIT else 7         # GPORT0 lane of front 1 (unit 1: no copper port used)
# dropped writes -> OUT_X, last value per (op, blk, addr); entry: group << 24 | op << 16 | blk << 8 | words, addr, data...
# run-time mask bit = 1 << group (env us48_init_xmask, command hr2x)
# Waits the hardware needs (everything else in the stock trace is software pacing). Key = (blk, addr) of the op before the gap.
# Stock sleeps 10 ms after each (trace gaps 10-11 ms); coded 10 ms - 10 % = 9 ms (no datasheet figure, CLAUDE.md delay rule).
HW_WAIT_MS = 9
HW_WAIT = {(16, 0x2030400): "TOP_SOFT_RESET_REG block resets released, let IP/EP/MMU/XLP/GP come out of reset",
           (16, 0x2030800): "TOP_SOFT_RESET_REG_2 PLL resets released, PLL lock",
           (16, 0x2031400): "TOP_MISC_CONTROL_1 PLL SW override/power-down, PLL settle before pipe reset",
           (5, 0x2021400): "XLPORT_XGXS0_CTRL_REG power-up, TSC PLL settle before RSTB_HW"}
XGROUPS = ["cpu_cos_map", "egr_pri_cng_map", "source_trunk_map", "ipipe_mem", "epipe_mem", "ser", "gport12", "xlport", "other"]
CAT_TOP, CAT_GLOBAL, CAT_PORT, CAT_MEM, CAT_OTHERPORT, CAT_ECC = 1, 2, 4, 8, 16, 64


def xgroup(op, blk, addr, mems) -> int:
    if blk in (3, 4):
        return XGROUPS.index("gport12")
    if blk in (5, 6):
        return XGROUPS.index("xlport")
    if blk == 19:
        return XGROUPS.index("ser")
    if op == 0x09 and blk in (10, 11):
        nm = next((m[2] for m in reversed(mems) if m[0] <= addr <= m[0] + m[1] and blk in m[3]), "")
        for g, key in (("cpu_cos_map", "CPU_COS_MAP"), ("egr_pri_cng_map", "EGR_PRI_CNG_MAP"),
                       ("source_trunk_map", "SOURCE_TRUNK_MAP_TABLE")):
            if nm == key:
                return XGROUPS.index(g)
        return XGROUPS.index("ipipe_mem" if blk == 10 else "epipe_mem")
    return XGROUPS.index("other")


def write_x(xdrop, mems) -> None:
    last = {}
    for seq, op, blk, addr, data in xdrop:
        last.pop((op, blk, addr), None)
        last[(op, blk, addr)] = (seq, data)
    lines = ["/* Generated by scripts/gen_bcm_hr2_init.py: stock writes the main replay drops (last value per address). */",
             "/* entry: group << 24 | op << 16 | blk << 8 | words, addr, data...; groups: " + ", ".join(f"{i} {g}" for i, g in enumerate(XGROUPS)) + " */"]
    cnt = collections.Counter()
    words = 0
    for (op, blk, addr), (seq, data) in sorted(last.items(), key=lambda kv: kv[1][0]):
        g = xgroup(op, blk, addr, mems)
        cnt[XGROUPS[g]] += 1
        lines.append(f"\t0x{g:02x}{op:02x}{blk:02x}{len(data):02x}, 0x{addr:08x}, " + ", ".join(f"0x{d:08x}" for d in data) + ",")
        words += 2 + len(data)
    OUT_X.write_text("\n".join(lines) + f"\n/* {words} words */\n")
    print(f"x: {len(last)} entries, {words} words: {dict(cnt)}")


def op_phases(ops) -> list:
    """init_phases id of every kept-candidate op: walk the oracle's stock op list (same trace, same order)."""
    import init_oracle as io  # noqa: PLC0415 - only needed with --skip-phases
    sops = io.load_stock()
    ph, _ids = io.assign_phases(sops, io.Namer())
    out, j = [], 0
    for seq, _op, blk, addr, data in ops:
        while j < len(sops) and not (sops[j].seq == seq and sops[j].blk == blk and sops[j].addr == addr and sops[j].words == tuple(data)):
            j += 1
        if j == len(sops):
            sys.exit(f"phase lookup: op seq {seq} blk {blk} addr {addr:#x} not in the oracle's stock list")
        out.append(ph[j])
        j += 1
    return out


def main() -> int:
    names = {}
    for ln in NAMED.read_text().splitlines():
        f = ln.split()
        if len(f) > 6 and f[1] == f"u{UNIT}":
            names[(int(f[0]), int(f[4], 16) & 0xffffff)] = re.sub(r"\[.*", "", f[6])
    ops = []
    for ln in RAW.read_text().splitlines():
        f = ln.split()
        if len(f) < 5 or f[2] != f"u{UNIT}":
            continue
        seq, hdr, addr = int(f[0]), int(f[3], 16), int(f[4], 16)
        op, blk = hdr >> 26, (hdr >> 20) & 0x3f
        data = [int(x, 16) for x in f[5:5 + ((hdr >> 7) & 0x7f) // 4]]
        if op not in (0x0d, 0x09) or not data or not SEQ_LO <= seq <= SEQ_HI:
            continue
        ops.append((seq, op, blk, addr, data))
    # per-port register bases: >= 20 distinct low bytes under the same (blk, addr >> 8)
    lows = collections.defaultdict(set)
    for _s, op, blk, addr, _d in ops:
        if op == 0x0d:
            lows[(blk, addr >> 8)].add(addr & 0xff)
    memcount = collections.Counter((blk, addr >> 12) for _s, op, blk, addr, _d in ops if op == 0x09)
    keep = []
    xdrop = []
    mems, _regs = ss.load_names()
    why = collections.Counter()
    pat_ecc = re.compile(r"PARITY|ECC|INTR|BISR|MEMFAIL|SER_|BIST|DEBUG")
    phase = op_phases(ops) if SKIP else [""] * len(ops)
    for (seq, op, blk, addr, data), ph in zip(ops, phase):
        # TOP (blk 16): regdb name by block; the trace name file is keyed by address only and names other blocks
        name = ss.reg_name(_regs, addr, blk) if blk == 16 else names.get((seq, addr & 0xffffff), "")
        if blk in ((3, 4, 6, 19) if UNIT else (3, 4, 5, 6, 19)):
            why["blk 3/4/5/6/19"] += 1
            xdrop.append((seq, op, blk, addr, data))
            continue
        if op == 0x09 and seq > MEM_SEQ_HI:
            why["late table"] += 1
            xdrop.append((seq, op, blk, addr, data))
            continue
        if blk == 10 and addr == 0x46002700:  # EPC_LINK_BMAP_64: the driver sets its own bits
            why["epc link"] += 1
            continue
        if blk == 16:
            if SKIP_NAME.search(name):
                why["top pll/pvtmon"] += 1
                continue
            cat = CAT_TOP
        elif op == 0x09:
            if not any(data) and memcount[(blk, addr >> 12)] > 100 and blk != 12:
                why["zero table (IPIPE/EPIPE: pipe reset clears)"] += 1
                xdrop.append((seq, op, blk, addr, data))
                continue
            cat = CAT_MEM
        elif blk == 5:  # unit 1 XLPORT0: kept whole (xe lanes + globals)
            cat = CAT_PORT
        elif blk == 2:
            cat = CAT_PORT if (addr >= 0x2000000 or (addr & 0xff) == LANE) else CAT_OTHERPORT
        else:
            per_port = len(lows[(blk, addr >> 8)]) >= 20
            if per_port and (addr & 0xff) not in KEEP_PORTS:
                cat = CAT_OTHERPORT
            elif pat_ecc.search(name):
                cat = CAT_ECC
            else:
                cat = CAT_PORT if per_port else CAT_GLOBAL
        keep.append((seq, op, blk, addr, data, name, cat, ph))
    lines = [f"/* Generated by scripts/gen_bcm_hr2_init.py from the stock unit-{UNIT} S-channel trace: {len(keep)} ops, phases replaced by hooks: {','.join(SKIP) or 'none'}. */",
             "/* entry: cat << 24 | op << 16 | blk << 8 | words, addr, data...; cat 0xff = hardware wait, 0xfe = stock gap, ms in low 16 bits; 0xfd = call hook (low 24 bits) */"]
    words = 0
    prev = None
    pk = None
    nhw = ngap = 0
    run = None                   # phase id of the skipped run being passed
    nskip = 0
    for seq, op, blk, addr, data, name, cat, ph in keep:
        delay = None
        if prev is not None and seq - prev >= 8:
            if pk in HW_WAIT:
                delay = (f"\t0xff{HW_WAIT_MS:06x}, /* wait {HW_WAIT_MS} ms: {HW_WAIT[pk]} */", True)
            else:
                delay = ("\t0xfe00000a, /* stock trace gap, 10 ms, off by default */", False)
        prev = seq
        pk = (blk, addr)
        if ph in SKIP:
            nskip += 1
            if run == ph:
                if delay and delay[1] and ph not in HOOK_WAITS:
                    sys.exit(f"hardware wait inside skipped phase {ph} at seq {seq}")
                continue         # software pacing inside a replaced phase
            run = ph
            lines_hook = f"\t0x{CAT_HOOK:02x}{HOOKS.index(ph):06x}, /* hook {HOOKS.index(ph)}: C code replaces stock phase {ph} */"
        else:
            run = None
            lines_hook = None
        if delay:
            lines.append(delay[0])
            nhw += delay[1]
            ngap += not delay[1]
            words += 1
        if lines_hook:
            lines.append(lines_hook)
            words += 1
            continue
        lines.append(f"\t0x{cat:02x}{op:02x}{blk:02x}{len(data):02x}, 0x{addr:08x}, " + ", ".join(f"0x{d:08x}" for d in data) +
                     f", /* {seq} {name} */")
        words += 2 + len(data)
    write_x(xdrop, mems)
    OUT.write_text("\n".join(lines) + f"\n/* {words} words */\n")
    why.update({f"cat {k:#x}": sum(1 for x in keep if x[6] == k) for k in (CAT_TOP, CAT_GLOBAL, CAT_PORT, CAT_MEM, CAT_OTHERPORT, CAT_ECC)})
    why.update({"hw waits": nhw, "stock gaps (gated)": ngap})
    msg = f"kept {len(keep)} of {len(ops)} ops ({nskip} replaced by hooks {SKIP}), {words} words; dropped {dict(why)}"
    LOG.parent.mkdir(parents=True, exist_ok=True)
    LOG.write_text(msg + "\n")
    print(msg)
    return 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
