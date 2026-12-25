// vc4_simulator_validate.h - what mesa's vc4 command list and shader checks need from their host, here the kernel
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
//
// mesa/ builds these checks for its userspace simulator against a header of the same name. This one gives them the
// real linuxkpi and drm types, and the buffer object the driver uses.

#ifndef VC4_SIMULATOR_VALIDATE_H
#define VC4_SIMULATOR_VALIDATE_H

#include <linux/kernel.h>
#include <linux/bitops.h>
#include <linux/bitmap.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <drm/drm_device.h>
#include <drm/drm_gem.h>
#include <drm/drm_print.h>
#include <drm/vc4_drm.h>

#include "vc4_packet.h"
#include "vc4_qpu_defines.h"

// mesa's list names
#define list_addtail(item, head) list_add_tail(item, head)

// the checks log every texture they look at
#undef DRM_INFO
#define DRM_INFO(...) do { } while (0)

struct vc4_exec_info;
struct vc4_validated_shader_info;

struct drm_gem_cma_object {
	struct drm_gem_object base;
	uint32_t paddr;			// address the V3D uses
	void *vaddr;			// write-combined kernel view
};

struct drm_vc4_bo {
	struct drm_gem_cma_object base;	// first, so a drm_gem_object casts to it
	struct vc4_validated_shader_info *validated_shader;
	struct list_head unref_head;	// on a job's list of its own buffers, or on the free cache
	uint64_t modifier;
	bool mappable;
	atomic_t cpu_maps;		// user mappings there are now
	bool cpu_mapped;		// user space has asked for a mapping: jobs maintain the caches for it
	bool screen;			// the firmware's framebuffer, not pool memory and with no kernel view
	bool own;			// allocated on its own, the pool being full
};

static inline struct drm_vc4_bo *
to_vc4_bo(struct drm_gem_object *obj)
{
	return (struct drm_vc4_bo *)obj;
}

// a buffer of the job's own, NULL when out of memory
struct drm_gem_cma_object *drm_gem_cma_create(struct drm_device *dev, size_t size);

int vc4_cl_validate(struct drm_device *dev, struct vc4_exec_info *exec);

#endif
