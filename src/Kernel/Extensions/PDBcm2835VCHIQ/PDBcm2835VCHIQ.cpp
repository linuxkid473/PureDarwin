// PDBcm2835VCHIQ.cpp - VCHIQ, the VideoCore firmware's message queue, as the ARM (slave) side
// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MIT
//
// The video decoder of the VideoCore IV ("mmal") and its display compositor ("DISP") are only reachable through
// firmware services carried by VCHIQ. This driver gives them to user space as /dev/pdvchiq, one service for each open
// of it: messages both ways and bulk transfers. It runs no thread and takes no interrupt: what the firmware queued is
// taken in while an ioctl waits.
//
// The protocol (shared memory layout, message types, doorbells) follows FreeBSD's sys/contrib/vchiq,
// Copyright (c) 2010-2012 Broadcom, used under its BSD-3-Clause licence. Nothing of the GPL-2.0 Linux driver was read.
// Nothing is touched until the device is first opened, so a boot without a user of it is as before.

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include <libkern/OSAtomic.h>

extern "C" {
#include <sys/conf.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <miscfs/devfs/devfs.h>
}

#include "pd_vchiq.h"

#define VLOG(...)	IOLog("PDVCHIQ: " __VA_ARGS__)

static const uint64_t kMboxPhys = 0x3F00B000ULL;	// mailboxes and doorbells share the page
static const uint32_t kMboxSize = 0x1000;
static const uint32_t kBell0 = 0x840;			// rung by the VideoCore, cleared by reading
static const uint32_t kBell2 = 0x848;			// writing rings the VideoCore
static const uint32_t kMbox0Read = 0x880, kMbox0Peek = 0x890, kMbox0Status = 0x898;
static const uint32_t kMbox1Write = 0x8A0, kMbox1Status = 0x8B8;
static const uint32_t kMboxFull = 0x80000000u, kMboxEmpty = 0x40000000u;
static const uint32_t kMboxChanVchiq = 3;

#define SLOT_SIZE		4096u
#define MAX_SLOTS		128
#define SLOTS_PER_SIDE		64
#define DATA_SLOTS_PER_SIDE	32
#define SLOT_QUEUE_MASK		(SLOTS_PER_SIDE - 1)
#define DEBUG_ENTRIES		11
#define VCHIQ_VERSION		8
#define VCHIQ_VERSION_MIN	3
#define MAGIC			PDVCHIQ_FOURCC('V', 'C', 'H', 'I')

enum {
	MSG_PADDING, MSG_CONNECT, MSG_OPEN, MSG_OPENACK, MSG_CLOSE, MSG_DATA, MSG_BULK_RX, MSG_BULK_TX,
	MSG_BULK_RX_DONE, MSG_BULK_TX_DONE,
};

#define MSGID(type, src, dst)	((uint32_t)(type) << 24 | (uint32_t)(src) << 12 | (uint32_t)(dst))

struct remote_event {
	int32_t armed, fired;
	uint32_t event;
};

struct shared_state {
	int32_t initialised, slot_first, slot_last, slot_sync;
	remote_event trigger;
	int32_t tx_pos;
	remote_event recycle;
	int32_t slot_queue_recycle;
	remote_event sync_trigger, sync_release;
	int32_t slot_queue[SLOTS_PER_SIDE];
	int32_t debug[DEBUG_ENTRIES];
};

struct slot_zero {
	int32_t magic;
	int16_t version, version_min;
	int32_t slot_zero_size, slot_size, max_slots, max_slots_per_side;
	int32_t platform_data[2];
	shared_state master, slave;
	struct { int16_t use_count, release_count; } slots[MAX_SLOTS];
};

static_assert(sizeof(shared_state) == 372, "the firmware's layout");
static_assert(sizeof(slot_zero) == 1288, "the firmware's layout");

struct header {
	uint32_t msgid, size;
};

// the slot memory: slot zero, the data slots, one page of receive fragments, one of page list
static const uint32_t kSlots = 1 + 2 * DATA_SLOTS_PER_SIDE;
static const uint32_t kFragmentOff = kSlots * SLOT_SIZE;
static const uint32_t kPagelistOff = kFragmentOff + SLOT_SIZE;
static const uint32_t kMemSize = kPagelistOff + SLOT_SIZE;

