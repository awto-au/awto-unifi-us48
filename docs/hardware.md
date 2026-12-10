# US-48-500W hardware

Observed on stock firmware 2026-10-12 (6.3.13 → 7.5.15). Sources: `/proc/ubnthal/system.info`, `/proc/cpuinfo`,
boot log, `/proc/bus/pci/devices`, `/proc/interrupts`, `swctrl port|sfp show`.

## Identity

| | |
|---|---|
| Model / platform | US-48-500W / `US48P500`, system ID `0xeb62`, board revision 6 |
| Base MAC | `80:2a:a8:9c:da:d8` |
| SoC | BCM53344 (Hurricane 2, iProc), ARM Cortex-A9, single core |
| Second switch chip | BCM53346, PCIe `0000:01:00.0` + `.1` (`14e4:8346`) |
| CPU-side PCI | `0000:00:00.0` `14e4:8344`: iProc PCIe root port (no BAR in `/proc/iomem`; I: RC reports the SoC ID) |
| BCM53344 CMIC | AXI `0x48000000-0x4803ffff` (`bcmiproc-cmicd` in `/proc/iomem`), not PCIe |
| RAM | 256 MiB: 128 MiB @ `0x00000000` + 128 MiB @ `0x68000000` |
| Flash | Macronix MX25L25635E, 32 MiB, QSPI (`spi1.0`) |
| I2C | `/dev/i2c-0`, `/dev/i2c-1` static nodes, no kernel adapter; switchdrvr drives the CMIC SMBus ([board.md](board.md#i2c-master-issue-7)) |
| PoE | GPIO IRQs `pse_alarm_int`, `pse_slave_int`, `pse_master_int`; budget reported 436 W |
| Cooling | firmware reports 4 fans, 16 temperature sensors |
| Ports | 48× GbE copper, 4 cages labelled SFP+ 1, SFP+ 2, SFP 1, SFP 2 (stock 49–52); chip, logical port and PHY per port: [port-map.md](port-map.md); current cabling: `scripts/cabling.json` |

- CPU: one Cortex-A9 (ARMv7, MIDR `0x414fc091`) on unit 0, no second core. SCU config `0x19020004` = `0x00000100` (CPU count field 0 = one core, fixed by the MPCore RTL), one processor in `/proc/cpuinfo`; the kernel's `NR_CPUS=2 -> nr_cpu_ids=1` RCU line is benign. CoreSight IDs answer at `0x19011000/2000/3000` only (probe 2026-11-13, #53). The other Cortex-A9 is a2 on unit 1 ([a2.md](a2.md), driver #54).
## Interface rates: rated | board | run | gap (rule: run at rated max)
| Interface | Rated max | Board allows | We run | Gap reason |
|---|---|---|---|---|
| QSPI flash MX25L25635E (read) | 1 I/O 80 MHz (fast read, 8 dummy), 2 I/O 70 MHz, 4 I/O 70 MHz (datasheet v1.3, `/vendors/macronix/mx25l25635e/`) | quad works: IO2/IO3 wired, QE already set, data identical to 1-lane (uboot-2 RAM build, #20) | stock: 50 MHz, 1 lane, 3-byte address (`qspi_iproc: 1-lane output, 3-byte address`); uboot-2 same | inherited default, no recorded reason; uboot-2 DT quad read via BSPI, reads then CPU-bound not flash-bound (#20). Linux: BSPI RAF reads, 2.22 MB/s 1-lane (#84); DT `spi-rx-bus-width = <4>` added, BSPI SCK set by boot stage (docs/core-bringup.md Flash read path) |
| CPU | unknown for this SKU (BCM56150 1 GHz) | Linux stable to 1400 MHz | 1000 MHz (stock 400) | run value chosen by Dan 2026-11-15; [cpu-sweep.md](cpu-sweep.md) |
| AXI | unknown (BCM56150-class SKUs 400) | 750 MHz passes, 800 fails | 200 MHz | untuned stock; [clocks.md](clocks.md#measured-results-17) |
| DDR3 | DDR3-1333 (667 MHz) per BCM56150 datasheet | 800 MHz shmoo passes RAM-only | 667 MHz | stock SKU choice; [ddr.md](ddr.md), [clocks.md](clocks.md#measured-results-17) |

- Two-chip split: front 1-24 + 51-52 on the BCM53344, 25-50 on the BCM53346; 2x13G HiGig between them ([board.md](board.md#two-chip-layout)). Native-Linux scans (2026-11-17) confirm 16 integrated copper PHYs and eight external octal PHYs on each unit.
- Do not infer PHY or PoE-controller part numbers from the model name.

## Console and boot

- UART 115200 8N1, stock cmdline `console=ttyS0,115200`.
- Stock `ttyS0` = UART1 (`0x18000400`) = upstream DT `uart1`. Verified in the UniFi 7.5.15 kernel:
  `plat_serial8250_port` table at image offset `0xeed820` lists UART1 then UART0 (`scripts/stock_uart_order.py`).
  Same order as D-Link HR2 GPL `mach-iproc/common.c` — D-Link used as a hint only.
- Front-panel **RJ45 "Console" port**, RS-232 levels (MAX3321 transceiver), Cisco-style: rollover RJ45→DB9 cable
  (or USB↔RJ45 console cable), 115200 8N1, no flow control ([US-48-500W QSG](https://dl.ubnt.com/qsg/US-48-500W_US-48-750W/US-48-500W_US-48-750W_EN.html)).
  No case opening or TTL adapter needed. Current adapter: PL2303 USB-RS232, local on Selwyn (`US48_HOST` unset).
- Internal TTL UART: a 4-pin header on the main board edge beside the U2 (BCM53346) heatsink, silk `3.3` next to a pin-1 triangle (TidalPaladin/unifi-us48-repair board photos, `/vendors/ubiquiti/us-48-500w/photos/`). Pinout, refdes and which chip's UART it carries unknown. Where the MAX3321 sits (main board vs console daughter board) unresolved. No UART0 breakout or JTAG header found. MAX3321 limits the RJ45 path to 460800 (loady); a TTL tap would allow 1.5-3 Mbaud. Unconfirmed, no board work planned.
- U-Boot `usw-v1.1.6.122-gd2310f3e` (was `usw-v1.1.4.115-g14af1ee6`); `loadaddr=0x01000000`,
  `ubntboot=bootm 0x01000000`; `tftpboot`, `bootm` present (no NIC, so `tftpboot` fails).
- U-Boot contains `FATAL:Image is not RSA signed..Aborting` in the ubnt app only; plain `bootm` does not enforce it (our unsigned uImage boots, [uboot.md](uboot.md) §1).
- Stock cmdline also passes `mem=128M@0x0 mem=128M@0x68000000` and `mtdparts=spi1.0:...` (same map as below), `ubnt_active_slot=1`.

## Flash map

| mtd | Offset | Size | Name |
|---|---|---:|---|
| 0 | `0x0000000` | 768 KiB | u-boot |
| 1 | `0x00c0000` | 64 KiB | u-boot-env |
| 2 | `0x00d0000` | 64 KiB | shmoo (DDR training) |
| 3 | `0x00e0000` | 15360 KiB | kernel0 |
| 4 | `0x0fe0000` | 15424 KiB | kernel1 (active after upgrade) |
| 5 | `0x1ef0000` | 1024 KiB | cfg |
| 6 | `0x1ff0000` | 64 KiB | EEPROM (board identity) |

Identical to upstream `bcm53340-ubnt-unifi-switch8.dts`.

## Flash read and 4-byte mode (#20)

- MX25L25635E (32 MiB): no extended-address register (datasheet v1.3, `/vendors/macronix/mx25l25635e/`); above 16 MiB needs EN4B (0xB7) or 4-byte opcodes. 4-byte mode shows in security register bit 2 (RDSCUR 0x2B), cleared by EX4B (0xE9), hardware reset, power-off. A reset (SP805, panic) while in EN4B leaves uboot-1's 3-byte reads wrong: board silent until power cycle.
- uboot-2 `sf read` hang cause: `iproc_qspi.c bspi_set_flex_mode()` divided by `dummy.buswidth` = 0 for plain READ 0x03 -> `__div0` -> `hang()`. Fixed in uboot-port patch 0006: 3-byte mode kept at probe, EN4B only inside a read above 16 MiB, always left via EX4B (verified through RDSCUR), `sf scur` prints RDSR/RDCR/RDSCUR.
- Verified 2026-11-13 (uboot-2 with 0006): `sf scur` 00 after probe; read at `0x1e0000` ok; read at `0x1ff0000` (EEPROM, above 16 MiB) ok, scur 0 afterwards, no aliasing; `reset` -> uboot-1 + stock boot, no power cycle.
- Quad read, uboot-2 RAM build, 2026-11-14 (read-only; `scripts/u2_sfbench.py`, 14 MiB at slot `0x1e0000`, caches off): RDSR 0x40 (QE already 1), IO2/IO3 wired, crc32 of 64 KiB / 1 MiB / 14 MiB identical to 1-lane.

| path (14 MiB) | time | rate |
|---|---|---|
| `sf read` quad (RAF FIFO) | 4.18 s | 3.5 MB/s |
| `sf read` 1-lane (1 MiB) | 0.32 s | 3.26 MB/s |
| BSPI window `cp.l 0x1c1e0000`, quad 0x6b | 2.59 s | 5.7 MB/s |
| BSPI window `cp.l`, 1-lane 0x0b | 6.11 s | 2.4 MB/s |

- `sf read` is CPU/AXI bound: `bspi_read_via_raf` does 2 uncached device reads per 32-bit word. Fix idea: memcpy from the BSPI window (below 16 MiB). `sf probe <hz>` sets only MSPI SPBR, not the BSPI read clock.
- uboot-1 reads kernel0 at about 1.8 MB/s on every boot (uboot-2 `boot-flash`, 14.4 MB image: 8 s, 2026-11-14).
- Linux read path: [core-bringup.md](core-bringup.md#flash-read-path-20-84-item-9).

## Stock firmware

- Image `US.bcm5334x.v7.5.15+17146.260825.0129`, 14107455 bytes,
  sha256 `c50774062dd01e54806433f070618dc3843b4d23d003813a301e0d7427702603`
  ([vendor API](https://fw-update.ui.com/api/firmware-latest?filter=eq~~platform~~US48P500&filter=eq~~channel~~release)).
- Container: UBNT header (268 B) → PART `u-boot` (447118 B) → PART `kernel0` (13659677 B) → `ENDS` + 256 B RSA signature + 4 B pad.
- Kernel: legacy uImage, LZMA, load/entry `0x18000`, Linux **3.6.5** (GCC 6.3.0); LZMA initramfs → 52 MB newc cpio.
- No `IKCFG_ST` config or DTB in the kernel (board is machine-ID, not DT).
- Proprietary modules: `linux-kernel-bde`, `linux-user-bde`, `ubnthal`, `gpiodev`, `ubnt_common` (vermagic `3.6.5 SMP mod_unload ARMv7`).
- `scripts/verify_firmware.py` checks vendor sha256/size/version, UBNT + PART CRCs, uImage CRCs; does **not** verify the RSA signature.
- Upgrade path used: `fwupdate.real -c -d` (check), then `/usr/etc/syswrapper.sh upgrade2` → wrote mtd0 + mtd4; mtd3 left as-is.

## Stock control path

```
swctrl / UniFi agent → libubnt → FastPath RPC (Unix datagram, /var/run/fastpath/) → switchdrvr
  → linux-user-bde / linux-kernel-bde (CMIC: AXI unit 0, PCIe unit 1) + ubnthal / gpiodev → PoE, sensors, fans (MSPI board CPLD/IO)
```

- Management `eth0` = `tun` device (`/sys/class/net/eth0 → devices/virtual/net`), no MAC driver, no AMAC IRQ in `/proc/interrupts`. switchdrvr moves CPU frames between the fabric (CMIC packet DMA, IRQs 194/218 `linux-kernel-bde`) and the tun. Live, stock 7.5.15, 2026-10-13. C.
  - → No management network without the switch SDK; a Linux mgmt port needs switch init + CMIC DMA driver.
- Internal CLI (FastPath, `(UBNT) >`, `enable`, `show environment`): `127.0.0.1:23`, paced input needed (`tmp/logs/stock_cli.log`, tool `scripts/stock_cli.py`). A second loopback listener `127.0.0.1:2222` exists, purpose unidentified (us48-20261112-155058.log:44185; `:23` at :44188).
- `swctrl stp show` unsupported on 7.5.15.
- No soft power-off: stock `northstar_poweroff` (`0xc0022ed4`) is one `b .`; `poweroff`/`halt` hang the CPU with PoE, fans and switch chips powered. No PMIC or power-enable GPIO known; only reset is wired (`northstar_restart`: DMU `0x1803f200` bit 1). True power-off = switched outlet.

## Backups

- `scripts/backup.py` (read-only, verified). Snapshots taken 2026-10-12 in `private/backups/`: `20261012T033725Z` (6.3.13), `20261012T055324Z` (7.5.15). Not committed.

## Unit 1 (BCM53346) MDIO scan (2026-11-13, `scripts/mdio_scan_u1.py`, #31)
- Clause-22 ID1/ID2, PHY 0-31, internal buses 0-3 and external buses 0-2 via unit 1's own CMIC MIIM (uboot-2). C
- Internal bus 0: 16 PHYs at 1-4, 6-9, 11-14, 16-19, ID `0x600d:0x85b0` (integrated GPHYs). C
- External bus 0: 8 PHYs at 20-27, ID `0x600d:0x845b` (external octal PHY). 16 + 8 = 24 copper ports = front 25-48. C
- Internal bus 1: `0x600d:0x8770` at 2, 4, 6, 8; `0x0143:0xbff0` at 17 and 31 (SerDes/other internal devices; not identified). C
- Internal buses 2-3, external buses 1-2: no response. C
- Same shape as unit 0 (16 integrated + one external octal PHY).

## Unit 1 (BCM53346) I2C / SPI / GPIO probe (2026-11-13, `a2ctl i2c-scan`, #31)
- CCB I2C controllers at AXI 0x18038000 and 0x1803b000: registers respond (CFG accepts enable, TIM_CFG 0x19003200), but a quick-write probe never completes for any of 117 addresses (start/busy stays set past 5 ms). Inconclusive, not "no devices": pins may be unmuxed or the bus held low. Board I2C is driven from unit 0's CMIC SMBus (docs/board.md), so unit 1's own I2C is probably unused. C
- QSPI window 0x1c000000 reads all zero and BSPI register 0x18027000 = 0x401: no flash answering on unit 1. C
- ChipcommonA GPIO input (0x18000060) = 0x00000fc3, output and enable registers (0x64, 0x68) = 0. C
- Not done: unit 1 CMIC SMBus scan, MSPI JEDEC read, UART, pinmux decode.

## Second chip (BCM53346) copper PHY bring-up (2026-11-13, `scripts/phy.py`, #31)
- After the reset into uboot-2 every one of the 24 copper PHYs reads BMSR 0x79c9 (link down); the integrated GPHYs have BMCR 0x1940 = POWER_DOWN set. C
- Minimal bring-up: BMCR = 0x1340 (clear power-down, AN enable, restart AN, FD) on internal bus 0 PHY 19 -> link up in ~5 s, partner ability 0x4de1 (100BASE-TX FD) = the camera on front 40. So front 40 = internal bus 0 address 19; the 16 integrated GPHYs (1-4, 6-9, 11-14, 16-19) are most likely fronts 25-40 in order, the octal PHY (external bus 0, 20-27) fronts 41-48 (I, only 19 verified). C (19), I (rest)
- Stock (swctrl, same day): port 1 up 1G, port 40 up 100M, port 49 up 10G (DAC to sw1 lan3), 50-52 down.
- SFP cage inventory (`swctrl sfp show`; modules hot-swapped between captures): 49 CISCO-JPC `P3410UD05000-1` DAC; 50 FS `SFP-10GSR-85` 10GBase-SR; 51 CISCO-FINISAR `GLC-SX-MM` (swctrl prints 10GBase-LR, wrong for an SX part), later AVAGO `AFBR-57F5AMZ-E3` (compliance Unknown); 52 FS `SFP-10GSR-85`. us48-20261113-132714.log:6977-6979 (49, 51 only), us48-20261113-212632.log:9-12, us48-20261113-213759.log:8-11.

## Offload engines on the HR2 die (#29, regdb `regdb/hr2_regs.tsv`, 2026-11-15; presence C, function I, nothing run on board)
- Each unit has its own copy (same die).
- PL330 DMA-330 at `0x18020000` (CR0 +0xe00), 8 channels, IDM wrapper `dmac_idm.RESET_CONTROL` (`0x18114800`) resets to 1 (held in reset): release before use (9fb3678, #84). Upstream `pl330` (dmaengine). C
- RNG at `0x18033000`: iProc/NSP layout (CTRL +0, STATUS +4, DATA +8), served by `bcm2835-rng` (`brcm,bcm-nsp-rng`). Not RNG200 (`iproc-rng200` wants FIFO at +0x20). C
- PKA at `0x1803a000` (control/status, data in/out, SCA LFSR seed): RSA/ECC modular math; no upstream driver known. C (regs), I (function)
- AMAC (GMAC0) at `0x18022000`: upstream `bgmac`; not wired on this board as far as known, stock never uses it ([prior-art.md](prior-art.md) chip family).
- Absent (no regdb registers): symmetric crypto (no SPU/AES/SHA), RAID/XOR (only BSPI flash-read scrambling), general CRC engine (CRC only per frame in the MACs). A9 (ARMv7) has no CRC32/crypto instructions and no NEON/VFP on this SKU. C
- Switch side (CMIC): packet DMA (in use), table DMA / SLAM and FIFO DMA for tables and counters.
- Full per-block map: [hwdb-map.md](hwdb-map.md) (generated from `hwdb/`).

## Bus fuzz scope (#31, Dan 2026-11-15)
- Reads: per device found, every register offset (0x00-0xff, 16-bit pointer where the part has one): which answer, constant vs changing, diff against datasheet and stock traffic. SPI read-capable chips: read opcodes only (flash JEDEC/SFDP/status/OTP read side).
- Write-only board-IO chains (fan/LED/PoE mode) are capture-only.
- Writes: never on BCM59111, SPI flash, EEPROM partition, SFP modules, fan/PoE chains without a per-device OK from Dan. Default-allowed only on scratch targets (a2/unit 1 local blocks, no external effect) and registers fully read-back-visible and reversible.
- Scan results so far: unit 0 I2C [board.md](board.md) "Mainline scan"; MDIO both units board.md + above; unit 1 SMBus, MSPI JEDEC, UART, pinmux decode, ChipcommonB I2C (hangs `i2cdetect`, pads unrouted) not done.
