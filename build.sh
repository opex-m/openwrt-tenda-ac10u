#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
stage=build
source "$(dirname "$0")/env.sh"
if [[ -z "${AC10U_CHILD:-}" ]]; then
    bash "$src/status.sh" 9>&- >/dev/null 2>&1 &
fi
unprivileged_build
test "$(cat "$tree/.ac10u-rev")" = "$owrev"
test "$(cat "$ref/.ac10u-rev")" = "$rtkrev"
cd "$tree"
test -f .ac10u-wireless
python3 -B "$src/adapt.py" "$ref"
configure
for opt in TARGET_DEVICE_rtl819x_rtl8197f_DEVICE_tenda_ac10u-v1 TARGET_DEVICE_rtl819x_rtl8197f_DEVICE_tenda_ac10u-v1-ramtest TARGET_ROOTFS_SQUASHFS PACKAGE_kmod-rtl8192cd PACKAGE_kmod-rtw88-8822be PACKAGE_rtl8822be-firmware PACKAGE_kmod-usb-ehci PACKAGE_kmod-usb-storage PACKAGE_wpad-basic-mbedtls PACKAGE_mtd PACKAGE_dropbear PACKAGE_kmod-gpio-button-hotplug PACKAGE_ppp PACKAGE_ppp-mod-pppoe PACKAGE_odhcp6c PACKAGE_odhcpd-ipv6only PACKAGE_luci-base PACKAGE_luci-mod-admin-full PACKAGE_luci-mod-network PACKAGE_luci-mod-status PACKAGE_luci-mod-system PACKAGE_luci-theme-bootstrap PACKAGE_luci-app-firewall PACKAGE_luci-proto-ppp PACKAGE_luci-proto-ipv6 PACKAGE_uhttpd PACKAGE_uhttpd-mod-ubus PACKAGE_luci-i18n-base-ru PACKAGE_luci-i18n-firewall-ru; do
    grep -qx "CONFIG_$opt=y" .config || { echo "Missing config: $opt"; exit 1; }
done
for opt in TARGET_ROOTFS_INITRAMFS PACKAGE_apk-mbedtls PACKAGE_ca-bundle PACKAGE_ethtool; do
    if grep -qx "CONFIG_$opt=y" .config; then echo "Unwanted config: $opt"; exit 1; fi
done
mkdir -p "$src/out"
verify="$work/verify-spi"
mkdir -p "$verify"
for v in "" -ramtest; do dtc -q -I dts -O dtb -o "$verify/dtb$v" target/linux/rtl819x/dts/rtl8197f-tenda-ac10u-v1$v.dts; done
python3 -B "$src/test_loader.py"
if [[ ! -f "$work/.ready-$owrev" ]] && ! grep -q '^OPENWRT TOOLCHAIN READY' "$src/logs/prepare.log"; then
    echo 'Completing unfinished tools, toolchain or downloads.'
    runmake tools/install
    runmake toolchain/install
    runmake download
    touch "$work/.ready-$owrev"
fi
ap_stamp=$(sha256sum "$src/adapt.py" "$src"/package/kernel/mac80211/patches/rtl/9*.patch "$src"/package/kernel/rtl8192cd/src/*.c | sha256sum | cut -c1-18)
if [[ ! -f "$work/.ap-$ap_stamp" ]]; then
    runmake package/kernel/rtl8192cd/clean
    runmake package/kernel/mac80211/clean
    touch "$work/.ap-$ap_stamp"
fi
runmake world
dir=$(echo build_dir/target-mipsel_*/linux-rtl819x_rtl8197f)
bin=bin/targets/rtl819x/rtl8197f
cp "$dir/vmlinux.elf" "$dir/vmlinux" "$verify/"
cp "$bin"/openwrt-*-tenda_ac10u-v1-squashfs-sysupgrade.bin "$verify/flash.bin"
cp "$bin"/openwrt-*-tenda_ac10u-v1-ramtest-squashfs-sysupgrade.bin "$verify/ramtest.bin"
cp "$(ls -t "$bin"/openwrt-*.manifest | head -1)" "$src/logs/packages.txt"
mipsel-linux-gnu-nm -n "$dir/vmlinux.debug" > "$verify/symbols.txt"
cp "$dir/linux-6.18.36/.config" "$src/logs/linux.config"
python3 -B "$src/pack.py" "$verify" "$PWD/staging_dir/host/bin/unsquashfs4"
cp "$verify/ac10u-openwrt.ram" "$verify/manifest.json" "$verify/ac10u-v1.1-sysupgrade.bin" "$verify/ac10u-v1.1-recovery.bin" "$src/out/"
python3 -B "$src/tenda_web.py" "$src/out/ac10u-v1.1-sysupgrade.bin" "$src/out/ac10u-v1.1-from-tenda.bin"
echo 'OPENWRT SPI IMAGE BUILT, NOT FLASHED'
