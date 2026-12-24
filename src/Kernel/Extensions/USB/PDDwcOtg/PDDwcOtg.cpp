// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
// See PDDwcOtg.h. Design: one kernel thread owns the controller and does everything synchronously by polling the
// channel interrupt registers (no interrupt plumbing, the GPU-IRQ-9 line is left masked). Transfers run in the core's
// internal DMA mode through an uncached DMA page, with ARM physical addresses turned into VideoCore bus addresses
// (uncached alias 0xC0000000, BCM2835 datasheet 1.2.3/1.2.4).
#include "PDDwcOtg.h"
#include "PDDwcOtgHID.h"
#include "dwc_otgreg.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <string.h>

#define super IOService
OSDefineMetaClassAndStructors(PDDwcOtg, IOService)

// ARM physical addresses on the BCM2837: peripherals at 0x3F000000, so the USB block (bus 0x7E980000) is here
static const uint32_t kUsbPhys   = 0x3F980000;
static const uint32_t kUsbSize   = 0x10000;
static const uint32_t kMboxPhys  = 0x3F00B880;   // VideoCore mailbox 0 (bus 0x7E00B880)
static const uint32_t kMboxSize  = 0x40;

// layout of the uncached DMA page set (16 KiB, below 1 GiB)
static const uint32_t kOffSetup  = 0x000;        // 8 byte setup packet
static const uint32_t kOffCtl    = 0x040;        // control data stage, 0x400 bytes
static const uint32_t kOffPipe   = 0x800;        // interrupt-IN buffers, 0x40 each
static const uint32_t kOffMbox   = 0xC00;        // mailbox property message, 16-byte aligned

#define PD_LOG(...) IOLog("PDDwcOtg: " __VA_ARGS__)

// the DMA buffer is Normal memory and the controller is outside the inner shareable domain
static inline void
dmaBarrier(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

uint64_t
PDDwcOtg::nowMs(void)
{
	uint64_t abs, ns;

	clock_get_uptime(&abs);
	absolutetime_to_nanoseconds(abs, &ns);
	return ns / 1000000ULL;
}

void
PDDwcOtg::sleepMs(uint32_t ms)
{
	IOSleep(ms);
}

uint32_t
PDDwcOtg::busAddr(uint32_t dmaOff) const
{
	// an ARM RAM address as the VideoCore bus sees it: the uncached alias (BCM2835 datasheet 1.2.3)
	return ((fDmaPhys + dmaOff) & 0x3FFFFFFFU) | 0xC0000000U;
}

// ---------------------------------------------------------------------------------------------------------------------
// start / thread
// ---------------------------------------------------------------------------------------------------------------------

bool
PDDwcOtg::mapAll(IOService *provider)
{
	IOMemoryDescriptor *d;

	(void)provider;
	d = IOMemoryDescriptor::withPhysicalAddress(kUsbPhys, kUsbSize, kIODirectionOutIn);
	if (d == NULL)
		return false;
	fRegMap = d->map(kIOMapAnywhere | kIOMapInhibitCache);
	d->release();
	if (fRegMap == NULL)
		return false;
	fRegs = (volatile uint8_t *)fRegMap->getVirtualAddress();

	d = IOMemoryDescriptor::withPhysicalAddress(kMboxPhys, kMboxSize, kIODirectionOutIn);
	if (d == NULL)
		return false;
	fMboxMap = d->map(kIOMapAnywhere | kIOMapInhibitCache);
	d->release();
	if (fMboxMap == NULL)
		return false;
	fMbox = (volatile uint8_t *)fMboxMap->getVirtualAddress();

	// uncached and physically contiguous below 1 GiB: the controller reads and writes it by bus address.
	// Write-combine (Normal Non-Cacheable), not inhibit (Device): bzero's DC ZVA and unaligned memcpy
	// take an alignment fault on Device memory (seen on a real Pi 3B; QEMU does not fault).
	fDma = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
	    kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMapWriteCombineCache, kDmaSize, 0x3FFFC000ULL);
	if (fDma == NULL)
		return false;
	fDmaVirt = (uint8_t *)fDma->getBytesNoCopy();
	fDmaPhys = (uint32_t)fDma->getPhysicalAddress();
	bzero(fDmaVirt, kDmaSize);
	return true;
}

bool
PDDwcOtg::start(IOService *provider)
{
	thread_t th;

	if (!super::start(provider))
		return false;
	if (!mapAll(provider)) {
		PD_LOG("cannot map the controller\n");
		return false;
	}
	registerService();
	retain();
	if (kernel_thread_start(&PDDwcOtg::threadEntry, this, &th) != KERN_SUCCESS) {
		release();
		return false;
	}
	thread_deallocate(th);
	return true;
}

void
PDDwcOtg::free(void)
{
	OSSafeReleaseNULL(fDma);
	OSSafeReleaseNULL(fMboxMap);
	OSSafeReleaseNULL(fRegMap);
	super::free();
}

void
PDDwcOtg::threadEntry(void *arg, wait_result_t wr)
{
	PDDwcOtg *self = (PDDwcOtg *)arg;

	(void)wr;
	self->threadMain();
	self->release();
	thread_terminate(current_thread());
}

void
PDDwcOtg::threadMain(void)
{
	bzero(fDev, sizeof(fDev));
	bzero(fPipe, sizeof(fPipe));
	fRootDev = NULL;
	fRootConnected = false;
	fNextAddr = 1;
	fNextHubPollMs = 0;
	fNextStatusMs = 0;
	fStatusCount = 0;
	fRootTries = 0;
	fLastHcint = 0;
	fTimeouts = 0;
	fPipeErrors = 0;
	fSplitLost = 0;
	bzero(&fNet, sizeof(fNet));

	if (!powerOnUsb())
		PD_LOG("the firmware did not confirm the USB power-on, going on\n");
	if (!initCore()) {
		PD_LOG("core initialisation failed\n");
		return;
	}
	PD_LOG("host ready, %u channels, waiting for a device on the root port\n", fHostChannels);

	for (;;) {
		pollRoot();
		pollPipes();
		bool moving = pollNet();
		uint64_t now = nowMs();
		if (now >= fNextHubPollMs) {
			for (unsigned i = 0; i < PD_DWC_MAX_DEVICES; i++) {
				if (fDev[i].used && fDev[i].isHub)
					pollHub(&fDev[i]);
			}
			fNextHubPollMs = nowMs() + 250;
		}
		if (nowMs() >= fNextStatusMs) {
			logStatus();
			fNextStatusMs = nowMs() + 5000;
		}
		if (moving)
			IODelay(30);
		else
			sleepMs(1);
	}
}

