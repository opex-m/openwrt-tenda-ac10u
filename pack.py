#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the flash image and build its RAM rehearsal. Nothing here writes a flash."""
from pathlib import Path
import binascii
import lzma
import subprocess
import tempfile
import hashlib
import json
import re
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent/"target/image"))
import cs6c

BASE = 0xA1800000
HEADER = 2048
KSEG0 = 0x80000000
KSEG1 = 0xA0000000


def check(ok, message):
    if not ok:
        raise ValueError(message)


def crc_table():
    result = []
    for n in range(256):
        for _ in range(8):
            n = (n >> 1) ^ (0xEDB88320 if n & 1 else 0)
        result.append(n)
    return struct.pack("<256I", *result)


def loader(size, entry, crc):
    # MIPS32r2, little endian. Executed through KSEG1. No stack, no calls
    # into the monitor after J. CRC precedes any writes to low memory.
    check(0 < size <= 0x1700000 and size % 4 == 0, "invalid copy length")
    check(KSEG0 <= entry < KSEG0+size and not entry % 4, "bad entry")
    words, labels, relocs = [], {}, []
    strings = bytearray()
    def label(name):
        labels[name] = len(words)
    def imm(op, rt, rs, value):
        words.append((op<<26) | (rs<<21) | (rt<<16) | (value&0xffff))
    def reg(fun, rd, rs, rt, sh=0):
        words.append((rs<<21) | (rt<<16) | (rd<<11) | (sh<<6) | fun)
    def li(rt, val):
        imm(15, rt, 0, val>>16)
        imm(13, rt, rt, val)
    def branch(name, rs=0, rt=0, neq=False):
        relocs.append((len(words),name))
        imm(5 if neq else 4, rt, rs, 0)
        words.append(0)                 # delay slot
    def puts(tag, text):
        # t0 = UART base, t1 = text, t2 = byte, t3 = ready
        li(8, 0xB8147000)
        li(9, BASE+768+len(strings))
        strings.extend(text.encode("ascii")+b"\r\n\0")
        label(tag)
        imm(36,10,9,0)                  # lbu t2,0(t1)
        branch(tag+"_done",10)
        label(tag+"_wait")
        imm(36,11,8,0x14)
        imm(12,11,11,0x20)
        branch(tag+"_wait",11)
        imm(40,10,8,0x24)               # sb t2,0x24(t0)
        imm(9,9,9,1)
        branch(tag)
        label(tag+"_done")

    puts("start", "AC10U: checking kernel and DTB")
    li(8, BASE+HEADER)
    li(9, BASE+HEADER+size)
    li(10, 0xffffffff)
    li(11, BASE+1024)
    label("crc")
    imm(36,12,8,0)                      # byte
    reg(38,12,12,10)                    # xor with current CRC
    imm(12,12,12,255)
    reg(0,12,0,12,2)                    # sll by 2
    reg(33,12,12,11)
    imm(35,12,12,0)                     # lw table[index]
    reg(2,10,0,10,8)                    # srl by 8
    reg(38,10,10,12)
    imm(9,8,8,1)
    branch("crc",8,9,True)
    li(12,crc ^ 0xffffffff)
    branch("valid",10,12)
    puts("error", "AC10U: CRC ERROR - power cycle")
    label("stop")
    branch("stop")
    label("valid")
    puts("good", "AC10U: CRC OK, copying Linux")
    # Mask the NIC interrupts and stop bootloader RX/TX DMA before
    # reclaiming the memory used by its packet buffers.
    li(8,0xb8010000)
    imm(43,0,8,0x28)
    imm(35,9,8,0)
    li(10,0x3fffffff)
    reg(36,9,9,10)
    imm(43,9,8,0)
    words.append(0x0000000f)            # sync
    # 24Kc: 32 KiB D$, 64 KiB I$, both with 32-byte lines.
    def flush(tag, n, op):
        li(8,KSEG0)
        li(9,KSEG0+n)
        label(tag)
        imm(47,op,8,0)
        imm(9,8,8,32)
        branch(tag,8,9,True)
        words.append(0x0000000f)
    flush("dcache",32768,1)             # Index_Writeback_Inv_D
    li(8,BASE+HEADER)
    li(9,BASE+HEADER+size)
    li(10,KSEG1)
    label("copy")
    imm(35,11,8,0)
    imm(9,8,8,4)
    imm(43,11,10,0)
    imm(9,10,10,4)
    branch("copy",8,9,True)
    words.append(0x0000000f)
    flush("icache",65536,0)             # Index_Invalidate_I
    puts("go", "AC10U: starting Linux 6.18.36")
    for n in (4,5,6,7):
        reg(33,n,0,0)
    li(25,entry)
    words.extend([0x0000000f,0x000000c0,0x03200408,0])  # sync, ehb, jr.hb t9, nop
    for index, target in relocs:
        delta=labels[target]-index-1
        check(-32768 <= delta < 32768,"branch too far")
        words[index] |= delta & 0xffff
    code=struct.pack("<%dI"%len(words),*words)
    check(len(code)<=768 and len(strings)<=256,"header overflow")
    return code.ljust(768,b"\0")+bytes(strings).ljust(256,b"\0")+crc_table()


