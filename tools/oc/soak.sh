#!/bin/sh
# 800 MHz soak test, runs ON the TG788 (mainline): both CPU threads loop
# over two checksums - a 16 MB zero stream (CPU + memory bandwidth) and a
# 12 MB random file held in tmpfs (data must stay intact in RAM) - and log
# every mismatch; temperature + uptime every 60 s. Stop: touch /tmp/soak.stop
# Log: /tmp/soak.log   (tools/oc/soak-check.sh reads it from the Mac)
L=/tmp/soak.log; : > $L; rm -f /tmp/soak.stop
REF=$(dd if=/dev/zero bs=1M count=16 2>/dev/null | md5sum | cut -d' ' -f1)
dd if=/dev/urandom of=/tmp/soak.bin bs=1M count=12 2>/dev/null
REF2=$(md5sum /tmp/soak.bin | cut -d' ' -f1)
echo "START $(date +%s) cpus=$(cat /sys/devices/system/cpu/online) ref=$REF ref2=$REF2 $(dmesg | grep -o 'CPU clock.*' | head -1)" >> $L
worker() {
	n=0; bad=0
	while [ ! -e /tmp/soak.stop ]; do
		s=$(dd if=/dev/zero bs=1M count=16 2>/dev/null | md5sum | cut -d' ' -f1)
		[ "$s" = "$REF" ] || { bad=$((bad + 1)); echo "W$1 BAD zero $s $(date +%s)" >> $L; }
		s=$(md5sum /tmp/soak.bin | cut -d' ' -f1)
		[ "$s" = "$REF2" ] || { bad=$((bad + 1)); echo "W$1 BAD file $s $(date +%s)" >> $L; }
		n=$((n + 1))
		[ $((n % 25)) -eq 0 ] && echo "W$1 n=$n bad=$bad $(date +%s)" >> $L
	done
	echo "W$1 DONE n=$n bad=$bad" >> $L
}
worker 1 & worker 2 &
while [ ! -e /tmp/soak.stop ]; do
	echo "T $(date +%s) $(cat /sys/class/hwmon/hwmon0/temp1_input) up=$(cut -d. -f1 /proc/uptime)" >> $L
	sleep 60
done
wait
echo "END $(date +%s)" >> $L
