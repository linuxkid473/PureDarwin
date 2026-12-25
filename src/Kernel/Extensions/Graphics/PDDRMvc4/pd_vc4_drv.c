// pd_vc4_drv.c - clean-room VideoCore IV (vc4 uapi, include/uapi/drm/vc4_drm.h) drm driver for the BCM2837
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
//
// Render only. A submitted job is checked (mesa/, the MIT checks mesa runs for its simulator), run, and waited for
// inside the ioctl, so no buffer is ever busy and every fence handed out has already signalled.

#include <linux/module.h>
#include <linux/of.h>
#include <linux/err.h>
#include <linux/dma-fence.h>
#include <linux/uaccess.h>
#include <drm/drm_drv.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_syncobj.h>

#include "pd_vc4.h"
#include <pd_vc4_scanout.h>

#define SUBMIT_MAX_BYTES	(8 * 1024 * 1024)
#define SUBMIT_MAX_RECS		65536
#define SUBMIT_MAX_BOS		4096
#define SHADER_MAX_BYTES	(1024 * 1024)

static int
get_param(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_get_param *args = data;
	struct pd_vc4_dev *v = to_pd_vc4(drm);

	if (args->pad != 0)
		return -EINVAL;
	switch (args->param) {
	case DRM_VC4_PARAM_V3D_IDENT0:	args->value = v->ident0; break;
	case DRM_VC4_PARAM_V3D_IDENT1:	args->value = v->ident1; break;
	case DRM_VC4_PARAM_V3D_IDENT2:	args->value = v->ident2; break;
	case DRM_VC4_PARAM_SUPPORTS_BRANCHES:
	case DRM_VC4_PARAM_SUPPORTS_ETC1:
	case DRM_VC4_PARAM_SUPPORTS_THREADED_FS:
	case DRM_VC4_PARAM_SUPPORTS_FIXED_RCL_ORDER:
		args->value = 1;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int
handle_new(struct drm_file *file, struct drm_vc4_bo *bo, u32 *handle)
{
	int error = drm_gem_handle_create(file, &bo->base.base, handle);

	drm_gem_object_put(&bo->base.base);
	return error;
}

static int
create_bo(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_create_bo *args = data;
	struct drm_vc4_bo *bo;

	if ((args->flags & ~0xffffu) == VC4_PD_CREATE_SPARE) {
		size_t keep = (size_t)((args->flags & 0xffff) ? (args->flags & 0xffff) : VC4_PD_SPARE_KEEP_MB) << 20;
		struct pd_vc4_dev *v = to_pd_vc4(drm);
		size_t left;

		mutex_lock(&v->bo_lock);
		left = PD_VC4_MEM_CAP - ((size_t)bitmap_weight(v->pool_map, v->pool_pages) << PAGE_SHIFT) - v->extra_bytes;
		mutex_unlock(&v->bo_lock);
		if (left < (size_t)args->size + keep)
			return -ENOMEM;
	} else if (args->flags != 0)
		return -EINVAL;
	bo = pd_vc4_bo_new(to_pd_vc4(drm), args->size, true, true);
	if (IS_ERR(bo))
		return PTR_ERR(bo);
	return handle_new(file, bo, &args->handle);
}

static int
create_shader_bo(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_create_shader_bo *args = data;
	struct drm_vc4_bo *bo;
	int error = -EFAULT;

	if (args->flags != 0 || args->pad != 0 || args->size == 0 || args->size > SHADER_MAX_BYTES ||
	    (args->size & 7) != 0)
		return -EINVAL;
	bo = pd_vc4_bo_new(to_pd_vc4(drm), args->size, false, true);
	if (IS_ERR(bo))
		return PTR_ERR(bo);
	if (copy_from_user(bo->base.vaddr, (const void __user *)(uintptr_t)args->data, args->size) != 0)
		goto fail;
	bo->validated_shader = vc4_validate_shader(&bo->base);
	if (bo->validated_shader == NULL) {
		error = -EINVAL;
		goto fail;
	}
	pd_vc4_dcache_flush(bo->base.vaddr, bo->base.base.size);
	return handle_new(file, bo, &args->handle);
fail:
	drm_gem_object_put(&bo->base.base);
	return error;
}

// The first time a buffer is mapped, what the CPU may have fetched of it through the kernel's mapping is dropped, and
// from then on jobs maintain the caches for it. Under job_lock so that no job is between its two flushes.
static void
pd_vc4_bo_cpu_uses(struct pd_vc4_dev *v, struct drm_vc4_bo *bo)
{
	mutex_lock(&v->job_lock);
	if (!bo->cpu_mapped) {
		pd_vc4_dcache_flush(bo->base.vaddr, bo->base.base.size);
		bo->cpu_mapped = true;
	}
	mutex_unlock(&v->job_lock);
}

static int
mmap_bo(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_mmap_bo *args = data;
	struct drm_gem_object *obj;
	int error;

	if (args->flags != 0)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, args->handle);
	if (obj == NULL)
		return -ENOENT;
	error = pd_vc4_bo_map_offset(to_vc4_bo(obj));
	if (error == 0)
		pd_vc4_bo_cpu_uses(to_pd_vc4(drm), to_vc4_bo(obj));
	if (error == 0)
		args->offset = drm_vma_node_offset_addr(&obj->vma_node);
	drm_gem_object_put(obj);
	return error;
}

// jobs finish inside submit_cl
static int
wait_seqno(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_wait_seqno *args = data;

	return args->seqno > READ_ONCE(to_pd_vc4(drm)->seqno) ? -EINVAL : 0;
}

static int
handle_exists(struct drm_file *file, u32 handle)
{
	struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);

	if (obj == NULL)
		return -ENOENT;
	drm_gem_object_put(obj);
	return 0;
}

