#!/usr/bin/env python3
"""gen_ser_tables — generate kernel/us48-cmic/us48_ser_tables.h (parity/ECC tables) from the SDK + regdb (#219).

Usage: scripts/gen_ser_tables.py [--sdk hurricane2.c] [--trace bde_stock_init.log] [--check]
- Input: OpenBCM hurricane2.c `_soc_hu2_*_parity_info` arrays (non-commented entries) + regdb/hr2_regs.tsv (addresses, fields)
  + regdb/hr2_mems.tsv (table base, size, EVEN_PARITY bit: the driver recomputes parity of existing entries before enabling the check).
- --check: the group enable values computed here must equal the stock init trace writes (phase A6, unit 0).
- Log: tmp/logs/gen_ser_tables.log. Default SDK/trace path: $US48_REPO/tmp (or the repo's tmp/).
"""
import argparse
import csv
import os
import re
import subprocess
import sys
from pathlib import Path

from _cli import help_guard

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
LOG = ROOT / "tmp/logs/gen_ser_tables.log"
OUT = ROOT / "kernel/us48-cmic/us48_ser_tables.h"

T_GENERIC, T_PARITY, T_ECC, T_DUAL, T_E2EFC, T_IPMC, T_OAM = range(7)
TYPES = {"GENERIC": T_GENERIC, "SINGLE_PARITY": T_PARITY, "SINGLE_ECC": T_ECC, "DUAL_PARITY": T_DUAL,
         "MMU_E2EFC": T_E2EFC, "MMU_IPMC": T_IPMC, "OAM": T_OAM}
# HR2 runs the wf group template (hurricane2.c:4020: no field_multi_stage; checked against the trace)
# group: (array, label, group enable reg, group status reg, S-channel blocks, CMIC STAT2 bit of the first block)
GROUPS = [
    ("_soc_hu2_mmu_parity_info", "MMU", "MEMFAILINTMASK", "MEMFAILINTSTATUS", [12], 0x01),
    ("_soc_hu2_ep_parity_info", "EPIPE", "EGR_INTR_ENABLE", "EGR_INTR_STATUS", [11], 0x02),
    ("_soc_wf_ip0_parity_info", "IP0", "IP0_INTR_ENABLE", "IP0_INTR_STATUS", [10], 0x04),
    ("_soc_hu2_ip1_parity_info", "IP1", "IP1_INTR_ENABLE", "IP1_INTR_STATUS", [10], 0x08),
    ("_soc_hu2_ip2_parity_info", "IP2", "IP2_INTR_ENABLE", "IP2_INTR_STATUS", [10], 0x10),
    ("_soc_hu2_xlp_parity_info", "XLPORT", "XLPORT_INTR_ENABLE", "XLPORT_INTR_STATUS", [5, 6], 0x40),
]
# trace values of the group enable registers per S-channel block (unit 0 A6)
TRACE_ADDR = {"MMU": 0x02028000, "EPIPE": 0x36010300, "IP0": 0x12010100, "IP1": 0x2A010100, "IP2": 0x46010100,
              "XLPORT": 0x02023000}


TNAME = ["GENERIC", "PARITY", "ECC", "DUAL", "E2EFC", "IPMC", "OAM"]


def log(msg):
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as f:
        f.write(msg + "\n")
    print(msg)


def tmp_path(rel):
    for base in (os.environ.get("US48_REPO"), ROOT):
        if base and (Path(base) / "tmp" / rel).exists():
            return Path(base) / "tmp" / rel
    return ROOT / "tmp" / rel


def load_regdb():
    regs = {}
    with (ROOT / "regdb/hr2_regs.tsv").open() as f:
        for r in csv.DictReader(f, delimiter="\t"):
            fl = {}
            for s in r["fields"].split(","):
                if s:
                    n, lo, w = s.rsplit(":", 2)
                    fl[n] = (int(lo), int(w))
            regs[r["name"]] = (int(r["offset"], 16), fl)
    return regs


