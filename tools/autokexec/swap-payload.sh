#!/bin/bash
# Replace the auto-kexec payload on the TG788's stock overlay and boot it.
# The current payload is kept as openwrt-prev.elf.bak (only one backup, to
# fit the 44 MB overlay). The new image is written by STOCK (wget straight
# to its jffs2), md5-checked before it replaces the old one.
# usage: [STOCK_CMD="..."] tools/autokexec/swap-payload.sh <openwrt.elf>
set -u
cd "$(dirname "$0")/../.."
ELF=${1:?openwrt ELF}
MD5=$(md5 -q "$ELF")
SP=${TG788_SP:-/tmp/tg788}; mkdir -p "$SP/srv"
cp "$ELF" "$SP/srv/openwrt-next.elf"
lsof -nP -iTCP:8000 -sTCP:LISTEN >/dev/null 2>&1 || { (cd "$SP/srv" && exec python3 -m http.server 8000 >/dev/null 2>&1) & sleep 1; }
# mainline: debug key (the image has a root password once configured like
# the 789); 192.168.1.1 stays as the bench management address
B() { timeout 20 ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
	-o ConnectTimeout=8 -o LogLevel=ERROR -i ~/.ssh/id_ed25519 root@192.168.1.1 "$@"; }

if ping -c1 -W1000 192.168.1.1 >/dev/null 2>&1; then
	echo "[$(date +%T)] mainline up: rebooting to stock"; B reboot >/dev/null 2>&1; sleep 60
fi
for i in $(seq 1 60); do timeout 10 ./tools/rssh788 'echo RDY' 2>/dev/null | tr -d '\r' | grep -qx RDY && break; sleep 5; done
if [ -n "${STOCK_CMD:-}" ]; then	# optional read-only checks on stock, before the swap
	echo "[$(date +%T)] stock up: running STOCK_CMD"
	timeout 180 ./tools/rssh788 "touch /root/mainline/DISABLE; $STOCK_CMD" 2>&1 | tr -d '\r' | grep -vE '^spawn|Warning: Perm|password:'
fi
echo "[$(date +%T)] stock up: installing $(basename "$ELF") ($MD5)"
OUT=$(timeout 300 ./tools/rssh788 "touch /root/mainline/DISABLE; cd /root/mainline && rm -f openwrt-*.bak && \
wget -q http://192.168.1.100:8000/openwrt-next.elf -O openwrt.elf.new && \
[ \"\$(md5sum openwrt.elf.new | cut -d' ' -f1)\" = '$MD5' ] && mv openwrt.elf openwrt-prev.elf.bak && \
mv openwrt.elf.new openwrt.elf && rm -f DISABLE fails && sync && echo SWAPPED && md5sum openwrt.elf && reboot" 2>&1 | tr -d '\r')
echo "$OUT" | grep -qx SWAPPED || { echo "ABORT: swap failed (DISABLE stays set, old payload kept):"; echo "$OUT" | tail -5; exit 1; }
echo "[$(date +%T)] swapped; stock rebooting -> auto-kexec into the new payload"
for i in $(seq 1 240); do
	if ping -c1 -W700 192.168.1.1 >/dev/null 2>&1; then
		r=$(B 'echo "uptime $(cut -d" " -f1 /proc/uptime) cpus $(cat /sys/devices/system/cpu/online) health $(devmem 0x07ff4ff0 32)"' 2>/dev/null)
		[ -n "$r" ] && { echo "[$(date +%T)] MAINLINE UP: $r"; exit 0; }
	fi
	sleep 4
done
echo "[$(date +%T)] mainline did not answer within ~16 min (the guard falls back to stock after 3 failures)"; exit 2