static int
wait_bo(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_wait_bo *args = data;

	return args->pad != 0 ? -EINVAL : handle_exists(file, args->handle);
}

static int
label_bo(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_label_bo *args = data;

	return handle_exists(file, args->handle);
}

// the tiling is only remembered for whoever else gets the buffer
static int
set_tiling(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_set_tiling *args = data;
	struct drm_gem_object *obj;

	if (args->flags != 0)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, args->handle);
	if (obj == NULL)
		return -ENOENT;
	to_vc4_bo(obj)->modifier = args->modifier;
	drm_gem_object_put(obj);
	return 0;
}

static int
get_tiling(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_get_tiling *args = data;
	struct drm_gem_object *obj;

	if (args->flags != 0 || args->modifier != 0)
		return -EINVAL;
	obj = drm_gem_object_lookup(file, args->handle);
	if (obj == NULL)
		return -ENOENT;
	args->modifier = to_vc4_bo(obj)->modifier;
	drm_gem_object_put(obj);
	return 0;
}

// bounds the sizes, which the checks add up in 32 bits, and keeps the tiles inside the surfaces they check
static int
submit_args_check(const struct drm_vc4_submit_cl *args)
{
	const u32 known = VC4_SUBMIT_CL_USE_CLEAR_COLOR | VC4_SUBMIT_CL_FIXED_RCL_ORDER |
	    VC4_SUBMIT_CL_RCL_ORDER_INCREASING_X | VC4_SUBMIT_CL_RCL_ORDER_INCREASING_Y;
	const u32 tile = (args->color_write.bits & VC4_RENDER_CONFIG_MS_MODE_4X) ? 32 : 64;

	if ((args->flags & ~known) != 0 || args->pad != 0 || args->pad2 != 0 || args->perfmonid != 0)
		return -EINVAL;
	if (args->bin_cl_size > SUBMIT_MAX_BYTES || args->shader_rec_size > SUBMIT_MAX_BYTES ||
	    args->uniforms_size > SUBMIT_MAX_BYTES || args->shader_rec_count > SUBMIT_MAX_RECS ||
	    args->bo_handle_count > SUBMIT_MAX_BOS)
		return -EINVAL;
	if (args->width == 0 || args->height == 0 || args->width > 2048 || args->height > 2048 ||
	    args->max_x_tile > (args->width - 1) / tile || args->max_y_tile > (args->height - 1) / tile)
		return -EINVAL;
	return 0;
}