#define QUEUE_LEN	96
#define QUEUE_MSG	512
#define CLIENTS		4	// the compositor, a video player and two to spare

struct queued {
	uint32_t size;
	uint8_t data[QUEUE_MSG];
};

// one open of the device and the service it has open
struct client {
	bool used;
	bool openAcked, closeAcked;
	uint32_t localPort, remotePort;
	uint16_t peerVersion;
	queued *queue;
	uint32_t head, count;
};

static inline void
dsb_sy(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

class PDBcm2835VCHIQ : public IOService
{
	OSDeclareDefaultStructors(PDBcm2835VCHIQ)

public:
	virtual bool start(IOService *provider) override;

	int devOpen(int slot);
	void devClose(int slot);
	int devIoctl(int slot, u_long cmd, void *data);

private:
	static void nodeThread(void *arg, wait_result_t wr);
	int connect(void);
	int openService(client *c, const pdvchiq_open *o);
	void closeService(client *c);
	int receive(client *c, pdvchiq_io *io);
	int queueMessage(uint32_t msgid, const void *data, uint32_t size);
	void pump(void);
	void handle(const header *h);
	void signalRemote(volatile remote_event *ev);
	void releaseRxSlot(void);
	int waitFor(volatile bool *flag, uint32_t ms);
	int bulk(client *c, bool toVideoCore, const pdvchiq_io *io);
	uint32_t bus(uint32_t off) const { return (fMemPhys + off) | 0xC0000000u; }
	uint32_t rd(uint32_t off) const { return *(volatile uint32_t *)(fRegs + off); }
	void wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(fRegs + off) = v; }

	IOLock *fLock;
	IOMemoryMap *fRegMap;
	volatile uint8_t *fRegs;
	IOBufferMemoryDescriptor *fMem, *fBulk;
	uint8_t *fVirt, *fBulkVirt;
	uint32_t fMemPhys, fBulkPhys;
	volatile slot_zero *fZero;
	uint32_t fCacheLine;

	bool fStarted, fDead;
	uint32_t fTxPos, fRxPos;
	int32_t fRxSlot;
	volatile bool fConnected, fBulkDone;
	int32_t fBulkActual;
	uint32_t fNextPort;
	client fClients[CLIENTS];
};

OSDefineMetaClassAndStructors(PDBcm2835VCHIQ, IOService)

static PDBcm2835VCHIQ *gVchiq;

static int
vchiq_dev_open(dev_t dev, int, int, struct proc *)
{
	return gVchiq != NULL ? gVchiq->devOpen(minor(dev)) : ENXIO;
}

static int
vchiq_dev_close(dev_t dev, int, int, struct proc *)
{
	if (gVchiq != NULL)
		gVchiq->devClose(minor(dev));
	return 0;
}

static int
vchiq_dev_ioctl(dev_t dev, u_long cmd, caddr_t data, int, struct proc *)
{
	return gVchiq != NULL ? gVchiq->devIoctl(minor(dev), cmd, data) : ENXIO;
}

// devfs asks for a minor at each open of the node, and says when it is free again
static int gSlots;

static int
vchiq_clone(dev_t dev, int action)
{
	if (action == DEVFS_CLONE_ALLOC) {
		for (int i = 0; i < CLIENTS; i++)
			if ((OSBitOrAtomic(1 << i, &gSlots) & (1 << i)) == 0)
				return i;
		return -1;
	}
	OSBitAndAtomic(~(1u << minor(dev)), &gSlots);
	return 0;
}

static const struct cdevsw vchiq_cdevsw = {
	.d_open = vchiq_dev_open,
	.d_close = vchiq_dev_close,
	.d_read = eno_rdwrt,
	.d_write = eno_rdwrt,
	.d_ioctl = vchiq_dev_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_ttys = NULL,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_reserved_1 = eno_getc,
	.d_reserved_2 = eno_putc,
	.d_type = 0,
};

