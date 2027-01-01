#!/usr/bin/env python3
"""Wrap the flash image for the upgrade page of the Tenda firmware.

The stock V15.03.06.51 (check_fw and write_mtd in libcommon.so) wants a 64-byte
big-endian header: magic 0x27051956, payload size at 12, CRC-32 of the payload
at 24, type 2 (whole KernelFS) at 32 and the product number 0x00030028 at 36.
The file must fit the KernelFS partition. The header is not written to flash.
There is no signature and no check of the hardware version.
"""
# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
import struct
import sys
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent/"target/image"))
import cs6c

KERNELFS = 0x7B0000
PRODUCT = 0x00030028


def wrap(image):
    if image[:12] != bytes.fromhex("6373366380a0000000030000"):
        raise ValueError("not an AC10U flash image")
    if len(image)+64 > KERNELFS:
        raise ValueError("too large for the Tenda firmware partition")
    header = bytearray(64)
    struct.pack_into(">I", header, 0, 0x27051956)
    struct.pack_into(">I", header, 12, len(image))
    struct.pack_into(">I", header, 24, zlib.crc32(image))
    header[32] = 2
    struct.pack_into(">I", header, 36, PRODUCT)
    data = bytes(header)+image
    if not cs6c.safe(data):
        raise ValueError("network recovery would damage the boot code with this file")
    return data


def stock_check(data):
    """The checks of the stock firmware in the same order. Returns what it would write at 0x30000."""
    magic, = struct.unpack_from(">I", data, 0)
    if len(data) < 64 or magic != 0x27051956 or data[32] != 2:
        raise ValueError("type")
    if struct.unpack_from(">I", data, 36)[0] != PRODUCT:
        raise ValueError("product")
    size, = struct.unpack_from(">I", data, 12)
    if zlib.crc32(data[64:64+size]) != struct.unpack_from(">I", data, 24)[0]:
        raise ValueError("crc")
    if len(data) > KERNELFS:
        raise ValueError("size")
    return data[64:]


if __name__ == "__main__":
    source, target = map(Path, sys.argv[1:3])
    image = source.read_bytes()
    data = wrap(image)
    assert stock_check(data) == image
    target.write_bytes(data)
    print(f"{target}: {len(data)} bytes for the Tenda upgrade page")