// one line every five seconds while no HID device has appeared, so a real board's screen shows where it stopped
void
PDDwcOtg::logStatus(void)
{
	unsigned devs = 0, hids = 0;

	for (unsigned i = 0; i < PD_DWC_MAX_DEVICES; i++)
		devs += fDev[i].used ? 1 : 0;
	for (unsigned i = 0; i < PD_DWC_MAX_HID; i++)
		hids += fPipe[i].used ? 1 : 0;
	if (hids >= 2 || fStatusCount >= 60)
		return;
	fStatusCount++;
	PD_LOG("status: HPRT 0x%x HFIR 0x%x HCFG 0x%x GUSBCFG 0x%x devices %u hid %u last HCINT 0x%x timeouts %u\n",
	    rd(DOTG_HPRT), rd(DOTG_HFIR), rd(DOTG_HCFG), rd(DOTG_GUSBCFG), devs, hids, fLastHcint, fTimeouts);
}

// ---------------------------------------------------------------------------------------------------------------------
// controller bring-up
// ---------------------------------------------------------------------------------------------------------------------

// The USB block is powered through the VideoCore: property tag 0x28001 SET_POWER_STATE, device id 3 (USB HCD),
// state bit 0 = on, bit 1 = wait for it (Raspberry Pi firmware wiki, "Mailbox property interface").
// sends the property message at kOffMbox and waits for the answer
bool
PDDwcOtg::mailbox(void)
{
	volatile uint32_t *m = (volatile uint32_t *)(fDmaVirt + kOffMbox);
	const uint32_t msg = (busAddr(kOffMbox) & ~0xFU) | 8;   // channel 8: ARM to VC property tags
	uint64_t t0;

	dmaBarrier();
	t0 = nowMs();
	while (*(volatile uint32_t *)(fMbox + 0x18) & 0x80000000U) {          // status: FULL
		if (nowMs() - t0 > 100)
			return false;
		IODelay(10);
	}
	*(volatile uint32_t *)(fMbox + 0x20) = msg;                            // write
	// The firmware writes its answer into the buffer. Watch that, not only the reply FIFO: PDBcm2835SD uses the same
	// mailbox and can take our reply. Powering USB up takes a real Pi more than 200 ms, and the firmware sets up the
	// core while it does, so the core must not be touched before the answer is there (seen on a Pi 3B).
	t0 = nowMs();
	while (*(volatile uint32_t *)&m[1] == 0) {
		if (nowMs() - t0 > 3000) {
			PD_LOG("no mailbox answer after 3000 ms\n");
			return false;
		}
		IODelay(100);
	}
	// take the reply out of the FIFO only if it is ours (0x10 is the non-destructive peek register)
	for (unsigned i = 0; i < 100; i++) {
		if (!(*(volatile uint32_t *)(fMbox + 0x18) & 0x40000000U) && *(volatile uint32_t *)(fMbox + 0x10) == msg) {
			(void)*(volatile uint32_t *)(fMbox + 0x00);
			break;
		}
		IODelay(10);
	}
	dmaBarrier();
	return m[1] == 0x80000000U;
}

bool
PDDwcOtg::powerOnUsb(void)
{
	volatile uint32_t *m = (volatile uint32_t *)(fDmaVirt + kOffMbox);
	const uint64_t t0 = nowMs();

	m[0] = 8 * 4;
	m[1] = 0;
	m[2] = 0x00028001;
	m[3] = 8;
	m[4] = 8;
	m[5] = 3;
	m[6] = 3;
	m[7] = 0;
	bool ok = mailbox();
	PD_LOG("USB power-on took %llu ms: response 0x%x, state 0x%x\n", nowMs() - t0, m[1], m[6]);
	return ok && (m[6] & 1);
}

// tag 0x00010003, "get board MAC address": the Pi's Ethernet has no EEPROM of its own
bool
PDDwcOtg::boardMac(uint8_t *mac)
{
	volatile uint32_t *m = (volatile uint32_t *)(fDmaVirt + kOffMbox);

	m[0] = 8 * 4;
	m[1] = 0;
	m[2] = 0x00010003;
	m[3] = 8;
	m[4] = 0;
	m[5] = 0;
	m[6] = 0;
	m[7] = 0;
	if (!mailbox() || (m[5] == 0 && (m[6] & 0xFFFF) == 0))
		return false;
	uint32_t lo = m[5], hi = m[6];
	for (unsigned i = 0; i < 4; i++)
		mac[i] = (uint8_t)(lo >> (8 * i));
	mac[4] = (uint8_t)hi;
	mac[5] = (uint8_t)(hi >> 8);
	return true;
}

void
PDDwcOtg::haltChannel(unsigned ch)
{
	uint32_t c = rd(DOTG_HCCHAR(ch));

	if (c & HCCHAR_CHENA) {
		wr(DOTG_HCCHAR(ch), c | HCCHAR_CHENA | HCCHAR_CHDIS);
		for (unsigned i = 0; i < 1000; i++) {
			if (rd(DOTG_HCINT(ch)) & HCINT_CHHLTD)
				break;
			IODelay(10);
		}
	}
	wr(DOTG_HCINT(ch), 0xFFFFFFFFU);
}

bool
PDDwcOtg::flushFifos(void)
{
	wr(DOTG_GRSTCTL, GRSTCTL_TXFIFO(0x10) | GRSTCTL_TXFFLSH);              // all TX FIFOs
	for (unsigned i = 0; i < 1000 && (rd(DOTG_GRSTCTL) & GRSTCTL_TXFFLSH); i++)
		IODelay(10);
	wr(DOTG_GRSTCTL, GRSTCTL_RXFFLSH);
	for (unsigned i = 0; i < 1000 && (rd(DOTG_GRSTCTL) & GRSTCTL_RXFFLSH); i++)
		IODelay(10);
	return true;
}

