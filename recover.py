#!/usr/bin/env python3
"""Send the recovery image to the boot code of a Tenda AC10U V1.1 over the network.

  python recover.py                       checks and sends out/ac10u-v1.1-recovery.bin
  python recover.py ac10u-v1.1-recovery.bin

Hold the reset button while you switch the router on, keep it pressed for 10 seconds.
The boot code then waits at 192.168.1.6 and writes what it receives without asking.
The PC needs a cable to a LAN port and the address 192.168.1.100, mask 255.255.255.0.
No serial adapter and no extra Python packages are needed.
"""
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import socket
import struct
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE/"target/image"))
import cs6c

NAME = "ac10u-v1.1-recovery.bin"


def check(data):
    """Only a file that the boot code writes completely and without touching itself."""
    cs6c.check(data, 1 << 24)
    size = 16+struct.unpack_from(">I", data, 12)[0]
    if not cs6c.safe(data) or len(cs6c.scan(data)) != 1:
        raise ValueError("this file could erase the boot code")
    if data.find(b"hsqs", 0x100000, size) < 0 or not size <= len(data) <= size+4:
        raise ValueError("this is not the recovery image, the router would not start with it")


def send(data, router, log=print, wait=60, repeat=()):
    """Plain TFTP, binary. Returns False if the answer to the very last block is missing."""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.bind(("", 0))

        def ask(packet, peer, number, seconds):
            udp.sendto(packet, peer)
            end = time.monotonic()+seconds
            while time.monotonic() < end:
                udp.settimeout(max(.01, end-time.monotonic()))
                try:
                    answer, source = udp.recvfrom(600)
                except (socket.timeout, ConnectionResetError):
                    continue
                if source[0] != router or peer[1] != 69 and source != peer:
                    continue
                if answer[:2] == b"\0\5":
                    raise RuntimeError("the router refused the file")
                if answer[:4] == struct.pack("!HH", 4, number):
                    return source
            return None

        end, peer = time.monotonic()+wait, None
        while not peer:
            if time.monotonic() > end:
                raise RuntimeError(f"no answer from {router}. Check the cable, the address of the PC and the firewall, "
                                   "and start the router again with the reset button held")
            peer = ask(b"\0\2"+NAME.encode()+b"\0octet\0", (router, 69), 0, 2)
        blocks = len(data)//512+1
        for number in range(1, blocks+1):
            packet = struct.pack("!HH", 3, number & 0xFFFF)+data[512*(number-1):512*number]
            if number in repeat:        # for the test: as if an answer was lost
                udp.sendto(packet, peer)
            for _ in range(1 if number == blocks else 6):
                if ask(packet, peer, number & 0xFFFF, 1.5):
                    break
            else:
                if number == blocks:
                    return False
                raise RuntimeError(f"the connection broke at block {number} of {blocks}. Nothing was written. Start again from the reset button")
            if number % 2048 == 0:
                log(f"{100*number//blocks} %")
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", nargs="?", type=Path, default=HERE/"out"/NAME)
    parser.add_argument("--router", default="192.168.1.6", help="address of the boot code (default 192.168.1.6)")
    args = parser.parse_args()
    try:
        data = args.image.read_bytes()
        check(data)
        print(f"{args.image.name} is a complete recovery image. Waiting for the router at {args.router}, up to a minute.")
        sure = send(data, args.router)
    except (OSError, ValueError, RuntimeError) as err:
        print("STOP -", err)
        return 1
    print("The file is sent." if sure else "The file is sent, the last answer is missing. That is normal.")
    print("DO NOT remove power. The router writes the file and restarts by itself, this takes about two minutes.")
    print("Then open http://192.168.77.1 (let the PC get its address automatically). All settings are erased.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
