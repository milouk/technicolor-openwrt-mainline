#!/bin/sh
# PMC DQM mailbox client (BCM63381): request queue 0, reply queue 1.
# usage: pmcmbox.sh <cmdID> [island] [devAddr] [zone] [param0] [param1]
Q0=0x10201c00; Q1=0x10201c10; STS=0x10201820
cmd=$1; isl=${2:-0}; dev=${3:-0}; zone=${4:-0}; p0=${5:-0}; p1=${6:-0}
mid=$(( ($(date +%s) & 0x7f) + 1 ))
# drain any stale reply (bounded)
n=0; while [ $(( $(devmem $STS 32) & 2 )) -ne 0 ] && [ $n -lt 8 ]; do
	for o in 0 4 8 12; do devmem $((Q1+o)) 32 >/dev/null; done; n=$((n+1)); done
w0=$(( (mid << 16) | cmd )); w1=$(( (isl << 20) | (dev << 10) | zone ))
devmem $Q0 32 $w0; devmem $((Q0+4)) 32 $w1; devmem $((Q0+8)) 32 $p0; devmem $((Q0+12)) 32 $p1
i=0; while [ $(( $(devmem $STS 32) & 2 )) -eq 0 ] && [ $i -lt 300 ]; do i=$((i+1)); done
if [ $(( $(devmem $STS 32) & 2 )) -ne 0 ]; then
	r0=$(devmem $Q1 32); r1=$(devmem $((Q1+4)) 32); r2=$(devmem $((Q1+8)) 32); r3=$(devmem $((Q1+12)) 32)
	printf "cmd %3d -> reply cmd=%d err=%d msgid=%d(sent %d) w2=%s w3=%s\n" $cmd $((r0 & 255)) $(( (r0>>8) & 255 )) $(( (r0>>16) & 255 )) $mid $r2 $r3
else
	echo "cmd $cmd -> TIMEOUT after $i polls (no reply)"
fi
