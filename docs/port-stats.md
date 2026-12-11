# Port hardware counters (#220)

- Code: `kernel/us48-cmic/us48_cmic_stats.c`; hooks in `us48_cmic_core.c` (ndo_open, ndo_stop, probe, remove, quiesce, `.ndo_get_stats64`); ethtool ops in `us48_cmic_phy.c` (copper), `us48_cmic_phylink.c` (xe).
- Exposed: `ip -s link` / `/proc/net/dev` (stats64), `ethtool -S`, `ethtool -a --include-statistics` (pause stats).
- Closes the gap in `docs/sdk-runtime-map.md` row 9 (stock `soc_counter_thread` / `hapiStatsPollTask`); before, only CPU-ring frames were counted.

## Sources

- Copper: GPORT counter regs, S-channel read (op 0x0b), block `cfg->blk`, address `offset | lane` (same form as the `mib` param).
- xe: XLMAC counter regs, block 5 (XLPORT0), address `offset | TSC lane`.
- Egress drops: MMU block 12, `EGRDROPPKT` = `0x101000 + (cos << 8) + logical port`, COS 0-7 (`egr_drop_cosN`).
- Offsets: `regdb/hr2-regs.h` (`HR2_G*_OFFS`; XLMAC `R*`/`T*` in `regdb/hr2_regs.py`, flags 64BIT|COUNTER). Register tables live in regdb, not hwdb: no hwdb change.
- Reads are 2 words (the validated form of `scripts/egress_counters.py`); only the low 32 bits are used.

## Policy: CPU path vs hardware

- Hardware is the truth for packets, bytes and the error classes: CPU-sent and CPU-received frames also pass the port MAC, so they are in the hardware counts; adding `nd->stats` would double count.
- Added from the CPU path (the MAC never sees them): `rx_dropped` (no skb), `tx_dropped` (TX ring full), `tx_errors` (TX timeout discards).
- Not used when hardware is valid: `nd->stats` rx/tx packets, bytes and `rx_errors` (ring errors are frames the MAC already counted).
- Fallback (no allocation, port never opened): `nd->stats` as before.
- `ethtool -S` shows the CPU-path numbers separately as `cpu_*`: hardware minus `cpu_*` = offloaded traffic.

## stats64 mapping

- rx_packets/bytes = `rx_packets`/`rx_bytes`; multicast = `rx_multicast`; collisions = `tx_total_coll`.
- rx_crc_errors = `rx_fcs_errors`; rx_frame_errors = align + code; rx_length_errors = undersize + oversize + jabber + length + mtu.
- rx_errors = crc + frame + length + `rx_fragments`.
- tx_errors = `tx_fcs_errors` + oversize + jabber + fragments + `tx_err_packets` + underflow + CPU tx_errors; tx_aborted = `tx_excess_coll`; tx_window = `tx_late_coll`; tx_fifo = `tx_underflow`.
- tx_dropped = sum of `egr_drop_cos0..7` + CPU tx_dropped.

## Collection

- Poll: one delayed work per unit, every 1 s, over open ports only (closed copper blocks are power-gated). `hot` counters each tick, all counters every 8th tick.
- Period: 32-bit byte counters wrap in 3.4 s at 10G (34 s at 1G): 1 s = 3.4x margin on xe. Packet counters wrap in >= 289 s at 14.88 Mpps: 8 s.
- Cost: about 25 S-channel reads per copper port per tick (hot set + 8 drop reads), each under `schan_seq` like every other S-channel user. The datapath never takes `stats_lock` or an S-channel lock.
- stats64 can run in atomic context: it only copies the accumulators under a spinlock. ethtool reuses a refresh younger than 1 s (S-channel reads cost time), else refreshes everything.
- Accumulate: `acc += (u32)(raw - last)`. A step larger than line rate over the elapsed time + 0.5 s is a counter reset (MAC re-init), not a wrap: `acc += raw`, `stats_rebased` + 1.
- Baseline at ndo_open; `acc` is kept across close/open, the first open starts at 0. Final read at ndo_stop. Failed reads: `stats_read_errors`.
- Lock order: `stats_lock` -> `schan_seq` -> owner; never taken under `link_lock`.

## Counter table

- Validation: V = read on hardware and compared with a reference (`scripts/egress_counters.py`, driver-internals section 13.3b for RFCS); R = read by the `mib` param / scripts, value not compared; `-` = address from regdb only, never read on hardware.
- src = `regdb/hr2-regs.h`, conf C for every offset (read in source); the meaning of unread rows is conf I.
- Egress drops: V on front 3 and 50 (`egress_counters.py`); unit 1 uses the same addressing, not yet read.
- `-` in a MAC column: the counter does not exist on that MAC; it is not in that port's `ethtool -S`.

