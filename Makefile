obj-m	+= hub-drv.o
hub-drv-y := hub-drv-dev.o altera_msgdma_prefetcher.o altera_utils.o

ccflags-y := -I$(src)/include

KERNELDIR ?= /lib/modules/$(shell uname -r)/build
PWD       := $(shell pwd)

CPPFLAGS += -include $(KERNELDIR)/include/generated/autoconf.h


all:
	make -C $(KERNELDIR) M=$(PWD) modules

clean:
	make -C $(KERNELDIR) M=$(PWD) clean
