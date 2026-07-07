# Out-of-tree build for the wildcat bring-up driver.
#
# Cross-compiled on dragon against the same tree the blade runs
# (6.12.95-blade). Deploy copies the module to /root/wildcat/ on the
# blade — NEVER into /lib/modules, so it can only be loaded manually.

ifneq ($(KERNELRELEASE),)
# wildcat.ko    = M0-M5 fbdev bring-up/reference driver (8bpp, deferred-io)
# wildcat_kms.ko = M6 DRM/KMS driver (needs CONFIG_DRM* in the kernel)
# Both match the same PCI ID; load only ONE at a time.
obj-m := wildcat.o wildcat_kms.o
wildcat-y := wildcat_drv.o
else

KDIR          ?= $(HOME)/work/blade/wildcat/xvr-1200/build-sparc64
ARCH          ?= sparc
CROSS_COMPILE ?= sparc64-linux-gnu-
BLADE         ?= root@192.168.0.195
SSH_OPTS      ?= -i $(HOME)/.ssh/claude_netblade -o IdentitiesOnly=yes -o PKCS11Provider=none -o BatchMode=yes

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) clean

deploy: all
	ssh $(SSH_OPTS) $(BLADE) 'mkdir -p /root/wildcat'
	scp $(SSH_OPTS) wildcat.ko $(BLADE):/root/wildcat/

# load/unload helpers for the dev loop
load: deploy
	ssh $(SSH_OPTS) $(BLADE) 'insmod /root/wildcat/wildcat.ko && dmesg | tail -40'

unload:
	ssh $(SSH_OPTS) $(BLADE) 'rmmod wildcat && dmesg | tail -5'

.PHONY: all clean deploy load unload
endif
