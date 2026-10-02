// SPDX-License-Identifier: GPL-2.0
/* Read BAR1 Cougar status through the sparc64 PCI poke window. */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/pci.h>

static int __init wildcat_guarded_bar_probe_init(void)
{
	static const unsigned int offsets[] = {
		0x3000, 0x3040, 0x3044, 0x3048, 0x3050, 0x8044,
	};
	struct pci_dev *pdev;
	void __iomem *bar;
	u32 status = 0;
	unsigned int i;
	int ret;

	pdev = pci_get_domain_bus_and_slot(3, 0, PCI_DEVFN(2, 0));
	if (!pdev || pdev->vendor != 0x3d3d || pdev->device != 0x07a2) {
		pci_dev_put(pdev);
		return -ENODEV;
	}
	bar = pci_iomap(pdev, 1, 0);
	if (!bar) {
		pci_dev_put(pdev);
		return -ENOMEM;
	}
	for (i = 0; i < ARRAY_SIZE(offsets); i++) {
		status = 0;
		ret = sparc64_readl_guarded((u8 __iomem *)bar + offsets[i],
					   &status);
		pr_info("Wildcat guarded BAR probe: BAR1+0x%04x ret=%d value=%08x\n",
			offsets[i], ret, status);
		if (ret)
			break;
	}
	pci_iounmap(pdev, bar);
	pci_dev_put(pdev);
	return 0;
}

static void __exit wildcat_guarded_bar_probe_exit(void)
{
}

module_init(wildcat_guarded_bar_probe_init);
module_exit(wildcat_guarded_bar_probe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Guarded Cougar status read after PCI recovery experiments");
