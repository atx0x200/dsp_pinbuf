obj-m := dsp_pinbuf.o

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

in:
	sudo insmod dsp_pinbuf.ko contig=1

out:
	sudo rmmod dsp_pinbuf
