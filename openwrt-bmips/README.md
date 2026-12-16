# `openwrt-bmips/` — modern OpenWrt on the VANT-6 (the board-port half)

The second half of "modern OpenWrt on this box": getting mainline OpenWrt's **`bmips` target (kernel
6.x)** to boot on the TG789vac v2 / TG788 hardware. Pairs with [`../driver/`](../driver) (the DSL driver)
— together they give **modern OpenWrt that is still a working modem**.

## Why this is feasible
Our exact SoC (BCM63168) is already first-class in mainline `bmips`, and the **Sagemcom F@ST 3864 OP**
is a ported near-twin (same SoC, NAND, switch class, USB, PCIe). A board port is **mostly a DTS clone**
— no kernel/driver work for the wired side.

## Files
- `bcm63168-technicolor-tg789vac-v2.dts` — DRAFT board DTS. Clones the Sagem wired layout
  (eth/switch/NAND/USB/PCIe) and **adds the two novel nodes**: a `/reserved-memory` window for the PHY
  image, and a `dsl@10756000` core node bound to `brcm,bcm63168-xdsl` (our driver). `TODO(hw)` marks
  what must be read off the live board (GPIO/LED/button map, NAND partition layout, DSL IRQ line).

## How it fits the milestones
- **M2** — build this DTS into a bmips 6.x image, boot on the **TG788 mule** (wired: switch/USB/NAND).
  Confirms the board comes up on modern OpenWrt at all.
- **M3+** — enable the `dsl` node → our `bcm63xx-xdsl` driver loads `adsl_phy.bin` into `dsl_rsvd`,
  releases the PHY, and we watch for the mailbox handshake.
- Then the AFE/training work (M4) and the PTM bridge (M5), ending with IP over DSL, and finally
  replicating to the TG789.

## Caveats (honest)
- Wi-Fi: **BCM4360 802.11ac has no mainline driver** — left off. Use the Xiaomi as the AP.
- Flashing persistence depends on the **bootloader-lock** state (Achilles locked → kexec-from-RAM;
  TG788 unknown → fingerprint on the bench). This DTS is equally usable for a kexec boot or a flash.
- Partition map + GPIOs are **not yet real** — they come from the live board. Do not flash until set.

## Reference
Clone base (GPL-2.0-or-later): `target/linux/bmips/dts/bcm63168-sagem-fast-3864-op.dts` in
openwrt/openwrt. Other BCM63168 bmips boards to cross-reference: comtrend-vr-3032u, smartrg-sr505n,
actiontec-t1200h.

## Shared-fix parity with the TG788 (2026-11-23, code-only, not run on hardware)

Every TG788 (`openwrt-bmips-63381/`) kernel patch and image-level lesson, checked against
the BCM63168. "Ported" means present in this tree; nothing here has run on the Achilles.

| TG788 item | Applies to 63168? | State here |
|---|---|---|
| 207 kernel linked above the DSL page | yes | ported (identical) |
| 208 kexec CPU1 release ("GO!!") | yes | ported, **deliberately different**: always GO!!, never HALT under nosmp, because the park page is inside the DSL PHY page the xDSL driver reuses |
| 210 enetsw stop stale DMA on open | yes | ported (identical code, header notes the 63168 has DT resets) |
| 216 enetsw 256-descriptor rings | yes | ported (identical) |
| 211 b53 IUDMA_CTRL TX_MII_TAG_DIS | yes: 63268 switch has `iudma_ctrl` @0xa8 (GPL 63268_map_part.h) | **ported as 211 (bcm63268-switch)**; applies cleanly to 6.18.64 + OpenWrt b53 patches |
| 221 enetsw quiesce all channels | no | not ported: debug-only (dropped from the TG788 RELEASE build); its 0xac write is IUDMA_QUEUE_CTRL on 63381 but `rxfilt_ctrl` on 63268; the 63168 enetsw probe already pulses RST_ENETSW |
| 121 bcm6345-l1 level-irq flow | generic irqchip | not ported: ruled out as having no effect in the TG788 crash hunt, upstream says "needs justification", no driver here uses disable_irq |
| 130/133/134/135 PMB (incl. big-endian fix) | no PMB on 63168 | n/a: 63168 power is bcm63xx-power (MISC IDDQ), already native-endian (`__raw_readl`) |
| 131/132 leds-bcm63138, 140 PMC hwmon, 141 63381 USB PHY, 203, 209/212 SYSPLL clock | 63381-only blocks | n/a |
| 150 brcmnand preserve-spare | brcmnand shared | not needed: all NAND partitions are read-only here; required before any persistence port |
| 205/215/230 breadcrumbs, netconsole, udplog | debug | n/a |
| RELEASE cmdline `pd_ignore_unused` | yes, and more: 63168 also has a gate-clock controller | **ported as `pd_ignore_unused clk_ignore_unused` in /chosen** (else genpd/clk_disable_unused kill the unclaimed VDSL power/clocks before bcm63xx-xdsl loads) |
| kexec_tch `shutdown_devices=1` (production fire) | yes | documented in the DTS /chosen comment (fire scripts live in tools/) |
| board.d network (TG788 02_network) | yes: upstream bcm63268 02_network has no case for this board, so only eth0 lands in br-lan | **added `target/bcm63268/base-files/etc/board.d/03_tg789vac_network`**; needs a build-script hookup (below) |
| voice: AUTOLOAD of the three kmods | shared package | already shared; fixed the fallout in `voip-userspace` (reload si3226x when its read-only `enable_dcdc` disagrees with uci; `insmod`, since ubox `modprobe` drops module args; reload an unbound DAHDI glue), stale comments, explicit `silabs,general-config = <9>` |
| voice: 63381 PCM stops DMA left by the previous kernel | 63268 path lacks it | **open (driver/ is outside this tree)**: `pcm_framing_on_63268` should halt RX/TX IUDMA before the soft reset, as the 63381 path does; meanwhile kexec_tch `halt_iudma=4` covers it vendor-side |
| OHCI disabled on TG788 | no | not ported: workaround for a 63381 EHCI/PHY failure; 63268 USB is mainline-proven |

Open, 63168-only (no TG788 precedent): **the FAP**. Stock VANT-6 runs the Forwarding Assist
Processor, which owns enet/SAR iuDMA traffic; nothing stops it at the kexec jump. Proposal:
kexec_tch gains a 63x68 FAP hold (assert SOFT_RST FAP0/FAP1 before the jump, like `dsl_hold`).
With `clk_ignore_unused`/`pd_ignore_unused` the FAP keeps stock's state instead of losing
clock/power at late_initcall_sync; neither is a real quiesce.

Build hookup still needed in `tools/owsdk/main-build-full.sh` (outside this tree), after the
patches are copied:
```
git checkout -q -- target/linux/bmips/bcm63268 && git clean -qfd target/linux/bmips/bcm63268
cp -r /repo/openwrt-bmips/target/bcm63268/. target/linux/bmips/bcm63268/
```
and add `voip-userspace` to the package copies + `.config` when the phone service is wanted
(it is not in the image today).
