# SDK init map: stock phases A1..C2 -> OpenBCM 6.5.16 functions (#233)

- SDK copies: `tmp/openbcm/` (fetched from `sdk-6.5.16/src/...`, gitignored): `drv.c` = `soc/esw/drv.c`, `drv_common.c` = `soc/common/drv.c`, `hurricane2.c`, `init.c` = `bcm/esw/init.c`, `port.c` = `bcm/esw/port.c`, `cosq.c`, `hurricane_cosq.c` = `bcm/esw/hurricane/cosq.c`, `firebolt_cosq.c`, `hu2_cosq.c`.
- Phases: `docs/init-phases-u0.md` (ordinals from `tmp/bde_stock_init.log`). Oracle phase tags (`scripts/init_oracle.py`) use the same markers on `tmp/schan_stock_init.log`; a key is tagged with the phase of its LAST write.
- Tags: [V] value-checked against the stock trace, [unverified] inferred from code layout or names only.
- Board: unit 0 = BCM53344 (docs/a2.md), unit 1 = BCM53346. Stock unit 0 matches `hu2_config_id` 1/10/11 (cascade, see A9). `dev_id` constants (`BCM53344_DEVICE_ID`) come from `soc_cm_get_id`, header not fetched [unverified].

## Call chain

| step | function | file:line |
|---|---|---|
| entry | `soc_reset_init` -> `soc_do_init(unit, TRUE)`; `soc_init` -> `soc_do_init(unit, FALSE)` | `soc/common/drv.c:332`, `:213`; `soc/esw/drv.c:9047` |
| hard reset | `soc_reset` -> `soc_reset_bcm56150_a0` (HR2 branch) | `soc/esw/drv.c:18588`, `:18968`, `:14431` |
| XLPORT/TSC reset | `soc_reset` -> `soc_hurricane2_tsc_reset` | `drv.c:19393`, `hurricane2.c:3175` |
| misc init | `soc_misc_init` -> `SOC_FUNCTIONS->soc_misc_init` = `soc_hurricane2_misc_init`, then `soc_esw_portctrl_init` | `soc/common/drv.c:136`; `hurricane2.c:43` (driver table), `:3990`; `portctrl.c:3011` |
| MMU init | `soc_mmu_init` -> `soc_hurricane2_mmu_init` (calls `_soc_hu2_tdm_init` first) | `drv.c:582`; `hurricane2.c:3461`, `:3478` |
| port/vlan/cosq/... modules | `bcm_init` -> `_bcm_esw_init` -> `_bcm_modules_init` | `bcm/esw/init.c:1335`, `:818` |
- Who calls `soc_misc_init` / `soc_mmu_init` after `soc_do_init`: application layer (diag/sysconf), not in the files read [unverified]. `soc_do_init` itself says "soc_misc_init() and soc_mmu_init() are used for further init" (`drv.c:10868`).
- `mmu_config.c` (`soc_mmu_cfg_*`, generic property-driven MMU config) is NOT referenced by `hurricane2.c`: HR2 does not use it.
- `_bcm_modules_init` order (init.c): port 913, stg 919, l2 929, vlan 931, trunk 935, cosq 941, mcast 944, linkscan 945, stat 966, stk 969, rate 970, field 1001, mirror 1019, rx 1026, l3 1035, ipmc 1045.

## Board inputs the SDK code depends on

