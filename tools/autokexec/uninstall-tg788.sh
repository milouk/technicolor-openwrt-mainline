#!/bin/bash
# Remove the auto-kexec from the TG788's stock firmware (box stays pure stock).
set -eu
cd "$(dirname "$0")/../.."
./tools/rssh788 '/etc/init.d/mainline disable 2>/dev/null; rm -f /etc/init.d/mainline; rm -rf /root/mainline; sync; echo removed'
