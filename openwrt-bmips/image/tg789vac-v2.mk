# Appended to target/linux/bmips/image/bcm63268.mk for bring-up builds.
# Initramfs ELF only (CFE TFTP-boot or kexec); no flash images until the
# VANT-6 NAND layout + bootloader-lock status are known.
define Device/technicolor_tg789vac-v2
  DEVICE_VENDOR := Technicolor
  DEVICE_MODEL := TG789vac
  DEVICE_VARIANT := v2 (VANT-6)
  CHIP_ID := 63268
  SOC := bcm63168
  # The kernel is linked above the reserved DSL PHY page 0x01000000-0x011fffff
  # (patch 207) and the loader runs in place at 0x83000000: the default loader
  # entry 0x81000000 sits inside the page the running stock PHY still writes.
  DEVICE_LOADADDR := 0x83000000
  KERNEL := kernel-bin | append-dtb | lzma
  KERNEL_INITRAMFS := kernel-bin | append-dtb | lzma | loader-lzma elf
  KERNEL_INITRAMFS_SUFFIX := .elf
  IMAGES :=
  DEVICE_PACKAGES += $(USB2_PACKAGES) kmod-leds-gpio kmod-bcm63xx-xdsl \
    kmod-spi-gpio kmod-gpio-nxp-74hc164 kmod-input-gpio-keys-polled
endef
TARGET_DEVICES += technicolor_tg789vac-v2
