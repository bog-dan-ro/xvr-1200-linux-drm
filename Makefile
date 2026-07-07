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

# --- M6 DRM/KMS module (wildcat_kms.ko) --------------------------------------
# NOTE: needs the DRM-enabled kernel (boot image #4). Deploy it ONCE first:
#   make image BLADE=root@<ip>   # then reboot the blade into it
kms-deploy: all
	ssh $(SSH_OPTS) $(BLADE) 'mkdir -p /root/wildcat'
	scp $(SSH_OPTS) wildcat_kms.ko $(BLADE):/root/wildcat/

kms-load: kms-deploy
	ssh $(SSH_OPTS) $(BLADE) 'rmmod wildcat 2>/dev/null; rmmod wildcat_kms 2>/dev/null; \
		insmod /root/wildcat/wildcat_kms.ko && sleep 1 && \
		dmesg | tail -40 && echo "--- /dev/dri ---" && ls -l /dev/dri/ 2>&1'

kms-unload:
	ssh $(SSH_OPTS) $(BLADE) 'rmmod wildcat_kms && dmesg | tail -5'

# Deploy the DRM-enabled kernel image (#4). One-time; reboot the blade after.
image:
	scp $(SSH_OPTS) $(KDIR)/arch/sparc/boot/image $(BLADE):/boot/vmlinux-6.12.95-blade

.PHONY: all clean deploy load unload kms-deploy kms-load kms-unload image
endif
