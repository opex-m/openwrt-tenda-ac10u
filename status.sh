#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Bench-only monitoring: output aggregate counts, never command lines.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p logs
exec > >(tee logs/status.log) 2>&1
work="$HOME/ac10u-openwrt-618"
if [[ -f "$work/build-home" ]]; then
    home=$(cat "$work/build-home")
    [[ "$home" =~ ^/var/tmp/ac10u-wsl\.[a-zA-Z0-9]{8}$ ]]
else
    home="$HOME"
fi
tree="$home/ac10u-openwrt-618/openwrt"
test -d "$tree/build_dir"
echo 'Monitoring only. You may close this window at any time.'
for ((n=0;n<240;n++)); do
    date -u
    if flock -n "$work/job.lock" true; then echo 'Build lock released.'; break; fi
    awk '/^(MemAvailable|SwapFree):/ {printf "%s %.1f GiB ", $1,$2/1048576} END {print ""}' /proc/meminfo
    python3 - "$tree" <<'PY'
import sys
from collections import Counter
from pathlib import Path
u=Path(sys.argv[1]).stat().st_uid
names=Counter()
for f in Path('/proc').glob('[0-9]*/comm'):
    try:
        if f.stat().st_uid!=u:
            continue
        name=f.read_text().strip()
        if name in 'cc1 cc1plus ld ld.lld make ninja cmake curl wget git xz as rustc python3'.split():
            names[name]+=1
    except OSError:
        continue
print('Active processes:',dict(names))
PY
    find "$tree/build_dir" -name '*.o' -mmin -2 -printf '%P\n' | awk -F/ '{a[$1"/"$2]++} END {for (k in a) print "objects last 2 min",k,a[k]}' | sort -k 6rn | head -8 || true
    sleep 60
done
