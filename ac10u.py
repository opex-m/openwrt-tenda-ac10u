#!/usr/bin/env python3
"""Install OpenWrt on a Tenda AC10U V1.1, or put the Tenda firmware back.

  python ac10u.py ram     --dump my-router.bin   start OpenWrt from RAM and save the whole flash chip to a file
  python ac10u.py flash   --dump my-router.bin   rehearse writing OpenWrt; add --write to really write it
  python ac10u.py restore --dump my-router.bin   rehearse writing the Tenda firmware back; add --write to do it

Needs a 3.3 V serial adapter, a cable from the PC to LAN1, the PC address
192.168.77.2/24 and pyserial. The first 192 KiB of the chip (boot code and the
factory data of this one router) are never written.
"""
# SPDX-License-Identifier: GPL-2.0-only
from datetime import datetime
from pathlib import Path
import argparse
import hashlib
import re
import secrets
import socket
import sys
import time
import urllib.request

import boot
import restore

require = boot.require
PARTS = (("bootloader", 0x20000), ("factory", 0x10000), ("stock", 0x7D0000))


class Shell:
    """Root shell of the system that was just started from RAM."""
    def __init__(self, port):
        self.port = port

    def run(self, line, seconds=30):
        mark = secrets.token_hex(4)
        # The echoed command must not contain the mark in one piece.
        for c in f"{line}; echo {mark[:4]}''{mark[4:]} $?\r".encode("ascii"):
            self.port.write(bytes([c]))
            time.sleep(.012)
        buf, end = bytearray(), time.monotonic()+seconds
        while time.monotonic() < end:
            buf += self.port.read(max(1, min(4096, self.port.in_waiting)))
            m = re.search(mark.encode()+rb" (\d+)[\r\n]", buf)
            if m:
                require(m[1] == b"0", "The router reported an error for: "+line[:60])
                return bytes(buf[:m.start()]).replace(b"\r", b"").decode("ascii", "replace")
        raise RuntimeError("No answer from the router to: "+line[:60])


def fetch(url, limit):
    # No proxy: the address is on the cable between PC and router.
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with opener.open(url, timeout=60) as answer:
        return answer.read(limit+1)


def backup(shell, log, path, fetch=fetch):
    """Copy the complete chip over the network and compare SHA-256 on both sides."""
    table = {name: (dev, int(size, 16)) for dev, size, name in
             re.findall(r'(?m)^mtd(\d+): ([0-9a-f]+) [0-9a-f]+ "([^"]+)"', shell.run("cat /proc/mtd"))}
    for name, size in PARTS:
        require(name in table and table[name][1] == size, "Unexpected flash layout, partition "+name)
    devices = " ".join("/dev/mtdblock"+table[name][0] for name, _ in PARTS)
    script = "/www/cgi-bin/"+secrets.token_hex(12)
    log("Copying the 8 MiB flash chip to this PC. Nothing is written to the chip.")
    try:
        shell.run(rf"printf '#!/bin/sh\necho Content-Type: application/octet-stream\necho\ncat {devices}\n' > {script}")
        shell.run(f"chmod 755 {script}")    # uhttpd refuses files that others may not run
        want = re.search(r"(?m)^([0-9a-f]{64})  -", shell.run(f"cat {devices} | sha256sum", 90))
        require(want, "No checksum from the router")
        for attempt in range(10):
            try:
                data = fetch(f"http://{boot.ROUTER}/cgi-bin/{Path(script).name}", restore.CHIP)
                break
            except OSError as err:
                require(attempt < 9, f"No network connection to the router: {err}")
                time.sleep(3)
    finally:
        shell.run(f"rm -f {script}")
    require(len(data) == restore.CHIP and hashlib.sha256(data).hexdigest() == want[1], "The copy differs from the chip")
    with path.open("xb") as file:
        file.write(data)
    log(f"Saved {path}, SHA-256 {want[1]}")
    try:
        restore.stock_payload(data)
    except RuntimeError as err:
        raise RuntimeError(f"The copy is exact, but it cannot bring the Tenda firmware back: {err}")
    log("The backup is complete: known boot code, valid factory data, Tenda firmware.")
    log("KEEP THIS FILE and copy it to another device. It is unique to this router; do not publish it.")


def ram(args):
    logs = restore.HERE/"logs"
    logs.mkdir(exist_ok=True)
    require(not args.dump.exists(), f"{args.dump} already exists, choose another name")
    with (logs/datetime.now().strftime("ram-%Y%m%d-%H%M%S.log")).open("x", encoding="utf-8") as file:
        def log(line):
            print(line, flush=True)
            print(line, file=file, flush=True)
        boot.read_image()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp, boot.open_port(args.port) as port:
            mac = boot.interrupt_boot(port, log)
            udp.bind((boot.PC, 0))
            boot.run(port, udp, log, mac)
            time.sleep(1)
            port.reset_input_buffer()
            backup(Shell(port), log, args.dump)
        log("OpenWrt now runs from RAM. A power cycle returns to the firmware on the chip.")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=("ram", "flash", "restore"))
    parser.add_argument("--dump", type=Path, required=True, help="backup of the flash chip of this router")
    parser.add_argument("--port", help="serial port, for example COM5 or /dev/ttyUSB0")
    parser.add_argument("--write", action="store_true", help="really write the flash (flash and restore)")
    args = parser.parse_args()
    try:
        if args.action == "ram":
            require(not args.write, "ram never writes the flash")
            ram(args)
            return 0
        flags = ["--write"]*args.write+["--openwrt"]*(args.action == "flash")
        return restore.main(flags, args.dump, args.port)
    except (RuntimeError, ValueError, OSError) as err:
        print("STOP -", err)
        return 1


if __name__ == "__main__":
    sys.exit(main())
