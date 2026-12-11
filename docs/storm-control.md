# Storm control (#221)

Per-port ingress meters for broadcast, unknown multicast and unknown unicast (DLF). Code: `kernel/us48-cmic/us48_cmic_storm.c`.
Stock programs the meters at init and sets thresholds per interface from its config ([sdk-runtime-map.md](sdk-runtime-map.md) gap 16); we left them off before this.

## Hardware (all in IPIPE, block 10)

| item | address | source |
|---|---|---|
| `STORM_CONTROL_METER_CONFIG` | `0x38000200 + lport` (per port) | `regdb/hr2_regs.tsv`; stock writes `0x38000202..21d` ([init-phases-u0.md](init-phases-u0.md) B6) |
| `STORM_CONTROL_METER_MAPPING` | `0x3a000100` | regdb; stock value `0xe64` (B6) |
| `FP_STORM_CONTROL_METERS` | `0x3c1c0000 + lport*4 + meter`, 120 x 2 words | regdb `hr2_mems.tsv`; index rule `(port<<2)+meter` from OpenBCM `rate.c` `_bcm_trx_rate_meter_rate_set` (no `STORM_CONTROL_PTR` in the HR2 `PORT_TAB`) |

- CONFIG fields: `PACKET_QUANTUM` 11:0, `BYTE_MODE` 12, `BCAST_ENABLE` 13, `KNOWN_L2MC` 14, `UNKNOWN_L2MC` 15, `KNOWN_IPMC` 16, `UNKNOWN_IPMC` 17, `DLFBC_ENABLE` 18.
- MAPPING `0xe64`: BCAST -> meter 0, known MC -> 1, unknown MC -> 2, DLFBC -> 3. Same as the OpenBCM default indexes (`_BCM_TRX_RATE_*_INDEX`).
- Meter entry: `BUCKETCOUNT` 29:0, `BUCKETSIZE` 32:30, `REFRESHCOUNT` 51:33, `METER_SPARE` 52, `EVEN_PARITY` 53 (parity over the whole entry, as every table of this driver; the stock init enables `IFP_STORM_CONTROL_PARITY_CONTROL`).
- Byte mode (stock init sets `BYTE_MODE`, quantum `0x100`): limit kbit/s = `REFRESHCOUNT * 64`, `REFRESHCOUNT` max `0x7ffff` (OpenBCM `rate.c`, "other TRX devices" branch).
- Bucket size 4 = 1 MB (OpenBCM `_bcm_trx_rate_bucketSz_map`: 4K, 16K, 64K, 256K, 1M, 4M, 8M, 16M).
- Classes metered: broadcast (meter 0), unknown multicast L2+IP (meter 2), DLF (meter 3). Known multicast (meter 1) stays unmetered: legitimate group traffic.
- Applied to the front ports of both units. HiGig 28/29 are not metered: they carry the other unit's legitimate floods.

## Interface

- Module param `us48_cmic.storm_ctl` (read at probe, 0444): percent of the port's rated line rate allowed per class. `0` = off, the default: with BC enabled the HW drops every broadcast regardless of rate (#221 board test), so it is opt-in until fixed.
- Per port netdev sysfs (`/sys/class/net/<if>/`):
  - `storm_ctl` (rw): `"<bc> <umc> <dlf>"` kbit/s, `0` = class off; write `off` to clear all. Read returns the programmed limits.
  - `storm_meters` (ro): per class on/off, limit, `REFRESHCOUNT`, `BUCKETSIZE`, live `BUCKETCOUNT` (a bucket held near 0 = the meter is limiting now).
- Why sysfs + param, not tc/devlink:
  - tc flower cannot express unknown unicast (a lookup result, not a header field); only broadcast/multicast DA matches map to meters.
  - `TC_SETUP_BLOCK` + police needs a flow-block callback, rule parsing and rate conversion for three classes; no consumer (`bridge`/`ip` have no storm knob).
  - The meters are per class per port in HW: a 3-number file is the direct model. tc can be layered later on `storm_ctl` for broadcast without changing the HW code.
- `BR_BCAST_FLOOD` / `BR_MCAST_FLOOD` switch flooding on/off; they are not rates.

## Threshold arithmetic for `storm_ctl=N` (line-rate)

- 1G port: 1,000,000 kbit/s = `REFRESHCOUNT` 15625; 50 % = 500,000 kbit/s = 7813 (rounded up).
- 10G xe port: 10,000,000 kbit/s = 156250; 50 % = 78125. Both far below the 19-bit maximum (524287 = 33.5 Gbit/s).
- 1G worst-case frame rate: 64 B + 20 B preamble/IPG = 84 B -> 1,488,095 pps; `storm_ctl=50` admits about 744k pps of one class.
- Normal LAN broadcast and unknown-multicast load is kilobits to a few Mbit/s; DLF is the learning window of one flow (frames until the destination's first reply).
- A sustained single class above half of line rate is a loop or flood, not traffic; 50 % cannot hit normal traffic and halves a one-port line-rate storm.
- The percent is of the rated speed. A copper port linked at 100M at 50 % allows 500 Mbit/s, i.e. never limits: set `storm_ctl` per port for slower links.
- Tighter, safe values are set per port from userspace; a percent default would be the backstop that `scripts/storm_watch.py` (relay cut) used to be the first line for.

## Not done / unsourced

- Drop counters: the debug-counter bit for "storm control drop" on HR2 is not in the repo or the fetched OpenBCM files (OpenBCM `stat.c` lists it for TD3 only, bit 84). `RDBGC*_SELECT` are left alone. Meanwhile `storm_meters` shows the live bucket.
- Refresh timer and token arithmetic are OpenBCM generic-TRX values; not yet confirmed on the HR2 silicon (board test: refresh vs measured rate).
- tc / devlink front end (see above).

## Open: BC enable drops all broadcasts (#221)

- Stock steady state for CONFIG is `0xfa0` (BYTE_MODE 0, quantum 4000, no enables; [init-phases-u0.md](init-phases-u0.md) overwrite table), i.e. stock never enables a class; reset value is `0x1100`.
- Unresolved: meter index base for HR2, byte-mode token/quantum semantics, or an extra action bit. Tester procedure in the issue.
