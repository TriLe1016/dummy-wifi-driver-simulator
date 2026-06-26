obj-m := dummywifi.o

# Kernel build directory
KDIR := /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

# cfg80211 is a kernel built-in or module; no extra CFLAGS needed.
# If your kernel has CONFIG_CFG80211=m, load it before insmod dummywifi.ko:
#   sudo modprobe cfg80211

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

# Quick helpers (run with: make load / make unload / make test)
load:
	sudo modprobe cfg80211 2>/dev/null || true
	sudo insmod dummywifi.ko
	@echo "--- dmesg tail ---"
	dmesg | tail -20

unload:
	sudo rmmod dummywifi
	@echo "--- dmesg tail ---"
	dmesg | tail -10

test:
	ip link show dummywifi0
	sudo ip link set dummywifi0 up
	ip -s link show dummywifi0
	ping -c 4 -I dummywifi0 192.168.0.1 || true
	ip -s link show dummywifi0
