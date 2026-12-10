# Vendor documents

Datasheets and app notes live in the machine vendor store `/vendors/<vendor>/`. Each vendor's `README.md` is the manifest (URL, revision, sha256, good-copy check). Not in git.

| Document | Path |
|---|---|
| BCM59111 product brief (PoE PSE, 2 pp) | `/vendors/broadcom/bcm59111-pb.pdf` |
| MX25L25635E datasheet v1.3 (US-48 SPI flash, 74 pp) | `/vendors/macronix/mx25l25635e/MX25L25635E_v1.3.pdf` |
| UniFi PoE switch datasheet (12 pp) | `/vendors/ubiquiti/ubnt-unifi-poe-switch-ds.pdf` |
| UACC-CM-RJ45-MG datasheet (2 pp) | `/vendors/ubiquiti/uacc-cm-rj45-mg_ds.pdf` |
| MX25L8006E datasheet v1.6 | `/vendors/macronix/MX25L8006E_v1.6.pdf` |
| BCM53346 product brief | see `/vendors/broadcom/README.md` |
| BCM56150 datasheet (leaked, NDA: analysis only) | see `/vendors/broadcom/README.md` |

- The MX25L25635E copy also sits on the NAS (`/volume1/util/macronix/`, `NAS-MOVED.tsv`).
