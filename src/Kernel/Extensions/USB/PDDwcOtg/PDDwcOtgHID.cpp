// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
#include "PDDwcOtgHID.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>

#define super IOService
OSDefineMetaClassAndStructors(PDDwcOtgHIDNub, IOService);

bool
PDDwcOtgHIDNub::initNub(const uint8_t *reportDesc, uint16_t descLen, uint16_t vid, uint16_t pid, uint32_t location,
    const char *product)
{
	if (!super::init())
		return false;
	fClient = NULL;
	fDescriptor = OSData::withBytes(reportDesc, descLen);
	if (fDescriptor == NULL)
		return false;
	setProperty("VendorID", (uint64_t)vid, 32);
	setProperty("ProductID", (uint64_t)pid, 32);
	setProperty("LocationID", (uint64_t)location, 32);
	setProperty("Product", product);
	setProperty("IOClass", "PDDwcOtgHIDNub");
	return true;
}

void
PDDwcOtgHIDNub::free(void)
{
	OSSafeReleaseNULL(fDescriptor);
	super::free();
}

void
PDDwcOtgHIDNub::push(const uint8_t *data, uint32_t len)
{
	PDDwcOtgHID *c = fClient;

	if (c != NULL)
		c->input(data, len);
}

#undef super
#define super IOHIDDevice
OSDefineMetaClassAndStructors(PDDwcOtgHID, IOHIDDevice);

bool
PDDwcOtgHID::handleStart(IOService *provider)
{
	fNub = OSDynamicCast(PDDwcOtgHIDNub, provider);
	if (fNub == NULL)
		return false;
	if (!super::handleStart(provider))
		return false;
	// IOHIDEventDriver personalities only match transports that publish this
	setProperty("HIDDefaultBehavior", kOSBooleanTrue);
	fNub->setClient(this);
	return true;
}

void
PDDwcOtgHID::handleStop(IOService *provider)
{
	if (fNub != NULL)
		fNub->setClient(NULL);
	super::handleStop(provider);
}

void
PDDwcOtgHID::input(const uint8_t *data, uint32_t len)
{
	IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::withBytes(data, len, kIODirectionNone);

	if (md == NULL)
		return;
	handleReport(md, kIOHIDReportTypeInput);
	md->release();
}

IOReturn
PDDwcOtgHID::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
	OSData *d = fNub ? fNub->descriptor() : NULL;

	if (d == NULL)
		return kIOReturnNotReady;
	*descriptor = IOBufferMemoryDescriptor::withBytes(d->getBytesNoCopy(), d->getLength(), kIODirectionNone);
	return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

OSString *
PDDwcOtgHID::newTransportString() const
{
	return OSString::withCString("USB");
}

OSString *
PDDwcOtgHID::newProductString() const
{
	OSString *s = fNub ? OSDynamicCast(OSString, fNub->getProperty("Product")) : NULL;

	return s ? OSString::withString(s) : OSString::withCString("USB HID device");
}

OSNumber *
PDDwcOtgHID::newVendorIDNumber() const
{
	OSNumber *n = fNub ? OSDynamicCast(OSNumber, fNub->getProperty("VendorID")) : NULL;

	return OSNumber::withNumber(n ? n->unsigned32BitValue() : 0, 32);
}

OSNumber *
PDDwcOtgHID::newProductIDNumber() const
{
	OSNumber *n = fNub ? OSDynamicCast(OSNumber, fNub->getProperty("ProductID")) : NULL;

	return OSNumber::withNumber(n ? n->unsigned32BitValue() : 0, 32);
}

OSNumber *
PDDwcOtgHID::newLocationIDNumber() const
{
	OSNumber *n = fNub ? OSDynamicCast(OSNumber, fNub->getProperty("LocationID")) : NULL;

	return OSNumber::withNumber(n ? n->unsigned32BitValue() : 0, 32);
}
