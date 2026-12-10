# A9 clock sweep under Linux (#17)

- Variant images: `python3 scripts/build_uboot.py --cpu-mhz N` -> `tmp/uboot/us48-uboot-cpuN.bin` (build dir `tmp/uboot-build-cpuN`).
  - Sets `CONFIG_US48_CPU_MHZ=N` + `CONFIG_US48_CPU_REENTRY=y` (N 1000..1999, relock path).
  - REENTRY relaxes the E0 gate (fid 6/7, any start rate) so the image can be chain-booted from the flashed 1550 awto-uboot; the E2 sequence goes via fid 2.
  - RAM boot only; never flashed (cold entry is at 400).
- Step: `python3 scripts/cpu_sweep.py N` = cold power-cycle (`autochain_boot.py`), `u2_ramboot.py` variant, `dev.py u2-boot --from tftp` mainline, 60 s dmesg/console watch, 10 s md5 stress on a tmpfs, temperatures.
- Results: `tmp/logs/cpu_sweep.log`; tables below.
- Emergency (fan quiet rule, [fan.md](fan.md)): die >= 95 C or LM75 >= 80 C -> `pwm1` 255, stop.

## Results (RAM-only, US-48-500W test unit)

### Boot benchmark (2026-11-14, `scripts/clock_sweep.py`, mainline kernel0 from uboot-1, CCU switched before `bootm`)
- Cache-resident integer loop, 20000 passes, host wall clock around ssh, crc 226c6015 at every clock.

| ARM MHz | s (3 runs) | speedup vs 400 | result |
|---|---|---|---|
| 400 | 7.59 | 1.00 | pass |
| 1000 | 2.98 | 2.55 | pass |
| 1400 | 2.12 | 3.58 | pass |
| 1550 | 1.89 | 4.00 | pass |
| 1600 | - | - | no boot (x2) |

- 300 s busy loop + md5 soak stable at 800/1000/1200/1400; die u0 peak 78 C at 1400 (PVTMON).

### Linux sweep (2026-11-15, `scripts/cpu_sweep.py`, HEAD f9407ad, quiet fan, cold cycle per step)

| ARM MHz | 60 s watch | 10 s stress (48 MiB tmpfs cp+md5) | die max | result |
|---|---|---|---|---|
| 1000 | clean | ok | 95.8 C | pass |
| 1200 | clean | ok | 94.6 C | pass |
| 1400 | clean | ok | 94.6 C | pass |
| 1550 | `BUG: spinlock bad magic` at 2.2 s | - | - | fail |
| 1550, PL310 L2 disabled (DT) | `BUG: spinlock bad magic` at 5.4 s | - | - | fail |

- 1550 fails with and without L2: L2 is not the weak link. Same step booted and ran the 2026-11-14 benchmark (short run, no memory churn).
- Run value 1000 MHz (Dan 2026-11-15). Raised-clock rule: stays until something fails.
- Throughput vs clock (NAT, memory bound): [clocks.md](clocks.md#measured-results-17).
