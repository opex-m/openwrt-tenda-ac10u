# Notices

Unofficial port. Not affiliated with or endorsed by Tenda, Realtek or the OpenWrt project.

Own files in this repository are GPL-2.0-only (see `LICENSE`), unless a file says otherwise.

- **OpenWrt** (GPL-2.0, components under their own licenses), revision `6e9fd1c3ba6bf486a044ed9d640a77dd50b6cbc2`.
- **RTL8197F platform, Ethernet, SPI, PCIe, hardware NAT and the Linux 6.18 port of the 2.4 GHz driver** come from
  [Putpocket/iptime-a2004mu-openwrt](https://github.com/Putpocket/iptime-a2004mu-openwrt) (GPL-2.0),
  revision `0969c3476c55bcbb06196a617051210d8533af75`, and were changed here for the AC10U.
- **`rtl8192cd` (2.4 GHz)** is Realtek's driver from an official GPL source release. Single files also carry ISC,
  RSA-MD, original SSLeay and Brian Gladman notices. It contains radio firmware and tables as data, without their source.
- **RTL8822B firmware (5 GHz)** comes from linux-firmware and may be redistributed only under
  `LICENSES/Realtek-rtlwifi-firmware`.
- **`txbf.c` (patch 905)** follows the register sequence of Realtek's GPL-2.0 `haltxbf8822b.c`.

The release contains no Tenda firmware, no factory data and no calibration of any router.

## Source of the binaries

`prepare.sh` and `build.sh` fetch the revisions above and the upstream archives, whose hashes OpenWrt checks, and build
the published image. The 2.4 GHz driver source is also attached to the release, in case its repository disappears.
