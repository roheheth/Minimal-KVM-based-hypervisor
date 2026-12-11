CC      = gcc
CFLAGS  = -O2 -Wall -Wextra

.PHONY: all clean initramfs

all: hypervisor boot_kernel

hypervisor: hypervisor.c
	$(CC) $(CFLAGS) -o $@ $<

boot_kernel: boot_kernel.c
	$(CC) $(CFLAGS) -o $@ $< -lpthread

initramfs:
	sudo ./build_initramfs.sh

clean:
	rm -f hypervisor boot_kernel *.o
