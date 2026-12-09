# kbuild: insmod this shim first, then the translated driver
obj-m += awnt.o
awnt-objs := ntk.o ntk_ms.o
.PHONY: all clean
all:
	$(MAKE) -C /lib/modules/$$(uname -r)/build M=$$PWD modules
clean:
	$(MAKE) -C /lib/modules/$$(uname -r)/build M=$$PWD clean
