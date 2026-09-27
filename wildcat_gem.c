// SPDX-License-Identifier: GPL-2.0
#include "wildcat_kms.h"

#ifdef CONFIG_SPARC64
#include <asm/spitfire.h>
#endif

struct wc_gem_object {
	struct drm_gem_shmem_object shmem;
	/* Read-only to the display code; owns one shmem page pin. */
	void *scanout_read_map;
	/* Serializes map creation while the public shmem pin takes the resv lock. */
	struct mutex scanout_read_lock;
	/*
	 * ABI 1.60.  The render target this object NAMES, or zero.  The object's
	 * own pages carry nothing in that case: the pixels stay in VRAM and a
	 * consumer reaches them with DRM_IOCTL_WILDCAT_TEXCOPY, so what crosses
	 * the process boundary is a reference rather than memory.  Read and
	 * written under render_target_mutex.
	 */
	u32 rt_cookie;
	/*
	 * ABI 1.66.  The texture holding this buffer's pixels, or NULL.  Read and
	 * written under wildcat_device::snapshot_lock; the texture points back.
	 */
	struct wc_tex_alloc *snapshot;
};

static struct wc_gem_object *to_wc_gem(struct drm_gem_object *obj)
{
	return container_of(to_drm_gem_shmem_obj(obj), struct wc_gem_object, shmem);
}

static void wc_gem_free(struct drm_gem_object *obj)
{
	struct wc_gem_object *gem = to_wc_gem(obj);

	wc_snapshot_gem_free(to_wildcat(obj->dev), obj);

	if (gem->scanout_read_map) {
		vunmap(gem->scanout_read_map);
		drm_gem_shmem_unpin(&gem->shmem);
	}
	mutex_destroy(&gem->scanout_read_lock);
	drm_gem_shmem_free(&gem->shmem);
}

static const struct drm_gem_object_funcs wc_gem_funcs = {
	.free = wc_gem_free,
	.print_info = drm_gem_shmem_object_print_info,
	.pin = drm_gem_shmem_object_pin,
	.unpin = drm_gem_shmem_object_unpin,
	.get_sg_table = drm_gem_shmem_object_get_sg_table,
	.vmap = drm_gem_shmem_object_vmap,
	.vunmap = drm_gem_shmem_object_vunmap,
	.mmap = drm_gem_shmem_object_mmap,
	.vm_ops = &drm_gem_shmem_vm_ops,
};

struct drm_gem_object *wc_gem_create_object(struct drm_device *dev, size_t size)
{
	struct wc_gem_object *gem;

	/* The shmem helper initializes the GEM object and its mmap offset. */
	gem = kzalloc(sizeof(*gem), GFP_KERNEL);
	if (!gem)
		return ERR_PTR(-ENOMEM);
	mutex_init(&gem->scanout_read_lock);
	gem->shmem.base.funcs = &wc_gem_funcs;
	return &gem->shmem.base;
}

int wc_gem_create_ioctl(struct drm_device *dev, void *data,
			struct drm_file *file)
{
	struct drm_wildcat_gem_create *args = data;
	struct drm_gem_shmem_object *shmem;
	size_t size;
	int ret;

	if (!args->size || args->size > DRM_WILDCAT_RENDER_GEM_MAX_BYTES ||
	    args->flags || args->handle)
		return -EINVAL;
	size = PAGE_ALIGN((size_t)args->size);
	if (!size || size > DRM_WILDCAT_RENDER_GEM_MAX_BYTES)
		return -EINVAL;

	shmem = drm_gem_shmem_create(dev, size);
	if (IS_ERR(shmem))
		return PTR_ERR(shmem);
	ret = drm_gem_handle_create(file, &shmem->base, &args->handle);
	/* The file handle owns the surviving reference on success. */
	drm_gem_object_put(&shmem->base);
	if (ret)
		return ret;
	args->size = size;
	return 0;
}

int wc_gem_mmap_offset_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file)
{
	struct drm_wildcat_gem_mmap_offset *args = data;
	struct drm_gem_object *obj;
	int ret;

	(void)dev;
	if (args->flags || args->offset)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;
	if (obj->size > DRM_WILDCAT_RENDER_GEM_MAX_BYTES) {
		ret = -E2BIG;
		goto out;
	}
	ret = drm_gem_create_mmap_offset(obj);
	if (!ret)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);
out:
	drm_gem_object_put(obj);
	return ret;
}

/*
 * sun4u's virtually indexed D-cache does not keep different-colour aliases
 * coherent. X writes a cached userspace mapping; drm_gem_shmem_vmap() can
 * choose the opposite colour, so small scanout uploads read old cursor/glyph
 * pixels. Both CPU and DMA upload faithfully reproduce those stale reads.
 *
 * Give scanout readers a separate mapping with CV clear, keeping CP set:
 * reads use the coherent physical cache instead of stale virtual aliases.
 * Userspace rendering and ordinary kernel GEM mappings stay cached. This
 * mapping is never used for writes, and is reused for the object's lifetime
 * rather than allocating a vmap for every damage update. Its own page pin
 * keeps the backing stable after an atomic state's ordinary vmap is released.
 *
 * NULL means use the standard mapping (other architectures, or an imported
 * dma-buf whose mapping/cache policy belongs to its exporter).
 */
const void *wc_gem_scanout_read_map(struct drm_gem_object *obj)
{
#ifdef CONFIG_SPARC64
	struct wc_gem_object *gem = to_wc_gem(obj);
	struct drm_gem_shmem_object *shmem = &gem->shmem;
	pgprot_t prot;
	void *map;
	int ret;

	if (tlb_type == hypervisor || obj->import_attach)
		return NULL;
	mutex_lock(&gem->scanout_read_lock);
	map = gem->scanout_read_map;
	if (map)
		goto out;
	ret = drm_gem_shmem_pin(shmem);
	if (ret) {
		map = ERR_PTR(ret);
		goto out;
	}
	prot = __pgprot(pgprot_val(PAGE_KERNEL) & ~_PAGE_CV_4U);
	map = vmap(shmem->pages, obj->size >> PAGE_SHIFT, VM_MAP, prot);
	if (!map) {
		drm_gem_shmem_unpin(shmem);
		map = ERR_PTR(-ENOMEM);
		goto out;
	}
	gem->scanout_read_map = map;
out:
	mutex_unlock(&gem->scanout_read_lock);
	return map;
#else
	return NULL;
#endif
}

/*
 * The render target a GEM object names, or zero.  Caller holds
 * render_target_mutex; the cookie is validated against the live target list by
 * the caller, so a destroyed target simply stops resolving.
 */
u32 wc_gem_render_target_cookie(struct drm_gem_object *obj)
{
	return obj ? to_wc_gem(obj)->rt_cookie : 0;
}

void wc_gem_set_render_target_cookie(struct drm_gem_object *obj, u32 cookie)
{
	if (obj)
		to_wc_gem(obj)->rt_cookie = cookie;
}

/* The snapshot texture of a buffer (ABI 1.66).  Caller holds snapshot_lock. */
struct wc_tex_alloc *wc_gem_snapshot(struct drm_gem_object *obj)
{
	return obj && obj->funcs == &wc_gem_funcs ? to_wc_gem(obj)->snapshot :
						    NULL;
}

void wc_gem_set_snapshot(struct drm_gem_object *obj, struct wc_tex_alloc *al)
{
	if (obj && obj->funcs == &wc_gem_funcs)
		to_wc_gem(obj)->snapshot = al;
}
