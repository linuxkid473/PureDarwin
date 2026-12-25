// pd_vc4_bo.c - buffer objects: contiguous runs (the V3D has no MMU) out of a write-combined region reserved at
// attach, or of their own once that is full, and the /dev/dri mmap
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT

#include <linux/fs.h>
#include <linux/err.h>
#include <drm/drm_vma_manager.h>

#include "pd_vc4.h"
#include "pd_fbsd_os.h"
#include "../../../fbsdkpi/pd_dri_cdev.h"

extern int (*pd_drm_mmap_pages)(struct linux_file *filp, off_t offset, size_t size, int prot,
    uint64_t *pages, unsigned int *wimg, void (**release)(void *), void **release_arg);

// A region taken while the driver attaches, when memory is still in one piece: minutes later wired pages lie all over
// it, and a 2 MB run could not be had with 330 MB free. What does not fit is allocated on its own and given back when
// freed, up to PD_VC4_MEM_CAP in all. Mesa does not survive a refusal.
static const unsigned int pool_mb[] = { 128, 96, 64, 32, 16 };

int
pd_vc4_pool_init(struct pd_vc4_dev *v)
{
	int want = pdos_bootarg_int("pdvc4_mb", PD_VC4_POOL_MB);

	if (want < 16 || want > 192)
		want = PD_VC4_POOL_MB;
	for (unsigned int i = 0; i <= ARRAY_SIZE(pool_mb); i++) {
		unsigned int mb = i == 0 ? want : pool_mb[i - 1];
		size_t size = (size_t)mb << 20;
		uint64_t phys = 0;

		if (i != 0 && mb >= want)
			continue;

		v->pool = pdos_malloc_contig_wc(size, PAGE_SIZE, PD_VC4_MAXADDR, &phys);
		if (v->pool == NULL)
			continue;
		pd_vc4_dcache_flush(v->pool, size);
		v->pool_bus = (u32)phys | PD_VC4_BUS_UNCACHED;
		v->pool_pages = size >> PAGE_SHIFT;
		v->pool_map = kcalloc(BITS_TO_LONGS(v->pool_pages), sizeof(long), GFP_KERNEL);
		if (v->pool_map == NULL)
			return -ENOMEM;
		dev_info(&v->pdev->dev, "vc4: %u MB of buffer memory at bus 0x%08x\n", mb, v->pool_bus);
		return 0;
	}
	dev_err(&v->pdev->dev, "vc4: no contiguous memory for buffers\n");
	return -ENOMEM;
}

// Room for `npages` between `first` and `last`: the first run they fit in, or for `best` the end of the smallest one,
// which keeps the long runs for big windows. The caller holds bo_lock. Returns pool_pages when nothing fits
static unsigned long
pool_take(struct pd_vc4_dev *v, unsigned long npages, unsigned long first, unsigned long last, bool best)
{
	unsigned long found = v->pool_pages, least = ~0ul;

	if (last > v->pool_pages)
		last = v->pool_pages;
	for (unsigned long start = first; start < last; ) {
		unsigned long end;

		start = find_next_zero_bit(v->pool_map, last, start);
		if (start >= last)
			break;
		end = find_next_bit(v->pool_map, last, start);
		if (end - start >= npages && end - start < least) {
			least = end - start;
			found = best ? end - npages : start;
			if (!best || least == npages)
				break;
		}
		start = end;
	}
	if (found != v->pool_pages)
		for (unsigned long i = found; i < found + npages; i++)
			__set_bit(i, v->pool_map);
	return found;
}

// the longest free run, for the log
static unsigned long
pool_longest(struct pd_vc4_dev *v)
{
	unsigned long longest = 0;

	for (unsigned long start = 0; start < v->pool_pages; ) {
		unsigned long end;

		start = find_next_zero_bit(v->pool_map, v->pool_pages, start);
		if (start >= v->pool_pages)
			break;
		end = find_next_bit(v->pool_map, v->pool_pages, start);
		longest = max(longest, end - start);
		start = end;
	}
	return longest;
}

// an allocation of its own for a buffer the pool does not hold, claimed against the cap first since it may take a
// while and runs unlocked
static int
bo_memory_own(struct pd_vc4_dev *v, struct drm_vc4_bo *bo, size_t size)
{
	uint64_t phys = 0;
	void *mem;

	mutex_lock(&v->bo_lock);
	if (((size_t)v->pool_pages << PAGE_SHIFT) + v->extra_bytes + size > PD_VC4_MEM_CAP) {
		mutex_unlock(&v->bo_lock);
		return -ENOMEM;
	}
	v->extra_bytes += size;
	mutex_unlock(&v->bo_lock);

	mem = pdos_malloc_contig_wc(size, PAGE_SIZE, PD_VC4_MAXADDR, &phys);
	if (mem == NULL) {
		mutex_lock(&v->bo_lock);
		v->extra_bytes -= size;
		mutex_unlock(&v->bo_lock);
		return -ENOMEM;
	}
	// the allocator zeroed through a cached view: none of that may be written back later
	pd_vc4_dcache_flush(mem, size);
	bo->base.vaddr = mem;
	bo->base.paddr = (u32)phys | PD_VC4_BUS_UNCACHED;
	bo->own = true;
	return 0;
}

