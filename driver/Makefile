obj-m += sbpipe.o
KDIR ?= $(HOME)/sbpipe-qemu/build-arm64
ARCH ?= arm64
CROSS ?= aarch64-linux-gnu-
ccflags-y := -Wall -Werror -g

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS) modules

deploy: all
	scp -P 2222 sbpipe.ko student@localhost:~/

clean: 
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS) clean

