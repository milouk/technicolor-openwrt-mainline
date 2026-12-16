# SPDX-License-Identifier: GPL-2.0
#
# Out-of-tree build:
#   make KERNEL_DIR=<linux-6.18 build dir> CROSS_COMPILE=<toolchain>/bin/mips-openwrt-linux-musl- \
#        [DAHDI_INCLUDE=<dahdi-linux>/include KBUILD_EXTRA_SYMBOLS=<dahdi>/Module.symvers]
KERNEL_DIR ?= /lib/modules/$(shell uname -r)/build
ARCH ?= mips

all:
	$(MAKE) -C $(KERNEL_DIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) \
		DAHDI_INCLUDE=$(DAHDI_INCLUDE) modules

clean:
	$(MAKE) -C $(KERNEL_DIR) M=$(CURDIR) ARCH=$(ARCH) clean

tables:
	python3 -I tools/gen_tables.py ../../ > si3226x_tables.h

.PHONY: all clean tables
