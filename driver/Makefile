obj-m += sbpipe.o sbpipe_buggy.o

KDIR ?= /root/linux-5.15.163
PWD := $(shell pwd)

all:
	make -C $(KDIR) M=$(PWD) modules

clean:
	make -C $(KDIR) M=$(PWD) clean
