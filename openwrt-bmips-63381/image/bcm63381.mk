# SPDX-License-Identifier: GPL-2.0-or-later

# Secure boot is locked on this board: CFE/boot2 only start signed images,
# so the only image is a RAM-boot (kexec from the stock kernel) initramfs
# ELF. There is no flashable image on purpose.
#
# The stock kernel keeps 0x010ce000-0x011fffff for the VDSL PHY, which may
# still be running when kexec jumps. The kernel is linked right above that
# window (0x81200000, patch 207; KERNEL_LOADADDR set by build-63381.sh) and
# the loader is linked and loaded at 0x83000000, where it runs in place (no
# self-relocation). The decompressed kernel may grow up to 0x83000000.
define Device/technicolor_tg788vac-v3
  DEVICE_VENDOR := Technicolor
  DEVICE_MODEL := TG788vac
  DEVICE_VARIANT := v3
  CHIP_ID := 63381
  SOC := bcm63381
  DEVICE_LOADADDR := 0x83000000
  KERNEL := kernel-bin | append-dtb | lzma | loader-lzma elf
  KERNEL_INITRAMFS := kernel-bin | append-dtb | lzma | loader-lzma elf
  KERNEL_INITRAMFS_SUFFIX := .elf
  IMAGES :=
  # USB2 host (EHCI/OHCI platform drivers for the generic-ehci/-ohci nodes,
  # powered via PMB) + mass storage; and the open SAR PTM module (binds the
  # xtm node, manual-load, no traffic until DSL). kmod-usb* are core packages
  # (no feed needed). kmod-bcm63xx-xtm is the local package copied in by
  # build-63381.sh.
  DEVICE_PACKAGES := kmod-usb2 kmod-usb-ohci kmod-usb-storage kmod-bcm63xx-xtm
endef
TARGET_DEVICES += technicolor_tg788vac-v3
