"""Offline tests of restore.py against a model of the boot monitor and flash."""
# SPDX-License-Identifier: GPL-2.0-only
from unittest import TestCase, main
from unittest.mock import patch
import binascii
import re
import struct
import calibration
import restore
from test_ram import MAC, fake_sector

FACTORY = fake_sector().ljust(0x10000, b"\0")


class Board:
    """Serial port, RAM and flash. Follows the disassembled monitor commands."""
    def __init__(self, monitor, flash):
        self.ram = bytearray(64 << 20)
        self.ram[:len(monitor)] = monitor
        self.flash, self.log = bytearray(flash), []
        self.out, self.line, self.pending = bytearray(), bytearray(), None
        self.break_write = self.wrong_question = False
        self.set(0x800172EC, 1)
        self.set(0x800191D4, 1)

    def set(self, addr, value): struct.pack_into("<I", self.ram, addr & 0x1FFFFFFF, value)
    def get(self, addr): return struct.unpack_from("<I", self.ram, addr & 0x1FFFFFFF)[0]
    @property
    def in_waiting(self): return len(self.out)

    def read(self, n):
        data = bytes(self.out[:n]); del self.out[:n]
        return data

    def write(self, data):
        for c in data:
            if c == 13:
                line, self.line = self.line.decode(), bytearray()
                self.out += line.encode()+(b"" if line.startswith("FLW") else b"\r\n")
                self.run(line)
            else:
                self.line.append(c)
        return len(data)

    def run(self, line):
        self.log.append(line)
        say = lambda t: self.out.extend(t.replace("\n", "\r\n").encode())
        if self.pending:
            action, self.pending = self.pending, None
            action() if line in ("Y", "y") else say("Abort!\n")
            return say("<RealTek>")
        a = line.split()
        if line == "?": say("COMMAND MODE HELP\nFLR: FLR\n")
        elif a[0] == "AUTOBURN": self.set(0x800172EC, int(a[1])); say(f"AutoBurning={a[1]}\n")
        elif a[0] == "LOADADDR": self.set(0x80017228, int(a[1], 16))
        elif line == "IPCONFIG": say(" Target Address=192.168.77.1\n")
        elif a[0] == "IPCONFIG": pass
        elif a[0] == "DW":
            addr, n = int(a[1], 16), int(a[2])
            for i in range(0, n, 4):
                say("%08X:\t" % (addr+4*i)+"\t".join("%08X" % self.get(addr+4*(i+k)) for k in range(4))+"\n")
        elif a[0] == "CMP":
            x, y, n = (int(v, 16) & 0x1FFFFFFF for v in a[1:])
            say("No error found\n" if self.ram[x:x+n] == self.ram[y:y+n] else "0th data(1 2) error\n")
        elif a[0] == "FLR":
            d, s, n = (int(v, 16) for v in a[1:])
            def act(d=d & 0x1FFFFFFF):
                self.ram[d:d+n] = self.flash[s:s+n]; say("Flash Read Successed!\n")
            self.pending = act
            return say(f"Flash read from {s:X} to {d:X} with {n:X} bytes ?\n(Y)es , (N)o ? --> ")
        elif a[0] == "FLW":
            d, s, n = (int(v, 16) for v in a[1:4])
            def act():
                last = min(restore.CHIP, (d+n)//0x10000*0x10000+0x10000)
                self.flash[d:last] = b"\xff"*(last-d)
                self.flash[d:d+n] = self.ram[s & 0x1FFFFFFF:(s & 0x1FFFFFFF)+n]
                if self.break_write: self.flash[d+5000] ^= 1
            self.pending = act
            shown = 0 if self.wrong_question else d
            # Digits and line ends exactly as logged on the board, 2026-12-29.
            self.out += (f"\n\rWrite 0x{n:08x} Bytes to SPI flash#1, offset 0x{shown:08x}<0x{shown+0xb0000000:08x}>, "
                         f"from RAM 0x{s:08x} to 0x{s+n:08x}\n\r(Y)es, (N)o->").encode()
            return
        else: raise AssertionError("unexpected command "+line)
        say("<RealTek>")


class RestoreTests(TestCase):
    def setUp(self):
        self.dump = bytes(0x20000)+FACTORY+bytes(range(256))*(restore.LENGTH//256)
        monitor = bytearray(102496)
        for addr, sig in {**restore.boot.SIGNATURES, **calibration.FLR_SIGNATURES}.items():
            struct.pack_into("<4I", monitor, addr-0x80000000, *sig)
        self.monitor = bytes(monitor)
        self.openwrt = self.dump[:0x30000]+b"\x11"*restore.LENGTH

    def go(self, flash, write=False, ask=lambda: True, monitor=None, prepare=None, dump_factory=FACTORY, openwrt=None):
        board = Board(monitor or self.monitor, flash)
        if prepare: prepare(board)
        def upload(udp, report, state, data, drain):
            base = board.get(0x80017228) & 0x1FFFFFFF
            board.ram[base:base+len(data)] = data
            for off, value in ((0, base | 0xA0000000), (20, 0), (24, len(data)), (32, len(data))):
                board.set(0x80019060+off, value)
            board.out += b"Success!\r\n<RealTek>"
        text = []
        fake = lambda d: (d[restore.START:], self.monitor, dump_factory)
        with patch("time.sleep"), patch.object(restore.boot, "upload", upload), patch.object(restore, "stock_payload", fake):
            try:
                result = restore.restore(restore.Monitor(board, text.append), None, text.append, MAC, write, ask, self.dump, openwrt)
            except RuntimeError as err:
                result = str(err)
        self.assertEqual(bytes(board.flash[:0x30000]), self.dump[:0x30000], "protected area changed")
        return board, result, "\n".join(text)

    def writes(self, board): return [c for c in board.log if c.startswith(("FLW", "ERASE", "XMOD", "J "))]

    def test_rehearsal_never_writes(self):
        for flash, same in ((self.dump, True), (self.openwrt, False)):
            board, result, text = self.go(flash)
            self.assertEqual((result, self.writes(board)), (same, []))
            self.assertIn("REHEARSAL COMPLETE", text)
            self.assertEqual(bytes(board.flash), flash)

    def test_changed_settings(self):
        flash = bytearray(self.dump); flash[0x7F0100] ^= 1
        board, result, text = self.go(bytes(flash))
        self.assertEqual((result, self.writes(board)), (False, []))
        self.assertIn("only the Tenda settings differ", text)

    def test_restore(self):
        board, result, text = self.go(self.openwrt, write=True)
        self.assertIs(result, True)
        self.assertEqual(self.writes(board), ["FLW 30000 A1800000 7D0000 0"])
        self.assertEqual(bytes(board.flash), self.dump)
        self.assertIn("WRITTEN AND VERIFIED", text)

    def test_flash_openwrt(self):
        body = restore.cs6c.wrap(bytes(range(256))*700)
        image = body.ljust(0x30000, b"\0")+b"hsqs"+b"root"*50000
        meta = dict(flash_bytes=len(image), flash_sha256=restore.hashlib.sha256(image).hexdigest())
        payload = restore.openwrt_payload(image, meta)
        self.assertEqual((len(payload), payload[len(image):]), (restore.LENGTH, b"\xff"*(restore.LENGTH-len(image))))
        with self.assertRaisesRegex(RuntimeError, "manifest"):
            restore.openwrt_payload(image[:-1]+b"x", meta)
        board, result, text = self.go(self.dump, openwrt=payload)
        self.assertEqual((result, self.writes(board), bytes(board.flash)), (False, [], self.dump))
        board, result, text = self.go(self.dump, write=True, openwrt=payload)
        self.assertIs(result, True)
        self.assertEqual(self.writes(board), ["FLW 30000 A1800000 7D0000 0"])
        self.assertEqual(bytes(board.flash), self.dump[:0x30000]+payload)

    def test_refusals(self):
        board, result, _ = self.go(self.openwrt, write=True, ask=lambda: False)
        self.assertIn("Not confirmed", result); self.assertEqual(self.writes(board), [])
        board, result, _ = self.go(self.openwrt, write=True, prepare=lambda b: setattr(b, "wrong_question", True))
        self.assertIn("answered N", result); self.assertEqual(bytes(board.flash), self.openwrt)
        other = bytearray(self.monitor); other[0x1156C+100] ^= 1
        board, result, _ = self.go(self.openwrt, write=True, monitor=bytes(other))
        self.assertIn("code differs", result); self.assertEqual(self.writes(board), [])
        alien = FACTORY[8:].replace(MAC.hex().encode(), b"02aabbccddee")
        alien = struct.pack("<II", binascii.crc32(alien), 1)+alien
        board, result, _ = self.go(self.openwrt, write=True, dump_factory=alien)
        self.assertIn("another router", result); self.assertEqual(self.writes(board), [])

    def test_bad_write_is_reported(self):
        board, result, text = self.go(self.openwrt, write=True, prepare=lambda b: setattr(b, "break_write", True))
        self.assertIn("Flash differs after two attempts", result)
        self.assertEqual(len(self.writes(board)), 2)


if __name__ == "__main__":
    main()
