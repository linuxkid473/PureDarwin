// Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
//
// PDDwcOtg: Synopsys DesignWare USB 2.0 OTG host controller as integrated in the Broadcom BCM2835/6/7 (Raspberry Pi 1-3),
// with the small USB host stack that keyboards need: root port, hubs (including the LAN9514 on the Pi 3B), enumeration
// and HID class interrupt-IN polling. HID interfaces are published as PDDwcOtgHIDNub for PDDwcOtgHID (an IOHIDDevice).
//
// Register map: dwc_otgreg.h, vendored from FreeBSD (BSD-2-Clause), see NOTICE-dwc_otgreg.txt.
// Hardware facts: Broadcom "BCM2835 ARM Peripherals" chapter 15 (internal DMA, 8 host channels, 4096 dwords of FIFO RAM,
// bus base 0x7E980000 = ARM physical 0x3F980000 on the BCM2837, GPU interrupt 9).
#ifndef _PD_DWC_OTG_H
#define _PD_DWC_OTG_H

#include <IOKit/IOService.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>

class PDDwcOtgHIDNub;
class PDDwcOtgNet;

#define PD_DWC_MAX_DEVICES   12
#define PD_DWC_MAX_HID       6
#define PD_DWC_MAX_HUB_PORTS 8

// the DMA buffer set: control and HID below 0x4000 (PDDwcOtg.cpp), Ethernet above
static const uint32_t kOffNetTx  = 0x4000;
static const uint32_t kOffNetRx  = 0x5000;
static const uint32_t kNetRxSize = 0x5000;
static const uint32_t kDmaSize   = kOffNetRx + kNetRxSize;

enum { kTypeControl = 0, kTypeIsoc = 1, kTypeBulk = 2, kTypeInterrupt = 3 };

enum PDDwcSpeed { kPDSpeedHigh = 0, kPDSpeedFull = 1, kPDSpeedLow = 2 };

struct PDDwcDevice {
	bool       used;
	uint8_t    addr;
	uint8_t    speed;        // PDDwcSpeed
	uint8_t    hubAddr;      // the hub this device hangs off, 0 for the root port
	uint8_t    hubPort;      // 1-based port on that hub
	bool       viaHsHub;     // a non-high-speed device below a high-speed hub: needs split transactions
	uint16_t   mps0;
	uint16_t   vid, pid;
	uint8_t    devClass;
	bool       isHub;
	uint8_t    nPorts;
	uint8_t    powerGoodMs;
	uint8_t    portState[PD_DWC_MAX_HUB_PORTS + 1];   // 0 idle, 1 device below
	uint8_t    portDev[PD_DWC_MAX_HUB_PORTS + 1];     // address of that device
};

struct PDDwcHidPipe {
	bool       used;
	PDDwcDevice *dev;
	uint8_t    ep;           // endpoint number, direction IN
	uint16_t   mps;
	uint8_t    interval;     // ms
	uint8_t    pid;          // next HCTSIZ.PID (DATA0 = 0, DATA1 = 2)
	uint64_t   nextMs;
	uint8_t    dmaSlot;
	uint16_t   reportLen;
	PDDwcOtgHIDNub *nub;
};

// the LAN9514's Ethernet function, run from the same thread
struct PDDwcNet {
	PDDwcDevice *dev;        // NULL: none
	PDDwcOtgNet *nub;
	uint8_t      epIn, epOut, pidIn, pidOut;
	uint16_t     mpsIn, mpsOut;
	uint32_t     macCsr;
	bool         rxActive, txActive, txZlp, linkUp;
	uint32_t     rxLen, txLen;
	uint64_t     rxSince, txSince, nextLinkMs;
	uint8_t      errors;
};

class PDDwcOtg : public IOService
{
	OSDeclareDefaultStructors(PDDwcOtg)

public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;

	// the polling thread delivers an input report on a HID interface to its nub
	void deliverReport(PDDwcHidPipe *pipe, const uint8_t *data, uint32_t len);

private:
	static void threadEntry(void *arg, wait_result_t wr);
	void threadMain(void);

	// register access and timing
	uint32_t rd(uint32_t off) const { return *(volatile uint32_t *)(fRegs + off); }
	void     wr(uint32_t off, uint32_t v) const { *(volatile uint32_t *)(fRegs + off) = v; }
	static uint64_t nowMs(void);
	static void     sleepMs(uint32_t ms);

