# TCAM SER engine (#224)

Stock enables the SER (soft-error) engine for 7 IPIPE TCAM ranges at init. We replay that sequence behind a module parameter and poll its error ring, detect-only. Stock side: `docs/sdk-runtime-map.md` ("How stock enables parity on HR2", item 3).

## Files

- `scripts/gen_ser_tcam.py` -> `kernel/us48-cmic/us48_cmic_ser_tcam_data.h`: range table + result layout for the error decoder (from `tmp/bde_stock_init.log`; fails unless u0 and u1 traces match).
- Setup = `bcm_hr2_ser_init` (`common/bcm-cmic/bcm_hr2_sdk_init.c`, SDK `soc_generic_ser_init`, tables from the SDK arrays, `docs/sdk-init-map.md` row A6); oracle-equal to the stock SER ops.
- `kernel/us48-cmic/us48_cmic_ser_tcam.c`: setup + poll. Hooks: `us48_ser_tcam_cold` (end of `us48_chip_cold_init`), `us48_ser_tcam_start/stop` (probe tail / `us48_remove_common`).

## Module parameters (us48_cmic.ko)

- `ser_tcam` (default 0): 1 = replay the stock setup at cold init (both units) and poll.
- `ser_tcam_poll_ms` (default 1000, clamp 100..60000): poll period; error latency is not critical, cost is two S-channel register reads.
- `ser_tcam_ack` (default 0): 1 = write 0 to `SER_ERROR_0/1` after a decoded result. Not in the stock trace (unsourced).
- `ser_tcam_stats` (read-only): per unit total / 1-bit / other / missed, then per range 0..6 + out-of-table.

## Sequence (stock order, trace T phase A6, 72 list entries per unit, SER_MEMORY folded into runs)

- Per range n (0..6): `SER_RANGE_n_START`, `_END`, `_ADDR_MASK` (0xffffffff), `_RESULT` (START_ADDR; read as the range's SER_MEMORY slot base [I]), `_PROT_WORD_0..3`, `_CONFIG`; SER_MEMORY zero writes interleaved (392 entries x 2 words in total, index 0..0x187).
- Then `SER_RING_ERR_CTRL`=0xf, `SER_RANGE_ENABLE`=0x7f, `SER_CONFIG_REG`=1 (CORRECT_1B; INT_ENABLE stays 0).
- Run at the end of cold init, before any TCAM entry is written (stock order: SER before CPU_COS_MAP / FP). Enabling later could flag entries whose protection words were never written.
- Range -> table by hwdb address match of START: 0 L2_USER_ENTRY (128), 1 FP_GLOBAL_MASK_TCAM (2048), 2 VLAN_SUBNET (256), 3 VLAN_SUBNET_ONLY (256), 4 L3_DEFIP (first 64), 5 CPU_COS_MAP (128), 6 FP_TCAM (2048, no PROT_MODE).

## Error path

- Poll `SER_ERROR_0` / `SER_ERROR_1` `*_VAL`; read `SER_RESULT_0` / `SER_RESULT_1` (SER block memories 0x0 / 0x40000, 56 bit): `RANGE`, `SBUS_ADDR`, `BLOCK_ID`, `ACC_TYPE`, `FAIL_TYPE`, `SER_FAIL_1B`, `ECC_CORRECTED`.
- Entry = `SBUS_ADDR - range START`; per-range counter; `dev_warn_ratelimited` line; `SER_MISSED_EVENT` logged on change.
- Without `ser_tcam_ack` a result identical to the previous one is not counted again.
- No corrective writes to any table. `ser_tcam=0` logs once at probe if `SER_RANGE_ENABLE` is non-zero (engine left on).

## Sourced vs not

- Sourced (stock trace + hwdb): every register address and value in the sequence, range ranges, result field layout, `SER_ERROR_*` bit positions.
- Not sourced [I]: that `SER_ERROR_n_VAL` marks a valid latched `SER_RESULT_n` and that writing 0 clears it; no SER interrupt is used (`INT_ENABLE` stays 0, as stock); `SER_RESULT_*` read as 2 words; `FAIL_TYPE`=0 meaning 1-bit.
- SDK `src/soc/common/ser.c` (`soc_generic_ser_process_error`) not read.

## Board plan (module reload only)

- Admin down the loop-cable ports ge16 / ge17 / ge40 / ge41 first; never rebuild br0 with them up.
- Copy `us48_cmic.ko`, reload with `ser_tcam=1` (cold init runs on every load). Check: dmesg "SER TCAM engine on" per unit, no "setup failed", `cat /sys/module/us48_cmic/parameters/ser_tcam_stats` zero after 60 s idle, BPDU trap and CPU_COS_MAP still work (one STP / LLDP frame to CPU), scoped board test only.
- Risk of a bad setup: false errors, or the engine altering TCAM protection bits so entries fail (CPU_COS_MAP, `L2_USER_ENTRY` BPDU trap stop matching). Detect by CPU-bound frames missing after load.
- Rollback: reload with `ser_tcam=0` (cold init resets the chip); `ser_tcam=0` warns if `SER_RANGE_ENABLE` is still non-zero.
- Then try `ser_tcam_ack=1` once, after a first clean run.
