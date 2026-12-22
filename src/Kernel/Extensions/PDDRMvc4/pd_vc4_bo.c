// pd_vc4_bo.c - buffer objects: one contiguous write-combined run each (the V3D has no MMU), a cache of freed ones,
// and the /dev/dri mmap
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT

#include <linux/fs.h>
#include <linux/err.h>
#include <drm/drm_vma_manager.h>

#include "pd_vc4.h"
#include "pd_fbsd_os.h"
#include "../../fbsdkpi/pd_dri_cdev.h"

extern int (*pd_drm_mmap_pages)(struct linux_file *filp, off_t offset, size_t size, int prot,
    uint32_t *pages, unsigned int *wimg, void (**release)(void *), void **release_arg);

// freed buffers kept for reuse: contiguous memory is slow to get and fragments
#define CACHE_MAX_BYTES		(48 * 1024 * 1024)
#define CACHE_MAX_BO		(12 * 1024 * 1024)

static void
bo_destroy(struct drm_vc4_bo *bo, size_t size)
{
	pdos_free_contig(bo->base.vaddr, size);
	kfree(bo);
}

static void
bo_cache_drop_oldest(struct pd_vc4_dev *v)
{
	struct drm_vc4_bo *bo = list_first_entry(&v->bo_cache, struct drm_vc4_bo, unref_head);

	list_del(&bo->unref_head);
	v->bo_cache_bytes -= bo->base.base.size;
	bo_destroy(bo, bo->base.base.size);
}

static void
bo_free(struct drm_gem_object *obj)
{
	struct pd_vc4_dev *v = to_pd_vc4(obj->dev);
	struct drm_vc4_bo *bo = to_vc4_bo(obj);
	size_t size = obj->size;

	if (bo->validated_shader != NULL) {
		kfree(bo->validated_shader->texture_samples);
		kfree(bo->validated_shader->uniform_addr_offsets);
		kfree(bo->validated_shader);
		bo->validated_shader = NULL;
	}
	drm_gem_free_mmap_offset(obj);
	drm_gem_object_release(obj);

	if (size > CACHE_MAX_BO) {
		bo_destroy(bo, size);
		return;
	}
	mutex_lock(&v->bo_lock);
	list_add_tail(&bo->unref_head, &v->bo_cache);
	v->bo_cache_bytes += size;
	while (v->bo_cache_bytes > CACHE_MAX_BYTES)
		bo_cache_drop_oldest(v);
	mutex_unlock(&v->bo_lock);
}

static const struct drm_gem_object_funcs pd_vc4_bo_funcs = {
	.free = bo_free,
};

static struct drm_vc4_bo *
bo_cache_take(struct pd_vc4_dev *v, size_t size)
{
	struct drm_vc4_bo *bo;

	mutex_lock(&v->bo_lock);
	list_for_each_entry(bo, &v->bo_cache, unref_head) {
		if (bo->base.base.size == size) {
			list_del(&bo->unref_head);
			v->bo_cache_bytes -= size;
			mutex_unlock(&v->bo_lock);
			return bo;
		}
	}
	mutex_unlock(&v->bo_lock);
	return NULL;
}

// a zeroed buffer holding one reference
struct drm_vc4_bo *
pd_vc4_bo_new(struct pd_vc4_dev *v, size_t size, bool mappable)
{
	struct drm_vc4_bo *bo;
	uint64_t phys = 0;
	void *vaddr;
	u32 paddr;

	if (size == 0 || size > 128 * 1024 * 1024)
		return ERR_PTR(-EINVAL);
	size = PAGE_ALIGN(size);

	bo = bo_cache_take(v, size);
	if (bo != NULL) {
		// whoever had it before may be another process
		vaddr = bo->base.vaddr;
		paddr = bo->base.paddr;
		memset(vaddr, 0, size);
		memset(bo, 0, sizeof(*bo));
	} else {
		bo = kzalloc(sizeof(*bo), GFP_KERNEL);
		if (bo == NULL)
			return ERR_PTR(-ENOMEM);
		vaddr = pdos_malloc_contig_wc(size, PAGE_SIZE, PD_VC4_MAXADDR, &phys);
		if (vaddr == NULL) {
			mutex_lock(&v->bo_lock);
			while (!list_empty(&v->bo_cache))
				bo_cache_drop_oldest(v);
			mutex_unlock(&v->bo_lock);
			vaddr = pdos_malloc_contig_wc(size, PAGE_SIZE, PD_VC4_MAXADDR, &phys);
		}
		if (vaddr == NULL) {
			kfree(bo);
			dev_warn(&v->pdev->dev, "no %zu contiguous bytes for a buffer\n", size);
			return ERR_PTR(-ENOMEM);
		}
		paddr = (u32)phys | PD_VC4_BUS_UNCACHED;
	}

	bo->base.vaddr = vaddr;
	bo->base.paddr = paddr;
	bo->mappable = mappable;
	INIT_LIST_HEAD(&bo->unref_head);
	bo->base.base.funcs = &pd_vc4_bo_funcs;
	drm_gem_private_object_init(&v->drm, &bo->base.base, size);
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
	struct drm_vc4_bo *bo = pd_vc4_bo_new(to_pd_vc4(dev), size, false);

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
	*wimg = PD_DRI_WIMG_WCOMB;
	*release = mmap_release;
	*release_arg = obj;
	return 0;
}

void
pd_vc4_mmap_register(void)
{
	pd_drm_mmap_pages = pd_vc4_mmap_pages;
}
