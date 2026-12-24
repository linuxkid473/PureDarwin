// pd_vc4_hw.c - powering the V3D through the firmware, and running a job on its two control list threads
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
//
// Registers: VideoCore IV 3D Architecture Reference Guide (VideoCoreIV-AG100-R), section 10.
// Firmware: the Raspberry Pi firmware wiki, "Mailbox property interface". Tags 0x30012 (enable QPU, the one
// Broadcom's BSD-licensed hello_fft mailbox.c sends) and 0x38030 (set power domain state) are not on that page.

#include <linux/delay.h>
#include <linux/ktime.h>

#include "pd_vc4.h"
#include "pd_fbsd_os.h"

#define V3D_IDENT0	0x000
#define V3D_IDENT1	0x004
#define V3D_IDENT2	0x008
#define V3D_L2CACTL	0x020
#define  L2CACTL_ENABLE		(1u << 0)
#define  L2CACTL_CLEAR		(1u << 2)
#define V3D_SLCACTL	0x024
#define  SLCACTL_ALL		0x0f0f0f0fu
#define V3D_INTCTL	0x030
#define V3D_INTDIS	0x038
#define  INT_FRDONE		(1u << 0)
#define  INT_FLDONE		(1u << 1)
#define  INT_OUTOMEM		(1u << 2)
#define  INT_ALL		0xfu
#define V3D_CT0CS	0x100
#define V3D_CT1CS	0x104
#define  CTCS_ERR		(1u << 3)
#define  CTCS_RESET		(1u << 15)
#define V3D_CT0EA	0x108
#define V3D_CT1EA	0x10c
#define V3D_CT0CA	0x110
#define V3D_CT1CA	0x114
#define V3D_PCS		0x130
#define V3D_BFC		0x134
#define V3D_RFC		0x138
#define V3D_BPCA	0x300
#define V3D_BPCS	0x304
#define V3D_BPOA	0x308
#define V3D_BPOS	0x30c
#define V3D_DBGE	0xf00
#define V3D_ERRSTAT	0xf20

// IDENT0 bits 23:0 read "V3D"
#define IDENT0_V3D	0x443356u

#define MBOX_PHYS	0x3f00b880u
#define MBOX_READ	0x00
#define MBOX_PEEK	0x10
#define MBOX_STATUS	0x18
#define MBOX_WRITE	0x20
#define  MBOX_FULL		0x80000000u
#define  MBOX_EMPTY		0x40000000u
#define MBOX_CHANNEL_PROPERTY	8

#define TAG_GET_MAX_CLOCK_RATE	0x00030004
#define TAG_SET_CLOCK_STATE	0x00038001
#define TAG_SET_CLOCK_RATE	0x00038002
#define TAG_ENABLE_QPU		0x00030012
#define TAG_GET_FIRMWARE	0x00000001
#define TAG_GET_VC_MEMORY	0x00010006
#define TAG_SET_DOMAIN_STATE	0x00038030
#define TAG_SET_CURSOR_INFO	0x00008010
#define TAG_SET_CURSOR_STATE	0x00008011
#define TAG_SET_VSYNC		0x0004800e	// the firmware answers at the next vertical blank
#define CLOCK_V3D		5
#define DOMAIN_V3D		11	// as this tag numbers the domains, from 1

#define JOB_TIMEOUT_MS		400
#define JOB_ATTEMPTS		4
#define CTCS_HALTED		(1u << 4)	// CTSUBS: stopped at halt while not running, writing it resumes
#define CTCS_RUN		(1u << 5)
#define JOB_MAX_KICKS		32

static inline u32
v3d_rd(struct pd_vc4_dev *v, u32 reg)
{
	return readl(v->regs + reg);
}

static inline void
v3d_wr(struct pd_vc4_dev *v, u32 reg, u32 value)
{
	writel(value, v->regs + reg);
}

static inline void
dsb_sy(void)
{
	__asm__ volatile("dsb sy" : : : "memory");
}

