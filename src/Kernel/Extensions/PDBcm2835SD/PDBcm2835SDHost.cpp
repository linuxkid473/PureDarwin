/*
 * The card on the BCM2835 SDHOST controller (bus 0x7E202000, not in the public datasheet), polled.
 *
 * Register names, offsets and command flags follow FreeBSD's sys/arm/broadcom/bcm2835/bcm2835_sdhost.c
 * (BSD-2-Clause, Copyright (c) 2018 Klaus P. Ohrhallinger, 2012 Oleksandr Tymoshenko).
 *
 * Copyright (c) 2026 The PureDarwin Project, SPDX-License-Identifier: MPL-2.0 OR BSD-2-Clause
 */
#include "PDBcm2835SD.h"
#include "PDBcm2835SDRegs.h"

#include <IOKit/IOLib.h>

#define HC_COMMAND        0x00
#define HC_ARGUMENT       0x04
#define HC_TIMEOUT        0x08
#define HC_CLOCKDIVISOR   0x0c
#define HC_RESPONSE_0     0x10
#define HC_HOSTSTATUS     0x20
#define HC_POWER          0x30
#define HC_DEBUG          0x34
#define HC_HOSTCONFIG     0x38
#define HC_BLOCKSIZE      0x3c
#define HC_DATAPORT       0x40
#define HC_BLOCKCOUNT     0x50

#define CMD_ENABLE        0x8000
#define CMD_FAILED        0x4000
#define CMD_BUSY          0x0800
#define CMD_NO_RESPONSE   0x0400
#define CMD_LONG_RESPONSE 0x0200
#define CMD_WRITE         0x0080
#define CMD_READ          0x0040

#define ST_HAVEDATA       0x0001
#define ST_ERR_FIFO       0x0008
#define ST_ERR_CRC7       0x0010
#define ST_ERR_CRC16      0x0020
#define ST_TIMEOUT_CMD    0x0040
#define ST_TIMEOUT_DATA   0x0080
#define ST_CLEAR          0x07f8
#define ST_ERR_DATA       (ST_ERR_FIFO | ST_ERR_CRC16 | ST_TIMEOUT_DATA)

#define CFG_WIDE_INTERNAL 0x0002
#define CFG_SLOW_CARD     0x0008

#define kFIFOWords        16
#define kFIFOLevel(dbg)   (((dbg) >> 4) & 0x1f)
#define kFSM(dbg)         ((dbg) & 0xf)
#define kFSMDataMode      0x1

#define kCoreClockDefault 400000000u

bool
PDBcm2835SD::sdhostBringUp(void)
{
	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)(fPeriphBase + 0x202000), 0x100, kIODirectionOutIn);
	if (d == NULL) {
		return false;
	}
	fHostMap = d->map(kIOMapAnywhere | kIOMapInhibitCache);
	d->release();
	d = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)(fPeriphBase + 0x200000), 0x100, kIODirectionOutIn);
	IOMemoryMap *gpio = d != NULL ? d->map(kIOMapAnywhere | kIOMapInhibitCache) : NULL;
	if (d != NULL) {
		d->release();
	}
	if (fHostMap == NULL || gpio == NULL) {
		OSSafeReleaseNULL(gpio);
		return false;
	}
	fHost = (volatile uint8_t *)fHostMap->getVirtualAddress();

	/* the clock the card is divided from; its highest rate, so the card never runs faster than asked */
	if (!firmwareClockRate(0x00030004, 4, &fHostCoreHz)) {
		fHostCoreHz = kCoreClockDefault;
	}
	IOLog("PDBcm2835SD: SDHOST, core clock at most %u Hz\n", fHostCoreHz);

	/* GPIO 48-53 to ALT0 (BCM2835 ARM Peripherals, table 6-31), pull-ups on all but the clock */
	volatile uint32_t *g = (volatile uint32_t *)gpio->getVirtualAddress();
	uint32_t v = g[0x10 / 4];
	for (int pin = 48; pin <= 49; pin++) {
		v = (v & ~(7u << ((pin - 40) * 3))) | (4u << ((pin - 40) * 3));
	}
	g[0x10 / 4] = v;
	v = g[0x14 / 4];
	for (int pin = 50; pin <= 53; pin++) {
		v = (v & ~(7u << ((pin - 50) * 3))) | (4u << ((pin - 50) * 3));
	}
	g[0x14 / 4] = v;
	g[0x94 / 4] = 2;                /* GPPUD: up */
	IODelay(20);
	g[0x9c / 4] = 0x3eu << 16;      /* GPPUDCLK1: pins 49-53 */
	IODelay(20);
	g[0x94 / 4] = 0;
	g[0x9c / 4] = 0;
	gpio->release();

	hostWrite(HC_POWER, 0);
	hostWrite(HC_COMMAND, 0);
	hostWrite(HC_ARGUMENT, 0);
	hostWrite(HC_TIMEOUT, 0x00f00000);
	hostWrite(HC_CLOCKDIVISOR, 0);
	hostWrite(HC_HOSTSTATUS, ST_CLEAR);
	hostWrite(HC_HOSTCONFIG, 0);
	hostWrite(HC_BLOCKSIZE, 0);
	hostWrite(HC_BLOCKCOUNT, 0);
	uint32_t dbg = hostRead(HC_DEBUG);
	dbg &= ~((0x1fu << 14) | (0x1fu << 9));
	dbg |= (4u << 14) | (4u << 9);  /* FIFO thresholds */
	hostWrite(HC_DEBUG, dbg);
	IOSleep(20);
	hostWrite(HC_POWER, 1);
	IOSleep(20);
	hostWrite(HC_HOSTCONFIG, CFG_WIDE_INTERNAL | CFG_SLOW_CARD);

	return sdhostSetClock(400000);
}