PART = 0x7D0000                 # firmware partition, 0x30000 to the end of the chip
RAMFLASH = 0xE00000             # same address as in the ramtest device tree
KERNEL_RAM = 0xA00000
BLOCK = 0x10000


def inspect(image, vmlinux, syms):
    """Follow the boot code, the kernel loader and the partition splitter."""
    body = cs6c.check(image)
    pos = body.find(b"\x6d\0\0")
    kernel = None
    while pos >= 0 and kernel is None:
        try:
            kernel = lzma.LZMADecompressor(format=lzma.FORMAT_ALONE).decompress(body[pos:])
        except lzma.LZMAError:
            pos = body.find(b"\x6d\0\0", pos+1)
    check(kernel is not None and kernel.startswith(vmlinux), "kernel does not unpack to the built one")
    at = syms["__appended_dtb"]-KSEG0
    check(kernel[at:at+4] == b"\xd0\x0d\xfe\xed", "DTB offset")
    tree = kernel[at:]
    check(tree.count(b"tenda,ac10u-firmware\0") == 1 and b"tenda,ac10u-v1.1\0" in tree, "wrong DTB")
    check(syms["_end"] < KSEG0+KERNEL_RAM and len(kernel) < KERNEL_RAM, "kernel overlaps its loader")
    split = (16+len(body)+2+BLOCK-1)//BLOCK*BLOCK
    check(image[split:split+4] == b"hsqs", "no squashfs behind the kernel")
    used = struct.unpack_from("<Q", image, split+40)[0]
    data = (split+used+BLOCK-1)//BLOCK*BLOCK
    check(image[data:data+4] == bytes.fromhex("deadc0de"), "no overlay marker")
    return tree, split, used, data


def check_root(root):
    for path in ("sbin/init","etc/preinit","sbin/procd","sbin/netifd","sbin/sysupgrade","sbin/mtd","usr/sbin/dropbear","usr/sbin/uhttpd",
                 "usr/sbin/pppd","usr/sbin/odhcp6c","usr/sbin/odhcpd","www/index.html","lib/upgrade/platform.sh",
                 "etc/uci-defaults/95_ac10u","etc/board.d/02_network"):
        check((root/path).is_symlink() or (root/path).exists(), "missing "+path)
    for path in ("usr/bin/ac10u-check","etc/uci-defaults/95_ac10u_lab","etc/config/network","usr/bin/apk"):
        check(not (root/path).exists(), "lab or unwanted file "+path)
    folder = root/"lib/modules/6.18.36"
    modules = {f.name for f in folder.iterdir()}
    for name in ("rtl8192cd.ko","rtw88_8822be.ko","rtw88_8822b.ko","usb-storage.ko","ehci-platform.ko","vfat.ko",
                 "pppoe.ko","gpio-button-hotplug.ko","nf_flow_table.ko"):
        check(name in modules, "image missing "+name)
    wifi2 = (folder/"rtl8192cd.ko").read_bytes()
    check(b"AC10U: 2.4 GHz crystal" in wifi2 and b"AC10U: 2.4 GHz ch %u limit %d dBm" in wifi2 and b"AC10U: 2.4 GHz AP on channel" in wifi2, "stale 2.4 GHz driver")
    check(any(b"8822B channels and power follow the regulatory domain" in (folder/m).read_bytes()
              for m in modules if m.startswith("rtw88")), "stale 5 GHz driver")
    check(any((root/"lib/firmware/rtw88").glob("rtw8822b_fw.bin*")), "no 5 GHz firmware")


