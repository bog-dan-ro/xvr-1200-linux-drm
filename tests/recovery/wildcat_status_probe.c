// SPDX-License-Identifier: GPL-2.0
/* Lab-only first reads. No range, writes, FIFO pop or unguarded MMIO. Run
 * with nofbdev=1 and all graphics/MISR clients stopped, after sync. */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>

static int __init wildcat_status_probe_init(void)
{
	static const u32 offsets[] = { 0x4020, 0x4420, 0x8174, 0x8178, 0x817c };
	struct pci_dev *pdev;
	void __iomem *bar;
	u32 control, next, command, mark, value[2][ARRAY_SIZE(offsets)];
	unsigned int pass, i;
	int ret;

	pdev = pci_get_domain_bus_and_slot(3, 0, PCI_DEVFN(2, 0));
	if (!pdev || pdev->vendor != 0x3d3d || pdev->device != 0x07a2) {
		pci_dev_put(pdev);
		return -ENODEV;
	}
	ret = pci_read_config_dword(pdev, PCI_COMMAND, &command);
	ret |= pci_read_config_dword(pdev, PCI_INTERRUPT_LINE, &mark);
	if (ret || (command & 6) != 6 || (mark & 0xff) != 0x5a) {
		ret = -EBUSY;
		goto put;
	}
	bar = pci_iomap(pdev, 1, 0);
	if (!bar) {
		ret = -ENOMEM;
		goto put;
	}
	ret = sparc64_readl_guarded(bar + 0x3040, &control);
	if (!ret)
		ret = sparc64_readl_guarded(bar + 0x3048, &next);
	if (ret || (control & 4) || next) {
		ret = ret ?: -EBUSY;
		goto unmap;
	}
	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < ARRAY_SIZE(offsets); i++) {
			pr_info("wildcat status: pass %u about to read BAR1+%04x\n",
				pass, offsets[i]);
			ret = sparc64_readl_guarded(bar + offsets[i], &value[pass][i]);
			if (ret) {
				pr_err("wildcat status: guarded read %04x failed %d; stopped\n",
				       offsets[i], ret);
				goto unmap;
			}
			pr_info("wildcat status: pass %u BAR1+%04x = %08x\n",
				pass, offsets[i], value[pass][i]);
		}
	}
	for (i = 0; i < ARRAY_SIZE(offsets); i++)
		pr_info("wildcat status: %04x %08x/%08x %s\n", offsets[i],
			value[0][i], value[1][i],
			value[0][i] == value[1][i] ? "stable" : "LIVE: not saved state");
unmap:
	pci_iounmap(pdev, bar);
put:
	pci_dev_put(pdev);
	return ret;
}

static void __exit wildcat_status_probe_exit(void) { }
module_init(wildcat_status_probe_init);
module_exit(wildcat_status_probe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Guarded first reads of five vendor status registers");
