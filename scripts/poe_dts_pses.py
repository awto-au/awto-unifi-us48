#!/usr/bin/env python3
"""poe_dts_pses: add `pses` links from the front-port DT nodes to the BCM59111 PIs (#155), from hwdb/board/ports.toml.

Usage: poe_dts_pses.py <dts-file> [--int] [--check]
- --int: also `int-gpios` (cca0 8 on PoE-01, cca0 1 on PoE-07) for the event path (#148).
- Labels every pse-pi@P of chip PoE-NN as `pse_pi_<front>` (front = 4(NN-1)+P+1).
- Adds `port@<hex front> { reg; label = "geN"; pses = <&pse_pi_N>; }` for the 48 copper ports: unit 0 into
  /ethernet-switch/ethernet-ports, unit 1 into the aux node `cmic`/ethernet-ports (nodes read by us48_port_node()).
- Idempotent. --check: write nothing, exit 1 when the file would change. Log: tmp/logs/poe_dts_pses.log.
"""
import re
import sys
import tomllib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _cli import help_guard  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
LOG = ROOT / "tmp/logs/poe_dts_pses.log"


def label_pis(txt):
    out, chip, n = [], 0, 0
    for ln in txt.split("\n"):
        m = re.search(r'label = "PoE-(\d\d)";', ln)
        if m:
            chip = int(m.group(1))
        m = re.match(r"^(\s*)pse-pi@(\d) \{$", ln)
        if m and chip:
            ln = f"{m.group(1)}pse_pi_{4 * (chip - 1) + int(m.group(2)) + 1}: pse-pi@{m.group(2)} {{"
            n += 1
        out.append(ln)
    return "\n".join(out), n


INT_PINS = {1: 8, 7: 1}  # first chip of card 0 / card 1 -> CCA GPIO of the card's INT line (docs/poe.md 8)


def add_int(txt):
    """int-gpios on PoE-01 and PoE-07 (card 0 / card 1 INT, falling = active low), read by bcm59111 int_poll_ms (#148)."""
    for chip, pin in INT_PINS.items():
        if re.search(rf'label = "PoE-{chip:02d}";\n\s*int-gpios', txt):
            continue
        txt, n = re.subn(rf'(\n(\s*)label = "PoE-{chip:02d}";\n)', rf'\1\2int-gpios = <&cca0 {pin} GPIO_ACTIVE_LOW>;\n', txt)
        if n != 1:
            raise SystemExit(f"label PoE-{chip:02d} not found")
    return txt


def port_nodes(fronts, ind):
    t = "\t" * ind
    return "".join(f"{t}port@{f:x} {{\n{t}\treg = <{f}>;\n{t}\tlabel = \"ge{f}\";\n{t}\tpses = <&pse_pi_{f}>;\n{t}}};\n\n"
                   for f in fronts)


def insert_ports(txt, anchor_re, fronts, ind, what):
    if all(f'label = "ge{f}"' in txt for f in fronts):
        return txt
    m = re.search(anchor_re, txt, re.S)
    if not m:
        raise SystemExit(f"anchor for {what} not found in the dts")
    return txt[:m.end()] + port_nodes(fronts, ind) + txt[m.end():]


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) != 1:
        raise SystemExit(__doc__)
    dts = Path(args[0])
    ports = tomllib.loads((ROOT / "hwdb/board/ports.toml").read_text())["port"]
    cu = [p for p in ports if 1 <= p["front"] <= 48 and p.get("phy") in ("gphy", "octal")]
    u0 = sorted(p["front"] for p in cu if p["unit"] == 0)
    u1 = sorted(p["front"] for p in cu if p["unit"] == 1)
    txt = dts.read_text()
    new, n = label_pis(txt)
    if n and 'pse_pi_1:' in txt:
        new = txt
    new = insert_ports(new, r"\tethernet-switch \{\n\t\tethernet-ports \{\n\t\t\t#address-cells = <1>;\n\t\t\t#size-cells = <0>;\n\n", u0, 3, "unit 0")
    new = insert_ports(new, r"\t\t\tcmic \{\n\t\t\t\tethernet-ports \{\n\t\t\t\t\t#address-cells = <1>;\n\t\t\t\t\t#size-cells = <0>;\n\n", u1, 5, "unit 1")
    if "--int" in sys.argv:
        new = add_int(new)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    msg = f"{dts}: {len(u0)} unit-0 + {len(u1)} unit-1 ports, {n} PI labels, {'unchanged' if new == txt else 'changed'}"
    LOG.write_text(msg + "\n")
    print(msg)
    if "--check" in sys.argv:
        return 1 if new != txt else 0
    if new != txt:
        dts.write_text(new)
    return 0


if __name__ == "__main__":
    help_guard(__doc__)
    sys.exit(main())
