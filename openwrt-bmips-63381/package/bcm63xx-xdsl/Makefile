# OpenWrt kernel-module package for the open BCM63381 xDSL core driver.
#
# Wraps the SAME driver as the TG789 package (driver/bcm63xx-xdsl.c), which
# has a 63381 variant (PHY MIPS hold/run via PMB BPCM, xface at LMEM+0x4FF90).
# build-63381.sh copies the sources into ./src and writes a Kbuild.
#
# No AUTOLOAD: bring-up is manual (insmod, then
#   echo load > /sys/kernel/debug/bcm63xx-xdsl/cmd).

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=bcm63xx-xdsl
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/bcm63xx-xdsl
  SUBMENU:=Network Devices
  TITLE:=Open BCM63381 xDSL core driver (PHY loader + mailbox)
  DEPENDS:=@TARGET_bmips_bcm63381
  FILES:=$(PKG_BUILD_DIR)/bcm63xx-xdsl.ko
endef

define KernelPackage/bcm63xx-xdsl/description
  Loads the vendor PHY image (adsl_phy.bin) into the DSL core and drives it
  over the DHIF mailbox. EXPERIMENTAL - bring-up stage.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,bcm63xx-xdsl))
