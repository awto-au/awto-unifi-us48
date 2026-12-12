# hwdb: single source of truth for hardware facts (#72)

- Facts live in `hwdb/*.toml`; code, headers, Ghidra scripts and doc tables are generated from them.
- Loader: `scripts/hwdb.py` (stdlib `tomllib`). The SDK regdb (`regdb/hr2_*.tsv`) is merged in as a bulk source, never converted.
- Step 1 of #72 only: schema, loader, generators, lint, first content. Script/C migration follows in small commits.

## Layout
- `hwdb/soc/*.toml`: spaces, regions, blocks, registers (memmap, clocks, periph, a9, paxb, cmic).
- `hwdb/board/ports.toml`: front-panel port map (52 front + internal HiGig 28/29 on both chips).
- `hwdb/board/vlan.toml`: driver VID plan consts (`VID_RSVD_MIN/MAX`, `VID_SLOT_BASE`, `VID_PRIVATE_BASE`; docs/switchdev.md).
- `hwdb/fw/<binary>.toml`: vendor-binary functions (`uboot1`). Restricted TOML subset, see Ghidra round-trip.
- `hwdb/gen/`: generated, committed: `us48_hwdb.h`, `hwdb.rs`, `ghidra_import_hwdb.py`, `ghidra_export_hwdb.py`, `us48_unit1_regmap.h`, `us48_ports.h`.
- `docs/hwdb-map.md`: generated tables. `docs/port-map.md`: port table between markers is generated.

## Schema
- Provenance on every fact: `src` (doc section / datasheet page / disassembly PC / SDK file:line / live read + date) and `conf` = `"C"` (confirmed) or `"I"` (inferred). Docs disagree: `conf = "I"` plus `note`.
- Regs inherit `src`/`conf` from their block unless set. Superseded facts are deleted, not annotated.
- `[space.ID]`: `desc`. Spaces: `axi0` (unit 0 AXI/physical as seen by a1), `axi1` (unit 1 AXI as seen by a2), `bar0u1` (unit 1 BAR0 offsets).
- `[region.NAME]`: `space, base, size?, kind (ram|rom|alias|flash|device|pcie|l2lock|window|hazard), unit?, desc, src, conf, note?`.
- `[block.NAME]`: `space, base, size?, unit?, desc, src, conf, like?, note?`. `like = "other"` copies its registers (second instance).
- `[block.NAME.reg.REG]`: `offset` (from block base), `width=32, access=rw, reset?, count=1, stride=width/8, desc, src?, conf?, note?, sdk?`.
  - `fields = ["NAME hi:lo desc", "NAME bit desc"]`, or `[block.N.reg.R.field.F]` with `bits`, `desc`, `enum = {0 = "x"}`.
  - `sdk = "SDK_REG_NAME"`: `check` fails if hwdb address differs from the regdb address (cross-check against the bulk source).
