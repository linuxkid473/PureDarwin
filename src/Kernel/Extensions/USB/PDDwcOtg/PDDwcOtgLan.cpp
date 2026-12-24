// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
// The LAN9514's Ethernet function (USB 0424:ec00), driven from PDDwcOtg's thread. Register names, values and the order
// of the bring-up follow FreeBSD's if_smsc (BSD-2-Clause, Copyright (c) 2012 Ben Gray); the code is new.
//
// Bulk transfers run on their own host channels (2 in, 3 out) and are looked at on each pass of the thread, never
// waited for. The chip is left to answer an empty receive FIFO with a zero length packet (HW_CFG BIR clear), so a
// receive transfer always finishes.
#include "PDDwcOtg.h"
#include "PDDwcOtgNet.h"
#include "dwc_otgreg.h"
#include <IOKit/IOLib.h>
#include <string.h>

#define PD_LOG(...) IOLog("PDDwcOtg: " __VA_ARGS__)

enum {
	kIdRev = 0x000, kIntrStatus = 0x008, kTxCfg = 0x010, kHwCfg = 0x014, kPmCtrl = 0x020, kLedGpioCfg = 0x024,
	kAfcCfg = 0x02C, kBurstCap = 0x038, kBulkInDly = 0x06C, kMacCsr = 0x100, kMacAddrH = 0x104, kMacAddrL = 0x108,
	kMiiAddr = 0x114, kMiiData = 0x118, kFlow = 0x11C, kVlan1 = 0x120
};

static const uint32_t kMacFdpx = 1U << 20, kMacRcvOwn = 1U << 23, kMacMcpas = 1U << 19, kMacTxEn = 1U << 3,
    kMacRxEn = 1U << 2;
static const unsigned kPhy = 1;
static const unsigned kChRx = 2, kChTx = 3;

bool
PDDwcOtg::lanRead(uint16_t reg, uint32_t *val)
{
	uint16_t got = 0;
	uint8_t b[4] = { 0, 0, 0, 0 };

	if (!control(fNet.dev, 0xC0, 0xA1, 0, reg, 4, b, &got) || got < 4)
		return false;
	*val = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
	return true;
}

bool
PDDwcOtg::lanWrite(uint16_t reg, uint32_t val)
{
	uint8_t b[4] = { (uint8_t)val, (uint8_t)(val >> 8), (uint8_t)(val >> 16), (uint8_t)(val >> 24) };

	return control(fNet.dev, 0x40, 0xA0, 0, reg, 4, b);
}

bool
PDDwcOtg::lanWaitClear(uint16_t reg, uint32_t bits)
{
	for (unsigned i = 0; i < 100; i++) {
		uint32_t v = 0;
		if (!lanRead(reg, &v))
			return false;
		if (!(v & bits))
			return true;
		sleepMs(10);
	}
	return false;
}

bool
PDDwcOtg::phyRead(unsigned reg, uint16_t *val)
{
	uint32_t v = 0;

	if (!lanWaitClear(kMiiAddr, 1) || !lanWrite(kMiiAddr, (kPhy << 11) | (reg << 6) | 1) || !lanWaitClear(kMiiAddr, 1) ||
	    !lanRead(kMiiData, &v))
		return false;
	*val = (uint16_t)v;
	return true;
}

bool
PDDwcOtg::phyWrite(unsigned reg, uint16_t val)
{
	return lanWaitClear(kMiiAddr, 1) && lanWrite(kMiiData, val) && lanWrite(kMiiAddr, (kPhy << 11) | (reg << 6) | 3) &&
	    lanWaitClear(kMiiAddr, 1);
}

