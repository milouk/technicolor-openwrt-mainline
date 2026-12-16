#!/bin/bash
# First persistent-settings writes on the TG788, verified from both sides.
# Run with mainline up. Needs /tmp/tg788/mtdoob (tools/mtdoob, cross-built)
# and the repo's board-files/usr/sbin/mainline-config.
#
#  A0 mainline: spare-area snapshot of every block of stock_modoverlay
#  A1 write a 320 KB random test file (spills into a fresh, stock-erased
#     block: data lands on a page whose spare holds stock's cleanmarker),
#     with jffs2's GC thread stopped; read back from flash on a fresh mount;
#     ECC counters + kernel log; second snapshot -> diff (nothing erased,
#     no cleanmarker lost); full ECC scan
#  A2 delete the test file, then the real `mainline-config save` + status
#  B  reboot to stock, hold it (DISABLE): stock's kernel log, stock reads
#     our file and checks its md5, stock's own files, free space
#  C  release (rm DISABLE), reboot: back to mainline via auto-kexec
# Every stage after a write is gated: on any read-back mismatch, new ECC
# failure or uncorrectable sector the script stops and leaves the box on
# mainline, for a deliberate decision. (2026-11-21: an ungated run went on
# to reboot into stock right after a write had failed.)
set -u
cd "$(dirname "$0")/.."
stop() { echo "STOP: $*  (box left as is; nothing else written; review before rebooting)"; exit 3; }
M=/tmp/tg788/m	# ssh to mainline (debug key)
OUT=/tmp/tg788/persist-$(date +%H%M); mkdir -p "$OUT"
S() { timeout 120 ./tools/rssh788 "$1" 2>&1 | tr -d '\r' | grep -vE '^spawn|Warning: Perm|password:'; }

echo "=== A0: stage tools, baseline snapshot ($OUT)"
$M 'cat > /tmp/mtdoob && chmod +x /tmp/mtdoob' < /tmp/tg788/mtdoob || { echo "mainline not reachable"; exit 1; }
$M 'cat > /tmp/mainline-config && chmod +x /tmp/mainline-config' < openwrt-bmips-63381/board-files/usr/sbin/mainline-config
N=$($M "grep '\"stock_modoverlay\"' /proc/mtd | cut -d: -f1 | sed 's/mtd//'")
[ -n "$N" ] || { echo "no stock_modoverlay partition"; exit 1; }
$M "grep -c jffs2_xattr /proc/kallsyms | sed 's/^/mainline jffs2 xattr symbols: /'; /tmp/mtdoob snap /dev/mtd$N" > "$OUT/snap0.txt"
head -1 "$OUT/snap0.txt"; tail -1 "$OUT/snap0.txt"

