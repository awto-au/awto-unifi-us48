# BCM59111 pse-pd driver (`kernel/bcm59111`)

Issue #26 (bench #28). Register facts and stock sequence: [poe.md](poe.md). Build 2026-11-19 against v7.4-rc1: `W=1` clean, checkpatch `--strict` clean. Not run on a board.

## 1. Reference drivers (read, reimplemented, not copied)

| | UDM `bcm59111.c` (Ubiquiti, GPL) | quenode `driver/bcm59111.c` (GPL-2.0, from Meraki MX64/65 GPL, Cisco) |
|---|---|---|
| Interface | `ubnt-poe` ops, sysfs `firmware_enabled/post_init/report` | own `poe` class, raw `reg`/`reg_arg` sysfs; one global chip |
| FW format | per block raw `[0x70][0x80][off BE16][8 data]`, 2048 writes; stock = 32 B x 512 | `0x70<-0x80` once, then SMBus block writes `[0x70][count][off BE16][30 data]`, then `0x70<-0x40` |
| FW wait | poll `0x75 == 0xaa` every 50 ms, 1 s | busy loop up to 10 s (wall seconds) |
| FW skip | `0x41 == 21` (else reload) | none: reloads at every probe |
| Detect | dev id `0x43` exact `0xc0`/`0x60` | none |
| Post-load config | table: INT mask `06`, `12=00` (ubnt-poe) or `ff`, `13=0f`, `14=ff`, HP off, ICUT `50`, ILIM `00`; only after a fresh load | `13=0f` (DC), `14=ff`, `12=ff` = every port auto |
| Opmode | RMW `0x12`, also rewrites `0x14=ff`; AUTO or SHUT only | RMW `0x12` AUTO/SHUT |
| Class / detect | `>>4` / `&0xf` | 3-bit fields (as stock) |
| Power | V x I bytes LSB first, `122.07 uA x 5.835 mV` | `read_word`, integer steps 5835 / 122 (truncating) |
| Interrupts | none (stub `board_alert`) | none |
| Reset | `en-gpio` driven high, no pulse | none |
| Fault info | none | reg `0x0a` read (UVLO main/VCC, FET, temp flags), counters `0x60+` |
| Temperature | none | none |
| Bugs | `PWR_ENABLE`/`PWR_GOOD` macros swapped vs stock; `probe_status` logic inverted-looking | HP register stride 4 (stock 5), `POE_COUNT_REG` uses wrong identifier (both dead code); ICUT encoding differs from stock converter |

- Functional difference that matters: the two use different firmware download framing (0x80 per block vs once; count byte). Which the chip accepts for which image is not known; this driver uses the stock/UDM framing (stock `0x1087ad0`).
- quenode FW_REV not checked (Meraki tarball not downloaded); our blob is the stock one: `hwdb/firmware/README.md`.
- quenode `0x0a` supply-fault flags are not used here (reg map in poe.md has them as UDM names only).

## 2. Design

