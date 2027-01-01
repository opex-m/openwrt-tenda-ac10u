"""Offline tests of ac10u.py: backup over the shell and the checks of a backup file."""
# SPDX-License-Identifier: GPL-2.0-only
from pathlib import Path
from unittest import TestCase, main
from unittest.mock import patch
import gzip
import hashlib
import socket
import struct
import tempfile
import threading

import ac10u
import boot
import recover
import restore
import tenda_web
from tenda_web import cs6c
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

    def flash_image(self, kernel, root=0x20000):
        """Kernel, root filesystem, overlay marker and metadata as in the sysupgrade file."""
        image = kernel.ljust(root, b"\0")+b"hsqs"+bytes(12)+b"\x11"*40000
        end = -(-len(image)//0x10000)*0x10000
        return image.ljust(end, b"\0")+b"\xde\xad\xc0\xde"+b"metadata", end

    def test_network_recovery_cannot_reach_the_boot_code(self):
        for size in range(70000, 70016):
            image, end = self.flash_image(cs6c.wrap(b"k"*size))
            self.assertTrue(cs6c.safe(image))
            self.assertTrue(cs6c.safe(tenda_web.wrap(image)))
            rescue = cs6c.recovery(image, end)
            self.assertEqual((len(rescue), rescue[end:]), (end+4, b"\xde\xad\xc0\xde"))
            self.assertEqual(rescue[0x20000:end-2], image[0x20000:end-2])
            # The boot code tests the sum at every start, also after the settings changed.
            cs6c.check(rescue[:end]+b"settings", 1 << 24)
        # The dangerous layout: the root filesystem on the 16 byte grid behind the kernel.
        body = b"k"*70000
        kernel = struct.pack(">4s3I", b"cs6c", cs6c.LOAD, cs6c.FLASH, len(body)+2+14)+bytes(14)+body
        kernel += struct.pack(">H", -cs6c.halfwords(kernel[16:]) & 0xFFFF)
        self.assertEqual(len(kernel) % 16, 0)
        image, end = self.flash_image(kernel)
        self.assertEqual(cs6c.scan(image), [(0, b"cs6c"), (0x20000, b"hsqs")])
        self.assertFalse(cs6c.safe(image))
        with self.assertRaisesRegex(ValueError, "no overlay marker"):
            cs6c.recovery(image, end-0x10000)

    def test_recover_takes_only_the_recovery_image(self):
        image, end = self.flash_image(cs6c.wrap(b"k"*70000), 0x110000)
        rescue = cs6c.recovery(image, end)
        recover.check(rescue)
        for bad in (image, tenda_web.wrap(image), rescue[:-9], rescue[:0x112000]+b"x"+rescue[0x112001:], rescue+b"more data"):
            with self.assertRaises(ValueError):
                recover.check(bad)

    def test_recover_sends_every_byte_and_survives_lost_answers(self):
        data = bytes(range(256))*20+b"end"
        got, lost = {}, {3, 11}         # the last block is 11
        server = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        server.bind(("127.0.0.1", 0))
        server.settimeout(8)

        def serve():
            while len(got) < 11:
                packet, peer = server.recvfrom(600)
                kind, number = struct.unpack_from("!HH", packet)
                if kind == 2:
                    self.assertEqual(packet, b"\0\2ac10u-v1.1-recovery.bin\0octet\0")
                    number = 0
                else:
                    got[number] = packet[4:]
                    if number in lost:
                        lost.discard(number)
                        continue
                server.sendto(struct.pack("!HH", 4, number), peer)
        worker = threading.Thread(target=serve, daemon=True)
        worker.start()
        sendto = socket.socket.sendto

        class Udp(socket.socket):       # port 69 is not available to a test
            def sendto(self, packet, peer):
                return sendto(self, packet, (peer[0], server.getsockname()[1]))
        with patch.object(recover.socket, "socket", Udp):
            self.assertFalse(recover.send(data, "127.0.0.1", log=lambda s: None, wait=5))
        worker.join(5)
        server.close()
        self.assertEqual(b"".join(got[n] for n in sorted(got)), data)


if __name__ == "__main__":
    main()
