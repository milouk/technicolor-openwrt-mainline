# OpenWrt package: TG789vac v2 FXS phone service (DAHDI + Asterisk).
#
# Config-only package. It pulls the DAHDI/Asterisk userspace from the
# telephony feed plus our three FXS kmods, and installs:
#   - /etc/dahdi/system.conf         (the FXS span: 2 ch, A-law, OSLEC, gr zone)
#   - /etc/voip-userspace/*.conf     (chan_dahdi / dialplan / SIP-trunk template)
#   - /etc/config/voip               (uci: the VBAT safety gate)
#   - /etc/init.d/voip               (safe ordered bring-up + dahdi_cfg)
#   - /etc/uci-defaults/90-...       (first-boot wiring onto the asterisk configs)
#
# Build needs the OpenWrt *telephony* feed enabled (asterisk + dahdi):
#   echo "src-git telephony https://github.com/openwrt/telephony.git" >> feeds.conf.default
#   ./scripts/feeds update telephony && ./scripts/feeds install -a -p telephony
# then select kmod-bcm63268-pcm / kmod-si3226x / kmod-bcm63xx-voice-dahdi
# (from package/kernel/bcm63xx-voice) and this package.
#
# SAFETY: the SLIC DC-DC converter (VBAT) stays OFF until uci
# voip.main.enable_dcdc=1; see docs/README.md#voice-slic-pcm-dahdi before setting it.

include $(TOPDIR)/rules.mk

PKG_NAME:=voip-userspace
PKG_VERSION:=1
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Achilles modem project

include $(INCLUDE_DIR)/package.mk

define Package/voip-userspace
  SECTION:=net
  CATEGORY:=Network
  SUBMENU:=Telephony
  TITLE:=TG789vac v2 FXS phone service (DAHDI + Asterisk, ETSI/stock)
  DEPENDS:= \
	@TARGET_bmips_bcm63268 \
	+kmod-bcm63268-pcm +kmod-si3226x +kmod-bcm63xx-voice-dahdi \
	+kmod-dahdi +kmod-dahdi-echocan-oslec \
	+dahdi-cfg +dahdi-tools-libtonezone \
	+asterisk +asterisk-chan-dahdi +asterisk-pjsip \
	+asterisk-codec-alaw +asterisk-codec-ulaw
  PKGARCH:=all
endef

define Package/voip-userspace/description
  Drives the two on-board FXS ports as working telephone lines: one analog
  DAHDI span (A-law, FXO Kewlstart signalling, OSLEC echo cancel, Greek/ETSI
  tone zone) and Asterisk chan_dahdi + a minimal dialplan, with a PJSIP trunk
  template for the OTE/Otenet IMS. Dial tone, ring (1s/4s ETSI cadence),
  DTMF, V.23 caller-ID and hook-flash services behave as on the stock box.
  A uci flag gates the SLIC battery converter so nothing is powered until the
  on-hardware bring-up checklist is done.
endef

define Package/voip-userspace/conffiles
/etc/dahdi/system.conf
/etc/config/voip
/etc/voip-userspace/chan_dahdi.conf
/etc/voip-userspace/extensions_fxs.conf
/etc/voip-userspace/pjsip_trunk.conf
endef

# config-only
define Build/Compile
endef

define Package/voip-userspace/install
	$(INSTALL_DIR) $(1)/etc/dahdi
	$(INSTALL_DATA) ./files/etc/dahdi/system.conf $(1)/etc/dahdi/system.conf
	$(INSTALL_DIR) $(1)/etc/voip-userspace
	$(INSTALL_DATA) ./files/etc/voip-userspace/chan_dahdi.conf     $(1)/etc/voip-userspace/
	$(INSTALL_DATA) ./files/etc/voip-userspace/extensions_fxs.conf $(1)/etc/voip-userspace/
	$(INSTALL_DATA) ./files/etc/voip-userspace/pjsip_trunk.conf    $(1)/etc/voip-userspace/
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/voip $(1)/etc/config/voip
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/voip $(1)/etc/init.d/voip
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) ./files/etc/uci-defaults/90-voip-userspace $(1)/etc/uci-defaults/90-voip-userspace
endef

$(eval $(call BuildPackage,voip-userspace))