static int
job_lookup_bos(struct vc4_exec_info *exec, struct drm_file *file)
{
	const struct drm_vc4_submit_cl *args = exec->args;
	u32 *handles;
	int error = 0;

	if (args->bo_handle_count == 0)
		return -EINVAL;
	exec->bo = kcalloc(args->bo_handle_count, sizeof(*exec->bo), GFP_KERNEL);
	handles = kcalloc(args->bo_handle_count, sizeof(*handles), GFP_KERNEL);
	if (exec->bo == NULL || handles == NULL) {
		error = -ENOMEM;
	} else if (copy_from_user(handles, (const void __user *)(uintptr_t)args->bo_handles,
	    args->bo_handle_count * sizeof(*handles)) != 0) {
		error = -EFAULT;
	} else {
		for (; exec->bo_count < args->bo_handle_count; exec->bo_count++) {
			struct drm_gem_object *obj = drm_gem_object_lookup(file, handles[exec->bo_count]);

			if (obj == NULL) {
				error = -ENOENT;
				break;
			}
			exec->bo[exec->bo_count] = &to_vc4_bo(obj)->base;
		}
	}
	kfree(handles);
	return error;
}

static void
job_put_bos(struct vc4_exec_info *exec)
{
	struct drm_vc4_bo *bo, *next;

	list_for_each_entry_safe(bo, next, &exec->unref_list, unref_head) {
		list_del_init(&bo->unref_head);
		drm_gem_object_put(&bo->base.base);
	}
	for (u32 i = 0; i < exec->bo_count; i++)
		drm_gem_object_put(&exec->bo[i]->base);
	kfree(exec->bo);
}

// The V3D does not snoop the CPU caches, and the mappings asked for as write-combined cannot be relied on to stay out
// of them. What a job reads is cleaned to memory before it runs; what it writes is also dropped from the caches, before
// so that nothing dirty lands on it later and after so that the CPU reads the new bytes. Shaders were cleaned when
// made, and nothing but the V3D touches the tile memory. Jobs run inside this ioctl, so nobody is using the buffers.
static bool
job_writes(const struct vc4_exec_info *exec, u32 index)
{
	const struct drm_vc4_submit_cl *args = exec->args;

	return index == args->color_write.hindex || index == args->zs_write.hindex ||
	    index == args->msaa_color_write.hindex || index == args->msaa_zs_write.hindex;
}

static void
job_flush_bos(struct pd_vc4_dev *v, struct vc4_exec_info *exec, bool after)
{
	const ktime_t start = ktime_get();
	struct drm_vc4_bo *bo;

	// the job's own lists, written by this driver
	if (!after)
		list_for_each_entry(bo, &exec->unref_list, unref_head)
			if (&bo->base != exec->tile_bo)
				pd_vc4_dcache_clean(bo->base.vaddr, bo->base.base.size);
	for (u32 i = 0; i < exec->bo_count; i++) {
		struct drm_gem_cma_object *obj = exec->bo[i];

		// a buffer the CPU has not mapped has nothing in the caches: render targets, most of the time
		bo = to_vc4_bo(&obj->base);
		if (atomic_read(&bo->cpu_maps) != 0)
			bo->cpu_mapped = true;
		if (bo->validated_shader != NULL || bo->screen || !bo->cpu_mapped)
			continue;
		v->flushed_bytes += obj->base.size * (job_writes(exec, i) || !after ? 1 : 0);
		// the last mapping is gone, as Mesa's of a texture it has filled: this is done once more and then not again
		if (!after && atomic_read(&bo->cpu_maps) == 0) {
			pd_vc4_dcache_flush(obj->vaddr, obj->base.size);
			bo->cpu_mapped = false;
			continue;
		}
		if (job_writes(exec, i))
			pd_vc4_dcache_flush(obj->vaddr, obj->base.size);
		else if (!after)
			pd_vc4_dcache_clean(obj->vaddr, obj->base.size);
	}
	v->us_flush += ktime_us_delta(ktime_get(), start);
}