// One property tag with up to three words of value. PDBcm2835SD and PDDwcOtg use the same mailbox without a common
// lock, so the answer is watched for in the buffer itself and a reply is only taken off the FIFO if it is ours.
static int
mbox_tag(struct pd_vc4_dev *v, void __iomem *mbox, volatile u32 *m, u32 bus, u32 tag, u32 *val, unsigned int n)
{
	const u32 msg = (bus & ~0xfu) | MBOX_CHANNEL_PROPERTY;
	unsigned int i;

	m[0] = (6 + n) * 4;
	m[1] = 0;
	m[2] = tag;
	m[3] = n * 4;
	m[4] = 0;
	for (i = 0; i < n; i++)
		m[5 + i] = val[i];
	m[5 + n] = 0;
	dsb_sy();

	for (i = 0; (readl(mbox + MBOX_STATUS) & MBOX_FULL) != 0; i++) {
		if (i >= 1000)
			return -EBUSY;
		udelay(100);
	}
	writel(msg, mbox + MBOX_WRITE);
	for (i = 0; m[1] == 0; i++) {
		if (i >= 30000)		// powering blocks up takes the firmware hundreds of ms
			return -ETIMEDOUT;
		if (tag == TAG_SET_VSYNC)	// up to a whole frame: not spent spinning
			usleep_range(200, 400);
		else
			udelay(100);
	}
	for (i = 0; i < 100; i++) {
		if ((readl(mbox + MBOX_STATUS) & MBOX_EMPTY) == 0 && readl(mbox + MBOX_PEEK) == msg) {
			(void)readl(mbox + MBOX_READ);
			break;
		}
		udelay(10);
	}
	dsb_sy();
	if (m[1] != 0x80000000u || (m[4] & 0x80000000u) == 0)
		return -EIO;
	for (i = 0; i < n; i++)
		val[i] = m[5 + i];
	return 0;
}

struct mbox {
	void __iomem *regs;
	volatile u32 *buf;
	u32 bus;
};

static bool
v3d_answers(struct pd_vc4_dev *v)
{
	return (v3d_rd(v, V3D_IDENT0) & 0xffffffu) == IDENT0_V3D;
}

// one tag with its result logged, so that a photo of dmesg says what the firmware did with each
static int
mbox_log(struct pd_vc4_dev *v, struct mbox *mb, const char *what, u32 tag, u32 *val, unsigned int n)
{
	int error = mbox_tag(v, mb->regs, mb->buf, mb->bus, tag, val, n);

	dev_info(&v->pdev->dev, "vc4: %s: 0x%x 0x%x error %d, IDENT0 0x%08x\n", what, val[0], n > 1 ? val[1] : 0,
	    error, v3d_rd(v, V3D_IDENT0));
	return error;
}

// Which request switches the V3D on differs between firmwares, so each is tried until the block answers.
static void
power_sequence(struct pd_vc4_dev *v, struct mbox *mb)
{
	u32 val[3], rate = 0;

	val[0] = 0;
	mbox_log(v, mb, "firmware revision", TAG_GET_FIRMWARE, val, 1);
	val[0] = val[1] = 0;
	mbox_log(v, mb, "VideoCore memory base, size", TAG_GET_VC_MEMORY, val, 2);

	val[0] = CLOCK_V3D;
	val[1] = 0;
	if (mbox_tag(v, mb->regs, mb->buf, mb->bus, TAG_GET_MAX_CLOCK_RATE, val, 2) == 0)
		rate = val[1];
	if (rate != 0) {
		val[0] = CLOCK_V3D;
		val[1] = rate;
		val[2] = 0;
		mbox_log(v, mb, "clock rate", TAG_SET_CLOCK_RATE, val, 3);
	}
	val[0] = CLOCK_V3D;
	val[1] = 1;
	mbox_log(v, mb, "clock on", TAG_SET_CLOCK_STATE, val, 2);

	// what switches it on for a Pi 3B: the firmware's V3D power domain (enable QPU is refused there)
	val[0] = DOMAIN_V3D;
	val[1] = 1;
	mbox_log(v, mb, "power domain on", TAG_SET_DOMAIN_STATE, val, 2);
	if (v3d_answers(v))
		return;
	val[0] = 1;
	mbox_log(v, mb, "enable QPU", TAG_ENABLE_QPU, val, 1);
}

static int
power_on(struct pd_vc4_dev *v)
{
	struct mbox mb;
	uint64_t phys = 0;

	mb.regs = ioremap(MBOX_PHYS, 0x40);
	if (mb.regs == NULL)
		return -ENOMEM;
	mb.buf = pdos_malloc_contig_wc(PAGE_SIZE, PAGE_SIZE, PD_VC4_MAXADDR, &phys);
	if (mb.buf == NULL) {
		iounmap(mb.regs);
		return -ENOMEM;
	}
	pd_vc4_dcache_flush((const void *)mb.buf, PAGE_SIZE);
	mb.bus = (u32)phys | PD_VC4_BUS_UNCACHED;

	power_sequence(v, &mb);

	v->mbox = mb.regs;
	v->mbox_buf = mb.buf;
	v->mbox_bus = mb.bus;
	return 0;
}

