# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

ARCH:=mipsel
BOARD:=rtl819x
BOARDNAME:=Realtek RTL819x-class routers
DEVICE_TYPE:=router
FEATURES:=squashfs pci usb
SUBTARGETS:=rtl8197f

KERNEL_PATCHVER:=6.18

include $(INCLUDE_DIR)/target.mk

DEFAULT_PACKAGES += netifd uci ubus

$(eval $(call BuildTarget))
