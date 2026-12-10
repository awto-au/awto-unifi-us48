# Fan control (stock firmware 7.5.15)

Reversed 2026-10-12 against `/bin/switchdrvr` sha256 `d76ef8646d7dd1c7109666f41499b46fcf52cd1a7d86e83873567f6bde8593c7` (matched live).

## Result

- Board fan profile is **type 0 = discrete presets**; arbitrary duty is rejected by firmware design.
- Presets (firmware labels, not measured PWM):

  | level | reported duty |
  |---|---|
  | 0 | 50 % |
  | 1 | 70 % (auto default observed) |
  | 2 | 90 % |
  | 3 | 100 % |

- `level 0` (50 %) applied and held: 5 samples over 66 s, 64 °C, all sensors Normal. Not a thermal certification.
- Fan-off / 10 % / 30 %: **not achievable** through the stock path. Lower needs the physical controller + wiring identified.

## Hidden commands

```
swctrl fan set duty  <-1..100>   # -1 = auto; >=0 rejected on this board (profile type 0)
swctrl fan set level <-1..3>
swctrl fan diagnostic            # state-changing, 300 s rate gate — NOT a status call
swctrl env show                  # status
```

## Authorization gate

- Setter rejects (ret 1) unless `/var/run/.swctrl.fan.force` contains the lowercase base MAC (`%02x:…`).
- Procedure used: refuse if marker exists or is a symlink; `umask 077`; noclobber-create; remove only our marker on exit.
- With marker: `duty -1` (auto) succeeds, `level N` succeeds, `duty N` fails.
- Setting is RAM-only; reverts on reboot.

## Call chain (7.5.15 addresses)

| | Address |
|---|---|
| `libubnt` `ubnt_diag_fan_control` | `0x8a128` |
| `libubnt` `rpcclt_usmDbBoxsFanOverrideSet` | `0xc7f50` (dup in `librpcclt.so` `0xa8450`) |
| RPC opcode | `0xd76` (6.3.13 was `0xcfc`) |
| RPC args | `r0=0` unit, `r1=1` flag, `r2` op (0 level, 1 duty, 2 diag), `r3` value |
| `switchdrvr` RPC dispatcher | `0x6af430` |
| USMDB table init / table | `0x6f45e4` / BSS `0x23f3514` (opcode×4; descriptors are **not** linear stride) |
| descriptor / callback | `0x1dc25a0` / `0x6e13c8` |
| backend (MAC gate) | `0x27611c` |
| native setter | `0x26fb90` |
| profile getter / live profile | `0x5fc340` / `*(0x23e8c58) = 0x1d8fe28` (type 0) |
| preset setter | `0x5f6ea8`: 2-bit level → bits 4–5 of board-IO byte, bank via `0x5e9764`, write via `0x5e5d60` |
| board IO transport | `0x125cb08` = `soc_mspi_write8`, `0x125c564` = `soc_mspi_writeread8` (OpenBCM `src/soc/common/mspi.c`) |
| percentage setter (unused here) | `0x5f7274`: hw class 4/9 only, ADT7475 over I2C |
| duty report table | `0x15a381c` |

- Broadcom-derived: SDK/BDE, iProc platform, FastPath core, MSPI.
- Ubiquiti-specific: `ubntbox`/`libubnt`, MAC gate, board bank sequencing, fan profile.

## Live MSPI capture (stock 7.5.15, 2026-10-14, `scripts/mspi_capture.py`, read-only `/sys/bcm/mem`)

CMIC unit 0 MSPI @ AXI `0x48001500`. Captured after `swctrl fan set level N`; diff level 0 → level 1:

| Reg | level 0 (last xfer = 6-byte chain) | level 1 (last xfer = fan chain) |
|---|---|---|
| `+0x14` / `+0x24` (ENDQP, = len−1) | 5 | 6 |
| TXRAM `0x1540` + 8·i (stride 8) | `00 00 00 00 00 00` (+ stale `aa` @ i=6) | `10 aa aa aa aa aa aa` |
| CDRAM `0x1640` + 4·i | `80`×5, `00` | `80`×6, … |

- Fan frame = 7 bytes: byte 0 = `level << 4` (C), bytes 1–6 = `0xaa` = every 2-bit port field = 2 (I: PoE mode select 802.3, see PoE report — not LEDs).
- 6-byte all-zero frame = PoE card chain with PoE off (I).
- `0x48002000–0x200c` (CMIC GP block: DATA_OUT `+4`, OUT_EN `+8` as written by the old fand) unchanged between levels: select pins don't depend on the level.
- SPCR0 `0x1500` = `0x8d`, `0x1504` = `0x83` (mode/baud, decode vs OpenBCM `mspi.c`).

## Fan default (Dan 2026-11-16): quiet rule, 100 % switchable