echo "=== A1: 320 KB test write, GC stopped, read back from flash"
$M "N=$N"'; dev=/dev/mtdblock$N; D=/var/run/wt.mnt; mkdir -p $D
	e0=$(cat /sys/class/mtd/mtd$N/ecc_failures); c0=$(cat /sys/class/mtd/mtd$N/corrected_bits)
	head -c 327680 /dev/urandom > /tmp/wt.bin; s=$(md5sum /tmp/wt.bin | cut -d" " -f1)
	dmesg -c >/dev/null
	mount -t jffs2 -o rw,noatime,compr=zlib $dev $D || exit 1
	for p in /proc/[0-9]*; do [ "$(cat $p/comm 2>/dev/null)" = "jffs2_gcd_mtd$N" ] && kill -KILL ${p#/proc/}; done
	sleep 1; echo "GC threads left: $(cat /proc/[0-9]*/comm 2>/dev/null | grep -c jffs2_gcd)"
	df -k $D | tail -1 | sed "s/^/rw mount: /"
	mkdir -p $D/mainline-cfg && cp /tmp/wt.bin $D/mainline-cfg/.writetest.bin && sync && umount $D
	mount -t jffs2 -o ro $dev $D && r=$(md5sum $D/mainline-cfg/.writetest.bin | cut -d" " -f1); umount $D
	echo "test file md5: written $s, read back $r -> $([ "$s" = "$r" ] && echo MATCH || echo MISMATCH)"
	echo "ecc_failures $e0 -> $(cat /sys/class/mtd/mtd$N/ecc_failures), corrected_bits $c0 -> $(cat /sys/class/mtd/mtd$N/corrected_bits)"
	echo "--- kernel log:"; dmesg | grep -iE "jffs2|ecc|nand|uncorr|mtd" || echo "(no jffs2/nand messages)"' | tee "$OUT/a1.txt"
grep -q "MATCH$" "$OUT/a1.txt" || stop "test file read-back from flash failed"
awk '/^ecc_failures/ { seen=1; b=$4; sub(/,/,"",b); if ($2 != b) bad=1 } END { exit (bad || !seen) }' "$OUT/a1.txt" || stop "ECC failures appeared during the test write"
$M "/tmp/mtdoob snap /dev/mtd$N" > "$OUT/snap1.txt"
echo "--- blocks whose page-0 spare changed (expect only free+CM -> data+CM, CM bytes kept):"
diff <(grep '^B' "$OUT/snap0.txt") <(grep '^B' "$OUT/snap1.txt") | grep '^[<>]' | head -12
diff <(grep '^B' "$OUT/snap0.txt") <(grep '^B' "$OUT/snap1.txt") | grep '^>' | awk '{print $4}' | sort | uniq -c | sed 's/^/changed-to /'
$M "/tmp/mtdoob scan /dev/mtd$N" | tee "$OUT/scan1.txt" | tail -3
grep -q "^# scan: .* 0 with uncorrectable" "$OUT/scan1.txt" || stop "uncorrectable sectors after the test write"
# a block that had stock's cleanmarker before must still have it (blocks
# that were already bad, like B262-B264 since 2026-11-21, show no spare)
awk 'NR == FNR { if (/^B/) cm0[$1] = (substr($5, 5, 18) == "ff1985200300000008"); next }
     /^B/ { if (cm0[$1] && substr($5, 5, 18) != "ff1985200300000008") { print "LOST CLEANMARKER: " $0; bad = 1 } }
     END { exit bad }' "$OUT/snap0.txt" "$OUT/snap1.txt" || stop "a cleanmarker changed"

echo "=== A2: remove the test file; real settings save"
$M "N=$N"'; dev=/dev/mtdblock$N; D=/var/run/wt.mnt; mkdir -p $D
	mount -t jffs2 -o rw,noatime,compr=zlib $dev $D || exit 1
	for p in /proc/[0-9]*; do [ "$(cat $p/comm 2>/dev/null)" = "jffs2_gcd_mtd$N" ] && kill -KILL ${p#/proc/}; done
	rm -f $D/mainline-cfg/.writetest.bin; sync; umount $D; rmdir $D
	/tmp/mainline-config save; logread -e mainline-config | tail -2
	/tmp/mainline-config status 2>&1 | head -6
	echo "ecc_failures now $(cat /sys/class/mtd/mtd$N/ecc_failures)"' | tee "$OUT/a2.txt"
grep -q "settings saved" "$OUT/a2.txt" || stop "the real settings save did not verify"
$M "/tmp/mtdoob snap /dev/mtd$N" > "$OUT/snap2.txt"; tail -1 "$OUT/snap2.txt"
$M "/tmp/mtdoob scan /dev/mtd$N" | tee "$OUT/scan2.txt" | tail -1
grep -q "^# scan: .* 0 with uncorrectable" "$OUT/scan2.txt" || stop "uncorrectable sectors after the settings save"

echo "=== B: reboot to stock, hold it there"
$M reboot >/dev/null 2>&1; sleep 60
for i in $(seq 1 60); do timeout 10 ./tools/rssh788 'echo RDY' 2>/dev/null | tr -d '\r' | grep -qx RDY && break; sleep 5; done
S 'touch /root/mainline/DISABLE; echo "stock up $(cut -d. -f1 /proc/uptime)s, auto-kexec held"
   echo "--- stock kernel log (jffs2/nand/ecc):"; dmesg | grep -iE "jffs2|ecc|uncorr" | head -8 || true
   echo "--- overlay:"; mount | grep modoverlay; df -k /modoverlay | tail -1
   echo "--- our file, as stock reads it:"; ls -la /modoverlay/mainline-cfg/
   echo "tgz md5 $(md5sum /modoverlay/mainline-cfg/config.tgz | cut -d" " -f1) / recorded $(cat /modoverlay/mainline-cfg/config.md5)"
   tar tzf /modoverlay/mainline-cfg/config.tgz | head -5
   echo "--- stock files:"; md5sum /root/mainline/openwrt.elf /root/mainline/kexec_tch.ko
   echo "ecc_failures (stock) $(cat /sys/class/mtd/mtd3/ecc_failures 2>/dev/null)"' | tee "$OUT/stock.txt"
# patch 212 restores the strap CPU divider on reboot (the SYSPLL keeps it
# across a warm reset): stock's clock must now run at real time. One SSH
# connection, the Mac timestamps each line as it arrives, so login time
# doesn't enter the measurement.
printf '#!/bin/sh\necho root\n' > /tmp/tg788/askpass_root.sh; chmod +x /tmp/tg788/askpass_root.sh
(sleep 25; echo) | SSH_ASKPASS=/tmp/tg788/askpass_root.sh SSH_ASKPASS_REQUIRE=force DISPLAY=:0 timeout 60 \
	ssh -o PubkeyAuthentication=no -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR \
	-o KexAlgorithms=+diffie-hellman-group14-sha1,diffie-hellman-group1-sha1 -o HostKeyAlgorithms=+ssh-rsa \
	-o PubkeyAcceptedAlgorithms=+ssh-rsa -o Ciphers=+aes128-ctr,aes256-ctr,3des-cbc,aes128-cbc -o MACs=+hmac-sha1 \
	root@192.168.1.254 'cut -d" " -f1 /proc/uptime; read x; cut -d" " -f1 /proc/uptime' 2>/dev/null |
	while read l; do echo "$(python3 -c 'import time;print(time.time())') $l"; done > "$OUT/clk.txt"
python3 - "$OUT/clk.txt" <<'EOF' | tee -a "$OUT/stock.txt"
import sys
L = [l.split() for l in open(sys.argv[1]) if len(l.split()) == 2]
if len(L) < 2:
    print("stock clock: not measured")
else:
    (t0, u0), (t1, u1) = [(float(a), float(b)) for a, b in L[:2]]
    print(f"stock clock: uptime +{u1-u0:.2f} s over {t1-t0:.2f} s real = {(u1-u0)/(t1-t0):.3f}x (1.000 = strap clock restored; 1.333 = still at 800 MHz)")
EOF

echo "=== C: release, back to mainline"
S 'rm -f /root/mainline/DISABLE && sync && reboot' >/dev/null
echo "stock rebooting; mainline back in ~10 min via auto-kexec. Logs: $OUT"
