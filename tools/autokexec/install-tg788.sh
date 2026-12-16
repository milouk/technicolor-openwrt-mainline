#!/bin/bash
# Install the guarded auto-kexec on the TG788's STOCK firmware (writes files to
# the stock overlay in flash; reversible with uninstall-tg788.sh).
# DO NOT RUN without the owner's go-ahead.
# usage: tools/autokexec/install-tg788.sh <release openwrt.elf>
set -eu
cd "$(dirname "$0")/../.."
ELF=${1:?openwrt release ELF}
SP=${TG788_SP:-/tmp/tg788}; mkdir -p "$SP/srv"
cp "$ELF" "$SP/srv/openwrt.elf"
cp tools/kexec/dist/kexec_tch_rel.ko "$SP/srv/kexec_tch.ko"
cp /tmp/tg788/rdmem/rdmem "$SP/srv/rdmem" 2>/dev/null || { echo "build tools/rdmem.c first"; exit 1; }
cp tools/autokexec/S99mainline "$SP/srv/S99mainline"
lsof -nP -iTCP:8000 -sTCP:LISTEN >/dev/null 2>&1 || { (cd "$SP/srv" && exec python3 -m http.server 8000 >/dev/null 2>&1) & sleep 1; }
./tools/rssh788 'df -k /root | tail -1; mkdir -p /root/mainline && cd /root/mainline &&
for f in openwrt.elf kexec_tch.ko rdmem; do wget -q http://192.168.1.100:8000/$f -O $f || exit 1; done &&
chmod 755 rdmem && wget -q http://192.168.1.100:8000/S99mainline -O /etc/init.d/mainline &&
chmod 755 /etc/init.d/mainline && /etc/init.d/mainline enable && rm -f fails && ls -la /root/mainline /etc/init.d/mainline && sync'
echo "installed: power-cycle the TG788; it boots stock, then kexecs ~440 s later (after switch/voice init settles)"
