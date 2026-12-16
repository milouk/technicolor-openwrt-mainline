# Out-of-tree Kbuild for the open BCM63168/63268 xDSL driver.
#
# This is kernel C: it builds against a configured kernel tree (the bmips 6.x
# target), NOT with host clang/gcc. Editor diagnostics about missing
# <linux/*.h> are expected and irrelevant — only a Kbuild build is meaningful.
#
# Usage (against an OpenWrt bmips build or a cross kernel tree):
#   make -C $(KDIR) M=$(PWD) ARCH=mips CROSS_COMPILE=mips-openwrt-linux- modules
#
# In an OpenWrt feed this becomes a package/kernel module with
#   KERNEL_DIR := $(LINUX_DIR)
# and DEPENDS on kmod-bcm63xx + the bcmxtmrt bridge.

obj-m += bcm63xx-xdsl.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

modules:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