- One `pse_controller_dev` per chip (4 lines = channels 1..4), type C33. Ops: admin state (reg `0x12` field), power status (`0x10` good bit, detect nibble), class (`0x0c+c`, only with detect = good), voltage (`0x32+4c`), actual power (V x I), enable, disable. hwmon `temp1_input` kept (reg `0x2c`).
- Port to front port: PoE-NN chip, PI p = front port `4(NN-1)+p+1` (stock port map linear, board test which RJ45 powers). Mapping is in the DT comments; the bit order inside reg `0x12` is channel 1 = bits 1:0 (stock RMW + UDM), the OpenWrt `us48-poe` assumed port 0 in bits 7:6: board test with the bench PD decides.
- Enable = `0x14 |= detect+class bits`, `0x12` field = auto (`11`, stock default, poed modes 0/3/4). Disable = field `00`.
- Budget: fixed regulators `poe-total` (436 W) <- `poe-card0/1` (also 436 W: the card split is unknown) <- `vpwr-supply` of every PI. Enable reserves `brcm,port-reserve-milliwatt` (default 30 W) on the PI supply chain and fails with `-ERANGE` when exceeded; disable releases. Reservation is by admin enable, not by measured class.
- No priorities: the core's static budget needs classification events (IRQ) and a software power-on path (push-button regs `0x18..0x1a` are UDM names only, stock never writes them). Revisit with the IRQ work.
- No IRQ: `us48_cca_gpio` has no IRQ support. Event registers `0x00/0x03/0x07` are never read (clear-on-read); INT mask `0x01` is never written. When the IRQ lands: read `0x00`, then `0x03` (bits 7:4 power-good change) / `0x07` (bits 7:4 disconnect) as stock `0x1087680`.
- Control surface until the ports have a PHY: per-chip sysfs on the i2c device (`/sys/bus/i2c/drivers/bcm59111/<bus>-00<addr>/`): `portN_enable` (rw, root), `portN_status` (`<state> class C voltage_uV V power_mW P reserved_mW R`). Root-only write.
- `ethtool --set-pse geN c33-admin-control enable` needs `phydev->psec`, set from a `pses` phandle on the PHY node. The ge ports are `us48_cmic` netdevs without a `phy_device`: no `pses`, and `pse-pi` has no pairset phandles. Once `us48_cmic` registers PHYs from DT nodes, add `pses = <&pse_pi_N>` there; nothing in the PSE driver changes. The xe ports have no PoE.

## 3. Safety