bool
PDDwcOtg::lanInit(const uint8_t *mac)
{
	uint32_t v = 0;
	uint16_t bmcr = 0;

	if (!lanWrite(kHwCfg, 1U << 3) || !lanWaitClear(kHwCfg, 1U << 3))        // lite reset
		return false;
	if (!lanWrite(kPmCtrl, 1U << 4) || !lanWaitClear(kPmCtrl, 1U << 4))      // PHY reset
		return false;
	lanWrite(kMacAddrL, (uint32_t)mac[0] | ((uint32_t)mac[1] << 8) | ((uint32_t)mac[2] << 16) | ((uint32_t)mac[3] << 24));
	lanWrite(kMacAddrH, (uint32_t)mac[4] | ((uint32_t)mac[5] << 8));
	lanWrite(kBurstCap, fNet.dev->speed == kPDSpeedHigh ? 37 : 128);
	lanWrite(kBulkInDly, 0x2000);
	if (!lanRead(kHwCfg, &v))
		return false;
	v &= ~((3U << 9) | (1U << 12));                                          // receive offset, BIR
	v |= (2U << 9) | (1U << 5) | (1U << 1);                                  // offset 2, several frames per transfer
	lanWrite(kHwCfg, v);
	lanWrite(kIntrStatus, 0xFFFFFFFFU);
	lanRead(kIdRev, &v);
	PD_LOG("Ethernet: LAN chip 0x%04x revision %u\n", v >> 16, v & 0xFFFF);
	if (lanRead(kLedGpioCfg, &v))
		lanWrite(kLedGpioCfg, v | 0x01110000);                               // speed, link and duplex LEDs
	lanWrite(kFlow, 0);
	lanWrite(kAfcCfg, 0x00F830A1);
	lanWrite(kVlan1, 0x8100);

	// the PHY: reset, advertise 10/100 both duplexes with pause, negotiate
	phyWrite(0, 0x8000);
	for (unsigned i = 0; i < 100; i++) {
		sleepMs(10);
		if (phyRead(0, &bmcr) && !(bmcr & 0x8000))
			break;
	}
	phyWrite(4, 0x0DE1);
	phyWrite(0, 0x1200);

	fNet.macCsr = kMacMcpas | kMacFdpx | kMacTxEn;
	lanWrite(kMacCsr, fNet.macCsr);
	lanWrite(kTxCfg, 4);
	fNet.macCsr |= kMacRxEn;
	return lanWrite(kMacCsr, fNet.macCsr);
}

// cfg: the chosen configuration's descriptors. The function has one bulk endpoint each way.
bool
PDDwcOtg::configureNet(PDDwcDevice *d, const uint8_t *cfg, uint16_t cfgLen)
{
	uint8_t mac[6];

	if (fNet.dev != NULL)
		return false;
	bzero(&fNet, sizeof(fNet));
	for (unsigned o = 9; o + 2 <= cfgLen && cfg[o] >= 2; o += cfg[o]) {
		const uint8_t *p = cfg + o;
		if (p[1] == 5 && p[0] >= 7 && (p[3] & 3) == 2) {
			if ((p[2] & 0x80) && !fNet.epIn) {
				fNet.epIn = p[2] & 0x0F;
				fNet.mpsIn = (uint16_t)(p[4] | (p[5] << 8));
			} else if (!(p[2] & 0x80) && !fNet.epOut) {
				fNet.epOut = p[2] & 0x0F;
				fNet.mpsOut = (uint16_t)(p[4] | (p[5] << 8));
			}
		}
	}
	if (!fNet.epIn || !fNet.epOut || !fNet.mpsIn || !fNet.mpsOut || d->viaHsHub) {
		PD_LOG("Ethernet: unexpected endpoints\n");
		return false;
	}
	if (!boardMac(mac)) {
		// locally administered, so the interface still comes up
		static const uint8_t fallback[6] = { 0x02, 0x50, 0x44, 0x50, 0x49, 0x33 };
		memcpy(mac, fallback, 6);
		PD_LOG("Ethernet: the firmware gave no MAC address, using a local one\n");
	}
	fNet.dev = d;
	if (!lanInit(mac)) {
		PD_LOG("Ethernet: the chip did not initialise\n");
		fNet.dev = NULL;
		return false;
	}
	fNet.pidIn = HCTSIZ_PID_DATA0;
	fNet.pidOut = HCTSIZ_PID_DATA0;

	PDDwcOtgNet *nub = new PDDwcOtgNet;
	if (nub == NULL || !nub->initNet(mac) || !nub->attach(this)) {
		OSSafeReleaseNULL(nub);
		fNet.dev = NULL;
		return false;
	}
	fNet.nub = nub;
	nub->registerService();
	PD_LOG("Ethernet: MAC %02x:%02x:%02x:%02x:%02x:%02x, bulk in %u out %u, %u byte packets\n", mac[0], mac[1], mac[2],
	    mac[3], mac[4], mac[5], fNet.epIn, fNet.epOut, fNet.mpsIn);
	return true;
}