// memory for a buffer of `size` bytes (whole pages): a run of the pool, or an allocation of its own. Big buffers that
// user space keeps (textures, windows) stay out of the start of the pool as long as there is any other memory: that is
// for what every job makes and drops, and allocating those each time cost the desktop a quarter of its drag speed
static int
bo_memory_get(struct pd_vc4_dev *v, struct drm_vc4_bo *bo, size_t size, bool kept)
{
	const bool big = kept && size >= PD_VC4_BIG_BYTES;
	const unsigned long npages = size >> PAGE_SHIFT;
	unsigned long first;

	mutex_lock(&v->bo_lock);
	if (big)
		first = pool_take(v, npages, PD_VC4_SMALL_PAGES, v->pool_pages, true);
	else
		first = pool_take(v, npages, 0, v->pool_pages, false);
	mutex_unlock(&v->bo_lock);
	if (first == v->pool_pages) {
		if (bo_memory_own(v, bo, size) == 0)
			return 0;
		if (!big)
			return -ENOMEM;
		mutex_lock(&v->bo_lock);
		first = pool_take(v, npages, 0, v->pool_pages, true);
		mutex_unlock(&v->bo_lock);
		if (first == v->pool_pages)
			return -ENOMEM;
	}
	bo->base.vaddr = (char *)v->pool + (first << PAGE_SHIFT);
	bo->base.paddr = v->pool_bus + (first << PAGE_SHIFT);
	return 0;
}

static void
bo_memory_put(struct pd_vc4_dev *v, struct drm_vc4_bo *bo, size_t size)
{
	unsigned long first;

	if (bo->own) {
		pdos_free_contig(bo->base.vaddr, size);
		mutex_lock(&v->bo_lock);
		v->extra_bytes -= size;
		mutex_unlock(&v->bo_lock);
		return;
	}
	first = ((char *)bo->base.vaddr - (char *)v->pool) >> PAGE_SHIFT;
	mutex_lock(&v->bo_lock);
	for (unsigned long i = first; i < first + (size >> PAGE_SHIFT); i++)
		__clear_bit(i, v->pool_map);
	mutex_unlock(&v->bo_lock);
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
	}
	if (bo->screen) {
		drm_gem_object_release(obj);
		kfree(bo);
		return;
	}
	// nothing of this buffer may be written back into the next one to use the memory
	if (bo->mappable)
		pd_vc4_dcache_flush(bo->base.vaddr, size);
	drm_gem_free_mmap_offset(obj);
	drm_gem_object_release(obj);
	bo_memory_put(v, bo, size);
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

	if (size == 0 || size > 128 * 1024 * 1024)
		return ERR_PTR(-EINVAL);
	size = PAGE_ALIGN(size);

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (bo == NULL)
		return ERR_PTR(-ENOMEM);
	if (bo_memory_get(v, bo, size, mappable) != 0) {
		kfree(bo);
		dev_warn_ratelimited(&v->pdev->dev, "vc4: no room for a buffer of %zu bytes: %lu of %lu KB of the pool "
		    "used, %lu KB free in one piece, %zu KB beside it\n", size,
		    (unsigned long)bitmap_weight(v->pool_map, v->pool_pages) << (PAGE_SHIFT - 10),
		    v->pool_pages << (PAGE_SHIFT - 10), pool_longest(v) << (PAGE_SHIFT - 10), v->extra_bytes >> 10);
		return ERR_PTR(-ENOMEM);
	}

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
	atomic_dec(&to_vc4_bo((struct drm_gem_object *)arg)->cpu_maps);
	drm_gem_object_put(arg);
}

static int
pd_vc4_mmap_pages(struct linux_file *filp, off_t offset, size_t size, int prot,
    uint64_t *pages, unsigned int *wimg, void (**release)(void *), void **release_arg)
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
	atomic_inc(&to_vc4_bo(obj)->cpu_maps);
	*release = mmap_release;
	*release_arg = obj;
	return 0;
}

void
pd_vc4_mmap_register(void)
{
	pd_drm_mmap_pages = pd_vc4_mmap_pages;
}
