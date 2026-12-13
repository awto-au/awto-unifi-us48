#!/usr/bin/env python3
"""gen_bcm_hr2_sdk_data: register/memory names + unit-0 port map (p2l, GE block/lane, HiGig) for the SDK-derived init -> common/bcm-cmic/bcm_cmic_hr2_sdk_data.h (#233).

Usage: python3 scripts/gen_bcm_hr2_sdk_data.py [--check]
- Registers/memories: the subset used by bcm_hr2_sdk_init.c (REGS, MEMS below), names and masks copied from regdb/hr2-regs.h
  so the file builds without regdb (awto-uboot stages common/bcm-cmic only).
- BCM_HR2_U0_HG_PBMP: logical ports with phy = higig (SDK IS_HG_PORT).
- BCM_HR2_U0_P2L: phys -> logical, from hwdb/board/ports.toml unit 0 (CPU = phys 0 / logical 0, SDK soc_hu2_get_port_mapping), -1 = unused.
- --check: fail if the file on disk differs. Log: tmp/logs/gen_bcm_hr2_sdk_data.log
"""
import pathlib
import re
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hwdb  # noqa: E402
from _cli import help_guard  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
OUT = ROOT / "common/bcm-cmic/bcm_cmic_hr2_sdk_data.h"
LOG = ROOT / "tmp/logs/gen_bcm_hr2_sdk_data.log"
NPHYS = 34   # SDK CUSTOM_MAPPING_ARRAY_SIZE (hurricane2.c:2196)
REGS = ["HOLCOSPKTSETLIMIT", "HOLCOSPKTRESETLIMIT", "HOLCOSMINXQCNT", "LWMCOSCELLSETLIMIT", "HOLCOSCELLMAXLIMIT",
        "DYNXQCNTPORT", "DYNRESETLIMPORT", "IBPDISCARDSETLIMIT", "DYNCELLLIMIT", "IBPPKTSETLIMIT", "IBPCELLSETLIMIT",
        "E2EFC_CNT_SET_LIMIT", "E2EFC_CNT_RESET_LIMIT", "E2EFC_CNT_DISC_LIMIT", "E2EFC_HG_MIN_TX_TIMER",
        "E2EFC_HG_MAX_TX_TIMER", "IE2E_CONTROL", "TOTALDYNCELLSETLIMIT", "TOTALDYNCELLRESETLIMIT", "PKTAGINGTIMER",
        "PKTAGINGLIMIT", "SW2_RAM_CONTROL_4", "L2_USER_ENTRY_CAM_DBGCTRL", "VLAN_SUBNET_CAM_DBGCTRL",
        "MMUPORTENABLE", "MISCCONFIG", "EGR_LOGICAL_TO_PHYSICAL_PORT_NUMBER_MAPPING", "LOG_TO_PHY_PORT_MAPPING",
        # A7 / A8 / A9
        "TOP_CORE_PLL_CTRL4", "TOP_CORE_PLL_CTRL2", "UMAC_EEE_REF_COUNT", "MII_EEE_WAKE_TIMER", "GMII_EEE_WAKE_TIMER",
        "MII_EEE_DELAY_ENTRY_TIMER", "GMII_EEE_DELAY_ENTRY_TIMER", "L2_AUX_HASH_CONTROL", "L3_AUX_HASH_CONTROL",
        "EPC_LINK_BMAP_64", "GPORT_CONFIG", "XLPORT_CONFIG", "XLPORT_SOFT_RESET", "XLPORT_MODE_REG", "XLPORT_ENABLE_REG",
        "ING_CONFIG_64", "EGR_CONFIG_1", "EGR_VLAN_CONTROL_1", "MC_CONTROL_1", "MC_CONTROL_2", "MC_CONTROL_3", "MC_CONTROL_4",
        "EGR_MC_CONTROL_1", "EGR_MC_CONTROL_2", "SW2_FP_DST_ACTION_CONTROL", "EGR_PORT", "IEGR_PORT",
        "XLPORT_LED_CHAIN_CONFIG", "TOP_CLOCKING_ENFORCE_PSG", "XLPORT_POWER_SAVE", "XLPORT_XGXS0_CTRL_REG",
        "IARB_TDM_CONTROL", "IP_TO_CMICM_CREDIT_TRANSFER", "CFAPCONFIG",
        # A11 / B2 / B3 / B5
        "EGR_VLAN_CONTROL_2", "EGR_VLAN_CONTROL_3", "VLAN_CTRL", "L2_AGE_TIMER", "SYS_MAC_LIMIT_CONTROL", "GPORT_CNTMAXSIZE",
        "RDISC", "TDBGC0", "GRFCS", "EGRDROPPKTCOUNT_COS", "CNGDROPCOUNT0", "CNGDROPCOUNT1",
        # B4
        "MAXBUCKETCONFIG", "MINBUCKETCONFIG", "MAXBUCKET", "MINBUCKET", "XQCOSARBSEL", "WRRWEIGHT_COS", "CNGCOSPKTLIMIT0",
        "CNGCOSPKTLIMIT1", "HIGIG_TRUNK_CONTROL", "HG_TRUNK_BITMAP", "HG_TRUNK_GROUP",
        # B1
        "COMMAND_CONFIG", "FRM_LENGTH", "GPORT_RSV_MASK", "GPORT_STAT_UPDATE_MASK", "PAUSE_CONTROL", "PAUSE_QUANT", "TX_IPG_LENGTH",
        "FLUSH_CONTROL", "MMUFLUSHCONTROL", "EGRMETERINGCONFIG", "COSLCCOUNT",
        # B6
        "STORM_CONTROL_METER_CONFIG", "STORM_CONTROL_METER_MAPPING", "EGR_IPMC_CFG2",
        "EFP_METER_CONTROL", "AUX_ARB_CONTROL_2",
        "ICONTROL_OPCODE_BITMAP", "MIRROR_CONTROL", "IMIRROR_CONTROL", "EMIRROR_CONTROL_64", "IEMIRROR_CONTROL_64", "EGR_RSPAN_VLAN_TAG",
        "IMIRROR_BITMAP", "IP1_INTR_ENABLE", "IARB_OAM_REFRESH_CONTROL", "OAM_TX_CONTROL", "LMEP_COMMON", "PER_PORT_REPL_CONTROL",
        "PER_PORT_AGE_CONTROL",
        # A3
        "ING_HW_RESET_CONTROL_1", "ING_HW_RESET_CONTROL_2", "EGR_HW_RESET_CONTROL_0", "EGR_HW_RESET_CONTROL_1", "XLPORT_MAC_CONTROL",
        # A1
        "TOP_PLL_BYP_AND_REFCLK_CONTROL", "TOP_TS_PLL_CTRL_0", "TOP_TS_PLL_CTRL_2", "TOP_TS_PLL_CTRL_3", "TOP_TS_PLL_CTRL_4", "TOP_BS_PLL0_CTRL_0", "TOP_BS_PLL0_CTRL_1", "TOP_BS_PLL0_CTRL_3", "TOP_BS_PLL1_CTRL_0", "TOP_BS_PLL1_CTRL_1", "TOP_BS_PLL1_CTRL_3", "TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_0", "TOP_BROAD_SYNC0_LCPLL_FBDIV_CTRL_1", "TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_0", "TOP_BROAD_SYNC1_LCPLL_FBDIV_CTRL_1", "TOP_SOFT_RESET_REG", "TOP_SOFT_RESET_REG_2", "TOP_PVTMON_CTRL_0", "TOP_PVTMON_CTRL_1", "TOP_XG_PLL0_CTRL_3", "TOP_XG_PLL1_CTRL_3", "TOP_MISC_CONTROL_1"] + \
       [f"RDBGC{n}_SELECT" for n in range(3)] + [f"TDBGC{n}_SELECT" for n in range(6)] + [f"GE{n}_EEE_CONFIG" for n in range(8)]
