# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/image.mk

DTS_DIR := ../dts
# The boot code copies the kernel here and jumps to its first byte.
LOADER_LOADADDR := 0x80a00000
RAMSIZE := 0x04000000

# From Putpocket/iptime-a2004mu-openwrt: generic lzma-loader, linked for the
# address above, _start placed first, load base and entry read from the ELF.
define Build/loader-kernel
	rm -rf $@.src
	mkdir -p $@.src
	$(CP) ../../generic/image/lzma-loader/src/* $@.src/
	cp "$@" "$@.src/vmlinux.lzma"
	$(SED) 's/unsigned char \*\*buffer/const unsigned char **buffer/' \
		-e 's/unsigned char \*buffer;/const unsigned char *buffer;/' \
		$@.src/decompress.c
	$(SED) 's|(unsigned char\*)KERNEL_ENTRY|(unsigned char*)KERNEL_LOAD|' \
		$@.src/decompress.c
	cp ./loader-dbg.h $@.src/loader-dbg.h
	$(SED) 's|#include "LzmaDecode.h"|#include "LzmaDecode.h"\n#include "loader-dbg.h"|' \
		$@.src/decompress.c
	$(SED) 's|\tdata = lzma_start;|\tdbg_puts("AC10U: unpacking kernel\\n");\n\tdata = lzma_start;|' \
		$@.src/decompress.c
	$(SED) 's|\t\tblast_dcache(dcache_size, dcache_lsize);|\t\tdbg_puts("AC10U: starting kernel\\n");\n\t\tblast_dcache(dcache_size, dcache_lsize);|' \
		$@.src/decompress.c
	$(SED) 's/^LEAF(_start)/.section .text.start,"ax",@progbits\nLEAF(_start)/' \
		$@.src/start.S
	$(SED) 's/*(.text.entry)/KEEP(*(.text.start))\n    *(.text.entry)/' \
		$@.src/lzma.lds.in
	set -e; \
	kload=`python3 ./kernel-addrs.py --load $(KDIR)/vmlinux.elf`; \
	kentry=`python3 ./kernel-addrs.py --entry $(KDIR)/vmlinux.elf`; \
	echo "CFLAGS += -DKERNEL_LOAD=$$kload" >> $@.src/Makefile; \
	$(MAKE) -C $@.src \
		CC="$(TARGET_CC) -EL" \
		LD="$(TARGET_CROSS)ld -EL" \
		OBJDUMP="$(TARGET_CROSS)objdump -EL" \
		O_FORMAT=elf32-tradlittlemips \
		CROSS_COMPILE="$(TARGET_CROSS)" \
		LOADADDR=$(LOADER_LOADADDR) \
		KERNEL_ENTRY=$$kentry \
		RAMSIZE=$(RAMSIZE) \
		all
	mv "$@.src/lzma.bin" "$@"
	rm -rf $@.src
endef

define Build/ac10u-header
	python3 ./cs6c.py "$@" "$@.new"
	mv "$@.new" "$@"
endef

define Device/Default
  PROFILES := Default
  KERNEL_DEPENDS = $$(wildcard $$(DTS_DIR)/*.dts) $$(wildcard ./*.py)
  KERNEL := kernel-bin | append-dtb | lzma | loader-kernel | ac10u-header
  BLOCKSIZE := 64k
  IMAGE_SIZE := 8000k
  IMAGES := sysupgrade.bin
  IMAGE/sysupgrade.bin := append-kernel | pad-to $$$$(BLOCKSIZE) | \
	append-rootfs | pad-rootfs | check-size | append-metadata
endef

define Device/tenda_ac10u-v1
  DEVICE_VENDOR := Tenda
  DEVICE_MODEL := AC10U
  DEVICE_VARIANT := V1.1
  DEVICE_DTS := rtl8197f-tenda-ac10u-v1
  SUPPORTED_DEVICES := tenda,ac10u-v1.1
endef
TARGET_DEVICES += tenda_ac10u-v1

# Same kernel and root filesystem, the flash is replaced by RAM. Never flash it.
define Device/tenda_ac10u-v1-ramtest
  $(Device/tenda_ac10u-v1)
  DEVICE_VARIANT := V1.1 RAM test
  DEVICE_DTS := rtl8197f-tenda-ac10u-v1-ramtest
  SUPPORTED_DEVICES := tenda,ac10u-v1.1-ramtest
endef
TARGET_DEVICES += tenda_ac10u-v1-ramtest

$(eval $(call BuildImage))