static bool
job_draws_screen(struct vc4_exec_info *exec)
{
	for (u32 i = 0; i < exec->bo_count; i++)
		if (to_vc4_bo(&exec->bo[i]->base)->screen && job_writes(exec, i))
			return true;
	return false;
}

static int
submit_cl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_submit_cl *args = data;
	struct pd_vc4_dev *v = to_pd_vc4(drm);
	struct drm_syncobj *out = NULL, *in;
	struct vc4_exec_info exec = { .args = args };
	int error;

	if ((error = submit_args_check(args)) != 0)
		return error;
	if (args->in_sync != 0) {
		if ((in = drm_syncobj_find(file, args->in_sync)) == NULL)
			return -ENOENT;
		drm_syncobj_put(in);	// every fence this driver makes has signalled
	}
	if (args->out_sync != 0 && (out = drm_syncobj_find(file, args->out_sync)) == NULL)
		return -ENOENT;

	INIT_LIST_HEAD(&exec.unref_list);
	mutex_lock(&v->job_lock);
	if ((error = job_lookup_bos(&exec, file)) == 0) {
		error = vc4_cl_validate(drm, &exec);
		if (error > 0)		// copy_from_user's count of bytes it left
			error = -EFAULT;
		if (error == 0) {
			job_flush_bos(v, &exec, false);
			if (job_draws_screen(&exec))
				pd_vc4_wait_vsync(v);
			error = pd_vc4_hw_run(v, &exec);
			job_flush_bos(v, &exec, true);
		}
	}
	job_put_bos(&exec);
	if (error == 0)
		args->seqno = ++v->seqno;
	mutex_unlock(&v->job_lock);

	if (out != NULL) {
		struct dma_fence *f = dma_fence_get_stub();

		drm_syncobj_replace_fence(out, f);
		dma_fence_put(f);
		drm_syncobj_put(out);
	}
	return error;
}

// The screen goes to one client at a time, the compositor, which asks first: it is what every window shows.
static int
get_scanout(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_pd_scanout *args = data;
	struct pd_vc4_dev *v = to_pd_vc4(drm);
	struct drm_vc4_bo *bo;
	uint32_t width, height, pitch;
	uint64_t phys;
	int error;

	if (pd_vc4_console_info(&phys, &width, &height, &pitch) != 0 || width > 2048 || height > 2048 ||
	    pitch < width * 4)
		return -ENODEV;
	mutex_lock(&v->bo_lock);
	if (v->screen_owner != NULL && v->screen_owner != file) {
		mutex_unlock(&v->bo_lock);
		return -EBUSY;
	}
	v->screen_owner = file;
	mutex_unlock(&v->bo_lock);
	bo = pd_vc4_bo_screen(v, phys, (size_t)pitch * height);
	if (IS_ERR(bo))
		return PTR_ERR(bo);
	error = handle_new(file, bo, &args->handle);
	if (error == 0) {
		args->width = width;
		args->height = height;
		args->pitch = pitch;
		dev_info(&v->pdev->dev, "vc4: screen %ux%u pitch %u at 0x%llx handed out\n", width, height, pitch, phys);
	}
	return error;
}

// the cursor belongs to the first client that sets one until it closes, the compositor
static int
set_cursor(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct drm_vc4_pd_cursor *args = data;
	struct pd_vc4_dev *v = to_pd_vc4(drm);
	int error = 0;
	u32 *pixels;

	if (args->flags & ~(u32)(VC4_PD_CURSOR_IMAGE | VC4_PD_CURSOR_STATE))
		return -EINVAL;
	if ((args->flags & VC4_PD_CURSOR_IMAGE) && (args->width == 0 || args->width > 64 || args->height == 0 ||
	    args->height > 64 || args->hot_x >= args->width || args->hot_y >= args->height))
		return -EINVAL;
	mutex_lock(&v->mbox_lock);
	if (v->cursor_owner != NULL && v->cursor_owner != file) {
		error = -EBUSY;
		goto out;
	}
	v->cursor_owner = file;
	if (args->flags & VC4_PD_CURSOR_IMAGE) {
		pixels = pd_vc4_cursor_buffer(v);
		if (pixels == NULL)
			error = -ENOMEM;
		else if (copy_from_user(pixels, u64_to_user_ptr(args->pixels), args->width * args->height * 4))
			error = -EFAULT;
		else
			error = pd_vc4_cursor_image(v, args->width, args->height, args->hot_x, args->hot_y);
	}
	if (error == 0 && (args->flags & VC4_PD_CURSOR_STATE))
		error = pd_vc4_cursor_state(v, args->visible != 0, args->x, args->y);
out:
	mutex_unlock(&v->mbox_lock);
	return error;
}

