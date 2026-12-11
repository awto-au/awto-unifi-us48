# Port monitor / UniMAC lock-up (stock vs ours, #228)

Confidence: C = read in the stock binary, I = inferred, U = unverified.

## Verdict: stock does NOT start the port monitor

- Stock switchdrvr 7.5.15 contains the whole feature (SDK `port.c`, `_bcm_esw_port_mon_*`), but the thread starts only when SOC property `portmon_interval` is non-zero. C
- Start path: `bcm_esw_port_init` (`FUN_00b4f930`) -> `_bcm_esw_port_mon_start` (`FUN_00b1bfb8`) -> `soc_property_get(unit, "portmon_interval", 0)` (`FUN_01209c1c`); 0 returns success without creating the thread. C
- Nothing sets the property:
  - Property store = `sal_config_set` (`FUN_00fcbd8c`, hash table `0x252c89c`); property name literals are only passed by literal to it.
  - All 9 callers (`FUN_0004a278`, `0004a478`, `0004c4b4`, `0004d7c0`, `000ca8f0`, `005e3d5c`, `005e3f54`, `005e4834`/`005fb5e0` board code, `00df7f78`, `00e6634c`) set other names (bcm_linkscan_interval/pbmp, bcm_stat_interval, schan/cdma/tdma timeouts, phy_*, serdes_*, pbmp_*, trunk_extend, bcm5615x_config, ...). `portmon_interval` appears as a string only in `FUN_00b1bfb8`. C
  - No `config.bcm` in the stock rootfs (the `config.bcm` string has no code xref); `grep portmon` over `tmp/initramfs-full` = no hit. C
  - A runtime `config` shell command or env could still set it; not seen in any captured trace. I
- No live evidence either way: `Port monitor started on unit %d` (`FUN_00b1bf04`) is not in any captured boot log. U
- Stock defaults therefore = no lock-up recovery on any port.

## What the monitor is (if enabled)

- Workaround for UniMAC half-duplex collision lock-up (SDK comment: errata 56020-ES105-R). Half-duplex ports only; full-duplex links never checked. C (SDK `tmp/sdk/port.c`, stock matches structure)
- Thread `bcmPortMon.<unit>`, prio from `portmon_thread_pri` (default 0x32), period `portmon_interval` us, minimum clamped to 100000 us. C
- Per GE port (`PBMP_E`), only if link up AND half duplex (duplex_get = MAC vtable `+0x14`, value 0):
  - Read 5 counters: GTUC, GTMCA, GTBCA, GTLCL, GTPOK (stock counter ids `0x5875 0x586d 0x5865 0x586c 0x5873`).
  - lock_up=2: GTUC, GTMCA, GTBCA unchanged since last pass AND GTLCL and GTPOK both changed. C
  - lock_up=1: same three unchanged, GTLCL/GTPOK not both changed, GTLCL != 0, MMU `GE_GBODE_CELL_REQ_CNT` == 0 and `GE_GBODE_CELL_CNT` == 4 (stock regs `0x5685`/`0x5686`; index `port-1` for port<6 else `(port-6)%12`). C
  - Otherwise lock_up=2 if `TXFIFO_STAT.TXFIFO_UNDERRUN` (stock reg `0xc81d`). C
- Recovery (stock `FUN_00b1b8c8` @ `0xb1bb68`..): log `Port %s: UniMAC lock up (%d) detected`; take port lock; MAC control `SW_RESET` (vtable `+0x5c`, type 3) = 1 then 0; unlock. Counters resynced after each port. C
- `SW_RESET` = UniMAC `COMMAND_CONFIG` bit 13 (`0x2000`). I (stock UNIMAC write path not decompiled; bit matches init-phases-u0.md `01802058`).

## Related stock behaviour on a stuck MAC

- Linkscan link-up path (`bcm_link.c` `_bcm_esw_linkscan_hw_link...`, Hawkeye/HR2 WAR block): SW_RESET 1, 2 us, SW_RESET 0 after MMU IBP drain, only for the PAUSE/EEE WAR (`need_pau_eee_war`/`need_uni_sw_reset`). C (SDK source), U (stock path not traced).
- Stock has no other MAC watchdog found: no RX-stall-with-link-up check, no TX-credit check. I (absence in strings/xrefs)

## Our driver today

- `bcm_hr2_ge_mac_up()` (`kernel/us48-cmic/bcm_cmic_hr2.c`) already does the stock sequence on every link-up: `CC|SWRST`, `CC`, `CC|3` (GPORT `COMMAND_CONFIG` `0x10200|lane`). Link-down parks CC at `GP_CC_BASE`.
- Equivalent to stock's recovery, only not triggered while the link stays up.

## Implementation sketch (only if a half-duplex stall shows up on the bench)

- Not needed for parity: stock runs nothing. Relevant only for ports that negotiate 10/100 half duplex.
- Hook: per-unit `delayed_work` in `us48_cmic` (like `l2mod`), re-armed every 100 ms (`PORT_MON_INTERVAL_MIN` 100000 us); no work when no GE port is up at half duplex.
- Per port (phylink state: link up and `duplex == DUPLEX_HALF`):
  - Read GPORT counters GTUC, GTMCA, GTBCA, GTLCL, GTPOK (same block as `scripts/egress_counters.py` reads) and MMU `GE_GBODE_CELL_CNT`/`_REQ_CNT`, `TXFIFO_STAT`.
  - Apply the three rules above against the previous sample.
- On detection: reuse `bcm_hr2_ge_mac_up(u, ge, speed)` (SWRST pulse then speed then TX/RX enable) under the unit lock.
- Expose per-port `unimac_lockups` counter (ethtool `-S` or debugfs); log once per event with the rule number (1/2).
- Test: needs a half-duplex partner (force 10/100 HD on the peer); unit-1 first. Not scheduled.
