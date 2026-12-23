# SPDX-License-Identifier: GPL-2.0
#
# Out-of-tree build for the 4" 480x800 DSI panel, panel MCU, and AXS15260 touch driver.
#
# On Raspberry Pi 5:
#   make
#   sudo make modules_install
#   make clean
#
# KDIR=/path/to/kernel/build overrides the default kernel build directory.

ifneq ($(KERNELRELEASE),)

obj-m := panel-dsi-4inch-480x800.o axs-panel-mcu.o axs15260-ts.o

else

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

ifeq ($(wildcard $(KDIR)/Module.symvers),)
KBUILD_MODPOST_WARN := 1
export KBUILD_MODPOST_WARN
endif

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

modules_install: all
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

.PHONY: all modules_install clean

endif