bool
PDBcm2835VCHIQ::start(IOService *provider)
{
	uint32_t off = 0;

	if (!IOService::start(provider))
		return false;
	if ((PE_parse_boot_argn("pdvchiq", &off, sizeof(off)) && off == 0) || gVchiq != NULL)
		return false;

	fLock = IOLockAlloc();
	OSData *line = OSDynamicCast(OSData, provider->getProperty("cache-line-size"));
	fCacheLine = 64;
	if (line != NULL && line->getLength() >= 4) {
		uint32_t be = *(const uint32_t *)line->getBytesNoCopy();
		fCacheLine = OSSwapBigToHostInt32(be);
	}
	if (fCacheLine != 32 && fCacheLine != 64)
		fCacheLine = 64;

	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(kMboxPhys, kMboxSize, kIODirectionOutIn);
	if (d != NULL) {
		fRegMap = d->map(kIOMapAnywhere | kIOMapInhibitCache);
		d->release();
	}
	// taken now: contiguous memory is hard to come by later. Uncached (Normal Non-Cacheable) and below 1 GiB, the
	// VideoCore reads and writes both by bus address
	const IOOptionBits opts = kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache;
	fMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, opts, kMemSize, 0x3FFFF000ULL);
	// bulk data is cached, unlike the slots: whole pictures are copied out of it, and reading uncached memory ran at
	// 56 MB/s. bulk() cleans and invalidates around each transfer, the VideoCore does not see the ARM's caches
	fBulk = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, PDVCHIQ_MAX_BULK, 0x3FFFF000ULL);
	if (fLock == NULL || fRegMap == NULL || fMem == NULL || fBulk == NULL) {
		VLOG("no memory or registers\n");
		return false;
	}
	fRegs = (volatile uint8_t *)fRegMap->getVirtualAddress();
	fVirt = (uint8_t *)fMem->getBytesNoCopy();
	fMemPhys = (uint32_t)fMem->getPhysicalAddress();
	fBulkVirt = (uint8_t *)fBulk->getBytesNoCopy();
	fBulkPhys = (uint32_t)fBulk->getPhysicalAddress();

	// matching happens before BSD can take a device node, and start must not wait for it
	thread_t th;

	gVchiq = this;
	retain();
	if (kernel_thread_start(&PDBcm2835VCHIQ::nodeThread, this, &th) != KERN_SUCCESS) {
		release();
		gVchiq = NULL;
		return false;
	}
	thread_deallocate(th);
	registerService();
	return true;
}

void
PDBcm2835VCHIQ::nodeThread(void *arg, wait_result_t)
{
	PDBcm2835VCHIQ *self = (PDBcm2835VCHIQ *)arg;
	OSDictionary *bsd = IOService::resourceMatching("IOBSD");

	if (bsd != NULL) {
		IOService *found = IOService::waitForMatchingService(bsd, UINT64_MAX);

		OSSafeReleaseNULL(found);
		bsd->release();
	}
	int major = cdevsw_add(-1, &vchiq_cdevsw);
	void *node = NULL;

	for (int i = 0; major >= 0 && node == NULL && i < 120; i++) {
		node = devfs_make_node_clone(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, vchiq_clone, "pdvchiq");
		if (node == NULL)
			IOSleep(500);
	}
	if (node == NULL)
		VLOG("cannot make /dev/pdvchiq (major %d)\n", major);
	else
		VLOG("/dev/pdvchiq ready, cache line %u\n", self->fCacheLine);
	self->release();
	thread_terminate(current_thread());
}

