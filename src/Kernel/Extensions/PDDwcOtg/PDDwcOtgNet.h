// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
// The Ethernet side of the LAN9514 on the Pi 3B. PDDwcOtg owns the USB transfers and the chip; PDDwcOtgNet is the nub
// it publishes, holding the frames on their way out, and PDDwcOtgEthernet is the network interface on that nub.
#ifndef _PD_DWC_OTG_NET_H
#define _PD_DWC_OTG_NET_H

#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IOGatedOutputQueue.h>
#include <sys/kpi_mbuf.h>

#define PD_DWC_NET_TXRING 64

class PDDwcOtgEthernet;

class PDDwcOtgNet : public IOService
{
	OSDeclareDefaultStructors(PDDwcOtgNet)

public:
	bool initNet(const uint8_t *mac);
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	const uint8_t *mac(void) const { return fMac; }

	// the interface side
	void setController(PDDwcOtgEthernet *c);
	bool enqueue(mbuf_t m);                  // false: the ring is full
	void flush(void);
	void setEnabled(bool on) { fEnabled = on; }

	// the host thread's side
	bool enabled(void) const { return fEnabled; }
	mbuf_t dequeue(void);
	void input(const uint8_t *frame, uint32_t len);
	void link(bool up, uint32_t mbit);

private:
	uint8_t            fMac[6];
	IOLock            *fLock;                 // fController
	IOSimpleLock      *fRingLock;
	PDDwcOtgEthernet  *fController;
	volatile bool      fEnabled;
	bool               fStalled;
	bool               fLinkUp;
	uint32_t           fMbit;
	mbuf_t             fRing[PD_DWC_NET_TXRING];
	uint32_t           fHead, fTail;
};

class PDDwcOtgEthernet : public IOEthernetController
{
	OSDeclareDefaultStructors(PDDwcOtgEthernet)

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	virtual IOReturn enable(IONetworkInterface *netif) APPLE_KEXT_OVERRIDE;
	virtual IOReturn disable(IONetworkInterface *netif) APPLE_KEXT_OVERRIDE;
	virtual UInt32 outputPacket(mbuf_t m, void *param) APPLE_KEXT_OVERRIDE;
	virtual IOReturn getHardwareAddress(IOEthernetAddress *addr) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setPromiscuousMode(bool active) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setMulticastMode(bool active) APPLE_KEXT_OVERRIDE;
	virtual IOReturn setMulticastList(IOEthernetAddress *addrs, UInt32 count) APPLE_KEXT_OVERRIDE;
	virtual IOOutputQueue *createOutputQueue(void) APPLE_KEXT_OVERRIDE;
	virtual bool createWorkLoop(void) APPLE_KEXT_OVERRIDE;
	virtual IOWorkLoop *getWorkLoop(void) const APPLE_KEXT_OVERRIDE;
	virtual const OSString *newVendorString(void) const APPLE_KEXT_OVERRIDE;
	virtual const OSString *newModelString(void) const APPLE_KEXT_OVERRIDE;

	void deliver(const uint8_t *frame, uint32_t len);
	void reportLink(bool up, uint32_t mbit);
	void restartQueue(void);

private:
	PDDwcOtgNet        *fNub;
	IOWorkLoop         *fWorkLoop;
	IOEthernetInterface *fNetif;
};

#endif
