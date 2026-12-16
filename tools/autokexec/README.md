# Guarded auto-kexec (TG788): mainline OpenWrt on every power-on

The TG788 is secure-boot locked, so mainline can never be flashed. Instead the
stock firmware boots as usual and, once it reaches the proven-safe settle
point (~440 s uptime — after the endpoint module init at ~418 s, before the
voice DSP at ~486 s; firing earlier makes mainline's enetsw LAN takeover
fail, see S99mainline), kexecs into the mainline OpenWrt RELEASE image kept
in its own writable overlay. This is the
"permanent install" planned in docs/README.md#the-cfe-exploit-research.

**Not installed.** Installing writes ~10 MB into the stock overlay (flash), so
it waits for the owner's go-ahead: `tools/autokexec/install-tg788.sh
out/<release>.elf`, undo with `uninstall-tg788.sh`.

## Escape hatches
- Any time before the kexec fires (stock runs ~440 s before the hand-off; see above): `ssh root@192.168.1.254` (stock),
  `touch /root/mainline/DISABLE` -> the box stays on stock from then on.
- Delete `/root/mainline` + `/etc/init.d/mainline` (uninstall) -> pure stock.

## Crash guard (no flash writes from mainline)
One word in the reserved black-box RAM page (0x07ff4ff0, no-map in the DTS,
never used by CFE or stock) survives warm resets (watchdog, reboot) but not a
power cut:

| written by | value | meaning at the next stock boot |
|---|---|---|
| kexec_tch (`marker_phys=`) right before the jump | `KXAT` | mainline never reached userspace -> failure |
| mainline `/etc/init.d/mainline-health` at boot | `BOOT` | mainline died within 5 minutes -> failure |
| mainline, after 5 minutes of uptime | `OKAY` | healthy -> failure counter reset |
| (garbage after a power cut) | — | counter unchanged |

Stock reads it with the read-only `rdmem` tool. After 3 consecutive failures
the hook stops kexecing and the box stays on stock until
`rm /root/mainline/fails`. A power cut is never counted as a failure, and an
early crash cannot hide behind a stale `OKAY` because `KXAT` overwrites it.