MEMS = ["ING_PHYSICAL_TO_LOGICAL_PORT_NUMBER_MAPPING_TABLE", "MMU_CBPDATA0",
        "VFP_TCAM", "L2_USER_ENTRY", "L2_USER_ENTRY_ONLY", "L3_DEFIP_ONLY", "FP_TCAM", "FP_GLOBAL_MASK_TCAM", "CPU_COS_MAP_ONLY", "EFP_TCAM"]   # A3 CAM list
MEM_FIELDS = ["PORT_TAB", "IPORT_TABLE", "ING_1588_INGRESS_CTRL", "IARB_TDM_TABLE", "MMU_ARB_TDM_TABLE", "EGR_ENABLE", "MMU_CFAP",   # all macros incl. field BP/LEN and BYTES
              "LPORT_TAB", "EGR_PRI_CNG_MAP", "ING_VLAN_TAG_ACTION_PROFILE", "EGR_VLAN_TAG_ACTION_PROFILE", "ING_VLAN_RANGE",
              "SYSTEM_CONFIG_TABLE", "STG_TAB", "EGR_VLAN_STG", "EGR_VLAN", "VLAN_PROFILE_TAB", "VLAN_PROFILE_2", "VLAN_TAB",
              "CPU_COS_MAP", "EGR_PORT_CREDIT_RESET", "TCP_FN", "TTL_FN", "TOS_FN", "MMU_IPMC_VLAN_TBL"] + \
             [f"MMU_IPMC_GROUP_TBL{n}" for n in range(6)] + \
             ["L3_DEFIP", "ING_L3_NEXT_HOP", "EGR_L3_NEXT_HOP", "INITIAL_ING_L3_NEXT_HOP", "EGR_L3_INTF", "L3_MTU_VALUES", "EGR_PERQ_XMT_COUNTERS"]   # B6i..B6n
