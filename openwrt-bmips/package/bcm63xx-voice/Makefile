# OpenWrt kernel-module package for the TG789vac v2 (BCM63168) FXS ports:
# Si3226x SLIC + BCM63268 PCM/IUDMA + DAHDI span glue.
# Drop this directory into an OpenWrt tree under package/kernel/ (or a feed),
# with the driver sources in ./src (symlink or copy ../../../driver/voice).
#
# kmod-bcm63xx-voice-dahdi needs kmod-dahdi from the OpenWrt telephony feed
# (dahdi-linux); the SLIC and PCM modules do not.
#
# All three modules AUTOLOAD (TG788 work: voice up at boot).  SAFETY:
# si3226x never starts the DC-DC converter (VBAT) unless loaded with
# enable_dcdc=1 (TG788: /etc/modules.conf; TG789: uci voip.main.enable_dcdc via
# /etc/init.d/voip, default 0); see docs/README.md#voice-slic-pcm-dahdi "first power-up
# checklist" before ever doing that.  The TG788 build reuses this Makefile and
# widens the @TARGET_bmips_bcm63268 dependencies with sed: keep that string.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=bcm63xx-voice
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/bcm63268-pcm
  SUBMENU:=Voice over IP
  TITLE:=BCM63268 PCM block + PCM IUDMA (TG789vac v2 stock settings)
  DEPENDS:=@TARGET_bmips_bcm63268
  FILES:=$(PKG_BUILD_DIR)/bcm63268-pcm.ko
  AUTOLOAD:=$(call AutoProbe,bcm63268-pcm)
endef

define KernelPackage/bcm63268-pcm/description
  PCM PLL/framing (also the PCLK clock for the SLIC) and the 2-channel
  16-bit linear IUDMA data path, programmed with the values of the stock
  firmware's pcm63268_init().
endef

define KernelPackage/si3226x
  SUBMENU:=Voice over IP
  TITLE:=Si3226x dual FXS SLIC (stock-equivalent init, VBAT gated)
  DEPENDS:=@TARGET_bmips_bcm63268 +kmod-bcm63268-pcm
  FILES:=$(PKG_BUILD_DIR)/si3226x.ko
  AUTOLOAD:=$(call AutoProbe,si3226x)
endef

define KernelPackage/si3226x/description
  Si32261 Rev C bring-up exactly as stock endpointdd.ko: patch, DC-DC
  general config MultiBOM[9], ETSI presets.  Converter stays off unless
  enable_dcdc=1.
endef

define KernelPackage/bcm63xx-voice-dahdi
  SUBMENU:=Voice over IP
  TITLE:=DAHDI span for the TG789vac v2 FXS ports
  DEPENDS:=@TARGET_bmips_bcm63268 +kmod-si3226x +kmod-bcm63268-pcm +kmod-dahdi
  FILES:=$(PKG_BUILD_DIR)/bcm63xx-voice-dahdi.ko
  # load order does not matter: the span defers until SLIC and PCM bind
  AUTOLOAD:=$(call AutoProbe,bcm63xx-voice-dahdi)
endef

define KernelPackage/bcm63xx-voice-dahdi/description
  Registers the two FXS lines as one analog DAHDI span (FXO signalling,
  A-law default) for chan_dahdi in Asterisk.
endef

# Evaluated with `=` (not `:=`) so the wildcards run when Build/Compile executes,
# i.e. AFTER kmod-dahdi has been built (dahdi-linux unpacked + InstallDev'd). At
# top-level parse time these paths do not exist yet; the +kmod-dahdi dependency
# guarantees dahdi is compiled first within the same make run.
DAHDI_INC=$(firstword $(wildcard $(STAGING_DIR)/usr/include/dahdi/kernel.h))
DAHDI_SYMVERS=$(firstword $(wildcard $(BUILD_DIR)/dahdi-linux-*/drivers/dahdi/Module.symvers))

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" \
		$(if $(DAHDI_INC),DAHDI_INCLUDE="$(STAGING_DIR)/usr/include") \
		$(if $(DAHDI_SYMVERS),KBUILD_EXTRA_SYMBOLS="$(DAHDI_SYMVERS)") \
		modules
endef

$(eval $(call KernelPackage,bcm63268-pcm))
$(eval $(call KernelPackage,si3226x))
$(eval $(call KernelPackage,bcm63xx-voice-dahdi))
