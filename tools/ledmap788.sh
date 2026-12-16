#!/bin/bash
# Map the TG788's stock LED names to hardware, read-only apart from LED state.
# On STOCK (192.168.1.254): for every /sys/class/leds entry, switch it off then
# on and read the LED controller (0x10000300, 55 words) and the GPIO dir/data
# banks (0x10000180/0x10000194, 5 words each) with tools/rdreg after each step.
# Also dumps debugfs gpio and each LED's driver. LED triggers and brightness
# are restored at the end; nothing else on the box is changed.
# usage: tools/ledmap788.sh   (needs the Mac on 192.168.1.100, stock booted)
# output: re/live/tg788v3/ledmap-<ts>.txt (+ .decoded.txt)
set -u
cd "$(dirname "$0")/.."
SP=${TG788_SP:-/tmp/tg788}; mkdir -p "$SP/srv"
cp tools/rdreg/dist/rdreg.ko "$SP/srv/rdreg.ko"
if ! lsof -nP -iTCP:8000 -sTCP:LISTEN >/dev/null 2>&1; then
	(cd "$SP/srv" && exec python3 -m http.server 8000 >/dev/null 2>&1) & sleep 1
fi
TS=$(date +%Y%m%d-%H%M%S); OUT=re/live/tg788v3/ledmap-$TS.txt

cat > "$SP/srv/ledmap.sh" <<'EOS'
#!/bin/sh
R=/tmp/rdreg.ko; O=/tmp/ledmap.out; : > $O
REGS=0x10000300:55,0x10000180:5,0x10000194:5
snap() { dmesg -c >/dev/null; insmod $R regs=$REGS 2>/dev/null; dmesg -c | grep "rdreg: 1" | sed "s/^.*rdreg: /$1 /" >> $O; }
mount -t debugfs none /sys/kernel/debug 2>/dev/null
{ echo "==GPIODBG"; cat /sys/kernel/debug/gpio 2>/dev/null; } >> $O
for L in /sys/class/leds/*; do
	n=$(basename $L)
	echo "==LED $n drv=$(basename $(readlink $L/device/driver 2>/dev/null) 2>/dev/null) max=$(cat $L/max_brightness)" >> $O
done
snap BASE
for L in /sys/class/leds/*; do
	n=$(basename $L); t=$(sed 's/.*\[\(.*\)\].*/\1/' $L/trigger); b=$(cat $L/brightness)
	echo none > $L/trigger
	echo 0 > $L/brightness; snap "OFF:$n"
	cat $L/max_brightness > $L/brightness; snap "ON:$n"
	echo $t > $L/trigger 2>/dev/null; echo $b > $L/brightness
done
echo "==END" >> $O
EOS

ssh_stock() { ./tools/rssh788 "$1"; }
ssh_stock "wget -q http://192.168.1.100:8000/rdreg.ko -O /tmp/rdreg.ko && wget -q http://192.168.1.100:8000/ledmap.sh -O /tmp/ledmap.sh && sh /tmp/ledmap.sh; cat /tmp/ledmap.out" \
	| tr -d '\r' | sed -n '/==GPIODBG/,/==END/p' > "$OUT"
echo "saved $OUT ($(wc -l < "$OUT") lines)"

# decode: for each LED, which 32-bit words differ between OFF and ON
python3 - "$OUT" > "${OUT%.txt}.decoded.txt" <<'PY'
import sys, collections
snaps = collections.defaultdict(dict)
for line in open(sys.argv[1]):
    p = line.split()
    if len(p) >= 3 and p[1].endswith(':') and p[0] != '==LED':
        tag, base = p[0], int(p[1][:-1], 16)
        for i, w in enumerate(p[2:6]):
            try: snaps[tag][base + 4 * i] = int(w, 16)
            except ValueError: pass
leds = sorted({t.split(':', 1)[1] for t in snaps if t.startswith('ON:')})
for n in leds:
    off, on = snaps.get('OFF:' + n, {}), snaps.get('ON:' + n, {})
    diffs = [(a, off[a], on[a]) for a in sorted(on) if a in off and off[a] != on[a]]
    d = ', '.join(f'{a:08x}: {o:08x}->{n2:08x} (bits {o ^ n2:#x})' for a, o, n2 in diffs) or 'no register change'
    print(f'{n:18s} {d}')
PY
cat "${OUT%.txt}.decoded.txt"
