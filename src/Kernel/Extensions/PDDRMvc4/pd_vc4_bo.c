// pd_vc4_bo.c - buffer objects: contiguous runs (the V3D has no MMU) out of a write-combined region reserved at
// attach, and the /dev/dri mmap
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT

#include <linux/fs.h>
#include <linux/err.h>
#include <drm/drm_vma_manager.h>

#include "pd_vc4.h"
#include "pd_fbsd_os.h"
#include "../../fbsdkpi/pd_dri_cdev.h"

extern int (*pd_drm_mmap_pages)(struct linux_file *filp, off_t offset, size_t size, int prot,
    uint32_t *pages, unsigned int *wimg, void (**release)(void *), void **release_arg);

// Every buffer comes out of one contiguous region taken while the driver attaches: an hour, or a minute, into a
// session xnu has no run of a screenful of free pages left to give.
// 128 MB was full with a 1080p desktop: the compositor keeps a screenful of texture for each of up to twelve
// pictures, and was then refused
static const unsigned int pool_mb[] = { 192, 160, 128, 96, 64, 48 };

int
pd_vc4_pool_init(struct pd_vc4_dev *v)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(pool_mb); i++) {
		size_t size = (size_t)pool_mb[i] << 20;
		uint64_t phys = 0;

		v->pool = pdos_malloc_contig_wc(size, PAGE_SIZE, PD_VC4_MAXADDR, &phys);
		if (v->pool == NULL)
			continue;
		pd_vc4_dcache_flush(v->pool, size);
		v->pool_bus = (u32)phys | PD_VC4_BUS_UNCACHED;
		v->pool_pages = size >> PAGE_SHIFT;
		v->pool_map = kcalloc(BITS_TO_LONGS(v->pool_pages), sizeof(long), GFP_KERNEL);
		if (v->pool_map == NULL)
			return -ENOMEM;
		dev_info(&v->pdev->dev, "vc4: %u MB of buffer memory at bus 0x%08x\n", pool_mb[i], v->pool_bus);
		return 0;
	}
	dev_err(&v->pdev->dev, "vc4: no contiguous memory for buffers\n");
	return -ENOMEM;
}

// first fit, the caller holds bo_lock. Returns pool_pages when nothing fits
static unsigned long
pool_take(struct pd_vc4_dev *v, unsigned long npages)
{
	unsigned long start = 0;

	for (;;) {
		unsigned long end, used;

		start = find_next_zero_bit(v->pool_map, v->pool_pages, start);
		end = start + npages;
		if (end > v->pool_pages)
			return v->pool_pages;
		used = find_next_bit(v->pool_map, end, start);
		if (used >= end)
			break;
		start = used + 1;
	}
	for (unsigned long i = start; i < start + npages; i++)
		__set_bit(i, v->pool_map);
	return start;
}

static void
bo_free(struct drm_gem_object *obj)
{
	struct pd_vc4_dev *v = to_pd_vc4(obj->dev);
	struct drm_vc4_bo *bo = to_vc4_bo(obj);
	unsigned long first = ((char *)bo->base.vaddr - (char *)v->pool) >> PAGE_SHIFT;
	unsigned long npages = obj->size >> PAGE_SHIFT;

	if (bo->validated_shader != NULL) {
		kfree(bo->validated_shader->texture_samples);
		kfree(bo->validated_shader->uniform_addr_offsets);
		kfree(bo->validated_shader);
	}
	if (bo->screen) {
		drm_gem_object_release(obj);
		kfree(bo);
		return;
	}
	// nothing of this buffer may be written back into the next one to use the memory
	if (bo->mappable)
		pd_vc4_dcache_flush(bo->base.vaddr, obj->size);
	drm_gem_free_mmap_offset(obj);
	drm_gem_object_release(obj);

	mutex_lock(&v->bo_lock);
	for (unsigned long i = first; i < first + npages; i++)
		__clear_bit(i, v->pool_map);
	mutex_unlock(&v->bo_lock);
	kfree(bo);
}

static const struct drm_gem_object_funcs pd_vc4_bo_funcs = {
	.free = bo_free,
};