void
PDDwcOtg::removeNet(void)
{
	haltChannel(kChRx);
	haltChannel(kChTx);
	if (fNet.nub != NULL) {
		fNet.nub->terminate();
		fNet.nub->release();
	}
	bzero(&fNet, sizeof(fNet));
}

void
PDDwcOtg::startBulk(unsigned ch, bool in, uint32_t len)
{
	const uint16_t mps = in ? fNet.mpsIn : fNet.mpsOut;
	const uint32_t pkts = len ? (len + mps - 1) / mps : 1;
	const uint32_t hcchar = (mps & HCCHAR_MPS_MASK) | ((uint32_t)(in ? fNet.epIn : fNet.epOut) << HCCHAR_EPNUM_SHIFT) |
	    (in ? HCCHAR_EPDIR_IN : 0) | ((uint32_t)kTypeBulk << HCCHAR_EPTYPE_SHIFT) | (1U << HCCHAR_MC_SHIFT) |
	    ((uint32_t)fNet.dev->addr << HCCHAR_DEVADDR_SHIFT);

	haltChannel(ch);
	wr(DOTG_HCINTMSK(ch), 0);
	wr(DOTG_HCTSIZ(ch), ((uint32_t)(in ? fNet.pidIn : fNet.pidOut) << HCTSIZ_PID_SHIFT) |
	    (pkts << HCTSIZ_PKTCNT_SHIFT) | (in ? pkts * mps : len));
	wr(DOTG_HCDMA(ch), busAddr(in ? kOffNetRx : kOffNetTx));
	wr(DOTG_HCSPLT(ch), 0);
	__asm__ volatile("dsb sy" ::: "memory");
	wr(DOTG_HCCHAR(ch), (hcchar | HCCHAR_CHENA) & ~HCCHAR_CHDIS);
}

// status word, two pad bytes, then the frame with its check sequence; the next status is on a 4 byte boundary
void
PDDwcOtg::lanReceive(const uint8_t *buf, uint32_t len)
{
	uint32_t off = 0;

	while (off + 4 <= len) {
		uint32_t st;
		memcpy(&st, buf + off, 4);
		off += 4 + 2;
		uint32_t n = (st >> 16) & 0x3FFF;
		if (off > len || n > len - off || n < 18)
			break;
		if (!(st & (1U << 15)) && n - 4 <= 1518)
			fNet.nub->input(buf + off, n - 4);
		off = (off + n + 3) & ~3U;
	}
}

void
PDDwcOtg::lanCheckLink(void)
{
	uint16_t bmsr = 0, lpa = 0;

	// the link bit latches a drop, the second read is the state now
	if (!phyRead(1, &bmsr) || !phyRead(1, &bmsr))
		return;
	bool up = (bmsr & 0x0004) != 0;
	if (up == fNet.linkUp)
		return;
	fNet.linkUp = up;
	uint32_t mbit = 0;
	bool full = false;
	if (up && phyRead(5, &lpa)) {
		mbit = (lpa & 0x0180) ? 100 : 10;
		full = (lpa & 0x0100) || (!(lpa & 0x0080) && (lpa & 0x0040));
		fNet.macCsr &= ~(kMacFdpx | kMacRcvOwn);
		fNet.macCsr |= full ? kMacFdpx : kMacRcvOwn;
		lanWrite(kMacCsr, fNet.macCsr);
	}
	PD_LOG("Ethernet: link %s%s\n", up ? (mbit == 100 ? "up, 100 Mbit" : "up, 10 Mbit") : "down",
	    up ? (full ? " full duplex" : " half duplex") : "");
	fNet.nub->link(up, mbit);
}