// tells the firmware where the shared memory is, once per boot, and waits for its CONNECT
int
PDBcm2835VCHIQ::connect(void)
{
	if (fDead)
		return EIO;
	if (fStarted)
		return fConnected ? 0 : EIO;

	bzero(fVirt, kMemSize);
	fZero = (volatile slot_zero *)fVirt;
	fZero->magic = MAGIC;
	fZero->version = VCHIQ_VERSION;
	fZero->version_min = VCHIQ_VERSION_MIN;
	fZero->slot_zero_size = sizeof(slot_zero);
	fZero->slot_size = SLOT_SIZE;
	fZero->max_slots = MAX_SLOTS;
	fZero->max_slots_per_side = SLOTS_PER_SIDE;
	fZero->platform_data[0] = (int32_t)bus(kFragmentOff);
	fZero->platform_data[1] = 1;
	fZero->master.slot_sync = 1;
	fZero->master.slot_first = 2;
	fZero->master.slot_last = DATA_SLOTS_PER_SIDE;
	fZero->slave.slot_sync = 1 + DATA_SLOTS_PER_SIDE;
	fZero->slave.slot_first = 2 + DATA_SLOTS_PER_SIDE;
	fZero->slave.slot_last = 2 * DATA_SLOTS_PER_SIDE;

	volatile shared_state *local = &fZero->slave;
	uint32_t n = 0;
	for (int32_t i = local->slot_first; i <= local->slot_last; i++)
		local->slot_queue[n++] = i;
	local->slot_queue_recycle = (int32_t)n;
	local->tx_pos = 0;
	local->sync_release.fired = 1;
	((volatile header *)(fVirt + local->slot_sync * SLOT_SIZE))->msgid = MSGID(MSG_PADDING, 0, 0);
	local->debug[0] = DEBUG_ENTRIES;
	local->initialised = 1;
	fTxPos = fRxPos = 0;
	fRxSlot = -1;
	dsb_sy();

	for (int i = 0; (rd(kMbox1Status) & kMboxFull) != 0; i++) {
		if (i > 1000)
			return EBUSY;
		IODelay(100);
	}
	wr(kMbox1Write, bus(0) | kMboxChanVchiq);
	fStarted = true;
	IOSleep(20);
	// an answer on this channel, should the firmware send one, must not stay in the way of the property channel's users
	if ((rd(kMbox0Status) & kMboxEmpty) == 0 && (rd(kMbox0Peek) & 0xf) == kMboxChanVchiq)
		(void)rd(kMbox0Read);

	for (int i = 0; fZero->master.initialised == 0; i++) {
		if (i > 100) {
			VLOG("the firmware did not take up the slots (is this start.elf?)\n");
			fDead = true;
			return EIO;
		}
		IOSleep(10);
	}
	int error = queueMessage(MSGID(MSG_CONNECT, 0, 0), NULL, 0);
	if (error == 0)
		error = waitFor(&fConnected, 1000);
	if (error != 0) {
		VLOG("no CONNECT from the firmware: %d (master tx_pos %d)\n", error, fZero->master.tx_pos);
		fDead = true;
		return EIO;
	}
	VLOG("connected, firmware version %d\n", fZero->version);
	return 0;
}

void
PDBcm2835VCHIQ::signalRemote(volatile remote_event *ev)
{
	dsb_sy();
	ev->fired = 1;
	dsb_sy();
	if (ev->armed)
		wr(kBell2, 0);
}

int
PDBcm2835VCHIQ::queueMessage(uint32_t msgid, const void *data, uint32_t size)
{
	const uint32_t stride = (size + sizeof(header) + 7) & ~7u;
	volatile shared_state *local = &fZero->slave;
	uint32_t space = SLOT_SIZE - (fTxPos & (SLOT_SIZE - 1));

	if (stride > SLOT_SIZE)
		return EMSGSIZE;
	// room in the next slot, which the firmware gives back by moving slot_queue_recycle on
	const uint32_t first = stride > space ? fTxPos + space : fTxPos;
	if ((first & (SLOT_SIZE - 1)) == 0) {
		for (int i = 0; (int32_t)(first / SLOT_SIZE) >= local->slot_queue_recycle; i++) {
			if (i > 1000) {
				VLOG("the firmware returns no slots\n");
				return ETIMEDOUT;
			}
			signalRemote(&fZero->master.trigger);
			pump();
			IOSleep(1);
		}
	}
	if (stride > space) {
		int32_t cur = local->slot_queue[(fTxPos / SLOT_SIZE) & SLOT_QUEUE_MASK];
		volatile header *pad = (volatile header *)(fVirt + cur * SLOT_SIZE + (fTxPos & (SLOT_SIZE - 1)));

		pad->msgid = MSGID(MSG_PADDING, 0, 0);
		pad->size = space - sizeof(header);
		fTxPos += space;
	}
	int32_t slot = local->slot_queue[(fTxPos / SLOT_SIZE) & SLOT_QUEUE_MASK];
	uint8_t *at = fVirt + slot * SLOT_SIZE + (fTxPos & (SLOT_SIZE - 1));
	volatile header *h = (volatile header *)at;

	if (size != 0)
		memcpy(at + sizeof(header), data, size);
	h->size = size;
	h->msgid = msgid;
	fTxPos += stride;
	dsb_sy();
	local->tx_pos = (int32_t)fTxPos;
	signalRemote(&fZero->master.trigger);
	return 0;
}