// The cursor is the firmware's (property tags 0x8010 set cursor info, 0x8011 set cursor state); both answer 0 when
// the request was taken. Called with mbox_lock held.
static int
cursor_tag(struct pd_vc4_dev *v, u32 tag, u32 *val, unsigned int n)
{
	int error = mbox_tag(v, v->mbox, v->mbox_buf, v->mbox_bus, tag, val, n);

	return error != 0 ? error : (val[0] == 0 ? 0 : -EINVAL);
}

// 64 x 64 words, filled by the caller
u32 *
pd_vc4_cursor_buffer(struct pd_vc4_dev *v)
{
	uint64_t phys = 0;

	if (v->cursor_pixels == NULL) {
		v->cursor_pixels = pdos_malloc_contig_wc(64 * 64 * 4, PAGE_SIZE, PD_VC4_MAXADDR, &phys);
		v->cursor_bus = (u32)phys | PD_VC4_BUS_UNCACHED;
	}
	return v->cursor_pixels;
}

int
pd_vc4_cursor_image(struct pd_vc4_dev *v, u32 width, u32 height, u32 hot_x, u32 hot_y)
{
	u32 val[6] = { width, height, 0, v->cursor_bus, hot_x, hot_y };

	pd_vc4_dcache_flush(v->cursor_pixels, 64 * 64 * 4);
	return cursor_tag(v, TAG_SET_CURSOR_INFO, val, 6);
}

int
pd_vc4_cursor_state(struct pd_vc4_dev *v, u32 visible, u32 x, u32 y)
{
	u32 val[4] = { visible, x, y, 1 };	// 1: x and y are in framebuffer pixels

	return cursor_tag(v, TAG_SET_CURSOR_STATE, val, 4);
}

// Draws into the screen are started at the vertical blank, so that what is scanned out is not half old and half
// new. A firmware that does not answer the tag, or takes longer than any display's frame, is not asked again.
void
pd_vc4_wait_vsync(struct pd_vc4_dev *v)
{
	u32 val[1] = { 0 };
	ktime_t start;
	s64 us;
	int error;

	if (v->vsync_off)
		return;
	mutex_lock(&v->mbox_lock);
	start = ktime_get();
	error = mbox_tag(v, v->mbox, v->mbox_buf, v->mbox_bus, TAG_SET_VSYNC, val, 1);
	us = ktime_us_delta(ktime_get(), start);
	mutex_unlock(&v->mbox_lock);
	v->us_vsync += us;
	if (error != 0 || us > 100000) {
		v->vsync_off = true;
		dev_info(&v->pdev->dev, "vc4: no vertical blank wait (error %d after %lld us), drawing unsynchronised\n",
		    error, (long long)us);
	}
}

// a hung binner or renderer survives the thread reset bits, so the block is switched off and on again
static void
power_cycle(struct pd_vc4_dev *v)
{
	u32 val[2];
	int error = 0;

	mutex_lock(&v->mbox_lock);
	for (u32 on = 0; on <= 1 && error == 0; on++) {
		val[0] = DOMAIN_V3D;
		val[1] = on;
		error = mbox_tag(v, v->mbox, v->mbox_buf, v->mbox_bus, TAG_SET_DOMAIN_STATE, val, 2);
	}
	mutex_unlock(&v->mbox_lock);
	if (error != 0 || !v3d_answers(v))
		dev_err(&v->pdev->dev, "vc4: power cycle failed: %d\n", error);
	v3d_wr(v, V3D_INTDIS, INT_ALL);
}

static void
threads_reset(struct pd_vc4_dev *v)
{
	v3d_wr(v, V3D_CT0CS, CTCS_RESET);
	v3d_wr(v, V3D_CT1CS, CTCS_RESET);
}

