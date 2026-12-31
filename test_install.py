"""Offline tests of ac10u.py: backup over the shell and the checks of a backup file."""
# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
from unittest import TestCase, main
from unittest.mock import patch
import gzip
import hashlib
import struct
import tempfile

import ac10u
import boot
import restore
import tenda_web
from test_ram import fake_sector

MONITOR = bytes(range(256))*64


def stock(body=b"\x12\x34\xed\xcc"*1000):
    dump = bytes(0x7D60)+gzip.compress(MONITOR)
    dump = dump.ljust(0x20000, b"\0")+fake_sector().ljust(0x10000, b"\0")
    dump += struct.pack(">4s3I", b"cr6c", 0x80A00000, 0x30000, len(body))+body
    return dump.ljust(restore.CHIP, b"\xff")


class FakeShell:
    def __init__(self, chip, table=None):
        self.chip, self.lines = chip, []
        self.table = table or ('mtd0: 00800000 00010000 "firmware-ram"\nmtd2: 00020000 00010000 "bootloader"\n'
                               'mtd3: 00010000 00010000 "factory"\nmtd4: 007d0000 00010000 "stock"\n')

    def run(self, line, seconds=0):
        self.lines.append(line)
        if line == "cat /proc/mtd": return self.table
        if "sha256sum" in line: return "x\n"+hashlib.sha256(self.chip).hexdigest()+"  -\n"
        return ""


class InstallTests(TestCase):
    def go(self, chip, served=None, table=None):
        shell, text = FakeShell(chip, table), []
        with tempfile.TemporaryDirectory() as tmp, \
                patch.object(restore, "MONITOR_SHA256", hashlib.sha256(MONITOR).hexdigest()):
            path = Path(tmp)/"dump.bin"
            try:
                ac10u.backup(shell, text.append, path, lambda url, limit: chip if served is None else served)
                result = None
            except RuntimeError as err:
                result = str(err)
            return shell, result, path.read_bytes() if path.exists() else None, "\n".join(text)

    def test_backup(self):
        chip = stock()
        shell, result, saved, text = self.go(chip)
        self.assertIsNone(result)
        self.assertEqual(saved, chip)
        self.assertIn("cat /dev/mtdblock2 /dev/mtdblock3 /dev/mtdblock4 | sha256sum", shell.lines)
        self.assertTrue(shell.lines[-1].startswith("rm -f /www/cgi-bin/"))
        self.assertIn("The backup is complete", text)

    def test_bad_copy_is_not_saved(self):
        chip = stock()
        for served in (chip[:-1], chip[:-1]+b"x"):
            shell, result, saved, _ = self.go(chip, served)
            self.assertIn("differs", result)
            self.assertIsNone(saved)
            self.assertTrue(shell.lines[-1].startswith("rm -f"))

    def test_other_layout(self):
        self.assertIn("Unexpected flash layout", self.go(stock(), table='mtd0: 00020000 00010000 "bootloader"\n')[1])

    def test_stock_payload_refuses(self):
        good = stock()
        with patch.object(restore, "MONITOR_SHA256", hashlib.sha256(MONITOR).hexdigest()):
            self.assertEqual(restore.stock_payload(good)[1], MONITOR)
            for bad, text in ((good[:-1], "8 MiB"), (good[:0x7D60]+bytes(0x20000-0x7D60)+good[0x20000:], "boot code"),
                              (good[:0x20100]+b"?"+good[0x20101:], "Factory"), (good[:0x30000]+b"cs6c"+good[0x30004:], "stock kernel"),
                              (good[:0x30020]+b"?"+good[0x30021:], "checksum")):
                with self.assertRaisesRegex(RuntimeError, text):
                    restore.stock_payload(bad)
        with self.assertRaisesRegex(RuntimeError, "boot code"):
            restore.stock_payload(good)

    def test_tenda_page(self):
        image = bytes.fromhex("6373366380a0000000030000")+bytes(range(256))*4000
        data = tenda_web.wrap(image)
        self.assertEqual(tenda_web.stock_check(data), image)
        for at, reason in ((0, "type"), (32, "type"), (39, "product"), (26, "crc"), (70000, "crc")):
            bad = bytearray(data); bad[at] ^= 1
            with self.assertRaisesRegex(ValueError, reason):
                tenda_web.stock_check(bytes(bad))
        with self.assertRaisesRegex(ValueError, "large"):
            tenda_web.wrap(image.ljust(tenda_web.KERNELFS-63, b"x"))
        with self.assertRaisesRegex(ValueError, "not an AC10U"):
            tenda_web.wrap(b"x"*1000)

    def test_help_after_stray_esc(self):
        good = b"?\nCOMMAND MODE HELP\nFLR: FLR\n<RealTek>"
        class Port:
            in_waiting = 0
            def read(self, n): return b""
        def cmd(answers):
            def run(line):
                self.assertEqual(line, "?")
                a = answers.pop(0)
                if a is None: raise RuntimeError("Missing <RealTek>")
                return a
            return run
        bad = b"\x1b?\nUnknown command !\n<RealTek>"
        with patch("time.monotonic", side_effect=(n*.3 for n in range(1000))):
            self.assertEqual(boot.ask_help(Port(), cmd([bad, None, b"<RealTek>", good]), lambda t: None), good)
            self.assertNotIn(b"HELP", boot.ask_help(Port(), cmd([bad]*4), lambda t: None))


if __name__ == "__main__":
    main()