void
PDBcm2835VCHIQ::handle(const header *h)
{
	const uint32_t type = h->msgid >> 24, src = (h->msgid >> 12) & 0xfff, dst = h->msgid & 0xfff;
	const uint8_t *body = (const uint8_t *)(h + 1);

	if (type == MSG_CONNECT) {
		fConnected = true;
		return;
	}
	if (type == MSG_PADDING)
		return;
	if (type == MSG_BULK_RX_DONE || type == MSG_BULK_TX_DONE) {
		fBulkActual = h->size >= 4 ? *(const int32_t *)body : -1;
		fBulkDone = true;
		return;
	}
	client *c = NULL;
	for (int i = 0; i < CLIENTS && c == NULL; i++)
		if (fClients[i].used && fClients[i].localPort == dst)
			c = &fClients[i];
	if (c == NULL)
		return;
	switch (type) {
	case MSG_OPENACK:
		c->remotePort = src;
		c->peerVersion = h->size >= 2 ? *(const uint16_t *)body : 0;
		c->openAcked = true;
		break;
	case MSG_CLOSE:
		// the answer to ours, a refusal of an OPEN, or the firmware closing on its own
		c->closeAcked = true;
		break;
	case MSG_DATA:
		if (src == c->remotePort && h->size <= QUEUE_MSG && c->count < QUEUE_LEN) {
			queued *q = &c->queue[(c->head + c->count++) % QUEUE_LEN];

			q->size = h->size;
			memcpy(q->data, body, h->size);
		} else {
			VLOG("message dropped: %u bytes, %u waiting\n", h->size, c->count);
		}
		break;
	}
}

void
PDBcm2835VCHIQ::releaseRxSlot(void)
{
	volatile shared_state *remote = &fZero->master;
	int32_t at = remote->slot_queue_recycle;

	dsb_sy();
	remote->slot_queue[at & SLOT_QUEUE_MASK] = fRxSlot;
	remote->slot_queue_recycle = at + 1;
	signalRemote(&remote->recycle);
}

// takes in everything the firmware has queued. Data messages are copied out, so a slot goes straight back
void
PDBcm2835VCHIQ::pump(void)
{
	volatile shared_state *remote = &fZero->master;
	volatile shared_state *local = &fZero->slave;

	(void)rd(kBell0);
	// armed: the firmware rings whenever it sets one of these, which is of no use to a poller but costs nothing
	local->trigger.armed = local->recycle.armed = 1;
	local->trigger.fired = local->recycle.fired = 0;
	dsb_sy();
	const uint32_t end = (uint32_t)remote->tx_pos;
	while (fRxPos != end) {
		if (fRxSlot < 0)
			fRxSlot = remote->slot_queue[(fRxPos / SLOT_SIZE) & SLOT_QUEUE_MASK];
		if (fRxSlot <= 0 || fRxSlot >= (int32_t)kSlots) {
			VLOG("bad receive slot %d\n", fRxSlot);
			fDead = true;
			return;
		}
		const header *h = (const header *)(fVirt + fRxSlot * SLOT_SIZE + (fRxPos & (SLOT_SIZE - 1)));
		const uint32_t size = h->size;

		if (size > SLOT_SIZE - sizeof(header) - (fRxPos & (SLOT_SIZE - 1))) {
			VLOG("message of %u bytes overruns its slot\n", size);
			fDead = true;
			return;
		}
		dsb_sy();
		handle(h);
		fRxPos += (size + sizeof(header) + 7) & ~7u;
		if ((fRxPos & (SLOT_SIZE - 1)) == 0) {
			releaseRxSlot();
			fRxSlot = -1;
		}
	}
}

int
PDBcm2835VCHIQ::waitFor(volatile bool *flag, uint32_t ms)
{
	uint64_t deadline;

	clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
	for (uint32_t spins = 0;; spins++) {
		pump();
		if (fDead)
			return EIO;
		if (*flag)
			return 0;
		if (mach_absolute_time() > deadline)
			return ETIMEDOUT;
		// short waits are spun through, a sleep overshoots them
		if (spins < 200)
			IODelay(20);
		else
			IOSleep(1);
	}
}

