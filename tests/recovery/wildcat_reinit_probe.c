// SPDX-License-Identifier: GPL-2.0
/*
 * Quiescent XVR-1200 reinitialization experiment. Not a production reset API.
 * /solaris9/jfb: ProgramClocks3@00116d4c, Init3@00118fdc,
 * SetupPLL@001166a8, CGWriteSubsystemRoutingRegister@001163c0.
 * Load with both card functions unbound to capture healthy DDR/memory state.
 * Write 1 to parameters/trigger, with both functions unbound, to reinitialize.
 * Only the measured Blade 1044 header and single-pipe topology are accepted.
 */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>

#include "../../wildcat_reinit.h"

static struct pci_dev *card, *fn1;
static void __iomem *bar;
static DEFINE_MUTEX(probe_lock);
static struct wc_reinit_state state;
static bool ready;
static unsigned int attempts;

static void marker(u8 value)
{
	u32 old;

	if (pci_read_config_dword(card, PCI_INTERRUPT_LINE, &old) ||
	    pci_write_config_dword(card, PCI_INTERRUPT_LINE,
				   (old & ~0xffU) | value))
		state.error = -EIO;
}

static int trigger_set(const char *value, const struct kernel_param *kp)
{
	bool run;
	int ret;

	ret = kstrtobool(value, &run);
	if (ret || !run)
		return ret;
	mutex_lock(&probe_lock);
	if (!ready || card->driver || fn1->driver) {
		ret = -EBUSY;
		goto out;
	}
	state.error = 0;
	pr_warn("Wildcat reinit: attempt %u, destructive vendor initialization\n",
		++attempts);
	pci_clear_master(card);
	pci_clear_master(fn1);
	marker(0x5b);
	ret = wc_reinit_clocks(&state);
	if (!ret)
		ret = wc_reinit_startup(&state);
	if (!ret) {
		marker(0);
		ret = state.error;
	}
	pr_info("Wildcat reinit: attempt %u result %d; firmware/DMA still need validation\n",
		attempts, ret);
out:
	mutex_unlock(&probe_lock);
	return ret;
}

static const struct kernel_param_ops trigger_ops = {
	.set = trigger_set,
};
module_param_cb(trigger, &trigger_ops, NULL, 0200);
MODULE_PARM_DESC(trigger, "Write 1 after both GPU functions are unbound; replay destructive vendor initialization");

static int __init wildcat_reinit_probe_init(void)
{
	int ret = -ENODEV;

	card = pci_get_domain_bus_and_slot(3, 0, PCI_DEVFN(2, 0));
	fn1 = pci_get_domain_bus_and_slot(3, 0, PCI_DEVFN(2, 1));
	if (!card || !fn1 || card->vendor != 0x3d3d || card->device != 0x07a2 ||
	    card->subsystem_vendor != 0x3d3d || card->subsystem_device != 0x1044 ||
	    fn1->vendor != card->vendor || fn1->device != card->device)
		goto fail;
	ret = -EBUSY;
	if (card->driver || fn1->driver)
		goto fail;
	bar = pci_iomap(card, 1, 0);
	ret = -ENOMEM;
	if (!bar)
		goto fail;
	state.pdev = card;
	state.regs = bar;
	ret = wc_reinit_snapshot(&state);
	if (ret)
		goto fail;
	ready = true;
	pr_info("Wildcat reinit: healthy snapshot ready; no reset performed\n");
	return 0;
fail:
	if (bar)
		pci_iounmap(card, bar);
	bar = NULL;
	pci_dev_put(fn1);
	pci_dev_put(card);
	return ret;
}

static void __exit wildcat_reinit_probe_exit(void)
{
	ready = false;
	pci_iounmap(card, bar);
	pci_dev_put(fn1);
	pci_dev_put(card);
}

module_init(wildcat_reinit_probe_init);
module_exit(wildcat_reinit_probe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Quiescent guarded Solaris XVR-1200 initialization experiment");