| input | where read | board value / source |
|---|---|---|
| `dev_id` | `soc_cm_get_id`; switches at `hurricane2.c:2720` (port map), `:3330` (TDM), `:4061`, `:4221`, `:4287` (misc), `drv.c:14936` (PLL tweak) | 53344 (u0), 53346 (u1) |
| `bcm5615x_config` (`hu2_config_id`) | `spn_BCM5615X_CONFIG`, `hurricane2.c:2719`, `:3323`, `:4021` | stock u0 = cascade family (1/10/11) [V via A9 TDM]; exact id unknown |
| `serdes_qsgmii_sgmii_override` | `hurricane2.c:2719`+ | 0 assumed (24 GE ports kept) [unverified] |
| `portmap_<n>` overrides | `hurricane2.c:2990-3030` (custom p2l / speed) | none assumed [unverified] |
| `core_clock_speed` | `hurricane2.c:4067-4082` | native; core PLL to 135 MHz if any TSC port > 1G (`:4107`) [unverified which branch ran] |
| `ptp_ts_pll_fref`, `ptp_bs_fref` | `drv.c:14504`, `:14698` | 0 = internal ref (stock trace values match the 25 MHz row) [V: A1 TS PLL regs] |
| `xgxs_lcpll_xtal_refclk` | `drv.c:14491` | 0 assumed |
| `mmu_xq_aging.cos<n>` | `hurricane2.c:3753-3773` | unset: aging off [V: PKTAGINGTIMER/LIMIT = 0] |
| `parity_enable` | `hurricane2.c:4032` | repo default off (#219/#224); stock on |
| `port_p2l_mapping`, `port_speed_max[]`, `PBMP_*` | built by `soc_hu2_get_port_mapping` (`:2135`) from the table picked by dev_id + config id | see A5 |
| `NUM_COS`, `numq` | `NUM_COS(unit)` (mmu_init), `numq` arg of `bcm_hu_cosq_config_set` | 8 / stock value unknown (B4/B6) |
| MMU geometry | consts `hurricane2.c:2019-2060`: 1.5 MiB buffer, 128 B cell -> 12288 cells, 29 ports, per-cos min 12 cells / 8 XQ, 1536 XQ per port, max pkt 9728 | fixed by chip |

## Phase map

| phase | ops | SDK function(s), file:line | depends on | status / unclear |
|---|---|---|---|---|
| A1 TOP/PLL/soft reset | 38 | `soc_reset_bcm56150_a0` `drv.c:14431`: ring map `:14478-14481`, refclk `:14488-14498`, TS PLL `:14504-14562`, BS PLL `:14688-14798`, block resets `:14872-14925`, PVTMON `:14914-14933`, CML/PLL-override per dev_id `:14936-14982` | dev_id, PLL ref props, `ts_pll[]`/`bs_pll[]` tables (`:14439-14459`) | [V] TS PLL ctrl_0/2/3/4 = 25 MHz row (ndiv 160, mdiv 8). Mostly read-modify-write: needs register reset defaults on reads (oracle mock returns 0 today). Stock sleeps 10 ms between reset steps (SDK `sal_usleep(to_usec)`) |
| A2 XLPORT XGXS + MAC reset | 16 | `soc_hurricane2_tsc_reset` `hurricane2.c:3175` -> `soc_tsc_xgxs_reset(unit, port, 0)` (not read; 6 writes per XLPORT) and `XLPORT_MAC_CONTROL.XMAC0_RESET` pulse `:3188-3193` | XLPORT block list | `soc_tsc_xgxs_reset` file not fetched [unverified]; blk 5/6 writes are dropped by the current replay filter |
| A3 IPIPE/EPIPE table reset | 46 | `soc_hurricane2_pipe_mem_clear` `hurricane2.c:1840`: ING/EGR_HW_RESET_CONTROL RESET_ALL+VALID+COUNT (0x8000 / 0x4000) `:1867-1880`, DONE poll `:1891-1916`, then `soc_mem_clear` of CAM list `:1848-1861`, `:1926-1939` | none | [V] RESET_ALL counts 0x38000/0x34000 in doc. Poll limit SDK 50 ms (`:1886`), repo uses 5 ms per range |
| A4 MMU IPMC table init | 1280 | `pipe_mem_clear` `:1942-1949` `soc_mem_clear(MMU_IPMC_VLAN_TBL, GROUP_TBL0, GROUP_TBL1)` | mem sizes | Tables are all-zero writes; final-state tag is B6 (rewritten); oracle sees A4 as empty |
| A5 port maps, MIB reset | 97 | **C code: `bcm_hr2_port_maps` (`common/bcm-cmic/bcm_hr2_sdk_init.c`) = `soc_hu2_init_port_mapping` `:2065`** [V]. p2l = `BCM_HR2_U0_P2L` generated from `hwdb/board/ports.toml` unit 0 (= `p2l_mapping_24_2_2`, `:2205`; CPU phys 0); l2p/m2p = inverse (`drv.c:7324`, p2m == p2l). ING mem x34 (`-1` -> 0x1f), EGR reg x30 (`-1` -> 0x3f), MMU reg only for mapped ports. Not in C: `XLPORT_MIB_RESET` (blk 5/6, stays in the dropped-write list) | `hwdb/board/ports.toml`, regdb `PORT_TAB` count (30) | [V] `init_oracle_phase.py`: 93/93 keys equal. Unit 1 mapping not yet checked |
| A6 parity/ECC/SER | 537 | `_soc_hurricane2_parity_enable` `:774`, `_soc_hurricane2_tcam_ser_init` `:927`, tables `_soc_hu2_ip0_parity_info` `:94` etc. | `parity_enable`, feature `field_multi_stage` (`:4033`) | Repo: default off. 392 `SER_MEMORY` ops are per-range SER setup, source function not located [unverified] |
| A7 TOP misc, core PLL, GPORT EEE | 315 | **C code: `bcm_hr2_core_misc` (`bcm_hr2_sdk_init.c`) = `soc_hurricane2_misc_init` core PLL `:4060-4129`, EEE timer pulse `:4131-4146`, METERING_CLK_EN `:4148`, SDK-60041 WAR `:4162-4175`** [V]. Core clock branch = `tsc_gt1g` (HiGig 28/29 from `ports.toml`): CH0_MDIV 25, LOAD_EN_CH0/1, pulse 0x86. EEE loops per GPORT block x GE port (block/lane from `ports.toml` `QSGMII<n> lane <m>`), UMAC regs at lane address | `ports.toml`, regdb reset values (GE_EEE_CONFIG 0x2f9, MISCCONFIG 0x1d41, UMAC_EEE_REF_COUNT 0x7d), `scripts/init_oracle_preload.txt` (CORE_PLL_CTRL4) | [V] `init_oracle_phase.py`: replay-equivalent 107/107 ops, `--full` (blk 2/3/4) 315/315 ops, sequence equal. Deviation from SDK: no `TOP_MISC_CONTROL_1.CMIC_TO_CORE_PLL_LOAD` write (stock trace has none). Production writes GPORT0 only (`cfg.blks`) = what the replay kept |
| A8 port enable, pipe config | 193 | **C code: `bcm_hr2_port_enable` = `misc_init` `:4177-4465`**: dual hash `:4178-4189`, EGR_ENABLE per port at `l2p[port]` `:4194-4199`, EPC_LINK_BMAP_64 `:4201-4204` (`cfg.epc_link`, off), GPORT_CONFIG `:4207-4256`, `:4400-4415` (once per block run, then per port), XLPORT HIGIG_MODE `:4258-4266`, XLPORT SOFT_RESET/MODE/ENABLE per block `:4268-4356` (DUAL for config 1/10 on blocks whose first port != 26), ING_CONFIG_64 (64-bit RMW) `:4358-4373`, EGR_CONFIG_1 `:4375`, EGR_VLAN_CONTROL_1 `:4421-4429`, higig2 mcast `:4433` (= `soc_hbx_higig2_mcast_sizes_set`, `bradley.c:3149`), SW2_FP_DST_ACTION_CONTROL `:4442`, EGR_PORT/IEGR_PORT `:4451-4458`, LED chain raw writes `:3909`, power optimise `:3950` (XLPORT power-down only for blocks in `cfg.blks`: reads ENABLE_REG back) [V]. Not in C (CMIC MMIO, not S-channel): MDIO rate divisors `:4383-4398` (`bcm_hr2_cmic_setup`), LEDUP remap/data RAM/CTRL `:3861` | port bitmaps from p2l, XLPORT mode by dev_id + config id, regdb reset values, `scripts/init_oracle_preload.txt` (TOP_CLOCKING_ENFORCE_PSG) | [V] `init_oracle_phase.py`: replay-equivalent 144/144 ops, `--full` 193/193 ops, sequence equal. Constants taken from the stock values (SDK headers not read): `FB_HASH_CRC32_LOWER` 2, XLPORT mode QUAD 0 / DUAL 3, multicast range 4096. Production = GPORT0 + TOP/IPIPE/EPIPE only (`cfg.blks`); GPORT1/2 + XLPORT writes stay in the dropped-write groups, EPC_LINK stays with the driver |
| A9 TDM | 154 | **C code: `bcm_hr2_tdm_init` = `_soc_hu2_tdm_init` `:3200` (arrays `:3204-3313`, BCM53344 + config 1/10/11 -> `hu2_tdm_cascade[75]` `:3363-3369`, writes `:3432-3456`) + `soc_hurricane2_mmu_init` head `:3478-3501`** (CFAPCONFIG pool size, only written when different; MISCCONFIG SKIDMARKER 3; IP_TO_CMICM_CREDIT_TRANSFER) | dev_id, config id, `p2l` | [V] `init_oracle_phase.py`: 154/154 ops, sequence equal (both modes). IARB entry = physical port, MMU_ARB entry = p2l[phys] (63 if none), WRAP_EN on the last slot; no deviation from the SDK |
| A10 MMU thresholds | 1435 | **C code: `bcm_hr2_mmu_init` (same file) = `soc_hurricane2_mmu_init` `:3461` from the per-port loop on** (dev_id != 56147 branch `:3515-3640`, TOTALDYN `:3719-3727`, aging `:3753-3828`, CAM TM `:3832-3847`, MMUPORTENABLE `:3852-3855`). Cell/XQ constants as `:2019-2060`; skid read back from MISCCONFIG; per port x cos loops over PBMP_ALL (CPU + p2l ports, 29). CFAPCONFIG / MISCCONFIG skid / IP_TO_CMICM credit (`:3480-3501`) are earlier phases, still replayed | cell/XQ constants, p2l, `BCM_HR2_U0_HG_PBMP` (ports.toml phy = higig) | [V] `init_oracle_phase.py`: 1435/1435 keys equal (incl. keys B4/B6 rewrite later). Deviations from SDK 6.5.16 (stock values, no SDK source): E2EFC_CNT_SET/RESET limits written for every port (non-HG set 12/80 = IBP pair, reset 9/60; HG set/reset/disc = 1456/9504, SDK has this only in the 56147 branch with 33/36, 24/26), E2EFC_HG_MIN_TX_TIMER = 20 (SDK 1), IE2E_CONTROL.IBP_ENABLE on HG ports. `mmu_xq_aging` property: struct field, unset = off (non-zero path unverified) |
| A11 IPIPE/EPIPE defaults | 4861 | `bcm_esw_port_init` `port.c:13185`: `_bcm_port_software_init` `:13215`, VLAN action profiles `:13416`, per-port `mbcm_port_cfg_init` `:13564` (PORT_TAB/LPORT_TAB), `soc_mem_clear(MAC_BLOCK)` `:13593`; EGR_VLAN_CONTROL_1 `:13306-13311` | port list, `port_cfg_init` per chip (`bcm/esw/hurricane2/port.c`, not read) | [unverified] mapping by names (EGR_PRI_CNG_MAP x696, LPORT_TAB, VLAN tag action profiles); EGR_VLAN_CONTROL_1 is written both here and in A8 |
| B1 port MAC init | 1353 | `bcm_esw_port_probe` `port.c:13618` -> portctrl/portmod: `soc_esw_portctrl_init` `portctrl.c:3011`, `soc_esw_portctrl_port_fc_config_init` `:3684`, UNIMAC `unimac.c`, PHY/MIIM untraced | port speeds, MAC config | [unverified] PAUSE_CONTROL/PAUSE_QUANT/FLUSH_CONTROL/TX_IPG per GE port, XLMAC_* per XLPORT |
| B2 SYSTEM_CONFIG_TABLE, VLAN_CTRL | 4353 | per-port system config: `mbcm_port_cfg_init` / `bcm_esw_vlan_init` (`init.c:931`) [unverified] | VLAN defaults | 4096 uniform entries: loop, trivially generated |
| B3 VLAN/STG/trunk defaults | 4491 | `bcm_esw_stg_init` `init.c:919`, `bcm_esw_vlan_init` `:931`, `bcm_esw_trunk_init` `:935`; L2 age timer `soc_hurricane2_age_timer_set` `hurricane2.c:4576` | defaults | [unverified]. SOURCE_TRUNK_MAP_TABLE x4096 zero (filtered as zero table by the replay) |
| B4 MMU bucket / COS arb | 2425 | `bcm_esw_cosq_init` `cosq.c:305` -> `bcm_hu_cosq_init` `hurricane_cosq.c:398` -> `bcm_hu_cosq_config_set` `:1428` -> `_bcm_hu_cosq_config_set` `:2666`: derives TOTALDYN, DYNCELLLIMIT (6040/6016), LWMCOSCELL, CNGCOSPKTLIMIT0/1 per port x cos, IBP limits from `numq` and MMU properties | `numq`, `mmu_*` properties (`spn_MMU_FLOW_PERCENT` ...), `ncells = MMU_CBPDATA0 index count` | **This is the stock rewrite of A10 (#231).** [V] LWMCOSCELLSET 12 / reset 9 (= 75%) in stock final. Stock final TOTALDYNCELLSETLIMIT 0x242f = 9263 does not match 12288 - 12*numq*30 for numq 8; inputs (ncells, nports, mmu_static_*) unresolved [unverified]. Scheduler/bucket regs (MINBUCKETCONFIG, WRRWEIGHT, XQCOSARBSEL) come from the same module |
| B5 CPU_COS_MAP, debug counters | 3834 | `bcm_hu_cosq_config_set` (CPU_COS_MAP, PORT_COS_MAP), `bcm_esw_stat_init` `init.c:966` (RDBGC/TDBGC selects), `bcm_esw_rx_init` `:1026` | cosq map | [unverified] |
| B6 storm control, mirror, L3, IPMC | 8757 | `_bcm_esw_rate_init` `rate.c:1332`, `bcm_esw_mirror_init` `init.c:1019`, `bcm_esw_l3_init` `:1035`, `bcm_esw_ipmc_init` `:1045`, `bcm_esw_field_init` `:1001` | l3/ipmc enabled in stock | [unverified]. Includes the late MMU rewrite (TOTALDYNCELLSET, IBPCELLSET per port at trace ordinals 23016-23890) |
| C1 run-time XLMAC/E2EFC/MODPORT | 467 | not SDK init: stock application config (HiGig2 stack port, E2EFC `IE2E_CONTROL`, `MODPORT_MAP_SEL`, `SRC_MODID_BLOCK`) | modids, stack ports | #231 profile table; candidates `bcm_esw_stk_*`, `bcm_esw_port_*` calls [unverified] |
| C2 run-time FP/VLAN/L2/DOS/DSCP | 30855 | not SDK init: application (FASTPATH switchdrvr) API calls | app config | Out of scope for the init replacement; only the 69 "differs" keys of the oracle (PORT_TAB, FP_PORT_FIELD_SEL, ...) reach the replay as runtime churn |

## Oracle result on the current replay (2026-12-13)

- Replay list: 25,098 entries originally, 23,563 with A5/A10 as C, 23,156 with A5/A7/A8/A9/A10 as C; five hooks `0xfd000000..4` (`gen_bcm_hr2_init.py --skip-phases`, default A5,A7,A8,A9,A10).
- Result below is with those five phases as C: unchanged counts, 0 unexplained, 24,503 ops as before.

- `python3 scripts/init_oracle.py diff --explain-filter`: 23,044 stock keys, ours 13,291 keys, 13,220 identical, 71 differ, 9,753 only in stock, 0 only in ours, 0 unexplained, ours == filtered-stock model on all 13,291 keys.
- Explained by `scripts/gen_bcm_hr2_init.py` filters: all-zero tables 4,898 (+2 differ), blk 3/4/5/6/19 2,251, late tables 2,603 (+69 differ), EPC_LINK_BMAP_64 1.
- The 8-entry `fin[]` override in `bcm_cmic_hr2_init.c` equals the filtered trace values: no allowlist entries needed.
- Stock A10 vs final: `--phases A10 --upto A11` shows 1133 keys that the later MMU rewrite changes (the keys A10 sets and B4/B6 overwrite).

- `scripts/init_oracle_phase.py [--full] [A5,A7,A8,A9,A10]`: each hook alone vs every stock op of the phase: key values and the op sequence (kind, block, address, data). Replay-equivalent config: A5 93/93, A7 107/107, A8 144/144, A9 154/154, A10 1435/1435 ops, sequences equal. `--full` (all GPORT/XLPORT blocks, EPC_LINK): A7 315/315, A8 193/193, A9 154/154 ops, sequences equal.

## Oracle limits

- Mock reads: preload > last written value > regdb reset value (`rst_lo`/`rst_hi` of gen and per-port registers, ports 0..63, arrays x 0x100; `init_oracle.py reset_lines`) > 0. A5/A10 results are unchanged by the reset tier.
- Two registers where the regdb reset value is unusable (0) are preloaded in `scripts/init_oracle_preload.txt`: `TOP_CORE_PLL_CTRL4` (stock post-value, only CH0_MDIV is changed) and `TOP_CLOCKING_ENFORCE_PSG` (0x0fffffff). The untouched bits of both are the stock post-value by construction: the real chip pre-state is checked on the board, not here.
- Reads whose result steers a branch are modelled by the same tiers: XLPORT power-down (ENABLE_REG read), CFAPCONFIG compare. The oracle does not model PLL lock, DONE polls beyond the two preset bits, or CMIC MMIO state.
- Phase tag = phase of the last stock write: A3/A4 (zero table writes) show as empty; use `--upto` for state-at-phase-end.
- 11+ MMU registers in A10 (`blk12 0x4900..0x4e00`) have no regdb name; compared by address.

## The 5 phases where replay and SDK code differ most in structure

| rank | phase | replay today | SDK structure | why it differs most |
|---|---|---|---|---|
| 1 | A10 + B4/B6 MMU | ~1,435 + ~2,400 constants, plus 29-port x 8-cos stock-final values | per port x cos loops, constants from cell/XQ geometry (`:2019-2060`), then `_bcm_hu_cosq_config_set` rewrites from `numq` + MMU properties | derived values; stock final != SDK mmu_init (#231); two functions own one register set |
| 2 | A9 TDM | 150 table words | table selected by dev_id + config id, MMU_ARB entry = p2l lookup, wrap fields | structure is data-driven from the port map; wrong p2l silently breaks arbitration |
| 3 | A5 port maps | 97 constants | three tables from `p2l`/`l2p`/`m2p`; `p2l` picked per dev_id/config with `portmap_*` override | the port map is the input of A8, A9, A10; everything per-port hangs off it |
| 4 | A7 + A8 per-port/per-block loops (now C) | ~500 ops | EEE x24 ports, GPORT_CONFIG per GPORT block (dedupe by address), XLPORT mode/enable per block by lane count (config 1/10), EGR_ENABLE/IEGR_PORT per port | many loops with conditional skips; the replay keeps only CPU + front 1 (cat 4/16) |
| 5 | A6 parity/SER | 537 ops, repo default off | per-mem table arrays (`_soc_hu2_*_parity_info`), SER range setup | big structured tables; low value (off by default), last |

Recommended order: A5 -> A9 -> A10 (+ the B4/B6 rewrite via `_bcm_hu_cosq_config_set`) -> A7/A8 -> A6. Reason: A5 produces the port map every later phase indexes; A9 and A10 then verify exactly against stock (A10 values already match the formulas); A7/A8 need the config-id decision (DUAL lane modes); A6 stays off. Table-loop phases B2/B3 (4,096-entry uniform tables) shrink the replay list cheaply and can go in any order.