// a buffer holding one reference. One that user space can reach, or a shader, comes zeroed; the job's own lists
// and tile memory are written by the driver or the V3D before they are read
struct drm_vc4_bo *
pd_vc4_bo_new(struct pd_vc4_dev *v, size_t size, bool mappable, bool zero)
{
	struct drm_vc4_bo *bo;
	unsigned long first;

	if (size == 0 || size > 128 * 1024 * 1024)
		return ERR_PTR(-EINVAL);
	size = PAGE_ALIGN(size);

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (bo == NULL)
		return ERR_PTR(-ENOMEM);
	mutex_lock(&v->bo_lock);
	first = pool_take(v, size >> PAGE_SHIFT);
	mutex_unlock(&v->bo_lock);
	if (first == v->pool_pages) {
		kfree(bo);
		dev_warn_ratelimited(&v->pdev->dev, "vc4: buffer memory is full, no room for %zu bytes\n", size);
		return ERR_PTR(-ENOMEM);
	}

	bo->base.vaddr = (char *)v->pool + (first << PAGE_SHIFT);
	bo->base.paddr = v->pool_bus + (first << PAGE_SHIFT);
	bo->mappable = mappable;
	if (zero) {
		memset(bo->base.vaddr, 0, size);
		pd_vc4_dcache_flush(bo->base.vaddr, size);
	}
	INIT_LIST_HEAD(&bo->unref_head);
	bo->base.base.funcs = &pd_vc4_bo_funcs;
	drm_gem_private_object_init(&v->drm, &bo->base.base, size);
	return bo;
}

// the firmware's framebuffer as a buffer the V3D can store into. It is VideoCore memory the CPU only writes
// through, so it needs no cache maintenance, and it cannot be mapped through this device.
struct drm_vc4_bo *
pd_vc4_bo_screen(struct pd_vc4_dev *v, u64 phys, size_t size)
{
	struct drm_vc4_bo *bo;

	if ((phys & 15) != 0 || size == 0 || phys + size > 0x40000000ull)
		return ERR_PTR(-EINVAL);
	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (bo == NULL)
		return ERR_PTR(-ENOMEM);
	bo->base.paddr = (u32)phys | PD_VC4_BUS_UNCACHED;
	bo->screen = true;
	INIT_LIST_HEAD(&bo->unref_head);
	bo->base.base.funcs = &pd_vc4_bo_funcs;
	drm_gem_private_object_init(&v->drm, &bo->base.base, PAGE_ALIGN(size));
	return bo;
}

// shader buffers get no offset: user space must not be able to change code after it was checked
int
pd_vc4_bo_map_offset(struct drm_vc4_bo *bo)
{
	if (!bo->mappable)
		return -EINVAL;
	return drm_gem_create_mmap_offset(&bo->base.base);
}

struct drm_gem_cma_object *
drm_gem_cma_create(struct drm_device *dev, size_t size)
{
	struct drm_vc4_bo *bo = pd_vc4_bo_new(to_pd_vc4(dev), size, false, false);

	return IS_ERR(bo) ? NULL : &bo->base;
}

static void
mmap_release(void *arg)
{
	drm_gem_object_put(arg);
}

static int
pd_vc4_mmap_pages(struct linux_file *filp, off_t offset, size_t size, int prot,
    uint32_t *pages, unsigned int *wimg, void (**release)(void *), void **release_arg)
{
	struct drm_file *file = filp->private_data;
	struct drm_device *dev = file->minor->dev;
	unsigned long npages = size >> PAGE_SHIFT;
	struct drm_vma_offset_node *node;
	struct drm_gem_object *obj = NULL;
	u64 phys;

	drm_vma_offset_lock_lookup(dev->vma_offset_manager);
	node = drm_vma_offset_exact_lookup_locked(dev->vma_offset_manager, offset >> PAGE_SHIFT, npages);
	if (node != NULL) {
		obj = container_of(node, struct drm_gem_object, vma_node);
		if (!kref_get_unless_zero(&obj->refcount))
			obj = NULL;
	}
	drm_vma_offset_unlock_lookup(dev->vma_offset_manager);
	if (obj == NULL)
		return -EINVAL;
	if (!drm_vma_node_is_allowed(node, file) || !to_vc4_bo(obj)->mappable ||
	    npages > (obj->size >> PAGE_SHIFT)) {
		drm_gem_object_put(obj);
		return -EACCES;
	}

	phys = to_vc4_bo(obj)->base.paddr & ~PD_VC4_BUS_UNCACHED;
	for (unsigned long i = 0; i < npages; i++)
		pages[i] = (phys >> PAGE_SHIFT) + i;
	// cached: mesa reads finished frames back through this, and every job cleans and invalidates what it touches
	*wimg = PD_DRI_WIMG_DEFAULT;
	*release = mmap_release;
	*release_arg = obj;
	return 0;
}

void
pd_vc4_mmap_register(void)
{
	pd_drm_mmap_pages = pd_vc4_mmap_pages;
}
