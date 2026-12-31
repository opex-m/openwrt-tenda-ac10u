#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -Eeuo pipefail
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export LC_ALL=C
cd "$(dirname "$0")"
src=$PWD
work="$HOME/ac10u-openwrt-618"
tree="$work/openwrt"
ref="$work/rtl8197f"
owrev=6e9fd1c3ba6bf486a044ed9d640a77dd50b6cbc2
rtkrev=0969c3476c55bcbb06196a617051210d8533af75
mkdir -p "$work"
if [[ -z "${AC10U_CHILD:-}" ]]; then
mkdir -p "$src/logs"
exec 9>"$work/job.lock"
if ! flock -n 9; then
    if [[ "$stage" != build ]]; then echo 'Another AC10U job is running'; exit 1; fi
    echo 'Waiting for the OpenWrt prepare job. Leave both windows open.'
    flock -w 14400 9 || { echo 'Previous build has not finished'; exit 1; }
fi
exec > >(tee "$src/logs/$stage.log") 2>&1
fi
trap 'echo "STOP $stage line $LINENO rc=$? $(date -u)"' ERR
jobs=$(nproc)
if ((jobs>10)); then jobs=10; fi
echo "OpenWrt $stage | $(date -u) | jobs=$jobs"
df -h "$work" | tail -1
unprivileged_build() {
    (( EUID == 0 )) || return 0
    local home uid gid
    uid=$(id -u nobody)
    gid=$(id -g nobody)
    if [[ ! -f "$work/build-home" ]]; then
        home=$(mktemp -d /var/tmp/ac10u-wsl.XXXXXXXX)
        mkdir -p "$home/ac10u-openwrt-618"
        if [[ -d "$tree" && -d "$ref" ]]; then
            echo 'Reusing the verified sources and downloads for the unprivileged build.'
            rsync -a --exclude=/openwrt/build_dir/ --exclude=/openwrt/staging_dir/ \
                --exclude=/openwrt/tmp/ --exclude=/openwrt/logs/ --exclude=/openwrt/bin/ \
                "$tree" "$ref" "$home/ac10u-openwrt-618/"
        fi
        chown -Rh "$uid:$gid" "$home"
        printf '%s\n' "$home" > "$work/build-home"
    else
        home=$(cat "$work/build-home")
    fi
    [[ "$home" =~ ^/var/tmp/ac10u-wsl\.[a-zA-Z0-9]{8}$ && -d "$home" ]]
    mkdir -p "$src/logs" "$src/out"
    chown "$uid:$gid" "$src/logs" "$src/out" || true    # not possible on Windows drives, not needed there
    echo 'Running OpenWrt make without root privileges'
    exec setpriv --reuid="$uid" --regid="$gid" --clear-groups --no-new-privs \
        env -i HOME="$home" USER=nobody LOGNAME=nobody PATH="$PATH" AC10U_CHILD=1 \
        bash "$src/$stage.sh"
}
runmake() {
    local target=$1 target_log
    target_log=$(echo "$target" | tr / -).log
    shift
    echo "BEGIN $target $(date -u)"
    make -j"$jobs" "$target" "$@" 2>&1 | tee "$work/$target_log" | awk '{print;fflush()}' || {
        echo "Parallel build stopped. Retrying $target with a verbose single job."
        make -j1 "$target" V=s "$@" > "$work/$target_log.verbose" 2>&1 || {
            tail -85 "$work/$target_log.verbose" | cut -c1-350
            grep -iE 'error:|failed to|cannot |no rule|fatal:|no such file|undefined reference' "$work/$target_log.verbose" | grep -v '^for mod in ' | tail -30 | cut -c1-350 || true
            return 1
        }
    }
    echo "DONE $target $(date -u)"
}
configure() {
    rsync -rlt --checksum "$src/target/" target/linux/rtl819x/
    cp "$src/ac10u.config" .config
    make defconfig
    cp .config "$src/logs/openwrt.config" || echo 'Config copy skipped'
    grep -qx 'CONFIG_TARGET_rtl819x_rtl8197f=y' .config
}
