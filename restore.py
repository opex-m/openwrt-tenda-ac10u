"""Write the firmware area through the boot monitor: stock Tenda or OpenWrt.

Without --write this is a rehearsal: it enters the monitor, checks its code,
loads the image into RAM twice and compares it with the flash. No erase or write
command is sent. The first 192 KiB (boot code, factory data) are never written.
The default image is the stock dump, --openwrt selects out/ac10u-v1.1-sysupgrade.bin.
ac10u.py is the friendlier way to call this.
"""
# SPDX-License-Identifier: GPL-2.0-only
from datetime import datetime
from pathlib import Path
import hashlib
import json
import re
import socket
import struct
import sys
import time
import zlib

import boot
import calibration
from pack import cs6c

HERE = Path(__file__).resolve().parent
DUMP = HERE.parent / "DownloadFlash"
# Unpacked boot monitor v3.4.11B.9 of 2017-07-27, the only one these addresses were taken from.
MONITOR_SHA256 = "569f298b243bfe0ef96684aaf342498c977276064e20840c5518a30ae3faf8d1"
CHIP = 0x800000
START = 0x30000
LENGTH = CHIP - START           # the only range this tool will ever write
SETTINGS = 0x7E0000-START      # two copies of the Tenda settings, the stock firmware rewrites them
COPY1, COPY2, READBACK = 0xA1800000, 0xA2000000, 0xA2800000
MONITOR = 0x80000000
# Code the tool relies on, compared with the monitor packed inside the dump.
CODE = ((0x80018E90, 4), (0x80018F10, 8), (0x80010A00, 68), (0x80010CA8, 16), (0x8001156C, 116),
        (0x80008940, 20), (0x80008B8C, 60), (0x80009B84, 76))
PROMPT = boot.PROMPT
require = boot.require