# Per-port counter blocks cleared in B5: registers at base + 0x100 * index (+ port or lane); checked against regdb in build().
CTR_IPIPE = ("RDISC RUC RPORTD RDBGC0 RDBGC1 RDBGC2 RDBGC3 RDBGC4 RDBGC5 RDBGC6 RDBGC7 RDBGC8 RIPD4 RIPC4 RIPHE4 IMRP4 RIPD6 RIPC6 "
             "RIPHE6 IMRP6 IUNHGI ICTRL IBCAST ILTOMC IIPMC IUNKOPC HOL_DROP").split()
CTR_XE_FIRST, CTR_XE_N = 20, 6    # IUNHGI..IUNKOPC: only on non-GE ports (CPU, HiGig/xe)
CTR_EPIPE = [f"TDBGC{n}" for n in range(12)] + ["TPCE"]
CTR_GPORT_LAST = "GTX_EEE_LPI_DURATION_COUNTER"   # GRFCS .. this, 64 registers
GPORT_BLK0 = 2    # S-channel block of GPORT0 (regdb/hr2_blocks.tsv); QSGMII<n> = GPORT<n>
XLPORT_BLK0 = 5
XL_PHYS0 = 26     # first TSC physical port (SDK hurricane2.c port map); 4 physical ports per XLPORT block


