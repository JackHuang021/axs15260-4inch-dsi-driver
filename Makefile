# SPDX-License-Identifier: GPL-2.0
#
# Out-of-tree build for the AXS15260 touch driver.
#
# On the target board:
#   make
#   make modules_install        (as root / with sudo)
#   make clean
#
# KDIR=/path/to/kernel/build overrides the default kernel build directory.

ifneq ($(KERNELRELEASE),)

obj-m := axs15260-ts.o

else

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

# Some kernel-header packages do not ship Module.symvers.  In that case
# let modpost warn about kernel symbols instead of failing the build;
# they are resolved from the kernel/modules at load time.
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
