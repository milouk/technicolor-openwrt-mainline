# Technicolor OpenWrt mainline — complete technical reference

Mainline OpenWrt (Linux 6.18) on two secure-boot-locked Technicolor DSL
gateways, run from RAM by `kexec` from the stock kernel (nothing is flashed):

- **TG788vac v3** (BCM63381, board "VANT-Z") — the test mule, now running
  mainline with nearly all hardware working, auto-started at power-on.
- **TG789vac v2 "Achilles"** (BCM63168, board "VANT-6") — the production VoIP
  modem; its image gets every shared fix and is tested only after the TG788 can
  stand in for it.

This file is the single technical reference for the project. Dates are kept where a claim is tied to a specific test.

---

## Overview and current status

**Goal (owner, 2026-11-21):** absolutely full OpenWrt support for the TG788,
every piece of hardware, to upstream-submission quality, exposing more than the
stock firmware does. The eventual production goal is mainline on the real
Achilles — but only after the TG788 has been proven a **1:1 drop-in spare** that
can momentarily carry the Achilles' DSL line and phones (see
[Drop-in parity](#drop-in-parity-and-pppoe-relay)).

Both boxes are **secure-boot locked** (signature chain fused in OTP), so a
flashed mainline install is not reachable without a boot-ROM exploit. Mainline
runs via `kexec` from the running signed stock kernel — the ROM never sees it,
and a power cycle always returns to stock. See
[Running mainline via kexec](#running-mainline-via-kexec).

**TG788 (BCM63381):** boots mainline 6.18 every time, nearly all hardware
working and proven on the real box (see [TG788 hardware status](#tg788-hardware-status)).
Auto-kexec at power-on with a crash guard is installed and proven in production.
The remaining functional gaps all need hardware we don't have at the bench: a
DSL line (showtime + PTM data path), a handset (a real call), and a USB stick.

**Achilles (BCM63168):** its image builds with every shared fix (kernel above
the DSL page, kexec CPU1 release, enetsw fixes, PCM/SLIC/DAHDI stack); not yet
run on hardware, by design (it is the live production box). A
**kexec FAP-hold fix is required before ever kexec'ing the real Achilles** — see
[Active research](#active-research-and-next-steps).

**The two ceilings (both proven, not guessed):**
- **Router, no DSL/AC-Wi-Fi: kernel 6.18** — mainline `bmips`, what we run now.
- **With DSL + VoIP: kernel 4.1** at best — the closed Broadcom datapump/SLIC
  blobs are welded to Broadcom's SDK ABI; nothing exists between 4.1 and 6.18
  for this silicon. See [Feasibility](#feasibility-and-the-honest-ceiling).

---

## The two devices

Measured on the live units (2026-11-15).

| | TG789vac v2 (Achilles, VANT-6) | TG788vac v3 (mule, VANT-Z) |
|---|---|---|
| SoC | BCM63168 D0 | BCM63381 B0 (chip id `0x633810b0`) |
| CPU | 2× BMIPS4350 V8.0, ~400 MHz | 2× BMIPS4350 V8.1, ~600 MHz |
| RAM | 256 MiB | 128 MiB |
| Flash | 128 MiB NAND | 128 MiB NAND |
| 2.4 GHz Wi-Fi | integrated 6362 core, 2×2 n | BCM43217 (14e4:a8db) on PCIe, 2×2 n |
| 5 GHz Wi-Fi | **BCM4360, 3×3 802.11ac** | **none** (despite the "vac" name) |
| Ethernet | 5 ports: 4× GbE LAN (BCM53125) + GbE WAN | 4 ports FE (no separate WAN, no GPHY) |
| HW offload | **FAP ×2** (bridges at line rate, CPU ~98 % idle) | no FAP |
| DSL | VDSL2 17a + vectoring (4.16L.03 PHY) | VDSL2, same stack generation |
| Phone | 2 FXS (Si3226x) | 2 FXS (Si3226x) |
| Mainline base | SoC family already in `bmips` (bcm63268) | not in mainline (see [SoC ref](#bcm63381-soc-reference)) |

The **TG789vac v2 is the better box** (twice the RAM, a real 3×3 ac radio, a
gigabit WAN + switch, FAP offload); the TG788 only wins CPU clock, which matters
little for a bridged modem. The TG788 is therefore the right unit for risky
boot/recovery experiments and the Achilles the one to keep as the live modem.

**Device fingerprints (live).** Achilles: Technicolor TG789vac v2, firmware
17.1.8049 (Gold 17.1); kernel 3.4.11-rt19 SMP PREEMPT, gcc 4.6.4, OpenWrt CC
15.05.1 base (`brcm63xx-tch/VANTF`); Broadcom SDK 4.16L03, `wl` 9.12.6; serial
`CP1908TAG3J`, ChipID `0x007E9BD3`; VDSL2 Showtime ~112/11 Mbps + VoIP, **live —
do not disrupt**. TG788: serial `CP1910CZ476`, ChipID `0x007137BA`; its
bootloader self-identifies as an **unofficial/engineering build**
(`TOID=unofficialbuild`).

**MTD layouts.** Both NAND 128 MiB, 128 KiB erase.

Achilles (VANT-6):
```
mtd0 brcmnand.0   128M   whole NAND (contains CFE/bootloader — NEVER write)
mtd1 rootfs       ~45M   active squashfs (read-only)
mtd2 rootfs_data  ~32M   shared jffs2 overlay (shared by BOTH banks)
mtd3 bank_1       ~46M   signed firmware bank ("anchor")
mtd4 bank_2       ~46M   signed firmware bank ("experiment", active)
mtd5 eripv2       128K   ENCRYPTED device key store (irreplaceable — NEVER write)
mtd6 rawstorage   256K   boot table (btab)
mtd7 blversion    3B     bootloader version stamp (02 00 55)
```
TG788 (VANT-Z) partition offsets (from the stock parser / NAND hashing): eripv2
`0x20000`, rawstorage `0x40000`, rootfs_data `0x80000`, bank_1 `0x2000000`,
bank_2 `0x4b00000`, rootfs `0x4d00000`; `eripv2` mirror near `0x7e60000`. The
auto-kexec work lives in the stock jffs2 overlay (the former bank_1 region,
`0x2000000`). Note bank 2 can become active after a stock recovery and then has
**no** auto-kexec hook until reinstalled.

---

## TG788 hardware status

Mainline Linux 6.18.60 + OpenWrt main (SNAPSHOT), RAM-booted by kexec. Every row
was verified on the real box; the evidence column says how. Branch
`tg788-mainline-net` (local). Last broad verification 2026-11-21.

| Block | Status | Evidence |
|---|---|---|
| CPU0 / boot / IRQ / timer | ✅ | boots every time via `kexec_tch`; runs indefinitely |
| SMP (2nd thread) | ✅ | "Brought up 1 node, 2 CPUs", online 0-1; `kexec_tch` tp1_release stub + patch 203; HTTP 23.3 vs 18.7 Mbit/s single-thread |
| UART console | ✅ | ttyS0 @115200 (`bcm63xx_uart`) |
| Ethernet: b53 switch + 4 LAN | ✅ | lan1 100 Mb/s full; lan2-4 PHYs probe (generic PHY id `0xae025221`); IUDMA_CTRL tag fix (patch 211) reads 0x380 |
| Factory MACs | ✅ | eth0/lan*/br-lan `20:b0:01:XX:XX:XX` from eripv2 (read-only nvmem mac-base cell at +0x2a76); Wi-Fi base+1 (`…XX`) via board SPROM |
| Network data path | ✅ | ping/SSH; 60 MB SSH + 80 MB HTTP clean; 18.7 Mbit/s single-thread (CPU-bound) |
| OpenWrt userspace + LuCI | ✅ | procd, netifd (br-lan), fw4, dnsmasq, odhcpd, dropbear; LuCI answers at 192.168.1.1 |
| Watchdog / reboot | ✅ | `bcm7038-wdt` fed by procd; `reboot`/`reboot -f` reset via `syscon-reboot` SoftRst in ~5 s |
| LEDs (12) | ✅ | each toggles its mapped bit (LED ctrl SW_DATA bits 0,1,2,3,4,11,12,13,18,19; GPIO 37/42); power LED green while OpenWrt runs |
| GPIO (5 banks) | ✅ | `basic-mmio-gpio`, gpiochip512..640 |
| PCIe | ✅ | `pcie-bcm63381` (patch 604): RC 14e4:6338, retrain, "link up, 2.5 GT/s, x1"; endpoint `14e4:a8db` BAR0 at `0xa0000000` |
| Wi-Fi BCM43217 (2.4 GHz) | ✅ 802.11g (HT = rebuild item) | `b43-next` fw 784.2, core rev 30 / N-PHY rev 17, radio 2057 rev 14, SPROM rev 8; RX scan sees 15 BSSes; WPA2 AP "TG788-mainline" visible to a Mac. See [Wi-Fi](#wi-fi) |
| CPU clock | ✅ 800 MHz | SYSPLL via PMC mailbox; patch 209 sets 800 at boot; **90-min soak 2026-11-21**: 0 mismatches, 63-70.8 °C, flat timer. See [overclock](#cpu-clock-and-overclocking) |
| Temperature (PVTMON) | ✅ more than stock | patch 140 hwmon `bcm63381_pmc` via PMC DQM cmdGetPVT (T = 418 − 0.5556·code): 56 °C idle / 62 °C loaded @600 MHz; standard /sys/class/hwmon |
| PMC mailbox | ✅ | PMC ROM ("AVS complete") answers DQM: cmdPing, cmdRevision `0x63381` rev `0xa47`, cmdReadBpcmReg/WriteBpcmReg. `tools/pmcmbox.sh` |
| USB 2.0 host | ✅ ctrl + port power (stick pending) | EHCI/OHCI probe; EHCI HCSPARAMS `0x1111`, PORTSC1 powered; image carries usb-storage/FAT/exFAT/ext4; no stick tried yet |
| NAND (read-only) | ✅ | `bcmbca_nand`: Spansion S34ML01G2 128 MiB SLC, BCH-4; `/dev/mtd0` byte-identical to the backup |
| Persistent settings | ✅ on by default | settings tarball in stock's jffs2 overlay; needs patch 150. See [Persistent settings](#persistent-settings) |
| Auto-kexec crash guard | ✅ installed + proven | health word KXAT→BOOT→OKAY; plain reboot brings mainline up unattended in ~9.5 min. See [kexec](#running-mainline-via-kexec) |
| Buttons | ✅ wired, press pending | reset GPIO 20, wps GPIO 21, wlan GPIO 34 (active-low); `gpio-button-hotplug` owns them; physical press not yet observed |
| Release image | ✅ | `RELEASE=1` build (no debug patches/keys): everything above works, 0 warnings/errors |
| DSL (VDSL2 core) | ✅ PHY up, no line | open driver boots/handshakes/line-searches; needs a real line for showtime. See [DSL](#dsl-vdsl2) |
| Voice / FXS (2 ports) | ✅ SLIC + line power + audio loopback + DAHDI span; phone pending | see [Voice](#voice-slic-pcm-dahdi) |

---

## Running mainline via kexec

**The one fact that makes this tractable:** both boxes already run the trusted,
signed stock kernel (3.4.11-rt19). We introduce the new kernel **above the
signature boundary**, from inside the running kernel, using `kexec`. CFE/boot2
never see it; the SoC ROM never re-verifies; the next cold boot loads the signed
bank exactly as before. Secure-boot lock state is therefore **irrelevant to the
kexec path** — which is why the locked boxes are usable as dev targets. The only
write surfaces used are volatile DRAM and (optionally) the already-mounted jffs2
overlay. A power cycle is always a full undo.

**The image.** OpenWrt `bmips` initramfs ELF: ELF32 big-endian MIPS, one
`PT_LOAD`. TG789 (63268) builds at entry `0x81000000` / phys `0x01000000`,
FileSiz ~`0x71d82d`; the TG788 (63381) image builds at entry `0x82000000` /
phys `0x02000000` (because `0x81000000` would collide with the stock VDSL PHY
SDRAM window `0x010ce000-0x011fffff`, which may still be DMA-active after the
jump; the DTS reserves it `no-map`). The DTB and initramfs are built in and
LZMA/XZ-compressed inside the payload — no external DTB/initrd is passed to
kexec. The first `.text` bytes are the lzma-loader CP0 setup, not a bare
vmlinux.

**The kexec module.** Stock 3.4.11-rt19 has no `CONFIG_KEXEC`, so the machinery
ships as a loadable `.ko` (`kexec_tch`) that resolves the few kernel symbols it
needs via `kallsyms_lookup_name` and carries its own copy of the three MIPS
kexec pieces, ported from same-family Broadcom GPL trees (kexec core from the
4.1.27 `bcm_5.02L.02` tree; struct-layout reference from the 3.4.11-rt19
`bcm_4.16L.04` tree, same vermagic discipline as the DSL blobs). It builds one
segment (src = ELF LOAD data → dst phys), copies `relocate_new_kernel` into a
control page, quiesces DMA owners, parks the second thread, flushes caches, and
jumps. `tools/kexec/` holds the port notes; the live loader is `kexec_tch`.

**The SMP hazard and TP1 park.** Reliable BMIPS **SMP** kexec only landed in
Linux 4.20; this 3.4 kernel's `play_dead()` is a soft WAIT loop, so a naive SMP
kexec can leave TP1 (the 2nd thread of the single BMIPS4350 core) on stale
vectors → hang. Stock is built `CONFIG_HOTPLUG_CPU=n`, so `cpu1/online` does not
exist and TP1 cannot be offlined first. **Fix:** the module parks TP1 itself via
an IPI "stop the other CPU" (IRQs off + WAIT spin in a reserved page outside
`0x0-0x2000` and outside the destination/new-kernel memory), then boots. The
later SMP path releases TP1 from the mainline side (`kexec_tch` tp1_release stub
+ patch 203; "PARK" then "GO!!"). 63381 is confirmed **private-TLB**, so SMP is
viable (shared-TLB BMIPS4350 parts disable SMP upstream as unsafe).

**Watchdog.** Stock arms the hardware watchdog (`bcm7038-wdt` at `0x100000e8`);
after kexec the new kernel must start kicking before it expires, or the box
resets to stock (safe, but looks like "no network"). The kexec module stops it
before the jump (`bcm7038` stop = write `0xee00` then `0x00ee` to WDT ctrl
`0xb00000ec`). Applies to both chips.

**Auto-kexec crash guard (TG788, installed in production).** `tools/autokexec/`
installs an init hook in the stock overlay: at boot stock comes up, `S99mainline`
waits for stock to finish its voice/EPHY init (`FIRE_AT=440`; it must see
"EndpointInit completed"), then kexecs into mainline. A health word
(`0x07ff4ff0`) transitions `KXAT` (written by `kexec_tch`) → `BOOT` (userspace) →
`OKAY` (after 5 min of healthy run). After a graceful reboot stock reads back
`OKAY`; a reboot during the window reads `BOOT` = failure; three strikes disarm
the guard and fall back to pure stock. Proven end-to-end 2026-11-21: a plain
reboot brings mainline up unattended in ~9.5 min, health word `KXAT→BOOT→OKAY`.
The ~440 s wait is the current cost; porting the 63381 EPHY bring-up would let
mainline take the switch over directly and cut it toward ~150 s (see
[Active research](#active-research-and-next-steps)).

**Achilles caveat (safety-critical, not yet done):** the 63168's FAP forwarding
coprocessors are **not held at the kexec jump**. A `kexec_tch` FAP-hold fix is
required **before** mainline is ever kexec'd on the real Achilles; there is no
precedent to lean on.

**Recovery is always a power cycle.** In every failure mode — module refuses to
load (vermagic/symbol mismatch → clean abort, no jump), silent new kernel (wrong
entry/cache/DTB), no network (DTS port map), TP1 not parked (hang) — the worst
case is "power-cycle back to the signed stock bank." Nothing here writes CFE,
eripv2, OTP, or a bank, so there is no brick class.

**Fallback (lock-dependent, unused):** CFE `boot -elf` / BOOTP TFTP into RAM
over serial. On these units the loader is signature-gated (BOOTP flashes are
signature-checked before write), so this door is closed for unsigned code unless
a given unit turns out to have a plain/unlocked CFE.

---

## Persistent settings

Mainline is an initramfs, so `/etc` starts fresh each boot. Settings live in one
tarball `mainline-cfg/config.tgz` (+ `.md5`) at the top of stock's jffs2 overlay
(the `stock_modoverlay` partition, NAND `0x2000000`). The same overlay holds
stock's root setup and the auto-kexec files, so the write path is engineered to
be impossible to get wrong.

**On-flash compatibility (verified read-only via `tools/mtdoob`):** the
controller is BCH-4, 2 KiB pages, 64-byte spare; stock writes an 8-byte
cleanmarker `19 85 20 03 00 00 00 08` at spare bytes 1-8 of every block, and
6.18 jffs2 writes the same 8 bytes, so both kernels classify every block
identically. **Mainline MUST keep jffs2 xattr support** (stock's overlay holds
xattr/xref INCOMPAT nodes — overlayfs whiteouts — so without xattrs mainline
cannot mount the overlay at all; image AH proved this).

**The write bug and its fix (patch 150).** The controller's BCH code also covers
the spare's free bytes. Mainline's brcmnand programmed data with a `0xff` spare,
so the stored ECC stopped matching the cells and page 0 of each fresh block read
back uncorrectable (first test, image AG, 2026-11-21 morning: `uncorrectable
error at 0x40c0000`). Stock tolerated it (kept the readable part, retired the 3
blocks). **Fix:** patch 150 + `brcm,nand-preserve-spare` reads each sector's
spare raw and programs data + spare together (a spare-only cleanmarker is
programmed ECC-off); plus `brcm,wp-not-connected` (the NAND #WP does not follow
the controller, which cost a 0.5 s timeout per program). Second test (image AI3,
same evening): **PASS** — `nandtest` all five write paths incl. data onto a page
holding stock's cleanmarker; a 320 KB file and a real `config.tgz` (5,068 B) read
back md5-clean on a fresh mount; stock then read the file (md5 ok, 24 files) and
its GC recycled the obsolete blocks with no bad-block marking.

**Write policy (`usr/sbin/mainline-config`).** Read-only mount at boot
(`restore`); a writable mount only when the config set changed (hash of the
uncompressed tar stream); right after the writable mount the jffs2 GC thread is
killed, so mainline only appends nodes into pages stock already erased (all
erasing stays with stock). Every save is read back from flash and md5-compared;
any failure stops further writes until reboot. Opt-in via
`/etc/mainline-config.enabled`. Test harness: `tools/persist-writetest.sh`.
Recovery: boot stock, delete `/modoverlay/mainline-cfg`, wake its GC; or full
restore from your own stock-overlay backup.

---

## BCM63381 SoC reference

BCM63381 is **not a 63268 derivative** — it is a MIPS (dual-thread BMIPS4350
V8.1) member of the newer BCM63138/6848 "BCA" generation: PMB/BPCM power domains,
63138-style timer + LED blocks, brcmnand **v7.0**, a brcmstb-style PCIe core, a
TestPort pinmux, a different L1 irqchip layout, and an **integrated DSL AFE**.
Legacy blocks carried over unchanged: the bcm6345 UART, HS-SPI, the Robo switch +
iuDMA, and the SAR. **Not supported upstream** as a SoC (Linux `arch/mips/bmips`,
OpenWrt `bmips`/`bcm63xx`, U-Boot `mach-bmips`); the only upstream mentions are
the `brcm,bcm63381-leds` LED controller and the `brcm,bcm63138-timer` binding.
KSEG1 = phys + `0xA0000000`. (Confidence: **H** = read from source/register
header, **M** = inferred from a close analogue, **L** = guess, check on HW.)

**Blocks and mainline fit:**

| Block (63381 base) | Mainline driver | Verdict |
|---|---|---|
| SoC/board quirk | `arch/mips/bmips/setup.c` | add `"brcm,bcm63381" → bcm6368_quirks` (patch 203) |
| L1 intc @ `0x10000010` | `irq-bcm6345-l1` | **variant needed** (patch 120): 63381 has a **shared status** (IrqStatus +0x10, ExtIrqStatus +0x18) + **per-thread masks** (+0x20 + n·0x20), and the two 64-bit halves are in the *opposite* order to 63268; BE mask-word order {0x24,0x20,0x2c,0x28} for hwirq words 0..3 |
| ext IRQs @ +0x08/+0x0c | `bcm6345-ext-intc` | variant needed (8-bit fields); only matters for non-polled buttons |
| Timer @ `0x100000c0` | `brcm,bcm63138-timer` | not needed — CP0 count/compare (IRQ 7) is the clocksource |
| Watchdog @ `0x100000e8` | `bcm7038_wdt` | reusable |
| Reboot: SoftRst `0x100000f4` bit 0 | `syscon-reboot` | reusable |
| UART0/1 @ `0x10000280`/`0x100002a0` | `bcm63xx_uart` | struct identical to 63268; 50 MHz periph clock (live baudword 13 @115200 confirms) |
| GPIO: Dir[5] `0x10000180`, Data[5] `0x10000194` | `gpio-mmio` (bcm6345-gpio) | five 32-bit banks |
| Pinmux: TestPort (+0x34..0x44) | `pinctrl-bcm4908` style | 63381 pin table needed; not needed for first boot (bootloader sets the mux) |
| LED ctrl @ `0x10000300` | `leds-bcm63138` | upstream `brcm,bcm63381-leds`; B0 fields start at +0xb4 |
| HS-SPI @ `0x10001000` | `spi-bcm63xx-hsspi` | ProSLIC on `spi1.1` |
| NAND @ `0x10002000` (+cache `0x10002400`, intr `0x10000100`) | `brcmnand` v7.0 (`bcmbca_nand`) | BE data path must be checked; CS0 ACC_CONTROL `0xc3040010` = BCH-4, **16 B spare / 512 B** (differs from Achilles's BCH-8) |
| PMB master @ `0x102800c0`, PMC @ `0x10200000` | `bcm-pmb` | 63381 device table needed (patches 130/133/135); BE MMIO path is the one HW-test item (**verified working on real silicon**) |
| USB2: EHCI `0x1000c300`, OHCI `0x1000c400`, ctrl `0x1000c200` | `generic-ehci/-ohci` | PHY: no mainline 63381 USB-PHY (patch 141 adds the `phy-bcm63xx-usbh` 63381 variant; today relies on stock-left PHY state) |
| USB3 xHCI `0x10035000` | — | present, probably not wired on the TG788 |
| PCIe RC @ `0x10020000` (mem `0x10600000`/1 MB, `0xa0000000`/512 MB) | dedicated `pcie-bcm63381` (patch 604) | brcmstb-family layout; **do not** use `pcie-brcmstb`. See [PCIe](#pcie) |
| Ethernet: Robo switch `0x10080000`, iuDMA `0x10088000`, 4 FE EPHYs | `bcm6368-enetsw` + `b53` mmap | iuDMA register-identical to 63268; needs PMB SWITCH + the EPHY bring-up (see [EPHY boot-crash](#ethernet-and-the-ephy-boot-crash)) |
| SAR/XTM @ `0x10014000`, SAR iuDMA `0x10017800` | our `driver/bcm63xx-xtm.c` | all SAR sub-block offsets identical to 63268 (diffed); only bases + PMB SAR differ |
| DSL PHY `0x10400000`, AFE `0x10457200`, LMEM `0x10500000` | our `driver/bcm63xx-xdsl.c` | integrated on-chip AFE; see [DSL](#dsl-vdsl2) |

**PMB device map** (Broadcom `pmc_drv.h`, 63381; `bus:device`): USB2X 0:0, USB30
0:1, PCIE0 0:2, MIPS 0:3, MEMC 0:4, CHIP_CLKRST 0:5, SYSPLL 0:6, SYSPLL1 0:7, SAR
1:8, SWITCH 1:9, PCM 1:10, PERIPH 1:11, VDSL3_MIPS 1:12, VDSL3_CORE 1:13.

**IRQ map** (stock Linux IRQ = 8 + hwirq bit; 128-bit space: bits 0-31 IrqStatus
low, 32-63 high, 64-127 ExtIrqStatus), cross-checked live: UART0/1 = hwirq 0/1
(`serial` 8); HS-SPI 5; NAND 6; XDSL 8 (`dsl` 16); SAR 9; PCM 11; ENETSW sys 14;
ENETSW RX DMA 0-3 = 15-18 (RX0 → `23`); switch TX DMA 19-22; PCIe RC 28 (`wl0`
36); EPHY 49 (`57`); ATM/SAR DMA 64-83; PCM DMA 84/85 (`voip` 92); USBH OHCI 104
(`112`), EHCI 105 (`113`).

**Register reuse with 63168/63268:** the iuDMA engine and the SAR/XTM sub-block
offsets are **register-identical** (only bases + power-up differ); UART, HS-SPI,
GPIO model, watchdog pair are the same drivers at different addresses. The DSL
host-driver *framework* is the same family, but the **PHY image, DSL memory
map/DHIF offset, power-up (PMB not clock bits), and AFE (integrated vs external
6303/6306) all differ**. NAND v7.0, PCIe, irqchip, clocks/power, USB PHY and LEDs
are all different from 63168.

A minimal shell needs only the DTS + the irqchip variant (patch 120) + one
setup.c quirk line (patch 203); clocks/resets/power for the shell = none (the
bootloader/stock kernel leave UART, timer and intc powered). Broadcom GPL sources
(Asuswrt-Merlin `release/src-rt-5.02L.07*`, jclehner/bcmdrivers-gpl, Netgear D7000
GPL) carry `63381_{map_part,intr,cpu}.h`, the 4.1 `irq.c`/`setup.c`, a stub
`963381.dts`, `pmc_drv.h` and `pmc_dsl.c` — enough to write the DTS and the small
drivers. Source files: `openwrt-bmips-63381/bcm63381.dtsi` +
`…-tg788vac-v3.dts`; build via `tools/owsdk/build-63381.sh`.

**The port was done from a pre-hardware design** (2026-11-15) and has since been
proven on the box (see [TG788 hardware status](#tg788-hardware-status)); the
early design docs' "nothing run on hardware" caveats no longer apply, but their
addresses/IRQ/PMB maps remain the reference.

---

## Ethernet and the EPHY boot-crash

The switch/4-LAN path works now, but getting there took a long debug saga
(2026-11-16 → 18) that is worth preserving because the root cause shapes the
boot-time design.

**Symptom:** mainline booted, LAN came up (192.168.1.1 answered), then the box
hard-hung — **packet-count driven** (flood → ~1 s alive; 1 ping/s → ~13 s;
near-idle → ~6-13 s). Kernel answered ICMP (softirq) for ~2 s then wedged while
**userspace produced nothing** = the single (nosmp) core was CPU-starved → an
**RX softirq/IRQ storm**. Observability was a catch-22: SSH, the HTTP klog
pusher, and netconsole all route through the very switch that is broken, and
`bcm_enetsw_ops` has no `ndo_poll_controller`. ramoops was useless (the
bootloader re-inits DRAM every boot; stock `/dev/mem` blocks register space).

**Root cause (confirmed by the reset-trend, not just code-read):** the 63381
switch + 4 internal EPHYs enter mainline **dirty/uninitialised**. The working
63268 DT supplies `clocks` (incl. ROBOSW250) + `resets` (RST_ENETSW/RST_EPHY) so
the block is reset+clocked clean at probe; the 63381 DT has **neither**, and
63381 **cannot be soft-reset the 63268 way** (vendor `bcm_ethsw_impl2` compiles
`PERF->softResetB` out for `_BCM963381_`). Uninitialised EPHYs flood the IMP /
RX-DMA with phantom frames; mainline `b53_mmap`/`bcm6368-enetsw` never power or
AFE-tune the 63381 EPHYs (b53 `phy_info` exists only for 6318/6328/6362/6368/
63268). The IRQ path was ruled out (patch 121 `handle_level_irq` gave a real
backstop and the box still wedged). The reset trend is the proof: up-window 2 s →
15 s (`shutdown_devices=1`, vendor `device_shutdown` before the jump) → 25 s
(+ patch 134 PMB SWITCH power-cycle) — each block-reset step buys seconds.

**The real fix = 63381 EPHY bring-up** (vendor `re/bcm_ethsw_impl2-416L05.c`,
63381 path): `MISC_REG RoboswCtrl |= RSW_MII_DUMB_FWDG_EN | RSW_HW_FWDG_EN`;
`pmc_switch_power_up()` (the PMB cycle); a `MISC_REG` EPHY reset/power sequence
(`EphyResetCtrl`/`EphyTestCtrl`/`EphyPwrMgnt` @ `0x1000509c`: PHY0 bits 20-24,
PHY1 15-19, PHY2 10-14, PHY3 5-9; MISC_REG_BASE phys `0x10005080`); and
`ephy_adjust_afe(phy_id)` — a B0 bank-2/bank-3 MII AFE trim (B0 else-branch: bank2
`0x1a=0x3be0`; bank3 `0x23` cal-reset, `0xc2=0xd003`, `0xc4=0x0431`,
`0xc7=0xa020`, `0xc8=0x00b3`; shadow/bank MDIO via `BRCM_MIIEXT_BANK(0x1f)=0xf`,
bank3 indirect `0xe`/`0xf`, restore `0xb`). The proper home is a **phylib driver**
running `ephy_adjust_afe` in `.config_init` (phylib reset wipes a one-shot in
enetsw probe); open unknown is the 63381 EPHY 32-bit PHY_ID (needs a live read).
Also: on 63381 duplex+autoneg makes the link IRQ fire constantly — clear DUPLEX;
`bcm63381_phy_linkup_workaround` handles `SP100_CARRIER_ERROR`.

**Current state / workaround:** the box runs the switch fine today. The shipped
auto-kexec waits ~440 s for *stock* to initialise the EPHYs, then kexecs, so
mainline inherits a clean block. Porting `bcm63381_ephy_init()` so mainline does
it itself is the open optimization that would cut the boot wait toward ~150 s.
Kept in-tree regardless: patch 210 (enetsw DMA-stop on open, correct for a
reset-less kexec), patch 121 (`handle_level_irq`), patch 134 (PMB switch
power-cycle), DTS `power-domains = <&pmb BCM_PMB_SWITCH>` (HW-verified). A
recovery-watchdog caveat was noted (a 63381 crash once needed a manual power
cycle; the DTS `wdt` node is disabled so mainline never arms it).

---

## DSL (VDSL2)

The open VDSL2 stack is `driver/bcm63xx-xdsl.c` (PHY host driver) + the PHY
firmware blob as data. On the TG788 it boots, handshakes, and runs its line
search; showtime needs a real DSL line.

**What works (TG788, image P, 2026-11-20):** the driver holds the PHY MIPS in
reset (BPCM VDSL3_MIPS), loads `adsl_phy.bin`, releases the PHY
(`PHY released (lmem 8728 B, sdram 1006628 B)`), and reaches `M3a: PHY rings up →
M3: PHY handshake → M3b: SNR-filter + AFE info sent`. The PHY reports `Broadcom
DSL Version A2pvI042j1 … Chip=0x633810B0`. After `START_PHYSICAL_LAYER` it runs
its line search (training states 205/201/1/1102/1107, retrying ~every 2 s): 1519
status messages, 0 exceptions. AFE id `0x40808200`, afeChip 4 (from the VANT-2
template boardparms).

**Bring-up milestones (bench test plan, `tools/owsdk/full-build.sh` image,
debugfs-driven, every step reversible):**
- **M2** kernel boots, module binds, `/sys/kernel/debug/bcm63xx-xdsl/{state,cmd}`
  present, DSL core idle. (Needs a 2 MiB-aligned 2 MiB reserved memory region —
  on 63268 this is the `0x01000000-0x011fffff` PHY SDRAM window, which the driver
  will **wipe the live kernel** into if it is not the full 2 MiB page.)
- **M3** PHY boots + handshakes (no line): `echo load`; expect the milestone
  lines above. Knobs in `/sys/module/bcm63xx_xdsl/parameters/`: `autostart=0`,
  `phy_feat=0x1b7b1` (live value for A2pv6F039x6), `cmd_wakeup=0`; debugfs `cmd`:
  `load`/`start`/`stop`/`poll`/`kick`.
- **M4** line training (needs a line): `echo start`; expect `START_PHYSICAL_LAYER
  (26 words)` then training records through G.994 → discovery → training →
  showtime. The start config is the exact stock one captured from Achilles at
  Showtime (`driver/vant6-startcfg.h`).
- **M5** data path (IP over PTM) = separate milestone, see below.

**Acceptance (reproduce the Achilles operating point):** VDSL2 Annex B, Profile
17a, PTM (TPS-TC 0x0), Trellis up+down ON, G.INP active both ways (framing 18/18),
Vectoring G.993.5 state 1 (VCE MAC `2:19:8f:ed:1d:5e`, ~11.97 M error-sample
packets, 0 discarded); down sync **112640 Kbps** / up **11256 Kbps** (max
attainable 130598/52624); SNR margin D10.6/U35.9 dB (land within ~2 dB); atten
D13.1/U0.0; Tx power D12.7/U9.2 dBm; power state L0; bearer 1 is 0-rate overhead.
Pass = correct mode/profile/PTM + Trellis/G.INP/vectoring, hold Showtime ≥ 24 h,
down ≥ 110 Mbit, RSUnCorr low/flat, No Defect, ES/SES/UAS comparable to baseline.

**The PHY firmware is a generic, public Broadcom blob.** Our live
`adsl_phy.bin` (A2pv6F039x6) is **sha256-identical** to
johnson442/custom-zyxel-firmware's `A2pv6F039x6_adsl_phy.bin` (Zyxel VMG1312/8924/
8324, all BCM63168) — `3ac2729fa2a443f05bcf237c7216efb119874d6245695e55606cc367f222ae28`.
So the datapump is not Technicolor-specific; it is the stock Broadcom 63168 VDSL2
firmware, freely downloadable, interchangeable across 63168 devices. **The 63381
PHY image is chip-specific** (`adslcore63381`) and must come from the TG788's own
rootfs/NAND backup — a 63168 image will not run on a 63381 core. Version-string
format: `<Annex><PHY-ver>.d<Drv-ver>`, e.g. `A2pv6F039x6.d24m` (A2pv = Annex A,
B2pv = Annex B; 6F039 = 63168/63268 PHY family). `xdslctl info --Version` prints
"ADSL PHY" and "ADSL Driver" separately.

See also [Why the blobs pin kernel 3.4](#why-the-dsl-and-voip-blobs-pin-kernel-34)
and the external [source map](#external-source-map).

---

## DSL data path (IP over PTM)

`driver/bcm63xx-xtm.c` drives the SAR/XTM engine to carry IP over PTM (the
`ptm0` netdev). It is RE-verified field-by-field but **never run on a real line**
(showtime is the gate). Validated against three GPLv2 Broadcom drops (jclehner
impl5; Olipro VMG1312 impl4 = the exact BCM63268; hg556a impl1) — all load-bearing
datapath/mailbox constants confirmed, no behaviour bug.

**iuDMA** (SAR DMA block base phys `0x1000c000` on 63268; SAR regs `0x10007800`):
descriptor `{u16 len, u16 status, u32 address}`, `DESC_LEN_MASK 0xfff<<16`,
OWN/EOP/SOP/WRAP = `0x8000`/`0x4000`/`0x2000`/`0x1000`; RX ch 0 / TX ch 4;
MAX_BURST 8; chan-cfg offsets CHANCFG `0x0`/IR `0x4`/IRMASK `0x8`/MAXBURST `0xc`.
**RX FSTAT** (12-bit, mask `0xfff`): PTM_CRC `0x001`, ENET_FCS `0x002`, CT_PTM
`0xf0`, MATCH_ID `0x7f`, ERROR `0x800`. **TX** bufStatus = `CT_PTM | PTM_ENET_FCS
| PTM_CRC` (HW appends the Ethernet FCS + PTM TC-CRC16); frame 60..1980 B (trailer
6 = FCS4 + CRC2). Ring buffer anchor `0x55AA1234` (= GPL `Flatten.c`
BUFFER_ANCHOR, independent confirm). xface layout: sbSta `@0`, sbCmd `@0x18`,
sdram_base `@0x6c`.

**DSL command handshake:** DSL_CMD_BASE `0x100`, START `0x103`, retrain `0x104`,
SNR-filter `0x118` (value `0xff`), status OEM_DATA_ADDR `0x116`; doorbell
DHIF_HOST_MSG `0x38` (optional — the PHY polls the ring); DHIF intstatus == intmask
== `0x3c`, MSGINT_BIT `0x100`. FW magic `0x41200000` ('A ' = Annex A; B =
`0x42200000`). PHY image layout = `[32 B hdr][LMEM seg][SDRAM seg]`. **The PHY (not
the host) initialises the ring geometry** — this resolved an earlier open
question. A few ring-field *names* in our headers are cosmetically wrong
(`+0x04/+0x08/+0x0c` should be `pEnd`/`pExtraEnd`/`pStretchEnd`); logic is correct,
comment-only. Live-vs-GPL conflicts (DHIF/LMEM base `0xB0756000`/`0xB0780000`, AFE
opcodes, doorbell policy) resolve in favour of the **live values** — do not "fix"
toward the GPL.

On the 63381 the SAR sub-block offsets match the 63268 but the `sar_cfg[]`
register replay still holds **63268** showtime values captured on Achilles; a
63381 line's replay must be re-captured at showtime before PTM traffic flows.

---

## Voice (SLIC, PCM, DAHDI)

Working at the bench on the TG788: SLIC up, line power, PCM audio loopback, and a
registered 2-FXS DAHDI span, all at boot; a real call needs a handset. The stack
is three open kmods in `driver/voice/` (OpenWrt package `bcm63xx-voice`) +
Asterisk/DAHDI in userspace (package `voip-userspace`). Stock uses closed
Broadcom `endpointdd` (LDX/HAPI DSP) + Technicolor `mmpbx` (RADVISION SIP); the
open stack replaces both.

**SLIC part.** Si3226x family. The driver uses compatible `silabs,si32261`; on
the **TG788** the FCC photo reads `32260-FM2` while stock boardparms say `32261`
(same family); **Achilles is Si32261**. Device enumeration `BP_VD_SILABS_32261 =
10`; stock `endpointdd` carries init for Si32176/32178/3226/32261/32267 only.

**Bench proof (TG788, 2026-11-21).** Line power (enable_dcdc=1, owner OK): VBAT
59.1/59.0 V steady, converter RUN, no alarms; forward-active on-hook tip/ring =
45.8/49.2 V loop; reverse flips polarity; open = 0 V. Audio (image W,
`bcm63268-pcm` 63381 variant): a 1 kHz tone on TS0/TS1 returns through the SLIC's
digital loopback at 8104/8192 (98 %) and analog codec loopback at 3924 (98 %), in
RX words 1 and 2 (stock (n+1)&7 rotation); 204 IRQ/s, 8000 frames/s, no underruns.
DAHDI span (image Z, `bcm63xx-voice-dahdi`): span `BCM63xxFXS/0`, timing MASTER, 2
FXS channels, both forward-active ~46-49 V on-hook — Asterisk `chan_dahdi` can
drive it.

**SLIC driver (`driver/voice/si3226x.c`, compatible `silabs,si32261`, SPI mode 3,
6.25 MHz).** SPI framing: per-byte `BcmSpiSyncTrans` (CS per byte); ctrl byte =
bit-reversed chan (ch1 = `0x10`) | `0x20` reg | `0x40` read. Reset = GPIO15
active-low (inactive 5 ms, assert 250 ms, release, 250 ms); PCM clock runs first.
Init order: chipRev must = 3; SPI check reg14 = `0x5a`; patch
`si3226xPatchRevCFlbk` (serial `0x06182014`, verify); MultiBOM[9] genconfig;
calibrate `CAL 00 00 01 80`; PowerUpConverter (batType 1; PD_DCDC `0x700000 →
0x600000 → 0x400000`; wait VBAT ≥ VBATH_EXPECT − `0x51eb82`); calibrate `00 C0 18
80`; ENHANCE `0x10`, AUTO `0x3b`, ZCAL_EN `0x04`. Preset-8 gains (ETSI): TX acgain
`0x07fffd28`, RX acgain `0x00863799` (−6 dB RX / −4 dB TX). Ring: VBATR
`0x06239f2a`, RINGTALO..TIHI `80 3e 00 7d`, RINGCON `0x80` (DAHDI drives the
cadence). PCMMODE `0x23`. Safety: `enable_dcdc=0` by default (VBAT **off** until
loaded with `enable_dcdc=1` after the first-power-up checklist), `verify_ram=1`
readback, reset requested asserted, abort holds reset.

**SLIC provenance (offline RE).** deviceProfile 13 → BOM type 9 → MultiBOM[9];
bomOpt 5 (LCQCUK family), batType 1, vdc_range 1. MultiBOM[9] key fields:
device_key `0x65`, vbatr_expect `0x07FFFFC2`, vbath_expect `0x03D70A20`,
dcdc_ovthresh `0x00500000`, dcdc_oithresh `0x00800000`, irqen1..4 = `00 02 07 00`,
enhance `0x10`, scale_kaudio `0x03A2E8BA`, ac_adc_gain `0x0099998D`. SPI = HSSPI
bus1 SS1 (native CS; VANT-6 only muxes SS4→GPIO16), ctrlState `0xA0000000`; PCM
preset 2 = linear16/NB/tri-state; timeslots reg = 16·TS+1. Confirmed live:
no `/etc/config/mmpbxbrcmsi3226x` (built-in tables proven), `mmpbx.global.country
= 'etsi'` → ETSI maps to preset 8 (two independent name-order cross-checks, not a
code-path proof). Caveat: the iiNet AUS 16.3 image ships a userspace *override*
with different values (dcdc_ovthresh `0x01300000`, scale_kaudio `0x08000000`,
ac_adc_gain `0x0151EB80`) — **not** present on our live box. Tables live in
`re/voice/`. The `si3226xPatchRevCFlbk` patch (Rev-C Flyback, 2014-06-18) is
freely downloadable from Silicon Labs (ProSLIC API — Silabs **proprietary**, not
GPL, but freely downloadable; this supersedes an older "NDA-only" belief). Owner
decision (2026-11-15): licensing parked — repo is private and the patch is used as
a runtime data blob; it is only a concern if voice is ever published/upstreamed
(DSL/Wi-Fi have no such constraint).

**PCM driver (`driver/voice/bcm63268-pcm.c`, `brcm,bcm63268-pcm`).** PLL regs
(load-bearing): CTRL1 `0x1c311114`, CTRL2 `0x0226e978`, CTRL3 `0x210064c0`, CTRL4
`0x15`, CH2_CTRL `0x28`; PCM_CTRL `0x23a00100`; slot nibble `8|n`; FXS1 TS0 → DMA0,
FXS2 TS1 → DMA1. Descriptor 8-byte BE, OWN `0x8000`/EOP/SOP/WRAP.

**Userspace (`voip-userspace`, over the telephony feed: Asterisk 23.x,
dahdi-linux/tools, oslec).** `system.conf`: `fxoks=1-2`, `echocanceller=oslec`,
`loadzone=gr`/`defaultzone=gr` (ETSI 425 Hz, ring 1 s/4 s, A-law). `chan_dahdi`:
`signalling=fxo_ks` (Kewlstart — FXS ports use FXO signalling), `cidsignalling=v23`,
`cidstart=ring` (OTE sends CLIP after the first ring; polarity fallback available).
SIP trunk template `pjsip_trunk.conf` registers `+302106998653` to
`ims.otenet.gr` (credentials are placeholders, provisioned from the ACS, not in
the repo); codecs PCMA/G729/G722. Intercom dial 11/12 tests audio with no SIP.
First boot copies the Asterisk conffiles (avoids an opkg conflict); `/etc/config/
voip` gates `enable_dcdc` + `manage_asterisk`; `/etc/init.d/voip` enforces a safe
load order (voice modules do **not** autoload).

---

## Wi-Fi

**TG788 — BCM43217** (14e4:a8db) on PCIe, 2.4 GHz only. Driven by the project's
`b43-next` fork (`bcma-next` + `b43`): 802.11 core rev 30, N-PHY rev 17, radio
2057 rev 14; firmware `ucode30_mimo` / `n16initvals30` / `n16bsinitvals30` (784.2)
cut from broadcom-wl 6.30.163.46; a fallback SPROM from the stock VANT-Z `wl`
NVRAM/boardparms. `brcmsmac` does **not** support core rev 30. Tested working as
**802.11g** (AP "TG788-mainline" visible to a Mac; 15-BSS RX scan; monitor mode).

**802.11n / HT status (important nuance).** Mainline `b43` has no HT rx/tx path
(→ 54 Mb/s only), which is why the hardware-status table shows "g". But HT for
exactly this core (D11 rev 30 / N-PHY rev 17 / radio 2057 rev 14) **now exists**
out-of-tree: `aleferri/b43-next` commit `21ed64a` (2026-11-14, merged to its main
2026-11-15; OpenWrt packaging PR #26717) enables it with MAC-side work (TX HT
header, HT-SIG RX decode, host-built A-MPDU, block-ack) modelled on brcmsmac. It
is **not a firmware blocker** — the same closed `ucode30_mimo`/784.2 already runs
11g. So HT on the TG788 is a **rebuild-and-verify item, not a missing driver**.
Gates to actually get HT: use commit `21ed64a`; exact rev match; `qos=1`; firmware
784.2; driven by `b43-next.ko` on `bcma-next` (blacklist in-tree `b43`); `htmode
HT20`/`HT40` not NOHT; DMA not PIO. Measured elsewhere on a 1×1 RT-AC56U: HT20
MCS7 ~47-50 down, HT40 up to 83 down (vs ~21-25 legacy); TX aggregation weak.
Risks: the fork is weeks old, single-board-tested, unreviewed, AI-assisted, one
PSM watchdog seen under HT40. **Kernel pin:** `b43-next` needs 6.18 but
**6.18.33-6.18.38 are UNSUPPORTED** — pin ≤ 6.18.32 or ≥ 6.18.39. PCI-ID nuance:
the unit may enumerate as `14e4:43a2` (may need adding to a bcma alias).

**Achilles — two radios** (unused on the live box: it is a bridge, the AP is the
downstream AX3600, both radios down at capture — so these are capability targets,
not a live load). wl0 = integrated 6362 core, 2×2 b/g/n, HT20/40, reg domain DE;
wl1 = **BCM4360, 3×3 802.11ac**, VHT80 (stretch target; 2×2 / VHT40 = partial-pass
to flag). Open stack = `b43-next` (b43-ac for wl1, b43 6362-core for wl0). Useful
external RE: `aleferri/b43-ac-wip` (open AC-PHY rev1 / radio 2069 rev4 for the
BCM4360 — traced on an actual TG789vac v2), `aleferri/b43-6362-wip` + the bcma
SHIM series for the SPROM-less 6362, and `sabrisertan/openwrt-w9970-v3-ttnet` (a
working BCM6362 D11 rev22 / N-PHY rev8 / radio 2057 rev12 port = our wl0).

---

## PCIe

On the TG788 PCIe links up and the Wi-Fi endpoint enumerates (patch 604,
`pcie-bcm63381`). The 63381 RC is a Broadcom BCA "PCIe3 core" (the brcmstb
BCM4908 IP), RC base `0x10020000`, but the **mainline `pcie-brcmstb` must not be
used**: it uses `readl`/`writel` + byte/half MMIO (wrong on big-endian
`SWAP_IO_SPACE`), needs `PCI_DRIVERS_GENERIC` + MSI while bmips is LEGACY, carries
STB-only registers, and routes DMA via BAR2 not BAR1. The project ships a
dedicated `pcie-bcm63381.c` (~650 lines, `__raw` accessors,
`register_pci_controller`, `bmips_pci_irq`, compatible `brcm,bcm63381-pcie`).

Key differences from brcmstb: there is **no** RGR1_SW_INIT_1 at `0x9210` (that is
the IPI L2 block); INTx unmask is in CPU_INTR1 at `0x1002940c`. **Endianness is
critical:** config/registers are native 32-bit (value-preserving); the outbound
window `WIN0_LO[1:0]` ENDIAN_MODE = 2 (half-byte swap, byte-invariant — the
default, and what OpenWrt's 6318 uses running b43 on the same BCM43217); inbound
`specificReg1` BAR1 field = BYTE_ALIGN (2).

Abbreviated 19-step bring-up (full table in patch 604 /
`openwrt-bmips-63381/patches-wip/tg788-pcie-dts-and-config.diff`): RC-alive check
expect `0x633814e4`; set UR→all-ones (MISC_CTRL `0x10024008 |= 0x2000`); PERST#
via miscPCIECtrl `0x10000200` bit0; 21 SerDes MDIO writes
(`0x10021100/04/08`); wait 10 + 200 ms and poll DL_STATUS `0x10021048` bit13; core
init `0x10024008 |= 0x00082c80`; INTx `0x10029408/40c`; outbound window
`0x10024070 = 0xbff0a000`, `0x1002400c = 0xa0000002`; inbound BAR1 `0x1002402c =
0xd`, remap `0x100240ac = 0x1`; endian `0x10020188`; class `0x1002043c =
0x060400`. The PMB step (`pmc_pcie_power_up`, BPCM sr_control = 0) survives kexec
and is skipped; `pd_ignore_unused` must stay on the cmdline. DT node:
`misc_pcie_rst` (`brcm,bcm6345-reset`) + `pcie@10020000` with ranges/dma-ranges
over 256 MB.

---

## CPU clock and overclocking

The clock is set by a hardware strap (`miscStrapBus.MIPS_PLL_FVCO`); both SoCs
also have a software override register (0 by default). The override only takes
effect on a PLL re-lock (reset) = "boot at the new clock", **not** a runtime bump
— so it must be set only in mainline's clk init (per boot, reversible), **never**
in stock (it would persist to the next power-cycle and affect the locked stock
boot).

- **BCM63381:** strap `0x10000204` bits[1:0] = `0x3` = 600 MHz; override
  `0x10000208`. FVCO bins: 300 (`0x0`) / 480 (`0x2`) / 600 (`0x3`) / **800
  (`0x1`)** — 800 is a real supported bin (+33 %). Runtime divider change also
  possible via the SYSPLL BPCM (channel 6/7) through the PMC mailbox, but the PMC
  AVS owns the PMB and races direct access. Patch 209 sets 800 MHz at boot from DT
  `brcm,cpu-frequency` and reads the real clock back; **800 MHz is the default**,
  soak-tested (see [status](#tg788-hardware-status)).
- **BCM63168 (Achilles):** strap `0x10001814` bits[24:21] = `0xF`, override
  `0x10001818`; `cpu_speed_table` max = 400 and strap `0xF` already = 400 →
  **already at the ceiling, no overclock headroom**. (Both SoCs: a CP0 `$22` sel5
  CPU-slowdown divider exists if ever wanted.)

Biggest win on both is actually **SMP** (kexec parks TP1; mainline resets+boots it
fresh). A thermal/TMON read (done on the TG788 via the PMC, see status) is a
prerequisite for sustained overclock on a fanless 24/7 box.

---

## Performance and the data path

The Achilles is a **bridge, not a router**: `br-lan` bridges eth0-3 + wl0/wl1 +
`vlan_wan` (`ptm0` VLAN 835); the internet PPPoE runs on the downstream Xiaomi
(dual-PPPoE, see [Drop-in parity](#drop-in-parity-and-pppoe-relay)); the Achilles
only runs a VoIP PPPoE/DHCP on `vlan_voip` (vid 837). The hot path is an L2 VLAN
bridge `ptm0 ⟷ b53` switch — no NAT/conntrack. Stock does this at line rate via
**FAP** hardware offload (CPU ~98 % idle); mainline has **no FAP**.

Mainline matches stock without FAP via the **kernel software flowtable** (flow
offload, supported on OpenWrt bmips); only `ptm0 ⟷ switch` crosses the CPU. At
~112/11 Mbit with large frames that is ~9-10 kpps — comfortable. The risk is a
small-packet flood (~200 kpps @ 64 B). Measured so far (no DSL): 18.7 Mbit/s
single-thread (CPU-bound), 23.3 Mbit/s SMP. **Bench target:** sustain 112/11 Mbit
at < ~70 % of one thread; test iperf3 TCP+UDP bidirectional with and without
`flow_offload`, recording pps + per-thread CPU. Fallbacks in order: packet
steering, pin the `ptm0` NAPI to the idle thread, last-resort a bmips PPA/runner.

---

## Why the DSL and VoIP blobs pin kernel 3.4

The closed Broadcom stack (`adsldd`, `bcmxtmcfg`, `bcmxtmrtdrv`, `endpointdd`,
`pktflow`) is welded to Broadcom's 3.4-based SDK ABI. The blobs are `ELF 32-bit
MSB MIPS32, license=Proprietary, vermagic=3.4.11-rt19 … 32BIT` with **no
MODVERSIONS** — loading checks the vermagic *string* + struct layout, so a
byte-compatible 3.4.11-rt19 rebuild can load them but any version bump cannot.

`adsldd.ko` imports 86 kernel symbols, two classes of which make a forward-port a
rewrite: (1) **kernel primitives removed in later kernels** — `daemonize` (gone
3.13), `interruptible_sleep_on_timeout` (~3.15), `malloc_sizes`, `kernel_thread`
(signature changed), `complete_and_exit`, `init_timer_key`/`add_timer`/`del_timer`
(timer API reworked 4.15); and (2) **24 Broadcom board-glue symbols**
(`BpGet*`, `kerSys*`, `BcmHal*`, `BcmXtm_*`) that exist only in the 4.16L/3.4
tree. Dependency counts: `adsldd` 86 undefined / 24 board-glue; `bcmxtmcfg` 34 / 1;
`bcmxtmrtdrv` 130 / 1 (the NBUFF/FAP datapath, heaviest); `endpointdd` 83 / —.
`net/core/skbuff.c` is invasively modified (`CONFIG_BCM_KF_NBUFF` adds
`recycle_hook`/`blog_p` to the skb; live gate: `skbuff_head_cache` objsize = 272).

The **PHY firmware** (`A2pv6F039x6`) is just data the driver uploads — portable in
principle (it is the public Zyxel-identical blob). The **driver** is not. A
4.14L02 GPL source twin (`Stricted/DT_Hybrid_GPL`, Huawei DT-W724V, bcm963268,
one SDK minor behind our 4.16L03) ships the driver *headers*: diffing
`BcmAdslCore.h` against our `x6` binary shows **56 functions in both** (a valid
interface map of the control surface), 5 header-only, and 57 new in x6 (mostly
Debug/playback, AFE self-test, richer diag, and VDSL2/vectoring logging) — a
diagnostics delta, not a structural change. So the only thing one would ever need
to re-implement for a (hypothetical, 3.4-only) rebuild is the board/kerSys glue,
not the PHY. Analysis tools: `tools/elfana.py`, `tools/elfrel.py`.

---

## Feasibility and the honest ceiling

Synthesis of three independent research passes + live teardowns.

- **Mainline OpenWrt 24 as a *flash replacement* keeping DSL — NO.** The old
  `bcm63xx` target was dropped in OpenWrt 24.10; the successor `bmips` (DTS/DSA,
  kernel 6.x) supports the SoC's ethernet/switch/USB (proven on sibling 63168
  boards — Comtrend VR-3032u, Sercomm SHG2500, SmartRG SR505n), but there is **no
  FLOSS or loadable VDSL2/FXS/DECT driver on any non-vendor kernel**, so even a
  successful port yields an ethernet-only router — and still has to defeat the
  signed bootloader. DSL > 4.1 is **proven absent** (iopsys build system).
- **A fresh VANT-6/VANT-Z bmips port as a wired router — feasible** (that is what
  we did on the TG788), but ethernet/USB only; no DSL, no AC Wi-Fi.
- **Move DSL to a newer kernel (4.1.38) — a real path.** A native kernel-4.1.38
  BCM63268 DSL stack (`adsldd` vermagic 4.1.38 + xtm/fap/pktflow + PHY) was
  extracted from an Inteno DG301 image (`donor-4.1.38/`), same AFE family as the
  63168. So 3.4 is not terminal; the ceiling to keep DSL+VoIP on one box is
  **4.1.38** (a real 3.4→4.1 jump) or a hardened **3.4.11-rt19** rebuilt from the
  4.16L03 BSP (vermagic + struct layout preserved so the closed blobs still
  `insmod`) + CVE backports. Nothing exists between 4.1 and 6.18 for this silicon
  (Broadcom's SDK went ARM-only at 5.04L / kernel 4.19, so the MIPS datapump was
  never ported past 4.1).
- **Reverse engineering — done.** stock firmware fully analysed; stock
  RBI decrypted end-to-end; the DSL PHY blob identified as a generic public
  Broadcom blob (Zyxel sha256 match). We can decrypt; we cannot re-sign.

**Bottom line:** "latest OpenWrt on this box" is real **only if the box stops
being the DSL modem** (disaggregated: DSL bridged from a separate modem, Wi-Fi
from another AP). To keep DSL+VoIP on one box the ceiling is 4.1.38 / hardened
3.4. The DSL/VoIP datapath pins the kernel the same way MAIC's GPU blob pinned
4.4. Safe modification surfaces: the jffs2 overlay (reversible), `insmod` of
custom modules, and RAM-only `kexec` experiments on the experiment bank only.

---

## Achilles (BCM63168) hardware map

Read from the live stock unit, read-only (2026-11-15). Mainline driver + DTS
status (`openwrt-bmips/bcm63168-technicolor-tg789vac-v2.dts`):

| Block | Hardware | Mainline driver | Status |
|---|---|---|---|
| CPU | BCM63168 D0, 2× BMIPS4350 (~400 MHz), 256 MiB | bmips | ✅ |
| NAND | 128 MiB, brcmnand v4.0, 2 KiB page, **BCH-8 / 16 B per 512 B** (ACC_CONTROL `0xf7881010`) | brcmnand | ✅ ECC fixed; no on-flash-bbt; read-only |
| MAC | RIP v1 at eripv2+`0x3ffe` (`a4:91:b1:XX:XX:XX`), +1 = 2.4 GHz | nvmem fixed-layout | ✅ |
| Int. switch | port 3 = GPHY (WAN), port 4 = RGMII (ctrl `0xc1` TX delay); GPHY at MDIO 12 | `bcm6368-enetsw` + `b53-mmap` | ✅ `rgmii-txid` |
| Ext. switch | BCM53125 (id `0x53125`) on MDIO, ports 1-4 = LAN, IMP ctrl `0x01` | `b53-mdio` | ✅ `rgmii-txid` |
| DSL | VDSL2 PHY, AFE `0x10808900` (int AFE + 6303 LD); GPIO 10/11 in VDSL PHY pinmux | `bcm63xx-xdsl` + `bcm63xx-xtm` | ✅ fixed; needs upstream pinctrl group-name patch |
| 2.4 GHz | integrated 6362 core, N-PHY rev 8, radio 2057 rev 12, 2×2 | `b43-next` | ✅ |
| 5 GHz | BCM4360 rev 3 on PCIe, AC-PHY, 3×3 | `b43-next` | ✅ power-down GPIO 39 hogged high |
| USB | EHCI/OHCI | generic | ✅ |
| LEDs | 2× 74HC595: rck GPIO 9, clk GPIO 0, data GPIO 1; 16 LEDs, active-low | `spi-gpio`+`gpio-74x164`+`leds-gpio` | ✅ |
| Buttons | reset 20, info 18, wlan_eco 35, wps 34 (active-low) | `gpio-keys-polled` | ✅ |
| FXS | 2 lines, Si32261 on HSSPI; PCM | `driver/voice/` (DAHDI) | see [Voice](#voice-slic-pcm-dahdi) |
| GPIO 15 | SLIC reset, active-low | voice driver reset-gpios | ✅ |
| FAP | 2 forwarding processors | none | ⚠️ performance only (bridge benchmarked in software) |
| Watchdog / RNG / UART | standard | `bcm7038-wdt` / `bcm6368-rng` / `bcm6345-uart` | ✅ |
| DECT | dectshim loaded, voice table numDect = 0 | — | n/a (no hardware) |

Sources: boardparms walk with ids from the stock `BpGet*()` getters, stock
`technicolor_led.ko`/`technicolor_button.ko` (relocations resolved with
`tools/re/elfrel.py`), live GPIO/pinmux/NAND/switch registers.

---

## Drop-in parity and PPPoE relay

**Goal:** the TG788 momentarily replaces the Achilles with its **exact** setup —
DSL line, the internet path for the downstream Xiaomi, and the VoIP phones — so
mainline can later go on the real Achilles without an outage. The Achilles config
was captured read-only (2026-11-21, held locally, **not** committed — it holds the
live PPPoE and SIP passwords). Everything below needs the DSL line physically on
the TG788 to validate.

**The Achilles is a dual-PPPoE relay, not a plain bridge.** One VDSL2 line, two
PPPoE sessions: the Achilles runs **its own** session for **VoIP only** (SIP to
`ims.otenet.gr`, `+302106998653`) **and** bridges the WAN VLAN (835) into `br-lan`
and relays PPPoE (`network.lan.pppoerelay='' 'vlan_wan'`), so the downstream
**Xiaomi AX3600 runs a second, independent PPPoE session** for the actual
internet. A true drop-in must reproduce both.

Config structure (no secrets): `br-lan` = eth0-3 + wl0/wl1 + **vlan_wan**,
192.168.2.1/24, no DHCP server; WAN = `pppoe` over `vlan_wan` = 8021q **vid 835**
over `ptm0`, mtu 1492, user `o3ss91@otenet.gr`; PPPoE relay = vlan_wan bridged
into br-lan + `pppoerelay`; VoIP VLAN `vid 837` (DHCP, ip4table `voip`); IPTV VLAN
`vid 836` (DHCP); SIP proxy/registrar `ims.otenet.gr` UDP, codecs
PCMA/G729/G722+telephone-event, country `etsi`, 2 FXS; Wi-Fi radios **off**;
firewall lan ACCEPT / wan DROP / SSH-from-wan DROP.

**Stock PPPoE-relay mechanism (reverse-engineered).** There is **no relay
daemon** running: `pppoerelay` = `/usr/lib/pppoe-relay-tch/setup.sh` which bridges
`vlan_wan` into `br-lan` via ubus `network.interface.lan add_device`, then adds
ebtables broute (policy DROP = route-not-bridge) + a filter chain "ppprelay"
admitting only ethertypes `0x8863`/`0x8864` (PPPoE discovery/session), plus a
filter OUTPUT drop so the box's own traffic cannot leak onto VLAN 835. The RP
`pppoe-relay` binary is installed but **disabled**.

**Mainline rebuild (recommended, "Option B").** netifd 8021q + bridge +
an nftables `table bridge pppoe_relay` (prerouting/forward/output). Needs
`kmod-nft-bridge` (not in default images) for `meta broute`; load via firewall4
`config include type nftables position ruleset-append`. **Catch + fix:** Linux
`pppoe_rcv` matches by ifindex, so the box's own session breaks once `vlan_wan` is
a bridge port — one rule fixes it: `iifname vlan_wan meta pkttype host meta broute
set 1 accept` (the box's own MAC frames go up to its session; the Xiaomi's
`otherhost` frames stay bridged). DSA caveat: b53 lacks
`assisted_learning_on_cpu_port`, so this relies on UC_FLOOD and floods the other
LAN ports (a dedicated-Xiaomi-port `br-wanrelay` on lan4 variant hardens this).
The nft config is verified off-device (`nft -c`, idempotent, nftables 1.1.6). A
**bench rehearsal** without a DSL line: run a laptop `pppoe-server` on VLAN 835 as
a fake BRAS to prove the relay. Fallback "Option A" is the userspace
`rp-pppoe-relay` (throughput-limited; two sessions from one MAC; has init bugs —
a reload-trigger restart trap and a `both_interface` vs `both_interfaces` typo).
Open questions: netifd accepting `vlan_wan` as both bridge-port and wan device;
`pkttype` behaviour on an 8021q device; bridged-forwarding throughput at 112 Mbit.

**Mainline VoIP/DSL/VLAN translation:** `ptm0` (from `bcm63xx-xtm`) → `vlan_wan`
8021q vid 835 → `wan` pppoe; keep **192.168.1.1 as a fixed bench/mgmt address** so
access is never lost (the 2026-11-21 mistake was moving our own management IP
mid-reload); bake it into the image board-files, do not apply live. VoIP via
Asterisk (`chan_dahdi` on the 2-FXS span + a pjsip endpoint, GR dialplan with
emergency numbers). **Validation sequence** (one planned window, owner present):
move the line → confirm `ptm0` trains to showtime → bring up the box's own pppoe →
VoIP registers → test a call on a handset → bring up the PPPoE relay → confirm the
Xiaomi gets its own session and internet is back. Only then is the TG788 a proven
drop-in.

---

## Upstream submission status

The driver/DT work is fully upstreamable and would make any unlocked 63381 a
first-class OpenWrt target (the kexec path is only how we run and prove it). The
kernel patches are split by role; file numbers are unchanged, so `RELEASE=1` drops
the debug patches by number. Cleanup pass of 2026-11-23: every set-A/B patch has a
real author (`Michalis Loukeris <loukerismichalis@gmail.com>`) and an upstream
subject/message, regenerated in OpenWrt quilt format. All three subsets (full,
RELEASE, upstream-only) apply with **zero fuzz** and build `vmlinux` with **0
warnings** (OpenWrt gcc 14.4); W=1/sparse clean; `checkpatch --strict` 0 errors;
`dt_binding_check` clean.

**The split.**
- **Mainline candidates:** 120 121 130 131 132 133 135 136 137 140 141 150 203 211.
- **OpenWrt only:** 209 210 216 604.
- **Local kexec/debug (never upstream):** 134 205 207 208 212 215 221 230 605.

**Per-patch notes** (what the bare numbers don't say): 132 was split into 132 (BE
accessors) / 136 (active-low serial LEDs) / 137 (`brcm,keep-boot-config`); 604 was
split into clean 604 + local 605 (adopt_link / quiesce / dumps); 133 reduced to
the header (its BPCM dump moved to 134); binding bugs fixed with
`dt_binding_check`: 120 (`#address-cells`), 141 (a latent upstream top-level
`power-domains` bug). Open per-patch items: 137 needs DT-maintainer buy-in (a DT
property describing policy); 140 needs rework (the PMC mailbox is shared with
209/212 with no common driver/lock — wants one PMC driver with clients); 150 is an
RFC to mtd; 141 needs a USB-stick HW test; 121 must be tested on a non-63381 bmips
board + wants a `Fixes:` tag; 216 needs throughput numbers (it costs ~384 KiB more
RX buffers on every bmips SoC); 604 needs one boot without 605.

**Posting order / recipients:** irqchip → tip; pmdomain → Ulf Hansson / Philipp
Zabel; leds → Lee Jones; MIPS → Thomas Bogendoerfer; b53 → net-next; phy → Vinod
Koul; hwmon → Guenter Roeck; mtd → Miquel Raynal (RFC).

**Still open:**
- Signed-off-by lines (owner adds at submission).
- Re-test `power-domains` on switch/USB/PCIe with 133 (needed for a cold-boot DTS).
- Sync the Achilles `patches-6.18/210`+`216` with the cleaned TG788 versions.
- **The gpio/clock DTS is not done** — §5 `dt-validate` fixes below.

**§5 dt-validate DTS fixes (not yet applied), before an `arch/mips/boot/dts/brcm/`
patch:** `cpus` compatible `brcm,bmips4350` alone; UART `clock-names = "refclk"`
(not `periph`); HS-SPI two clocks `hsspi` + `pll`; `syscon@100000f4` needs a
specific compatible; switch node must drop `#address-cells`/`#size-cells` and its
`big-endian` is undeclared in the b53 binding; NAND child `nand@0 compatible =
"brcm,nandcs"` (not `nandcs@0`); EHCI/OHCI `brcm,bcm63381-ehci`/`-ohci` are unknown
to the generic schemas (a binding patch is needed); a cold-boot DTS needs
`power-domains` restored on switch/enetsw/USB/PCIe; keep the local-only properties
(tp1-park, `brcm,cpu-frequency`, dma-rx/tx, xDSL props) **out** of the mainline
DTS.

A true flashed, permanent install is out of scope for this project — the units are secure-boot locked and run mainline from RAM via kexec instead. That does not affect the upstreamability of the driver and device-tree work.

---

## Building the images

**TG788 (63381)** — `tools/owsdk/build-63381.sh`, docker volume `ow63381` (never
`owmain`; the full-hardware track uses a separate volume `ow63381full` so it does
not race the boot-stability builds). Base: OpenWrt main, kernel 6.18.60, core
packages only. The script makes two one-line edits in the OpenWrt tree
(`bcm63381` into `SUBTARGETS`; `UART_BASE_63381 := 0xb0000280` in the lzma-loader
Makefile). Output `out/63381/`: an initramfs ELF (entry `0x82000000`, one
PT_LOAD), DTB, sha256sums. Any kernel cmdline arg **must** go through
`CONFIG_CMDLINE` (compiled in), **not** the DTS `chosen` node — the build produces
a DTB with an empty `/chosen/bootargs`, so DTS cmdline args are silently ignored.

**Achilles (63268) full image** — `tools/owsdk/main-build-full.sh` (superset of
`main-build.sh`), docker volume `owmain`. **Platform MUST be `linux/arm64`** (the
`owmain` host tools + cross toolchain are aarch64; `--platform linux/amd64` fails
with the wrong ELF interpreter). Output
`out/openwrt-bmips-bcm63268-technicolor_tg789vac-v2-FULL-initramfs.elf` (entry
`0x81000000`, one PT_LOAD). All 7 flash partitions are `read-only` in the DTB;
`bootargs = "earlycon nosmp"`; the three **voice modules do not autoload** and
`si3226x` defaults `enable_dcdc=0` (VBAT off) until loaded after the first
power-up checklist; `dahdi.ko` autoloads but is inert without a span. A `ramoops`
reserved-memory node is intentionally omitted (no provably collision-free address
off-hardware on 63268 — the whole DSL window is live PHY DRAM).

---

## Connecting and safe-ops

**Achilles SSH (stock firmware).** The stock Technicolor firmware runs an old dropbear that accepts password login only and needs legacy SSH algorithms enabled on the client (`-o HostKeyAlgorithms=+ssh-rsa`, `-o KexAlgorithms=+diffie-hellman-group14-sha1`, `-o Ciphers=+aes128-cbc`). Use your own device's root credentials.
**TG788 bench connect:** yellow LAN → USB-C (en7, box stock at 192.168.1.254);
keep the Mac's own Wi-Fi (en0) on the internet. First read-only fingerprint:
`cpuinfo`/`version`/`mtd`/`dmesg`/`xdslctl info`. Secure-boot check: `/proc/rip/`
(tag `0125` absent = locked), `/proc/banktable`. Backup priority: cferom →
keystore → both banks → rawstorage → rest.

**Golden rules (live production modem).**
- **NEVER** write `mtd0` (CFE), `mtd5` (eripv2), or blow/alter OTP — brick-class,
  buys nothing.
- Keep the shared jffs2 overlay **< 90 %** full — a full overlay bootloops **both**
  banks.
- Deep experiments only on the **experiment bank**; keep one known-good signed
  bank as anchor.
- `kexec`/`insmod` are RAM-only and reboot-reversible — but a reboot drops the live
  VDSL2/VoIP line for ~1-2 min.
- The GUI upgrade path (`/usr/share/transformer/scripts/upgradegui`) is the only
  sanctioned flash write and only touches the GUI overlay.
- The `0xFFFEB614` JTAG "unlock" write is **unverified** — do not try it.
- TG788 prozone black-box safe pool is `0x07fe2000-0x07ff773f`; never write the
  master table / com-area boot counters.

---

## Active research and next steps

**Unblocked today — 63381 EPHY driver port.** Port the EPHY bring-up (MISC_REG
reset/power + `ephy_adjust_afe`) so mainline takes the switch over itself, cutting
the auto-kexec wait from ~440 s toward ~150 s and removing the inherited-state RX
risk. See [EPHY boot-crash](#ethernet-and-the-ephy-boot-crash). Needs the 63381
EPHY 32-bit PHY_ID (a live read).

**Before mainline on the real Achilles — FAP hold at kexec (safety-critical).**
The 63168 FAP coprocessors are not held at the kexec jump; add a `kexec_tch`
FAP-hold fix first (no precedent to lean on). Also sync the Achilles patches-6.18
210/216 with the cleaned TG788 versions, and wire the Achilles `bcm63268` board.d
into `tools/owsdk/main-build-full.sh`.

**Line/handset-gated (one planned window):** DSL showtime + the IP-over-PTM data
path (re-capture the 63381 SAR config at showtime); a real call end-to-end; the
drop-in parity swap. See [Drop-in parity](#drop-in-parity-and-pppoe-relay).

**Wi-Fi HT:** rebuild with `b43-next` commit `21ed64a` and verify HT on the TG788
(rebuild-and-config, not a missing driver). See [Wi-Fi](#wi-fi).

**Other unverified / reference items.** TG788 serial-header survey (unconfirmed):
**JP1** (4-pin near USB) = best UART candidate; the centre 2×7 = EJTAG; the WLAN
14-pin + a rear-right 4-pad cluster = secondary. Ranked "new uses" ideas: b53
port-mirror tap, b43 monitor-mode sensor, DSL diag via ubus, WireGuard
(~30-45 Mbit/s), SIP ATA. USB-stick physical test, button presses, and a USB-PHY
cold-boot path (patch 141) remain small hardware-test ticks.

---

## External source map

Where the reusable material comes from (all read-only / private study).

**BCM63381 / TG788 (VANT-Z):** `jclehner/bcmdrivers-gpl-bcm963xx`
(`63381_{map_part,intr,cpu}.h`, PMC/PMB `pmc_*.c`, `fw63381.h` — 100 % C); the
**Netgear D7000 GPL** kernel (`proxer05/kernel_netgear_d7000_v1`) is the closest
complete 63381 VDSL2 sibling; Asuswrt-Merlin `release/src-rt-5.02L.07*`
(`63381_map.h`, the 4.1 `irq.c`/`setup.c`, stub `963381.dts`, `pmc_dsl.c`);
`BoLaMN/brcm63xx-tch-src` (image/boot/boardparms `bp_tch.h`, kernel 3.4). Upstream
63381 touchpoints are only `brcm,bcm63381-leds` and the `brcm,bcm63138-timer`/
`brcm,bcm63138-pmb` reuse. hack-technicolor does **not** cover VANT-Z.

**DSL / XTM datapath (GPLv2 C to reuse):** `jclehner` impl5 (best XTM/PTM +
`bcmPktDma`); `Olipro/VMG1312-B10A` impl4 (the exact BCM63268, + a 2nd
`adsl_phy.bin`); `cubieb/hg556a_source` (BCM6358 ADSL-gen — readable `AdslCore.c`
mailbox/shared-mem + `AdslPhyBld.c` PHY uploader C source); `Stricted/DT_Hybrid_GPL`
(exact 63268 4.14L02 headers + build flags `-DVECTORING -DADSL_ANNEXB
-DCONFIG_VDSL_SUPPORTED -DLMEM_ACCESS_WORKAROUND -DLINUX_FW_VERSION=414`, k3.4.11,
module `adsldd`); Asuswrt-Merlin (newest `AdslMibDef.h` full MIB). No open VDSL
datapump exists or is coming; the path is the open host driver + open XTM +
proprietary `adsl_phy.bin` as data. ("DHIF" is not a Broadcom-published term — it
is the AdslCore shared-mem/mailbox. False leads: TI-AR7 `dev_host_interface.h`,
incomplete Technicolor drops.)

**Voice / Wi-Fi:** `aleferri/b43-ac-wip` (open AC-PHY rev1 / radio 2069 rev4 for
BCM4360 — traced on an actual TG789vac v2; femctrl 3 sub 3 (2.4) / 3 sub 0 (5),
SROM rev11); `aleferri/b43-next` (single module bundling bcma/ssb; HT commit
`21ed64a`; OpenWrt packaging PR #26717 = `kmod-b43-next`); `aleferri/b43-6362-wip`
+ the bcma SHIM series for the SPROM-less 6362; `sabrisertan/openwrt-w9970-v3-ttnet`
(working BCM6362 port = our wl0). ProSLIC `si3226xPatchRevCFlbk` (serial
`0x06182014`) is in several vendor GPL tarballs and freely from Silicon Labs
(proprietary header, not GPL). `pgid69/bcm63xx-phone` = a GPL BCM63xx PCM/TDM +
DAHDI + Asterisk skeleton (6358-tested; uses Zarlink not ProSLIC — reuse the PCM
half).

**Firmware-decrypt tooling:** `github.com/LuKePicci/secr`,
`github.com/pedro-n-rocha/secr`, `github.com/Ansuel/Decrypt_RBI_Firmware_Utility`;
hack-technicolor.readthedocs.io (Resources, Recovery). Stock VANT-6 `.rbi` mirrors
are listed by hack-technicolor (iiNet 16.3.8046, MST 17.2.0278, Tiscali 16.3.7636).

---

