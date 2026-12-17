obj-m += sbpipe.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

ifeq ($(BUG_NO_LOCK),1)
ccflags-y += -DSBPIPE_BUG_NO_LOCK
endif

.PHONY: all clean load unload test

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	$(MAKE) -C tests clean

load:
	sudo insmod ./sbpipe.ko $(if $(CAPACITY),capacity=$(CAPACITY),)
	sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

unload:
	sudo rmmod sbpipe

test:
	sudo ./run_tests.sh