int
PDBcm2835VCHIQ::openService(client *c, const pdvchiq_open *o)
{
	struct { uint32_t fourcc; int32_t client_id; int16_t version, version_min; } open = {
		o->fourcc, 1, (int16_t)o->version, (int16_t)o->version_min,
	};
	int error;

	if (c->remotePort != 0)
		return EBUSY;
	if ((error = connect()) != 0)
		return error;
	// a new port each time: nothing late for an earlier user arrives at this one
	c->localPort = fNextPort = fNextPort % 4000 + 1;
	c->openAcked = c->closeAcked = false;
	c->head = c->count = 0;
	if ((error = queueMessage(MSGID(MSG_OPEN, c->localPort, 0), &open, sizeof(open))) != 0)
		return error;
	uint64_t deadline;
	clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
	while (!c->openAcked && !c->closeAcked && !fDead && mach_absolute_time() < deadline) {
		pump();
		IOSleep(1);
	}
	if (!c->openAcked) {
		VLOG("open of %c%c%c%c %s\n", o->fourcc >> 24, (o->fourcc >> 16) & 0xff, (o->fourcc >> 8) & 0xff,
		    o->fourcc & 0xff, c->closeAcked ? "refused" : "not answered");
		return c->closeAcked ? ECONNREFUSED : ETIMEDOUT;
	}
	VLOG("service open, port %u to %u, its version %u\n", c->localPort, c->remotePort, c->peerVersion);
	return 0;
}

void
PDBcm2835VCHIQ::closeService(client *c)
{
	if (c->remotePort == 0 || fDead)
		return;
	if (!c->closeAcked && queueMessage(MSGID(MSG_CLOSE, c->localPort, c->remotePort), NULL, 0) == 0)
		(void)waitFor(&c->closeAcked, 1000);
	c->remotePort = 0;
}

// the VideoCore copies to or from one physically contiguous buffer of ours, described to it by a page list
int
PDBcm2835VCHIQ::bulk(client *c, bool toVideoCore, const pdvchiq_io *io)
{
	const uint32_t len = io->len;
	volatile uint32_t *list = (volatile uint32_t *)(fVirt + kPagelistOff);
	const uint32_t tail = len & (fCacheLine - 1);
	int error;

	if (len == 0 || len > PDVCHIQ_MAX_BULK)
		return EINVAL;
	if (toVideoCore && (error = copyin((user_addr_t)io->buf, fBulkVirt, len)) != 0)
		return error;
	// { u32 length; u16 type; u16 offset; u32 addrs[] }: one run of pages, its count less one in the low bits.
	// A receive that ends inside a cache line has that line delivered to the fragment buffer instead
	list[0] = len;
	list[1] = toVideoCore ? 0 : (tail != 0 ? 2 : 1);
	list[2] = (fBulkPhys | 0xC0000000u) + ((len + PAGE_SIZE - 1) / PAGE_SIZE - 1);
	uint32_t msg[2] = { bus(kPagelistOff), len };

	// writes back what is to be sent, and leaves no line that could later be evicted over what arrives
	fBulk->performOperation(kIOMemoryIncoherentIOFlush, 0, len);
	fBulkDone = false;
	dsb_sy();
	error = queueMessage(MSGID(toVideoCore ? MSG_BULK_TX : MSG_BULK_RX, c->localPort, c->remotePort), msg, sizeof(msg));
	if (error != 0)
		return error;
	if ((error = waitFor(&fBulkDone, io->timeout_ms)) != 0) {
		// the firmware may still write to the buffer: nothing more is safe until a reboot
		VLOG("bulk %s of %u bytes did not finish\n", toVideoCore ? "send" : "receive", len);
		fDead = true;
		return error;
	}
	if (fBulkActual < 0)
		return EIO;
	if (!toVideoCore) {
		// drops what the cpu may have fetched ahead while the VideoCore was writing
		fBulk->performOperation(kIOMemoryIncoherentIOFlush, 0, len);
		dsb_sy();
		if (tail != 0)
			memcpy(fBulkVirt + len - tail, fVirt + kFragmentOff + fCacheLine, tail);
		return copyout(fBulkVirt, (user_addr_t)io->buf, len);
	}
	return 0;
}