uint32_t
PDDwcOtg::hprtSafe(void) const
{
	// PRTENA, PRTCONNDET, PRTENCHNG and PRTOVRCURRCHNG are write-1-to-clear: never write them back as read
	return rd(DOTG_HPRT) & ~(HPRT_PRTENA | HPRT_PRTCONNDET | HPRT_PRTENCHNG | HPRT_PRTOVRCURRCHNG);
}

bool
PDDwcOtg::initCore(void)
{
	uint32_t snps = rd(DOTG_GSNPSID);

	PD_LOG("core id 0x%08x, hwcfg2 0x%08x hwcfg3 0x%08x hwcfg4 0x%08x\n", snps, rd(DOTG_GHWCFG2),
	    rd(DOTG_GHWCFG3), rd(DOTG_GHWCFG4));
	if ((snps & 0xFFFFF000U) != 0x4F542000U && (snps & 0xFFFFF000U) != 0x4F543000U) {
		PD_LOG("unexpected core id, not a DesignWare OTG block at 0x%x\n", kUsbPhys);
		return false;
	}
	fHostChannels = (uint8_t)GHWCFG2_NUMHSTCHNL_GET(rd(DOTG_GHWCFG2));
	if (fHostChannels > 16)
		fHostChannels = 16;

	// global interrupts stay off, everything here polls; core soft reset
	wr(DOTG_GAHBCFG, 0);
	wr(DOTG_GINTMSK, 0);
	for (unsigned i = 0; i < 1000 && !(rd(DOTG_GRSTCTL) & GRSTCTL_AHBIDLE); i++)
		IODelay(100);
	wr(DOTG_GRSTCTL, GRSTCTL_CSFTRST);
	for (unsigned i = 0; i < 1000 && (rd(DOTG_GRSTCTL) & GRSTCTL_CSFTRST); i++)
		IODelay(100);
	sleepMs(10);

	// host only: force host mode (the core takes up to 25 ms to switch), no HNP/SRP, keep the PHY settings the reset left
	uint32_t usb = rd(DOTG_GUSBCFG);
	usb &= ~(GUSBCFG_FORCEDEVMODE | GUSBCFG_HNPCAP | GUSBCFG_SRPCAP);
	usb |= GUSBCFG_FORCEHOSTMODE;
	wr(DOTG_GUSBCFG, usb);
	PD_LOG("GUSBCFG 0x%08x (PHY bits kept from the core's reset state)\n", rd(DOTG_GUSBCFG));
	sleepMs(50);

	wr(DOTG_PCGCCTL, 0);                                                   // no power/clock gating

	// FIFO RAM, in dwords: receive 0x400, non-periodic transmit 0x200, periodic transmit 0x200 (of 4096)
	wr(DOTG_GRXFSIZ, 0x400);
	wr(DOTG_GNPTXFSIZ, (0x200U << 16) | 0x400U);
	wr(DOTG_HPTXFSIZ, (0x200U << 16) | 0x600U);
	flushFifos();

	// the PHY is high speed: 30/60 MHz PHY clock select (0), no FS/LS-only mode. HFIR is left at the core's value.
	uint32_t hcfg = rd(DOTG_HCFG);
	hcfg &= ~(HCFG_FSLSSUPP | HCFG_FSLSPCLKSEL_MASK);
	wr(DOTG_HCFG, hcfg);

	// internal DMA. BCM2835 datasheet 15.2: GAHBCFG[4:1] are repurposed on this SoC, [2:1] = inverted max AXI burst
	// length (00 = 4 beats), [4] = wait for outstanding AXI writes before DMA is reported done
	wr(DOTG_GAHBCFG, GAHBCFG_DMAEN | (1U << 4));

	wr(DOTG_GINTSTS, 0xFFFFFFFFU);
	wr(DOTG_HAINTMSK, 0);
	for (unsigned ch = 0; ch < fHostChannels; ch++) {
		haltChannel(ch);
		wr(DOTG_HCINTMSK(ch), 0);
	}

	// power the port
	wr(DOTG_HPRT, hprtSafe() | HPRT_PRTPWR);
	sleepMs(20);
	return true;
}

