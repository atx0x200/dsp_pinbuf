obj-m := dsp_pinbuf.o

# Some kernels (e.g. Ubuntu 6.8.0-1089+ qcom) moved driver_override from
# struct platform_device into struct device and added the inline
# device_set_driver_override(). LINUX_VERSION_CODE can't tell them apart,
# so probe the headers we are building against.
ccflags-y += $(shell grep -qs 'device_set_driver_override' \
		$(srctree)/include/linux/device.h && \
		echo -DHAVE_DEVICE_SET_DRIVER_OVERRIDE)

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

in:
	sudo insmod dsp_pinbuf.ko contig=1

out:
	sudo rmmod dsp_pinbuf
