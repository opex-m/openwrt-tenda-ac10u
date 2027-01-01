#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Header accepted by the Tenda AC10U boot code v3.4.11B.9.

"cs6c", load address, flash address, length, all big-endian, then the data and a
16 bit value that makes the sum of all big-endian halfwords zero.

The network recovery of the boot code writes an uploaded file by itself. Behind the
first section it looks for more sections in steps of 16 bytes. A root filesystem found
that way is written to flash address 0, over the boot code and the factory data. scan()
follows the same steps, and wrap() keeps the root filesystem off that grid.
"""
import struct
import sys

LOAD, FLASH, LIMIT = 0x80A00000, 0x30000, 0x400000
GRID, OFFSET = 16, 8
BLOCK = 0x10000
UIMAGE = b"\x27\x05\x19\x56"
SECTIONS = (b"cs6c", b"cr6c", b"w6cg", b"r6cr", b"boot", b"ALL1", b"ALL2", b"hsqs")


def halfwords(data):
    return sum(struct.unpack(">%dH" % (len(data) // 2), data)) & 0xFFFF


def wrap(data):
    # The section is a 16 byte header, the data and the 2 byte sum.
    data += b"\0" * ((OFFSET - 2 - len(data)) % GRID)
    if not 0 < len(data) < LIMIT:
        raise ValueError("kernel size %d" % len(data))
    return struct.pack(">4s3I", b"cs6c", LOAD, FLASH, len(data) + 2) + data + struct.pack(">H", -halfwords(data) & 0xFFFF)


def check(image, limit=LIMIT):
    """Same tests as check_system_image() in the boot code. Returns the data."""
    magic, load, flash, size = struct.unpack_from(">4s3I", image)
    if (magic, load, flash) != (b"cs6c", LOAD, FLASH) or size % 2 or 16 + size > len(image) or size > limit:
        raise ValueError("bad header")
    body = image[16:16 + size]
    if halfwords(body):
        raise ValueError("bad checksum")
    return body[:-2]


def scan(data):
    """All sections the recovery would act on: [(offset, magic)]. Stops at the second one."""
    pos, step, found, seen = 0, 0, [], set()
    while pos + 16 < len(data):
        if pos in seen:
            raise ValueError("the boot code would never finish reading this file")
        seen.add(pos)
        magic, _, _, size = struct.unpack_from(">4s3I", data, pos)
        if magic == UIMAGE:
            step = 64
        if magic in SECTIONS:
            found.append((pos, magic))
            if len(found) > 1:
                break
            pos += size + 16
        else:
            pos += step or size + 16
        pos &= 0xFFFFFFFF
    return found


def safe(data):
    """True if the recovery writes only the section that starts this file."""
    first = 64 if data[:4] == UIMAGE else 0
    return scan(data) == [(first, b"cs6c")]


def recovery(image, end):
    """One section over kernel and root filesystem, for the network recovery.

    It must end before the settings, or their first change breaks the sum the boot
    code tests at every start. end is a block boundary and is followed by the overlay
    marker: the boot code then writes these 4 bytes too ("special wrt image").
    """
    if end % BLOCK or image[end:end + 4] != b"\xde\xad\xc0\xde":
        raise ValueError("no overlay marker at the end")
    if image[end - 2:end] not in (b"\0\0", b"\xff\xff"):
        raise ValueError("no room for the sum")
    body = image[16:end - 2]
    out = struct.pack(">4s3I", b"cs6c", LOAD, FLASH, end - 16) + body + struct.pack(">H", -halfwords(body) & 0xFFFF)
    check(out, BLOCK * 128)
    out += image[end:end + 4]
    if not safe(out):
        raise ValueError("unsafe recovery file")
    return out


if __name__ == "__main__":
    with open(sys.argv[1], "rb") as f:
        out = wrap(f.read())
    check(out)
    with open(sys.argv[2], "wb") as f:
        f.write(out)
