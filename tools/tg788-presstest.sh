#!/bin/bash
# Physical check of the TG788 buttons and USB port on mainline (192.168.1.1).
#
# While it runs, the button actions are switched off (the rc.button scripts
# are moved to /tmp, all in RAM), so pressing reset does NOT reboot the box
# and wps/wlan do nothing; every press is only logged. A USB stick that is
# plugged in is mounted READ-ONLY, listed and unmounted again: nothing is
# written to it. Everything is put back at the end (or on Ctrl-C).
#
# usage: tools/tg788-presstest.sh [seconds]     (default 180)
# Then: press and release RESET, WPS and the Wi-Fi button once each, and plug
# in a USB stick.
set -u
SECS=${1:-180}
# mainline via the debug key on the bench address (root has a password)
B=(ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
	-o ConnectTimeout=8 -o LogLevel=ERROR
	-i "$(cd "$(dirname "$0")" && ~/.ssh/id_ed25519" root@192.168.1.1)

restore() { "${B[@]}" 'for f in /tmp/rcb.off/*; do [ -e "$f" ] && mv "$f" /etc/rc.button/; done; rmdir /tmp/rcb.off 2>/dev/null; ls /etc/rc.button | tr "\n" " "' 2>/dev/null; echo "(button actions restored)"; }
trap 'restore; exit 130' INT TERM

"${B[@]}" 'touch /tmp/keepalive; mkdir -p /tmp/rcb.off; for f in reset wps rfkill; do [ -e /etc/rc.button/$f ] && mv /etc/rc.button/$f /tmp/rcb.off/; done; echo "button actions off: $(ls /tmp/rcb.off | tr "\n" " ")"' || { echo "mainline not reachable on 192.168.1.1"; exit 1; }
echo ">>> for the next ${SECS}s: press and release RESET, WPS and the Wi-Fi button once each; plug in a USB stick"

"${B[@]}" "SECS=$SECS"' sh -s' <<'EOS' | tee /tmp/tg788/presstest-$(date +%Y%m%d-%H%M%S).log
seen=""; usbdone=0; armed=0; t0=$(date +%s)
: > /tmp/btn.fifo.log; logread -f -e button >> /tmp/btn.fifo.log 2>/dev/null & LP=$!
sleep 1; logger -t button "presstest-start"	# older log lines are ignored
while [ $(( $(date +%s) - t0 )) -lt $SECS ]; do
	while read -r line; do
		echo "$line" | grep -q "button: presstest-start" && { armed=1; continue; }
		[ $armed = 1 ] || continue
		echo "$line" | grep -q "button: " || continue
		b=$(echo "$line" | sed 's/.*button: \([a-z]*\).*/\1/')
		echo "  [$(date +%T)] $(echo "$line" | sed 's/.*button: //')"
		case " $seen " in *" $b "*) ;; *) seen="$seen $b";; esac
	done < /tmp/btn.fifo.log
	: > /tmp/btn.fifo.log
	if [ $usbdone = 0 ] && ls /sys/bus/usb/devices/ | grep -q '^1-1$\|^2-1$'; then
		sleep 3; usbdone=1
		d=$(ls /sys/bus/usb/devices/ | grep -E '^[12]-1$' | head -1)
		echo "  [$(date +%T)] USB device on bus port $d: $(cat /sys/bus/usb/devices/$d/manufacturer 2>/dev/null) $(cat /sys/bus/usb/devices/$d/product 2>/dev/null) ($(cat /sys/bus/usb/devices/$d/idVendor):$(cat /sys/bus/usb/devices/$d/idProduct), $(cat /sys/bus/usb/devices/$d/speed) Mbit/s)"
		sleep 4; block info 2>/dev/null | sed 's/^/    /'
		p=$(block info 2>/dev/null | grep -o '^/dev/sd[a-z][0-9]*' | head -1)
		if [ -n "$p" ]; then
			mkdir -p /tmp/usbtest && mount -o ro "$p" /tmp/usbtest && {
				echo "    mounted $p read-only: $(df -h /tmp/usbtest | tail -1 | awk '{print $2" total, "$3" used"}')"
				ls /tmp/usbtest | head -5 | sed 's/^/      /'
				umount /tmp/usbtest && echo "    unmounted"; }
		fi
	fi
	sleep 1
done
kill $LP 2>/dev/null
echo "RESULT buttons seen:${seen:- none}  usb: $([ $usbdone = 1 ] && echo yes || echo no)"
EOS
restore
