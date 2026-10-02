// SPDX-License-Identifier: GPL-2.0
/* One-shot Sun Blade 2500 Tomatillo PCI RST# experiment. */
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>

#include <asm/upa.h>

#define WILDCAT_VENDOR	0x3d3d
#define WILDCAT_DEVICE	0x07a2
#define WILDCAT_SUBSYSTEM	0x1044
#define TOMATILLO_PBM_BASE	0x4000ff00000UL
#define TOMATILLO_PCI_CTRL	0x2000UL
#define TOMATILLO_PCI_RESET	BIT_ULL(8)
#define WILDCAT_MARK_WEDGED	0x5b

static bool trigger;
module_param(trigger, bool, 0400);
MODULE_PARM_DESC(trigger, "Assert Tomatillo PCI reset once (requires unbound card and 0x5b marker)");
static bool lab_bound;
module_param(lab_bound, bool, 0400);
MODULE_PARM_DESC(lab_bound, "LAB ONLY: permit the known Wildcat KMS function-0 driver during a quiescent nofbdev recovery experiment");

static int __init tomatillo_reset_probe_init(void)
{
	struct pci_dev *pdev, *fn1, *other;
	struct device_node *pbm;
	u64 base, size;
	u64 csr;
	u32 marker, after, version;
	int count = 0;
	int ret;

	pdev = pci_get_domain_bus_and_slot(3, 0, PCI_DEVFN(2, 0));
	fn1 = pci_get_domain_bus_and_slot(3, 0, PCI_DEVFN(2, 1));
	if (!pdev || !fn1) {
		ret = -ENODEV;
		goto out_pci;
	}
	if (pdev->vendor != WILDCAT_VENDOR ||
	    pdev->device != WILDCAT_DEVICE ||
	    pdev->subsystem_vendor != WILDCAT_VENDOR ||
	    pdev->subsystem_device != WILDCAT_SUBSYSTEM ||
	    fn1->vendor != WILDCAT_VENDOR ||
	    fn1->device != WILDCAT_DEVICE ||
	    fn1->subsystem_vendor != WILDCAT_VENDOR ||
	    fn1->subsystem_device != WILDCAT_SUBSYSTEM ||
	    pdev->bus != fn1->bus || pdev->bus->self) {
		ret = -ENODEV;
		goto out_pci;
	}
	list_for_each_entry(other, &pdev->bus->devices, bus_list)
		count++;
	if (count != 2) {
		pr_err("Tomatillo reset probe: root bus has %d devices, expected 2\n",
		       count);
		ret = -EBUSY;
		goto out_pci;
	}

	pbm = of_find_node_by_path("/pci@1f,700000");
	if (!pbm) {
		ret = -ENODEV;
		goto out_pci;
	}
	ret = of_property_read_u64_index(pbm, "reg", 0, &base);
	if (!ret)
		ret = of_property_read_u64_index(pbm, "reg", 1, &size);
	if (!ret)
		ret = of_property_read_u32(pbm, "version#", &version);
	if (ret || !of_device_is_compatible(pbm, "pci108e,a801") ||
	    base != TOMATILLO_PBM_BASE || size < TOMATILLO_PCI_CTRL + 8 ||
	    version != 4) {
		pr_err("Tomatillo reset probe: unexpected PBM properties\n");
		ret = -ENODEV;
		of_node_put(pbm);
		goto out_pci;
	}
	of_node_put(pbm);

	ret = pci_read_config_dword(pdev, PCI_INTERRUPT_LINE, &marker);
	if (ret)
		goto out_pci;
	csr = upa_readq(base + TOMATILLO_PCI_CTRL);
	pr_info("Tomatillo reset probe: CSR=%016llx marker=%02x trigger=%d\n",
		(unsigned long long)csr, marker & 0xff, trigger);
	if (!trigger) {
		ret = 0;
		goto out_pci;
	}
	if ((pdev->driver && (!lab_bound ||
	     strcmp(pdev->driver->name, "wildcat_kms"))) ||
	    fn1->driver || (marker & 0xff) != WILDCAT_MARK_WEDGED ||
	    (csr & TOMATILLO_PCI_RESET)) {
		pr_err("Tomatillo reset probe: driver bound, missing 0x5b marker, or reset already asserted\n");
		ret = -EBUSY;
		goto out_pci;
	}

	pr_warn("Tomatillo reset probe: asserting PCI control bit 8 for 10 ms\n");
	upa_writeq(csr | TOMATILLO_PCI_RESET, base + TOMATILLO_PCI_CTRL);
	mb();
	udelay(10000);
	upa_writeq(csr, base + TOMATILLO_PCI_CTRL);
	mb();
	csr = upa_readq(base + TOMATILLO_PCI_CTRL);
	ret = pci_read_config_dword(pdev, PCI_INTERRUPT_LINE, &after);
	if (!ret)
		pr_warn("Tomatillo reset probe: after CSR=%016llx marker=%02x\n",
			(unsigned long long)csr, after & 0xff);
out_pci:
	pci_dev_put(fn1);
	pci_dev_put(pdev);
	return ret;
}

static void __exit tomatillo_reset_probe_exit(void)
{
}

module_init(tomatillo_reset_probe_init);
module_exit(tomatillo_reset_probe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("One-shot Tomatillo PCI reset probe for Sun Blade 2500");