bool
PDDwcOtg::resetRootPort(uint8_t *speed)
{
	wr(DOTG_HPRT, hprtSafe() | HPRT_PRTRST);
	sleepMs(60);
	wr(DOTG_HPRT, hprtSafe() & ~HPRT_PRTRST);
	for (unsigned i = 0; i < 200; i++) {
		if (rd(DOTG_HPRT) & HPRT_PRTENA)
			break;
		sleepMs(1);
	}
	sleepMs(20);
	uint32_t v = rd(DOTG_HPRT);
	wr(DOTG_HPRT, (v & ~(HPRT_PRTENA)) | HPRT_PRTCONNDET | HPRT_PRTENCHNG);   // acknowledge the change bits
	if (!(v & HPRT_PRTENA) || !(v & HPRT_PRTCONNSTS)) {
		PD_LOG("root port did not come up after reset, HPRT 0x%x\n", v);
		return false;
	}
	*speed = (uint8_t)((v & HPRT_PRTSPD_MASK) >> HPRT_PRTSPD_SHIFT);
	if (*speed == kPDSpeedHigh) {
		// one 125 us microframe in PHY clocks: 60 MHz on an 8-bit UTMI+ interface, 30 MHz on a 16-bit one
		wr(DOTG_HFIR, (rd(DOTG_GUSBCFG) & GUSBCFG_PHYIF) ? 3750 : 7500);
	}
	return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// transactions
// ---------------------------------------------------------------------------------------------------------------------

// Runs one programmed channel to its halt. Returns kResOk when it halted, kResTimeout otherwise.
int
PDDwcOtg::oneRun(unsigned ch, uint32_t hcchar, uint32_t hcsplt, uint32_t hctsiz, uint32_t dmaOff,
    uint32_t timeoutMs, uint32_t *hcintOut, uint32_t *hctsizOut)
{
	haltChannel(ch);
	wr(DOTG_HCINT(ch), 0xFFFFFFFFU);
	wr(DOTG_HCINTMSK(ch), 0);
	wr(DOTG_HCTSIZ(ch), hctsiz);
	wr(DOTG_HCDMA(ch), busAddr(dmaOff));
	wr(DOTG_HCSPLT(ch), hcsplt);
	dmaBarrier();
	wr(DOTG_HCCHAR(ch), (hcchar | HCCHAR_CHENA) & ~HCCHAR_CHDIS);

	uint64_t t0 = nowMs();
	uint32_t h;
	for (;;) {
		h = rd(DOTG_HCINT(ch));
		if (h & HCINT_CHHLTD)
			break;
		if (nowMs() - t0 > timeoutMs) {
			fLastHcint = h;
			fTimeouts++;
			haltChannel(ch);
			*hcintOut = 0;
			*hctsizOut = rd(DOTG_HCTSIZ(ch));
			return kResTimeout;
		}
		IODelay(20);
	}
	dmaBarrier();
	fLastHcint = h;
	*hcintOut = h;
	*hctsizOut = rd(DOTG_HCTSIZ(ch));
	wr(DOTG_HCINT(ch), 0xFFFFFFFFU);
	return kResOk;
}

static inline int
classify(uint32_t h)
{
	if (h & HCINT_XFERCOMPL)
		return 0;                   // kResOk
	if (h & HCINT_STALL)
		return 2;                   // kResStall
	if (h & (HCINT_XACTERR | HCINT_BBLERR | HCINT_FRMOVRUN | HCINT_AHBERR))
		return 3;                   // kResError
	if (h & HCINT_NAK)
		return 1;                   // kResNak
	if (h & HCINT_NYET)
		return 5;                   // kResNyet
	return 3;
}

int
PDDwcOtg::transact(PDDwcDevice *d, uint8_t ep, uint16_t mps, bool in, uint8_t type, uint8_t pid, uint32_t dmaOff,
    uint16_t len, uint16_t *actual, uint32_t timeoutMs, uint8_t *nextPid)
{
	if (d->viaHsHub)
		return splitTransact(d, ep, mps, in, type, pid, dmaOff, len, actual, timeoutMs, nextPid);

	const unsigned ch = (type == kTypeInterrupt) ? 1 : 0;
	uint32_t pkts = len ? (len + mps - 1) / mps : 1;
	uint32_t xfer = in ? pkts * mps : len;       // IN transfers are programmed in whole packets
	uint32_t hcchar = (mps & HCCHAR_MPS_MASK) | ((uint32_t)ep << HCCHAR_EPNUM_SHIFT) |
	    (in ? HCCHAR_EPDIR_IN : 0) | (d->speed == kPDSpeedLow ? HCCHAR_LSPDDEV : 0) |
	    ((uint32_t)type << HCCHAR_EPTYPE_SHIFT) | (1U << HCCHAR_MC_SHIFT) | ((uint32_t)d->addr << HCCHAR_DEVADDR_SHIFT);
	if (type == kTypeInterrupt && !(rd(DOTG_HFNUM) & 1))
		hcchar |= HCCHAR_ODDFRM;                  // the next frame is odd

	int res = kResError;
	for (unsigned attempt = 0; attempt < 4; attempt++) {
		uint32_t h = 0, ts = 0;
		uint32_t hctsiz = ((uint32_t)pid << HCTSIZ_PID_SHIFT) | (pkts << HCTSIZ_PKTCNT_SHIFT) | xfer;

		if (oneRun(ch, hcchar, 0, hctsiz, dmaOff, timeoutMs, &h, &ts) != kResOk)
			return kResTimeout;
		res = classify(h);
		if (res == kResOk) {
			uint32_t left = ts & HCTSIZ_XFERSIZE_MASK;
			if (actual)
				*actual = (uint16_t)(xfer - left);
			if (nextPid)
				*nextPid = (uint8_t)((ts & HCTSIZ_PID_MASK) >> HCTSIZ_PID_SHIFT);
			return kResOk;
		}
		if (res != kResError)
			return res;                           // NAK, STALL: the caller decides
		// a transaction error: try again
	}
	return res;
}

// Spins until the current microframe is uf (0-7 of its frame), at most 2 ms.
bool
PDDwcOtg::waitMicroframe(uint32_t uf)
{
	for (unsigned i = 0; i < 1000; i++) {
		if ((rd(DOTG_HFNUM) & 7) == uf)
			return true;
		IODelay(2);
	}
	return false;
}

// An interrupt IN from a low- or full-speed device behind the hub, one packet. The transfer is periodic: the hub's
// transaction translator runs it in the microframes after the start-split and holds the answer only briefly, after
// which the report is gone, though the device saw it accepted (USB 2.0 section 11.18). So the start-split goes out in
// microframe 0 and the complete-splits in 2, 3 and 4, with interrupts off so nothing comes in between (under 1 ms).
// Keys went missing when the second half was sent after a fixed delay with the first half's frame parity.
int
PDDwcOtg::splitInterrupt(PDDwcDevice *d, uint8_t ep, uint16_t mps, uint8_t pid, uint32_t dmaOff, uint16_t len,
    uint16_t *actual, uint8_t *nextPid)
{
	const unsigned ch = 1;
	const uint32_t hcchar = (mps & HCCHAR_MPS_MASK) | ((uint32_t)ep << HCCHAR_EPNUM_SHIFT) | HCCHAR_EPDIR_IN |
	    (d->speed == kPDSpeedLow ? HCCHAR_LSPDDEV : 0) | ((uint32_t)kTypeInterrupt << HCCHAR_EPTYPE_SHIFT) |
	    (1U << HCCHAR_MC_SHIFT) | ((uint32_t)d->addr << HCCHAR_DEVADDR_SHIFT);
	const uint32_t split = HCSPLT_SPLTENA | ((uint32_t)d->hubAddr << HCSPLT_HUBADDR_SHIFT) |
	    ((uint32_t)d->hubPort << HCSPLT_PRTADDR_SHIFT) | (HCSPLT_XACTPOS_ALL << HCSPLT_XACTPOS_SHIFT);
	const uint32_t hctsiz = ((uint32_t)pid << HCTSIZ_PID_SHIFT) | (1U << HCTSIZ_PKTCNT_SHIFT) | mps;
	int res = kResError;
	uint32_t h = 0, ts = 0;
	uint64_t daif;

	if (actual)
		*actual = 0;
	// get close with interrupts on, then a transaction programmed in microframe 7 runs in microframe 0
	if (!waitMicroframe(6))
		return kResError;
	__asm__ volatile("mrs %0, daif\n\tmsr daifset, #3" : "=r"(daif));
	if (waitMicroframe(7) && oneRun(ch, hcchar, split, hctsiz, dmaOff, 2, &h, &ts) == kResOk) {
		if (h & HCINT_NAK) {
			res = kResNak;
		} else if (h & HCINT_ACK) {
			res = kResNyet;
			for (uint32_t uf = 2; uf <= 4 && res == kResNyet; uf++) {
				// programmed in the microframe before the one it runs in, whose parity it names
				if (!waitMicroframe(uf - 1) ||
				    oneRun(ch, hcchar | ((uf & 1) ? HCCHAR_ODDFRM : 0), split | HCSPLT_COMPSPLT, hctsiz, dmaOff, 2,
				    &h, &ts) != kResOk)
					break;
				res = (h & HCINT_NYET) ? (int)kResNyet : classify(h);
			}
		}
	}
	__asm__ volatile("msr daif, %0" : : "r"(daif));

	if (res == kResNyet) {
		// the report never arrived: counted, so that a keyboard that skips can be told from one that sends nothing
		if (fSplitLost++ < 8 || !(fSplitLost % 256))
			PD_LOG("device %u ep %u: %u interrupt transfers missed the hub's answer\n", d->addr, ep, fSplitLost);
		return kResNak;
	}
	if (res == kResOk) {
		uint16_t n = (uint16_t)(mps - (ts & HCTSIZ_XFERSIZE_MASK));
		if (actual)
			*actual = n < len ? n : len;
		if (nextPid)
			*nextPid = (uint8_t)((ts & HCTSIZ_PID_MASK) >> HCTSIZ_PID_SHIFT);
	}
	return res;
}

// A low- or full-speed device behind a high-speed hub is reached through the hub's transaction translator: a start-split
// token carries the request to the hub, a complete-split token later collects the device's answer (USB 2.0 section 8.4.2).
// The core does not run the second half by itself in DMA mode, so it is driven from here, one packet at a time.
// UNVERIFIED on hardware: QEMU's DWC2 model has no split support, so this path has only been checked against the
// specification and against FreeBSD's dwc_otg.
int
PDDwcOtg::splitTransact(PDDwcDevice *d, uint8_t ep, uint16_t mps, bool in, uint8_t type, uint8_t pid,
    uint32_t dmaOff, uint16_t len, uint16_t *actual, uint32_t timeoutMs, uint8_t *nextPid)
{
	if (type == kTypeInterrupt)
		return splitInterrupt(d, ep, mps, pid, dmaOff, len, actual, nextPid);

	const unsigned ch = 0;
	uint16_t done = 0;
	uint8_t curPid = pid;
	uint32_t hcchar = (mps & HCCHAR_MPS_MASK) | ((uint32_t)ep << HCCHAR_EPNUM_SHIFT) |
	    (in ? HCCHAR_EPDIR_IN : 0) | (d->speed == kPDSpeedLow ? HCCHAR_LSPDDEV : 0) |
	    ((uint32_t)type << HCCHAR_EPTYPE_SHIFT) | (1U << HCCHAR_MC_SHIFT) | ((uint32_t)d->addr << HCCHAR_DEVADDR_SHIFT);
	const uint32_t split = HCSPLT_SPLTENA | ((uint32_t)d->hubAddr << HCSPLT_HUBADDR_SHIFT) |
	    ((uint32_t)d->hubPort << HCSPLT_PRTADDR_SHIFT) | (HCSPLT_XACTPOS_ALL << HCSPLT_XACTPOS_SHIFT);
	const uint64_t t0 = nowMs();

	do {
		uint16_t chunk = len - done;
		if (chunk > mps)
			chunk = mps;
		uint32_t xfer = in ? mps : chunk;
		bool got = false;
		int res = kResError;

		for (unsigned attempt = 0; attempt < 10 && !got; attempt++) {
			if (nowMs() - t0 > timeoutMs + 50)
				return kResTimeout;
			uint32_t h = 0, ts = 0;
			uint32_t hc = hcchar;
			uint32_t hctsiz = ((uint32_t)curPid << HCTSIZ_PID_SHIFT) | (1U << HCTSIZ_PKTCNT_SHIFT) | xfer;

			// start-split: the hub accepts the transaction (ACK) or is busy (NAK) or the exchange failed
			if (oneRun(ch, hc, split, hctsiz, dmaOff + done, 20, &h, &ts) != kResOk)
				return kResTimeout;
			if (h & HCINT_NAK) {
				res = kResNak;
				break;
			}
			if (!(h & HCINT_ACK)) {
				res = kResError;
				continue;
			}
			// complete-split: at least one microframe later, repeated while the hub answers NYET
			for (unsigned cs = 0; cs < 12; cs++) {
				IODelay(150);
				if (oneRun(ch, hc, split | HCSPLT_COMPSPLT, hctsiz, dmaOff + done, 20, &h, &ts) != kResOk)
					return kResTimeout;
				if (h & HCINT_NYET)
					continue;
				res = classify(h);
				if (res == kResOk) {
					uint32_t left = ts & HCTSIZ_XFERSIZE_MASK;
					uint16_t n = (uint16_t)(xfer - left);
					if (!in)
						n = chunk;
					done += n;
					curPid = (uint8_t)((ts & HCTSIZ_PID_MASK) >> HCTSIZ_PID_SHIFT);
					got = true;
					if (in && n < mps)
						len = done;               // a short packet ends the transfer
				}
				break;
			}
			if (res == kResNak || res == kResStall)
				break;
		}
		if (!got) {
			if (actual)
				*actual = done;
			return res == kResOk ? kResError : res;
		}
	} while (done < len);

	if (actual)
		*actual = done;
	if (nextPid)
		*nextPid = curPid;
	return kResOk;
}

// ---------------------------------------------------------------------------------------------------------------------
// control transfers
// ---------------------------------------------------------------------------------------------------------------------

bool
PDDwcOtg::control(PDDwcDevice *d, uint8_t bm, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, void *buf,
    uint16_t *actual)
{
	uint8_t *setup = fDmaVirt + kOffSetup;
	uint8_t *data = fDmaVirt + kOffCtl;
	const bool in = (bm & 0x80) != 0;
	uint16_t got = 0;
	int res;

	if (len > 0x400)
		return false;
	setup[0] = bm;
	setup[1] = req;
	setup[2] = (uint8_t)val;
	setup[3] = (uint8_t)(val >> 8);
	setup[4] = (uint8_t)idx;
	setup[5] = (uint8_t)(idx >> 8);
	setup[6] = (uint8_t)len;
	setup[7] = (uint8_t)(len >> 8);
	if (!in && len)
		memcpy(data, buf, len);
	dmaBarrier();

	const uint64_t t0 = nowMs();
	// SETUP stage
	do {
		res = transact(d, 0, d->mps0, false, kTypeControl, HCTSIZ_PID_SETUP, kOffSetup, 8, NULL, 500, NULL);
		if (res == kResNak)
			IODelay(500);
	} while (res == kResNak && nowMs() - t0 < 1000);
	if (res != kResOk)
		return false;

	uint8_t pid = HCTSIZ_PID_DATA1;
	if (len) {
		do {
			res = transact(d, 0, d->mps0, in, kTypeControl, pid, kOffCtl, len, &got, 500, &pid);
			if (res == kResNak)
				IODelay(500);
		} while (res == kResNak && nowMs() - t0 < 1500);
		if (res != kResOk)
			return false;
		if (in && buf)
			memcpy(buf, data, got);
	}
	// STATUS stage: zero length, DATA1, the opposite direction (IN when there was no data stage)
	const bool statusIn = len ? !in : true;
	do {
		res = transact(d, 0, d->mps0, statusIn, kTypeControl, HCTSIZ_PID_DATA1, kOffCtl, 0, NULL, 500, NULL);
		if (res == kResNak)
			IODelay(500);
	} while (res == kResNak && nowMs() - t0 < 2000);
	if (actual)
		*actual = got;
	return res == kResOk;
}

// ---------------------------------------------------------------------------------------------------------------------
// devices
// ---------------------------------------------------------------------------------------------------------------------

PDDwcDevice *
PDDwcOtg::allocDevice(void)
{
	for (unsigned i = 0; i < PD_DWC_MAX_DEVICES; i++) {
		if (!fDev[i].used) {
			bzero(&fDev[i], sizeof(fDev[i]));
			fDev[i].used = true;
			return &fDev[i];
		}
	}
	return NULL;
}

void
PDDwcOtg::freeDevice(PDDwcDevice *d)
{
	d->used = false;
}

void
PDDwcOtg::removeDevice(PDDwcDevice *d)
{
	if (d == NULL || !d->used)
		return;
	if (fNet.dev == d)
		removeNet();
	if (d->isHub) {
		for (unsigned p = 1; p <= d->nPorts && p <= PD_DWC_MAX_HUB_PORTS; p++) {
			if (d->portState[p]) {
				for (unsigned i = 0; i < PD_DWC_MAX_DEVICES; i++) {
					if (fDev[i].used && fDev[i].addr == d->portDev[p] && &fDev[i] != d)
						removeDevice(&fDev[i]);
				}
			}
		}
	}
	for (unsigned i = 0; i < PD_DWC_MAX_HID; i++) {
		if (fPipe[i].used && fPipe[i].dev == d) {
			PD_LOG("HID interface on device %u removed\n", d->addr);
			if (fPipe[i].nub != NULL) {
				fPipe[i].nub->terminate();
				fPipe[i].nub->release();
			}
			fPipe[i].used = false;
		}
	}
	freeDevice(d);
}

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

PDDwcDevice *
PDDwcOtg::enumerate(uint8_t speed, PDDwcDevice *parent, uint8_t parentPort)
{
	PDDwcDevice *d = allocDevice();
	uint8_t buf[256];
	uint16_t got = 0;

	if (d == NULL || fNextAddr >= 120)
		return NULL;
	d->addr = 0;
	d->speed = speed;
	d->mps0 = (speed == kPDSpeedHigh) ? 64 : 8;
	d->hubAddr = parent ? parent->addr : 0;
	d->hubPort = parentPort;
	d->viaHsHub = parent != NULL && parent->speed == kPDSpeedHigh && speed != kPDSpeedHigh;

	// the first eight bytes of the device descriptor give the endpoint 0 packet size
	if (!control(d, 0x80, 6, 0x0100, 0, 8, buf, &got) || got < 8) {
		PD_LOG("no answer at the default address (speed %u%s), HCINT 0x%x timeouts %u\n", speed,
		    d->viaHsHub ? ", through a hub TT" : "", fLastHcint, fTimeouts);
		freeDevice(d);
		return NULL;
	}
	d->mps0 = buf[7] ? buf[7] : 8;

	uint8_t addr = fNextAddr++;
	if (!control(d, 0x00, 5, addr, 0, 0, NULL)) {
		PD_LOG("SET_ADDRESS failed\n");
		freeDevice(d);
		return NULL;
	}
	sleepMs(10);
	d->addr = addr;

	if (!control(d, 0x80, 6, 0x0100, 0, 18, buf, &got) || got < 18) {
		freeDevice(d);
		return NULL;
	}
	d->devClass = buf[4];
	d->vid = le16(buf + 8);
	d->pid = le16(buf + 10);
	PD_LOG("device %u: %04x:%04x class %u, ep0 mps %u, speed %s%s\n", addr, d->vid, d->pid, d->devClass, d->mps0,
	    speed == kPDSpeedHigh ? "high" : speed == kPDSpeedFull ? "full" : "low", d->viaHsHub ? " (behind a hub TT)" : "");

	// configuration descriptor: header first for the total length, then all of it
	uint8_t cfg[256];
	if (!control(d, 0x80, 6, 0x0200, 0, 9, cfg, &got) || got < 9)
		return d;
	uint16_t total = le16(cfg + 2);
	if (total > sizeof(cfg))
		total = sizeof(cfg);
	if (!control(d, 0x80, 6, 0x0200, 0, total, cfg, &got) || got < 9)
		return d;
	total = got;

	if (d->devClass == 9) {
		if (control(d, 0x00, 9, cfg[5], 0, 0, NULL))
			configureHub(d);
		return d;
	}
	// a device that names its class per interface: look for a HID one
	bool hid = false;
	for (unsigned o = 9; o + 2 <= total && cfg[o] >= 2; o += cfg[o]) {
		if (cfg[o + 1] == 4 && cfg[o] >= 9 && cfg[o + 5] == 3)
			hid = true;
	}
	if (d->vid == 0x0424 && d->pid == 0xec00) {
		if (control(d, 0x00, 9, cfg[5], 0, 0, NULL))
			configureNet(d, cfg, total);
	} else if (hid) {
		if (control(d, 0x00, 9, cfg[5], 0, 0, NULL))
			configureHid(d, cfg, total);
	} else {
		PD_LOG("device %u has no driver (class %u)\n", addr, d->devClass);
	}
	return d;
}

bool
PDDwcOtg::configureHid(PDDwcDevice *d, const uint8_t *cfg, uint16_t cfgLen)
{
	bool any = false;
	int curIface = -1;
	uint16_t reportLen = 0;
	bool curHid = false;
	bool keyboard = false;

	for (unsigned o = 9; o + 2 <= cfgLen && cfg[o] >= 2; o += cfg[o]) {
		const uint8_t *p = cfg + o;
		if (p[1] == 4 && p[0] >= 9) {
			curIface = p[2];
			curHid = p[5] == 3;
			keyboard = p[7] == 1;
			reportLen = 0;
		} else if (p[1] == 0x21 && curHid && p[0] >= 9) {
			reportLen = le16(p + 7);
		} else if (p[1] == 5 && curHid && p[0] >= 7 && (p[2] & 0x80) && (p[3] & 3) == 3 && curIface >= 0 &&
		    reportLen != 0 && reportLen <= 0x400) {
			PDDwcHidPipe *pipe = NULL;
			uint8_t slot = 0;
			for (unsigned i = 0; i < PD_DWC_MAX_HID; i++) {
				if (!fPipe[i].used) {
					pipe = &fPipe[i];
					slot = (uint8_t)i;
					break;
				}
			}
			if (pipe == NULL)
				break;
			uint8_t *desc = (uint8_t *)IOMalloc(reportLen);
			uint16_t got = 0;
			if (desc == NULL)
				break;
			if (!control(d, 0x81, 6, 0x2200, (uint16_t)curIface, reportLen, desc, &got) || got == 0) {
				PD_LOG("device %u: no HID report descriptor for interface %d\n", d->addr, curIface);
				IOFree(desc, reportLen);
				curHid = false;
				continue;
			}
			// SET_IDLE: a keyboard (boot protocol 1) repeats its state every 100 ms (25 * 4 ms), so a lost release
			// report is made good; others report only changes. A device may stall it, that is fine.
			control(d, 0x21, 0x0A, keyboard ? (25U << 8) : 0, (uint16_t)curIface, 0, NULL);

			char name[48];
			snprintf(name, sizeof(name), "USB HID %04x:%04x", d->vid, d->pid);
			PDDwcOtgHIDNub *nub = new PDDwcOtgHIDNub;
			if (nub == NULL || !nub->initNub(desc, got, d->vid, d->pid, ((uint32_t)d->addr << 8) | (uint32_t)curIface,
			    name)) {
				OSSafeReleaseNULL(nub);
				IOFree(desc, reportLen);
				break;
			}
			IOFree(desc, reportLen);

			pipe->used = true;
			pipe->dev = d;
			pipe->ep = p[2] & 0x0F;
			pipe->mps = le16(p + 4) & 0x7FF;
			if (pipe->mps > 0x40)
				pipe->mps = 0x40;
			uint32_t iv = p[6] ? p[6] : 8;
			if (d->speed == kPDSpeedHigh)
				iv = (1U << (iv - 1)) / 8;        // bInterval is 2^(n-1) microframes at high speed
			if (iv < 4)
				iv = 4;                           // a keyboard does not need a faster poll than this
			pipe->interval = (uint8_t)(iv > 255 ? 255 : iv);
			pipe->pid = HCTSIZ_PID_DATA0;
			pipe->nextMs = nowMs() + 50;
			pipe->dmaSlot = slot;
			pipe->reportLen = pipe->mps;
			pipe->nub = nub;
			nub->attach(this);
			nub->registerService();
			PD_LOG("HID interface %d on device %u: ep %u mps %u every %u ms, report descriptor %u bytes\n", curIface,
			    d->addr, pipe->ep, pipe->mps, pipe->interval, got);
			any = true;
			curHid = false;
		}
	}
	return any;
}

// ---------------------------------------------------------------------------------------------------------------------
// hubs
// ---------------------------------------------------------------------------------------------------------------------

bool
PDDwcOtg::configureHub(PDDwcDevice *hub)
{
	uint8_t desc[16];
	uint16_t got = 0;

	if (!control(hub, 0xA0, 6, 0x2900, 0, 9, desc, &got) || got < 7) {
		PD_LOG("hub %u: no hub descriptor\n", hub->addr);
		return false;
	}
	hub->isHub = true;
	hub->nPorts = desc[2] > PD_DWC_MAX_HUB_PORTS ? PD_DWC_MAX_HUB_PORTS : desc[2];
	hub->powerGoodMs = (uint8_t)(desc[5] * 2 > 255 ? 255 : desc[5] * 2);
	PD_LOG("hub %u: %u ports, power-on to power-good %u ms\n", hub->addr, desc[2], hub->powerGoodMs);
	for (unsigned p = 1; p <= hub->nPorts; p++)
		control(hub, 0x23, 3, 8, (uint16_t)p, 0, NULL);                      // SET_FEATURE PORT_POWER
	sleepMs(hub->powerGoodMs + 100u);
	fNextHubPollMs = 0;
	return true;
}

void
PDDwcOtg::hubPortReset(PDDwcDevice *hub, uint8_t port)
{
	uint8_t st[4];
	uint16_t got;

	control(hub, 0x23, 3, 4, port, 0, NULL);                                  // SET_FEATURE PORT_RESET
	for (unsigned i = 0; i < 100; i++) {
		sleepMs(10);
		if (control(hub, 0xA3, 0, 0, port, 4, st, &got) && got >= 4 && (st[2] & 0x10))   // C_PORT_RESET
			break;
	}
	control(hub, 0x23, 1, 20, port, 0, NULL);                                 // CLEAR_FEATURE C_PORT_RESET
	sleepMs(20);
}

void
PDDwcOtg::pollHub(PDDwcDevice *hub)
{
	for (uint8_t p = 1; p <= hub->nPorts; p++) {
		uint8_t st[4];
		uint16_t got = 0;

		if (!control(hub, 0xA3, 0, 0, p, 4, st, &got) || got < 4)
			continue;
		uint16_t status = le16(st), change = le16(st + 2);

		if (change & 0x0001) {                                                // C_PORT_CONNECTION
			control(hub, 0x23, 1, 16, p, 0, NULL);
			if (status & 0x0001) {
				if (hub->portState[p]) {
					for (unsigned i = 0; i < PD_DWC_MAX_DEVICES; i++)
						if (fDev[i].used && fDev[i].addr == hub->portDev[p])
							removeDevice(&fDev[i]);
					hub->portState[p] = 0;
				}
				sleepMs(100);                                                 // debounce
				hubPortReset(hub, p);
				if (!control(hub, 0xA3, 0, 0, p, 4, st, &got) || got < 4)
					continue;
				status = le16(st);
				if (!(status & 0x0002))                                       // not enabled after reset
					continue;
				uint8_t speed = (status & 0x0200) ? kPDSpeedLow : (status & 0x0400) ? kPDSpeedHigh : kPDSpeedFull;
				PDDwcDevice *nd = enumerate(speed, hub, p);
				if (nd != NULL) {
					hub->portState[p] = 1;
					hub->portDev[p] = nd->addr;
				}
			} else if (hub->portState[p]) {
				for (unsigned i = 0; i < PD_DWC_MAX_DEVICES; i++)
					if (fDev[i].used && fDev[i].addr == hub->portDev[p])
						removeDevice(&fDev[i]);
				hub->portState[p] = 0;
			}
		}
		if (change & 0x0002)
			control(hub, 0x23, 1, 17, p, 0, NULL);                            // C_PORT_ENABLE
		if (change & 0x0010)
			control(hub, 0x23, 1, 20, p, 0, NULL);                            // C_PORT_RESET
		if (change & 0x0008)
			control(hub, 0x23, 1, 19, p, 0, NULL);                            // C_PORT_OVER_CURRENT
	}
}

// ---------------------------------------------------------------------------------------------------------------------
// polling
// ---------------------------------------------------------------------------------------------------------------------

void
PDDwcOtg::pollRoot(void)
{
	uint32_t v = rd(DOTG_HPRT);
	bool connected = (v & HPRT_PRTCONNSTS) != 0;

	if (!fRootConnected && connected) {
		sleepMs(100);                                                         // debounce
		if (!(rd(DOTG_HPRT) & HPRT_PRTCONNSTS))
			return;
		uint8_t speed = kPDSpeedFull;
		if (!resetRootPort(&speed))
			return;
		fRootSpeed = speed;
		PD_LOG("root port: device connected at %s speed\n",
		    speed == kPDSpeedHigh ? "high" : speed == kPDSpeedFull ? "full" : "low");
		fRootConnected = true;
		fRootDev = enumerate(speed, NULL, 0);
		if (fRootDev == NULL && ++fRootTries < 5) {
			PD_LOG("root device did not enumerate, try %u of 5 follows\n", fRootTries + 1);
			fRootConnected = false;
			sleepMs(500);
		}
	} else if (fRootConnected && !connected) {
		PD_LOG("root port: device removed\n");
		removeDevice(fRootDev);
		fRootDev = NULL;
		fRootConnected = false;
		wr(DOTG_HPRT, hprtSafe() | HPRT_PRTCONNDET);
	}
}

void
PDDwcOtg::pollPipes(void)
{
	uint64_t now = nowMs();

	for (unsigned i = 0; i < PD_DWC_MAX_HID; i++) {
		PDDwcHidPipe *p = &fPipe[i];
		if (!p->used || now < p->nextMs)
			continue;
		uint16_t got = 0;
		uint8_t next = p->pid;
		uint32_t off = kOffPipe + (uint32_t)p->dmaSlot * 0x40;
		int res = transact(p->dev, p->ep, p->mps, true, kTypeInterrupt, p->pid, off, p->mps, &got, 6, &next);

		if (res == kResOk) {
			// one packet, so the toggle simply flips. Kept here rather than read back from HCTSIZ: a keyboard sends
			// a report only on a change, so one dropped for a wrong toggle (a key release) leaves the key held
			p->pid = (p->pid == HCTSIZ_PID_DATA0) ? HCTSIZ_PID_DATA1 : HCTSIZ_PID_DATA0;
			if (got)
				deliverReport(p, fDmaVirt + off, got);
		} else if (res == kResStall) {
			control(p->dev, 0x02, 1, 0, (uint16_t)(0x80 | p->ep), 0, NULL);  // CLEAR_FEATURE ENDPOINT_HALT
			p->pid = HCTSIZ_PID_DATA0;
		} else if (res == kResError) {
			if (fLastHcint & HCINT_DATATGLERR)        // out of step with the device: take its toggle next time
				p->pid = (p->pid == HCTSIZ_PID_DATA0) ? HCTSIZ_PID_DATA1 : HCTSIZ_PID_DATA0;
			if (fPipeErrors < 16) {
				fPipeErrors++;
				PD_LOG("device %u ep %u: interrupt transfer error, HCINT 0x%x\n", p->dev->addr, p->ep, fLastHcint);
			}
		}
		p->nextMs = nowMs() + p->interval;
	}
}

void
PDDwcOtg::deliverReport(PDDwcHidPipe *pipe, const uint8_t *data, uint32_t len)
{
	if (pipe->nub != NULL)
		pipe->nub->push(data, len);
}