int
PDBcm2835VCHIQ::devOpen(int slot)
{
	int error = 0;

	if (slot < 0 || slot >= CLIENTS)
		return ENXIO;
	queued *queue = (queued *)IOMalloc(sizeof(queued) * QUEUE_LEN);
	if (queue == NULL)
		return ENOMEM;
	IOLockLock(fLock);
	client *c = &fClients[slot];
	if (c->used) {
		error = EBUSY;
	} else {
		bzero(c, sizeof(*c));
		c->used = true;
		c->queue = queue;
		queue = NULL;
	}
	IOLockUnlock(fLock);
	if (queue != NULL)
		IOFree(queue, sizeof(queued) * QUEUE_LEN);
	return error;
}

void
PDBcm2835VCHIQ::devClose(int slot)
{
	if (slot < 0 || slot >= CLIENTS)
		return;
	IOLockLock(fLock);
	client *c = &fClients[slot];
	queued *queue = c->used ? c->queue : NULL;
	if (c->used)
		closeService(c);
	bzero(c, sizeof(*c));
	IOLockUnlock(fLock);
	if (queue != NULL)
		IOFree(queue, sizeof(queued) * QUEUE_LEN);
}

// the caller holds the lock, which is let go while sleeping so that the other services go on
int
PDBcm2835VCHIQ::receive(client *c, pdvchiq_io *io)
{
	uint64_t deadline;

	clock_interval_to_deadline(io->timeout_ms, kMillisecondScale, &deadline);
	for (uint32_t spins = 0;; spins++) {
		pump();
		if (c->count != 0)
			break;
		if (fDead)
			return EIO;
		if (c->closeAcked)
			return ECONNRESET;
		if (mach_absolute_time() > deadline)
			return ETIMEDOUT;
		if (spins < 200) {
			IODelay(20);
		} else {
			IOLockUnlock(fLock);
			IOSleep(1);
			IOLockLock(fLock);
		}
	}
	queued *q = &c->queue[c->head];

	if (q->size > io->len)
		return EMSGSIZE;
	int error = copyout(q->data, (user_addr_t)io->buf, q->size);
	if (error == 0) {
		io->len = q->size;
		c->head = (c->head + 1) % QUEUE_LEN;
		c->count--;
	}
	return error;
}

int
PDBcm2835VCHIQ::devIoctl(int slot, u_long cmd, void *data)
{
	pdvchiq_io *io = (pdvchiq_io *)data;
	int error = 0;

	if (slot < 0 || slot >= CLIENTS)
		return ENXIO;
	IOLockLock(fLock);
	client *c = &fClients[slot];
	if (fDead) {
		error = EIO;
	} else if (cmd == PDVCHIQ_OPEN) {
		error = openService(c, (const pdvchiq_open *)data);
	} else if (c->remotePort == 0) {
		error = ENOTCONN;
	} else if (cmd == PDVCHIQ_SEND) {
		uint8_t buf[QUEUE_MSG];

		if (io->len > sizeof(buf))
			error = EMSGSIZE;
		else if ((error = copyin((user_addr_t)io->buf, buf, io->len)) == 0)
			error = queueMessage(MSGID(MSG_DATA, c->localPort, c->remotePort), buf, io->len);
	} else if (cmd == PDVCHIQ_RECV) {
		error = receive(c, io);
	} else if (cmd == PDVCHIQ_BULK_TX || cmd == PDVCHIQ_BULK_RX) {
		error = bulk(c, cmd == PDVCHIQ_BULK_TX, io);
	} else if (cmd == PDVCHIQ_CMD_BULK_TX || cmd == PDVCHIQ_CMD_BULK_RX) {
		// the lock is held from the command to the end of its transfer
		const pdvchiq_bulk_cmd *both = (const pdvchiq_bulk_cmd *)data;
		uint8_t buf[QUEUE_MSG];

		if (both->msg.len > sizeof(buf) || both->data.len == 0 || both->data.len > PDVCHIQ_MAX_BULK)
			error = EINVAL;
		else if ((error = copyin((user_addr_t)both->msg.buf, buf, both->msg.len)) == 0 &&
		         (error = queueMessage(MSGID(MSG_DATA, c->localPort, c->remotePort), buf, both->msg.len)) == 0)
			error = bulk(c, cmd == PDVCHIQ_CMD_BULK_TX, &both->data);
	} else {
		error = ENOTTY;
	}
	IOLockUnlock(fLock);
	return error;
}