- `[binary.NAME]` (`desc, base, arch`), `[binary.NAME.func.FN]`: `name, addr, size?, role, regs = ["block.REG" | ...], src, conf`; `[[binary.NAME.comment]]`: `addr, kind (eol|pre), text, src, conf`.
- `[[port]]`: `front` (0 = internal), `id, label, unit, logical, phys, phy (gphy|octal|none|higig), phy_bus?, phy_addr?, lane, sdk?, linux?, src, conf`.
  - xe fronts 49-52: `tx_polarity?`, `rx_polarity?` (bool, default false; invert that TSC lane's TX / RX, #78), generated as `.tx_pol` / `.rx_pol` (only when true) in `us48_ports.h`; applied by `us48_tsc_init`.
  - xe fronts: `speed_cap?` (Mb/s, 1000 or 10000; omitted = 10G): cage rated speed, generated as `.max_speed` (only when set) in `us48_ports.h`; 1000 selects the 1000BASE-X path (`us48_cfg_1g`, driver-internals 9.4); `sfp_unit0_10g` overrides it at module load.
  - Cabling (fixed lab facts): `loop_peer?` (front on the other end of a loop cable, reciprocal, checked), `xloop_peer?` (front on the other end of a cross-unit cable; reciprocal, different unit, checked), `role?` (`"management"`, `"unit1_probe"` = unit 1 copper netdev checked next to xe49/xe50 by selftest and `mod_reload.py`); far ends to other units (sw1 ports, protected ports, serial adapters) are in awto-dan `docs/lab/lab.toml`, read through the vendored `scripts/_lab.py` (drift check `scripts/sync_shared.py check`); link state per port stays in `scripts/cabling.json`.
  - Python lookups (`hwdb.lite()`): `netdev(front)`, `port_of(netdev)`, `gport(front)`, `lane(front)`, `pvid(front)`, `loop_pairs()`, `loops()`, `loop_peer`, `xloop()`, `sw1_peer(front)` and `sw1_cages()`/`sw1_ports()` (from lab.toml), `mgmt_front()`, `mgmt_netdev()`, `higig(unit)`, `probe_netdevs(unit)`; `hwdb.mac(front)`. `mac_prefix` (top level of ports.toml) is the one source of the driver MAC rule, generated as `US48_MAC_PREFIX` in `us48_ports.h`.
- SDK merge (loader): `sdk_iproc` (absolute AXI offsets, regtype iprocreg), `sdk_cmic` (offsets from `cmic0`), S-channel regs/memories in `db.sdk_sbus_regs` / `db.sdk_sbus_mems`.

## Use
- Python: `sys.path.insert(0, scripts dir); import hwdb; hwdb.addr("ccu.POLICY_FREQ")`, `hwdb.default().field("ccu.PLLARMA.PDIV").mask`, `.port(front)`, `.find(0xaddr)`.
- CLI: `python3 scripts/hwdb.py check|stats|addr NAME|find 0xADDR`.
- C: `#include "hwdb/gen/us48_hwdb.h"`: `HW_<BLOCK>_BASE`, `HW_<BLOCK>_<REG>` (offset), `..._<FIELD>_SHIFT/_MASK`, `HW_<REGION>_BASE/_SIZE`. Rust: `hwdb/gen/hwdb.rs`, same names.

## Add a fact
1. Edit the TOML (reg in an existing block, or a new block); give `src` and `conf`; add `sdk =` when the regdb has the register.
2. `python3 scripts/hwdb.py check` (schema + sdk cross-check).
3. `python3 scripts/hwdb_gen.py` and commit the TOML plus generated files. `--check` fails on stale output.

## Validation (#86)
- `hwdb/validation/u1.toml`: per regdb register (`[hw.sdk_iproc]`, `[hw.sdk_cmic]`, key = regdb name, `NAME[i]` for arrays): `hw = {seen, reset_ok, ro_ok, date, unit}`. Generated by `scripts/hwdb_probe.py report`; `rw_ok` is not measured yet (read-only phase).
  - `seen`: the read completed. `false` carries `why` (write-only, read side effect, blocked = stalls the bus, abort + DFSR, not read).
  - `reset_ok`: `((cold ^ regdb reset) & rmask) == 0` on the cold power-on state. `ro_ok`: bits outside `rmask` equal the reset (omitted when `rmask` is all ones).
- `hwdb/validation/u1-values.tsv`: cold and warm (after `us48_cmic_xe` unit 1 init) values, `class` = mismatch cause. `hwdb/validation/u1-blocked.toml`: address ranges whose read stalls a2, never read until the cause is removed.
- Loader: `Db.hw`, `Db.hw_of("block.REG")` (hand reg with `sdk =` maps to its regdb record), `Db.blocked`. Coverage table: `docs/hwdb-map.md` (generated).
- Method (unit 1, a2, read-only):
  1. `python3 scripts/hwdb_cold_image.py`: debug image whose rc scripts load only unit 0 cmic + `us48_pci` (no `us48_cmic_xe`, so unit 1 is not initialised).
  2. `python3 scripts/a2_up.py tmp/mainline/us48-mainline-cold.bin` (power cycle, RAM boot), then per pass `python3 scripts/hwdb_probe.py build [--suspect NAME]` + `run cold`. Passes: main, then each suspect range (`SUSPECT` in the script) and `cmic` in its own run: a hang costs one power cycle, the range goes to `u1-blocked.toml`.
  3. `insmod us48_cmic_xe.ko` (+ `us48_pvtmon.ko` for die temps), same passes with `run warm`. `python3 scripts/hwdb_probe.py report`, `python3 scripts/hwdb_gen.py`.
- a2 side: `a2fw/regprobe.c` (MMU off, strongly ordered, own vectors via VBAR): a data abort is flagged by `rp_dabt`, the load is skipped, the record shows `A` + DFSR. Results in trace0 (192 KiB). Word reads only at aligned addresses; byte reads for unaligned offsets and ChipcommonA UARTs.
- Gap probe (phase 2, `scripts/hwdb_gaps.py`, same a2 firmware): unnamed 4-byte words of the named pages of blocks whose IDM `RESET_CONTROL` reads 0, in 256 B windows, nearest to a named register first. `plan` / `step` (exit 3 = a window hung a2, marked blocked, power cycle, `step` again) / `report`.
  - Output: `hwdb/validation/u1-gaps.tsv` (unnamed addresses that answered non-zero: "undocumented"), `u1-gap-windows.tsv` (every window), hung windows as `gap_*` in `u1-blocked.toml`. Coverage table: `docs/hwdb-map.md`.
  - Blocked entries carry `state` = `in reset` (IDM `RESET_CONTROL` = 1) or `hang`.
- Skipped on purpose: write-only (regdb flag 0x20), FIFO pops, semaphores, interrupt-acknowledge, clear-on-read UART status (`SKIP_NAME` in `scripts/hwdb_probe.py`).

## Validation, unit 0 (#86, read-only from a1)
- Files: `hwdb/validation/u0.toml` (`unit = 0`, same fields), `u0-values.tsv` (columns `uboot`, `linux`), `u0-blocked.toml` (`state` = `mapped` | `in reset` | `hang`, optional `phase`), `u0-vs-u1.tsv` (registers that read differently on the two units, `cause` column; `scripts/hwdb_u0_vs_u1.py`).
- `reset_ok` is against the awto-uboot state (uboot-1 + awto-uboot ran before: a1 cannot read a cold chip); the linux state is the second value column.
- uboot state: `python3 scripts/hwdb_probe.py --unit 0 build` then `python3 scripts/hwdb_probe_u0.py run uboot [--suspect NAME]` at the `awto-uboot>` prompt (`dev.py uboot`, or `hwdb_probe_u0.py prompt` = `reset`).
  - Payload `a1fw/regprobe_u0.c` (+ `_asm.S`, `.ld`): TFTP to 0x01000000, `dcache flush` + `icache flush`, `go`. Own vectors (VBAR), data abort flagged and skipped, UART1 stream of 8-hex tokens; a stalled read = output stops (hang bound 1 s).
  - Not `dcache off/on`: `on` rebuilds the page table and drops the uncached DMA regions of the eth driver (TFTP then fails).
- linux state: `python3 scripts/hwdb_probe_u0.py run linux [--suspect NAME]`: `a1fw/regprobe_linux.c` (static musl, `/dev/mem` O_SYNC mmap, SIGBUS = external abort) over ssh.
- Suspect ranges (`SUSPECT`, plus `dmac`) run one per pass; blocked entries with `phase = "uboot"` apply to that state only; `--unblock NAME --only LO HI` tries one blocked range. `--top` logs TOP_SOFT_RESET_REG/_2, TOP_MISC_CONTROL_1, TOP_TS_PLL_STATUS (S-channel) after the TFTP bring-up, before `go`; `--top-only` stops there. Blocked `state = "answered"` = read on unit 0, no longer blocked.

## Validation findings (#86, #91-#97, #101; read-only, 2026-11-16/17)
- Coverage: 6681 register elements per unit; unit 1 cold: 4701 read, 4699 answered, 4285 reset match, 414 mismatch, 2 aborted, 1666 skipped (1550 write-only, 116 side effect), 314 blocked. Unit 0 (awto-uboot state): 4782 read, 3957 match, 823 mismatch. Gap probe unit 1 (warm): 1626 windows, 101713 reads, 85787 answered, 1887 non-zero unnamed, 15926 aborted, 0 hung. Tables: `docs/hwdb-map.md`.
- Reset policy: regdb `rst` is valid only for plain RW config registers on a cold chip. For RO ID/status/ARM-IP registers the measured value is the hwdb reset, per unit and per state (#94, #101). `rw_ok` is not measured.
- Mismatch classes (unit 1 cold, 414): arm-ip/ro-status/idm-ids 175 (#94), nand 139 (#93), ddr-raz 49 (#92), PAXB/IHOST_PROC_CLK/CRU_IHOST written by `us48_pci` / a2 start 23, IDM error-log capture 14, other RW 14 (#95).
- Blocked ranges (`u1-blocked.toml`, `u0-blocked.toml`):
  - PL330 `0x18020000` and AMAC `0x18022000-5fff`: in IDM reset (`*_IDM_RESET_CONTROL` = 1); reads stall. Read `RESET_CONTROL` first. Linux releases PL330 (`us48_idm_reset`); AMAC/GMAC0 stays in reset on this board.
  - CMIC TIMESYNC `0x48010600-0x4801091f`: hangs only while `TOP_SOFT_RESET_REG.TS_RST_L` / `_2.TS_PLL_RST_L` are 0 (chip without init). After init (unit 0 and unit 1) it answers, all = regdb reset; TS PLL locked (`TOP_TS_PLL_STATUS` 0x80000102). No BS/TS PLL write needed (docs/init-phases-u1.md).
  - CMIC COSLC `0x48023000/04`: hangs cold and warm, wedges the unit 1 CMIC AXI slave and then a1 (CMIC users); survives a2 reset, PERST#, a1 restart; only a power cycle clears it (docs/a2-linux.md "Reboot with a2 running", docs/pcie-bringup.md). Never read.
  - `PAXB_0_CFG_DATA` `0x180121fc`: read issues a config TLP; unit 1 PAXB is an endpoint, no completion. Never read on unit 1.
- Access rules: `IPROC_WRAP_GEN_PLL_CTRL4/5` (0x1803fc10/14) abort (DFSR 0x1008) on both units and states. ChipcommonA UART (0x18000300.., 0x18000400..) and GIC priority bytes need byte access (word = alignment/external abort); hwdb `width = 8`, regdb has no width column.
- Unit 1 DDR (`ddr_ctl`/`ddr_phy`/BIST): reads 0, controller unclocked/in reset (`DDR_S1/S2_IDM_RESET_CONTROL` = 1), unused; a2 access to 0x60000000 stalls (docs/sram.md). Unit 0: live trained config (217 regs differ from regdb).
- NAND (0x18026000, not wired): 139 of 229 registers differ from regdb on both units (132 differ between units); `FLASH_CACHE` (0x18026400-0x180267fc) is RAM-like and changes between reads. Strap `DMU_PCU_IPROC_STRAPS_CAPTURED`: unit 1 0x4, unit 0 0x102c. Not a reset-value source; drop from validation.
- Power-on RW values on a cold unit 1 (14 regs, not in regdb): `CMIC_SBUS_RING_MAP_16_23` 0x5004 (= the TOP S-channel precondition of docs/clock-audit.md s3), LEDUP0/1_CTRL 0x6a/0x42, `CMIC_GP_OUT_EN` 1, `CMIC_PIO_IC_{AR,AW}_ARB_MI{2,3}` 3, `CMIC_CMC0..2_FSCHAN_ENABLE_PROGRAMMABLE_OPCODE` 1, `CHIPCOMMONA_GPIOEVENT` 0x140, SMBUS bit-bang control 0x50000000.
- Unit 0 awto-uboot state differs from regdb on 111 RW regs by design (IHOST clock policy/PLLs, PAXB RC windows, QSPI/MSPI, SBUS ring map 0x11122200/0x00430000, SBUS timeout 0x7d0, RATE_ADJUST 0x10028, SP805); `IDM_ERROR_LOG_CONTROL` = 0x33a on 17 unit 0 wrappers (regdb/unit 1 0x40), set before awto-uboot (setter not determined).
- Unit 0 vs unit 1 (1784 of 4699 differ, `u0-vs-u1.tsv`): uninit RAM 1048 (LEDUP data/program RAM, SCHAN message buffers; never a valid reset), ddr 247, arm-ip 218, nand 132, boot-config 109, idm-errlog 21, chip-id 9. Real per-unit differences: `CMIC_DEV_REV_ID` 0x18344 (unit 0) vs 0x18346 (unit 1), `PAXB_0_STRAP_STATUS` 7 vs 6, `DMU_PCU_IPROC_STRAPS_CAPTURED`.
- Undocumented words (unit 1 gap probe, `u1-gaps.tsv`, 1887 non-zero): mostly IDM wrapper layout (+0x400 mirrors IO_CONTROL_DIRECT, +0x700/704 = 0x20, +0xe00, +0xfd0-0xffc PrimeCell ID: PID4 0x04, PID0 0x68/0x69, PID1 0xb3, PID2 0x4b, CID 0x0d 0xf0 0x05 0xb1), LEDUP RAM second half (`0x20c00-0x20ffc`, `0x21c00-0x21ffc`, 514), CMIC `0x22000-0x22ffc` table (739, 32 distinct values ~24x each, unidentified), UART alias windows (CMIC `0x3000/0x4000`, ChipcommonB `0x18037000`), NAND cache `0x18026600-7fc`, PAXB endpoint config mirror `0x18012400-5dc` (0x834614e4 = 14e4:8346), CoreSight ID blocks. Singletons to identify: `0x1800004c` = 2, `0x18000190` = 0x20, `0x18036000` = 0x400, `0x18021e04` = 0x31, CMIC MIIM `0x480112d8` / `0x48011474` = 3.
- Not run: gap probe of unnamed iProc pages, unit 0 gap probe, `rw_ok`, S-channel registers/memories, SDK `soc_info` rev check for the 0x44/0x46 difference.

## Lint
- `python3 scripts/hwdb_lint.py [--by-file] [--all]`: lists hard-coded 0x18/19/1b/1c/48xxxxxx literals that match an hwdb entry (report).
  - Base check (exit 1): literal CMIC/IPROC bases (cmic0, cmic1, cmic1_uboot, iproc_axi) in scripts/ and kernel/ outside `scripts/hwdb_lint_allow.txt`. Scripts use `hwdb.cmic_base(unit, uboot=False)`, C uses `HW_CMIC0_BASE`/`HW_CMIC1_BASE`.
  - Port check (exit 1, same allowlist): quoted loop-cable netdevs, sw1 peers, management netdev and front MACs in `scripts/*.py`.
  - `python3 scripts/hwdb_gen.py cabling` syncs `scripts/cabling.json` `label` from ports.toml and sw1 `far_end` from lab.toml, fails when a loop `far_end` does not name its peer; bench fields are kept.
- Context collisions exist (0x1c000000 is also the L2X S-channel table id).

## Ghidra round-trip (run on uboot-1 and the ubnt app, 2026-11-15, #69)
- Import: run `hwdb/gen/ghidra_import_hwdb.py` in a program: memory blocks for axi0 regions/blocks, labels per register, struct `<block>_regs` for dense blocks, function names + role comments from `hwdb/fw` for the binary matching the program name (or arg 1).
- Export: run `hwdb/gen/ghidra_export_hwdb.py [binary] [repo-root]`: writes non-default function names, sizes, function comments and EOL/PRE comments to `hwdb/fw/<binary>.toml`; keeps `role/regs/src/conf` of known addresses; new functions get `src = "ghidra <program> <date>"`, `conf = "I"`. Source: `scripts/ghidra/hwdb_export.py`.
- Ghidra is a consumer and contributor, not the store.
- Runner: `scripts/ghidra_pyrun.py` (PyGhidra venv `tmp/pgvenv`, setup in its docstring; `python -I`). `analyzeHeadless` has no Jython, `.py` scripts need PyGhidra.
- Flow per binary (project `tmp/ghidra/proj/<name>`, program `<name>.bin`; uboot1 = `full-flash.bin[0:447118]` at 0x1c000000, ubntapp = base 0x67030000):
  1. `analyzeHeadless ... -import` (raw ARM:LE:32:v7 + base), 2. `ghidra_import_hwdb.py`, 3. `scripts/ghidra/find_funcs.py lo hi` (push-prologue scan, `cmp r2` entry fix; auto-analysis misses table-reached functions),
  4. `ExportAll.java` + `scripts/ghidra_func_regs.py <name>` (registers per function), 5. `scripts/ghidra/apply_names.py names.tsv lo hi` (comment `[C|I] role @regs a.B,c.D`), 6. `hwdb_export.py` parses the tag into `role/conf/regs`.
  - `regs` accept `block.REG` or a block name only (`hwdb.py check`).

## Port map
- `hwdb/board/ports.toml` is the source; `scripts/us48_portmap.py [switchdrvr]` verifies the FastPath table (VA 0x1d8ecb4) and the OpenBCM p2l rule against it.
- Regenerate the docs table: `python3 scripts/hwdb_gen.py ports`.
- Driver port tables: `python3 scripts/hwdb_gen.py ports_c` -> `hwdb/gen/us48_ports.h` (`US48_PORTS_UNIT0/1`, `struct port_cfg` initialisers used by `kernel/us48-cmic`).
  - Rows: copper fronts (`phy` gphy|octal) + ports with a `linux` name. Name `ge<front>` for copper, `linux` otherwise.
  - vid: `VID_PRIVATE_BASE` + front (`hwdb/board/vlan.toml`, the driver VID plan). GPORT block = 2 + n of `QSGMII<n>`; lane from `lane`; octal = external MIIM bus.
