# OpenWrt for the Tenda AC10U V1.1

[Русская версия](README.ru.md)

Firmware was fully vibe-coded with Claude! Use it at your own risk!

Unofficial OpenWrt snapshot (revision 6e9fd1c, Linux 6.18.36) for the **Tenda AC10U hardware version V1.1** only:
RTL8197F, 64 MB RAM, 8 MB flash (W25Q64), RTL8822BE for 5 GHz, RTL8367RB switch, boot code v3.4.11B.9 of 2017-07-27.
You can only check the board version by opening the router and reading the marking on the board:

![router-board](images/router-board.jpeg)

The serial installer refuses to work with other boot code; the Tenda page does not check it. Use at your own risk; it was developed and tested on one router.

## What works

| | |
|---|---|
| 5 GHz | Wi-Fi 5, 2x2, 80 MHz, WPA2/WPA3 |
| 2.4 GHz | Wi-Fi 4, WPA2/WPA3 |
| Ethernet | 1 Gbit/s WAN and 3 LAN ports, hardware NAT for IPv4 (off by default) |
| Software | LuCI (English, Russian), firewall, SSH, PPPoE, IPv6, USB storage (FAT) |
| Case | SYS and WIFI LEDs, Wi-Fi button, reset button for network recovery |

Known limits:

- No package manager. About 500 KB are left for settings.
- Channels that need radar detection (DFS) cannot be used for an access point.
- WPS, WireGuard, UPnP and MU-MIMO are not supported.
- WPA3 on 2.4 GHz was tested with one phone and one PC only.
- Not tested: PPPoE, the reset button while OpenWrt is running.
- 40 MHz on 2.4 GHz was not tested. Even if you select it, the router stays at 20 MHz when other networks are in the way.

## Easy install: from the Tenda upgrade page

**Only for hardware version V1.1.** The Tenda page does not check the hardware version: on
another AC10U it accepts the file too and the router may stop working. If anything goes wrong, you may need a serial adapter.
Tested on one router with Tenda firmware V15.03.06.51.

**Before flashing, a firmware backup is strongly recommended.** Log in to the Tenda admin panel and open
http://192.168.0.1/cgi-bin/DownloadFlash. The backup file `DownloadFlash` will appear in your downloads folder.
Do not publish this file: it contains the data and passwords of your router.

The installation itself does not save a copy. The boot code and calibration stay, but without a copy this project cannot
bring the Tenda firmware back. You can also make one over the serial port, see below.

1. Connect the PC to a LAN port by cable and open the Tenda page, usually `http://192.168.0.1`.
2. *System Settings → Firmware Upgrade → Local Upgrade*, choose `ac10u-v1.1-from-tenda.bin`. Do not use the online upgrade.
3. **Do not remove power.** Writing and the first start take about three minutes. The Tenda page will not come back.
4. Let the PC get its address automatically (reconnect the cable) and open `http://192.168.77.1`.

All Tenda settings are erased.

## Install over the serial port, with a backup

You need to open the case, solder pins to the UART connector and connect a **3.3 V** serial adapter to them:

![uart-connector](images/uart.jpeg)

Connect only GND, RXD and TXD. Leave 3.3V unconnected, even though the photo shows a wire there (I used a MAX3232 TTL-to-RS232 converter).
Adapter TX goes to RXD, adapter RX goes to TXD.

On the PC you need Python 3 with `pip install pyserial`.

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

The WIFI LED is lit while at least one Wi-Fi network is running. The Wi-Fi button on the case turns both radios off or on:
hold it for 3 to 4 seconds. The choice is kept after a restart.

To use hardware NAT: *Network → Firewall → Routing/NAT Offloading → Flow offloading type → Hardware flow offloading*.

## Upgrade

The easiest way is the LuCI interface: *System → Backup / Flash Firmware → Flash new firmware image*, choose
`ac10u-v1.1-sysupgrade.bin` and keep the settings.

Or use the command line: copy the image to `/tmp` on the router and run
`sysupgrade -v /tmp/ac10u-v1.1-sysupgrade.bin`. Settings are kept.

Upgrade from version 1.0.0. In that version a 2.4 GHz network with WPA3 or WPA2/WPA3 does not start, and 5 GHz can stop
passing traffic for minutes when there is a lot of multicast in the network.

## Recovery without a serial adapter

If OpenWrt does not start any more, the boot code of the router can still receive a file over the cable. **All settings are erased.**

**Use only `ac10u-v1.1-recovery.bin` from this project, version 1.0.1 or newer.** The sysupgrade file leaves the router unable
to start this way, and a file with an unsuitable layout can erase the boot code. After that only a flash programmer helps.

1. Unpack `ac10u-installer.zip`. You need Python 3, nothing else.
2. Connect the PC to LAN1 by cable and give it the address `192.168.1.100`, mask `255.255.255.0`. Switch the Wi-Fi of the PC off:
   home networks often use the same addresses. Allow Python in the firewall.
3. Switch the router off. Hold the **reset** button, switch the router on and keep the button pressed for 10 seconds.
4. Run `python recover.py` in the unpacked folder. It checks the file and sends it.
5. **Do not remove power for three minutes.** The router writes the file and restarts by itself.
6. Let the PC get its address automatically and open `http://192.168.77.1`.

The recovery was done on a real router, with one difference: its address was changed over the serial port, because
`192.168.1.x` was in use on the PC. After a recovery the router starts a little slower until the next `sysupgrade`.

## Beamforming on 5 GHz

Transmit beamforming for one client is included, but off: it helped only at the very edge of the range. To try it, change
`rtw88_core` to `rtw88_core txbf=1` in `/etc/modules.d/rtw88` and reboot.

## Build

Debian or WSL, about 25 GB of free space:

    ./prepare.sh
    ./build.sh

Results are in `out/`. `python3 test_ram.py`, `test_restore.py` and `test_install.py` run without a router.

Licenses and origin of the code: [NOTICE.md](NOTICE.md).