int
pd_vc4_hw_init(struct pd_vc4_dev *v)
{
	struct device *dev = &v->pdev->dev;
	uint64_t phys = 0;
	int error;

	if ((error = power_on(v)) != 0)
		dev_warn(dev, "vc4: cannot reach the firmware: %d\n", error);

	v->ident0 = v3d_rd(v, V3D_IDENT0);
	if ((v->ident0 & 0xffffffu) != IDENT0_V3D) {
		dev_err(dev, "vc4: no V3D answers, IDENT0 reads 0x%08x\n", v->ident0);
		return -ENODEV;
	}
	v->ident1 = v3d_rd(v, V3D_IDENT1);
	v->ident2 = v3d_rd(v, V3D_IDENT2);
	dev_info(dev, "vc4: V3D ident 0x%08x 0x%08x 0x%08x\n", v->ident0, v->ident1, v->ident2);

	v->overflow = pdos_malloc_contig_wc(PD_VC4_OVERFLOW_BLOCK * PD_VC4_OVERFLOW_BLOCKS, PAGE_SIZE,
	    PD_VC4_MAXADDR, &phys);
	if (v->overflow == NULL)
		return -ENOMEM;
	pd_vc4_dcache_flush(v->overflow, PD_VC4_OVERFLOW_BLOCK * PD_VC4_OVERFLOW_BLOCKS);
	v->overflow_bus = (u32)phys | PD_VC4_BUS_UNCACHED;

	v3d_wr(v, V3D_INTDIS, INT_ALL);		// jobs are polled
	v3d_wr(v, V3D_INTCTL, INT_ALL);
	threads_reset(v);
	return 0;
}

static void
job_dump(struct pd_vc4_dev *v, const char *what)
{
	// enough to tell what went wrong from a photo of the screen, not so often that it scrolls away
	if (v->failed_jobs++ >= 4)
		return;
	dev_err(&v->pdev->dev, "vc4: %s: ct0 cs 0x%x ca 0x%x ea 0x%x, ct1 cs 0x%x ca 0x%x ea 0x%x\n", what,
	    v3d_rd(v, V3D_CT0CS), v3d_rd(v, V3D_CT0CA), v3d_rd(v, V3D_CT0EA),
	    v3d_rd(v, V3D_CT1CS), v3d_rd(v, V3D_CT1CA), v3d_rd(v, V3D_CT1EA));
	dev_err(&v->pdev->dev, "vc4: pcs 0x%x bfc %u rfc %u int 0x%x bpca 0x%x bpcs 0x%x errstat 0x%x dbge 0x%x\n",
	    v3d_rd(v, V3D_PCS), v3d_rd(v, V3D_BFC), v3d_rd(v, V3D_RFC), v3d_rd(v, V3D_INTCTL),
	    v3d_rd(v, V3D_BPCA), v3d_rd(v, V3D_BPCS), v3d_rd(v, V3D_ERRSTAT), v3d_rd(v, V3D_DBGE));
	// what the binner's list holds now where it stopped: zeros there would be memory overwritten under it
	{
		u32 off = (v3d_rd(v, V3D_CT0CA) & ~15u) - v->pool_bus;

		if (off < (v->pool_pages << PAGE_SHIFT) - 16) {
			const u32 *p = (const u32 *)((const char *)v->pool + off);

			dev_err(&v->pdev->dev, "vc4: list at 0x%x: %08x %08x %08x %08x\n", v->pool_bus + off,
			    p[0], p[1], p[2], p[3]);
		}
	}
}

// waits for the thread's flush/frame count to move, feeding the binner memory when it asks
static int
job_wait(struct pd_vc4_dev *v, u32 count_reg, u32 cs_reg, u32 ca_reg, u32 end, unsigned int *blocks_used)
{
	ktime_t start = ktime_get();
	unsigned int kicks = 0;

	for (;;) {
		u32 cs;
		s64 us;

		if ((v3d_rd(v, count_reg) & 0xff) != 0)
			return 0;
		if (count_reg == V3D_BFC && (v3d_rd(v, V3D_INTCTL) & INT_OUTOMEM) != 0 &&
		    v3d_rd(v, V3D_BPOS) == 0 && *blocks_used < PD_VC4_OVERFLOW_BLOCKS) {
			v3d_wr(v, V3D_BPOA, v->overflow_bus + *blocks_used * PD_VC4_OVERFLOW_BLOCK);
			v3d_wr(v, V3D_BPOS, PD_VC4_OVERFLOW_BLOCK);
			v3d_wr(v, V3D_INTCTL, INT_OUTOMEM);
			(*blocks_used)++;
		}
		cs = v3d_rd(v, cs_reg);
		v->cs_seen |= cs;
		us = ktime_us_delta(ktime_get(), start);
		// a thread that stopped with list left is sent on its way again
		if (us > 100 && (cs & (CTCS_RUN | CTCS_HALTED)) == CTCS_HALTED && v3d_rd(v, ca_reg) != end &&
		    kicks < JOB_MAX_KICKS) {
			v3d_wr(v, cs_reg, CTCS_HALTED);
			kicks++;
			v->kicks++;
		}
		if (us > JOB_TIMEOUT_MS * 1000)
			return -ETIMEDOUT;
		// a sleep here overshoots a job that takes a few milliseconds, so those are spun on
		if (us < 8000)
			udelay(2);
		else
			usleep_range(50, 100);
	}
}

