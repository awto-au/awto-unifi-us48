# CMIC hardware linkscan (#227)

Code: `kernel/us48-cmic/us48_cmic_linkscan.c`. Copper ports only; xe/SFP stay on their polls (no GPIO IRQ for MOD_ABS/LOS).

## Modes (`us48_cmic.linkscan`, 0444)

- `0` (default): phylib polls each PHY once a second. Linkscan code does nothing.
- `1`: the CMIC scans BMSR bit 2 of every attached copper PHY; a change raises `IRQ_STAT1.PHY_LINKSCAN_LINKSTATUS_CHD` (bit 3) and the handler calls `phy_mac_interrupt()`. The phylib poll stays.
- `2`: interrupt only, plus a 5 s `phy_mac_interrupt()` backstop per PHY; PHYs get `PHY_MAC_INTERRUPT`, cable test still polls (`PHY_POLL_CABLE_TEST`).
- phylib stays the source of link/speed/duplex in every mode; adjust_link, MAC up/down and the carrier-off L2 flush are unchanged.

## Hardware

| item | value / address | source |
|---|---|---|
| `CMIC_MIIM_SCAN_CTRL` | `0x11008`, `0x30001000` + `MIIM_LINK_SCAN_EN` b0 | regdb; stock value [init-phases-u0.md](init-phases-u0.md) |
| `CMIC_MIIM_AUTO_SCAN_ADDRESS` | `0x11010`: reg 1 (BMSR), bit 2 | IEEE 802.3 22.2.4.2 |
| `CMIC_MIIM_SCAN_PORTS_0` / `LINK_STATUS_0` | `0x1103c` / `0x11018` | regdb |
| `INT_SEL_MAP_0`, `BUS_SEL_MAP_*`, `EXT_PHY_ADDR_MAP_*` | `0x11060`, `0x1106c`+, `0x11094`+ | regdb |
| interrupt | unit 0: `us48_cmic_irq` hwirq 3; unit 1: shared PCIe INTx via `CMC0_PCIE_IRQ_MASK1` b3 | regdb |

- **Every scan register is indexed by physical port** (`port_cfg.phys`), not logical: OpenBCM `link.c` `_soc_link_scan_ports_write` and the bus/address map code use `port_l2p_mapping`, no offset on HR2.
  - Logical indexing looked right on unit 0 only by accident: ge1 (lport 2 / phys 9) and ge8 (lport 9 / phys 2) were both up. On unit 1, ge32 (lport 9 / phys 2) never showed link (#227).
- Scan and software MIIM share one master: `bcm_cmic_unit.miim_hold` clears `LINK_SCAN_EN` and waits for `MIIM_SCAN_BUSY` (bound: 26 us per scanned port x1.25) around each software access.
- Storm stop: `STAT1` b3 still set after `CLR_LINK_STATUS_CHANGE` 3 times in a row -> scan off, error logged.

## Debug

- `/sys/module/us48_cmic/parameters/linkscan_stats`, per unit: `ports`, `hw`, `phylib` bitmaps (bit = physical port), irq / change / kick / stuck / busy-timeout counts, `SCAN_STATUS`. `hw` = `phylib` on every scanned port when the scan works.

## Measured

- 2026-12-11, rc6 normal, `switchdev_test linkdown` (far end ge17 admin down): ge8 link down +1001 ms with `linkscan=1` vs +1215 ms polling. The far PHY's own link-loss detection dominates (#227).