/* card clock = core clock / (divisor + 2) */
bool
PDBcm2835SD::sdhostSetClock(uint32_t targetHz)
{
	uint32_t div = (fHostCoreHz + targetHz - 1) / targetHz;
	div = div > 2 ? div - 2 : 0;
	if (div > 0x7ff) {
		div = 0x7ff;
	}
	hostWrite(HC_CLOCKDIVISOR, div);
	/* data timeout in card clocks: about a second */
	hostWrite(HC_TIMEOUT, targetHz);
	IODelay(100);
	return true;
}

bool
PDBcm2835SD::sdhostCommand(uint32_t cmd, uint32_t arg, uint32_t *resp)
{
	uint32_t index = cmd >> kCMD_INDEX_SHIFT;
	uint32_t type = cmd & (3u << 16);
	uint32_t word = index | CMD_ENABLE;

	if (type == kCMD_RSPNS_NONE) {
		word |= CMD_NO_RESPONSE;
	} else if (type == kCMD_RSPNS_136) {
		word |= CMD_LONG_RESPONSE;
	} else if (type == kCMD_RSPNS_48B && index == 12) {
		word |= CMD_BUSY;
	}
	if (cmd & kCMD_ISDATA) {
		word |= (cmd & kTM_DAT_DIR_CARD_TO_HOST) ? CMD_READ : CMD_WRITE;
	}

	for (int i = 0; (hostRead(HC_COMMAND) & CMD_ENABLE) != 0; i++) {
		if (i == 100000) {
			IOLog("PDBcm2835SD: SDHOST busy before cmd %u\n", index);
			return false;
		}
		IODelay(10);
	}
	hostWrite(HC_HOSTSTATUS, ST_CLEAR);
	hostWrite(HC_ARGUMENT, arg);
	hostWrite(HC_COMMAND, word);

	for (int i = 0; (hostRead(HC_COMMAND) & CMD_ENABLE) != 0; i++) {
		if (i == 100000) {
			IOLog("PDBcm2835SD: SDHOST cmd %u never finished\n", index);
			return false;
		}
		IODelay(10);
	}
	if (hostRead(HC_COMMAND) & CMD_FAILED) {
		uint32_t st = hostRead(HC_HOSTSTATUS);
		/* an R3 response (ACMD41) carries no CRC, which the controller reports as a bad one */
		if ((st & ST_TIMEOUT_CMD) != 0 || (cmd & kCMD_CRCCHK_EN) != 0) {
			if (index != 8) {
				IOLog("PDBcm2835SD: SDHOST cmd %u failed (status 0x%x)\n", index, st);
			}
			return false;
		}
	}

	if (resp != NULL) {
		uint32_t r[4];
		for (int i = 0; i < 4; i++) {
			r[i] = hostRead(HC_RESPONSE_0 + 4 * i);
		}
		if (type == kCMD_RSPNS_136) {
			/* the callers expect the Arasan layout, the CRC byte already shifted out */
			for (int i = 0; i < 4; i++) {
				resp[i] = (r[i] >> 8) | (i < 3 ? r[i + 1] << 24 : 0);
			}
		} else {
			memcpy(resp, r, sizeof(r));
		}
	}
	return true;
}

