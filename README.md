# Technicolor OpenWrt mainline

Mainline Linux (6.18) and OpenWrt on two secure-boot-locked Technicolor DSL
gateways, booted from RAM with `kexec` out of the stock firmware. Nothing is
flashed, so this works on units whose bootloader only runs vendor-signed
images, and the box falls back to stock if a boot fails.

- **TG788vac v3** (BCM63381, board "VANT-Z") — the test unit. Almost all of its
  hardware already runs on mainline, auto-started at power-on.
- **TG789vac v2 "Achilles"** (BCM63168, board "VANT-6") — originally a WIND
  (Greece) gateway, now run on an OTE/Otenet line. The production box: it gets
  every shared fix and is only tested once the TG788 can stand in for it.

These are the gateways European ISPs hand out with a DSL line. When the ISP
stops updating them they become locked boxes running a 2.6/3.x vendor kernel on
the home's internet connection. This project puts a current, auditable kernel on
them instead of leaving them as e-waste.

![The TG788vac v3, opened](docs/img/board.jpg)

Running mainline: LuCI reports the board as a Technicolor TG788vac v3 on
`bmips/bcm63381`, kernel 6.18.60, and `uname -a` over SSH confirms it.

![OpenWrt LuCI status overview on the TG788vac v3](docs/img/luci-overview.png)

![uname -a over SSH: Linux OpenWrt 6.18.60 SMP mips](docs/img/boot-uname.png)

## How it works

The vendor bootloader only runs signed images, so mainline can't be written to
flash. Instead the running stock kernel `kexec`s into a mainline OpenWrt image
held in RAM. A health check marks each boot; three failed boots in a row and the
box returns to stock on the next power cycle. See
[docs/README.md#running-mainline-via-kexec](docs/README.md#running-mainline-via-kexec).

## Status — TG788vac v3 (BCM63381)

| Block | State |
|---|---|
| CPU (both threads), UART, watchdog, reboot, GPIO, 12 LEDs, 3 buttons | working |
| CPU clock at 800 MHz (stock 600), soak-tested | working |
| Ethernet switch, 4 LAN ports (b53/DSA), factory MACs | working |
| Wi-Fi BCM43217 (b43, 802.11g) + monitor mode | working |
| PCIe, NAND (read-only), USB 2.0 host + own USB PHY driver | working |
| On-die temperature (hwmon via the PMC mailbox) — more than stock exposed | working |
| Voice: Si32260 SLIC, line power, PCM audio path, DAHDI span (2 FXS) | working |
| VDSL2 PHY (open driver): boots, loads firmware, handshakes, line search | PHY up, needs a line |
| Persistent settings, auto-kexec with 3-strike fallback | working |

Full per-block evidence is in
[docs/README.md#tg788-hardware-status](docs/README.md#tg788-hardware-status).
The TG789 (BCM63168) image is built with every shared fix; see
[docs/README.md#achilles-bcm63168-hardware-map](docs/README.md#achilles-bcm63168-hardware-map).

## Layout

```
driver/              open kernel drivers: VDSL2 (xdsl), PTM data path (xtm),
                     voice (Si3226x SLIC, PCM, DAHDI), PMC temperature hwmon
openwrt-bmips/       TG789vac v2 (BCM63168): device tree, 6.18 patches, target, packages
openwrt-bmips-63381/ TG788vac v3 (BCM63381): device tree + dtsi, 6.18 patches, target, packages
tools/               kexec auto-boot, clock soak tests, MTD and PMC-mailbox helpers
docs/                the single technical reference (docs/README.md)
```

## Building

The patches and device trees drop into an OpenWrt tree; the drivers build as
OpenWrt packages. Two binaries are **not** shipped here because they are not
ours to redistribute — the Broadcom VDSL2 PHY image (`adsl_phy.bin`) and the
board Wi-Fi SPROM. Copy both from your own unit; see
[board-files/lib/firmware/README.md](openwrt-bmips-63381/board-files/lib/firmware/README.md)
and [docs/README.md#building-the-images](docs/README.md#building-the-images).

## Upstreaming

The driver and device-tree work is meant to go upstream to the Linux kernel and
OpenWrt's bmips target, not to live as a private image. The patch-by-patch state
(ready / needs-work / needs-hardware) is tracked in
[docs/README.md#upstream-submission-status](docs/README.md#upstream-submission-status).

## License

GPL-2.0-only, matching the Linux kernel. Each source file carries its own SPDX
identifier. See [LICENSE](LICENSE).