- Default: quiet rule (level 0 = 50 %, no off). 100 % (level 3) is `US48_FAN_BOOT_LEVEL=3` + `us48_fan.level=3 us48_fan.quiet=0` (the 2026-11-15 default).
- awto-uboot: Kconfig `US48_FAN_BOOT_LEVEL` (default 0, range 0..3), applied in `us48_fan_boot` before the temperature report; emergency logic unchanged.
- Early frame (#115): `us48_fan_early` in `board_early_init_f` (before relocation, no console, no unit 1) sends the boot level with B untouched, to whichever chain B selects after reset; `us48_fan_boot` prints its result (`fan: early level ...`) and then sets both groups as before. Cuts the loud window to bootrom + uboot-1 + image load.
- `kernel/us48-fan`: module param `level` (default 0) = floor in automatic mode (thermal governor asks 0 with no trip active, so the driver keeps max(req, level)); `quiet` default 1. Both writable at runtime. `pwm1_enable=1` manual overrides the floor.
- Quiet rule = `US48_FAN_BOOT_LEVEL=0` + `us48_fan.level=0 us48_fan.quiet=1`:
  - level 0 (50 %, no off) at boot and on failure; sensor failure or bogus value (outside -40..150 C) stays at 0, log once per minute in Linux.
  - Emergency: die (PVTMON) >= 95 C (Dan 2026-12-10, #117; rating in [clock-audit.md](clock-audit.md)) or any LM75 >= 80 C -> 100 %; back to 0 at die <= 85 C and LM75 <= 70 C.
  - awto-uboot `fan.c` `FAN_QUIET` 1 (die trip 95 C, read failures stay at the boot level); 0 = pre-2026-11-15 policy (die >= 100 C or any read failure = 100 %).
  - DT thermal zones (`mainline/0013`): LM75 trip 80 C hysteresis 10 C; die trip 95 C hysteresis 10 C.
- `us48_fan` read-only sysfs on the spi device (`/sys/bus/spi/drivers/us48_fan/spi*/`): `wire_level` = last level acked by `spi_write` (-1 after a failed frame), `frame_errors` = failed frames since probe. The MSPI is write-only, so this is the driver's view, not a read-back from the chain (health line + `us48-selftest`, [selftest.md](selftest.md)).
- `us48-fand` is deleted; emergency escalation exists in awto-uboot (boot time) and in `us48-fan`.
- Board check 2026-11-15: cold awto-uboot prints `level 3 (100 %)` on both groups (tx byte 0 = 0x30); Linux `pwm1` 255, `pwm1_enable` 2.

## Fan protocol and measurements (#12, #19)

- Fans are bits 5:4 of byte 0 of a 7-byte write-only MSPI frame; one frame per switch chip (2 fans each, I). Full protocol: [board.md](board.md) MSPI section.
- Write sequence for group g (0/1): GP0 of unit 0 = 1 (A), GP0 of unit 1 = g (B), both set as outputs; MSPI mode 3 (CPOL 1, CPHA 1); send 7 bytes: byte 0 = `level<<4`, bytes 1-6 = 0.
- LM75: 4x (`0x48..0x4b`, mux `0x70` ch 6). Die PVTMON (both units, S-channel TOP `0x02050800`, T = 418 - 0.5556 x code).
- awto-uboot reads the LM75 over the CMIC SMBus (`0x48000000`, mux select + pointer write only).
- Verified by ear on all 4 fans (#12): `0x30` louder than `0x00`; byte-0 bits 7:6 and 3:0 change nothing (sweep `scripts/fan_sweep.py`).
- No tach (stock reports 0 RPM). No fan IC on any PCA9548 channel (no `0x2e` / ADT7475), so fan control is not I2C. Fan-off needs the drive circuit identified (board photos) or a power-side switch not yet found; candidate GPIOs probed with `scripts/fan_gpio_probe.py` (#12).
- Stock default after switchdrvr start: level 1 (70 %). Power-on state before that: unknown.

## Fan-off search (#115)

- Levels are a 2-bit select (4 states): level 0 = both lines low = lowest drive this circuit has; "50 %" is a firmware label, drive not measured.
- Bench 2026-12-10, both groups, `fan raw <byte0>` in awto-uboot, ports bytes 0xaa, Dan by ear: `0xff` = loud (like level 3), `0xcf` = same as level 0. Bits 7:6 and 3:0 do nothing alone or together; the old "0xff no change" sweep note was a mis-note.
- Rest of the frame = PoE port mode fields (bytes 1-6), so the chain has no fan-off bit. Reset/power-on state (frame not yet sent) = loud.
- Stock off path (switchdrvr 7.5.15): only fan profile type 1 (US-48-G1, US-16-150W) has off = ChipcommonA GPIO10 (`0x5f7430` -> RMW `0x18000064` bit 10). Ours is type 0 (presets, floor level 0). CCA10 driven high and low on our board: no fan change (2026-12-10, #115).
- Real 0 % needs hardware: fan header voltage per level (meter/scope at the header) to find the drive circuit, then a switch or a mod.
- Ruled out: I2C fan IC, stock level -1/off (profile type 0), byte-0 bits 7:6 / 3:0 (single and all together), CCA GPIO10.

## Linux drivers (#19, mainline only)

Policy is in the DT thermal zones, no daemon. Modules are loaded by `us48-thermal` (init S14), after `us48_pci` (S04).

| Piece | Where | Notes |
|---|---|---|
| LM75 x4 | upstream `lm75` + `#thermal-sensor-cells` (`mainline/0012`) | zones `lm75-48/49/4a/4b` |
| Die temperature | `kernel/us48-pvtmon` | unit 0: DT platform device, CMC1 S-channel window (CMC0 is `us48_cmic`); unit 1: aux `us48_pci.pvtmon` through the locked `us48_pci_schan`. Formula + regs: hwdb `top_pvtmon`, `PVTMON_CALC_*`. Any S-channel error, code 0 or a result outside -40..150 C = -EIO |
| MSPI | `kernel/us48-cmic-mspi` | write-only SPI controller, polled |
| GP pins | `kernel/us48-cmic-gpio` | 4-pin gpio-chip per unit (unit 0 platform MMIO, unit 1 aux over BAR2, link-checked) |
| Board IO | `kernel/us48-boardio` | owns the MSPI chains: lock, select pins (read back before each frame), `us48_mspi_frame()`; PoE LEDs ([leds.md](leds.md#poe-leds-kernelus48-boardio-26)). Loaded before `us48_fan` (symbol dependency) |
| Fan | `kernel/us48-fan` | SPI client (DT node with the select-gpios; attaches the board IO): hwmon `pwm1` (127/179/230/255 = 50/70/90/100 %) + `pwm1_enable` (1 manual, 2 thermal), cooling device `us48-fan` states 0-3. Frames byte-identical to 9480d5c: `scripts/mspi_frame_check.py` |
| DT | `mainline/0013` | `thermal-zones`: LM75 trip 80 C active, hysteresis 10 C; die trip 95 C, hysteresis 10 C (quiet rule); maps `<&fan 3 3>`; step_wise |

Every temperature source in Linux (#21; `scripts/sensors_test.py` lists them):

| Source | Driver | hwmon name / label | Thermal zone (fan policy) |
|---|---|---|---|
| LM75 x4 (`0x48..0x4b`, mux ch 6) | upstream `lm75` | `lm75` / `TEMP-1..4` (DT `label`) | `lm75-48/49/4a/4b`, 80 C trip |
| Die, both chips | `kernel/us48-pvtmon` | `die0`, `die1` (zone name) | `die0`, `die1`, 95 C trip |
| BCM59111 x12 (reg `0x2c`, mux ch 4/5) | `kernel/bcm59111` (read-only hwmon; PSE part = #26) | `bcm59111` / `PoE-01..12` | none: no documented fan policy (stock only shows alert limits, board.md), quiet rule unchanged |
| SFP modules with DDM | upstream `sfp` | `sfp_49..sfp_52`: temp, vcc, bias, TX/RX power | none |

- `us48,watch-zones` unchanged (no new zones).
- BCM59111: `367 - 2 x raw` C, raw <= `0x53` = invalid (`-ENODATA`); a chip without firmware NAKs (I2C error). No ±49 C filter (stock monitor policy, not hardware).

MSPI verdict (spi-bcm-qspi vs CMIC MSPI at `0x48001500`):
- Registers match: SPCR0/1, NEWQP/ENDQP, SPCR2, STATUS, CPTQP, TXRAM `+0x40` stride 8, RXRAM `+0xc0`, CDRAM `+0x140` (hwdb `mspi` = `cmic_mspi`; `drivers/spi/spi-bcm-qspi.c` offsets and bit fields identical, CDRAM PCS/CONT/BITSE/DT).
- `+0x180` is iProc `MSPI_WRITE_LOCK`, CMIC `CMICM_BSPI_MAST_N_BOOT` (bus claim). spi-bcm-qspi writes it only with a BSPI resource; stock SDK and fand set it to 1.
- Not usable upstream as is: `bcm_qspi_probe` fails with "no IRQs registered" (no interrupt is known for the CMIC MSPI; the CMIC IRQ is open, board.md) and has no polled mode; it also programs SPCR3/MSPI_REV (not in the CMIC regdb) and SPCR2 `0xe0` (stock capture: `0x40`).
- Result: minimal driver `us48-cmic-mspi` (write-only, polled, 1-16 byte chains, SPBR from the DT clock, PCS 0, CONT on all but the last slot, DTL = RDSCLK = 1 as fand).

Fail-safe (the thermal core alone does not: an unreadable zone gives `THERMAL_TEMP_INVALID` and the governor is skipped):
- `us48-fan` re-reads every zone in `us48,watch-zones` each 2 s; a missing, unreadable or bogus zone sets the fail level (0 with `quiet`, else 3), logged once per minute.
- Fail level on probe until all zones read OK, on unbind, and after any frame error (retried every 2 s).
- Rmmod order: `us48_fan` before `us48_pvtmon` (the watcher holds no zone reference).

Loading:
- `us48-thermal` (init S14) loads the modules; die sensors also appear as hwmon devices (`temp1_input`).