def load_mems():
    mems = {}
    with (ROOT / "regdb/hr2_mems.tsv").open() as f:
        for r in csv.DictReader(f, delimiter="\t"):
            par = [x for x in r["fields"].split(",") if x.startswith("EVEN_PARITY:")]
            if par:
                mems[r["name"]] = (int(r["base"], 16), int(r["index_max"]) + 1, int(r["nbits"]), int(par[0].split(":")[1]))
    return mems


def parse_info(src, arr):
    m = re.search(r"STATIC _soc_parity_info_t " + arr + r"\[\] = \{(.*?)\n\};", src, re.S)
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    out = []
    for e in re.findall(r"\{([^{}]*)\}", body):
        t = re.findall(r'"[^"]*"|\w+', e)  # SDK has a missing comma (L3_DEFIP_DATA_ONLY): split on words
        if len(t) < 10:
            continue  # terminator
        out.append(t)
    return out


def rn(x, suffix):
    return x[: -len(suffix)] if x.endswith(suffix) else x


def status_fields(regs, name, tbl_type):
    """(addr, idx_lo, idx_w, multi_lo, err_lo, err_w, dbl_lo) of one status register; unused = 0xff."""
    if name == "INVALIDr":
        return None
    n = rn(name, "r")
    addr, fl = regs[n]
    pick = lambda *c: next((fl[x] for x in c if x in fl), None)
    idx = pick("ENTRY_IDX", "BUCKET_IDX", "BUCKET_IDX_0", "BUCKET_IDX_1")
    multi = pick("MULTIPLE_ERR", "MULTIPLE_ERR_0", "MULTIPLE_ERR_1")
    err = pick("PARITY_ERR_BM", "PARITY_ERR_BM_0", "PARITY_ERR_BM_1", "PARITY_ERR", "ECC_ERR") if tbl_type != T_ECC \
        else pick("ECC_ERR")
    dbl = pick("DOUBLE_BIT_ERR")
    if idx is None or multi is None or err is None:
        raise SystemExit(f"{n}: fields missing {sorted(fl)}")
    return (addr, idx[0], idx[1], multi[0], err[0], err[1], dbl[0] if dbl else 0xFF)


def build(regs, src, mems):
    groups = []
    for arr, label, en_reg, st_reg, blks, cpi in GROUPS:
        en_a, en_f = regs[en_reg]
        st_a, st_f = regs[st_reg]
        tabs = []
        for t in parse_info(src, arr):
            enf, errf, msg, mem, typ, ctl, s0, s1, n0, n1 = t[:10]
            typ = TYPES[typ.replace("_SOC_PARITY_INFO_TYPE_", "")]
            name = msg.strip('"').replace(" table parity error", "").replace(" parity error", "") if msg != "NULL" else \
                (rn(mem, "m") if mem != "INVALIDm" else rn(errf, "f"))
            name = name.replace(".", "").replace("GORUP", "GROUP").strip()
            d = {"name": name, "type": typ}
            if label == "MMU":
                d["en_bit"] = en_f[rn(enf, "f")][0]
            else:
                d["en_bit"] = en_f[rn(errf, "f")][0]
            d["st_bit"] = st_f[rn(errf, "f")][0]
            d["ctl"] = d["ctl_lo"] = d["ctl_w"] = None
            d["mem"] = mems.get(rn(mem, "m")) if typ in (T_PARITY, T_DUAL) else None
            if typ in (T_PARITY, T_ECC, T_DUAL):
                ca, cf = regs[rn(ctl, "r")]
                d["ctl"] = ca
                d["ctl_lo"], d["ctl_w"] = cf[rn(enf, "f")]
                d["s0"] = status_fields(regs, s0, typ)
                d["s1"] = status_fields(regs, s1, typ)
            elif typ == T_E2EFC:
                a, f = regs["E2EFC_PARITYERRORPTR"]
                d["ptr"] = (a, f["PTR"][0], f["PTR"][1], f["INST"][0], f["INST"][1])
            elif typ == T_IPMC:
                a, f = regs["IPMCPARITYERRORPTR"]
                fld = {"IPMCVLANXPORTPARITYERRORf": "IPMC_VLAN_XPORT_PARITYERRORPTR",
                       "IPMCGROUP0PARITYERRORf": "IPMC_GROUP0_PARITYERRORPTR",
                       "IPMCGROUP1PARITYERRORf": "IPMC_GROUP1_PARITYERRORPTR"}[errf]
                d["ptr"] = (a, f[fld][0], f[fld][1], 0xFF, 0)
            tabs.append(d)
        groups.append({"label": label, "en": en_a, "st": st_a, "blks": blks, "cpi": cpi, "tabs": tabs})
    return groups


