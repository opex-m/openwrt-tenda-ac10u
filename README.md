# OpenWrt for the Tenda AC10U V1.1

[Русская версия](README.ru.md)

Firmware was fully vibe-coded with Claude! Use it at your own risk!

Unofficial OpenWrt snapshot (revision 6e9fd1c, Linux 6.18.36) for the **Tenda AC10U hardware version V1.1** only:
RTL8197F, 64 MB RAM, 8 MB flash (W25Q64), RTL8822BE for 5 GHz, RTL8367RB switch, boot code v3.4.11B.9 of 2017-07-27.
You can only check your board number by dissasemblying router and checking writings on the board:

![router-board](images/router-board.jpeg)

The tools refuse to work with other boot code. Use at your own risk; it was developed and tested on one router.

## What works

| | |
|---|---|
| 5 GHz | Wi-Fi 5, 2x2, 80 MHz, WPA2/WPA3 |
| 2.4 GHz | Wi-Fi 4 |
| Ethernet | 1 Gbit/s WAN and 3 LAN ports, hardware NAT for IPv4 (off by default) |
| Software | LuCI (English, Russian), firewall, SSH, PPPoE, IPv6, USB storage (FAT) |

Known limits:

- No package manager. About 500 KB are left for settings.
- Channels that need radar detection (DFS) cannot be used for an access point.
- LEDs, the WPS button, WireGuard, UPnP and MU-MIMO are not supported.
- Not tested: PPPoE, USB storage, upgrading from the LuCI page, the reset button, 40 MHz on 2.4 GHz.

## Easy install: from the Tenda upgrade page

**Only for hardware version V1.1** The Tenda page does not check the hardware version: on
another AC10U it accepts the file too and the router may stop working. If anything goes wrong, you need a serial adapter.
Tested on one router with Tenda firmware V15.03.06.51.

**Before flashing, firmware backup is strongly recommended.** You can perform it by logging into the admin panel and then accessing http://192.168.0.1/cgi-bin/DownloadFlash link, DownloadFlash flash backup file will appear in your downloads folder.
This way does not save a copy of your flash chip. The boot code and calibration stay, but this project cannot bring the
Tenda firmware back without such a copy. If you want one, use the serial way below.

1. Connect the PC to a LAN port by cable and open the Tenda page, usually `http://192.168.0.1`.
2. *System Settings → Firmware Upgrade → Local Upgrade*, choose `ac10u-v1.1-from-tenda.bin`. Do not use the online upgrade.
3. **Do not remove power.** Writing and the first start take about three minutes. The Tenda page will not come back.
4. Let the PC get its address automatically (reconnect the cable) and open `http://192.168.77.1`.

All Tenda settings are erased.

## Install over the serial port, with a backup

You need to open the case and solder pins to uart connector, and then connect it to a **3.3 V** serial adapter to the board:

![uart-connector](images/uart.jpeg) 

(GND, TX, RX; never connect its supply pin),
and Python 3 with `pip install pyserial`.

1. Connect the PC directly to LAN1. Give it the address `192.168.77.2`, mask `255.255.255.0`. Allow Python in the firewall.
   Close other terminal programs.
2. Unpack `ac10u-installer.zip` and open a terminal in it. Replace COM5 with your port.
3. Start OpenWrt from RAM and save your flash chip. **Nothing is written to the chip.**

       python ac10u.py ram --port COM5 --dump my-router.bin

   Switch the router off and on when it says READY. Try the network and `http://192.168.77.1`.
   Copy `my-router.bin` to another device. It holds the MAC addresses and radio calibration of your router; without it
   the Tenda firmware cannot be restored. Do not publish it.
4. Rehearse the installation, then do it. Both need another off/on. The second one asks you to type `FLASH`.

       python ac10u.py flash --port COM5 --dump my-router.bin
       python ac10u.py flash --port COM5 --dump my-router.bin --write

   **Do not remove power while it writes.** Then switch the router off and on.

Back to Tenda: `python ac10u.py restore --port COM5 --dump my-router.bin --write`. This was tested on a router.

The boot code and factory data (first 192 KB) are never written, so a failed write can be repeated over the serial port.

## First start

Open `http://192.168.77.1`, user `root`, no password. **Set a password first.** Wi-Fi is off: choose your country, set a
Wi-Fi password, then enable the radios. Allowed channels and power follow the country you choose.

To use hardware NAT: *Network → Firewall → Routing/NAT Offloading → Flow offloading type → Hardware flow offloading*.

## Upgrade

Copy the image to `/tmp` on the router and run `sysupgrade -v /tmp/ac10u-v1.1-sysupgrade.bin`. Settings are kept.

## Beamforming on 5 GHz

Transmit beamforming for one client is included, but off: it helped only at the very edge of the range. To try it, change
`rtw88_core` to `rtw88_core txbf=1` in `/etc/modules.d/rtw88` and reboot.

## Build

Debian or WSL, about 25 GB of free space:

    ./prepare.sh
    ./build.sh

Results are in `out/`. `python3 test_ram.py`, `test_restore.py` and `test_install.py` run without a router.

Licenses and origin of the code: [NOTICE.md](NOTICE.md).