def build() -> str:
    hdr = (ROOT / "regdb/hr2-regs.h").read_text().splitlines()
    tsv = {}
    for ln in (ROOT / "regdb/hr2_regs.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        tsv[f[1]] = [x.split(":")[0] for x in f[16].split(",") if x]
    o = ["/* Generated by scripts/gen_bcm_hr2_sdk_data.py from regdb/hr2-regs.h and hwdb/board/ports.toml, do not edit. */",
         "#ifndef BCM_CMIC_HR2_SDK_DATA_H", "#define BCM_CMIC_HR2_SDK_DATA_H", "", "#include <linux/bits.h>", ""]
    for r in REGS:
        want = [f"HR2_{r}_OFFS", f"HR2_{r}_NUMELS"] + [f"HR2_{r}_{f}_MASK" for f in sorted(tsv[r])]
        found = {}
        for ln in hdr:
            m = re.match(r"#define (\w+) ", ln)
            if m and m.group(1) in want:
                found[m.group(1)] = ln
        if f"HR2_{r}_OFFS" not in found:
            sys.exit(f"{r}: not in regdb/hr2-regs.h")
        o += [found[w] for w in want if w in found]
    for m in MEMS:
        n = 0
        for ln in hdr:
            if re.match(rf"#define HR2_MEM_{m}_(BASE|INDEX_MAX) ", ln):
                o.append(ln)
                n += 1
        if n != 2:
            sys.exit(f"{m}: memory macros missing in regdb/hr2-regs.h")
    defs = {}
    for ln in hdr:
        m = re.match(r"#define (\w+) ", ln)
        if m:
            defs[m.group(1)] = ln
    mflds = {}
    for ln in (ROOT / "regdb/hr2_mems.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        mflds[f[1]] = [x.split(":")[0] for x in f[16].split(",") if x]
    for m in MEM_FIELDS:
        want = [f"HR2_MEM_{m}_{k}" for k in ("BASE", "INDEX_MAX", "BYTES")]
        want += [f"HR2_MEM_{m}_{f}_{k}" for f in sorted(mflds[m]) for k in ("BP", "LEN")]
        got = [defs[w] for w in want if w in defs]
        if len(got) < 2:
            sys.exit(f"{m}: memory macros missing in regdb/hr2-regs.h")
        o += got
    off = {}
    for ln in (ROOT / "regdb/hr2_regs.tsv").read_text().splitlines()[1:]:
        f = ln.split("\t")
        off.setdefault(f[1], int(f[7], 16))
    for names, nm_base in ((CTR_IPIPE, "RDISC"), (CTR_EPIPE, "TDBGC0")):
        for i, n in enumerate(names):
            if off[n] != off[nm_base] + 0x100 * i:
                sys.exit(f"counter {n}: not at {nm_base} + 0x100 * {i}")
    if off[CTR_GPORT_LAST] != off["GRFCS"] + 0x100 * 63:
        sys.exit(f"{CTR_GPORT_LAST}: GPORT counters are not 64 consecutive registers")
    o += ["", "/* B5 counter blocks: register = HR2_<base>_OFFS + 0x100 * index (+ port; GPORT: + lane) */",
          "#define BCM_HR2_CTR_IPIPE_N\t%d" % len(CTR_IPIPE), "#define BCM_HR2_CTR_XE_FIRST\t%d" % CTR_XE_FIRST,
          "#define BCM_HR2_CTR_XE_N\t%d" % CTR_XE_N, "#define BCM_HR2_CTR_EPIPE_N\t%d" % len(CTR_EPIPE), "#define BCM_HR2_CTR_GPORT_N\t64"]
    # per-port phys -> logical; entries not in ports.toml stay -1
    p2l = [-1] * NPHYS
    p2l[0] = 0
    hg = 0
    ge = []
    gt1g = False
    for p in hwdb.lite().ports:
        if p["unit"] == 0:
            if p2l[p["phys"]] != -1:
                sys.exit(f"phys {p['phys']} used twice in ports.toml unit 0")
            p2l[p["phys"]] = p["logical"]
            if p["phy"] == "higig":
                hg |= 1 << p["logical"]
            if p["phys"] >= XL_PHYS0:
                gt1g |= p["phy"] == "higig" or p.get("speed_cap", 10000) > 1000   # SDK port_speed_max > 1000
            else:
                m = re.fullmatch(r"QSGMII(\d) lane (\d)", p["lane"])
                if not m:
                    sys.exit(f"port {p['logical']}: lane '{p['lane']}' is not 'QSGMII<n> lane <m>'")
                ge.append((p["logical"], GPORT_BLK0 + int(m.group(1)), int(m.group(2))))
    ge.sort()
    o += ["", "/* GE ports of unit 0: { logical, S-channel block (GPORT0 = %d), lane } from ports.toml 'QSGMII<n> lane <m>' */" % GPORT_BLK0,
          "#define BCM_HR2_U0_GE_N\t%d" % len(ge), "#define BCM_HR2_U0_GE { \\"]
    o += [f"\t{{ {a}, {b}, {c} }}," + " \\" for a, b, c in ge]
    o += ["}", "", "/* TSC (XLPORT) physical ports start here, 4 per block (block %d + n) */" % XLPORT_BLK0,
          "#define BCM_HR2_U0_XL_PHYS0\t%d" % XL_PHYS0, "#define BCM_HR2_U0_XL_NBLK\t%d" % ((max(i for i, x in enumerate(p2l) if x != -1) - XL_PHYS0) // 4 + 1),
          "/* any TSC port above 1G (SDK port_speed_max > 1000: HiGig, or xe without speed_cap) */",
          "#define BCM_HR2_U0_TSC_GT1G\t%d" % gt1g]
    o += ["", "/* logical ports in HiGig mode (ports.toml phy = higig) */", "#define BCM_HR2_U0_HG_PBMP\t0x%08x" % hg,
          "", "/* phys -> logical, unit 0 (OpenBCM p2l_mapping_24_2_2); index = physical port, -1 = unused */",
          "#define BCM_HR2_U0_P2L_N\t%d" % NPHYS,
          "#define BCM_HR2_U0_P2L { \\"]
    for i in range(0, NPHYS, 8):
        o.append("\t" + ", ".join(str(x) for x in p2l[i:i + 8]) + ("," if i + 8 < NPHYS else "") + " \\")
    o += ["}", "", "#endif", ""]
    return "\n".join(o)


def main() -> int:
    text = build()
    LOG.parent.mkdir(parents=True, exist_ok=True)
    if "--check" in sys.argv:
        ok = OUT.exists() and OUT.read_text() == text
        print("ok" if ok else "STALE: " + str(OUT))
        return 0 if ok else 1
    OUT.write_text(text)
    msg = f"wrote {OUT}: {len(REGS)} regs, {len(MEMS)} mems, {text.count(chr(10))} lines"
    LOG.write_text(msg + "\n")
    print(msg)
    return 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