static int
job_run_once(struct pd_vc4_dev *v, const struct vc4_exec_info *exec)
{
	unsigned int blocks_used = 0;
	ktime_t start;
	int error;

	dsb_sy();		// the lists and buffers written through write-combining reach memory first
	v->cs_seen = 0;
	threads_reset(v);
	v3d_wr(v, V3D_L2CACTL, L2CACTL_CLEAR | L2CACTL_ENABLE);
	v3d_wr(v, V3D_SLCACTL, SLCACTL_ALL);
	v3d_wr(v, V3D_BPOS, 0);
	v3d_wr(v, V3D_INTCTL, INT_ALL);
	v3d_wr(v, V3D_BFC, 1);		// writing 1 clears the counts
	v3d_wr(v, V3D_RFC, 1);

	start = ktime_get();
	if (exec->ct0ca != exec->ct0ea) {
		v3d_wr(v, V3D_CT0CA, exec->ct0ca);
		v3d_wr(v, V3D_CT0EA, exec->ct0ea);
		error = job_wait(v, V3D_BFC, V3D_CT0CS, V3D_CT0CA, exec->ct0ea, &blocks_used);
		if (error != 0) {
			job_dump(v, "binning failed");
			return error;
		}
	}
	v->us_bin += ktime_us_delta(ktime_get(), start);
	start = ktime_get();
	v3d_wr(v, V3D_CT1CA, exec->ct1ca);
	v3d_wr(v, V3D_CT1EA, exec->ct1ea);
	error = job_wait(v, V3D_RFC, V3D_CT1CS, V3D_CT1CA, exec->ct1ea, &blocks_used);
	if (error != 0) {
		job_dump(v, "rendering failed");
		return error;
	}
	v->us_render += ktime_us_delta(ktime_get(), start);
	dsb_sy();
	return 0;
}

// the caller holds job_lock. The lists and tile memory are set up again by each run, so a job that hung is run again
int
pd_vc4_hw_run(struct pd_vc4_dev *v, const struct vc4_exec_info *exec)
{
	int error = -EIO;

	for (unsigned int attempt = 0; attempt < JOB_ATTEMPTS && error != 0; attempt++) {
		if (attempt != 0)
			v->retries++;
		error = job_run_once(v, exec);
		if (error != 0) {
			threads_reset(v);
			power_cycle(v);
		}
	}
	if (error != 0)
		v->lost_jobs++;
	else
		v->done_jobs++;
	if (v->done_jobs <= 8 || (v->done_jobs + v->lost_jobs) % 100 == 0)
		dev_info(&v->pdev->dev, "vc4: %u jobs done, %u lost, %u retries, %u restarts of a halted thread, status 0x%x\n",
		    v->done_jobs, v->lost_jobs, v->retries, v->kicks, v->cs_seen);
	if ((v->done_jobs + v->lost_jobs) % 100 == 0) {
		u64 wall = ktime_us_delta(ktime_get(), v->report_at);

		dev_info(&v->pdev->dev, "vc4: per job, us: flush %llu, bin %llu, render %llu, all else %llu; %llu KB "
		    "flushed\n", v->us_flush / 100, v->us_bin / 100, v->us_render / 100,
		    (wall - v->us_flush - v->us_bin - v->us_render - v->us_vsync) / 100, v->flushed_bytes / 100 / 1024);
		dev_info(&v->pdev->dev, "vc4: %llu us a job spent waiting for the vertical blank\n", v->us_vsync / 100);
		v->us_flush = v->us_bin = v->us_render = v->us_vsync = v->flushed_bytes = 0;
		v->report_at = ktime_get();
	}
	return error;
}
