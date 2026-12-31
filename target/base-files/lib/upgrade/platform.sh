# SPDX-License-Identifier: GPL-2.0-only
REQUIRE_IMAGE_METADATA=1
PART_NAME=firmware
RAMFS_COPY_BIN='fwtool'

platform_check_image() {
	[ "$(board_name)" = "tenda,ac10u-v1.1" ] || {
		echo "Unsupported board"
		return 1
	}
	# "cs6c", load address 0x80a00000, flash address 0x30000
	[ "$(dd if="$1" bs=12 count=1 2>/dev/null | hexdump -v -e '1/1 "%02x"')" = \
		"6373366380a0000000030000" ] || {
		echo "Not an AC10U image"
		return 1
	}
	return 0
}

platform_do_upgrade() {
	default_do_upgrade "$1"
}
