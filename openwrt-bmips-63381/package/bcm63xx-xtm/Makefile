# OpenWrt kernel-module package for the open BCM63381 SAR PTM data path.
#
# This wraps the SAME driver as the TG789 package (driver/bcm63xx-xtm.c): the
# SAR + iuDMA engine is register-identical across 63268/63381, and the driver
# takes all its bases from the DT by name, so only a new compatible
# ("brcm,bcm63381-xtm") is added. build-63381.sh copies driver/bcm63xx-xtm.c
# into ./src and writes a Kbuild; nothing is duplicated in the repo.
#
# No AUTOLOAD: bring-up is manual. The module binds the xtm@10014000 node and
# sets up the iuDMA rings + SAR config replay, but passes no traffic until DSL
# reaches showtime (and the replay still carries 63268 live values).

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=bcm63xx-xtm
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/bcm63xx-xtm
  SUBMENU:=Network Devices
  TITLE:=BCM63381 SAR PTM data path (ptm0)
  DEPENDS:=@TARGET_bmips_bcm63381
  FILES:=$(PKG_BUILD_DIR)/bcm63xx-xtm.ko
endef

define KernelPackage/bcm63xx-xtm/description
  FAP-less PTM data path for the BCM63381 SAR: iuDMA RX/TX rings -> ptm0
  netdev, powered via PMB SAR. EXPERIMENTAL - bring-up stage, needs DSL
  showtime before it carries traffic.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

$(eval $(call KernelPackage,bcm63xx-xtm))
