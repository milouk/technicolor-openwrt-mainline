#!/bin/bash
# Summarise the TG788 soak test from the Mac: iterations, mismatches,
# temperature range, and box clock vs Mac clock (timer frequency check).
# usage: tools/oc/soak-check.sh [stop]
B() { SSH_ASKPASS=/tmp/tg788/askpass_blank.sh SSH_ASKPASS_REQUIRE=force DISPLAY=:0 timeout 30 ssh -o StrictHostKeyChecking=no \
	-o UserKnownHostsFile=/dev/null -o ConnectTimeout=8 -o LogLevel=ERROR -o PubkeyAuthentication=no root@192.168.1.1 "$@"; }
[ "${1:-}" = stop ] && B 'touch /tmp/soak.stop' && sleep 20
MAC=$(date +%s); MAC0=$(cat /tmp/tg788/soak.macstart 2>/dev/null || echo "$MAC")
B "echo NOW \$(date +%s); cat /tmp/soak.log; dmesg | grep -cE 'Oops\[|BUG:|Kernel panic|segfault|Unable to handle|naligned access|Machine check'" | awk -v mac="$MAC" -v mac0="$MAC0" '
	/^NOW/ {box=$2; next}
	/^START/ {start=$2; print; next}
	/^T / {t=$3/1000; if (!tmin || t<tmin) tmin=t; if (t>tmax) tmax=t; last=t; up=$4; next}
	/BAD/ {bad++; print "  MISMATCH:", $0; next}
	/^W[12] n=/ {split($2,a,"="); split($3,b,"="); n[$1]=a[2]; nb[$1]=b[2]; next}
	/^W[12] DONE/ {print; next}
	/^END/ {print; next}
	/^[0-9]+$/ {kerr=$1; next}
	END {
		el=box-start
		printf "elapsed %d min | worker iterations W1=%s W2=%s | mismatches %d | kernel oops/bug lines %s\n", el/60, n["W1"], n["W2"], bad+0, kerr
		printf "temperature min %.1f max %.1f last %.1f C | %s\n", tmin, tmax, last, up
		mel=mac-mac0
		printf "clock drift: box elapsed %d s vs Mac elapsed %d s -> %+d s (%+.2f%%; a 600-vs-800 timer error would be +33%%)\n", el, mel, el-mel, mel ? 100.0*(el-mel)/mel : 0
	}'