def consts(regs):
    mc, mf = regs["MISCCONFIG"]
    return ["/* CMIC CMC0: IRQ_STAT2 (CHIP_PARITY_INTERUPT_STATUS), UC0 / PCIE IRQ_MASK2 */",
            "#define SER_CMIC_STAT2\t0x%x" % regs["CMIC_CMC0_IRQ_STAT2"][0],
            "#define SER_CMIC_UC0_MASK2\t0x%x" % regs["CMIC_CMC0_UC0_IRQ_MASK2"][0],
            "#define SER_CMIC_PCIE_MASK2\t0x%x" % regs["CMIC_CMC0_PCIE_IRQ_MASK2"][0],
            "/* MMU MISCCONFIG (block 12) */",
            "#define SER_MISC\t0x%08x" % mc,
            *("#define SER_MISC_%s\tBIT(%d)" % (n, mf[n][0]) for n in ("E2EFC_PARITY_STAT_CLEAR", "PARITY_CHECK_EN", "E2EFC_PARITY_GEN_EN"))]


def emit(groups, regs):
    L = ["/* generated by scripts/gen_ser_tables.py from SDK hurricane2.c _soc_hu2_*_parity_info + regdb, do not edit (#219) */",
         "#ifndef US48_SER_TABLES_H", "#define US48_SER_TABLES_H", "",
         *consts(regs), "",
         "enum { SER_GENERIC, SER_PARITY, SER_ECC, SER_DUAL, SER_E2EFC, SER_IPMC, SER_OAM };", "",
         "/* status register field layout; lo/width of the entry (or bucket) index, MULTIPLE_ERR bit, error bit(s), DOUBLE_BIT_ERR bit */",
         "struct ser_st { u32 addr; u8 idx_lo, idx_w, multi, err_lo, err_w, dbl; };",
         "struct ser_tbl {",
         "\tconst char *name;",
         "\tu8 type;",
         "\tu8 en_bit, st_bit;\t\t/* group enable / group status register bit */",
         "\tu8 ctl_lo, ctl_w;\t\t/* enable field of ctl */",
         "\tu32 ctl;\t\t\t/* <TABLE>_PARITY_CONTROL / ECC_CONTROL, 0 = none */",
         "\tstruct ser_st st[2];\t\t/* PARITY/ECC status; dual parity: _0 and _1 (addr 0 = none) */",
         "\tu32 mem; u16 mem_n; u8 mem_bits, mem_par;\t/* table base (S-channel mem addr), entries, entry bits, EVEN_PARITY bit; mem = 0: not scrubbable */",
         "\tu32 ptr; u8 ptr_lo, ptr_w, inst_lo, inst_w;\t/* MMU: error pointer register (E2EFC: INST/PTR, IPMC: per-table index) */",
         "};",
         "struct ser_grp {",
         "\tconst char *name;",
         "\tu32 en, st;\t\t\t/* group enable (mask) / status register */",
         "\tu8 nblk, blk[2];\t\t/* S-channel block numbers */",
         "\tu8 cpi;\t\t\t\t/* CMIC IRQ_STAT2 bit of blk[0]; blk[i] = cpi << i */",
         "\tu8 ntab;",
         "\tconst struct ser_tbl *tab;",
         "};", ""]
    for g in groups:
        L.append(f"static const struct ser_tbl ser_{g['label'].lower()}[] = {{")
        for t in g["tabs"]:
            def st(s):
                return "{ 0 }" if not s else "{ 0x%08x, %d, %d, %d, %d, %d, %d }" % s
            ptr = t.get("ptr")
            p = ", .ptr = 0x%08x, .ptr_lo = %d, .ptr_w = %d, .inst_lo = %d, .inst_w = %d" % ptr if ptr else ""
            ctl = ", .ctl = 0x%08x, .ctl_lo = %d, .ctl_w = %d" % (t["ctl"], t["ctl_lo"], t["ctl_w"]) if t["ctl"] else ""
            mm = t.get("mem")
            mem = ", .mem = 0x%08x, .mem_n = %d, .mem_bits = %d, .mem_par = %d" % mm if mm else ""
            sts = ", .st = { %s, %s }" % (st(t.get("s0")), st(t.get("s1"))) if t.get("s0") else ""
            L.append('\t{ .name = "%s", .type = SER_%s, .en_bit = %d, .st_bit = %d%s%s%s%s },' %
                     (t["name"], TNAME[t["type"]], t["en_bit"], t["st_bit"], ctl, sts, mem, p))
        L.append("};")
    L += ["", "static const struct ser_grp ser_groups[] = {"]
    for g in groups:
        b = g["blks"]
        L.append('\t{ .name = "%s", .en = 0x%08x, .st = 0x%08x, .nblk = %d, .blk = { %s }, .cpi = 0x%02x, .ntab = ARRAY_SIZE(ser_%s), .tab = ser_%s },'
                 % (g["label"], g["en"], g["st"], len(b), ", ".join(map(str, b)), g["cpi"], g["label"].lower(), g["label"].lower()))
    L += ["};", "", "#endif", ""]
    return "\n".join(L)


