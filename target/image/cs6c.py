#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Header accepted by the Tenda AC10U boot code v3.4.11B.9.

"cs6c", load address, flash address, length, all big-endian, then the data and a
16 bit value that makes the sum of all big-endian halfwords zero.
"""
import struct
import sys

LOAD, FLASH, LIMIT = 0x80A00000, 0x30000, 0x400000


def wrap(data):
    data += b"\0" * (len(data) % 2)
    if not 0 < len(data) < LIMIT:
        raise ValueError("kernel size %d" % len(data))
    total = sum(struct.unpack(">%dH" % (len(data) // 2), data)) & 0xFFFF
    return struct.pack(">4s3I", b"cs6c", LOAD, FLASH, len(data) + 2) + data + struct.pack(">H", -total & 0xFFFF)


def check(image):
    """Same tests as check_system_image() in the boot code. Returns the data."""
    magic, load, flash, size = struct.unpack_from(">4s3I", image)
    if (magic, load, flash) != (b"cs6c", LOAD, FLASH) or size % 2 or 16 + size > len(image):
        raise ValueError("bad header")
    body = image[16:16 + size]
    if sum(struct.unpack(">%dH" % (size // 2), body)) & 0xFFFF:
        raise ValueError("bad checksum")
    return body[:-2]


if __name__ == "__main__":
    with open(sys.argv[1], "rb") as f:
        out = wrap(f.read())
    check(out)
    with open(sys.argv[2], "wb") as f:
        f.write(out)
