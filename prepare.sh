#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
stage=prepare
source "$(dirname "$0")/env.sh"
packages=(build-essential bison flex clang gawk gettext git libncurses-dev libssl-dev
          python3 python3-setuptools python3-dev python3-pyelftools rsync libelf-dev
          unzip zlib1g-dev file wget curl ca-certificates xz-utils bzip2 patch
          cpio bc zstd device-tree-compiler binutils-mipsel-linux-gnu time swig procps)
missing=()
for p in "${packages[@]}"; do
    if ! dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'ok installed'; then
        missing+=("$p")
    fi
done
if (( ${#missing[@]} )); then
    echo "Debian build packages needed: ${missing[*]}"
    sudo_cmd=()
    if (( EUID )); then sudo_cmd=(sudo); fi
    "${sudo_cmd[@]}" apt-get update
    "${sudo_cmd[@]}" apt-get install -y --no-install-recommends "${missing[@]}"
fi
unprivileged_build
fetch_tree() {
    local dest=$1 repo=$2 rev=$3 tmp
    if [[ ! -e "$dest" ]]; then
        echo "Checking out $repo $rev"
        tmp=$(mktemp -d "$work/clone.XXXXXX")
        git -C "$tmp" init -q
        if git -C "$tmp" -c http.version=HTTP/1.1 fetch --no-tags --depth=1 "https://github.com/$repo.git" "$rev"; then
            git -C "$tmp" -c advice.detachedHead=false checkout -q --detach FETCH_HEAD
            test "$(git -C "$tmp" rev-parse HEAD)" = "$rev"
        else
            tmp=$(mktemp -d "$work/archive.XXXXXX")
            curl --proto '=https' -fLsS --retry 3 "https://codeload.github.com/$repo/tar.gz/$rev" -o "$tmp/source.tgz"
            python3 - "$tmp/source.tgz" "$rev" <<'PY'
import sys,tarfile
with tarfile.open(sys.argv[1]) as archive:
    assert archive.next().name.endswith('-'+sys.argv[2])
PY
            tar -xzf "$tmp/source.tgz" --strip-components=1 -C "$tmp"
            mv "$tmp/source.tgz" "$work/$rev.tgz"
        fi
        echo "$rev" > "$tmp/.ac10u-rev"
        mv -T "$tmp" "$dest"
    fi
    test "$(cat "$dest/.ac10u-rev")" = "$rev"
}
fetch_tree "$tree" openwrt/openwrt "$owrev"
fetch_tree "$ref" Putpocket/iptime-a2004mu-openwrt "$rtkrev"
cd "$tree"
patchfile="$ref/patches/openwrt/0001-iptime-a2004mu-rtl8197f-support.patch"
if [[ ! -e .ac10u-wireless ]]; then
    git apply --include='package/kernel/mac80211/*' --include='package/network/config/wifi-scripts/*' "$patchfile"
    cp -a "$ref/package/kernel/rtl8192cd" package/kernel/
    mkdir -p target/linux/rtl819x
    touch .ac10u-wireless
fi
mkdir -p dl
kernel=linux-6.18.36.tar.xz
if [[ -f "$HOME/ac10u-build-6.18.36/downloads/$kernel" ]]; then
    cp -n "$HOME/ac10u-build-6.18.36/downloads/$kernel" dl/
    echo "fbab86c9f471c81075b280cca30bd85d790c060063a1245859b6344b07c9c44e  dl/$kernel" | sha256sum -c -
fi
# LuCI and a few build helpers come from two feeds, pinned to exact revisions.
cp "$src/feeds.conf" feeds.conf
update=-i
while read -r _ name url; do
    [[ "$(git -C "feeds/$name" rev-parse HEAD 2>/dev/null || true)" == "${url##*^}" ]] || update=-a
done < feeds.conf
./scripts/feeds update "$update"
./scripts/feeds install luci-base luci-mod-admin-full luci-theme-bootstrap luci-app-firewall luci-proto-ppp luci-proto-ipv6
configure
runmake tools/install
runmake toolchain/install
runmake download
echo 'OPENWRT TOOLCHAIN READY'