// returns true when something moved, so the thread does not sleep before the next pass
bool
PDDwcOtg::pollNet(void)
{
	bool busy = false;
	const uint64_t now = nowMs();

	if (fNet.dev == NULL)
		return false;
	if (now >= fNet.nextLinkMs) {
		lanCheckLink();
		fNet.nextLinkMs = nowMs() + 2000;
	}

	if (fNet.rxActive) {
		uint32_t h = rd(DOTG_HCINT(kChRx));
		if (h & HCINT_CHHLTD) {
			uint32_t ts = rd(DOTG_HCTSIZ(kChRx));
			fNet.rxActive = false;
			__asm__ volatile("dsb sy" ::: "memory");
			if (h & HCINT_XFERCOMPL) {
				uint32_t got = fNet.rxLen - (ts & HCTSIZ_XFERSIZE_MASK);
				fNet.pidIn = (uint8_t)((ts & HCTSIZ_PID_MASK) >> HCTSIZ_PID_SHIFT);
				if (got && got <= fNet.rxLen) {
					lanReceive(fDmaVirt + kOffNetRx, got);
					busy = true;
				}
			} else if (h & HCINT_STALL) {
				control(fNet.dev, 0x02, 1, 0, (uint16_t)(0x80 | fNet.epIn), 0, NULL);
				fNet.pidIn = HCTSIZ_PID_DATA0;
			} else if (!(h & HCINT_NAK) && fNet.errors < 16) {
				fNet.errors++;
				PD_LOG("Ethernet: receive error, HCINT 0x%x\n", h);
			}
		} else if (now - fNet.rxSince > 1000) {
			haltChannel(kChRx);
			fNet.rxActive = false;
		}
	}
	// frames are taken from the chip only while the interface is up
	if (!fNet.rxActive && fNet.nub->enabled()) {
		fNet.rxLen = (kNetRxSize / fNet.mpsIn) * fNet.mpsIn;
		startBulk(kChRx, true, fNet.rxLen);
		fNet.rxActive = true;
		fNet.rxSince = now;
	}

	if (fNet.txActive) {
		uint32_t h = rd(DOTG_HCINT(kChTx));
		if (h & HCINT_CHHLTD) {
			uint32_t ts = rd(DOTG_HCTSIZ(kChTx));
			fNet.txActive = false;
			if (h & HCINT_XFERCOMPL) {
				fNet.pidOut = (uint8_t)((ts & HCTSIZ_PID_MASK) >> HCTSIZ_PID_SHIFT);
				busy = true;
				// a transfer that fills its last packet is ended with an empty one
				if (fNet.txZlp) {
					fNet.txZlp = false;
					fNet.txLen = 0;
					startBulk(kChTx, false, 0);
					fNet.txActive = true;
					fNet.txSince = now;
				}
			} else if (h & HCINT_STALL) {
				control(fNet.dev, 0x02, 1, 0, fNet.epOut, 0, NULL);
				fNet.pidOut = HCTSIZ_PID_DATA0;
				fNet.txZlp = false;
			} else {                                          // NAK or a bus error: send it again
				startBulk(kChTx, false, fNet.txLen);
				fNet.txActive = true;
			}
		} else if (now - fNet.txSince > 1000) {
			haltChannel(kChTx);
			fNet.txActive = false;
			fNet.txZlp = false;
		}
	}
	if (!fNet.txActive && fNet.nub->enabled()) {
		mbuf_t m = fNet.nub->dequeue();
		if (m != NULL) {
			uint32_t len = (uint32_t)mbuf_pkthdr_len(m);
			uint8_t *out = fDmaVirt + kOffNetTx;
			if (len <= 1518 && mbuf_copydata(m, 0, len, out + 8) == 0) {
				const uint32_t a = (len & 0x7FF) | (1U << 13) | (1U << 12);   // first and last segment
				const uint32_t b = len & 0x7FF;
				memcpy(out, &a, 4);
				memcpy(out + 4, &b, 4);
				fNet.txLen = len + 8;
				fNet.txZlp = (fNet.txLen % fNet.mpsOut) == 0;
				startBulk(kChTx, false, fNet.txLen);
				fNet.txActive = true;
				fNet.txSince = now;
				busy = true;
			}
			mbuf_freem(m);
		}
	}
	return busy;
}
