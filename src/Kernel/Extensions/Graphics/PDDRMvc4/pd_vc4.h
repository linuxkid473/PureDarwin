// pd_vc4.h - the driver's own declarations
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT

#ifndef PD_VC4_H
#define PD_VC4_H

#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <drm/drm_file.h>

#include "vc4_drv.h"

// SDRAM as the VideoCore's masters see it, past its own L2 (BCM2835 peripherals manual, 1.2.4)
#define PD_VC4_BUS_UNCACHED	0xc0000000u
// contiguous memory has to stay below the peripherals; this is used as a mask, so all ones
#define PD_VC4_MAXADDR		0x3fffffffull

// all buffer memory together, the pool and the buffers allocated on their own
#define PD_VC4_MEM_CAP		((size_t)256 << 20)
// what is reserved for the pool at boot, in MB (pdvc4_mb= in the boot-args)
#define PD_VC4_POOL_MB		160
// the start of the pool, kept for the lists and tile memory of jobs and other small buffers
#define PD_VC4_SMALL_PAGES	((32ul << 20) >> PAGE_SHIFT)
// a user buffer this big goes behind that
#define PD_VC4_BIG_BYTES	((size_t)64 << 10)

// binner overflow memory, handed out a block at a time
#define PD_VC4_OVERFLOW_BLOCK	(512 * 1024)
#define PD_VC4_OVERFLOW_BLOCKS	16

struct pd_vc4_dev {
	struct drm_device drm;		// first: devm_drm_dev_alloc
	struct platform_device *pdev;
	void __iomem *regs;
	u32 ident0, ident1, ident2;

	struct mutex job_lock;
	u64 seqno;
	unsigned int failed_jobs;
	unsigned int done_jobs;
	unsigned int lost_jobs, retries, kicks;
	u64 us_flush, us_bin, us_render;	// summed over the last hundred jobs
	u64 flushed_bytes;			// buffer memory maintained for those jobs
	u64 us_vsync;
	bool vsync_off;				// the firmware would not wait, or turned off
	ktime_t report_at;
	struct drm_file *screen_owner;	// who holds the screen, under bo_lock
	u32 cs_seen;		// thread status bits of the running job

	// the firmware mailbox, kept for power cycling a hung V3D
	void __iomem *mbox;
	volatile u32 *mbox_buf;
	u32 mbox_bus;
	struct mutex mbox_lock;		// the message buffer above

	struct drm_file *cursor_owner;	// under mbox_lock
	u32 *cursor_pixels;		// 64 x 64, what the firmware reads the image from
	u32 cursor_bus;

	void *overflow;
	u32 overflow_bus;

	struct mutex bo_lock;
	void *pool;
	u32 pool_bus;
	unsigned long pool_pages;
	unsigned long *pool_map;
	size_t extra_bytes;		// buffers outside the pool, under bo_lock
};

static inline struct pd_vc4_dev *
to_pd_vc4(struct drm_device *drm)
{
	return container_of(drm, struct pd_vc4_dev, drm);
}

// The write-combined allocator zeroes through a cached view first. Any of those lines still in a cache would be
// written back later, over whatever the CPU or the V3D has put there since, so they are cleaned out by address.
static inline void
pd_vc4_dcache_flush(const void *va, size_t size)
{
	uintptr_t a = (uintptr_t)va & ~(uintptr_t)63, end = (uintptr_t)va + size;

	for (; a < end; a += 64)
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" : : : "memory");
}

// writes dirty lines back and keeps them, for what the V3D only reads
static inline void
pd_vc4_dcache_clean(const void *va, size_t size)
{
	uintptr_t a = (uintptr_t)va & ~(uintptr_t)63, end = (uintptr_t)va + size;

	for (; a < end; a += 64)
		__asm__ volatile("dc cvac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" : : : "memory");
}

// pd_vc4_bo.c
int pd_vc4_pool_init(struct pd_vc4_dev *v);
struct drm_vc4_bo *pd_vc4_bo_new(struct pd_vc4_dev *v, size_t size, bool mappable, bool zero);
void pd_vc4_wait_vsync(struct pd_vc4_dev *v);
struct drm_vc4_bo *pd_vc4_bo_screen(struct pd_vc4_dev *v, u64 phys, size_t size);
int pd_vc4_console_info(uint64_t *phys, uint32_t *width, uint32_t *height, uint32_t *pitch);
int pd_vc4_bo_map_offset(struct drm_vc4_bo *bo);
void pd_vc4_mmap_register(void);

// pd_vc4_hw.c
int pd_vc4_hw_init(struct pd_vc4_dev *v);
u32 *pd_vc4_cursor_buffer(struct pd_vc4_dev *v);
int pd_vc4_cursor_image(struct pd_vc4_dev *v, u32 width, u32 height, u32 hot_x, u32 hot_y);
int pd_vc4_cursor_state(struct pd_vc4_dev *v, u32 visible, u32 x, u32 y);
int pd_vc4_hw_run(struct pd_vc4_dev *v, const struct vc4_exec_info *exec);

#endif