def main(folder, unsquashfs):
    def read(name):
        return (folder/name).read_bytes()
    syms = {s:int(x,16) for x,s in re.findall(r"^([0-9a-fA-F]+) \w (\S+)$",
           (folder/"symbols.txt").read_text(), re.M)}
    vmlinux = read("vmlinux")
    check(b"Linux version 6.18.36" in vmlinux, "kernel release")
    for text in (b"link up, attempt", b"AC10U: SPI flash %s, first 192 KiB always protected",
                 b"AC10U: radio records and MAC loaded from flash", b"AC10U: LED and Wi-Fi button pins set to GPIO"):
        check(text in vmlinux, "stale driver: "+text.decode())
    flash, ram = read("flash.bin"), read("ramtest.bin")
    tree, split, used, data = inspect(flash, vmlinux, syms)
    check(b"tenda,allow-write\0" in tree and b"mtd-ram\0" not in tree, "flash DTB")
    tree2, split2, used2, data2 = inspect(ram, vmlinux, syms)
    check(b"tenda,allow-write" not in tree2 and b"mtd-ram\0" in tree2 and b"stock\0" in tree2,
          "RAM test DTB could write the flash")
    check((split,used,data) == (split2,used2,data2) and flash[split:split+used] == ram[split:split+used],
          "RAM test and flash image have different root filesystems")
    check(len(flash) <= PART, "image too large")

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp/"root.sq").write_bytes(flash[split:split+used])
        # /dev/console needs root. Fatal errors still give a non-zero status.
        subprocess.run([unsquashfs, "-no-exit-code", "-no-xattrs", "-d", str(tmp/"root"), str(tmp/"root.sq")],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        check_root(tmp/"root")
    print("Flash image %d bytes: kernel to 0x%x, squashfs %d KB, free for settings %d KB"
          % (len(flash), 0x30000+split, used//1024, (PART-data)//1024))
    (folder/"ac10u-v1.1-sysupgrade.bin").write_bytes(flash)

    # A wrong layout would let the network recovery overwrite the boot code.
    rescue = cs6c.recovery(flash, data)
    check(rescue[split:data+4] == flash[split:data-2]+rescue[data-2:data]+flash[data:data+4], "recovery root filesystem")
    for name, file in (("flash", flash), ("RAM test", ram), ("recovery", rescue)):
        check(cs6c.safe(file), f"network recovery would damage the boot code with the {name} image")
    (folder/"ac10u-v1.1-recovery.bin").write_bytes(rescue)
    print("Network recovery: every image is written behind the factory data only")

    # What the boot code would do, laid out in RAM: kernel loader at 0x80a00000
    # and the whole firmware partition at 0x00e00000.
    body = cs6c.check(ram)
    check(KERNEL_RAM+len(body) < RAMFLASH, "loader overlaps the RAM flash")
    payload = (bytes(KERNEL_RAM)+body).ljust(RAMFLASH, b"\0")+ram.ljust(PART, b"\xff")
    crc = binascii.crc32(payload)
    entry = KSEG0+KERNEL_RAM
    image = loader(len(payload),entry,crc)+payload
    check(len(image) < 0x1800000 and len(image)//512 < 65535, "TFTP size")
    check(not cs6c.scan(image), "network recovery would write parts of the RAM image")
    (folder/"ac10u-openwrt.ram").write_bytes(image)
    meta = dict(kernel="6.18.36",os="OpenWrt RAM rehearsal",machine="Tenda AC10U V1.1",
        bytes=len(image),sha256=hashlib.sha256(image).hexdigest(),
        payload_crc32=f"{crc:08x}",loader_address=f"{BASE:08X}",
        loader_bytes=HEADER,kernel_load=f"{KSEG0:08X}",kernel_entry=f"{entry:08X}",
        recovery_image="ac10u-v1.1-recovery.bin",recovery_sha256=hashlib.sha256(rescue).hexdigest(),
        flash_image="ac10u-v1.1-sysupgrade.bin",flash_bytes=len(flash),
        flash_sha256=hashlib.sha256(flash).hexdigest(),uart_baud=115200)
    text=json.dumps(meta,indent=2)+"\n"
    (folder/"manifest.json").write_text(text,encoding="ascii")
    print(text)


if __name__ == "__main__":
    main(Path(sys.argv[1]), sys.argv[2])