	// controller
	bool mapAll(IOService *provider);
	bool powerOnUsb(void);
	bool mailbox(void);
	bool boardMac(uint8_t *mac);
	bool initCore(void);
	bool flushFifos(void);
	void haltChannel(unsigned ch);
	uint32_t hprtSafe(void) const;                 // HPRT with its write-1-to-clear bits masked
	bool resetRootPort(uint8_t *speed);
	void logStatus(void);
	uint32_t busAddr(uint32_t dmaOff) const;

	// one transaction on channel 0 / 1
	enum { kResOk = 0, kResNak, kResStall, kResError, kResTimeout, kResNyet };
	int  transact(PDDwcDevice *d, uint8_t ep, uint16_t mps, bool in, uint8_t type, uint8_t pid, uint32_t dmaOff,
	              uint16_t len, uint16_t *actual, uint32_t timeoutMs, uint8_t *nextPid);
	int  splitTransact(PDDwcDevice *d, uint8_t ep, uint16_t mps, bool in, uint8_t type, uint8_t pid, uint32_t dmaOff,
	                   uint16_t len, uint16_t *actual, uint32_t timeoutMs, uint8_t *nextPid);
	bool waitMicroframe(uint32_t uf);
	int  splitInterrupt(PDDwcDevice *d, uint8_t ep, uint16_t mps, uint8_t pid, uint32_t dmaOff, uint16_t len,
	                    uint16_t *actual, uint8_t *nextPid);
	int  oneRun(unsigned ch, uint32_t hcchar, uint32_t hcsplt, uint32_t hctsiz, uint32_t dmaOff, uint32_t timeoutMs,
	            uint32_t *hcintOut, uint32_t *hctsizOut);

	// control transfers on endpoint 0
	bool control(PDDwcDevice *d, uint8_t bm, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, void *buf,
	             uint16_t *actual = NULL);

	// device management
	PDDwcDevice *allocDevice(void);
	void freeDevice(PDDwcDevice *d);
	PDDwcDevice *enumerate(uint8_t speed, PDDwcDevice *parent, uint8_t parentPort);
	bool configureHub(PDDwcDevice *hub);
	bool configureHid(PDDwcDevice *d, const uint8_t *cfg, uint16_t cfgLen);
	void pollHub(PDDwcDevice *hub);
	void hubPortReset(PDDwcDevice *hub, uint8_t port);
	void removeDevice(PDDwcDevice *d);
	void pollRoot(void);
	void pollPipes(void);

	// PDDwcOtgLan.cpp
	bool configureNet(PDDwcDevice *d, const uint8_t *cfg, uint16_t cfgLen);
	void removeNet(void);
	bool pollNet(void);
	bool lanInit(const uint8_t *mac);
	bool lanRead(uint16_t reg, uint32_t *val);
	bool lanWrite(uint16_t reg, uint32_t val);
	bool lanWaitClear(uint16_t reg, uint32_t bits);
	bool phyRead(unsigned reg, uint16_t *val);
	bool phyWrite(unsigned reg, uint16_t val);
	void lanCheckLink(void);
	void lanReceive(const uint8_t *buf, uint32_t len);
	void startBulk(unsigned ch, bool in, uint32_t len);

	IOMemoryMap            *fRegMap;
	volatile uint8_t       *fRegs;
	IOMemoryMap            *fMboxMap;
	volatile uint8_t       *fMbox;
	IOBufferMemoryDescriptor *fDma;
	uint8_t                *fDmaVirt;
	uint32_t                fDmaPhys;

	PDDwcNet                fNet;
	PDDwcDevice             fDev[PD_DWC_MAX_DEVICES];
	PDDwcHidPipe            fPipe[PD_DWC_MAX_HID];
	PDDwcDevice            *fRootDev;
	bool                    fRootConnected;
	uint8_t                 fHostChannels;
	uint8_t                 fNextAddr;
	uint64_t                fNextHubPollMs;
	uint8_t                 fRootSpeed;
	uint8_t                 fRootTries;
	uint8_t                 fPipeErrors;
	uint8_t                 fStatusCount;
	uint32_t                fLastHcint;
	uint32_t                fTimeouts;
	uint32_t                fSplitLost;       // interrupt split transfers whose answer was missed
	uint64_t                fNextStatusMs;
};

#endif