def stock_payload(dump):
    """Check the dump and return (data for 0x30000.., unpacked monitor, factory sector)."""
    require(len(dump) == CHIP, "The backup must be exactly 8 MiB")
    try:
        monitor = zlib.decompressobj(31).decompress(dump[0x7D60:0x20000])
    except zlib.error:
        monitor = b""
    require(hashlib.sha256(monitor).hexdigest() == MONITOR_SHA256, "Unknown boot code in the backup, this tool does not support it")
    try:
        calibration.decode(dump[0x20000:0x30000])
    except ValueError as err:
        raise RuntimeError("Factory data in the backup: "+str(err))
    magic, load, flash, size = struct.unpack_from(">4s3I", dump, START)
    require((magic, load, flash) == (b"cr6c", 0x80A00000, START), "No stock kernel in the dump")
    body = dump[START+16:START+16+size]
    require(sum(struct.unpack(">%dH" % (size//2), body)) & 0xFFFF == 0, "Stock kernel checksum")
    return dump[START:], monitor, dump[0x20000:0x30000]


def openwrt_payload(image, meta):
    """The image that was rehearsed from RAM, filled with 0xff to the end of the chip."""
    require(len(image) == meta["flash_bytes"] <= LENGTH and
            hashlib.sha256(image).hexdigest() == meta["flash_sha256"], "OpenWrt image does not match its manifest")
    body = cs6c.check(image)
    split = (16+len(body)+2+0xFFFF)//0x10000*0x10000
    require(image[split:split+4] == b"hsqs", "No root filesystem behind the kernel")
    return image.ljust(LENGTH, b"\xff")


class Monitor:
    def __init__(self, port, log):
        self.port, self.log = port, log

    def receive(self, seconds, limit=65536):
        end = time.monotonic()+seconds
        buf = bytearray()
        while time.monotonic() < end and len(buf) < limit:
            buf.extend(self.port.read(max(1, min(1024, self.port.in_waiting))))
            if buf.rstrip().endswith(PROMPT):
                break
        return bytes(buf).replace(b"\r", b"\n")

    def send(self, line):
        time.sleep(.06)
        require(not self.port.in_waiting, "Unexpected console output before "+line)
        for byte in line.encode("ascii")+b"\r":
            require(self.port.write(bytes([byte])) == 1, "Short UART write")
            time.sleep(.004)

    def cmd(self, line, seconds=4):
        self.log("> "+line)
        self.send(line)
        out = self.receive(seconds)
        require(out.rstrip().endswith(PROMPT) and line.encode() in out, "No clean answer to "+line)
        return out

    def words(self, addr, count):
        """Read-only DW in small pieces, repeated if the UART loses a line."""
        result = []
        for off in range(0, count, 8):
            n = min(8, count-off)
            for _ in range(4):
                time.sleep(.03)
                self.send(f"DW {addr+4*off:08X} {n}")
                raw = self.receive(4)
                rows = re.findall(rb"(?im)^[ \t]*([0-9a-f]{8}):((?:[ \t]+[0-9a-f]{8}){4})[ \t]*$", raw)
                if raw.rstrip().endswith(PROMPT) and len(rows)*4 == n and \
                        all(int(a, 16) == addr+4*off+16*i for i, (a, _) in enumerate(rows)):
                    result.extend(int(w, 16) for _, v in rows for w in v.split())
                    break
                self.receive(.3)
            else:
                raise RuntimeError(f"Repeated UART read error at {addr+4*off:08X}")
        return tuple(result)

    def confirm(self, line, pattern, seconds):
        """Send a command that asks (Y)es/(N)o. Answer Y only to the exact question."""
        self.log("> "+line)
        self.send(line)
        end, buf = time.monotonic()+5, bytearray()
        while time.monotonic() < end and not buf.rstrip().endswith(b"->"):
            buf.extend(self.port.read(max(1, min(512, self.port.in_waiting))))
        if not re.fullmatch(pattern, bytes(buf).strip(), re.I):
            self.port.write(b"N\r")
            raise RuntimeError("Unexpected question from the monitor, answered N: "+repr(bytes(buf[-160:])))
        self.send("Y")
        out = self.receive(seconds)
        require(out.rstrip().endswith(PROMPT), "The monitor did not finish "+line)
        return out

    def check_code(self, monitor):
        for addr, count in CODE:
            want = struct.unpack_from("<%dI" % count, monitor, addr-MONITOR)
            require(self.words(addr, count) == want, f"Boot monitor code differs at {addr:08X}")
        self.log("Boot monitor code matches the dump: read, compare, write, erase.")

    def guard(self, base):
        require(self.words(0x800172EC, 4)[0] == 0, "Auto-burn is not off")
        require(self.words(0x80017228, 4)[0] == base, "TFTP address differs")
        flags = self.words(0x800191D0, 4)
        require(flags[0] == 0 and flags[1] == 1, "Unexpected jump or TFTP state")

    def upload(self, udp, base, data):
        self.cmd(f"LOADADDR {base:08X}")
        self.guard(base)
        transcript = bytearray()

        def state(number, local_port):
            transcript.extend(self.receive(.3))
            require(b"Success!" not in transcript, "Unexpected early completion")
            ctx = self.words(0x80019060, 12)
            tid, client, block = ctx[4] & 65535, ctx[4] >> 16, ctx[1] & 65535
            require(client == local_port and 2098 <= tid <= 2114 and ctx[5] == 2 and block == number+1 and
                    ctx[0] == base+512*number and ctx[8] == 512*number, "Wrong TFTP state")
            self.guard(base)
            return tid

        def drain():
            if self.port.in_waiting:
                transcript.extend(self.port.read(self.port.in_waiting))

        self.log(f"Loading {len(data)} bytes to RAM {base:08X}")
        boot.upload(udp, self.log, state, data, drain)
        out = bytes(transcript)+self.receive(4)
        require(out.rstrip().endswith(PROMPT) and b"Success!" in out, "No confirmation of the RAM transfer")
        self.guard(base)
        done = self.words(0x80019060, 12)
        require(done[0] == base and done[5] == 0 and done[6] == done[8] == len(data), "Incomplete RAM transfer")

    def same(self, a, b, first=0, last=LENGTH):
        """The monitor compares both RAM areas word by word, 64 KiB at a time.

        It prints one line per differing word, so stop at the first bad block.
        """
        for off in range(first, last, 0x10000):
            line = f"CMP {a+off:08X} {b+off:08X} 10000"
            self.send(line)
            out = self.receive(120, 4 << 20)
            require(out.rstrip().endswith(PROMPT) and line.encode() in out, "No clean answer to "+line)
            if b"No error found" not in out:
                self.log(f"Difference in the block at flash {START+off:#x}")
                return False
        return True

    def read_flash(self):
        out = self.confirm(f"FLR {READBACK:08X} {START:X} {LENGTH:X}",
                           (rb"FLR %08X %X %X\s+Flash read from (?:0x)?0*%X to (?:0x)?%08X with (?:0x)?0*%X bytes \?"
                            rb"\s+\(Y\)es , \(N\)o \? -->") % (READBACK, START, LENGTH, START, READBACK, LENGTH), 180)
        require(b"Flash Read Successed!" in out, "Flash read failed")

    def write_flash(self):
        end = COPY1+LENGTH
        self.confirm(f"FLW {START:X} {COPY1:08X} {LENGTH:X} 0",
                     (rb"FLW %X %08X %X 0\s+Write 0x0*%X Bytes to SPI flash#1, offset 0x0*%X<0x0*%X>, from RAM 0x0*%X to 0x0*%X"
                      rb"\s+\(Y\)es, \(N\)o->") % (START, COPY1, LENGTH, LENGTH, START, 0xB0000000+START, COPY1, end), 600)


def restore(mon, udp, log, board_mac, write, ask, dump, openwrt=None):
    """The dump is always needed: it identifies the board and its boot monitor."""
    data, monitor, factory = stock_payload(dump)
    if openwrt is not None:
        data = openwrt
    require(len(data) == LENGTH, "Payload size")
    help_text = boot.ask_help(mon.port, mon.cmd, log)
    require(b"COMMAND MODE HELP" in help_text, "Unexpected monitor help")
    for addr, signature in boot.SIGNATURES.items():
        require(mon.words(addr, 4) == signature, f"Boot code differs at {addr:08X}")
    mon.check_code(monitor)
    require(b"AutoBurning=0" in mon.cmd("AUTOBURN 0"), "Auto-burn did not switch off")
    nic, _ = calibration.read_live(mon.port, mon.words, log, board_mac)
    require(nic == calibration.decode(factory)[0], "This dump belongs to another router")
    log("The dump belongs to this router.")
    if mon.words(0x800191D0, 4)[1] == 0:
        require(b"Ethernet init Okay" in mon.cmd("ETH", 8), "Ethernet not initialized")
    mon.cmd("IPCONFIG "+boot.ROUTER)
    require(b"Target Address="+boot.ROUTER.encode() in mon.cmd("IPCONFIG"), "Router IP mismatch")

    for base in (COPY1, COPY2):
        mon.upload(udp, base, data)
    require(mon.same(COPY1, COPY2), "The two RAM copies differ. Nothing was written.")
    for off in list(range(0, LENGTH, 0x51000))+[LENGTH-32]:
        require(mon.words(COPY1+off, 8) == struct.unpack_from("<8I", data, off), f"RAM differs from the file at {off:#x}")
    log("RAM copy verified: two transfers identical, samples match the file.")

    log("Reading the flash back into RAM.")
    mon.read_flash()
    if openwrt is None:
        firmware = mon.same(COPY1, READBACK, 0, SETTINGS)
        before = firmware and mon.same(COPY1, READBACK, SETTINGS)
        log("Flash is identical to the dump." if before else
            "Flash holds the stock firmware, only the Tenda settings differ from the dump." if firmware else
            "Flash holds something else.")
    else:
        before = mon.same(COPY1, READBACK)
        log("Flash already holds this OpenWrt image." if before else "Flash holds something else.")
    if not write:
        log("REHEARSAL COMPLETE. No erase or write command was sent.")
        return before
    if before:
        log("Nothing to write.")
        return True
    require(ask(), "Not confirmed. Nothing was written.")
    mon.guard(COPY2)
    for attempt in (1, 2):
        log("Writing 0x30000-0x7FFFFF. DO NOT remove power. This can take several minutes.")
        mon.write_flash()
        mon.read_flash()
        if mon.same(COPY1, READBACK):
            log("WRITTEN AND VERIFIED. Power-cycle the router to start the new firmware.")
            return True
        log("Verification failed." + (" Writing once more." if attempt == 1 else ""))
    raise RuntimeError("Flash differs after two attempts. Keep the router powered and in the monitor.")


def ask_user(openwrt):
    word = "FLASH" if openwrt else "RESTORE"
    print("\n  This ERASES " + ("the Tenda firmware and writes OpenWrt." if openwrt else
          "OpenWrt and its settings and writes the stock Tenda firmware."))
    return input(f"  Type {word} to continue: ").strip() == word


def main(args, dump_path=DUMP, port_name=None):
    require(set(args) <= {"--write", "--ready", "--openwrt"}, "Use --openwrt, --write, --ready")
    use_openwrt = "--openwrt" in args
    path = HERE/"logs"/datetime.now().strftime(("flash" if use_openwrt else "restore")+"-%Y%m%d-%H%M%S.log")
    path.parent.mkdir(exist_ok=True)
    with path.open("x", encoding="utf-8") as file:
        def log(line):
            print(line, flush=True)
            print(line, file=file, flush=True)
        try:
            log("AC10U " + ("OpenWrt flash | " if use_openwrt else "stock restore | ") + ("WRITE MODE" if "--write" in args else "rehearsal, no flash writes"))
            dump = Path(dump_path).read_bytes()
            stock_payload(dump)
            openwrt = None
            if use_openwrt:
                meta = json.loads((HERE/"out/manifest.json").read_text(encoding="ascii"))
                openwrt = openwrt_payload((HERE/"out"/meta["flash_image"]).read_bytes(), meta)
                log("OpenWrt image SHA-256 "+meta["flash_sha256"])
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
                port = boot.open_port(port_name)
                with port:
                    mac = None if "--ready" in args else boot.interrupt_boot(port, log)
                    udp.bind((boot.PC, 0))
                    restore(Monitor(port, log), udp, log, mac, "--write" in args,
                            lambda: ask_user(use_openwrt), dump, openwrt)
        except Exception as err:
            log("STOP - "+str(err))
            return 1
        finally:
            print("Log:", path)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
