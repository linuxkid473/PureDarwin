// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
// See PDDwcOtgNet.h
#include "PDDwcOtgNet.h"
#include <IOKit/IOLib.h>
#include <IOKit/network/IONetworkMedium.h>
#include <string.h>

OSDefineMetaClassAndStructors(PDDwcOtgNet, IOService)
OSDefineMetaClassAndStructors(PDDwcOtgEthernet, IOEthernetController)

bool
PDDwcOtgNet::initNet(const uint8_t *mac)
{
	if (!init())
		return false;
	memcpy(fMac, mac, 6);
	fLock = IOLockAlloc();
	fRingLock = IOSimpleLockAlloc();
	return fLock != NULL && fRingLock != NULL;
}

void
PDDwcOtgNet::free(void)
{
	if (fRingLock != NULL) {
		flush();
		IOSimpleLockFree(fRingLock);
	}
	if (fLock != NULL)
		IOLockFree(fLock);
	IOService::free();
}

void
PDDwcOtgNet::setController(PDDwcOtgEthernet *c)
{
	IOLockLock(fLock);
	fController = c;
	if (c != NULL)
		c->reportLink(fLinkUp, fMbit);
	IOLockUnlock(fLock);
}

bool
PDDwcOtgNet::enqueue(mbuf_t m)
{
	bool ok = false;

	IOSimpleLockLock(fRingLock);
	if (fHead - fTail < PD_DWC_NET_TXRING) {
		fRing[fHead++ % PD_DWC_NET_TXRING] = m;
		ok = true;
	} else {
		fStalled = true;
	}
	IOSimpleLockUnlock(fRingLock);
	return ok;
}

mbuf_t
PDDwcOtgNet::dequeue(void)
{
	mbuf_t m = NULL;
	bool restart = false;

	IOSimpleLockLock(fRingLock);
	if (fHead != fTail)
		m = fRing[fTail++ % PD_DWC_NET_TXRING];
	if (fStalled && fHead - fTail < PD_DWC_NET_TXRING / 2) {
		fStalled = false;
		restart = true;
	}
	IOSimpleLockUnlock(fRingLock);
	if (restart) {
		IOLockLock(fLock);
		if (fController != NULL)
			fController->restartQueue();
		IOLockUnlock(fLock);
	}
	return m;
}

void
PDDwcOtgNet::flush(void)
{
	mbuf_t m;

	do {
		m = NULL;
		IOSimpleLockLock(fRingLock);
		if (fHead != fTail)
			m = fRing[fTail++ % PD_DWC_NET_TXRING];
		IOSimpleLockUnlock(fRingLock);
		if (m != NULL)
			mbuf_freem(m);
	} while (m != NULL);
}

void
PDDwcOtgNet::input(const uint8_t *frame, uint32_t len)
{
	IOLockLock(fLock);
	if (fController != NULL && fEnabled)
		fController->deliver(frame, len);
	IOLockUnlock(fLock);
}

void
PDDwcOtgNet::link(bool up, uint32_t mbit)
{
	IOLockLock(fLock);
	fLinkUp = up;
	fMbit = mbit;
	if (fController != NULL)
		fController->reportLink(up, mbit);
	IOLockUnlock(fLock);
}

// ---------------------------------------------------------------------------------------------------------------------

bool
PDDwcOtgEthernet::createWorkLoop(void)
{
	fWorkLoop = IOWorkLoop::workLoop();
	return fWorkLoop != NULL;
}

IOWorkLoop *
PDDwcOtgEthernet::getWorkLoop(void) const
{
	return fWorkLoop;
}

IOOutputQueue *
PDDwcOtgEthernet::createOutputQueue(void)
{
	return IOGatedOutputQueue::withTarget(this, getWorkLoop(), 256);
}

bool
PDDwcOtgEthernet::start(IOService *provider)
{
	fNub = OSDynamicCast(PDDwcOtgNet, provider);
	if (fNub == NULL || !IOEthernetController::start(provider))
		return false;

	OSDictionary *dict = OSDictionary::withCapacity(1);
	IONetworkMedium *m = IONetworkMedium::medium(kIOMediumEthernetAuto, 0);
	if (dict != NULL && m != NULL && IONetworkMedium::addMedium(dict, m))
		publishMediumDictionary(dict);
	OSSafeReleaseNULL(m);
	OSSafeReleaseNULL(dict);

	if (!attachInterface((IONetworkInterface **)&fNetif, true))
		return false;
	fNub->setController(this);
	registerService();
	return true;
}

void
PDDwcOtgEthernet::stop(IOService *provider)
{
	if (fNub != NULL) {
		fNub->setEnabled(false);
		fNub->setController(NULL);
	}
	if (fNetif != NULL) {
		detachInterface(fNetif, true);
		fNetif = NULL;
	}
	IOEthernetController::stop(provider);
}

void
PDDwcOtgEthernet::free(void)
{
	OSSafeReleaseNULL(fWorkLoop);
	IOEthernetController::free();
}

IOReturn
PDDwcOtgEthernet::enable(IONetworkInterface *)
{
	fNub->setEnabled(true);
	getOutputQueue()->setCapacity(256);
	getOutputQueue()->start();
	return kIOReturnSuccess;
}

IOReturn
PDDwcOtgEthernet::disable(IONetworkInterface *)
{
	fNub->setEnabled(false);
	getOutputQueue()->stop();
	getOutputQueue()->flush();
	fNub->flush();
	return kIOReturnSuccess;
}

UInt32
PDDwcOtgEthernet::outputPacket(mbuf_t m, void *)
{
	if (!fNub->enabled()) {
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	return fNub->enqueue(m) ? kIOReturnOutputSuccess : kIOReturnOutputStall;
}

void
PDDwcOtgEthernet::restartQueue(void)
{
	getOutputQueue()->service(IOBasicOutputQueue::kServiceAsync);
}

void
PDDwcOtgEthernet::deliver(const uint8_t *frame, uint32_t len)
{
	mbuf_t m;

	if (fNetif == NULL || (m = allocatePacket(len)) == NULL)
		return;
	memcpy(mbuf_data(m), frame, len);
	fNetif->inputPacket(m, len);
}

void
PDDwcOtgEthernet::reportLink(bool up, uint32_t mbit)
{
	setLinkStatus(up ? (kIONetworkLinkValid | kIONetworkLinkActive) : kIONetworkLinkValid, NULL,
	    (UInt64)mbit * 1000000ULL);
}

IOReturn
PDDwcOtgEthernet::getHardwareAddress(IOEthernetAddress *addr)
{
	memcpy(addr->bytes, fNub->mac(), 6);
	return kIOReturnSuccess;
}

// the chip is left receiving all multicast; promiscuous mode is not offered
IOReturn
PDDwcOtgEthernet::setPromiscuousMode(bool active)
{
	return active ? kIOReturnUnsupported : kIOReturnSuccess;
}

IOReturn
PDDwcOtgEthernet::setMulticastMode(bool)
{
	return kIOReturnSuccess;
}

IOReturn
PDDwcOtgEthernet::setMulticastList(IOEthernetAddress *, UInt32)
{
	return kIOReturnSuccess;
}

const OSString *
PDDwcOtgEthernet::newVendorString(void) const
{
	return OSString::withCString("Microchip");
}

const OSString *
PDDwcOtgEthernet::newModelString(void) const
{
	return OSString::withCString("LAN9514 Ethernet");
}
