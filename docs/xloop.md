# Cross-unit cable (front 24 <-> 25)

- Cable: front 24 (unit 0, octal PHY, `ge24`) <-> front 25 (unit 1, GPHY, `ge25`). hwdb field `xloop_peer` (`hwdb/board/ports.toml`), accessor `hwdb.lite().xloop()`; lint: reciprocal, different units, never also `loop_peer`. Link state: `scripts/cabling.json`.
- Second path between the chips next to HiGig. Bridging both ends in one bridge = loop (HiGig + cable): `xloop_test.py` refuses it in `join()`.
- Other bench cables: unit 0 loop 16 <-> 17, unit 1 loop 40 <-> 41 (`hwdb.loops()`).

## `scripts/xloop_test.py <preflight|bpdu|traffic|move|all> [--apply]`
- Dry-run by default (prints board commands, no ssh). Log `tmp/logs/xloop_test.log`. Guards: board deadman, pps/CPU sampler on bridged steps, temps, teardown always.

| Step | Setup | Proves |
|---|---|---|
| preflight | read only | carriers, equal speed, unbridged, private PORT_TAB on both units |
| bpdu | `xlA{ge24}` + `xlB{ge25}`, STP on | BPDUs cross the cable between two units' HW blocking states; one root; STG 3 on both units |
| traffic | ge24/ge25 each in a netns, 10.48.40.1/.2 | cross-unit wire path: 20 pings each way, 0 loss; TCP Mbit/pps each way; GRPKT/GTPKT, no egress drops |
| move | `xlx{ge24, ge41}` (HiGig), hosts ge25 and ge40 in netns; one MAC sent from ge25, ge40, ge25 | L2X on both units follows port + module id; bridge fdb `dev` follows; no stale entry after teardown |

- move: unit that owns the port holds {MODULE_ID = its unit, PORT_NUM = lport}; peer unit expected to hold the same pair (HiGig destination, as the static case in `xunit_static_fdb_test.py`, #202). Peer expectation not yet observed on the board.
