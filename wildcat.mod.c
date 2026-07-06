#include <linux/module.h>
#include <linux/export-internal.h>
#include <linux/compiler.h>

MODULE_INFO(name, KBUILD_MODNAME);

__visible struct module __this_module
__section(".gnu.linkonce.this_module") = {
	.name = KBUILD_MODNAME,
	.init = init_module,
#ifdef CONFIG_MODULE_UNLOAD
	.exit = cleanup_module,
#endif
	.arch = MODULE_ARCH_INIT,
};



static const struct modversion_info ____versions[]
__used __section("__versions") = {
	{ 0x47c7f106, "unregister_framebuffer" },
	{ 0x492e238e, "cfb_copyarea" },
	{ 0x5e2b820, "__pci_register_driver" },
	{ 0x8b3f114b, "framebuffer_alloc" },
	{ 0x7ff12d57, "_raw_spin_lock_irqsave" },
	{ 0xc156d37f, "pci_unregister_driver" },
	{ 0xc736ae8b, "_dev_info" },
	{ 0x98b71c6, "fb_dealloc_cmap" },
	{ 0x476b165a, "sized_strscpy" },
	{ 0xe736f464, "_dev_err" },
	{ 0xa39b4cf2, "udelay" },
	{ 0x32378965, "register_framebuffer" },
	{ 0x5b071c46, "fb_io_read" },
	{ 0x7a890c8, "fb_alloc_cmap" },
	{ 0x779f7feb, "_raw_spin_unlock_irqrestore" },
	{ 0xa90450ab, "cfb_imageblit" },
	{ 0x4476bef1, "fb_io_write" },
	{ 0x1df2b6c5, "cfb_fillrect" },
	{ 0x2a6344eb, "pcim_iomap" },
	{ 0xf91d6f87, "framebuffer_release" },
	{ 0x7b052cdc, "fb_io_mmap" },
	{ 0x675f305e, "param_ops_int" },
	{ 0xd48bd3e, "pcim_enable_device" },
	{ 0x570a86c4, "module_layout" },
};

MODULE_INFO(depends, "");


MODULE_INFO(srcversion, "2E2E0102165640B4A15AE28");
