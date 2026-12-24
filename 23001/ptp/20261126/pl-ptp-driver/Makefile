obj-m += pl_ptp.o

KDIR ?= $(CURDIR)/../../../linux-4.14.55-fmsh
PWD  := $(CURDIR)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean