// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
// PDDwcOtgHIDNub: one HID interface of a device on the DWC OTG bus (published by PDDwcOtg).
// PDDwcOtgHID:    the IOHIDDevice that matches it and turns the interface's interrupt-IN reports into HID input,
//                 which IOHIDFamily routes to the keyboard queue and the console (PDHIDEventQueue / cons_cinput).
#ifndef _PD_DWC_OTG_HID_H
#define _PD_DWC_OTG_HID_H

#include "IOHIDDevice.h"	// the family's own header, IOKit/hid/ pulls in DriverKit
#include <IOKit/IOService.h>

class PDDwcOtgHID;

class PDDwcOtgHIDNub : public IOService
{
	OSDeclareDefaultStructors(PDDwcOtgHIDNub)

public:
	bool initNub(const uint8_t *reportDesc, uint16_t descLen, uint16_t vid, uint16_t pid, uint32_t location,
	             const char *product);
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	OSData        *descriptor(void) const { return fDescriptor; }
	void           setClient(PDDwcOtgHID *hid) { fClient = hid; }
	void           push(const uint8_t *data, uint32_t len);

private:
	OSData        *fDescriptor;
	PDDwcOtgHID   *fClient;
};

class PDDwcOtgHID : public IOHIDDevice
{
	OSDeclareDefaultStructors(PDDwcOtgHID)

public:
	virtual bool handleStart(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void handleStop(IOService *provider) APPLE_KEXT_OVERRIDE;

	virtual IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const APPLE_KEXT_OVERRIDE;
	virtual OSString *newTransportString() const APPLE_KEXT_OVERRIDE;
	virtual OSString *newProductString() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newVendorIDNumber() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newProductIDNumber() const APPLE_KEXT_OVERRIDE;
	virtual OSNumber *newLocationIDNumber() const APPLE_KEXT_OVERRIDE;

	void input(const uint8_t *data, uint32_t len);

private:
	PDDwcOtgHIDNub *fNub;
};

#endif
