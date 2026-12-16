# OpenWrt kernel-module package for the open BCM63168/63268 xDSL driver.
# Drop this directory into an OpenWrt tree under package/kernel/ (or a feed),
# with the driver sources in ./src (symlink or copy ../../../driver).
#
# The PHY firmware (adsl_phy.bin) is proprietary and is NOT shipped by this
# package; it is installed separately from the device's own stock image
# (blobs/adsl_phy.bin, A2pv6F039x6) into /lib/firmware.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=bcm63xx-xdsl
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/bcm63xx-xdsl
  SUBMENU:=Network Devices
  TITLE:=Open driver for the BCM63168/63268 VDSL2/ADSL core
  DEPENDS:=@TARGET_bmips_bcm63268
  FILES:=$(PKG_BUILD_DIR)/bcm63xx-xdsl.ko
  # no AUTOLOAD on purpose: bring-up is manual (insmod after placing the
  # firmware), so nothing touches the DSL core until the tester decides.
endef

define KernelPackage/bcm63xx-xdsl/description
  Loads the vendor DSL PHY image into reserved SDRAM and drives the
  line over the DHIF mailbox. EXPERIMENTAL — bring-up stage.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

define KernelPackage/bcm63xx-xtm
  SUBMENU:=Network Devices
  TITLE:=BCM63168/63268 SAR PTM data path (ptm0)
  DEPENDS:=@TARGET_bmips_bcm63268
  FILES:=$(PKG_BUILD_DIR)/bcm63xx-xtm.ko
  # no AUTOLOAD: bring-up is manual
endef

define KernelPackage/bcm63xx-xtm/description
  FAP-less PTM data path: SAR config replay + iuDMA rings -> ptm0 netdev.
endef

$(eval $(call KernelPackage,bcm63xx-xdsl))
$(eval $(call KernelPackage,bcm63xx-xtm))