static void
pd_vc4_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct pd_vc4_dev *v = to_pd_vc4(drm);

	mutex_lock(&v->bo_lock);
	if (v->screen_owner == file)
		v->screen_owner = NULL;
	mutex_unlock(&v->bo_lock);

	mutex_lock(&v->mbox_lock);
	if (v->cursor_owner == file) {
		pd_vc4_cursor_state(v, 0, 0, 0);
		v->cursor_owner = NULL;
	}
	mutex_unlock(&v->mbox_lock);
}

static const struct drm_ioctl_desc pd_vc4_ioctls[] = {
	DRM_IOCTL_DEF_DRV(VC4_PD_SCANOUT, get_scanout, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_PD_CURSOR, set_cursor, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_SUBMIT_CL, submit_cl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_WAIT_SEQNO, wait_seqno, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_WAIT_BO, wait_bo, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_CREATE_BO, create_bo, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_MMAP_BO, mmap_bo, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_CREATE_SHADER_BO, create_shader_bo, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_GET_PARAM, get_param, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_SET_TILING, set_tiling, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_GET_TILING, get_tiling, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(VC4_LABEL_BO, label_bo, DRM_RENDER_ALLOW),
};

DEFINE_DRM_GEM_FOPS(pd_vc4_fops);

static const struct drm_driver pd_vc4_driver = {
	.driver_features = DRIVER_GEM | DRIVER_RENDER | DRIVER_SYNCOBJ,
	.ioctls = pd_vc4_ioctls,
	.num_ioctls = ARRAY_SIZE(pd_vc4_ioctls),
	.fops = &pd_vc4_fops,
	.postclose = pd_vc4_postclose,
	// mesa picks its vc4 driver by this name
	.name = "vc4",
	.desc = "VideoCore IV for PureDarwin",
	.major = 0,
	.minor = 0,
};

static int
pd_vc4_probe(struct platform_device *pdev)
{
	struct pd_vc4_dev *v;
	int error;

	v = devm_drm_dev_alloc(&pdev->dev, &pd_vc4_driver, struct pd_vc4_dev, drm);
	if (IS_ERR(v))
		return PTR_ERR(v);
	v->pdev = pdev;
	mutex_init(&v->job_lock);
	mutex_init(&v->bo_lock);
	mutex_init(&v->mbox_lock);
	platform_set_drvdata(pdev, v);
	v->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(v->regs))
		return PTR_ERR(v->regs);
	if ((error = pd_vc4_hw_init(v)) != 0 || (error = pd_vc4_pool_init(v)) != 0)
		return error;
	pd_vc4_mmap_register();
	if ((error = drm_dev_register(&v->drm, 0)) != 0) {
		dev_err(&pdev->dev, "vc4: drm_dev_register: %d\n", error);
		return error;
	}
	dev_info(&pdev->dev, "vc4: registered\n");
	return 0;
}

static const struct of_device_id pd_vc4_match[] = {
	{ .compatible = "brcm,vc4-v3d" },
	{ .compatible = "brcm,bcm2835-v3d" },
	{ }
};

static struct platform_driver pd_vc4_platform_driver = {
	.probe = pd_vc4_probe,
	.driver = { .name = "pd-vc4", .of_match_table = pd_vc4_match },
};

static int __init
pd_vc4_init(void)
{
	return (platform_driver_register(&pd_vc4_platform_driver));
}
module_init(pd_vc4_init);