def check_trace(groups, trace):
    """Computed group enable per block vs the last stock write (unit 0) of that register."""
    last = {}
    for ln in trace.read_text().splitlines():
        p = ln.split()
        if len(p) >= 7 and p[2] == "SCH" and p[3] == "u0" and int(p[4], 16) >> 26 == 0x0d:
            last[(int(p[4], 16) >> 20 & 0x3F, int(p[5], 16))] = int(p[6], 16)
    bad = 0
    for g in groups:
        want = 0
        for t in g["tabs"]:
            want |= 1 << t["en_bit"]
        for b in g["blks"]:
            got = last.get((b, TRACE_ADDR[g["label"]]))
            ok = got == want
            bad += not ok
            log(f"{'ok  ' if ok else 'FAIL'} {g['label']} blk{b}: computed {want:#010x} trace {got if got is None else hex(got)}")
            for t in g["tabs"]:
                if t["ctl"]:
                    v = last.get((b, t["ctl"]))
                    ok = v is not None and (v >> t["ctl_lo"]) & ((1 << t["ctl_w"]) - 1) != 0
                    bad += not ok
                    if not ok:
                        log(f"FAIL {g['label']} blk{b} {t['name']}: control {t['ctl']:#x} enable field not set in trace ({v})")
    return bad


def main():
    help_guard(__doc__)
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--sdk", type=Path)
    ap.add_argument("--trace", type=Path)
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    src = (a.sdk or tmp_path("sdk/hurricane2.c")).read_text()
    regs = load_regdb()
    groups = build(regs, src, load_mems())
    OUT.write_text(emit(groups, regs))
    log(f"wrote {OUT.relative_to(ROOT)}: " + ", ".join(f"{g['label']} {len(g['tabs'])}" for g in groups))
    if a.check:
        sys.exit(1 if check_trace(groups, a.trace or tmp_path("bde_stock_init.log")) else 0)


if __name__ == "__main__":
    main()