- Probe: read `0x43` (must be `0xc0` class) and `0x75`. No answer, wrong id or firmware not running: hwmon only, no PSE, no write.
- Firmware running: `0x12 <- 0x00`, read back must be `0x00`, else no PSE. All 48 ports are off after load; nothing enables a port except a userspace admin enable. Loading the module cuts PDs that stock left powered (intended, #24).
- Chip config registers are untouched on a warm start (stock configuration persists, #24). After a firmware load by this driver only: `0x13=0f`, `0x14=ff`, `0x44=0f`, per channel `46=01`, ICUT `e2` (638 mA), ILIM `c0` (stock runtime defaults, poe.md 4 step 11; ICUT/ILIM still M2), ports remain shut.
- Firmware: only with module parameter `fw_load=1`, `request_firmware("bcm59111-v21.bin")`, size must be 16384. Raw I2C blocks of 36 bytes (needs `I2C_FUNC_I2C`; iproc has it). Wait for `0x75 == 0xaa` every 50 ms up to 2.5 s (stock sleeps 2 s then checks once; x1.25); expiry logs reg value + limit and fails. Load time not measured (M4).
- Reset line CCA GPIO 9 (active low, all 12 chips): `fw_reset` module param (write-only): `off` unbinds all chips and holds reset (firmware gone, PoE off), `on` releases, waits 1 s and rebinds (loads firmware per `fw_load`), `pulse` = off, 10 ms, on. Needed for firmware swaps without a mains cycle (`fw_override` only loads into a chip with no firmware).
- Passive 24 V (#149): `portN_mode` (`802.3` / `passive24`) per port, opt-in mask `passive_ports` (bit 0 = front port 1, default none). Frame state (fan level + per-port MSPI field) is owned by `us48_boardio` (`us48_boardio_poe_field`), not the fan driver.
  - `passive24` refused unless: port in `passive_ports` (EPERM), chip channel off (EBUSY), netdev `geN` exists with no carrier (ENODEV / EBUSY). `enable` is refused (EBUSY) while passive.
  - Order (stock `0x60620c`): field 0, 100 ms, field 1, 50 ms. Unbind returns passive ports to field 2 (24 V off). Kernel dead = field stays as last written (24 V stays on).
  - Passive power is not in the measured-power budget. Front port N to field index N-1 is an inference; verify with a meter on an unplugged port before trusting it.
- Module unload (driver unbind) shuts all ports of the chip (Dan 2026-11-21); a warm reboot keeps the chips as they are (#24).

## 4. Test plan (board; nothing run yet)

1. Image: `python3 scripts/build_mainline.py` (needs the PSE/regulator defconfig lines and patches 0027/0028; `bcm59111` loads in `S05us48-sfp`).
2. `scripts/poe_test.py status --apply`: dmesg lines, 12 chips PoE-01..12, temperatures, every port `disabled`, budgets (436000 mW total). Read-only.
3. Failure cases to look at first: chip without answer (dmesg warn, hwmon only), `-EPROBE_DEFER` (regulators), firmware rev line (`0x15`).
4. Only with Dan's go and the bench Pi (#28) on port N: `scripts/poe_test.py enable --apply --enable-port N --go`. One port, polls status 0.5 s x 5 s, logs class/voltage/power/reserved, always disables and reads back. Record time to power-good in #26 (M4/#28). If the wrong RJ45 powers or nothing does: the reg `0x12` bit order or MSPI field (M1) is the suspect.
5. `poe_test.py off --apply` writes 0 to all ports.
6. Budget accounting is checked as `reserved_mW` while enabled and 0 after. Over-budget refusal needs 15 enabled ports at 30 W (or a DT `brcm,port-reserve-milliwatt` large enough for two ports): not done under the one-port-per-run rule.
7. Measurements still wanted: M2 (read `0x01,0x13,0x14,0x44,0x46-0x48` of a stock-configured chip), M3 (cold boot chip state, GPIO 9), M4 (firmware load time), M5 (over-budget behaviour of the chip), cold-boot `fw_load=1` path (needs reset).

## Power budget policy: measured total, newest port blocked (Dan 2026-11-21)

- Admission does not use reservations as the limit: every port is enabled at boot (30 W class-4 reservation, DT budget 1440 W = 48 x 30 W, so the regulator accounting never refuses).
- The limit is the **measured** power. `bcm_watch` (one work item for all 12 chips) scans every `power_poll_ms` (default 1000 ms; one scan = 12 x `STAT_PWR` + `VM`/`CM` of each powered port, ~240 I2C byte reads at most).
  - Per port: power-good bit (`STAT_PWR` bits 7:4) -> `mW = VM x 5.835 mV x CM x 122.07 uA` (same maths as `power_mW` in the port status).
  - Sum over all chips -> `total_mw` (read-only parameter).
  - Sum > `power_limit_mw` (default 436000 = 500 W PSU - 64 W, poe.md section 7; writable at runtime; 0 = off): the port that was **powered most recently** is shut (OP_MOD = 0) and marked `blocked_over_budget`, the sum is reduced by its last reading, repeat until under the limit.
  - "Most recently" = the first scan that saw the port with power good (resolution = scan period; ties inside one scan: highest front port number).
  - A blocked port stays shut: no automatic retry. `portN_enable` = 1 clears the block and tries again (it is shut again if the total is still over).
  - Log: `over budget (X mW > Y mW): port N (PoE-NN) shut and blocked, was Z mW`.
- Parameters: `power_limit_mw`, `power_poll_ms` (0 = no watcher), `total_mw` (ro). Code: `kernel/bcm59111/bcm59111.c` `bcm_watch`.

### Risk: the limit is enforced only while the kernel runs
- The chip firmware has no budget logic (poe-fw.md 7): it protects each port (ICUT / ILIM, fault cool-down) but nothing limits the sum.
- Kernel down (panic, hang, watchdog reset, i2c hang): the watcher stops; ports keep their state (a warm reboot leaves the chips powered, #24; a clean module unload shuts them) and the total can go over 436 W up to what the PSU supplies. Over the PSU rating: sagging rail, PSU protection trip, all PD power lost, or damage.
- Even with the kernel up: reaction time is at least one scan (1 s) plus the I2C scan time; inrush and class-4 PDs can overshoot briefly. A PD that goes from idle to full load between scans is only seen at the next scan.
- All 48 ports are enabled at boot, the chips power ports one chip at a time while their firmware loads (~4 s each): the total rises in steps and the watcher runs from the first chip, but there is no soft-start staging inside a chip.
- Open: the chip host watchdog `WDT_TIME` (reg 0x42) might shut ports when the host stops talking: semantics unknown (M, #151). Until measured it is not a mitigation.
- Options to reduce the risk (not done): lower `power_limit_mw` to leave headroom for the scan latency; shorter `power_poll_ms` after raising the I2C speed (#158); enable ports in stages at boot; a hardware PSU / current limit outside the chips.

### Host watchdog in the awto firmware (Dan 2026-11-21): the fix for "kernel down"
- Only the rewrite firmware (`poe-fw/`, docs/poe-fw-rewrite.md) has it; stock v21 has none (driver logs `firmware has no host watchdog`, the risk above stays).
- Registers (awto image only): `0x20` HOST_WD_TIME (write = arm + poke, 10 ms ticks, 0 = off), `0x21` HOST_WD_STAT (read: b7 feature, b1 armed, b0 expired latched; write b7 = restart). Stock `0x42` WDT_TIME is the 8051's own watchdog period and is not used.
- Driver (`host_wd_ms`, default 200, 20..2550, 0 = off): arms at probe, before any port is enabled; ppokes every half period (100 ms) from a per-chip work item (12 writes per 100 ms).
- Not poked for `host_wd_ms`: the firmware drops all PoE on the chip, latches `expired`, asserts INT, disarms, and ignores power requests until restarted.
- On the next work run the driver sees `expired`, logs `firmware host watchdog expired`, writes the restart, re-arms and re-enables the ports it had enabled (`want[]`; ports blocked by the power watcher stay off). The same path runs after a kernel stall that recovers.
- Unbind (module unload) = PoE off (Dan 2026-11-21): the driver shuts all ports of the chip (`OP_MOD` = 0, read back), on stock firmware too, then disarms the watchdog. A reload therefore drops PoE until the driver enables the ports again. An unloaded driver = ports off, so the watchdog is not needed then.
- Limits: the poke shares the I2C bus with everything else (a firmware download of another chip, the 1 s power scan): each transfer is short and the bus lock is per transfer, but a stall of the work queue or the I2C controller for 200 ms drops the ports (intended). Worst-case I2C latency under load is not measured (M).

### Bench: measured-power watcher with real loads (2026-11-21, cameras on front 26 and 40)
- Both cameras: class 4, 52.3 V, `power_mW` 2192 / 2234 (stock showed 2.47 / 2.39 W), total 4382 mW.
- `power_limit_mw` set to 3000: next scan (<= 1 s) logged `over budget (4382 mW > 3000 mW): port 4 (PoE-10) shut and blocked, was 2190 mW`; port 40 (the later port of the same scan) went `blocked_over_budget`, port 26 kept delivering, total 2195 mW.
- Limit back to 436000 and `portN_enable` = 1 on port 40: block cleared, port delivers again.
- Needs `us48_boardio.poe_field` = 2 (default): with field 0 the PSE never detects a PD (docs/poe.md M1).

## Stock differences (stock does X, we do Y)

| Item | Stock | Ours | Reason |
|---|---|---|---|
| Firmware download | one download to broadcast `0x30` with mux `0x30` (both PoE cards): all 12 chips load in parallel, about 4 s | one download to broadcast `0x30`, mux `0x30` on the root adapter (root lock held), each chip's probe waits for its own CRC | none recorded; poe.md section 11 step 4 marked it inferred (I). Fixed 2026-11-23: `fw_bcast=1` (default) = broadcast download, 12 chips in about 5 s after a reset (1 s settle + about 4 s); `fw_bcast=0` = old per-chip path (#26) |
| I2C clock | 100 kHz | 100 kHz | `MODE_400` gives about 190 kHz and every device behind the mux NAKs (bench 2026-11-23, #158) |
| Reset line | CCA GPIO 9 pulse before the load | `fw_reset` off / on / pulse | #26 |

## Firmware guard (#175)

- `fw_check_ms` (default 20000 = stock's about 20 s, poe.md section 4 step 10; 0 = off): every period reg `0x75` of each chip with a running PSE is read; not 0xaa (or no answer) = firmware lost.
- Recovery = `fw_reset=pulse` for all 12 chips (reset, broadcast reload, rebind), up to 3 attempts (stock: 3 retries, poe.md section 4 step 7); log `firmware lost` / `attempt n of 3` / `firmware recovered`. No check runs while a recovery is in progress.
- Ports enabled only through sysfs are lost with the rebind; `enable_ports` applies again. Bench 2026-11-23: raw reset pulse on GPIO 9 -> detected on the next check, all 12 chips reloaded in about 5.4 s, cameras delivering.
- Not covered: a probe that finds only some chips without firmware still broadcasts without a reset first (#176).

## Boot enable stagger (#165, #150)

- `enable_stagger_ms` (default 200 = stock poed `stagger_ms`, poe.md section 2; 0 = all at once): `enable_ports` are not enabled in the probe loop but by one worker, one port every 200 ms in front-port order across all chips (48 ports = about 9.6 s).
- Before each port the measured total (`bcm_watch`, `power_limit_mw`, default 436 W) is checked: at or over the limit the port and all still pending ports are blocked (log `boot enable: measured ... >= budget`), enable them by hand to retry.
- Bench 2026-11-23: module reload with all 48 enabled: about 5 ports per second rise, 33 of 48 after 7 s; cameras delivering. The over-budget branch is not exercised (two cameras only, about 4 W).

## Chip temperature (#179)

- hwmon per chip: `temp1_input`, `temp1_max` = stock alert limit of that chip (PoE-01..12 = 75,75,75,80,85,85,80,75,75,75,70,65 C, docs/board.md), `temp1_max_alarm`. The power scan logs a warning when the die reaches / leaves the limit.
- `temp_shed_c` (default 0 = off): when a chip reaches this many degrees C all its ports are shut and blocked (enable by hand after it cooled). TCUT shutdown stays chip-side.
- Bench 2026-11-23: chips 45-59 C idle (two cameras), limits as above, no alarm; `temp_shed_c=56` shut and blocked the ports of the chips at 57 C within a scan.

## Class-based budget (#154, `class_budget=1`, default OFF)

- Off: nothing changes (flat 30 W reservation per enabled port, measured watcher). On: the power scan (`bcm_watch`) reads 0x0c..0x0f of a chip that has a powered port (4 extra bytes, no clear-on-read register) and sums the 802.3at PSE output per detected class.
- Class power: class 1 = 4 W, 2 = 7 W, 3 and 0 = 15.4 W, 4 = 30 W. Status nibble not 4 (detect not good) or class bits undefined = 30 W (never under-reserve).
- Limits: `class_limit_mw` (default 436000, 0 = off), `class_card_mw` (default 0 = off; chips PoE-01..06 = card 0, PoE-07..12 = card 1; split unmeasured). `class_total_mw` = last sum.
- Over a limit: the port with the highest shed value is shut and blocked (`blocked_class_budget` in `portN_status`), repeat until under. Shed value = front port number (port order: highest port number goes first); DT `brcm,port-priority = <p0 p1 p2 p3>` per chip overrides (higher value = shed first, ties: newest powered).
- Block is cleared by `portN_enable` = 1 (as for the measured watcher), no automatic retry.
- Limits of this mode: the chip is in auto mode and powers a port by itself on classification; the driver can only shut a port after the scan sees power-good + class (<= `power_poll_ms` + scan time, 1 s default). It never raises power or enables a port. Pre-power refusal needs semi-auto (reg 0x12 field 2 + push reg 0x19, both unused by stock, firmware `st_power_request` handles semi, unverified): future step, not implemented.
- DT budget (regulators, 1440 W) and `budget_mw` are independent of this and keep reserving 30 W per enabled port; with a real 436 W DT budget the 15th enable would be refused at enable time, so leave the DT budget at 1440 W while using the class budget.
- Host tests: `scripts/poe_harness.py` scenarios `class_*` (48 class 1/2 fit, 15th class-4 port shed, class 0 / unknown, DT priority, card cap, block clear).

## ethtool --set-pse / --show-pse (#155, `us48_cmic pse_attach=1`, default OFF)

- Corrects section 2: the ge ports DO have a `phy_device` (phylib MDIO buses `us48_cmic_mdio.c`, `phy_connect_direct` in `us48_phy_connect`). What was missing: `phydev->psec` is set only by `fwnode_mdiobus_register_phy()` for a DT child of an MDIO bus carrying `pses`. `us48_cmic` registers its buses without DT children, and `phy_mask` would be forced to ~0 by `of_mdiobus_register`, so all 48 PHYs would have to be listed.
- Rejected: `pses` on MDIO PHY nodes. The PHY registration would return `-EPROBE_DEFER` until `bcm59111` registered its PIs, so the network would wait for the PoE firmware load (about 5 s) and never come up when `bcm59111` fails.
- Implemented: `of_pse_control_get(port_node, phydev)` at `us48_phy_connect` (ndo_open) and `pse_control_put` at `us48_phy_disconnect` (ndo_stop), only with `pse_attach=1`. Not-yet-registered PSE = info line, retried at the next open. DT: patch 0038 (`scripts/poe_dts_pses.py`) labels the 48 PIs `pse_pi_<front>` and adds `port@<hex front>` nodes `{ reg; label = "geN"; pses }` in the unit 0 `ethernet-ports` and the unit 1 `cmic` node (looked up by `us48_port_node()`).
- Limits (kernel structure, not fixable in the driver):
  - ethnl reaches the PSE through `netdev->phydev` / the PHY topology, both filled only while the PHY is attached = port open. `--show-pse` / `--set-pse` on an admin-down port fails; sysfs `portN_enable` stays the control for down ports.
  - A held `pse_control` takes `try_module_get(bcm59111)`: `rmmod bcm59111` (module-reload tests, `fw_reset`) fails while any attached port is open.
  - `pse_control_put` of the last reference calls `regulator_disable()` when the core's `admin_state_enabled` is set (initialised from the chip, so 1 for every boot-enabled port): closing a port may cut that PI through the regulator, or log an unbalanced disable. Unverified, board test below.
  - The core's own enable path (`regulator_enable` -> `pi_enable`) runs `bcm_pi_enable` under `pcdev.lock` as the driver expects; the DT `vpwr-supply` budget and `budget_mw` apply to it as for sysfs.
- Board test (needs the 0038 DT in the kernel = RAM boot/flash, then module reload with `pse_attach=1`): with the bench PD on a port, `ip link set geN up`, `ethtool --show-pse geN` (admin, power status, class), `--set-pse geN c33-admin-control disable/enable` (PD loses / regains power, `portN_status` follows), then `ip link set geN down` and check the PI state and dmesg for a regulator warning; `rmmod bcm59111` must fail while a port is up and succeed after all are down. Scope: PHY attach path = full regression per CLAUDE.md only if `pse_attach` is made default.

## Event path (#148, `int_poll_ms`, default 0 = OFF)

- Why not an IRQ: `us48_cca_gpio` has no irqchip; the ChipcommonA interrupt (SPI 91) is shared with the UARTs. An irqchip written without a board could storm a shared line, so the INT pin is read as a level instead (one MMIO read of CCA DIN per poll, non-clearing).
- Pins: card 0 = CCA 8, card 1 = CCA 1 (stock handler `0x1087680`, poe.md 8), active low. DT `int-gpios` on the first chip of each card (PoE-01, PoE-07; mainline 0039, `scripts/poe_dts_pses.py --int`). The chip registers read are listed below.
- Flow per card worker (`bcm_card_event`, every `int_poll_ms`): pin low -> for each of the card's 6 chips read `0x00`; bit 1 (power good) -> read `0x03`, bits 7:4 = port; bit 2 (disconnect) -> read `0x07`, bits 7:4 = port. Counts go to sysfs `events` (`pwr_good a b c d disconnect a b c d int_polls N handled N`). A handled event kicks the power scan at once (LEDs, measured and class budget react within the event instead of up to `power_poll_ms`).
- Never read: `0x05`, `0x09`, `0x0B` (clear on read, poe-fw.md 4). INT bits other than 1/2 (TCUT/TSTA/SUP) are logged once per chip and left alone: INT stays low, the worker backs off (x2 per poll after 10 idle polls, to 1000 ms) instead of storming; a handled event resets the period.
- Period: 100 ms suggested = a third of the firmware's 300 ms disconnect timer (poe-fw.md 11); 12 chips x 1 byte only while INT is low, one GPIO read otherwise.
- Not done: `PSE_EVENT_*` notification to the pse core (`devm_pse_irq_helper` needs an IRQ number), and the core's dynamic budget strategies that depend on it.
- Host tests: `scripts/poe_harness.py` scenarios `event_*` (idle = pin read only; one 0x03/0x07 read per event; card separation; 20 plug cycles with no missed event; unhandled INT bit backs off and never touches 0x05/0x09/0x0B; unbind stops the worker).
- Board test (needs DT 0039 in the kernel = RAM boot, then `insmod bcm59111 ... int_poll_ms=100`): bench PD (#28) on one port; `cat events` before / after unplug + plug: one `pwr_good` and one `disconnect` count per change; idle ports: `int_polls` stays 0; 20 plug cycles = 20 + 20 counts; I2C trace or `rd` accounting shows no read of 0x05/0x09/0x0b; fans quiet, board reachable.

## PoE policy with `pse_attach=1` (#155, Dan 2026-12-13)
- Admin-down of a front port cuts that port's PoE; admin-up restores the PI admin state held before (`us48_poe`, `us48_cmic_poe.h`).
- `us48_pse_put` at ndo_stop: reads the admin state (`pse_ethtool_get_status`), records it per port, then `pse_control_put` (pse core `__pse_control_release` calls `regulator_disable` when the core's `admin_state_enabled` is set = the disable).
- `us48_pse_get` at ndo_open: new control re-reads the PI from hardware; if the recorded state was enabled, `pse_ethtool_set_config(enable)`. A PI disabled by ethtool/sysfs before the stop is recorded off and stays off. First open: nothing recorded, nothing restored.
- Module removal: `us48_remove_common` sets `u->removing`; the put runs under `bcm59111_pse_hold(true)` (resolved with `symbol_get`, no load-order dependency), `bcm_pi_disable` returns 0 without a register write while held. No PoE change on any of the 48 ports.
- Harness: scripts/poe_harness.py `poe_*` scenarios run the bcm59111 side plus a model of the cmic hooks (shared pure logic in `us48_cmic_poe.h`); the real hooks need the board.
- Not covered: PI changed by sysfs while the port is down is not tracked (restore uses the state recorded at the stop).
- Default: `pse_attach` stays 0 until the board test below passes.
- Board test (camera on ge3 = PoE-01 port 3; chips `i2cget -f -y {7,8} 0x28..0x2d 0x12`, expect 0xff):
  1. `ip link set ge3 up`; `ethtool --show-pse ge3` = enabled, delivering.
  2. `ip link set ge3 down`: `port3_status` disabled, 0x12 on that chip loses port 3 (0xcf); other ports unchanged.
  3. `ip link set ge3 up`: PoE back (`delivering` within the detect time), 0x12 = 0xff.
  4. `ethtool --set-pse ge3 c33-admin-control disable`; `down`; `up`: stays disabled; `enable`: delivering.
  5. With all ports up/down mixed, `rmmod us48_cmic; modprobe us48_cmic pse_attach=1`: all 12 chips 0x12 = 0xff (or the previous value), camera never loses power, no dmesg warning ("bcm59111_pse_hold missing").
  6. `rmmod bcm59111` refused while a port is attached (expected).