| name | GPORT | XLMAC | poll | validated |
|---|---|---|---|---|
| rx_packets | 0x1b00 | 0x0b00 | hot | V (GRPKT, RPKT) |
| rx_bytes | 0x1c00 | 0x3d00 | hot | R (GRBYT) |
| rx_unicast | 0x1d00 | 0x0c00 |  | - |
| rx_multicast | 0x0f00 | 0x0d00 | hot | - |
| rx_broadcast | 0x1000 | 0x0e00 |  | - |
| rx_good_packets | 0x1e00 | 0x2200 |  | - |
| rx_fcs_errors | 0x0000 | 0x0f00 | hot | R (GRFCS), V (RFCS) |
| rx_align_errors | 0x0400 | 0x1600 | hot | - |
| rx_code_errors | 0x0600 | - | hot | - |
| rx_length_errors | 0x0500 | 0x1700 | hot | - |
| rx_undersize | 0x0c00 | 0x3400 | hot | R (GRUND) |
| rx_fragments | 0x0d00 | 0x3500 | hot | R (GRFRG) |
| rx_oversize | 0x0800 | 0x1a00 | hot | R (GROVR) |
| rx_jabber | 0x0900 | 0x1b00 | hot | - |
| rx_mtu_errors | 0x0a00 | 0x1c00 | hot | - |
| rx_runt_packets | 0x0b00 | 0x3f00 |  | - |
| rx_runt_bytes | 0x0e00 | 0x3e00 |  | - |
| rx_err_packets | - | 0x1800 | hot | - |
| rx_pause | 0x0200 | 0x1100 |  | V (GRXPF) |
| rx_control | 0x0100 | 0x1000 |  | - |
| rx_unknown_opcode | 0x0300 | 0x1300 |  | - |
| rx_vlan | - | 0x1f00 |  | - |
| rx_64 | 0x1100 | 0x0000 |  | - |
| rx_65_127 | 0x1200 | 0x0100 |  | - |
| rx_128_255 | 0x1300 | 0x0200 |  | - |
| rx_256_511 | 0x1400 | 0x0300 |  | - |
| rx_512_1023 | 0x1500 | 0x0400 |  | - |
| rx_1024_1518 | 0x1600 | 0x0500 |  | - |
| rx_1519_1522_vlan | 0x1700 | 0x0600 |  | - |
| rx_1519_2047 | 0x1800 | 0x0700 |  | - |
| rx_2048_4095 | 0x1900 | 0x0800 |  | - |
| rx_4096_9216 | 0x1a00 | 0x0900 |  | - |
| rx_9217_16383 | - | 0x0a00 |  | - |
| rx_eee_lpi_events | 0x3c00 | 0x3600 |  | - |
| rx_eee_lpi_duration | 0x3d00 | 0x3700 |  | - |
| tx_packets | 0x3800 | 0x4c00 | hot | V (GTPKT, TPKT) |
| tx_bytes | 0x3900 | 0x6f00 | hot | - |
| tx_unicast | 0x3a00 | 0x4d00 |  | - |
| tx_multicast | 0x2c00 | 0x4e00 |  | - |
| tx_broadcast | 0x2d00 | 0x4f00 |  | - |
| tx_good_packets | 0x3b00 | 0x4b00 |  | - |
| tx_pause | 0x1f00 | 0x5000 |  | - |
| tx_control | 0x2200 | 0x5400 |  | - |
| tx_fcs_errors | 0x2100 | 0x5300 | hot | - |
| tx_oversize | 0x2300 | 0x5500 | hot | - |
| tx_jabber | 0x2000 | 0x5200 | hot | - |
| tx_fragments | 0x2a00 | 0x5c00 | hot | - |
| tx_err_packets | - | 0x5d00 | hot | - |
| tx_underflow | - | 0x6100 | hot | - |
| tx_deferred | 0x2400 | 0x5600 |  | - |
| tx_excess_deferred | 0x2500 | 0x5700 |  | - |
| tx_single_coll | 0x2600 | 0x5800 |  | - |
| tx_multi_coll | 0x2700 | 0x5900 |  | - |
| tx_late_coll | 0x2800 | 0x5a00 | hot | - |
| tx_excess_coll | 0x2900 | 0x5b00 | hot | - |
| tx_total_coll | 0x2b00 | 0x6e00 | hot | - |
| tx_vlan | - | 0x5e00 |  | - |
| tx_64 | 0x2e00 | 0x4000 |  | - |
| tx_65_127 | 0x2f00 | 0x4100 |  | - |
| tx_128_255 | 0x3000 | 0x4200 |  | - |
| tx_256_511 | 0x3100 | 0x4300 |  | - |
| tx_512_1023 | 0x3200 | 0x4400 |  | - |
| tx_1024_1518 | 0x3300 | 0x4500 |  | - |
| tx_1519_1522_vlan | 0x3400 | 0x4600 |  | - |
| tx_1519_2047 | 0x3500 | 0x4700 |  | - |
| tx_2048_4095 | 0x3600 | 0x4800 |  | - |
| tx_4096_9216 | 0x3700 | 0x4900 |  | - |
| tx_9217_16383 | - | 0x4a00 |  | - |
| tx_eee_lpi_events | 0x3e00 | 0x6a00 |  | - |
| tx_eee_lpi_duration | 0x3f00 | 0x6b00 |  | - |

- Not exposed: PFC, LLFC, HCFC counters (xe), MMU drops other than `EGRDROPPKT`.
