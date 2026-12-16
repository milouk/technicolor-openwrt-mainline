# `driver/` — open BCM63168/63268 xDSL driver (bring-up ready)

Open Linux driver for the Broadcom DSL core: loads the vendor PHY image (`adsl_phy.bin`) verbatim
and drives it over the reverse-engineered DHIF mailbox, on the mainline **bmips 6.x** kernel. This is
what lets the TG789/TG788 run modern OpenWrt while staying a DSL modem.

**Status:** builds clean (0 warnings) against OpenWrt **25.12.6 / kernel 6.12.112**; packaged as
`kmod-bcm63xx-xdsl` and built into the TG789vac-v2 initramfs image. **Not yet run on hardware** —
see `../docs/README.md#dsl-vdsl2` (M2 boot → M3 handshake → M4 training).

## Files
- `bcm63xx-xdsl.c` — the driver. Reproduces the stock `AdslCoreHwReset` + `__BcmAdslCoreStart`
  sequence step for step; stepwise debugfs control (`load` / `start` / `stop` / `poll` / `kick`) and
  a `state` dump; decoded PHY printf / exception / training / handshake; sentinel-scan fallback for
  the status layouts not yet decoded.
- `bcm63xx-xdsl-regs.h` — hardware/interface definitions, each with its provenance (disassembly
  offset or live reading).
- `vant6-startcfg.h` — **line-start configuration captured live** from the stock driver on Achilles
  in Showtime (START_PHYSICAL_LAYER struct, G.992.3/G.992.5/G.993.2 blocks, AFE info). Data only.
- `Kbuild`, `Makefile`.

## How the sequence was established (all in `../)
| Fact | Source |
|---|---|
| image = hdr + LMEM seg + SDRAM seg; LMEM @0x10780000, SDRAM @page+0xCE000 | disasm + live memory compare (word-identical) |
| xface @ LMEM+0x5FF90 (cleared by host, rings set up by the PHY) | live kmem + HwReset disasm |
| ctrl reg 0xB0001800: `&~6,|5,&~2` hold; `|7` run | HwReset disasm + live value |
| PHY TLB window from `sdram_base & 0x1FE00000` → page must be 2 MB aligned | PHY entry-code disasm + live sdram_base |
| ring record = words + 0x55AA1234; wrap via stretch_end/stretch_ptr | disasm + **live command ring contents** |
| IRQ: DHIF 0x3C, bit 0x100 pending (write-back ack), bit 0x1 enable | AdslCoreIntHandler disasm |
| no doorbell on commands (acCmdWakeup = 0) | live kmem |
| handshake 0x116 → {0x118,0xff} + AFE info {0x106,0x16f,0xb4,ptr} | HwReset/SendAfeInfo disasm + live pool contents |
| start = {0x106,0x19c,inline 16 B} then 0x103 + param blocks in shared pool | __BcmAdslCoreStart/CommandHandler disasm + live capture (PHY copies byte-identical) |
| START encoding for F=0x1B7B1 (ALT + BLK_A + BLK_C + gap + tail) | FlattenCommand disasm + live phyDesc |
| board: AFE id 0x10808900, LD power GPIO 10 | live VANT-6 boardparms |

## Not done
- SAR/XTM data path (`bcmxtmcfg` closed; GPL `bcmxtmrt` to port) → needed for IP over DSL (M5).
- Remaining custom status layouts (parsed by sentinel scan meanwhile).
- Deriving the PHY feature word from the OEM data instead of the `phy_feat` param.

## Clean-room note
Logic derives from our own disassembly of the device's driver, live readings of our own modem, the
DUAL/GPL ioctl headers and free ITU specs. Proprietary-banner headers were used only to cross-check
names. `vant6-startcfg.h` holds configuration *data* captured from our own device.