/* CMD13 until the card is back in the transfer state and takes data */
bool
PDBcm2835SD::sdhostWaitReady(void)
{
	uint32_t resp[4];

	for (int i = 0; i < 50000; i++) {
		if (!sdhostCommand(CMD(13, kCMD_RSPNS_48 | kCMD_CRCCHK_EN), fRCA, resp)) {
			return false;
		}
		if ((resp[0] & (1u << 8)) != 0 && ((resp[0] >> 9) & 0xf) == 4) {
			return true;
		}
		IODelay(i < 100 ? 20 : 200);
	}
	IOLog("PDBcm2835SD: the card stayed busy\n");
	return false;
}

IOReturn
PDBcm2835SD::sdhostTransfer(bool write, UInt64 block, UInt32 nblks,
    IOMemoryDescriptor *buffer, UInt64 bufferOffset)
{
	uint32_t cmd;
	if (write) {
		cmd = (nblks > 1) ? kCMD_WRITE_MULTI : kCMD_WRITE_SINGLE;
	} else {
		cmd = (nblks > 1) ? kCMD_READ_MULTI : kCMD_READ_SINGLE;
	}

	hostWrite(HC_BLOCKSIZE, 512);
	hostWrite(HC_BLOCKCOUNT, nblks);

	uint32_t arg = fBlockAddressed ? (uint32_t)block : (uint32_t)(block * 512);
	if (!sdhostCommand(cmd, arg, NULL)) {
		return kIOReturnIOError;
	}

	uint32_t words[128];
	uint32_t st = 0;
	bool ok = true;
	for (uint32_t b = 0; ok && b < nblks; b++) {
		if (write && buffer->readBytes(bufferOffset + (UInt64)b * 512, words, sizeof(words)) != sizeof(words)) {
			ok = false;
			break;
		}
		uint32_t n = 0, idle = 0;
		while (n < 128) {
			uint32_t level = kFIFOLevel(hostRead(HC_DEBUG));
			uint32_t room = write ? (level < kFIFOWords ? kFIFOWords - level : 0) : level;

			if (room > 128 - n) {
				room = 128 - n;
			}
			if (room == 0) {
				st = hostRead(HC_HOSTSTATUS);
				if ((st & ST_ERR_DATA) != 0 || ++idle > 1000000) {
					ok = false;
					break;
				}
				IODelay(1);
				continue;
			}
			idle = 0;
			while (room--) {
				if (write) {
					hostWrite(HC_DATAPORT, words[n++]);
				} else {
					words[n++] = hostRead(HC_DATAPORT);
				}
			}
		}
		if (ok && !write && buffer->writeBytes(bufferOffset + (UInt64)b * 512, words, sizeof(words)) != sizeof(words)) {
			ok = false;
		}
	}

	if (ok && write) {
		/* the last block is out of the FIFO and on the wire */
		for (int i = 0; i < 100000; i++) {
			uint32_t dbg = hostRead(HC_DEBUG);
			if (kFIFOLevel(dbg) == 0 && kFSM(dbg) == kFSMDataMode) {
				break;
			}
			IODelay(10);
		}
	}
	if (ok) {
		st = hostRead(HC_HOSTSTATUS);
		ok = (st & ST_ERR_DATA) == 0;
	}

	/* a multi-block transfer ends with CMD12, also after an error, to get the card back */
	if (nblks > 1 && !sdhostCommand(CMD(12, kCMD_RSPNS_48B | kCMD_CRCCHK_EN), 0, NULL)) {
		ok = false;
	}
	if (!sdhostWaitReady()) {
		ok = false;
	}
	if (!ok) {
		IOLog("PDBcm2835SD: SDHOST %s of %u blocks failed (status 0x%x, debug 0x%x)\n",
		    write ? "write" : "read", nblks, st, hostRead(HC_DEBUG));
	}
	return ok ? kIOReturnSuccess : kIOReturnIOError;
}
