# Security / hardening audit (#61)

- Scope: mainline image (kernel config, rootfs, switch plane, boot chain). Offline audit 2026-12-10; nothing run on the board, no kernel build.
- Threat model: lab/test unit on the house LAN; no untrusted local code; debugging access (`/dev/mem`, debugfs, serial root) is a feature (CLAUDE.md).
- Applied changes: none. Every kernel option below costs CPU on the datapath or changes memory layout and could not be build- or boot-tested offline; all are proposals.
- Severity: high = remote/unauthenticated reach or silent takeover; med = local escalation / lateral reach on the LAN; low = hardening depth.

## Findings

| # | Sev | Item | Where | Fix proposal |
|---|---|---|---|---|
| 1 | med | Management (ssh :22, root, key-only) reachable from every bridged port: ge2..ge48, xe49/xe50 (br0 has 192.168.25.210) plus ge1 | `mainline/rootfs/overlay/etc/rc.d/S06us48-bridge:34`, `S20dropbear:7` | nft input chain (module + `nft` already staged): accept tcp/22 only from the management subnet/ports, drop rest; or bind dropbear `-p 192.168.25.207:22` only. Decision needed: management-only-on-ge1 vs any port (stock was any port) |
| 2 | med | No packet filter at all; every local service (ssh, lldpd socket is unix only) is open to any VLAN-unaware bridged host; CPU port has no rate limit, so a flood from any front port reaches the CPU | `mainline/us48_defconfig` (NF_TABLES=m, nothing loaded), `docs/cpu-port-policy.md` | CPU-port per-CoS meters (#71, decoder in docs/cpu-port-policy.md); `nft` input ratelimit on tcp/22 syn as interim |
| 3 | med | Root shell on serial console without login (`askfirst`), no shadow file, `root:x` | `mainline/rootfs/overlay/etc/inittab:3`, `etc/passwd:1` | Accept: physical access = root (also JTAG, uboot prompt). Only change if the unit leaves the lab. Dropbear `-s -g` already blocks password/root-password ssh |
| 4 | med | `STRICT_KERNEL_RWX` / `STRICT_MODULE_RWX` not set (`allnoconfig` base turns every unlisted symbol off): kernel text and rodata writable | `mainline/us48_defconfig` (absent) | Add `CONFIG_STRICT_KERNEL_RWX=y`, `CONFIG_STRICT_MODULE_RWX=y` to base. Near-zero runtime cost; section alignment pads the image (check against the flash slot size). Needs one boot test, so not applied |
| 5 | med | `STRICT_DEVMEM` off, `/dev/mem` (DEVMEM=y) full physical RW incl. kernel RAM; busybox `devmem` applet on | `mainline/us48_defconfig:69-70`, `mainline/rootfs/busybox.config:794`; 59 scripts reference `/dev/mem`/`devmem` | Trade-off, keep: scripts need MMIO access (SoC registers, switch). Mitigation only: debug profile keeps it, a future `release` profile sets `STRICT_DEVMEM=y` + `IO_STRICT_DEVMEM=y` (MMIO then needs a driver or `/sys` path). Dan decides |
| 6 | med | Spectre v2 mitigation off (`HARDEN_BRANCH_PREDICTOR`, `HARDEN_BRANCH_HISTORY` unset); A9 is v2-vulnerable | `mainline/us48_defconfig:17-19` | Documented decision (no untrusted code, BPIALL cost). Keep; revisit only if untrusted users/containers appear |
| 7 | low | A9 errata not enabled beyond 430973/720789/754322/775420/814220 (+4 PL310): 742230, 742231, 743622, 751472, 761320, 764369, 794072, 845369 are absent. Which apply depends on the core revision (read MIDR on the board), not known offline | `mainline/us48_defconfig:21-29` | Read MIDR (`/proc/cpuinfo` CPU variant/revision), enable the ones whose range covers it. 743622/751472/742230 touch the DMB/memory-barrier path: measure datapath after enabling. 764369/761320 are SMP-only (SMP off), n/a |
| 8 | low | Stack protector, FORTIFY_SOURCE, HARDENED_USERCOPY only in the debug profile; normal profile has none | `mainline/us48_debug.config` (STACKPROTECTOR_STRONG, FORTIFY_SOURCE, HARDENED_USERCOPY) vs `us48_normal.config` | Cheap candidates for base: `HARDENED_USERCOPY`, `FORTIFY_SOURCE`, `STACKPROTECTOR_STRONG` (the last costs some CPU in the cmic RX path). Measure before moving to base |
| 9 | low | No module signing; `MODULES=y`, `MODULE_UNLOAD=y`. Module reload is a standing workflow | `mainline/us48_defconfig:78-79` | Keep unsigned (reload workflow). With serial root and ssh root this adds no barrier |
| 10 | low | debugfs mounted at boot in every profile when present; debug profile has KALLSYMS_ALL, KPROBES, FTRACE, PERF_EVENTS, MAGIC_SYSRQ, IKCONFIG_PROC, DEBUG_FS_ALLOW_ALL | `mainline/rootfs/overlay/etc/rc.sh:5`, `mainline/us48_debug.config` | Debug profile: keep. Normal profile has none of these set (base has no DEBUG_FS/KALLSYMS), so nothing to change |
| 11 | low | `kptr_restrict` / `dmesg_restrict` / `perf_event_paranoid` / `unprivileged_bpf` not set anywhere; all processes are root so no effect today | `mainline/rootfs/overlay/etc/rc.sh` | No action; add sysctls only if non-root users appear |
| 12 | low | busybox: `nc` with `-l` server, `tftpd`, `su`, `login`, `sulogin`, SUID support compiled in; none started by any rc script (no inetd/telnetd/httpd/ftpd) | `mainline/rootfs/busybox.config:31,953-955,990,557,550` | Not listening, so no exposure. Optional: drop `TFTPD`, `NC_SERVER` if unused (check scripts first) |
| 13 | low | Open listeners at boot: only dropbear tcp/22. lldpd listens on L2 (LLDP frames from every front port, privilege-separated to `_lldpd`) | `S20dropbear`, `S07us48-lldpd:12` | Accept. lldpd parses untrusted frames from all ports as root-forked parent + `_lldpd` child; restrict with `-I` list already; consider a port allow-list |
| 14 | low | Dropbear: key-only, root only, port forwarding enabled (no `-j -k`), host key persisted in `/config` (jffs2, world-readable perms not enforced by script) | `S20dropbear:3-7` | Add `chmod 600` on the host key after `dropbearkey` (dropbearkey already writes 0600; verify). Add `-j -k` only if tunnels are not used by scripts. Two keys in `rootfs/authorized_keys` (dan@selwyn, claudia@selwyn): intended |
| 15 | low | IP forwarding/rp_filter/redirect sysctls left at kernel defaults; STP on br0 but no BPDU guard / loop protection on edge ports (bridge blocks loops, but a rogue BPDU can retake the root) | `S06us48-bridge:10` | Set `bridge` root guard (`brctl`/`ip link set ... type bridge_slave guard on root_block on`) on edge ports if the unit is exposed to untrusted ports |
| 16 | low | No `/config` integrity: jffs2 holds host key and `us48-ports-solo`; anyone with serial/ssh can write it | `rc.sh:18-23` | Accept (root = full control) |

## Boot chain

- No secure boot. `docs/autochain.md`: uboot-1 (stock) runs `bootcmd=sf probe ...; sf read ...; bootm`, `bootdelay=0`, `verify` unset: `bootm` checks only the data CRC (a CRC is integrity, not authenticity). Anyone with flash access (SPI clip, JTAG, serial recovery) can replace the image. Sev med, accepted: recovery via JTAG is a requirement (docs/autochain.md "No serial escape"); no fix proposed.
- `bootdelay=0` removes the uboot-1 prompt, which is also a hardening plus (no console abort of autochain).
- u-boot env (`mtd1`/`u-boot-env` 0xc0000) is unsigned; a bad CRC makes uboot-1 rewrite defaults and boot stock. Sev low.
- awto-uboot (uboot-2) has a TFTP prompt: an attacker on the management LAN who can reach uboot-2 during RAM boot can feed an image. Sev low (only on manual RAM-boot path, not normal boot). Proposal: keep as is; lab LAN only.

## Switch plane

- Management reachable from all ports: finding 1. Mgmt addresses: ge1 192.168.25.207 (`S04us48-net:28`), br0 192.168.25.210 (`S06us48-bridge:34`).
- CPU-port exposure: no meters applied; flooding any port at line rate (broadcast/unknown-unicast to CPU, ARP, LLDP) reaches the CPU and the single A9. Stock programs per-CoS meters on port 0 (decoded in `docs/cpu-port-policy.md`); granularity source for HR2 unknown there. Tracked in #71. Sev med.
- Bridge is VLAN-unaware, STP on (loop safe), HW storm control per port, opt-in, BC metering unverified (#221, [storm-control.md](storm-control.md)), no port isolation, no 802.1X/MAC lock. Sev low for a lab unit.
- IPv6 disabled on all ports (`S04`, `S06`): smaller RA/ND attack surface. Positive.

## Decisions for Dan

- Restrict ssh/management to ge1 (or subnet) with an nft input chain? Default on boot, or opt-in file like `/etc/us48-no-*`.
- Add `STRICT_KERNEL_RWX` + `STRICT_MODULE_RWX` to base (one boot test needed).
- Read A9 MIDR on the board to settle which ARM_ERRATA_* apply (finding 7).
- Normal-profile hardening (finding 8): accept CPU cost of stack protector/usercopy/fortify, or keep debug-only.
- `/dev/mem`: keep as is (recommended) vs a future release profile (finding 5).
